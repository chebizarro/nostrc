#include "gh-conversation-store.h"
#include "gh-conversation-private.h"
#if GROUNDHOG_HAVE_MESSAGE_POLICY
#include "gh-store.h"
#endif

#include <string.h>

enum { GROUP_NIP29, GROUP_MLS, N_GROUP_BACKENDS };

typedef struct {
  GhConversationDelegate delegate;
  gpointer data;
  GDestroyNotify destroy;
  gboolean set;
} GroupDelegate;

struct _GhConversationStore {
  GObject parent_instance;
  gchar *account;
  GPtrArray *conversations; /* GhConversation, in store order */
  GHashTable *rooms;        /* room id (owned by the conversation) -> conversation */
  GHashTable *messages;     /* rumor id (owned by the message) -> conversation */
  GhConversationDelegate delegate;
  gpointer delegate_data;
  GDestroyNotify delegate_destroy;
  gboolean has_delegate;
  GhMessagePolicy *policy;
  GhAgentActivityModel *activity;
  gboolean visibility_updating;
  gboolean restoring_visibility;
  GHashTable *explicit_rooms;
  GPtrArray *epoch_arrivals; /* included arrivals, never restored history */
  /* Group rooms: their backend's own delegate, never the main one
   * (index GROUP_NIP29: NIP-29, G20a; GROUP_MLS: MLS, qp24.13). */
  GroupDelegate groups[N_GROUP_BACKENDS];
  /* Arrival numbers for messages no delegate numbers (nostrc-qp24.75). */
  guint64 next_seq;
  guint64 binding_generation;
};

enum { SIGNAL_MESSAGE_ADDED, SIGNAL_MESSAGE_COMMITTED, SIGNAL_POLICY_CHANGED, SIGNAL_VISIBILITY_CHANGED, N_SIGNALS };
static guint signals[N_SIGNALS];

enum { PROP_0, PROP_ACCOUNT, PROP_VISIBILITY_UPDATING, N_PROPS };
static GParamSpec *props[N_PROPS];

static void gh_conversation_store_list_model_init(GListModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(GhConversationStore, gh_conversation_store, G_TYPE_OBJECT,
  G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, gh_conversation_store_list_model_init))

static GType
list_get_item_type(GListModel *model)
{
  (void)model;
  return GH_TYPE_CONVERSATION;
}

static guint
list_get_n_items(GListModel *model)
{
  return GH_CONVERSATION_STORE(model)->conversations->len;
}

static gpointer
list_get_item(GListModel *model, guint position)
{
  GhConversationStore *self = GH_CONVERSATION_STORE(model);
  if (position >= self->conversations->len)
    return NULL;
  return g_object_ref(g_ptr_array_index(self->conversations, position));
}

static void
gh_conversation_store_list_model_init(GListModelInterface *iface)
{
  iface->get_item_type = list_get_item_type;
  iface->get_n_items = list_get_n_items;
  iface->get_item = list_get_item;
}

/* Pinned first, in pin order (nostrc-qp24.86); then newest activity first;
 * the room id makes the order total. */
static gint
store_compare(GhConversation *a, GhConversation *b)
{
  gint64 pa = gh_conversation_get_pinned_rank(a);
  gint64 pb = gh_conversation_get_pinned_rank(b);
  if ((pa > 0) != (pb > 0))
    return pa > 0 ? -1 : 1;
  if (pa != pb)
    return pa < pb ? -1 : 1;
  gint64 la = gh_conversation_get_last_activity(a);
  gint64 lb = gh_conversation_get_last_activity(b);
  if (la != lb)
    return la > lb ? -1 : 1;
  return strcmp(gh_conversation_get_room_id(a), gh_conversation_get_room_id(b));
}

static guint
insertion_point(GhConversationStore *self, GhConversation *conversation)
{
  guint low = 0, high = self->conversations->len;
  while (low < high) {
    guint mid = low + (high - low) / 2;
    if (store_compare(g_ptr_array_index(self->conversations, mid), conversation) < 0)
      low = mid + 1;
    else
      high = mid;
  }
  return low;
}

GhConversationStore *
gh_conversation_store_new(void)
{
  return g_object_new(GH_TYPE_CONVERSATION_STORE, NULL);
}

static void
clear_delegate(GhConversationStore *self)
{
  gpointer data = self->delegate_data;
  GDestroyNotify destroy = self->delegate_destroy;
  self->binding_generation++;
  memset(&self->delegate, 0, sizeof self->delegate);
  self->delegate_data = NULL;
  self->delegate_destroy = NULL;
  self->has_delegate = FALSE;
  if (self->policy) {
    g_signal_handlers_disconnect_by_data(self->policy, self);
#if GROUNDHOG_HAVE_MESSAGE_POLICY
    gh_message_policy_set_model(self->policy, NULL);
#endif
    g_clear_object(&self->policy);
  }
  if (destroy)
    destroy(data);
}

static void
clear_group_delegate(GhConversationStore *self, guint group)
{
  GroupDelegate *slot = &self->groups[group];
  gpointer data = slot->data;
  GDestroyNotify destroy = slot->destroy;
  gboolean activity = group == GROUP_MLS && slot->set && slot->delegate.activity;
  self->binding_generation++;
  memset(slot, 0, sizeof *slot);
  if (activity)
    gh_agent_activity_model_bind_mls(self->activity, NULL, NULL);
  if (destroy)
    destroy(data);
}

static void
clear_group_delegates(GhConversationStore *self)
{
  for (guint i = 0; i < N_GROUP_BACKENDS; i++)
    clear_group_delegate(self, i);
}

/* The group slot of backend, or -1 for NIP-17. */
static gint
group_of(GhConversationBackend backend)
{
  return backend == GH_CONVERSATION_BACKEND_NIP29 ? GROUP_NIP29
       : backend == GH_CONVERSATION_BACKEND_MLS ? GROUP_MLS
       : -1;
}

static GhConversationBackend
backend_of_message(GhMessage *message)
{
  return gh_message_is_nip29(message) ? GH_CONVERSATION_BACKEND_NIP29
       : gh_message_is_mls(message) ? GH_CONVERSATION_BACKEND_MLS
       : GH_CONVERSATION_BACKEND_NIP17;
}

/* The delegate that persists a room of backend (NULL: memory only). Group
 * rooms never reach the main (NIP-17) delegate. */
static const GhConversationDelegate *
delegate_for(GhConversationStore *self, GhConversationBackend backend, gpointer *data)
{
  gint group = group_of(backend);
  if (group >= 0) {
    *data = self->groups[group].data;
    return self->groups[group].set ? &self->groups[group].delegate : NULL;
  }
  *data = self->delegate_data;
  return self->has_delegate ? &self->delegate : NULL;
}

void
gh_conversation_store_load_departures(GhConversationStore *self, GhConversation *conversation,
                                      gint64 first, gint64 last, GhConversationDeparturesDone done,
                                      gpointer data, GDestroyNotify destroy)
{
  gpointer delegate_data = NULL;
  const GhConversationDelegate *delegate =
    delegate_for(self, gh_conversation_get_backend(conversation), &delegate_data);
  if (delegate && delegate->load_departures) {
    delegate->load_departures(delegate_data, gh_conversation_get_room_id(conversation),
                              first, last, done, data, destroy);
    return;
  }
  done(NULL, NULL, data);
  destroy(data);
}


static void
detach_conversations(GPtrArray *conversations)
{
  for (guint i = 0; conversations && i < conversations->len; i++)
    gh_conversation_set_store(g_ptr_array_index(conversations, i), NULL);
}

#if GROUNDHOG_HAVE_MESSAGE_POLICY
static void
policy_changed(GhMessagePolicy *policy, GhConversationStore *self)
{
  (void)policy;
  gh_agent_activity_model_invalidate(self->activity, NULL);
  g_signal_emit(self, signals[SIGNAL_POLICY_CHANGED], 0);
}
#endif

void
gh_conversation_store_set_account(GhConversationStore *self, const gchar *account_pubkey,
                                  const GhConversationDelegate *delegate,
                                  gpointer delegate_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_CONVERSATION_STORE(self));
  g_return_if_fail(!delegate || (delegate->has_wrap && delegate->has_rumor && delegate->admit));
  g_return_if_fail(!delegate || !delegate->is_blocked == !delegate->unblock);
#if !GROUNDHOG_HAVE_MESSAGE_POLICY
  g_return_if_fail(!delegate || !delegate->policy);
#endif
  g_autoptr(GhMessagePolicy) policy = delegate && delegate->policy ? g_object_ref(delegate->policy) : NULL;
  const GhAgentActivityStorage *activity = delegate ? delegate->activity : NULL;
  if (activity != self->delegate.activity || delegate_data != self->delegate_data ||
      g_strcmp0(self->account, account_pubkey))
    gh_agent_activity_model_bind(self->activity, activity, delegate_data);
  clear_delegate(self);
  self->policy = g_steal_pointer(&policy);
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  if (self->policy) {
    gh_message_policy_set_model(self->policy, self);
    g_signal_connect(self->policy, "changed", G_CALLBACK(policy_changed), self);
  }
#endif
  if (delegate) {
    self->delegate = *delegate;
    self->delegate_data = delegate_data;
    self->delegate_destroy = destroy;
    self->has_delegate = TRUE;
  } else if (destroy) {
    destroy(delegate_data);
  }
  if (g_strcmp0(self->account, account_pubkey) == 0) {
    g_signal_emit(self, signals[SIGNAL_POLICY_CHANGED], 0);
    return;
  }
  self->visibility_updating = FALSE;
  g_ptr_array_set_size(self->epoch_arrivals, 0);
  g_hash_table_remove_all(self->explicit_rooms);
  clear_group_delegates(self);
  guint removed = self->conversations->len;
  g_hash_table_remove_all(self->messages);
  g_hash_table_remove_all(self->rooms);
  g_free(self->account);
  self->account = g_strdup(account_pubkey);
  /* Keep the objects alive until the removal is announced. */
  g_autoptr(GPtrArray) old = g_steal_pointer(&self->conversations);
  detach_conversations(old);
  self->conversations = g_ptr_array_new_with_free_func(g_object_unref);
  if (removed)
    g_list_model_items_changed(G_LIST_MODEL(self), 0, removed, 0);
  /* After the removal: a listener sees the new account's (empty) model. */
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_ACCOUNT]);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_VISIBILITY_UPDATING]);
  g_signal_emit(self, signals[SIGNAL_POLICY_CHANGED], 0);
}

const gchar *
gh_conversation_store_get_account(GhConversationStore *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), NULL);
  return self->account;
}

/* Lists a new room at its place in the store order. */
static void
list_new(GhConversationStore *self, GhConversation *conversation)
{
  g_hash_table_insert(self->rooms, (gpointer)gh_conversation_get_room_id(conversation),
                      conversation);
  gh_conversation_set_store(conversation, self);
  gh_conversation_set_visibility_updating(conversation, self->visibility_updating);
  g_object_ref(conversation);
  guint position = insertion_point(self, conversation);
  g_ptr_array_insert(self->conversations, position, conversation);
  g_list_model_items_changed(G_LIST_MODEL(self), position, 0, 1);
}

/* Moves a listed room (which was at old_position) to its new place. */
static void
reposition(GhConversationStore *self, GhConversation *conversation, guint old_position)
{
  g_ptr_array_steal_index(self->conversations, old_position);
  guint position = insertion_point(self, conversation);
  g_ptr_array_insert(self->conversations, position, conversation);
  if (old_position != position) {
    guint first = MIN(old_position, position);
    guint span = MAX(old_position, position) - first + 1;
    g_list_model_items_changed(G_LIST_MODEL(self), first, span, span);
  }
}

static gboolean
indexed_in_room(gpointer key, gpointer value, gpointer user_data)
{
  (void)key;
  return value == user_data;
}

void
gh_conversation_store_reindex_window(GhConversationStore *self,
                                          GhConversation *conversation)
{
  g_return_if_fail(GH_IS_CONVERSATION_STORE(self));
  g_return_if_fail(GH_IS_CONVERSATION(conversation));
  g_hash_table_foreach_remove(self->messages, indexed_in_room, conversation);
  guint n = g_list_model_get_n_items(G_LIST_MODEL(conversation));
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(conversation), i);
    g_hash_table_insert(self->messages, g_strdup(gh_message_get_rumor_id(message)),
                        conversation);
  }
}

static void
index_messages(GhConversationStore *self, GhConversation *conversation)
{
  gh_conversation_store_reindex_window(self, conversation);
}

/* A durable delegate's unread count is authoritative (it also counts the
 * room's unloaded history). */
static void
sync_unread(GhConversation *conversation, const GhConversationCommit *commit)
{
  if (conversation && commit->unread >= 0)
    gh_conversation_sync_unread(conversation, (guint)MIN(commit->unread, (gint64)G_MAXUINT));
}

gboolean
gh_conversation_store_classify(GhConversationStore *self, GhMessage *message,
                               GhMessageDisposition *disposition, GError **error)
{
  *disposition = GH_MESSAGE_INCLUDE;
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  if (self->policy)
    return gh_message_policy_classify(self->policy, message, disposition, error);
#else
  (void)self;
  (void)message;
  (void)error;
#endif
  return TRUE;
}

static gboolean
binding_is_current(GhConversationStore *self, guint64 generation, GError **error)
{
  if (generation == self->binding_generation)
    return TRUE;
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                      "The conversation store binding changed during admission");
  return FALSE;
}

/* Publish a successful commit into the current model. No delegate admission
 * or seen-set lookup belongs here. Room and message pointers are looked up
 * after the binding fence, not carried over from before persistence. */
static GhConversationAddResult
apply_admission(GhConversationStore *self, guint64 generation, GhMessage *message,
                const gchar *wrap_id, GhMessageDisposition disposition,
                gboolean previously_seen, GhConversationCommit commit, GError **error)
{
  if (!binding_is_current(self, generation, error))
    return GH_CONVERSATION_ADD_FAILED;
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  if (self->policy && disposition != GH_MESSAGE_DROP) {
    g_autoptr(GhMessagePolicy) policy = g_object_ref(self->policy);
    gh_message_policy_committed(policy, message);
    if (!binding_is_current(self, generation, error))
      return GH_CONVERSATION_ADD_FAILED;
  }
#endif
  const gchar *rumor_id = gh_message_get_rumor_id(message);
  GhConversation *conversation = g_hash_table_lookup(self->rooms, gh_message_get_room_id(message));
  gboolean buzz = gh_message_is_buzz(message);
  gboolean historical = gh_message_is_buzz_history(message);
  GhMessage *existing = buzz
    ? (conversation ? gh_conversation_lookup_message(conversation, rumor_id) : NULL)
    : gh_conversation_store_lookup_message(self, rumor_id);
  gpointer delegate_data = NULL;
  const GhConversationDelegate *delegate =
    delegate_for(self, backend_of_message(message), &delegate_data);
  /* A verified pending Workspace deletion or a reclassified body can hide
   * an already-listed local echo. Remove it only in the scoped room. */
  if (buzz && existing && commit.hidden) {
    gh_conversation_store_remove_room_message(self, gh_message_get_room_id(message), rumor_id);
    sync_unread(conversation, &commit);
    return GH_CONVERSATION_ADD_HIDDEN;
  }
  /* A hidden duplicate must not merge provenance or revive a loaded item. */
  if (disposition != GH_MESSAGE_INCLUDE && commit.hidden)
    return GH_CONVERSATION_ADD_HIDDEN;
  if (existing || previously_seen || (wrap_id && commit.duplicate)) {
    if (existing && buzz && !commit.hidden)
      gh_message_confirm_buzz_echo(existing, message);
    if (existing)
      for (const gchar *const *url = gh_message_get_relays(message); *url; url++)
        gh_message_add_relay(existing, *url);
    sync_unread(conversation, &commit);
    return GH_CONVERSATION_ADD_DUPLICATE;
  }
  if (commit.hidden)
    return GH_CONVERSATION_ADD_HIDDEN;
  /* Its place in the room's arrival order: the durable one, else ours. */
  gh_message_set_seq(message, commit.seq >= 0 ? (guint64)commit.seq : ++self->next_seq);
  if (self->visibility_updating) {
    if (!historical) {
      g_ptr_array_add(self->epoch_arrivals, g_object_ref(message));
      g_signal_emit(self, signals[SIGNAL_MESSAGE_COMMITTED], 0, message);
    }
    return GH_CONVERSATION_ADD_NEW; /* the finishing epoch restores it */
  }
  if (conversation && gh_conversation_get_has_newer(conversation) &&
      gh_message_is_self(message) && wrap_id == NULL && delegate &&
      delegate->reset_latest) {
    g_autoptr(GError) reset_error = NULL;
    if (delegate->reset_latest(delegate_data, conversation, &reset_error)) {
      sync_unread(conversation, &commit);
      g_signal_emit(self, signals[SIGNAL_MESSAGE_ADDED], 0, conversation, message);
      g_signal_emit(self, signals[SIGNAL_MESSAGE_COMMITTED], 0, message);
      return GH_CONVERSATION_ADD_NEW;
    }
    g_warning("Groundhog could not show the latest page after sending: %s",
              reset_error ? reset_error->message : "no message storage is available");
  }
  if (conversation && gh_conversation_is_older_history(conversation, message)) {
    gh_conversation_add_older_history(conversation, message, wrap_id != NULL && !historical);
    sync_unread(conversation, &commit);
    if (!historical)
      g_signal_emit(self, signals[SIGNAL_MESSAGE_COMMITTED], 0, message);
    return GH_CONVERSATION_ADD_NEW;
  }
  gint64 edge_at = 0;
  const gchar *edge_id = NULL;
  if (conversation && gh_conversation_get_has_newer(conversation) &&
      gh_conversation_get_newer_cursor(conversation, &edge_at, &edge_id) &&
      (gh_message_get_created_at(message) > edge_at ||
       (gh_message_get_created_at(message) == edge_at &&
        g_strcmp0(gh_message_get_rumor_id(message), edge_id) > 0))) {
    gh_conversation_add_newer_history(conversation, message, wrap_id != NULL && !historical);
    sync_unread(conversation, &commit);
    if (!historical)
      g_signal_emit(self, signals[SIGNAL_MESSAGE_COMMITTED], 0, message);
    return GH_CONVERSATION_ADD_NEW;
  }

  g_autoptr(GhConversation) created = NULL;
  guint old_position = G_MAXUINT;
  if (!conversation) {
    created = gh_conversation_new_for_message(message);
    conversation = created;
  } else {
    g_ptr_array_find(self->conversations, conversation, &old_position);
  }
  if (delegate && delegate->reset_latest)
    gh_conversation_window_enable(conversation);
  /* The room updates (and notifies) while the store still lists it where it
   * was; only then does it move to its new position. */
  if (!gh_conversation_insert(conversation, message, wrap_id != NULL && !historical)) {
    /* Unreachable: the room id and account match and the rumor id is new. */
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Conversation refused a new message");
    return GH_CONVERSATION_ADD_REJECTED;
  }
  sync_unread(conversation, &commit);
  g_hash_table_insert(self->messages, g_strdup(rumor_id), conversation);
  if (created)
    list_new(self, conversation);
  else
    reposition(self, conversation, old_position);
  if (!historical) {
    g_signal_emit(self, signals[SIGNAL_MESSAGE_ADDED], 0, conversation, message);
    g_signal_emit(self, signals[SIGNAL_MESSAGE_COMMITTED], 0, message);
  }
  return GH_CONVERSATION_ADD_NEW;
}

GhConversationAddResult
gh_conversation_store_admit(GhConversationStore *self, GhMessage *message,
                            const gchar *wrap_id, GError **error)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), GH_CONVERSATION_ADD_REJECTED);
  g_return_val_if_fail(GH_IS_MESSAGE(message), GH_CONVERSATION_ADD_REJECTED);
  if (!self->account || g_strcmp0(gh_message_get_account(message), self->account) != 0) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "Message belongs to another account");
    return GH_CONVERSATION_ADD_REJECTED;
  }
  GhMessageDisposition disposition = GH_MESSAGE_INCLUDE;
  if (!gh_conversation_store_classify(self, message, &disposition, error))
    return GH_CONVERSATION_ADD_FAILED;
  guint64 generation = self->binding_generation;
  gpointer delegate_data = NULL;
  const GhConversationDelegate *delegate =
    delegate_for(self, backend_of_message(message), &delegate_data);
  /* A relay can redeliver a committed rumor outside the loaded model.
   * Check prior persistence before recording this delivery's wrap. */
  gboolean previously_seen = !gh_message_is_buzz(message) && wrap_id && delegate &&
    !gh_conversation_store_lookup_message(self, gh_message_get_rumor_id(message)) &&
    delegate->has_rumor(delegate_data, gh_message_get_rumor_id(message));
  GhConversationCommit commit = { .unread = -1, .seq = -1 };
  if (!wrap_id && gh_message_is_self(message)) {
    GhConversation *room = g_hash_table_lookup(self->rooms, gh_message_get_room_id(message));
    commit.keep_read = room && gh_conversation_get_unread_older(room) > 0;
  }
  const GhMessagePolicyClassifier *classifier = NULL;
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  g_autoptr(GhMessagePolicyClassifier) captured = NULL;
  if (delegate && self->policy && gh_message_is_buzz(message) && gh_message_is_signed(message)) {
    captured = gh_message_policy_capture_classifier(self->policy);
    classifier = captured;
  }
#endif
  if (delegate && !delegate->admit(delegate_data, message, wrap_id, disposition, classifier, &commit,
                                   error))
    return GH_CONVERSATION_ADD_FAILED;
  if (!delegate && disposition != GH_MESSAGE_INCLUDE)
    commit.hidden = TRUE;
  return apply_admission(self, generation, message, wrap_id, disposition, previously_seen, commit,
                         error);
}

GhConversationAdmission *
gh_conversation_admission_capture(GhConversationStore *self, gboolean capture_policy)
{
  GhConversationAdmission *admission = g_new0(GhConversationAdmission, 1);
  g_weak_ref_init(&admission->model, self);
  admission->generation = self->binding_generation;
  admission->disposition = GH_MESSAGE_INCLUDE;
  admission->commit = (GhConversationCommit){ .unread = -1, .seq = -1 };
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  if (self->policy && capture_policy)
    admission->classifier = gh_message_policy_capture_classifier(self->policy);
#else
  (void)capture_policy;
#endif
  return admission;
}

gboolean
gh_conversation_admission_classify(GhConversationAdmission *admission, GError **error)
{
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  if (admission->classifier)
    return gh_message_policy_classifier_classify(admission->classifier, admission->message,
                                                 &admission->disposition, error);
#else
  (void)admission;
  (void)error;
#endif
  return TRUE;
}

void
gh_conversation_admission_free(gpointer data)
{
  GhConversationAdmission *admission = data;
  g_weak_ref_clear(&admission->model);
  g_clear_object(&admission->message);
  g_free(admission->wrap_id);
  g_clear_object(&admission->cancellable);
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  g_clear_pointer(&admission->classifier, gh_message_policy_classifier_free);
#endif
  if (admission->destroy)
    admission->destroy(admission->data);
  g_free(admission);
}

void
gh_conversation_admission_done(gpointer data, const GError *error)
{
  GhConversationAdmission *admission = data;
  g_autoptr(GhConversationStore) self = g_weak_ref_get(&admission->model);
  g_autoptr(GError) local_error = NULL;
  GhConversationAddResult result = GH_CONVERSATION_ADD_FAILED;
  if (!error && admission->can_publish && !admission->can_publish(admission->data))
    g_set_error_literal(&local_error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "The room binding changed during admission");
  if (!error && !local_error && self)
    result = apply_admission(self, admission->generation, admission->message,
                             admission->wrap_id, admission->disposition, FALSE,
                             admission->commit, &local_error);
  admission->done(admission->message, admission->wrap_id, result,
                  error ? error : local_error, admission->data);
}

void
gh_conversation_store_admit_inbound(GhConversationStore *self, GhMessage *message,
                                    const gchar *wrap_id, GCancellable *cancellable,
                                    gboolean (*can_publish)(gpointer data),
                                    GhConversationAdmissionDone done, gpointer data,
                                    GDestroyNotify destroy)
{
  g_autoptr(GError) error = NULL;
  gpointer delegate_data = NULL;
  const GhConversationDelegate *delegate =
    delegate_for(self, backend_of_message(message), &delegate_data);
  GhConversationAddResult result = GH_CONVERSATION_ADD_FAILED;
  if (delegate && delegate->submit_admission && self->account &&
      g_strcmp0(gh_message_get_account(message), self->account) == 0) {
    GhMessageDisposition disposition;
    if (!gh_conversation_store_classify(self, message, &disposition, &error))
      goto finished;
    GhConversationAdmission *admission = gh_conversation_admission_capture(self,
      gh_message_is_buzz(message) && gh_message_is_signed(message));
    admission->message = g_object_ref(message);
    admission->wrap_id = g_strdup(wrap_id);
    admission->disposition = disposition;
    admission->cancellable = cancellable ? g_object_ref(cancellable) : NULL;
    admission->can_publish = can_publish;
    admission->done = done;
    admission->data = data;
    admission->destroy = destroy;
    if (delegate->submit_admission(delegate_data, admission))
      return;
    admission->destroy = NULL;
    gh_conversation_admission_free(admission);
  }
  result = gh_conversation_store_admit(self, message, wrap_id, &error);
finished:
  done(message, wrap_id, result, error, data);
  if (destroy)
    destroy(data);
}

GhConversationAddResult
gh_conversation_store_add_message(GhConversationStore *self, GhMessage *message,
                                  GError **error)
{
  return gh_conversation_store_admit(self, message, NULL, error);
}

gboolean
gh_conversation_store_has_wrap(GhConversationStore *self, const gchar *wrap_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), FALSE);
  return wrap_id && self->has_delegate &&
         self->delegate.has_wrap(self->delegate_data, wrap_id);
}

gboolean
gh_conversation_store_has_rejected(GhConversationStore *self, const gchar *wrap_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), FALSE);
  return wrap_id && self->has_delegate && self->delegate.has_rejected &&
         self->delegate.has_rejected(self->delegate_data, wrap_id);
}

gboolean
gh_conversation_store_record_rejected(GhConversationStore *self, const gchar *wrap_id,
                                      GError **error)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), FALSE);
  g_return_val_if_fail(wrap_id != NULL, FALSE);
  if (!self->has_delegate || !self->delegate.add_rejected)
    return TRUE;
  return self->delegate.add_rejected(self->delegate_data, wrap_id, error);
}

gboolean
gh_conversation_store_has_message(GhConversationStore *self, const gchar *rumor_id)
{
  return gh_conversation_store_lookup_message(self, rumor_id) != NULL;
}

GhMessage *
gh_conversation_store_lookup_message(GhConversationStore *self, const gchar *rumor_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), NULL);
  GhConversation *conversation = rumor_id ? g_hash_table_lookup(self->messages, rumor_id) : NULL;
  return conversation ? gh_conversation_lookup_message(conversation, rumor_id) : NULL;
}

GhConversation *
gh_conversation_store_lookup(GhConversationStore *self, const gchar *room_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), NULL);
  return room_id ? g_hash_table_lookup(self->rooms, room_id) : NULL;
}

/* ---- Conversation hooks and the durable restore seam (private) ------------ */

void
gh_conversation_store_persist_read(GhConversationStore *self, GhConversation *conversation,
                                   GhMessage *last_read)
{
  g_return_if_fail(GH_IS_CONVERSATION_STORE(self));
  gpointer data = NULL;
  const GhConversationDelegate *delegate = delegate_for(self,
    gh_conversation_get_backend(conversation), &data);
  if (!delegate || !delegate->mark_read)
    return;
  g_autoptr(GError) error = NULL;
  if (!delegate->mark_read(data, conversation, last_read, &error))
    g_warning("Groundhog could not save the read position of a conversation: %s",
              error ? error->message : "unknown error");
}

void
gh_conversation_store_persist_accept(GhConversationStore *self, GhConversation *conversation)
{
  g_return_if_fail(GH_IS_CONVERSATION_STORE(self));
  gpointer data = NULL;
  const GhConversationDelegate *delegate = delegate_for(self,
    gh_conversation_get_backend(conversation), &data);
  if (!delegate || !delegate->accept)
    return;
  g_autoptr(GError) error = NULL;
  if (!delegate->accept(data, conversation, &error))
    g_warning("Groundhog could not save an accepted message request: %s",
              error ? error->message : "unknown error");
}

void
gh_conversation_store_persist_unread(GhConversationStore *self, GhConversation *conversation,
                                     GhMessage *first_unread)
{
  g_return_if_fail(GH_IS_CONVERSATION_STORE(self));
  gpointer data = NULL;
  const GhConversationDelegate *delegate = delegate_for(self,
    gh_conversation_get_backend(conversation), &data);
  if (!delegate || !delegate->mark_unread)
    return;
  g_autoptr(GError) error = NULL;
  if (!delegate->mark_unread(data, conversation, first_unread, &error))
    g_warning("Groundhog could not save a conversation marked unread: %s",
              error ? error->message : "unknown error");
}

void
gh_conversation_store_pin(GhConversationStore *self, GhConversation *conversation, gint64 rank)
{
  g_return_if_fail(GH_IS_CONVERSATION_STORE(self));
  g_return_if_fail(GH_IS_CONVERSATION(conversation));
  guint position = 0;
  if (!g_ptr_array_find(self->conversations, conversation, &position))
    return;
  gh_conversation_set_pinned_rank(conversation, rank);
  /* Announced even where it stays: the list's sections follow "pinned". */
  g_ptr_array_steal_index(self->conversations, position);
  guint at = insertion_point(self, conversation);
  g_ptr_array_insert(self->conversations, at, conversation);
  guint first = MIN(position, at);
  guint span = MAX(position, at) - first + 1;
  g_list_model_items_changed(G_LIST_MODEL(self), first, span, span);
}

GhConversation *
gh_conversation_store_restore(GhConversationStore *self, const gchar *room_id,
                              GPtrArray *messages, const GhConversationState *state)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), NULL);
  g_return_val_if_fail(room_id != NULL, NULL);
  g_return_val_if_fail(state != NULL, NULL);
  if (!self->account)
    return NULL;
  GhConversation *conversation = g_hash_table_lookup(self->rooms, room_id);
  if (conversation) {
    guint old_position = G_MAXUINT;
    g_ptr_array_find(self->conversations, conversation, &old_position);
    gh_conversation_restore(conversation, messages, state);
    index_messages(self, conversation);
    reposition(self, conversation, old_position);
    return conversation;
  }
  GhMessage *first = NULL;
  for (guint i = 0; messages && i < messages->len && !first; i++) {
    GhMessage *message = g_ptr_array_index(messages, i);
    if (g_strcmp0(gh_message_get_room_id(message), room_id) == 0 &&
        g_strcmp0(gh_message_get_account(message), self->account) == 0 &&
        !g_hash_table_contains(self->messages, gh_message_get_rumor_id(message)))
      first = message;
  }
  if (!first)
    return NULL;
  g_autoptr(GhConversation) created = gh_conversation_new_for_message(first);
  gh_conversation_restore(created, messages, state);
  index_messages(self, created);
  list_new(self, created);
  return created;
}

void
gh_conversation_store_restore_empty(GhConversationStore *self, GhConversation *conversation)
{
  if (!gh_conversation_store_lookup(self, gh_conversation_get_room_id(conversation)))
    list_new(self, conversation);
}

static gint
compare_members(gconstpointer a, gconstpointer b)
{
  return strcmp(*(const gchar *const *)a, *(const gchar *const *)b);
}

static gboolean
is_pubkey(const gchar *value)
{
  if (!value || strlen(value) != 64)
    return FALSE;
  for (guint i = 0; i < 64; i++)
    if (!g_ascii_isxdigit(value[i]))
      return FALSE;
  return TRUE;
}

/* The room id of the account with peers (see open_room), its sorted
 * members (NULL-terminated) in *out_members; NULL with error. */
static gchar *
peers_room_id(GhConversationStore *self, const gchar *const *peers, GPtrArray **out_members,
              GError **error)
{
  if (!self->account) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED, "No account is active");
    return NULL;
  }
  g_autoptr(GPtrArray) members = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_add(members, g_strdup(self->account));
  for (guint i = 0; peers && peers[i]; i++) {
    if (!is_pubkey(peers[i])) {
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                          "A recipient is not a 64-character hex public key");
      return NULL;
    }
    g_autofree gchar *pubkey = g_ascii_strdown(peers[i], -1);
    if (!g_ptr_array_find_with_equal_func(members, pubkey, g_str_equal, NULL))
      g_ptr_array_add(members, g_steal_pointer(&pubkey));
  }
  if (members->len - 1 > GH_CONVERSATION_MAX_PEERS) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                "A private conversation has at most %d other people", GH_CONVERSATION_MAX_PEERS);
    return NULL;
  }
  g_ptr_array_sort(members, compare_members);
  g_ptr_array_add(members, NULL);
  gchar *room_id = g_strjoinv(",", (gchar **)members->pdata);
  if (out_members)
    *out_members = g_steal_pointer(&members);
  return room_id;
}

/* A room the delegate keeps blocked, which the model does not list. */
static gboolean
room_is_blocked(GhConversationStore *self, const gchar *room_id)
{
  return self->has_delegate && self->delegate.is_blocked &&
         !g_hash_table_contains(self->rooms, room_id) &&
         self->delegate.is_blocked(self->delegate_data, room_id);
}

gboolean
gh_conversation_store_is_blocked(GhConversationStore *self, const gchar *const *peers)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), FALSE);
  g_autofree gchar *room_id = peers_room_id(self, peers, NULL, NULL);
  return room_id && room_is_blocked(self, room_id);
}

GhConversation *
gh_conversation_store_open_room(GhConversationStore *self, const gchar *const *peers,
                                GError **error)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), NULL);
  g_autoptr(GPtrArray) members = NULL;
  g_autofree gchar *room_id = peers_room_id(self, peers, &members, error);
  if (!room_id)
    return NULL;
  g_hash_table_add(self->explicit_rooms, g_strdup(room_id));
  /* Starting a conversation with someone blocked unblocks it, with the
   * history it kept (G18); the delegate lists that through restore. */
  if (room_is_blocked(self, room_id) &&
      !self->delegate.unblock(self->delegate_data, room_id, error))
    return NULL;
  GhConversation *conversation = g_hash_table_lookup(self->rooms, room_id);
  if (conversation) {
    gh_conversation_accept(conversation);
    return conversation;
  }
  g_autoptr(GhConversation) created =
    gh_conversation_new_for_room(self->account, (const gchar *const *)members->pdata,
                                 g_get_real_time() / G_USEC_PER_SEC);
  list_new(self, created);
  return created; /* the store holds it */
}

typedef struct {
  gchar *id;
  GPtrArray *members;
  guint64 generation;
  gboolean probe;
} OpenRoom;

static void
open_room_free(gpointer data)
{
  OpenRoom *open = data;
  g_free(open->id);
  g_ptr_array_unref(open->members);
  g_free(open);
}

void
gh_conversation_store_complete_open(GTask *task, gboolean blocked, GhConversation *restored,
                                    const GError *error)
{
  GhConversationStore *self = g_task_get_source_object(task);
  OpenRoom *open = g_task_get_task_data(task);
  if (g_task_return_error_if_cancelled(task))
    return;
  if (self->binding_generation != open->generation ||
      (!open->probe && self->visibility_updating)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conversation binding changed");
    return;
  }
  if (error) {
    g_task_return_error(task, g_error_copy(error));
    return;
  }
  if (open->probe) {
    g_task_return_boolean(task, blocked);
    return;
  }

  g_hash_table_add(self->explicit_rooms, g_strdup(open->id));
  GhConversation *room = gh_conversation_store_lookup(self, open->id);
  if (!room) {
    g_autoptr(GhConversation) created = restored ? g_object_ref(restored) :
      gh_conversation_new_for_room(self->account, (const gchar *const *)open->members->pdata,
                                   g_get_real_time() / G_USEC_PER_SEC);
    index_messages(self, created);
    list_new(self, created);
  } else {
    g_autoptr(GhConversation) keep = g_object_ref(room);
    gh_conversation_accept_committed(keep);
  }
  if (self->binding_generation == open->generation && !self->visibility_updating) {
    room = gh_conversation_store_lookup(self, open->id);
    if (room) {
      g_task_return_pointer(task, g_object_ref(room), g_object_unref);
      return;
    }
  }
  g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conversation binding changed");
}

static void
request_open_room(GhConversationStore *self, const gchar *const *peers, gboolean probe,
                  GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) members = NULL;
  g_autofree gchar *id = peers_room_id(self, peers, &members, &error);
  if (!id) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  if (g_task_return_error_if_cancelled(task))
    return;
  if (!probe && self->visibility_updating) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING, "History is being refreshed");
    return;
  }
  OpenRoom *open = g_new0(OpenRoom, 1);
  open->id = g_steal_pointer(&id);
  open->members = g_steal_pointer(&members);
  open->generation = self->binding_generation;
  open->probe = probe;
  g_task_set_task_data(task, open, open_room_free);
  GhConversation *room = gh_conversation_store_lookup(self, open->id);
  if (room && (probe || !gh_conversation_get_is_request(room))) {
    gh_conversation_store_complete_open(task, FALSE, NULL, NULL);
    return;
  }
  if (self->has_delegate && self->delegate.submit_open &&
      self->delegate.submit_open(self->delegate_data, open->id, probe, !room, task))
    return;
  if (probe) {
    gh_conversation_store_complete_open(task, room_is_blocked(self, open->id), NULL, NULL);
  } else {
    room = gh_conversation_store_open_room(self, peers, &error);
    if (room && open->generation == self->binding_generation)
      g_task_return_pointer(task, g_object_ref(room), g_object_unref);
    else if (error)
      g_task_return_error(task, g_steal_pointer(&error));
    else
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conversation binding changed");
  }
}

void
gh_conversation_store_open_room_async(GhConversationStore *self, const gchar *const *peers,
                                     GCancellable *cancel, GAsyncReadyCallback callback,
                                     gpointer data)
{
  request_open_room(self, peers, FALSE, cancel, callback, data);
}

GhConversation *
gh_conversation_store_open_room_finish(GhConversationStore *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  OpenRoom *open = g_task_get_task_data(G_TASK(result));
  g_autoptr(GhConversation) room = g_task_propagate_pointer(G_TASK(result), error);
  if (room && (!open || self->binding_generation != open->generation ||
               self->visibility_updating || gh_conversation_store_lookup(self, open->id) != room)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conversation binding changed");
    return NULL;
  }
  return g_steal_pointer(&room);
}

void
gh_conversation_store_is_blocked_async(GhConversationStore *self, const gchar *const *peers,
                                      GCancellable *cancel, GAsyncReadyCallback callback,
                                      gpointer data)
{
  request_open_room(self, peers, TRUE, cancel, callback, data);
}

gboolean
gh_conversation_store_is_blocked_finish(GhConversationStore *self, GAsyncResult *result,
                                       GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
  OpenRoom *open = g_task_get_task_data(G_TASK(result));
  if (open && self->binding_generation != open->generation) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Conversation binding changed");
    return FALSE;
  }
  return g_task_propagate_boolean(G_TASK(result), error);
}

gboolean
gh_conversation_store_remove(GhConversationStore *self, const gchar *room_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), FALSE);
  GhConversation *conversation = room_id ? g_hash_table_lookup(self->rooms, room_id) : NULL;
  guint position = 0;
  if (!conversation || !g_ptr_array_find(self->conversations, conversation, &position))
    return FALSE;
  guint n = g_list_model_get_n_items(G_LIST_MODEL(conversation));
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(conversation), i);
    g_hash_table_remove(self->messages, gh_message_get_rumor_id(message));
  }
  g_hash_table_remove(self->rooms, room_id);
  gh_conversation_set_store(conversation, NULL);
  /* Keep it alive until the removal is announced. */
  g_autoptr(GhConversation) removed = g_ptr_array_steal_index(self->conversations, position);
  g_list_model_items_changed(G_LIST_MODEL(self), position, 1, 0);
  return TRUE;
}

static gboolean
remove_room_message(GhConversationStore *self, GhConversation *conversation, const gchar *rumor_id)
{
  guint old_position = 0;
  if (!conversation || !g_ptr_array_find(self->conversations, conversation, &old_position))
    return FALSE;
  g_autofree gchar *id = g_strdup(rumor_id);
  if (g_hash_table_lookup(self->messages, id) == conversation)
    g_hash_table_remove(self->messages, id);
  /* As on insert: the room notifies where it is listed, then moves. */
  gh_conversation_remove(conversation, id);
  reposition(self, conversation, old_position);
  return TRUE;
}

gboolean
gh_conversation_store_remove_message(GhConversationStore *self, const gchar *rumor_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), FALSE);
  return remove_room_message(self, rumor_id ? g_hash_table_lookup(self->messages, rumor_id) : NULL, rumor_id);
}

gboolean
gh_conversation_store_remove_room_message(GhConversationStore *self, const gchar *room_id, const gchar *id)
{
  return remove_room_message(self, gh_conversation_store_lookup(self, room_id), id);
}

gboolean
gh_conversation_store_set_backend_delegate(GhConversationStore *self,
                                           GhConversationBackend backend,
                                           const gchar *account_pubkey,
                                           const GhConversationDelegate *delegate,
                                           gpointer delegate_data, GDestroyNotify destroy)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), FALSE);
  gint group = group_of(backend);
  g_return_val_if_fail(group >= 0, FALSE);
  g_return_val_if_fail(delegate && delegate->has_rumor && delegate->admit, FALSE);
  if (!self->account || g_strcmp0(self->account, account_pubkey) != 0) {
    if (destroy)
      destroy(delegate_data);
    return FALSE;
  }
  GroupDelegate *slot = &self->groups[group];
  GroupDelegate old = *slot;
  self->binding_generation++;
  *slot = (GroupDelegate){ .delegate = *delegate, .data = delegate_data, .destroy = destroy, .set = TRUE };
  if (group == GROUP_MLS)
    gh_agent_activity_model_bind_mls(self->activity, delegate->activity,
                                     delegate->activity ? delegate_data : NULL);
  if (old.destroy)
    old.destroy(old.data);
  return TRUE;
}

void
gh_conversation_store_clear_backend_delegate(GhConversationStore *self,
                                             GhConversationBackend backend,
                                             gpointer delegate_data)
{
  g_return_if_fail(GH_IS_CONVERSATION_STORE(self));
  gint group = group_of(backend);
  g_return_if_fail(group >= 0);
  if (self->groups[group].set && self->groups[group].data == delegate_data)
    clear_group_delegate(self, (guint)group);
}

GhConversation *
gh_conversation_store_ensure_group(GhConversationStore *self, const gchar *room_id,
                                   const gchar *name)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(self), NULL);
  gboolean nip29 = gh_message_nip29_room_split(room_id, NULL, NULL);
  if (!self->account || (!nip29 && !gh_message_mls_room_split(room_id, NULL)))
    return NULL;
  GhConversation *conversation = g_hash_table_lookup(self->rooms, room_id);
  if (!conversation) {
    g_autoptr(GhConversation) created = nip29 ? gh_conversation_new_nip29(self->account, room_id)
                                              : gh_conversation_new_mls(self->account, room_id);
    conversation = created;
    if (name)
      gh_conversation_set_name(conversation, name);
    list_new(self, conversation);
    return conversation;
  }
  if (name)
    gh_conversation_set_name(conversation, name);
  return conversation;
}

gboolean
gh_conversation_store_is_restoring_visibility(GhConversationStore *self)
{
  return self->restoring_visibility;
}

GhAgentActivityModel *
gh_conversation_store_get_activity(GhConversationStore *self)
{
  return self->activity;
}

GhMessagePolicy *
gh_conversation_store_get_policy(GhConversationStore *self)
{
  return self->policy;
}

gboolean
gh_conversation_store_get_visibility_updating(GhConversationStore *self)
{
  return self->visibility_updating;
}

void
gh_conversation_store_set_visibility_updating(GhConversationStore *self, gboolean updating)
{
  if (self->visibility_updating == !!updating)
    return;
  self->visibility_updating = !!updating;
  gh_agent_activity_model_set_visibility_updating(self->activity, updating);
  g_hash_table_remove_all(self->messages);
  for (guint i = 0; i < self->conversations->len; i++) {
    GhConversation *conversation = self->conversations->pdata[i];
    gh_conversation_set_visibility_updating(conversation, updating);
    if (!updating)
      index_messages(self, conversation);
  }
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_VISIBILITY_UPDATING]);
  if (!updating) {
    g_autoptr(GPtrArray) arrivals = self->epoch_arrivals;
    self->epoch_arrivals = g_ptr_array_new_with_free_func(g_object_unref);
    for (guint i = 0; i < arrivals->len; i++) {
      GhMessage *message = arrivals->pdata[i];
#if GROUNDHOG_HAVE_MESSAGE_POLICY
      GhMessageDisposition disposition = GH_MESSAGE_INCLUDE;
      if (self->policy && (!gh_message_policy_classify(self->policy, message, &disposition, NULL) ||
                          disposition != GH_MESSAGE_INCLUDE))
        continue;
#endif
      GhConversation *conversation = gh_conversation_store_lookup(self, gh_message_get_room_id(message));
      if (conversation)
        g_signal_emit(self, signals[SIGNAL_MESSAGE_ADDED], 0, conversation, message);
    }
  }
}

gboolean
gh_conversation_store_refresh_visibility(GhConversationStore *self, GError **error)
{
  self->restoring_visibility = TRUE;
  /* Hold callbacks/data across reattachment of the same delegate. */
  if (self->has_delegate && self->delegate.reload &&
      !self->delegate.reload(self->delegate_data, self, error)) {
    self->restoring_visibility = FALSE;
    return FALSE;
  }
  for (guint i = 0; i < N_GROUP_BACKENDS; i++) {
    GroupDelegate *slot = &self->groups[i];
    if (slot->set && slot->delegate.reload && !slot->delegate.reload(slot->data, self, error)) {
      self->restoring_visibility = FALSE;
      return FALSE;
    }
  }
  self->restoring_visibility = FALSE;
  g_signal_emit(self, signals[SIGNAL_VISIBILITY_CHANGED], 0);
  return TRUE;
}

gboolean
gh_conversation_store_reload_is_current(GhConversationStore *self, guint64 binding,
                                        GCancellable *cancel)
{
  return self->binding_generation == binding && !g_cancellable_is_cancelled(cancel);
}

#if GROUNDHOG_HAVE_MESSAGE_POLICY
typedef struct {
  const GhConversationReloadOps *ops;
  gpointer snapshot;
} ReloadSlot;

typedef struct {
  GhConversationStore *model;
  GhStore *store;
  GCancellable *cancel;
  guint64 binding;
  gint64 owner_changes;
  ReloadSlot slots[N_GROUP_BACKENDS + 1];
  GhConversationReloadDone done;
  gpointer data;
  GDestroyNotify destroy;
} VisibilityReload;

static void
visibility_reload_free(gpointer data)
{
  VisibilityReload *reload = data;
  for (guint i = 0; i < G_N_ELEMENTS(reload->slots); i++)
    if (reload->slots[i].ops)
      reload->slots[i].ops->destroy(reload->slots[i].snapshot);
  g_clear_object(&reload->cancel);
  g_object_unref(reload->model);
  if (reload->destroy)
    reload->destroy(reload->data);
  g_free(reload);
}

static gboolean
read_visibility_reload(GhStore *connection, gpointer data, GError **error)
{
  VisibilityReload *reload = data;
  for (guint i = 0; i < G_N_ELEMENTS(reload->slots); i++) {
    if (g_cancellable_set_error_if_cancelled(reload->cancel, error))
      return FALSE;
    ReloadSlot *slot = &reload->slots[i];
    if (slot->ops && !slot->ops->read(connection, slot->snapshot, error))
      return FALSE;
  }
  return !g_cancellable_set_error_if_cancelled(reload->cancel, error);
}

static void
visibility_reload_done(gpointer data, const GError *error)
{
  VisibilityReload *reload = data;
  GhConversationStore *self = reload->model;
  g_autoptr(GError) local = NULL;
  if (!error && gh_conversation_store_reload_is_current(self, reload->binding, reload->cancel)) {
    gboolean unchanged = reload->owner_changes == gh_store_get_change_count(reload->store);
    for (guint i = 0; unchanged && i < G_N_ELEMENTS(reload->slots); i++) {
      ReloadSlot *slot = &reload->slots[i];
      if (slot->ops && slot->ops->validate)
        unchanged = slot->ops->validate(slot->snapshot);
    }
    if (!unchanged) {
      gh_conversation_store_reload_visibility(self, reload->store, reload->cancel,
        reload->done, reload->data, reload->destroy);
      reload->destroy = NULL; /* the replacement job owns the callback data */
      return;
    }
    self->restoring_visibility = TRUE;
    for (guint i = 0; i < G_N_ELEMENTS(reload->slots); i++) {
      ReloadSlot *slot = &reload->slots[i];
      if (slot->ops)
        slot->ops->project(self, slot->snapshot, reload->binding, reload->cancel);
      if (!gh_conversation_store_reload_is_current(self, reload->binding, reload->cancel))
        break;
    }
    self->restoring_visibility = FALSE;
    if (gh_conversation_store_reload_is_current(self, reload->binding, reload->cancel))
      g_signal_emit(self, signals[SIGNAL_VISIBILITY_CHANGED], 0);
  }
  if (!error && !gh_conversation_store_reload_is_current(self, reload->binding, reload->cancel)) {
    g_set_error_literal(&local, G_IO_ERROR, G_IO_ERROR_CANCELLED, "History binding changed");
    error = local;
  }
  reload->done(error, reload->data);
}

void
gh_conversation_store_reload_visibility(GhConversationStore *self, GhStore *store,
                                        GCancellable *cancel, GhConversationReloadDone done,
                                        gpointer data, GDestroyNotify destroy)
{
  VisibilityReload *reload = g_new0(VisibilityReload, 1);
  reload->model = g_object_ref(self);
  reload->store = store;
  reload->cancel = cancel ? g_object_ref(cancel) : NULL;
  reload->binding = self->binding_generation;
  reload->owner_changes = gh_store_get_change_count(store);
  reload->done = done;
  reload->data = data;
  reload->destroy = destroy;
  const GhConversationBackend backends[] = {
    GH_CONVERSATION_BACKEND_NIP17, GH_CONVERSATION_BACKEND_NIP29, GH_CONVERSATION_BACKEND_MLS,
  };
  G_STATIC_ASSERT(G_N_ELEMENTS(backends) == G_N_ELEMENTS(reload->slots));
  for (guint i = 0; i < G_N_ELEMENTS(backends); i++) {
    gpointer backend = NULL;
    const GhConversationDelegate *delegate = delegate_for(self, backends[i], &backend);
    if (!delegate)
      continue;
    const GhConversationReloadOps *ops = delegate->reload_worker;
    if (!ops && delegate->reload) {
      g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
        "A backend cannot reload history on the store worker");
      done(error, data);
      visibility_reload_free(reload);
      return;
    }
    if (ops) {
      reload->slots[i].ops = ops;
      reload->slots[i].snapshot = ops->capture(backend, self);
    }
  }
  /* One job and one transaction: all backends read the same visibility
   * epoch. Nothing is applied to the model if any backend fails. */
  gh_store_submit_metadata(store, read_visibility_reload, visibility_reload_done, reload,
                           visibility_reload_free);
}
#endif

gboolean
gh_conversation_store_is_explicitly_opened(GhConversationStore *self, const gchar *room_id)
{
  return g_hash_table_contains(self->explicit_rooms, room_id);
}

static void
gh_conversation_store_finalize(GObject *object)
{
  GhConversationStore *self = GH_CONVERSATION_STORE(object);
  clear_group_delegates(self);
  gh_agent_activity_model_bind(self->activity, NULL, NULL);
  clear_delegate(self);
  detach_conversations(self->conversations);
  gh_agent_activity_model_free(self->activity);
  g_hash_table_unref(self->messages);
  g_hash_table_unref(self->rooms);
  g_hash_table_unref(self->explicit_rooms);
  g_ptr_array_unref(self->epoch_arrivals);
  g_ptr_array_unref(self->conversations);
  g_free(self->account);
  G_OBJECT_CLASS(gh_conversation_store_parent_class)->finalize(object);
}

static void
gh_conversation_store_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhConversationStore *self = GH_CONVERSATION_STORE(object);
  switch (id) {
  case PROP_VISIBILITY_UPDATING:
    g_value_set_boolean(value, self->visibility_updating);
    break;
  case PROP_ACCOUNT:
    g_value_set_string(value, self->account);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

static void
gh_conversation_store_class_init(GhConversationStoreClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->finalize = gh_conversation_store_finalize;
  object_class->get_property = gh_conversation_store_get_property;
  props[PROP_ACCOUNT] = g_param_spec_string("account", NULL, NULL, NULL,
                                            G_PARAM_READABLE | G_PARAM_STATIC_STRINGS |
                                            G_PARAM_EXPLICIT_NOTIFY);
  props[PROP_VISIBILITY_UPDATING] = g_param_spec_boolean("visibility-updating", NULL, NULL, FALSE,
    G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
  g_object_class_install_properties(object_class, N_PROPS, props);
  signals[SIGNAL_MESSAGE_ADDED] = g_signal_new("message-added",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 2, GH_TYPE_CONVERSATION, GH_TYPE_MESSAGE);
  signals[SIGNAL_POLICY_CHANGED] = g_signal_new("policy-changed", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_VISIBILITY_CHANGED] = g_signal_new("visibility-changed", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_MESSAGE_COMMITTED] = g_signal_new("message-committed",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 1, GH_TYPE_MESSAGE);
}

static void
gh_conversation_store_init(GhConversationStore *self)
{
  self->activity = gh_agent_activity_model_new();
  self->conversations = g_ptr_array_new_with_free_func(g_object_unref);
  self->rooms = g_hash_table_new(g_str_hash, g_str_equal);
  self->explicit_rooms = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->epoch_arrivals = g_ptr_array_new_with_free_func(g_object_unref);
  self->messages = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}
