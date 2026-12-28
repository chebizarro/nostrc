#include "gh-agent-activity-model.h"
#include "gh-agent-activity-dm.h"
#include "gh-agent-activity-marmot.h"
#include "gh-conversation.h"
#include "gh-timeline-merge.h"

typedef struct {
  GhAgentActivityModel *owner;
  GhConversation *room;
  GListStore *items; /* unowned, owns this watch */
  gint64 first, last;
  gchar *first_id, *last_id;
  gboolean loaded;
  GCancellable *read;
} Watch;

struct _GhAgentActivityModel {
  const GhAgentActivityStorage *storage;
  gpointer data;
  const GhAgentActivityStorage *mls_storage;
  gpointer mls_data;
  guint64 generation;
  gboolean updating;
  GHashTable *post_eose_ids; /* winner id -> current subscription URL */
  GPtrArray *watches;        /* borrowed Watch */
};

typedef struct {
  GhAgentActivityItem *item;
  GPtrArray *events; /* borrowed events */
  GhAgentActivityPresentation *next;
} Chain;

static void
chain_free(gpointer data)
{
  Chain *chain = data;
  g_clear_object(&chain->item);
  g_ptr_array_unref(chain->events);
  gh_agent_activity_presentation_free(chain->next);
  g_free(chain);
}

static gchar *
chain_key(const gchar *author, const gchar *root)
{
  return g_strconcat(author, ":", root, NULL);
}

static gboolean
inside(const Watch *watch, const GhAgentActivityPresentation *p)
{
  return gh_timeline_merge_in_window(p->created_at, p->anchor_id,
    watch->first, watch->first_id, watch->last, watch->last_id);
}

static void
read_cursor(Watch *watch, guint index, gint64 *at, gchar **id)
{
  g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(watch->room), index);
  if (message) {
    *at = gh_message_get_created_at(message);
    *id = g_strdup(gh_message_get_rumor_id(message));
  }
}

static GHashTable *
collect_chains(GPtrArray *events)
{
  GHashTable *chains = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, chain_free);
  for (guint i = 0; i < events->len; i++) {
    GhAgentActivityEvent *event = events->pdata[i];
    g_autofree gchar *key = chain_key(event->author, event->root_id);
    Chain *chain = g_hash_table_lookup(chains, key);
    if (!chain) {
      chain = g_new0(Chain, 1);
      chain->item = gh_agent_activity_item_new(event->backend, event->room_key,
                                               event->author, event->root_id);
      chain->events = g_ptr_array_new();
      g_hash_table_insert(chains, g_steal_pointer(&key), chain);
    }
    g_ptr_array_add(chain->events, event);
  }
  return chains;
}

static gboolean
in_projection_window(const GhAgentActivityWindow *window, const GhAgentActivityPresentation *p)
{
  return gh_timeline_merge_in_window(p->created_at, p->anchor_id, window->first,
    window->first_id, window->last, window->last_id);
}

/* Turn evidence may be outside the chat window. Only consult it for tools
 * that would otherwise animate, and share the lookup within this replay. */
static gboolean
fold_turn(Chain *chain, GHashTable *turns, gint64 now,
          GhAgentActivityReadTurn read_turn, gpointer data, GError **error)
{
  GhAgentActivityPresentation *p = chain->next;
  if (!read_turn || p->type != GH_AGENT_ACTIVITY_TOOL || p->outcome_unknown ||
      gh_agent_activity_state_is_terminal(p->state))
    return TRUE;
  const gchar *author = gh_agent_activity_item_get_author(chain->item);
  g_autofree gchar *key = g_strdup_printf("%s:%s:%s", author, p->request_id, p->turn_id);
  gpointer terminal;
  if (!g_hash_table_lookup_extended(turns, key, NULL, &terminal)) {
    g_autoptr(GPtrArray) events = read_turn(data,
      gh_agent_activity_item_get_room_key(chain->item), author, p->request_id, p->turn_id, now, error);
    if (!events)
      return FALSE;
    g_autoptr(GHashTable) chains = collect_chains(events);
    GHashTableIter iter;
    gpointer value;
    terminal = NULL;
    g_hash_table_iter_init(&iter, chains);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
      Chain *turn = value;
      g_autoptr(GhAgentActivityPresentation) t =
        gh_agent_activity_dm_reduce(turn->item, turn->events, NULL);
      if (t && t->type == GH_AGENT_ACTIVITY_TURN && !t->provisional &&
          gh_agent_activity_state_is_terminal(t->state) &&
          !g_strcmp0(t->request_id, p->request_id) && !g_strcmp0(t->turn_id, p->turn_id)) {
        terminal = GINT_TO_POINTER(1);
        break;
      }
    }
    g_hash_table_insert(turns, g_steal_pointer(&key), terminal);
  }
  p->outcome_unknown = terminal != NULL;
  return TRUE;
}

/* A changed turn can affect live tools outside the changed root chain.
 * Read both scopes when the authoritative root replaces provisional context. */
static gboolean
append_turn(GhAgentActivityModel *self, const GhAgentActivityEvent *event,
            const GhAgentActivityPresentation *p, GPtrArray *events, gint64 now)
{
  if (!p || p->type != GH_AGENT_ACTIVITY_TURN || !self->storage->turn)
    return TRUE;
  g_autoptr(GPtrArray) turn = self->storage->turn(self->data, event->room_key,
    event->author, p->request_id, p->turn_id, now, NULL);
  if (!turn)
    return FALSE;
  g_ptr_array_extend_and_steal(events, g_steal_pointer(&turn));
  return TRUE;
}

static GPtrArray *
load_changed(GhAgentActivityModel *self, const GhAgentActivityEvent *event, GListStore *items,
             gint64 now)
{
  g_autoptr(GPtrArray) events = self->storage->chain(self->data, event->room_key,
    event->author, event->root_id, now, NULL);
  if (!events)
    return NULL;
  g_autoptr(GhAgentActivityItem) key = gh_agent_activity_item_new(event->backend,
    event->room_key, event->author, event->root_id);
  g_autoptr(GhAgentActivityPresentation) next = gh_agent_activity_dm_reduce(key, events, NULL);
  for (guint i = 0, n = g_list_model_get_n_items(G_LIST_MODEL(items)); i < n; i++) {
    g_autoptr(GhAgentActivityItem) item = g_list_model_get_item(G_LIST_MODEL(items), i);
    if (g_strcmp0(gh_agent_activity_item_get_author(item), event->author) ||
        g_strcmp0(gh_agent_activity_item_get_root_id(item), event->root_id))
      continue;
    const GhAgentActivityPresentation *old = gh_agent_activity_item_get_presentation(item);
    if (old && (!next || g_strcmp0(old->turn_id, next->turn_id) ||
                 g_strcmp0(old->request_id, next->request_id)) &&
        !append_turn(self, event, old, events, now))
      return NULL;
    break;
  }
  if (!append_turn(self, event, next, events, now))
    return NULL;
  return g_steal_pointer(&events);
}

static void
apply_projection(Watch *watch, GHashTable *chains, gboolean targeted)
{
  GListStore *items = watch->items;
  guint old_count = g_list_model_get_n_items(G_LIST_MODEL(items));
  g_autoptr(GPtrArray) next = g_ptr_array_new_with_free_func(g_object_unref);
  g_autoptr(GPtrArray) projected = g_ptr_array_new();
  GHashTableIter iter;
  gpointer value;
  /* Keep surviving identities in their existing order. Placement belongs to
   * the timeline; membership belongs here. */
  for (guint i = 0; i < old_count; i++) {
    g_autoptr(GhAgentActivityItem) item = g_list_model_get_item(G_LIST_MODEL(items), i);
    g_autofree gchar *key = chain_key(gh_agent_activity_item_get_author(item),
                                     gh_agent_activity_item_get_root_id(item));
    Chain *chain = g_hash_table_lookup(chains, key);
    if (chain && chain->next && inside(watch, chain->next)) {
      g_set_object(&chain->item, item);
      g_ptr_array_add(projected, chain);
      g_ptr_array_add(next, g_object_ref(item));
    } else if (targeted && !chain) {
      g_ptr_array_add(next, g_object_ref(item));
    }
  }
  guint survivors = next->len;
  g_hash_table_iter_init(&iter, chains);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Chain *chain = value;
    if (chain->next && inside(watch, chain->next) &&
        !gh_agent_activity_item_get_presentation(chain->item)) {
      g_ptr_array_add(projected, chain);
      g_ptr_array_add(next, g_object_ref(chain->item));
    }
  }
  for (guint i = 0; i < projected->len; i++) {
    Chain *chain = projected->pdata[i];
    g_object_freeze_notify(G_OBJECT(chain->item));
    gh_agent_activity_item_replace_presentation(chain->item, g_steal_pointer(&chain->next));
  }
  if (survivors != old_count || next->len != old_count)
    g_list_store_splice(items, 0, old_count, next->pdata, next->len);
  watch->loaded = TRUE;
  for (guint i = 0; i < projected->len; i++)
    g_object_thaw_notify(G_OBJECT(((Chain *)projected->pdata[i])->item));
}

GHashTable *
gh_agent_activity_read_projection(const GhAgentActivityWindow *window, GPtrArray *events,
    gboolean mls, GhAgentActivityReadTurn read_turn, gpointer data, gint64 now,
    GCancellable *cancel, GError **error)
{
  g_autoptr(GHashTable) chains = collect_chains(events);
  g_autoptr(GHashTable) turns = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  GhAgentActivityDmContext context = { .post_eose_ids = window->post_eose_ids };
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, chains);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    if (g_cancellable_set_error_if_cancelled(cancel, error))
      return NULL;
    Chain *chain = value;
    chain->next = mls ? gh_agent_activity_marmot_reduce(chain->item, chain->events, 0) :
                        gh_agent_activity_dm_reduce(chain->item, chain->events, &context);
    if (!mls && chain->next && in_projection_window(window, chain->next) &&
        !fold_turn(chain, turns, now, read_turn, data, error))
      return NULL;
    g_ptr_array_set_size(chain->events, 0);
  }
  return g_steal_pointer(&chains);
}

typedef struct {
  GWeakRef items;
  GCancellable *cancel;
  GhAgentActivityWindow window;
} WatchRead;

static void
watch_read_free(WatchRead *read)
{
  g_weak_ref_clear(&read->items);
  g_object_unref(read->cancel);
  g_free((gpointer)read->window.room);
  g_free((gpointer)read->window.first_id);
  g_free((gpointer)read->window.last_id);
  g_clear_pointer(&read->window.post_eose_ids, g_hash_table_unref);
  g_free(read);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(WatchRead, watch_read_free)

static void
cancel_read(Watch *watch)
{
  g_cancellable_cancel(watch->read);
  g_clear_object(&watch->read);
}

static void
read_ready(GHashTable *projection, const GError *error, gpointer data)
{
  g_autoptr(WatchRead) read = data;
  g_autoptr(GListStore) items = g_weak_ref_get(&read->items);
  Watch *watch = items ? g_object_get_data(G_OBJECT(items), "gh-activity-watch") : NULL;
  if (!watch || !watch->owner || watch->read != read->cancel)
    return;
  g_clear_object(&watch->read);
  if (error || !projection) {
    watch->loaded = FALSE;
    g_list_store_remove_all(items);
    return;
  }
  apply_projection(watch, projection, FALSE);
}

static gboolean
try_read(Watch *watch, const GhAgentActivityStorage *storage, gpointer data)
{
  g_autoptr(WatchRead) read = g_new0(WatchRead, 1);
  g_weak_ref_init(&read->items, watch->items);
  read->cancel = g_cancellable_new();
  read->window = (GhAgentActivityWindow) {
    .room = g_strdup(gh_conversation_get_room_id(watch->room)),
    .first_id = g_strdup(watch->first_id), .last_id = g_strdup(watch->last_id),
    .first = watch->first, .last = watch->last,
    .post_eose_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL),
  };
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init(&iter, watch->owner->post_eose_ids);
  while (g_hash_table_iter_next(&iter, &key, NULL))
    g_hash_table_add(read->window.post_eose_ids, g_strdup(key));
  watch->read = g_object_ref(read->cancel);
  if (storage->try_read(data, &read->window, read->cancel, read_ready, read)) {
    g_steal_pointer(&read);
    return TRUE;
  }
  g_clear_object(&watch->read);
  return FALSE;
}

static void
reload(Watch *watch, gboolean force, const GhAgentActivityEvent *change)
{
  GhAgentActivityModel *self = watch->owner;
  GListStore *items = watch->items;
  guint count = g_list_model_get_n_items(G_LIST_MODEL(watch->room));
  const gchar *room = gh_conversation_get_room_id(watch->room);
  gboolean mls = gh_message_mls_room_split(room, NULL);
  const GhAgentActivityStorage *storage = self ? (mls ? self->mls_storage : self->storage) : NULL;
  if (!storage || self->updating) {
    cancel_read(watch);
    watch->loaded = FALSE;
    g_list_store_remove_all(items);
    return;
  }

  gint64 first = 0, last = G_MAXINT64;
  g_autofree gchar *first_id = NULL, *last_id = NULL;
  if (count && gh_conversation_get_has_older(watch->room))
    read_cursor(watch, 0, &first, &first_id);
  if (count && gh_conversation_get_has_newer(watch->room))
    read_cursor(watch, count - 1, &last, &last_id);
  gboolean moved = first != watch->first || last != watch->last ||
    g_strcmp0(first_id, watch->first_id) || g_strcmp0(last_id, watch->last_id);
  if (!force && !moved && (watch->loaded || watch->read))
    return;
  watch->first = first;
  watch->last = last;
  g_free(watch->first_id);
  g_free(watch->last_id);
  watch->first_id = g_steal_pointer(&first_id);
  watch->last_id = g_steal_pointer(&last_id);

  cancel_read(watch);
  if (storage->try_read && try_read(watch, storage, mls ? self->mls_data : self->data))
    return;

  gboolean targeted = !mls && change && storage->chain && !moved && watch->loaded;
  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  g_autoptr(GPtrArray) events = targeted ? load_changed(self, change, items, now) :
    storage->window(mls ? self->mls_data : self->data, room, first, last, now, NULL);
  g_autoptr(GHashTable) chains = events ? collect_chains(events) : NULL;
  g_autoptr(GHashTable) turns = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  GHashTableIter iter;
  gpointer value;
  if (!chains)
    goto failed;
  if (targeted) {
    g_autofree gchar *key = chain_key(change->author, change->root_id);
    /* An empty result withdraws this root even when it has only seen
     * evidence (dropped, hidden or already expired). */
    if (!g_hash_table_contains(chains, key)) {
      Chain *empty = g_new0(Chain, 1);
      empty->item = gh_agent_activity_item_new(change->backend, change->room_key,
                                               change->author, change->root_id);
      empty->events = g_ptr_array_new();
      g_hash_table_insert(chains, g_steal_pointer(&key), empty);
    }
  }
  g_hash_table_iter_init(&iter, chains);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Chain *chain = value;
    GhAgentActivityDmContext context = { .post_eose_ids = self->post_eose_ids };
    /* MLS replay already applied the store's clock and visibility. */
    chain->next = mls ? gh_agent_activity_marmot_reduce(chain->item, chain->events, 0) :
                        gh_agent_activity_dm_reduce(chain->item, chain->events, &context);
    if (!mls && chain->next && inside(watch, chain->next) && !fold_turn(chain, turns, now, self->storage->turn, self->data, NULL))
      goto failed;
  }

  apply_projection(watch, chains, targeted);
  return;

failed:
  watch->loaded = FALSE;
  /* A failed MLS read must not leave a possibly withdrawn version visible. */
  if (moved || mls)
    g_list_store_remove_all(items);
  g_debug("Groundhog could not reload private agent activity");
}

static void
window_changed(Watch *watch)
{
  g_autoptr(GListStore) hold = g_object_ref(watch->items);
  reload(watch, FALSE, NULL);
}

static void
watch_free(gpointer data)
{
  Watch *watch = data;
  if (watch->owner)
    g_ptr_array_remove_fast(watch->owner->watches, watch);
  cancel_read(watch);
  g_signal_handlers_disconnect_by_data(watch->room, watch);
  g_object_unref(watch->room);
  g_free(watch->first_id);
  g_free(watch->last_id);
  g_free(watch);
}

GListModel *
gh_agent_activity_model_watch(GhAgentActivityModel *self, GhConversation *room)
{
  Watch *watch = g_new0(Watch, 1);
  watch->owner = self;
  watch->room = g_object_ref(room);
  watch->items = g_list_store_new(GH_TYPE_AGENT_ACTIVITY_ITEM);
  GListModel *model = G_LIST_MODEL(watch->items);
  g_object_set_data_full(G_OBJECT(model), "gh-activity-watch", watch, watch_free);
  g_ptr_array_add(self->watches, watch);
  const gchar *signals[] = { "items-changed", "notify::has-older", "notify::has-newer" };
  for (guint i = 0; i < G_N_ELEMENTS(signals); i++)
    g_signal_connect_swapped(room, signals[i], G_CALLBACK(window_changed), watch);
  reload(watch, TRUE, NULL);
  return model;
}

GhAgentActivityModel *
gh_agent_activity_model_new(void)
{
  GhAgentActivityModel *self = g_new0(GhAgentActivityModel, 1);
  self->watches = g_ptr_array_new();
  self->post_eose_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  return self;
}

void
gh_agent_activity_model_bind(GhAgentActivityModel *self,
                             const GhAgentActivityStorage *storage, gpointer data)
{
  self->generation++;
  self->storage = storage;
  self->data = data;
  self->updating = FALSE;
  g_hash_table_remove_all(self->post_eose_ids);
  /* Existing watches belonged to the previous grant, even on same-account
   * reopen. Never repopulate a retained view with another binding. */
  g_autoptr(GPtrArray) old = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = 0; i < self->watches->len; i++) {
    Watch *watch = self->watches->pdata[i];
    cancel_read(watch);
    watch->owner = NULL;
    g_ptr_array_add(old, g_object_ref(watch->items));
  }
  g_ptr_array_set_size(self->watches, 0);
  for (guint i = 0; i < old->len; i++)
    g_list_store_remove_all(old->pdata[i]);
}

void
gh_agent_activity_model_free(GhAgentActivityModel *self)
{
  gh_agent_activity_model_bind(self, NULL, NULL);
  g_ptr_array_unref(self->watches);
  g_hash_table_unref(self->post_eose_ids);
  g_free(self);
}

guint64
gh_agent_activity_model_generation(GhAgentActivityModel *self)
{
  return self->generation;
}

static void
invalidate(GhAgentActivityModel *self, const gchar *room, const GhAgentActivityEvent *change)
{
  g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = 0; i < self->watches->len; i++) {
    Watch *watch = self->watches->pdata[i];
    if (!room || !g_strcmp0(room, gh_conversation_get_room_id(watch->room)))
      g_ptr_array_add(items, g_object_ref(watch->items));
  }
  for (guint i = 0; i < items->len; i++)
    reload(g_object_get_data(items->pdata[i], "gh-activity-watch"), TRUE, change);
}

void
gh_agent_activity_model_invalidate(GhAgentActivityModel *self, const gchar *room)
{
  invalidate(self, room, NULL);
}

void
gh_agent_activity_model_bind_mls(GhAgentActivityModel *self,
                                 const GhAgentActivityStorage *storage, gpointer data)
{
  if (self->mls_storage == storage && self->mls_data == data)
    return;
  self->mls_storage = storage;
  self->mls_data = data;
  gh_agent_activity_model_invalidate(self, NULL);
}

void
gh_agent_activity_model_detach_room(GhAgentActivityModel *self, GhConversation *room)
{
  g_autoptr(GPtrArray) detached = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = self->watches->len; i > 0; i--) {
    Watch *watch = self->watches->pdata[i - 1];
    if (watch->room == room) {
      g_ptr_array_add(detached, g_object_ref(watch->items));
      cancel_read(watch);
      watch->owner = NULL;
      g_ptr_array_remove_index_fast(self->watches, i - 1);
    }
  }
  for (guint i = 0; i < detached->len; i++)
    g_list_store_remove_all(detached->pdata[i]);
}

void
gh_agent_activity_model_set_visibility_updating(GhAgentActivityModel *self, gboolean updating)
{
  self->updating = updating;
  gh_agent_activity_model_invalidate(self, NULL);
}

void
gh_agent_activity_model_end_eose(GhAgentActivityModel *self, const gchar *relay)
{
  GHashTableIter iter;
  gpointer value;
  gboolean changed = FALSE;
  g_hash_table_iter_init(&iter, self->post_eose_ids);
  while (g_hash_table_iter_next(&iter, NULL, &value))
    if (!relay || !g_strcmp0(relay, value)) {
      g_hash_table_iter_remove(&iter);
      changed = TRUE;
    }
  if (changed)
    gh_agent_activity_model_invalidate(self, NULL);
}

void
gh_agent_activity_model_write(GhAgentActivityModel *self, const GhAgentActivityEvent *event,
                              const gchar *wrap_id, GhAgentActivityWriteDone done, gpointer data)
{
  g_autoptr(GError) error = NULL;
  gboolean changed = FALSE, inserted = FALSE;
  if (!self->storage || self->updating) {
    g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                        "Private agent activity storage is not ready");
  } else if (self->storage->submit && self->storage->submit(self->data, event, wrap_id, done, data)) {
    return;
  } else if (!self->storage->admit(self->data, event, wrap_id, &changed, &inserted, &error) &&
             !error) {
    g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Private agent activity could not be stored");
  }
  done(changed, inserted, error, data);
}

void
gh_agent_activity_model_committed(GhAgentActivityModel *self, const GhAgentActivityEvent *event,
                                  const gchar *post_eose_relay, gboolean changed, gboolean inserted)
{
  if (inserted && post_eose_relay &&
      (event->type == GH_AGENT_ACTIVITY_TURN || event->type == GH_AGENT_ACTIVITY_TOOL) &&
      !gh_agent_activity_state_is_terminal(event->state))
    g_hash_table_insert(self->post_eose_ids, g_strdup(event->event_id), g_strdup(post_eose_relay));
  if (changed)
    invalidate(self, event->room_key, event);
}

gboolean
gh_agent_activity_model_admit(GhAgentActivityModel *self, const GhAgentActivityEvent *event,
                              const gchar *wrap_id, const gchar *post_eose_relay, GError **error)
{
  gboolean changed = FALSE, inserted = FALSE;
  if (!self->storage || self->updating) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                        "Private agent activity storage is not ready");
    return FALSE;
  }
  if (!self->storage->admit(self->data, event, wrap_id, &changed, &inserted, error))
    return FALSE;
  gh_agent_activity_model_committed(self, event, post_eose_relay, changed, inserted);
  return TRUE;
}
