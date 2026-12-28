#include "gh-buzz-read-state.h"
#include "gh-buzz-http.h"

#include <jansson.h>

#define SIDEBAR_PAGE_BUDGET 256
#define DIRTY_LIMIT 4096
#define THREAD_ROWS 26

struct _GhBuzzReadState {
  GhBuzzWorkspace *workspace;
  GhStore *store;
  GhAccountController *accounts;
  GhNip29Service *groups;
  GhNetHttp *http;
  GhClock *clock;
  guint64 generation;
  guint max_channels, max_intents, pages, wakeup;
  GArray *kinds;
  GCancellable *session, *request_cancel;
  GPtrArray *active_batch; /* borrowed from the current Request */
  gboolean busy, full, cached, rerun;
  gchar *cursor;
  GHashTable *dirty, *available, *seen, *submitted, *attempted;
  gint64 retry_at;
};

typedef struct {
  GhBuzzWorkspace *workspace;
  GhBuzzReadState *state;
  GCancellable *session;
  GPtrArray *names, *intents, *batch;
} Request;

static void pump(GhBuzzReadState *s);

static void
changed(GhBuzzReadState *s)
{
  g_signal_emit_by_name(s->workspace, "read-state-changed");
}

static GHashTable *
string_set(void)
{
  return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

static const gchar *
field(json_t *row, const gchar *key)
{
  return json_string_value(json_object_get(row, key));
}

static const gchar *
relay(GhBuzzReadState *s)
{
  return gh_buzz_workspace_get_relay_url(s->workspace);
}

static gboolean
current(GhBuzzReadState *s)
{
  return s->session && !g_cancellable_is_cancelled(s->session) &&
    gh_buzz_workspace_get_state(s->workspace) == GH_BUZZ_READY &&
    gh_account_controller_get_generation(s->accounts) == s->generation &&
    gh_account_controller_get_state(s->accounts) == GH_ACCOUNT_STATE_ACTIVE;
}

static gint64
room_id(GhBuzzReadState *s, const gchar *id)
{
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(s->groups, relay(s), id);
  return room && gh_nip29_room_get_buzz_access(room) ? gh_nip29_room_get_store_id(room) : 0;
}

static gchar *
scope_key(const gchar *channel, const gchar *root)
{
  return g_strconcat(channel, ":", root ? root : "", NULL);
}

static void
restart_pages(GhBuzzReadState *s)
{
  s->full = TRUE;
  s->pages = 0;
  g_clear_pointer(&s->cursor, g_free);
  g_hash_table_remove_all(s->seen);
}

/* A second piece of evidence during an in-flight request must not be lost
 * when the first request completes. In particular a membership replacement
 * invalidates that request's row even if access has since been restored. */
static void
dirty(GhBuzzReadState *s, const gchar *id)
{
  if (g_hash_table_size(s->dirty) < DIRTY_LIMIT)
    g_hash_table_add(s->dirty, g_strdup(id));
  else
    s->rerun = TRUE;
}

static void
request_free(Request *r)
{
  g_object_unref(r->session);
  g_clear_pointer(&r->names, g_ptr_array_unref);
  g_clear_pointer(&r->batch, g_ptr_array_unref);
  g_clear_pointer(&r->intents, g_ptr_array_unref);
  g_object_unref(r->workspace);
  g_free(r);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC(Request, request_free)

typedef struct { gint64 room; json_t *row; } Replacement;

static gboolean
put_position(GhStore *store, gint64 room, json_t *obj, GError **error)
{
  GhStoreBuzzReadRow row = { .root_id = field(obj, "root_id"),
    .read_through_id = field(obj, "read_through_id"), .latest_id = field(obj, "latest_id"),
    .unread = json_is_true(json_object_get(obj, "unread")),
    .mentions = json_integer_value(json_object_get(obj, "mentions")) };
  return gh_store_buzz_put_read_row(store, room, &row, error);
}

static gboolean
replace_positions(GhStore *store, gpointer data, GError **error)
{
  Replacement *r = data;
  if (!r->row)
    return gh_store_buzz_clear_room_read_rows(store, r->room, error);
  g_autoptr(GPtrArray) previous = gh_store_buzz_list_read_rows(store, r->room, THREAD_ROWS, NULL, error);
  if (!previous)
    return FALSE;
  /* The protocol does not expose relay arrival order. Never compare opaque
   * IDs, but a previously established frontier cannot become null. */
  const GhStoreBuzzReadRow *channel = previous->len ? g_ptr_array_index(previous, 0) : NULL;
  if (channel && !*channel->root_id && channel->read_through_id && !field(r->row, "read_through_id"))
    return FALSE;
  if (!gh_store_buzz_clear_room_read_rows(store, r->room, error))
    return FALSE;
  if (!put_position(store, r->room, r->row, error))
    return FALSE;
  size_t i;
  json_t *thread;
  json_array_foreach(json_object_get(r->row, "threads"), i, thread) {
    if (!put_position(store, r->room, thread, error))
      return FALSE;
  }
  return TRUE;
}

static gboolean
apply(GhBuzzReadState *s, const gchar *id, json_t *row)
{
  if (g_hash_table_contains(s->dirty, id))
    return TRUE;
  gint64 room = room_id(s, id);
  if (!room)
    return TRUE;
  Replacement replacement = { room, row };
  if (!gh_store_transaction(s->store, replace_positions, &replacement, NULL))
    return FALSE;
  if (row)
    g_hash_table_add(s->available, g_strdup(id));
  else
    g_hash_table_remove(s->available, id);
  return TRUE;
}

/* Validate the whole envelope before mutating storage. Key each response
 * row once and reject duplicate channel or thread coordinates. */
static GHashTable *
index_rows(json_t *channels)
{
  GHashTable *index = g_hash_table_new(g_str_hash, g_str_equal);
  size_t i, j;
  json_t *row, *thread;
  json_array_foreach(channels, i, row) {
    if (!g_hash_table_insert(index, (gpointer)field(row, "channel_id"), row)) {
      g_hash_table_unref(index);
      return NULL;
    }
    g_autoptr(GHashTable) roots = g_hash_table_new(g_str_hash, g_str_equal);
    json_array_foreach(json_object_get(row, "threads"), j, thread) {
      if (!g_hash_table_add(roots, (gpointer)field(thread, "root_id"))) {
        g_hash_table_unref(index);
        return NULL;
      }
    }
  }
  return index;
}

static gboolean
sidebar_result(Request *r, json_t *doc)
{
  GhBuzzReadState *s = r->state;
  json_t *channels = json_object_get(doc, "channels");
  const gchar *next = field(doc, "next_cursor");
  g_autoptr(GHashTable) rows = index_rows(channels);
  if (!rows || json_array_size(channels) > s->max_channels)
    return FALSE;
  if (r->names) {
    if (next)
      return FALSE;
    /* Ignore unrelated rows; absence is evidence only for requested IDs. */
    for (guint i = 0; i < r->names->len; i++) {
      const gchar *id = g_ptr_array_index(r->names, i);
      if (!apply(s, id, g_hash_table_lookup(rows, id)))
        return FALSE;
    }
    return TRUE;
  }
  /* Pages are sorted by UUID with an exclusive cursor. Never loop on an
   * untrusted cursor or mistake an incomplete traversal for removal. */
  const gchar *last = s->cursor;
  size_t i;
  json_t *row;
  json_array_foreach(channels, i, row) {
    const gchar *id = field(row, "channel_id");
    if (last && strcmp(last, id) >= 0)
      return FALSE;
    last = id;
  }
  if (next && (!json_array_size(channels) || g_strcmp0(next, last) ||
               s->pages >= SIDEBAR_PAGE_BUDGET))
    return FALSE;
  json_array_foreach(channels, i, row) {
    const gchar *id = field(row, "channel_id");
    if (!apply(s, id, row))
      return FALSE;
    g_hash_table_add(s->seen, g_strdup(id));
  }
  g_free(s->cursor);
  s->cursor = g_strdup(next);
  s->full = next != NULL;
  if (!s->full) {
    s->cached = FALSE;
    GHashTableIter iter;
    gpointer id;
    g_hash_table_iter_init(&iter, s->available);
    while (g_hash_table_iter_next(&iter, &id, NULL))
      if (!g_hash_table_contains(s->seen, id) && !g_hash_table_contains(s->dirty, id))
        g_hash_table_iter_remove(&iter);
    g_hash_table_remove_all(s->seen);
  }
  return TRUE;
}

static gboolean
write_result(Request *r, json_t *doc)
{
  GhBuzzReadState *s = r->state;
  json_t *outcomes = json_object_get(doc, "outcomes");
  json_t *channels = json_object_get(doc, "channels");
  g_autoptr(GHashTable) rows = index_rows(channels);
  if (!rows || json_array_size(outcomes) != r->batch->len)
    return FALSE;
  g_autoptr(GHashTable) applied = g_hash_table_new(g_str_hash, g_str_equal);
  g_autoptr(GHashTable) superseded = g_hash_table_new(g_str_hash, g_str_equal);
  for (guint i = 0; i < r->batch->len; i++) {
    const GhStoreBuzzReadIntent *intent = g_ptr_array_index(r->batch, i);
    const gchar *status = field(json_array_get(outcomes, i), "status");
    if (g_str_equal(status, "unknown") || !room_id(s, intent->channel_id))
      continue;
    gboolean matched = FALSE;
    if (!gh_store_buzz_ack_read_current(s->store, relay(s), intent, &matched, NULL))
      return FALSE;
    if (!matched)
      g_hash_table_add(superseded, (gpointer)intent->channel_id);
    else if (g_str_equal(status, "applied"))
      g_hash_table_add(applied, (gpointer)intent->channel_id);
  }
  GHashTableIter iter;
  gpointer id;
  g_hash_table_iter_init(&iter, applied);
  while (channels && g_hash_table_iter_next(&iter, &id, NULL)) {
    if (!g_hash_table_contains(superseded, id) && !apply(s, id, g_hash_table_lookup(rows, id)))
      return FALSE;
  }
  /* Acknowledgements are a refresh trigger; also covers a response with
   * committed outcomes but without the optional replacement rows. */
  for (guint i = 0; i < r->batch->len; i++) {
    const gchar *status = field(json_array_get(outcomes, i), "status");
    if (!g_str_equal(status, "unknown")) {
      const GhStoreBuzzReadIntent *intent = g_ptr_array_index(r->batch, i);
      dirty(s, intent->channel_id);
    }
  }
  return TRUE;
}

static gboolean
wake(gpointer data)
{
  GhBuzzReadState *s = data;
  s->wakeup = 0;
  g_hash_table_remove_all(s->attempted);
  pump(s);
  return G_SOURCE_REMOVE;
}

static void
received(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(Request) r = data;
  GhBuzzReadState *s = r->state;
  g_autoptr(GhNetHttpResponse) response = gh_buzz_http_read_state_finish(result, NULL);
  if (r->session != s->session || !current(s))
    return;
  gboolean retired = g_cancellable_is_cancelled(s->request_cancel);
  g_clear_object(&s->request_cancel);
  s->active_batch = NULL;
  s->busy = FALSE;
  if (retired) {
    /* Do not interpret a targeted cancellation as failure of the sidebar.
     * Other operands remain in the durable queue with unknown outcomes. */
    g_hash_table_remove_all(s->attempted);
    pump(s);
    return;
  }
  gboolean ok = FALSE;
  if (response && response->status == 200) {
    gsize len;
    const gchar *bytes = g_bytes_get_data(response->body, &len);
    if (len && !memchr(bytes, 0, len)) {
      g_autofree gchar *body = g_strndup(bytes, len);
      if (gh_buzz_wire_json_shape(r->batch ? GH_BUZZ_JSON_READ_OUTCOMES : GH_BUZZ_JSON_SIDEBAR, body)) {
        json_auto_t *doc = json_loadb(bytes, len, JSON_REJECT_DUPLICATES, NULL);
        ok = r->batch ? write_result(r, doc) : sidebar_result(r, doc);
      }
    }
  }
  if (!ok) {
    s->cached = FALSE;
    g_hash_table_remove_all(s->available);
    restart_pages(s);
    gint64 delay = response && (response->status == 429 || response->status == 503)
      ? gh_net_http_retry_after_seconds(response->retry_after, gh_clock_get_unix(s->clock)) : -1;
    if (delay >= 0) {
      gint64 now = gh_clock_get_monotonic_time(s->clock);
      s->retry_at = now + MIN(MAX(1000, delay * G_USEC_PER_SEC), G_MAXINT64 - now);
      pump(s);
    }
    changed(s);
    return;
  }
  changed(s);
  pump(s);
}

static gboolean
prepare_write(GhBuzzReadState *s, Request *r, gchar **body)
{
  r->batch = g_ptr_array_new();
  GhBuzzReadIntent wire[100];
  const GhStoreBuzzReadIntent *cursor = NULL;
  gboolean more;
  do {
    g_autoptr(GPtrArray) page = gh_store_buzz_list_intents_after(s->store, relay(s), cursor,
      GH_STORE_BUZZ_PAGE_LIMIT, &more, NULL);
    g_clear_pointer(&r->intents, g_ptr_array_unref);
    if (!page || !page->len)
      break;
    r->intents = g_steal_pointer(&page);
    cursor = g_ptr_array_index(r->intents, r->intents->len - 1);
    for (guint i = 0; i < r->intents->len && r->batch->len < s->max_intents; i++) {
      GhStoreBuzzReadIntent *intent = g_ptr_array_index(r->intents, i);
      if (!room_id(s, intent->channel_id))
        continue;
      g_autofree gchar *key = g_strdup_printf("%s:%s:%s:%" G_GINT64_FORMAT,
        intent->channel_id, intent->root_id, intent->message_id, intent->queued_at);
      if (g_hash_table_contains(s->attempted, key))
        continue;
      g_hash_table_add(s->attempted, g_steal_pointer(&key));
      wire[r->batch->len] = (GhBuzzReadIntent){intent->channel_id,
        *intent->root_id ? intent->root_id : NULL, intent->message_id};
      g_ptr_array_add(r->batch, intent);
    }
  } while (more && !r->batch->len);
  if (r->batch->len)
    *body = gh_buzz_wire_mark_through(wire, r->batch->len);
  return *body != NULL;
}

static void
pump(GhBuzzReadState *s)
{
  if (!current(s) || s->busy || s->wakeup)
    return;
  gint64 now = gh_clock_get_monotonic_time(s->clock);
  if (s->retry_at > now) {
    guint64 us = s->retry_at - now;
    s->wakeup = gh_clock_timeout_add(s->clock, MIN((us + 999) / 1000, G_MAXUINT), wake, s, NULL);
    return;
  }
  if (s->rerun && !s->full) {
    s->rerun = FALSE;
    restart_pages(s);
  }
  g_autoptr(Request) r = g_new0(Request, 1);
  r->workspace = g_object_ref(s->workspace);
  r->state = s;
  r->session = g_object_ref(s->session);
  g_autofree gchar *body = NULL;
  g_autofree gchar *query = NULL;
  if (s->full) {
    s->pages++;
    query = s->cursor ? g_strdup_printf("limit=%u&cursor=%s", s->max_channels, s->cursor)
                      : g_strdup_printf("limit=%u", s->max_channels);
  } else if (!prepare_write(s, r, &body)) {
    g_clear_pointer(&r->batch, g_ptr_array_unref);
    if (!g_hash_table_size(s->dirty))
      return;
    r->names = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GString) names = g_string_new("channel_ids=");
    GHashTableIter iter;
    gpointer id;
    g_hash_table_iter_init(&iter, s->dirty);
    while (r->names->len < s->max_channels && g_hash_table_iter_next(&iter, &id, NULL)) {
      if (r->names->len)
        g_string_append_c(names, ',');
      g_string_append(names, id);
      g_ptr_array_add(r->names, id);
      g_hash_table_iter_steal(&iter);
    }
    query = g_string_free(g_steal_pointer(&names), FALSE);
  }
  s->busy = TRUE;
  s->active_batch = r->batch;
  s->request_cancel = g_cancellable_new();
  gh_buzz_http_read_state_async(s->http, s->accounts, gh_buzz_workspace_get_account(s->workspace),
    s->generation, relay(s), query, body, s->request_cancel, received, g_steal_pointer(&r));
}

GhBuzzReadState *
gh_buzz_read_state_new(GhBuzzWorkspace *workspace, GhStore *store, GhAccountController *accounts,
                       GhNip29Service *groups, GhNetHttp *http)
{
  GhBuzzReadState *s = g_new0(GhBuzzReadState, 1);
  s->workspace = workspace;
  s->store = store;
  s->accounts = accounts;
  s->groups = groups;
  s->http = http;
  s->clock = gh_clock_ref(gh_store_get_clock(store));
  s->dirty = string_set();
  s->available = string_set();
  s->seen = string_set();
  s->attempted = string_set();
  s->submitted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  return s;
}

void
gh_buzz_read_state_stop(GhBuzzReadState *s)
{
  s->active_batch = NULL;
  if (s->request_cancel) {
    g_cancellable_cancel(s->request_cancel);
    g_clear_object(&s->request_cancel);
  }
  if (s->session) {
    g_cancellable_cancel(s->session);
    g_clear_object(&s->session);
  }
  if (s->wakeup) {
    gh_clock_source_remove(s->clock, s->wakeup);
    s->wakeup = 0;
  }
  s->busy = s->cached = s->full = s->rerun = FALSE;
  g_clear_pointer(&s->cursor, g_free);
  g_hash_table_remove_all(s->available);
  g_hash_table_remove_all(s->seen);
  g_hash_table_remove_all(s->dirty);
  g_hash_table_remove_all(s->attempted);
}

void
gh_buzz_read_state_free(GhBuzzReadState *s)
{
  gh_buzz_read_state_stop(s);
  g_clear_pointer(&s->kinds, g_array_unref);
  g_hash_table_unref(s->submitted);
  g_hash_table_unref(s->attempted);
  g_hash_table_unref(s->dirty);
  g_hash_table_unref(s->available);
  g_hash_table_unref(s->seen);
  gh_clock_unref(s->clock);
  g_free(s);
}

static gboolean
clear_authority(GhStore *store, gpointer data, GError **error)
{
  GhBuzzReadState *s = data;
  return gh_store_buzz_clear_read_rows(store, relay(s), error) &&
    gh_store_buzz_clear_read_intents(store, relay(s), error);
}

gboolean
gh_buzz_read_state_configure(GhBuzzReadState *s, const GhNip11BuzzV1 *v1, gboolean key_changed)
{
  gh_buzz_read_state_stop(s);
  g_clear_pointer(&s->kinds, g_array_unref);
  gboolean supported = v1 && g_str_equal(v1->base_path, "/buzz/v1") &&
    v1->max_channels && v1->max_intents;
  if (!supported || key_changed) {
    g_hash_table_remove_all(s->submitted);
    if (!gh_store_transaction(s->store, clear_authority, s, NULL)) {
      changed(s);
      return FALSE;
    }
  }
  if (supported) {
    s->kinds = g_array_sized_new(FALSE, FALSE, sizeof(guint), v1->n_eligible_kinds);
    g_array_append_vals(s->kinds, v1->eligible_kinds, v1->n_eligible_kinds);
    s->max_channels = MIN(v1->max_channels, 20);
    s->max_intents = MIN(v1->max_intents, 100);
  }
  changed(s);
  return TRUE;
}

gboolean
gh_buzz_read_state_supported(GhBuzzReadState *s)
{
  return s->kinds != NULL;
}

void
gh_buzz_read_state_start(GhBuzzReadState *s, guint64 generation)
{
  if (s->session || !s->kinds)
    return;
  s->generation = generation;
  s->session = g_cancellable_new();
  s->cached = TRUE;
  restart_pages(s);
  pump(s);
}

gboolean
gh_buzz_read_state_pending(GhBuzzReadState *s)
{
  return current(s) && (s->busy || s->full || s->rerun || g_hash_table_size(s->dirty) != 0);
}

void
gh_buzz_read_state_refresh(GhBuzzReadState *s, const gchar *channel)
{
  if (!current(s))
    return;
  if (channel) {
    if (!g_uuid_string_is_valid(channel))
      return;
    dirty(s, channel);
  } else if (!s->full) {
    restart_pages(s);
  }
  if (!s->busy)
    g_hash_table_remove_all(s->attempted);
  pump(s);
}

void
gh_buzz_read_state_forget(GhBuzzReadState *s, const gchar *channel)
{
  for (guint i = 0; s->active_batch && i < s->active_batch->len; i++) {
    const GhStoreBuzzReadIntent *intent = g_ptr_array_index(s->active_batch, i);
    if (g_str_equal(intent->channel_id, channel)) {
      g_cancellable_cancel(s->request_cancel);
      break;
    }
  }
  g_autoptr(GError) error = NULL;
  if (!gh_store_buzz_forget_channel_read_state(s->store, relay(s), channel, &error))
    g_message("Groundhog could not forget Workspace channel read state: %s", error->message);
  g_hash_table_remove(s->available, channel);
  g_hash_table_remove(s->dirty, channel);
  g_autofree gchar *prefix = scope_key(channel, NULL);
  GHashTableIter iter;
  gpointer key;
  g_hash_table_iter_init(&iter, s->submitted);
  while (g_hash_table_iter_next(&iter, &key, NULL))
    if (g_str_has_prefix(key, prefix))
      g_hash_table_iter_remove(&iter);
}

void
gh_buzz_read_state_live(GhBuzzReadState *s, const gchar *channel, guint kind)
{
  if (!current(s))
    return;
  for (guint i = 0; i < s->kinds->len; i++) {
    if (g_array_index(s->kinds, guint, i) == kind) {
      gh_buzz_read_state_refresh(s, channel);
      break;
    }
  }
}

static gint64
read_rows_room(GhBuzzReadState *s, const gchar *channel)
{
  if (!current(s) || (!s->cached && !g_hash_table_contains(s->available, channel)))
    return 0;
  return room_id(s, channel);
}

GPtrArray *
gh_buzz_read_state_rows(GhBuzzReadState *s, const gchar *channel)
{
  gint64 room = read_rows_room(s, channel);
  return room ? gh_store_buzz_list_read_rows(s->store, room, THREAD_ROWS, NULL, NULL) : NULL;
}

typedef struct {
  GTask *task;
  GhBuzzReadState *state; /* owned by the task's source Workspace; owner context only */
  GCancellable *session;
  gchar *channel;
  gint64 room;
  GPtrArray *rows;
} RowsRead;

static void
rows_read_free(gpointer data)
{
  RowsRead *read = data;
  g_clear_pointer(&read->rows, g_ptr_array_unref);
  g_object_unref(read->session);
  g_object_unref(read->task);
  g_free(read->channel);
  g_free(read);
}

static gboolean
read_rows(GhStore *store, gpointer data, GError **error)
{
  RowsRead *read = data;
  if (g_cancellable_set_error_if_cancelled(read->session, error) ||
      g_cancellable_set_error_if_cancelled(g_task_get_cancellable(read->task), error))
    return FALSE;
  read->rows = gh_store_buzz_list_read_rows(store, read->room, THREAD_ROWS, NULL, error);
  return read->rows != NULL;
}

static void
rows_read_done(gpointer data, const GError *error)
{
  RowsRead *read = data;
  if (g_task_return_error_if_cancelled(read->task))
    return;
  if (read->session != read->state->session || read_rows_room(read->state, read->channel) != read->room)
    g_task_return_pointer(read->task, NULL, NULL);
  else if (error)
    g_task_return_error(read->task, g_error_copy(error));
  else
    g_task_return_pointer(read->task, g_steal_pointer(&read->rows), (GDestroyNotify)g_ptr_array_unref);
}

void
gh_buzz_read_state_rows_async(GhBuzzReadState *s, const gchar *channel, GCancellable *cancel,
                             GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(s->workspace, cancel, callback, data);
  g_task_set_source_tag(task, gh_buzz_read_state_rows_async);
  if (g_task_return_error_if_cancelled(task))
    return;
  gint64 room = read_rows_room(s, channel);
  if (!room || !gh_store_has_worker(s->store)) {
    GPtrArray *rows = room ? gh_store_buzz_list_read_rows(s->store, room, THREAD_ROWS, NULL, NULL) : NULL;
    g_task_return_pointer(task, rows, (GDestroyNotify)g_ptr_array_unref);
    return;
  }
  RowsRead *read = g_new0(RowsRead, 1);
  read->task = g_steal_pointer(&task);
  read->state = s;
  read->session = g_object_ref(s->session);
  read->channel = g_strdup(channel);
  read->room = room;
  gh_store_submit_read(s->store, read_rows, rows_read_done, read, rows_read_free);
}

void
gh_buzz_read_state_mark(GhBuzzReadState *s, const gchar *channel, const gchar *root,
                       const gchar *observed_anchor)
{
  if (!observed_anchor)
    return;
  g_autoptr(GPtrArray) rows = gh_buzz_read_state_rows(s, channel);
  for (guint i = 0; rows && i < rows->len; i++) {
    const GhStoreBuzzReadRow *row = g_ptr_array_index(rows, i);
    if (g_strcmp0(row->root_id, root ? root : "") || g_strcmp0(row->latest_id, observed_anchor) ||
        !g_strcmp0(row->latest_id, row->read_through_id))
      continue;
    g_autofree gchar *key = scope_key(channel, root);
    if (!g_strcmp0(g_hash_table_lookup(s->submitted, key), observed_anchor))
      return;
    GhStoreBuzzReadIntent intent = { .channel_id = channel, .root_id = root,
      .message_id = observed_anchor, .queued_at = gh_clock_get_real_time(s->clock) };
    if (gh_store_buzz_queue_read(s->store, relay(s), &intent, NULL)) {
      g_hash_table_replace(s->submitted, g_steal_pointer(&key), g_strdup(observed_anchor));
      /* A held read must not publish an older projection for this room. */
      if (s->busy)
        dirty(s, channel);
      pump(s);
    }
    return;
  }
}
