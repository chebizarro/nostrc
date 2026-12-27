#include "gh-buzz-presence.h"
#include "gh-relay-scope.h"
#include "gh-buzz-workspace-private.h"
#include "gh-relay-deny-policy.h"

#include <stdlib.h>
#include <string.h>

G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrEvent, nostr_event_free)

#define PRESENCE_TTL 180
#define TYPING_TTL 6
#define TYPING_INTERVAL 3
#define HEARTBEAT_INTERVAL 90
#define OFFLINE_FRESHNESS 6

typedef struct {
  gint64 at, until;
  gchar id[65];
  gboolean live;
  GhBuzzMemberPresence status;
} Pulse;

typedef struct {
  GhRelayScope *scope;
  gboolean ready;
  GCancellable *sign;
  gchar pending[65];
} Stream;

struct _GhBuzzPresence {
  GhBuzzWorkspace *owner;
  GhAccountController *accounts;
  GhNetHttp *http;
  GhClock *clock;
  gchar *account, *relay, *relay_key, *channel;
  guint64 generation;
  gboolean active, leaving, online_maybe_sent, foreground, writable, share_presence, share_typing, available;
  Stream streams[2]; /* presence, typing */
  GHashTable *roster, *statuses, *typing, *snapshot_live;
  GPtrArray *authors;
  guint next_batch, expiry, heartbeat, offline_expiry;
  gint64 next_expiry;
  gint64 last_presence, last_typing;
  GCancellable *query;
};

static void send_pulse(GhBuzzPresence *, gboolean typing, const gchar *status,
                       const gchar *root, const gchar *parent, GCancellable *scope);
static void schedule_expiry(GhBuzzPresence *);
static void arm_expiry(GhBuzzPresence *, gint64 deadline);
static void snapshot_batch(GhBuzzPresence *);

static void
changed(GhBuzzPresence *p)
{
  g_signal_emit_by_name(p->owner, "ephemeral-changed");
}

static gboolean
current(GhBuzzPresence *p)
{
  return p->active && gh_account_controller_get_generation(p->accounts) == p->generation &&
         gh_account_controller_get_state(p->accounts) == GH_ACCOUNT_STATE_ACTIVE;
}

static void
remove_timer(GhBuzzPresence *p, guint *id)
{
  if (*id)
    gh_clock_source_remove(p->clock, *id);
  *id = 0;
}

static void
cancel(GCancellable **slot)
{
  g_autoptr(GCancellable) operation = g_steal_pointer(slot);
  if (operation)
    g_cancellable_cancel(operation);
}

static void
stop_send(Stream *s)
{
  cancel(&s->sign);
  *s->pending = 0;
}

static void
close_stream(Stream *s)
{
  stop_send(s);
  s->ready = FALSE;
  if (s->scope) {
    GhRelayScope *scope = g_steal_pointer(&s->scope);
    gh_relay_scope_cancel(scope);
    gh_relay_scope_unref(scope);
  }
}

static const gchar *
value(const NostrEvent *event, const gchar *name, guint count)
{
  const NostrTags *tags = nostr_event_get_tags(event);
  const gchar *match = NULL;
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    if (nostr_tag_size(tag) && g_strcmp0(nostr_tag_get(tag, 0), name) == 0) {
      if (match || nostr_tag_size(tag) != count)
        return NULL;
      match = nostr_tag_get(tag, 1);
    }
  }
  return match;
}

static gboolean
typing_tags(const NostrEvent *event, const gchar *channel, GhBuzzThread *thread)
{
  const NostrTags *tags = nostr_event_get_tags(event);
  gsize count = tags ? nostr_tags_size(tags) : 0;
  if (!channel || count < 1 || count > 3 || g_strcmp0(value(event, "h", 2), channel))
    return FALSE;
  for (gsize i = 0; i < count; i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    gsize size = nostr_tag_size(tag);
    const gchar *name = size ? nostr_tag_get(tag, 0) : NULL;
    if (!g_strcmp0(name, "h"))
      continue;
    const gchar *marker = size == 4 ? nostr_tag_get(tag, 3) : NULL;
    gchar *slot = marker && !g_ascii_strcasecmp(marker, "root") ? thread->root :
                  marker && !g_ascii_strcasecmp(marker, "reply") ? thread->parent : NULL;
    const gchar *id = size > 1 ? nostr_tag_get(tag, 1) : NULL;
    if (g_strcmp0(name, "e") || !slot || *slot || !id || strlen(id) != 64)
      return FALSE;
    for (guint j = 0; j < 64; j++) {
      if (!g_ascii_isxdigit(id[j]))
        return FALSE;
      slot[j] = g_ascii_tolower(id[j]);
    }
  }
  if (!*thread->root)
    g_strlcpy(thread->root, thread->parent, sizeof(thread->root));
  return TRUE;
}

static gboolean
admit(GhBuzzPresence *p, const gchar *wire, gboolean typing, gboolean live,
      guint first, guint end, gboolean apply)
{
  g_autoptr(NostrEvent) event = nostr_event_new();
  if (nostr_event_deserialize_signed(event, wire, NULL) != NOSTR_EVENT_VALIDATION_OK)
    return FALSE;
  gint kind = nostr_event_get_kind(event);
  const gchar *author = nostr_event_get_pubkey(event);
  const gchar *subject = author;
  gint64 ttl = typing ? TYPING_TTL : PRESENCE_TTL;
  gint64 at = nostr_event_get_created_at(event), real = gh_clock_get_real_time(p->clock);
  gint64 now = real / G_USEC_PER_SEC;
  GhBuzzThread thread = {0};
  GhBuzzMemberPresence status = GH_BUZZ_MEMBER_UNKNOWN;
  if (at <= 0 || at > now + GH_NIP29_MAX_FUTURE_SKEW_SECONDS)
    return FALSE;
  if (typing) {
    if (kind != GH_BUZZ_KIND_TYPING || g_strcmp0(nostr_event_get_content(event), "") ||
        !typing_tags(event, p->channel, &thread))
      return FALSE;
    if (!g_strcmp0(author, p->account))
      return TRUE;
  } else {
    if (!live) {
      /* Pinned Buzz synthesizes signed 20001 with one p subject even for a
       * 40902 query. Also accept the named snapshot kind with the same shape. */
      const NostrTags *tags = nostr_event_get_tags(event);
      if (g_strcmp0(author, p->relay_key) || !tags || nostr_tags_size(tags) != 1 ||
          (kind != GH_BUZZ_KIND_PRESENCE && kind != GH_BUZZ_KIND_PRESENCE_SNAPSHOT))
        return FALSE;
      subject = value(event, "p", 2);
      gboolean requested = FALSE;
      for (guint i = first; subject && i < end; i++)
        requested |= g_str_equal(subject, p->authors->pdata[i]);
      if (!requested)
        return FALSE;
    }
    if (!live && kind == GH_BUZZ_KIND_PRESENCE_SNAPSHOT)
      nostr_event_set_kind(event, GH_BUZZ_KIND_PRESENCE);
    g_autofree gchar *raw = gh_buzz_wire_presence(event);
    if (!raw)
      return FALSE;
    status = g_str_equal(raw, "offline") ? GH_BUZZ_MEMBER_OFFLINE :
             g_str_equal(raw, "away") ? GH_BUZZ_MEMBER_AWAY : GH_BUZZ_MEMBER_ACTIVE;
  }
  if (!g_hash_table_contains(p->roster, subject))
    return FALSE;
  if (!apply || at <= now - ttl)
    return TRUE;
  if (!typing && p->query) {
    if (live)
      g_hash_table_add(p->snapshot_live, g_strdup(subject));
    else if (g_hash_table_contains(p->snapshot_live, subject))
      return TRUE; /* even if a newer live observation has already expired */
  }

  g_autofree gchar *key = typing ? g_strdup_printf("%s/%s", thread.root, subject) : g_strdup(subject);
  GHashTable *map = typing ? p->typing : p->statuses;
  const gchar *id = nostr_event_get_id(event);
  Pulse *old = g_hash_table_lookup(map, key);
  if (old && ((old->live && !live) || (old->live == live &&
      (at < old->at || (at == old->at && strcmp(id, old->id) >= 0)))))
    return TRUE;
  /* Bound peer-selected roots. Channel changes and disconnects clear this map. */
  if (typing && !old && g_hash_table_size(map) >= 512)
    return TRUE;
  Pulse *pulse = g_new0(Pulse, 1);
  pulse->at = at;
  pulse->until = gh_clock_get_monotonic_time(p->clock) +
                 ttl * G_USEC_PER_SEC - MAX(0, real - at * G_USEC_PER_SEC);
  pulse->live = live;
  pulse->status = status;
  g_strlcpy(pulse->id, id, sizeof(pulse->id));
  g_hash_table_replace(map, g_steal_pointer(&key), pulse);
  arm_expiry(p, pulse->until);
  return TRUE;
}

static gboolean
expire(gpointer data)
{
  GhBuzzPresence *p = data;
  p->expiry = 0;
  gint64 now = gh_clock_get_monotonic_time(p->clock);
  gboolean removed = FALSE;
  GHashTable *maps[] = {p->statuses, p->typing};
  for (guint i = 0; i < G_N_ELEMENTS(maps); i++) {
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, maps[i]);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
      if (((Pulse *)value)->until <= now) {
        g_hash_table_iter_remove(&iter);
        removed = TRUE;
      }
    }
  }
  schedule_expiry(p);
  if (removed)
    changed(p);
  return G_SOURCE_REMOVE;
}

static void
arm_expiry(GhBuzzPresence *p, gint64 deadline)
{
  if (p->expiry && p->next_expiry <= deadline)
    return;
  remove_timer(p, &p->expiry);
  p->next_expiry = deadline;
  gint64 remaining = deadline - gh_clock_get_monotonic_time(p->clock);
  p->expiry = gh_clock_timeout_add(p->clock, MAX(1, (remaining + 999) / 1000), expire, p, NULL);
}

static void
schedule_expiry(GhBuzzPresence *p)
{
  remove_timer(p, &p->expiry);
  gint64 next = G_MAXINT64;
  GHashTable *maps[] = {p->statuses, p->typing};
  for (guint i = 0; i < G_N_ELEMENTS(maps); i++) {
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, maps[i]);
    while (g_hash_table_iter_next(&iter, NULL, &value))
      next = MIN(next, ((Pulse *)value)->until);
  }
  if (next != G_MAXINT64)
    arm_expiry(p, next);
}

typedef struct {
  GhBuzzWorkspace *owner;
  GhBuzzPresence *p;
  GCancellable *token;
  guint first, end;
  gint64 deadline;
} Query;

static void
snapshot_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Query *q = data;
  GhBuzzPresence *p = q->p;
  g_autoptr(GPtrArray) rows = gh_buzz_http_presence_finish(result, NULL);
  if (p->query == q->token && current(p)) {
    gboolean valid = rows && rows->len <= q->end - q->first &&
                     q->deadline > gh_clock_get_monotonic_time(p->clock);
    for (guint i = 0; valid && i < rows->len; i++)
      valid = admit(p, rows->pdata[i], FALSE, FALSE, q->first, q->end, FALSE);
    if (valid) {
      for (guint i = 0; i < rows->len; i++)
        admit(p, rows->pdata[i], FALSE, FALSE, q->first, q->end, TRUE);
      if (p->next_batch == p->authors->len)
        p->available = TRUE;
      else
        snapshot_batch(p);
    }
    changed(p);
  }
  g_object_unref(q->token);
  g_object_unref(q->owner);
  g_free(q);
}

static void
snapshot_batch(GhBuzzPresence *p)
{
  Query *q = g_new0(Query, 1);
  q->owner = g_object_ref(p->owner);
  q->p = p;
  q->token = g_object_ref(p->query);
  q->first = p->next_batch;
  q->end = MIN(p->authors->len, q->first + GH_BUZZ_PRESENCE_BATCH);
  q->deadline = gh_clock_get_monotonic_time(p->clock) + PRESENCE_TTL * G_USEC_PER_SEC;
  p->next_batch = q->end;
  gh_buzz_http_presence_async(p->http, p->accounts, p->account, p->generation, p->relay,
    (const gchar *const *)p->authors->pdata + q->first, q->end - q->first,
    q->token, snapshot_done, q);
}

void
gh_buzz_presence_roster_changed(GhBuzzPresence *p)
{
  if (!current(p) || p->leaving)
    return;
  cancel(&p->query);
  p->available = FALSE;
  p->next_batch = 0;
  g_hash_table_remove_all(p->roster);
  g_hash_table_remove_all(p->snapshot_live);
  g_ptr_array_set_size(p->authors, 0);
  GListModel *model = gh_buzz_workspace_get_roster(p->owner);
  for (guint i = 0; i < g_list_model_get_n_items(model); i++) {
    g_autoptr(GhBuzzMember) member = g_list_model_get_item(model, i);
    gchar *author = g_strdup(gh_buzz_member_get_pubkey(member));
    g_hash_table_add(p->roster, author);
    g_ptr_array_add(p->authors, author);
  }
  GHashTableIter iter;
  gpointer key, pulse;
  g_hash_table_iter_init(&iter, p->statuses);
  while (g_hash_table_iter_next(&iter, &key, &pulse))
    if (!g_hash_table_contains(p->roster, key) || !((Pulse *)pulse)->live)
      g_hash_table_iter_remove(&iter);
  g_hash_table_remove_all(p->typing);
  if (p->authors->len) {
    p->query = g_cancellable_new();
    snapshot_batch(p);
  }
  schedule_expiry(p);
  changed(p);
}

static gboolean
heartbeat(gpointer data)
{
  GhBuzzPresence *p = data;
  p->heartbeat = 0;
  send_pulse(p, FALSE, "online", NULL, NULL, NULL);
  return G_SOURCE_REMOVE;
}

static void
scope_update(GhRelayScope *scope, const GhRelayUpdate *u, gpointer data)
{
  GhBuzzPresence *p = data;
  g_autoptr(GhBuzzWorkspace) owner = g_object_ref(p->owner);
  if (!current(p) || g_strcmp0(u->url, p->relay))
    return;
  gboolean typing = scope == p->streams[1].scope;
  Stream *s = &p->streams[typing];
  if (scope != s->scope)
    return;
  if (p->leaving) {
    if ((u->notice == GH_RELAY_NOTICE_OK && !g_strcmp0(s->pending, u->event_id)) ||
        u->notice == GH_RELAY_NOTICE_DISCONNECTED || u->notice == GH_RELAY_NOTICE_ERROR ||
        u->notice == GH_RELAY_NOTICE_CLOSED || u->notice == GH_RELAY_NOTICE_AUTH_REFUSED)
      gh_buzz_presence_stop(p);
    return;
  }
  switch (u->notice) {
  case GH_RELAY_NOTICE_EOSE:
    s->ready = u->authenticated && !u->incomplete;
    if (s->ready && !typing) {
      if (!p->query && p->authors->len) {
        p->query = g_cancellable_new();
        p->next_batch = 0;
        snapshot_batch(p);
      }
      send_pulse(p, FALSE, "online", NULL, NULL, NULL);
    }
    break;
  case GH_RELAY_NOTICE_EVENT:
    if (s->ready && u->authenticated && !u->stored &&
        admit(p, u->event_json, typing, TRUE, 0, 0, TRUE))
      changed(p);
    break;
  case GH_RELAY_NOTICE_AUTH:
    /* No write crosses a new challenge on this connection. */
    s->ready = FALSE;
    stop_send(s);
    if (!typing)
      remove_timer(p, &p->heartbeat);
    break;
  case GH_RELAY_NOTICE_OK:
    /* Both terminal outcomes consume this pulse. No replay on refusal. */
    if (!g_strcmp0(s->pending, u->event_id))
      *s->pending = 0;
    break;
  case GH_RELAY_NOTICE_CLOSED:
    if (u->auth_retry_pending)
      break;
    G_GNUC_FALLTHROUGH;
  case GH_RELAY_NOTICE_AUTH_REFUSED:
  case GH_RELAY_NOTICE_DISCONNECTED:
  case GH_RELAY_NOTICE_ERROR:
    s->ready = FALSE;
    stop_send(s);
    if (typing) {
      g_hash_table_remove_all(p->typing);
    } else {
      cancel(&p->query);
      remove_timer(p, &p->heartbeat);
      g_hash_table_remove_all(p->statuses);
      p->available = FALSE;
    }
    schedule_expiry(p);
    changed(p);
    break;
  default:
    break;
  }
}

static void
open_stream(GhBuzzPresence *p, gboolean typing)
{
  NostrFilters *filters = nostr_filters_new();
  NostrFilter *filter = nostr_filter_new();
  const int kind = typing ? GH_BUZZ_KIND_TYPING : GH_BUZZ_KIND_PRESENCE;
  nostr_filter_set_kinds(filter, &kind, 1);
  nostr_filter_set_limit_zero(filter, TRUE);
  if (typing)
    nostr_filter_tags_append(filter, "h", p->channel, NULL);
  nostr_filters_add(filters, filter);
  nostr_filter_free(filter);
  GhRelayScope *scope = gh_relay_scope_new(p->generation, filters, scope_update, p);
  if (gh_buzz_workspace_configure_scope(p->owner, scope)) {
    p->streams[typing].scope = gh_relay_scope_ref(scope);
    gh_relay_scope_start(scope);
  }
  gh_relay_scope_unref(scope);
}

typedef struct {
  GhBuzzWorkspace *owner;
  GhBuzzPresence *p;
  GCancellable *token, *scope;
  gboolean typing, offline;
  gint64 deadline;
  gchar id[65];
} Send;

static gboolean
can_send(GhBuzzPresence *p, gboolean typing, gboolean offline)
{
  return current(p) && (offline || (p->foreground && !p->leaving)) && p->streams[typing].ready &&
    (typing ? p->share_typing && p->writable && p->channel : p->share_presence);
}

static void
signed_pulse(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Send *send = data;
  GhBuzzPresence *p = send->p;
  Stream *s = &p->streams[send->typing];
  g_autofree gchar *wire = gh_account_controller_sign_finish(result, NULL);
  if (s->sign == send->token) {
    gboolean written = FALSE;
    g_clear_object(&s->sign);
    g_autoptr(NostrEvent) event = nostr_event_new();
    if (wire && (!send->scope || !g_cancellable_is_cancelled(send->scope)) &&
        can_send(p, send->typing, send->offline) &&
        gh_clock_get_monotonic_time(p->clock) < send->deadline &&
        nostr_event_deserialize_signed(event, wire, NULL) == NOSTR_EVENT_VALIDATION_OK &&
        g_str_equal(nostr_event_get_id(event), send->id) &&
        gh_relay_deny_policy_check(p->generation, p->relay, FALSE, NULL)) {
      g_strlcpy(s->pending, send->id, sizeof(s->pending));
      written = gh_relay_scope_send_event(s->scope, p->relay, wire, NULL);
      if (!written)
        *s->pending = 0;
      else if (!send->typing) {
        p->online_maybe_sent = !send->offline;
        if (send->offline)
          p->last_presence = -1; /* a fresh online transition, not a heartbeat */
      }
    }
    if (p->leaving && !written)
      gh_buzz_presence_stop(p);
  }
  g_clear_object(&send->scope);
  g_object_unref(send->token);
  g_object_unref(send->owner);
  g_free(send);
}

static void
send_pulse(GhBuzzPresence *p, gboolean typing, const gchar *status,
           const gchar *root, const gchar *parent, GCancellable *scope)
{
  gboolean offline = g_strcmp0(status, "offline") == 0;
  if (!can_send(p, typing, offline) || (scope && g_cancellable_is_cancelled(scope)))
    return;
  Stream *s = &p->streams[typing];
  const gint64 now = gh_clock_get_monotonic_time(p->clock);
  gint64 *last = typing ? &p->last_typing : &p->last_presence;
  gint64 interval = (typing ? TYPING_INTERVAL : HEARTBEAT_INTERVAL) * G_USEC_PER_SEC;
  gint64 remaining = *last >= 0 ? *last + interval - now : 0;
  if (!typing && !offline) {
    remove_timer(p, &p->heartbeat);
    p->heartbeat = gh_clock_timeout_add(p->clock, (remaining > 0 ? (remaining + 999) / 1000 :
      HEARTBEAT_INTERVAL * 1000), heartbeat, p, NULL);
  }
  if (!offline && remaining > 0)
    return;
  *last = now;
  stop_send(s);
  g_autoptr(NostrEvent) event = typing ? gh_buzz_wire_typing(p->channel, root, parent) : nostr_event_new();
  if (!event)
    return;
  if (!typing) {
    nostr_event_set_kind(event, GH_BUZZ_KIND_PRESENCE);
    nostr_event_set_content(event, status);
  }
  nostr_event_set_pubkey(event, p->account);
  nostr_event_set_created_at(event, gh_clock_get_unix(p->clock));
  Send *send = g_new0(Send, 1);
  if (nostr_event_compute_id(event, send->id) != NOSTR_EVENT_VALIDATION_OK) {
    g_free(send);
    return;
  }
  gchar *wire = nostr_event_serialize_compact(event);
  if (!wire) {
    g_free(send);
    return;
  }
  send->owner = g_object_ref(p->owner);
  send->p = p;
  send->typing = typing;
  send->offline = offline;
  send->deadline = now + (typing ? TYPING_TTL : offline ? OFFLINE_FRESHNESS : PRESENCE_TTL) * G_USEC_PER_SEC;
  s->sign = g_cancellable_new();
  send->token = g_object_ref(s->sign);
  send->scope = scope ? g_object_ref(scope) : NULL;
  gh_account_controller_sign_with_cancellable_async(p->accounts, wire, s->sign, signed_pulse, send);
  free(wire);
}

GhBuzzPresence *
gh_buzz_presence_new(GhBuzzWorkspace *owner, GhAccountController *accounts, GhNetHttp *http,
                    GhClock *clock, const gchar *account, const gchar *relay)
{
  GhBuzzPresence *p = g_new0(GhBuzzPresence, 1);
  p->owner = owner;
  p->accounts = accounts;
  p->http = http;
  p->clock = gh_clock_ref(clock);
  p->account = g_strdup(account);
  p->relay = g_strdup(relay);
  p->authors = g_ptr_array_new_with_free_func(g_free);
  p->roster = g_hash_table_new(g_str_hash, g_str_equal);
  p->snapshot_live = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  p->statuses = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  p->typing = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  p->last_presence = p->last_typing = -1;
  return p;
}

void
gh_buzz_presence_stop(GhBuzzPresence *p)
{
  p->active = p->available = p->leaving = p->online_maybe_sent = FALSE;
  cancel(&p->query);
  close_stream(&p->streams[0]);
  close_stream(&p->streams[1]);
  g_clear_pointer(&p->channel, g_free);
  remove_timer(p, &p->expiry);
  remove_timer(p, &p->heartbeat);
  remove_timer(p, &p->offline_expiry);
  g_hash_table_remove_all(p->statuses);
  g_hash_table_remove_all(p->typing);
  g_hash_table_remove_all(p->roster);
  g_hash_table_remove_all(p->snapshot_live);
  g_ptr_array_set_size(p->authors, 0);
}

static gboolean
offline_expired(gpointer data)
{
  GhBuzzPresence *p = data;
  p->offline_expiry = 0;
  gh_buzz_presence_stop(p);
  return G_SOURCE_REMOVE;
}

void
gh_buzz_presence_leave(GhBuzzPresence *p, gboolean share_presence)
{
  if (p->leaving && share_presence)
    return;
  if (!share_presence || !p->online_maybe_sent || !can_send(p, FALSE, TRUE)) {
    gh_buzz_presence_stop(p);
    return;
  }
  /* No live reads or normal sends after leaving. Keep just the existing
   * authenticated write connection for a fresh, best-effort offline pulse. */
  p->leaving = TRUE;
  p->available = FALSE;
  cancel(&p->query);
  close_stream(&p->streams[1]);
  remove_timer(p, &p->heartbeat);
  remove_timer(p, &p->expiry);
  g_hash_table_remove_all(p->statuses);
  g_hash_table_remove_all(p->typing);
  send_pulse(p, FALSE, "offline", NULL, NULL, NULL);
  if (!p->streams[0].sign) {
    gh_buzz_presence_stop(p);
    return;
  }
  /* Failure watchdog only: an unobserved OK never implies acceptance. */
  p->offline_expiry = gh_clock_timeout_add(p->clock, OFFLINE_FRESHNESS * 1000,
                                           offline_expired, p, NULL);
}

void
gh_buzz_presence_free(GhBuzzPresence *p)
{
  gh_buzz_presence_stop(p);
  g_hash_table_unref(p->roster);
  g_hash_table_unref(p->snapshot_live);
  g_hash_table_unref(p->statuses);
  g_hash_table_unref(p->typing);
  g_ptr_array_unref(p->authors);
  gh_clock_unref(p->clock);
  g_free(p->account);
  g_free(p->relay);
  g_free(p->relay_key);
  g_free(p);
}

void
gh_buzz_presence_start(GhBuzzPresence *p, guint64 generation, const gchar *relay_key)
{
  if (p->leaving)
    gh_buzz_presence_stop(p);
  if (p->active)
    return;
  p->active = TRUE;
  p->generation = generation;
  g_free(p->relay_key);
  p->relay_key = g_strdup(relay_key);
  open_stream(p, FALSE);
  gh_buzz_presence_roster_changed(p);
}

void
gh_buzz_presence_channel(GhBuzzPresence *p, const gchar *channel, gboolean writable)
{
  p->writable = writable;
  if (!writable)
    stop_send(&p->streams[1]);
  if (!current(p) || !g_strcmp0(channel, p->channel))
    return;
  close_stream(&p->streams[1]);
  g_hash_table_remove_all(p->typing);
  g_free(p->channel);
  p->channel = g_strdup(channel);
  if (p->channel)
    open_stream(p, TRUE);
  schedule_expiry(p);
  changed(p);
}

void
gh_buzz_presence_sharing(GhBuzzPresence *p, gboolean presence, gboolean typing,
                         gboolean foreground)
{
  gboolean was_foreground = p->foreground;
  gboolean was_sharing = p->share_presence;
  p->foreground = foreground;
  p->share_presence = presence;
  p->share_typing = typing;
  if (!typing || !foreground)
    stop_send(&p->streams[1]);
  if (!presence || !foreground) {
    remove_timer(p, &p->heartbeat);
    stop_send(&p->streams[0]);
    if (!presence)
      p->online_maybe_sent = FALSE;
    else if (was_foreground && was_sharing && p->online_maybe_sent)
      send_pulse(p, FALSE, "offline", NULL, NULL, NULL);
  } else if (!was_foreground || !was_sharing) {
    stop_send(&p->streams[0]);
    send_pulse(p, FALSE, "online", NULL, NULL, NULL);
  }
}

void
gh_buzz_presence_activity(GhBuzzPresence *p, const gchar *root, const gchar *parent,
                         GCancellable *scope)
{
  send_pulse(p, TRUE, NULL, root, parent, scope);
}

GhBuzzMemberPresence
gh_buzz_presence_get(GhBuzzPresence *p, const gchar *pubkey)
{
  Pulse *pulse = g_hash_table_lookup(p->statuses, pubkey);
  return pulse && pulse->until > gh_clock_get_monotonic_time(p->clock)
    ? pulse->status : GH_BUZZ_MEMBER_UNKNOWN;
}

gboolean
gh_buzz_presence_available(GhBuzzPresence *p)
{
  return p->available;
}

guint
gh_buzz_presence_typing_count(GhBuzzPresence *p, const gchar *root)
{
  guint count = 0;
  gint64 now = gh_clock_get_monotonic_time(p->clock);
  g_autofree gchar *prefix = g_strconcat(root ? root : "", "/", NULL);
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init(&iter, p->typing);
  while (g_hash_table_iter_next(&iter, &key, &value))
    count += ((Pulse *)value)->until > now && g_str_has_prefix(key, prefix);
  return count;
}
