#include "gh-relay-scope.h"
#include "gh-relay-auth-refusal.h"

#include <gio/gio.h>
#include <nostr-auth-session.h>
#include <nostr-event.h>
#include <string.h>

#define GH_MAX_RELAYS 16
#define GH_SEEN_LIMIT 4096
/* The session key of an endpoint's live REQ (one per connection). */
#define GH_SCOPE_REQ_KEY "req"
/* The session key prefix of an older page's REQ: "page:<sub>". */
#define GH_SCOPE_PAGE_KEY "page:"
#ifdef GH_RELAY_TEST_HOOKS
static guint test_seen_limit = GH_SEEN_LIMIT;

void
gh_relay_scope_test_set_seen_limit(guint limit)
{
  test_seen_limit = limit ? limit : GH_SEEN_LIMIT;
}
#define SCOPE_SEEN_LIMIT test_seen_limit
#else
#define SCOPE_SEEN_LIMIT GH_SEEN_LIMIT
#endif

/* One filter's part of the current answer, while paging (nostrc-cpwf). */
typedef struct {
  guint count;                 /* events of the answer matching it */
  gint64 oldest;               /* their oldest created_at; G_MAXINT64: none */
  gint64 until;                /* the answer's until; G_MAXINT64: the live REQ */
  guint max_count;             /* most events one answer of this round brought: a
                                * lower bound on the relay's cap (review B2) */
  gboolean open;               /* older events may remain: page it */
} PageFilter;

typedef struct {
  GhRelayScope *scope;         /* owner; endpoints never outlive it */
  gchar *url;
  gboolean address_user_selected; /* explicit user destination, subject to network settings */
  gboolean address_trusted; /* explicitly account-owned destination */
  gpointer handle;
  gboolean eose;
  gboolean req_closed;       /* live-only: a new REQ must precede another EOSE */
  gboolean opened;
  GhRelayAuthMode auth_mode;   /* caller's identity choice; NONE default */
  /* NIP-42 of the current connection (nostrc-090as): libnostr's session holds
   * the REQ's auth-required CLOSED (GH_SCOPE_REQ_KEY) until the AUTH ends. */
  NostrAuthSession *session;
  GhRelayAuthAttempt *attempt; /* the session's attempt being signed */
  guint64 attempt_token;
  /* Overflow recovery (nostrc-5rfp), per connection. */
  guint overflow_retries;
  guint recover_source;        /* idle re-issuing the REQ */
  /* Backfill paging (nostrc-cpwf), per round (one live REQ's answer). */
  gboolean live_eose;          /* the live REQ's own EOSE arrived */
  PageFilter *pf;              /* per scope filter; NULL until needed */
  GhRelayScope *page;          /* the older page in flight */
  guint *page_map;             /* page filter index -> scope filter index */
  guint pages;                 /* older pages of this round */
  guint page_events;           /* events the page in flight delivered */
  gboolean page_ended;         /* its EOSE or failure seen; judged by the idle */
  gboolean page_failed;
  gboolean incomplete;         /* older events of this round could not be fetched */
  guint settle_source;         /* idle judging an answer */
  /* Callers' older pages on this connection (nostrc-qp24.4.11): sub ->
   * GhRelayPage, borrowed; a page removes itself when it ends. */
  GHashTable *page_subs;
} GhEndpoint;

/* An older page's REQ on an endpoint's connection (gh_relay_scope_open_page()). */
struct _GhRelayPage {
  gint refs;
  GhRelayScope *scope;         /* strong: a page keeps its scope alive */
  GhEndpoint *endpoint;        /* NULL once ended or closed */
  guint sub;                   /* the scope's serial; never reused */
  guint64 connection;          /* the session's connection generation it was sent on */
  NostrFilters *filters;
  GhRelayPageFunc callback;
  gpointer user_data;
  GHashTable *seen;            /* event ids this page delivered */
  gboolean eose;
  gboolean ended;              /* CLOSED, ERROR or DISCONNECTED: no more frames */
  gboolean closed;             /* gh_relay_page_close(): no more callbacks */
};

struct _GhRelayScope {
  gboolean live_only;
  gboolean require_authenticated;
  gint refs;
  guint64 generation;
  NostrFilters *filters;
  GhRelayTransport transport;
  GhRelayAuthTransport auth_transport;
  GhRelayWriteTransport write_transport;
  GhRelaySubTransport sub_transport;
  gpointer transport_data;
  GhRelayScopeFunc callback;
  gpointer user_data;
  GHashTable *endpoints;
  GHashTable *seen;
  GQueue seen_order;
  GhRelayAuthSigner *signer;   /* account signer, for ACCOUNT URLs only */
  gchar *isolation;            /* Tor stream isolation label */
  gboolean started;
  gboolean cancelled;
  gboolean signer_control;
  /* Backfill paging (nostrc-cpwf); page_limit 0: off. */
  guint page_limit;
  guint max_pages;
  gboolean backfill_paused;
  gboolean *pageable;          /* per filter: no limit of its own */
  guint next_sub;              /* the last older page's sub serial */
};

/* gh_relay_scope_new()'s transport (gh_relay_scope_set_default_transport()). */
static GMutex default_lock;
static GhRelayTransport default_transport;
static GhRelayAuthTransport default_auth;
static gpointer default_data;
static gboolean default_set;
static GhRelayWriteTransport default_write;
static GhEndpoint *active_endpoint(GhRelayScope *scope, const gchar *url);
static gboolean default_write_set;
static GhRelaySubTransport default_sub;
static gboolean default_sub_set;

/* Forgets the connection's NIP-42 state and drops a pending AUTH; a held
 * CLOSED is superseded by whatever ended the connection. */
static void
reset_auth(GhEndpoint *endpoint)
{
  g_clear_pointer(&endpoint->attempt, gh_relay_auth_attempt_drop);
  nostr_auth_session_new_connection(endpoint->session);
}

static gboolean
endpoint_authenticated(const GhEndpoint *endpoint)
{
  return nostr_auth_session_is_authenticated(endpoint->session);
}

static void
stop_recovery(GhEndpoint *endpoint)
{
  if (endpoint->recover_source) {
    g_source_remove(endpoint->recover_source);
    endpoint->recover_source = 0;
  }
}

/* Ends this round's paging: the page in flight is cancelled, the answer
 * forgotten. The next live REQ's EOSE starts a new round. */
static void
reset_paging(GhEndpoint *endpoint)
{
  if (endpoint->settle_source) {
    g_source_remove(endpoint->settle_source);
    endpoint->settle_source = 0;
  }
  if (endpoint->page) {
    GhRelayScope *page = g_steal_pointer(&endpoint->page);
    gh_relay_scope_cancel(page);
    gh_relay_scope_unref(page);
  }
  g_clear_pointer(&endpoint->page_map, g_free);
  endpoint->live_eose = FALSE;
  endpoint->pages = 0;
  endpoint->page_ended = FALSE;
  endpoint->page_failed = FALSE;
  endpoint->incomplete = FALSE;
  if (endpoint->scope->pageable) {
    for (size_t i = 0; endpoint->pf && i < endpoint->scope->filters->count; i++) {
      endpoint->pf[i].count = 0;
      endpoint->pf[i].oldest = G_MAXINT64;
      endpoint->pf[i].until = G_MAXINT64;
      endpoint->pf[i].max_count = 0;
      endpoint->pf[i].open = FALSE;
    }
  }
}

/* Takes @page off its endpoint: frames for its sub are dropped from now on.
 * @close_sub: also end its REQ in the transport (not for a connection that
 * is gone, nor a handle about to close). */
static void
page_detach(GhRelayPage *page, gboolean close_sub)
{
  GhEndpoint *endpoint = page->endpoint;
  if (!endpoint)
    return;
  page->endpoint = NULL;
  g_hash_table_remove(endpoint->page_subs, GUINT_TO_POINTER(page->sub));
  GhRelayScope *scope = endpoint->scope;
  if (close_sub && endpoint->opened && !scope->cancelled)
    scope->sub_transport.close_sub(endpoint->handle, page->sub, scope->transport_data);
}

static void
end_page(GhRelayPage *page, gboolean close_sub)
{
  page->ended = TRUE;
  page_detach(page, close_sub);
}

/* Ends every page of @endpoint without a callback (cancel, teardown). */
static void
drop_pages(GhEndpoint *endpoint)
{
  if (!endpoint->page_subs)
    return;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, endpoint->page_subs);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    GhRelayPage *page = value;
    page->endpoint = NULL;
    page->ended = TRUE;
    g_hash_table_iter_remove(&iter);
  }
}

static void
endpoint_free(gpointer data)
{
  GhEndpoint *endpoint = data;
  drop_pages(endpoint);
  g_clear_pointer(&endpoint->page_subs, g_hash_table_unref);
  stop_recovery(endpoint);
  reset_paging(endpoint);
  g_clear_pointer(&endpoint->attempt, gh_relay_auth_attempt_drop);
  nostr_auth_session_free(endpoint->session);
  g_free(endpoint->pf);
  g_free(endpoint->url);
  g_free(endpoint);
}

static void
emit_update(GhRelayScope *scope, const GhRelayUpdate *update)
{
  if (!scope->cancelled && scope->callback) {
    gh_relay_scope_ref(scope);
    scope->callback(scope, update, scope->user_data);
    gh_relay_scope_unref(scope);
  }
}

GhRelayScope *
gh_relay_scope_new_with_transport(guint64 generation, NostrFilters *filters,
                                  const GhRelayTransport *transport,
                                  gpointer transport_data, GhRelayScopeFunc callback,
                                  gpointer user_data)
{
  g_return_val_if_fail(filters != NULL, NULL);
  g_return_val_if_fail(transport && transport->open && transport->close, NULL);

  GhRelayScope *scope = g_new0(GhRelayScope, 1);
  scope->refs = 1;
  scope->generation = generation;
  scope->filters = filters;
  scope->transport = *transport;
  scope->transport_data = transport_data;
  scope->callback = callback;
  scope->user_data = user_data;
  scope->endpoints = g_hash_table_new_full(g_str_hash, g_str_equal, NULL,
                                            endpoint_free);
  scope->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  g_queue_init(&scope->seen_order);
  scope->isolation = g_uuid_string_random();
  return scope;
}

void
gh_relay_scope_set_default_transport(const GhRelayTransport *transport,
                                     const GhRelayAuthTransport *auth,
                                     gpointer transport_data)
{
  g_return_if_fail(!transport || (transport->open && transport->close));
  g_return_if_fail(!auth || (auth->send_auth && auth->resubscribe));
  g_mutex_lock(&default_lock);
  default_set = transport != NULL;
  memset(&default_transport, 0, sizeof default_transport);
  memset(&default_auth, 0, sizeof default_auth);
  memset(&default_write, 0, sizeof default_write);
  default_write_set = FALSE;
  memset(&default_sub, 0, sizeof default_sub);
  default_sub_set = FALSE;
  default_data = NULL;
  if (transport) {
    default_transport = *transport;
    if (auth)
      default_auth = *auth;
    default_data = transport_data;
  }
  g_mutex_unlock(&default_lock);
}

GhRelayScope *
gh_relay_scope_new(guint64 generation, NostrFilters *filters,
                   GhRelayScopeFunc callback, gpointer user_data)
{
  GhRelayTransport transport = gh_relay_gnostr_transport;
  GhRelayAuthTransport auth = gh_relay_gnostr_auth_transport;
  GhRelayWriteTransport write = gh_relay_gnostr_write_transport;
  GhRelaySubTransport sub = gh_relay_gnostr_sub_transport;
  gpointer data = NULL;
  g_mutex_lock(&default_lock);
  if (default_set) {
    transport = default_transport;
    auth = default_auth;
    data = default_data;
    if (default_write_set)
      write = default_write;
    else
      memset(&write, 0, sizeof write);
    if (default_sub_set)
      sub = default_sub;
    else
      memset(&sub, 0, sizeof sub);
  }
  g_mutex_unlock(&default_lock);
  GhRelayScope *scope = gh_relay_scope_new_with_transport(generation, filters, &transport,
                                                          data, callback, user_data);
  if (scope && auth.send_auth)
    scope->auth_transport = auth;
  if (scope) {
    scope->write_transport = write;
    scope->sub_transport = sub;
  }
  return scope;
}

void
gh_relay_scope_set_default_sub_transport(const GhRelaySubTransport *sub)
{
  g_return_if_fail(!sub || (sub->open_sub && sub->close_sub));
  g_mutex_lock(&default_lock);
  memset(&default_sub, 0, sizeof default_sub);
  default_sub_set = sub != NULL;
  if (sub)
    default_sub = *sub;
  g_mutex_unlock(&default_lock);
}

void
gh_relay_scope_set_sub_transport(GhRelayScope *scope, const GhRelaySubTransport *sub)
{
  g_return_if_fail(scope != NULL);
  g_return_if_fail(!sub || (sub->open_sub && sub->close_sub));
  memset(&scope->sub_transport, 0, sizeof scope->sub_transport);
  if (sub)
    scope->sub_transport = *sub;
}

void
gh_relay_scope_set_default_write_transport(const GhRelayWriteTransport *write)
{
  g_mutex_lock(&default_lock);
  memset(&default_write, 0, sizeof default_write);
  default_write_set = write != NULL && write->send_event != NULL;
  if (default_write_set)
    default_write = *write;
  g_mutex_unlock(&default_lock);
}

void
gh_relay_scope_set_write_transport(GhRelayScope *scope, const GhRelayWriteTransport *write)
{
  g_return_if_fail(scope != NULL);
  if (write && write->send_event)
    scope->write_transport = *write;
  else
    memset(&scope->write_transport, 0, sizeof scope->write_transport);
}

gboolean
gh_relay_scope_send_event(GhRelayScope *scope, const gchar *url,
                          const gchar *signed_event_json, GError **error)
{
  g_return_val_if_fail(scope != NULL && signed_event_json != NULL, FALSE);
  if (!scope->write_transport.send_event) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                        "relay scope cannot write events");
    return FALSE;
  }
  GhEndpoint *endpoint = active_endpoint(scope, url);
  if (!endpoint) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        "relay not open in this scope");
    return FALSE;
  }
  return scope->write_transport.send_event(endpoint->handle, signed_event_json,
                                           scope->transport_data, error);
}

void
gh_relay_scope_set_signer_control(GhRelayScope *scope)
{
  g_return_if_fail(scope && !scope->started);
  scope->signer_control = TRUE;
}
gboolean gh_relay_scope_is_signer_control(const GhRelayScope *scope) { return scope->signer_control; }

gchar *
gh_relay_group_isolation(const gchar *account, const gchar *url)
{
  g_autofree gchar *acct = g_compute_checksum_for_string(G_CHECKSUM_SHA256, account, -1);
  g_autofree gchar *relay = g_compute_checksum_for_string(G_CHECKSUM_SHA256, url, -1);
  return g_strconcat(acct, "/group/", relay, NULL);
}

void
gh_relay_scope_set_isolation(GhRelayScope *scope, const gchar *isolation)
{
  g_return_if_fail(scope != NULL && !scope->started);
  g_return_if_fail(isolation != NULL && *isolation);
  g_free(scope->isolation);
  scope->isolation = g_strdup(isolation);
}

const gchar *
gh_relay_scope_get_isolation(const GhRelayScope *scope)
{
  g_return_val_if_fail(scope != NULL, NULL);
  return scope->isolation;
}

void
gh_relay_scope_set_auth_transport(GhRelayScope *scope,
                                  const GhRelayAuthTransport *auth)
{
  g_return_if_fail(scope != NULL && !scope->started);
  g_return_if_fail(!auth || (auth->send_auth && auth->resubscribe));
  if (auth)
    scope->auth_transport = *auth;
  else
    memset(&scope->auth_transport, 0, sizeof scope->auth_transport);
}

GhRelayScope *
gh_relay_scope_ref(GhRelayScope *scope)
{
  g_return_val_if_fail(scope != NULL, NULL);
  g_atomic_int_inc(&scope->refs);
  return scope;
}

void
gh_relay_scope_cancel(GhRelayScope *scope)
{
  g_return_if_fail(scope != NULL);
  if (scope->cancelled)
    return;
  scope->cancelled = TRUE;
  scope->generation++;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, scope->endpoints);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    GhEndpoint *endpoint = value;
    stop_recovery(endpoint);
    reset_paging(endpoint);
    drop_pages(endpoint);
    reset_auth(endpoint); /* the revoked generation signs nothing more */
    if (endpoint->opened) {
      endpoint->opened = FALSE;
      scope->transport.close(endpoint->handle, scope->transport_data);
      endpoint->handle = NULL;
    }
  }
}

void
gh_relay_scope_unref(GhRelayScope *scope)
{
  if (!scope || !g_atomic_int_dec_and_test(&scope->refs))
    return;
  gh_relay_scope_cancel(scope);
  gh_relay_auth_signer_unref(scope->signer);
  g_hash_table_unref(scope->endpoints);
  g_hash_table_unref(scope->seen);
  g_queue_clear_full(&scope->seen_order, g_free);
  nostr_filters_free(scope->filters);
  g_free(scope->pageable);
  g_free(scope->isolation);
  g_free(scope);
}

void
gh_relay_scope_set_backfill_paging(GhRelayScope *scope, guint limit, guint max_pages)
{
  g_return_if_fail(scope != NULL && !scope->started);
  g_return_if_fail(limit >= 1 && limit <= G_MAXINT && max_pages >= 1);
  scope->page_limit = limit;
  scope->max_pages = max_pages;
  g_free(scope->pageable);
  scope->pageable = g_new0(gboolean, scope->filters->count + 1);
  for (size_t i = 0; i < scope->filters->count; i++) {
    NostrFilter *filter = &scope->filters->filters[i];
    if (nostr_filter_get_limit_zero(filter) || nostr_filter_get_limit(filter) > 0)
      continue;   /* "only the newest N": never paged */
    scope->pageable[i] = TRUE;
    nostr_filter_set_limit(filter, (int)limit);
  }
}

guint64
gh_relay_scope_get_generation(const GhRelayScope *scope)
{
  return scope ? scope->generation : 0;
}

gboolean
gh_relay_scope_set_account_signer(GhRelayScope *scope, GhRelayAuthSigner *signer,
                                  GError **error)
{
  g_return_val_if_fail(scope != NULL, FALSE);
  if (scope->cancelled) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "relay scope cancelled");
    return FALSE;
  }
  if (scope->started) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                        "set the AUTH signer before the scope starts");
    return FALSE;
  }
  if (signer && (gh_relay_auth_signer_is_revoked(signer) ||
                 gh_relay_auth_signer_get_generation(signer) != scope->generation)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "AUTH signer does not belong to this account generation");
    return FALSE;
  }
  if (!signer) {
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, scope->endpoints);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
      if (((GhEndpoint *)value)->auth_mode == GH_RELAY_AUTH_ACCOUNT) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                            "a URL still authenticates as the account");
        return FALSE;
      }
    }
  }
  if (signer)
    gh_relay_auth_signer_ref(signer);
  gh_relay_auth_signer_unref(scope->signer);
  scope->signer = signer;
  return TRUE;
}

static guint64 sync_identity(GhRelayScope *scope, GhEndpoint *endpoint);

static void
open_endpoint(GhRelayScope *scope, GhEndpoint *endpoint)
{
  g_autoptr(GError) error = NULL;
  gh_relay_scope_ref(scope);
  gpointer handle = scope->transport.open(scope, endpoint->url, scope->filters,
                                           scope->transport_data, &error);
  if (scope->cancelled) {
    if (handle)
      scope->transport.close(handle, scope->transport_data);
  } else if (handle) {
    endpoint->handle = handle;
    endpoint->opened = TRUE;
    sync_identity(scope, endpoint); /* nothing is held yet: never signs */
  } else {
    GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_ERROR,
                             .url = endpoint->url,
                             .detail = error ? error->message : "relay open failed",
                             .refused = error &&
                               (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED) ||
                                g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT)) };
    emit_update(scope, &update);
  }
  gh_relay_scope_unref(scope);
}

gboolean
gh_relay_url_validate(const gchar *url, GError **error)
{
  g_autoptr(GUri) uri = url ? g_uri_parse(url, G_URI_FLAGS_NONE, NULL) : NULL;
  const gchar *scheme = uri ? g_uri_get_scheme(uri) : NULL;
  const gchar *host = uri ? g_uri_get_host(uri) : NULL;
  if (!host || !*host ||
      (g_strcmp0(scheme, "ws") != 0 && g_strcmp0(scheme, "wss") != 0) ||
      g_uri_get_userinfo(uri) != NULL) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "relay URL must be ws(s) with a host and no credentials");
    return FALSE;
  }
  return TRUE;
}

gboolean
gh_relay_scope_add_url(GhRelayScope *scope, const gchar *url, GError **error)
{
  g_return_val_if_fail(scope != NULL, FALSE);
  if (scope->cancelled) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "relay scope cancelled");
    return FALSE;
  }
  if (!gh_relay_url_validate(url, error))
    return FALSE;
  if (g_hash_table_contains(scope->endpoints, url))
    return TRUE;
  if (g_hash_table_size(scope->endpoints) >= GH_MAX_RELAYS) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NO_SPACE,
                        "relay scope exceeds 16 URLs");
    return FALSE;
  }
  NostrAuthSession *session = nostr_auth_session_new(url, NOSTR_RELAY_AUTH_ON_DEMAND,
                                                     NOSTR_AUTH_SESSION_REPORT_UNCHALLENGED);
  if (!session) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "could not allocate the relay's AUTH session");
    return FALSE;
  }
  GhEndpoint *endpoint = g_new0(GhEndpoint, 1);
  endpoint->scope = scope;
  endpoint->url = g_strdup(url);
  endpoint->session = session;
  g_hash_table_insert(scope->endpoints, endpoint->url, endpoint);
  if (scope->started)
    open_endpoint(scope, endpoint);
  return TRUE;
}

void
gh_relay_scope_start(GhRelayScope *scope)
{
  g_return_if_fail(scope != NULL);
  if (scope->started || scope->cancelled)
    return;
  scope->started = TRUE;
  gh_relay_scope_ref(scope);
  GList *endpoints = g_hash_table_get_values(scope->endpoints);
  for (GList *item = endpoints; item && !scope->cancelled; item = item->next)
    open_endpoint(scope, item->data);
  g_list_free(endpoints);
  gh_relay_scope_unref(scope);
}

static GhEndpoint *
active_endpoint(GhRelayScope *scope, const gchar *url)
{
  if (!scope || scope->cancelled || !scope->started || !url)
    return NULL;
  GhEndpoint *endpoint = g_hash_table_lookup(scope->endpoints, url);
  return endpoint && endpoint->opened ? endpoint : NULL;
}

/* Counts @event into this round's answer for every pageable scope filter
 * that @filters (the scope's own, or a page's, through @map) matches. */
static void
ensure_page_filters(GhRelayScope *scope, GhEndpoint *endpoint)
{
  if (endpoint->pf)
    return;
  endpoint->pf = g_new0(PageFilter, scope->filters->count + 1);
  for (size_t i = 0; i < scope->filters->count; i++) {
    endpoint->pf[i].oldest = G_MAXINT64;
    endpoint->pf[i].until = G_MAXINT64;
  }
}

static void
count_answer(GhRelayScope *scope, GhEndpoint *endpoint, NostrEvent *event,
             NostrFilters *filters, const guint *map)
{
  ensure_page_filters(scope, endpoint);
  gint64 created_at = nostr_event_get_created_at(event);
  for (size_t j = 0; j < filters->count; j++) {
    size_t i = map ? map[j] : j;
    if (!scope->pageable[i] || !nostr_filter_matches(&filters->filters[j], event))
      continue;
    endpoint->pf[i].count++;
    endpoint->pf[i].oldest = MIN(endpoint->pf[i].oldest, created_at);
  }
}

/* A verified event of @url's answer: once per id, to the caller. */
static void
deliver_event(GhRelayScope *scope, GhEndpoint *endpoint, const gchar *event_json,
              const gchar *id, gboolean stored)
{
  if (g_hash_table_contains(scope->seen, id))
    return;
  g_hash_table_add(scope->seen, g_strdup(id));
  g_queue_push_tail(&scope->seen_order, g_strdup(id));
  if (g_queue_get_length(&scope->seen_order) > SCOPE_SEEN_LIMIT) {
    gchar *oldest = g_queue_pop_head(&scope->seen_order);
    g_hash_table_remove(scope->seen, oldest);
    g_free(oldest);
  }
  GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_EVENT, .url = endpoint->url,
                           .event_json = event_json, .event_id = id,
                           .backfill = !endpoint->eose, .stored = stored,
                           .authenticated = endpoint_authenticated(endpoint) };
  emit_update(scope, &update);
}

void
gh_relay_scope_require_authenticated_events(GhRelayScope *scope)
{
  g_return_if_fail(!scope->started);
  scope->require_authenticated = TRUE;
}

void
gh_relay_scope_set_live_only(GhRelayScope *scope)
{
  g_return_if_fail(!scope->started);
  scope->live_only = TRUE;
}

/* The signed NIP-01 event of @event_json with its id in @id, or NULL. A
 * GNostr subscription's events had their signature checked by libnostr. */
static NostrEvent *
verified_event(const gchar *event_json, gboolean signature_verified, char id[65])
{
  NostrEvent *event = event_json ? nostr_event_new() : NULL;
  if (!event)
    return NULL;
  if (nostr_event_deserialize_signed(event, event_json, NULL) == NOSTR_EVENT_VALIDATION_OK &&
      (signature_verified ? nostr_event_validate_id(event, id)
                          : nostr_event_validate(event, id)) == NOSTR_EVENT_VALIDATION_OK)
    return event;
  nostr_event_free(event);
  return NULL;
}

static void
scope_event(GhRelayScope *scope, const gchar *url, const gchar *event_json,
            gboolean signature_verified)
{
  GhEndpoint *endpoint = active_endpoint(scope, url);
  if (!endpoint || !event_json || (scope->require_authenticated && !endpoint_authenticated(endpoint)) ||
      (scope->live_only && (!endpoint->eose || endpoint->req_closed)))
    return;
  char id[65];
  NostrEvent *event = verified_event(event_json, signature_verified, id);
  if (!event)
    return;
  /* The live REQ's stored answer, counted before deduplication: another
   * relay's copy does not make this relay's answer shorter. */
  if (scope->pageable && !endpoint->live_eose)
    count_answer(scope, endpoint, event, scope->filters, NULL);
  nostr_event_free(event);
  /* Stored: the live REQ's answer before its own EOSE; after it, live
   * traffic, even while the URL's older pages are still coming (iihf). */
  deliver_event(scope, endpoint, event_json, id, !endpoint->live_eose && !endpoint->eose);
}

void
gh_relay_scope_event(GhRelayScope *scope, const gchar *url, const gchar *event_json)
{
  scope_event(scope, url, event_json, FALSE);
}

void
gh_relay_scope_event_from_gnostr(GhRelayScope *scope, const gchar *url, const gchar *event_json)
{
  scope_event(scope, url, event_json, TRUE);
}

static void
finish_backfill(GhRelayScope *scope, GhEndpoint *endpoint)
{
  endpoint->eose = TRUE;
  if (endpoint->incomplete)
    g_debug("relay scope: %s's backfill is incomplete after %u older pages",
            endpoint->url, endpoint->pages);
  GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_EOSE, .url = endpoint->url,
                           .incomplete = endpoint->incomplete, .authenticated = endpoint_authenticated(endpoint) };
  emit_update(scope, &update);
}

static gboolean settle_now(gpointer data);

/* Answers are judged from an idle: never inside a transport callback, where
 * a page's own connection cannot be torn down. */
static void
schedule_settle(GhEndpoint *endpoint)
{
  if (!endpoint->settle_source && !endpoint->scope->backfill_paused)
    endpoint->settle_source = g_idle_add(settle_now, endpoint);
}

void
gh_relay_scope_pause_backfill(GhRelayScope *scope, gboolean paused)
{
  if (scope->cancelled || scope->backfill_paused == paused)
    return;
  scope->backfill_paused = paused;
  if (paused)
    return;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, scope->endpoints);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    GhEndpoint *endpoint = value;
    if (endpoint->opened && endpoint->live_eose && !endpoint->eose &&
        (!endpoint->page || endpoint->page_ended))
      schedule_settle(endpoint);
  }
}

/* The answer for scope filter @i has ended: may older events remain? */
static void
judge_filter(GhRelayScope *scope, GhEndpoint *endpoint, size_t i)
{
  PageFilter *p = &endpoint->pf[i];
  p->open = FALSE;
  /* Perhaps cut short by the relay: at least the threshold. A page that got
   * no older than its until (stuck in one second) is cut only if it is no
   * smaller than the largest answer of this round (review B2): that relay's
   * cap is at least max_count, so a smaller stuck page holds everything the
   * relay has there -- 20 or more events in the window's oldest second must
   * not look like a cut page forever. The largest-answer rule is for stuck
   * pages only (final review N2): an answer can exceed the relay's real cap
   * (a live event before EOSE, as khatru sends; caps by time or bytes), and
   * a page that made progress but came back smaller than that inflated
   * count may still be cut: it pages on. max_count is clamped to the page
   * limit for the same reason. */
  gboolean stuck = p->oldest >= p->until;
  gboolean cut = p->count >= gh_relay_page_threshold(scope->page_limit) &&
                 (!stuck || p->count >= p->max_count);
  p->max_count = MIN(MAX(p->max_count, p->count), scope->page_limit);
  if (cut) {
    /* until is inclusive, so the next page repeats the boundary second (the
     * relay may have cut inside it); a page that got no older holds more
     * than a page in that one second: step over it, and the answer is
     * incomplete. */
    gint64 next = p->oldest;
    if (next >= p->until) {
      next = p->until - 1;
      endpoint->incomplete = TRUE;
    }
    gint64 since = nostr_filter_get_since_i64(&scope->filters->filters[i]);
    if (next >= 0 && next >= since) {
      p->until = next;
      p->open = TRUE;
    }
  }
  p->count = 0;
  p->oldest = G_MAXINT64;
}

static void on_page_update(GhRelayScope *page, const GhRelayUpdate *update, gpointer data);

/* One older page for every open filter, on a fresh connection to the same
 * URL with the same AUTH identity and Tor isolation. */
static gboolean
start_page(GhRelayScope *scope, GhEndpoint *endpoint)
{
  NostrFilters *filters = nostr_filters_new();
  if (!filters)
    return FALSE;
  g_clear_pointer(&endpoint->page_map, g_free);
  endpoint->page_map = g_new0(guint, scope->filters->count + 1);
  guint n = 0;
  for (size_t i = 0; i < scope->filters->count; i++) {
    if (!scope->pageable[i] || !endpoint->pf[i].open)
      continue;
    NostrFilter *filter = nostr_filter_copy(&scope->filters->filters[i]);
    if (!filter) {
      nostr_filters_free(filters);
      return FALSE;
    }
    nostr_filter_set_until_i64(filter, endpoint->pf[i].until);
    nostr_filter_set_limit(filter, (int)scope->page_limit);
    gboolean added = nostr_filters_add(filters, filter);
    nostr_filter_free(filter); /* contents moved into the vector */
    if (!added) {
      nostr_filters_free(filters);
      return FALSE;
    }
    endpoint->page_map[n++] = (guint)i;
  }
  GhRelayScope *page = gh_relay_scope_new_with_transport(scope->generation, filters,
                                                         &scope->transport,
                                                         scope->transport_data,
                                                         on_page_update, endpoint);
  page->auth_transport = scope->auth_transport;
  page->require_authenticated = scope->require_authenticated;
  page->signer_control = scope->signer_control;
  g_free(page->isolation);
  page->isolation = g_strdup(scope->isolation);
  if (scope->signer)
    page->signer = gh_relay_auth_signer_ref(scope->signer);
  if (!gh_relay_scope_add_url(page, endpoint->url, NULL) ||
      !gh_relay_scope_set_url_auth(page, endpoint->url, endpoint->auth_mode, NULL) ||
      !gh_relay_scope_set_url_address_trusted(page, endpoint->url, endpoint->address_trusted, NULL) ||
      !gh_relay_scope_set_url_address_user_selected(page, endpoint->url,
                                                    endpoint->address_user_selected, NULL)) {
    gh_relay_scope_unref(page);
    return FALSE;
  }
  endpoint->page = page;
  endpoint->page_ended = FALSE;
  endpoint->page_failed = FALSE;
  endpoint->pages++;
  endpoint->page_events = 0;
  gh_relay_scope_start(page);
  return TRUE;
}

static gboolean
settle_now(gpointer data)
{
  GhEndpoint *endpoint = data;
  GhRelayScope *scope = endpoint->scope;
  endpoint->settle_source = 0;
  if (scope->cancelled || scope->backfill_paused || !endpoint->opened ||
      endpoint->eose || !endpoint->live_eose)
    return G_SOURCE_REMOVE;
  gh_relay_scope_ref(scope);
  if (endpoint->page) {
    if (!endpoint->page_ended)
      goto out;
    GhRelayScope *page = g_steal_pointer(&endpoint->page);
    gh_relay_scope_cancel(page);
    for (size_t j = 0; !endpoint->page_failed && j < page->filters->count; j++)
      judge_filter(scope, endpoint, endpoint->page_map[j]);
    gh_relay_scope_unref(page);
    if (endpoint->page_failed) {
      endpoint->incomplete = TRUE;
      finish_backfill(scope, endpoint);
      goto out;
    }
  } else {
    ensure_page_filters(scope, endpoint);   /* the live answer may have been empty */
    for (size_t i = 0; i < scope->filters->count; i++)
      if (scope->pageable[i])
        judge_filter(scope, endpoint, i);
  }
  gboolean open = FALSE;
  for (size_t i = 0; i < scope->filters->count; i++)
    open |= scope->pageable[i] && endpoint->pf[i].open;
  if (!open) {
    finish_backfill(scope, endpoint);
  } else if (endpoint->pages >= scope->max_pages || !start_page(scope, endpoint)) {
    endpoint->incomplete = TRUE;   /* the page budget ran out, or no page could start */
    finish_backfill(scope, endpoint);
  }
out:
  gh_relay_scope_unref(scope);
  return G_SOURCE_REMOVE;
}

/* The older page's answer, as the URL's own backfill. */
static void
on_page_update(GhRelayScope *page, const GhRelayUpdate *update, gpointer data)
{
  GhEndpoint *endpoint = data;
  GhRelayScope *scope = endpoint->scope;
  if (page != endpoint->page || endpoint->page_ended || scope->cancelled || !endpoint->opened)
    return;
  switch (update->notice) {
  case GH_RELAY_NOTICE_EVENT: {
    /* limit is advisory: a relay that answers a page with far more than it
     * asked for is treated as a failed page (review B4) instead of being
     * paged on without bound. */
    if (++endpoint->page_events > GH_RELAY_PAGE_OVERRUN * scope->page_limit * page->filters->count) {
      g_debug("relay scope: an older page from %s ignores its limit", endpoint->url);
      endpoint->page_ended = TRUE;
      endpoint->page_failed = TRUE;
      schedule_settle(endpoint);
      break;
    }
    /* The page verified it; count it against the page's filters. */
    NostrEvent *event = nostr_event_new();
    if (event && nostr_event_deserialize_compact(event, update->event_json, NULL) == 1)
      count_answer(scope, endpoint, event, page->filters, endpoint->page_map);
    if (event)
      nostr_event_free(event);
    deliver_event(scope, endpoint, update->event_json, update->event_id, TRUE);
    break;
  }
  case GH_RELAY_NOTICE_EOSE:
    endpoint->page_ended = TRUE;
    endpoint->page_failed |= scope->require_authenticated && !update->authenticated;
    schedule_settle(endpoint);
    break;
  case GH_RELAY_NOTICE_AUTH_REFUSED:
    if (scope->require_authenticated)
      emit_update(scope, update);
    break;
  case GH_RELAY_NOTICE_CLOSED:
    if (update->auth_retry_pending)
      break;
    G_GNUC_FALLTHROUGH;
  case GH_RELAY_NOTICE_ERROR:
  case GH_RELAY_NOTICE_DISCONNECTED:
    g_debug("relay scope: an older page from %s failed: %s", endpoint->url,
            update->detail ? update->detail : "connection lost");
    endpoint->page_ended = TRUE;
    endpoint->page_failed = TRUE;
    schedule_settle(endpoint);
    break;
  case GH_RELAY_NOTICE_RELAY_NOTICE:
  case GH_RELAY_NOTICE_AUTH:
  case GH_RELAY_NOTICE_OK:
    break;   /* the page's own NIP-42; the live REQ reports AUTH */
  }
}

void
gh_relay_scope_end_backfill(GhRelayScope *scope, const gchar *url)
{
  GhEndpoint *endpoint = active_endpoint(scope, url);
  if (!endpoint || endpoint->eose)
    return;
  reset_paging(endpoint);
  endpoint->live_eose = TRUE;   /* this REQ's own EOSE, if it still comes, is ignored */
  endpoint->eose = TRUE;
}

void
gh_relay_scope_eose(GhRelayScope *scope, const gchar *url)
{
  GhEndpoint *endpoint = active_endpoint(scope, url);
  if (!endpoint || endpoint->eose || endpoint->req_closed)
    return;
  if (scope->pageable) {
    /* Paging: the URL's EOSE waits until its backfill has been paged. */
    if (endpoint->live_eose)
      return;
    endpoint->live_eose = TRUE;
    schedule_settle(endpoint);
    return;
  }
  endpoint->eose = TRUE;
  GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_EOSE, .url = url,
                           .authenticated = endpoint_authenticated(endpoint) };
  emit_update(scope, &update);
}

/* ---- older pages on the live connection (nostrc-qp24.4.11) ---------------- */

static GhRelayPage *
page_ref(GhRelayPage *page)
{
  g_atomic_int_inc(&page->refs);
  return page;
}

static void
page_unref(GhRelayPage *page)
{
  if (!g_atomic_int_dec_and_test(&page->refs))
    return;
  page_detach(page, FALSE);
  nostr_filters_free(page->filters);
  g_hash_table_unref(page->seen);
  gh_relay_scope_unref(page->scope);
  g_free(page);
}

static void
emit_page(GhRelayPage *page, const GhRelayUpdate *update)
{
  if (page->closed || page->scope->cancelled)
    return;
  page_ref(page);
  page->callback(page, update, page->user_data);
  page_unref(page);
}

static gchar *
page_key(guint sub)
{
  return g_strdup_printf(GH_SCOPE_PAGE_KEY "%u", sub);
}

static guint
page_key_sub(const gchar *key)
{
  if (!key || !g_str_has_prefix(key, GH_SCOPE_PAGE_KEY))
    return 0;
  guint64 sub = 0;
  if (!g_ascii_string_to_unsigned(key + strlen(GH_SCOPE_PAGE_KEY), 10, 1, G_MAXUINT, &sub, NULL))
    return 0;
  return (guint)sub;
}

/* The page @sub of url's current connection that still takes frames. A frame
 * of an earlier connection, or of a page that has ended, never reaches one:
 * subs are never reused, and a page belongs to the connection it was sent on. */
static GhRelayPage *
active_page(GhRelayScope *scope, const gchar *url, guint sub, GhEndpoint **endpoint_out)
{
  GhEndpoint *endpoint = active_endpoint(scope, url);
  GhRelayPage *page = endpoint && endpoint->page_subs
    ? g_hash_table_lookup(endpoint->page_subs, GUINT_TO_POINTER(sub)) : NULL;
  if (!page || page->ended || page->closed ||
      page->connection != nostr_auth_session_get_connection_generation(endpoint->session))
    return NULL;
  *endpoint_out = endpoint;
  return page;
}

GhRelayPage *
gh_relay_scope_open_page(GhRelayScope *scope, const gchar *url, NostrFilters *filters,
                         GhRelayPageFunc callback, gpointer user_data, GError **error)
{
  g_return_val_if_fail(scope != NULL && filters != NULL && callback != NULL, NULL);
  GhEndpoint *endpoint = active_endpoint(scope, url);
  if (!scope->sub_transport.open_sub || !scope->sub_transport.close_sub) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                        "this relay transport cannot add a REQ to a connection");
  } else if (!endpoint) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        "relay URL is not open in this scope");
  } else if (endpoint->page_subs && g_hash_table_size(endpoint->page_subs) >= GH_RELAY_PAGES_PER_URL) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                        "too many older pages open on this relay");
  } else {
    GhRelayPage *page = g_new0(GhRelayPage, 1);
    page->refs = 1;
    page->scope = gh_relay_scope_ref(scope);
    if (++scope->next_sub == 0)
      ++scope->next_sub;
    page->sub = scope->next_sub;
    page->connection = nostr_auth_session_get_connection_generation(endpoint->session);
    page->filters = filters;
    page->callback = callback;
    page->user_data = user_data;
    page->seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    if (!endpoint->page_subs)
      endpoint->page_subs = g_hash_table_new(g_direct_hash, g_direct_equal);
    g_hash_table_insert(endpoint->page_subs, GUINT_TO_POINTER(page->sub), page);
    page->endpoint = endpoint;
    if (scope->sub_transport.open_sub(endpoint->handle, page->sub, filters,
                                  scope->transport_data, error))
      return page;
    page->ended = TRUE;
    page->closed = TRUE;
    page_unref(page);   /* detaches without a CLOSE: nothing was sent */
    return NULL;
  }
  nostr_filters_free(filters);
  return NULL;
}

void
gh_relay_page_close(GhRelayPage *page)
{
  if (!page)
    return;
  g_return_if_fail(!page->closed);
  page->closed = TRUE;
  page_detach(page, TRUE);
  page_unref(page);
}

/* The connection is gone: every page on it is over (never re-issued). */
static void
end_pages(GhEndpoint *endpoint)
{
  if (!endpoint->page_subs || g_hash_table_size(endpoint->page_subs) == 0)
    return;
  GPtrArray *pages = g_ptr_array_new_with_free_func((GDestroyNotify)page_unref);
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, endpoint->page_subs);
  while (g_hash_table_iter_next(&iter, NULL, &value))
    g_ptr_array_add(pages, page_ref(value));
  for (guint i = 0; i < pages->len; i++) {
    GhRelayPage *page = g_ptr_array_index(pages, i);
    if (page->endpoint != endpoint)
      continue;   /* closed by an earlier page's callback */
    end_page(page, FALSE);
    GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_DISCONNECTED, .url = endpoint->url };
    emit_page(page, &update);
  }
  g_ptr_array_unref(pages);
}

static void
sub_event(GhRelayScope *scope, const gchar *url, guint sub, const gchar *event_json,
          gboolean signature_verified)
{
  GhEndpoint *endpoint = NULL;
  GhRelayPage *page = active_page(scope, url, sub, &endpoint);
  if (!page || (scope->require_authenticated && !endpoint_authenticated(endpoint)))
    return;
  char id[65];
  NostrEvent *event = verified_event(event_json, signature_verified, id);
  if (!event)
    return;
  nostr_event_free(event);
  /* Once per page: the page's own answer, whatever the live REQ had. */
  if (g_hash_table_contains(page->seen, id))
    return;
  if (g_hash_table_size(page->seen) < SCOPE_SEEN_LIMIT)
    g_hash_table_add(page->seen, g_strdup(id));
  GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_EVENT, .url = endpoint->url,
                           .event_json = event_json, .event_id = id,
                           .backfill = TRUE, .stored = TRUE,
                           .authenticated = endpoint_authenticated(endpoint) };
  emit_page(page, &update);
}

void
gh_relay_scope_sub_event(GhRelayScope *scope, const gchar *url, guint sub,
                         const gchar *event_json)
{
  sub_event(scope, url, sub, event_json, FALSE);
}

void
gh_relay_scope_sub_event_from_gnostr(GhRelayScope *scope, const gchar *url, guint sub,
                                     const gchar *event_json)
{
  sub_event(scope, url, sub, event_json, TRUE);
}

void
gh_relay_scope_sub_eose(GhRelayScope *scope, const gchar *url, guint sub)
{
  GhEndpoint *endpoint = NULL;
  GhRelayPage *page = active_page(scope, url, sub, &endpoint);
  if (!page || page->eose)
    return;
  page->eose = TRUE;
  GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_EOSE, .url = endpoint->url,
                           .authenticated = endpoint_authenticated(endpoint) };
  emit_page(page, &update);
}

static void start_auth(GhRelayScope *scope, GhEndpoint *endpoint, guint64 attempt);

void
gh_relay_scope_sub_closed(GhRelayScope *scope, const gchar *url, guint sub,
                          const gchar *reason)
{
  GhEndpoint *endpoint = NULL;
  GhRelayPage *page = active_page(scope, url, sub, &endpoint);
  if (!page)
    return;
  gh_relay_scope_ref(scope);
  page_ref(page);
  /* An auth-required CLOSED is held by the URL's session like the live
   * REQ's, keyed by the page: one AUTH answers both. */
  g_autofree gchar *key = page_key(sub);
  guint64 attempt = 0;
  NostrAuthRefusal refusal = nostr_auth_session_refused(endpoint->session, 0, key, reason,
                                                        &attempt);
  if (refusal == NOSTR_AUTH_REFUSAL_HELD) {
    start_auth(scope, endpoint, attempt);
  } else {
    gboolean pending = refusal == NOSTR_AUTH_REFUSAL_REPORT_RETRY_PENDING;
    GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_CLOSED, .url = endpoint->url,
                             .detail = reason, .auth_retry_pending = pending };
    if (!pending)
      end_page(page, TRUE);
    emit_page(page, &update);
  }
  page_unref(page);
  gh_relay_scope_unref(scope);
}

/* The session resolved a page's held CLOSED: re-issue it once on this
 * connection after an accepted AUTH, otherwise report the refusal. */
static void
page_resolved(GhRelayScope *scope, GhEndpoint *endpoint, const NostrAuthResolution *resolution)
{
  guint sub = page_key_sub(resolution->key);
  GhRelayPage *page = sub && endpoint->page_subs
    ? g_hash_table_lookup(endpoint->page_subs, GUINT_TO_POINTER(sub)) : NULL;
  if (!page || page->ended || page->closed)
    return;   /* closed by its caller meanwhile */
  page_ref(page);
  if (resolution->action == NOSTR_AUTH_HOLD_RETRY) {
    g_autoptr(GError) error = NULL;
    page->eose = FALSE;
    if (!endpoint->opened ||
        !scope->sub_transport.open_sub(endpoint->handle, sub, page->filters,
                                   scope->transport_data, &error)) {
      end_page(page, FALSE);
      GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_ERROR, .url = endpoint->url,
                               .detail = error ? error->message : "older page not re-issued" };
      emit_page(page, &update);
    }
  } else {
    end_page(page, TRUE);
    if (resolution->reason) {   /* NULL: reported already, before the challenge */
      GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_CLOSED, .url = endpoint->url,
                               .detail = resolution->reason };
      emit_page(page, &update);
    }
  }
  page_unref(page);
}

static gboolean
auth_enabled(const GhRelayScope *scope, const GhEndpoint *endpoint)
{
  if (!scope->auth_transport.send_auth || !scope->auth_transport.resubscribe)
    return FALSE;
  switch (endpoint->auth_mode) {
  case GH_RELAY_AUTH_EPHEMERAL: return TRUE;
  case GH_RELAY_AUTH_ACCOUNT: return scope->signer != NULL;
  case GH_RELAY_AUTH_NONE: return FALSE;
  }
  return FALSE;
}

static gboolean
auth_in_flight(const GhEndpoint *endpoint)
{
  return nostr_auth_session_in_flight(endpoint->session);
}

/* The identity this URL authenticates with, for its session: none, a fresh
 * key (no expected pubkey), or the generation's account signer. */
static guint64
sync_identity(GhRelayScope *scope, GhEndpoint *endpoint)
{
  gboolean account = endpoint->auth_mode == GH_RELAY_AUTH_ACCOUNT;
  return nostr_auth_session_set_identity(endpoint->session, auth_enabled(scope, endpoint),
                                         scope->generation,
                                         account ? gh_relay_auth_signer_get_expected_pubkey(scope->signer)
                                                 : NULL);
}

/* Acts on what the session resolved: after an accepted AUTH the REQ is
 * re-issued once on the same connection (a fresh EOSE boundary follows);
 * otherwise the held CLOSED is reported with the relay's reason. */
static void
drain_auth(GhRelayScope *scope, GhEndpoint *endpoint)
{
  gh_relay_scope_ref(scope); /* keeps the endpoint alive across callbacks */
  NostrAuthResolution resolution;
  while (!scope->cancelled && nostr_auth_session_pop_resolution(endpoint->session, &resolution)) {
    if (g_strcmp0(resolution.key, GH_SCOPE_REQ_KEY) != 0) {
      page_resolved(scope, endpoint, &resolution);
    } else if (resolution.action == NOSTR_AUTH_HOLD_RETRY) {
      endpoint->eose = FALSE;
      endpoint->req_closed = FALSE;
      reset_paging(endpoint);
      if (endpoint->opened)
        scope->auth_transport.resubscribe(endpoint->handle, scope->transport_data);
    } else if (resolution.reason) {
      g_debug("relay scope: AUTH for %s not completed: %s", endpoint->url,
              resolution.detail ? resolution.detail : "unknown");
      GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_CLOSED,
                               .url = endpoint->url, .detail = resolution.reason };
      emit_update(scope, &update);
    }
    nostr_auth_resolution_clear(&resolution);
  }
  gh_relay_scope_unref(scope);
}

/* The authenticated retry will not happen: report the held CLOSED. */
static void
fail_auth(GhRelayScope *scope, GhEndpoint *endpoint, const gchar *why)
{
  g_clear_pointer(&endpoint->attempt, gh_relay_auth_attempt_drop);
  nostr_auth_session_fail(endpoint->session, why);
  drain_auth(scope, endpoint);
}

static void
on_auth_signed(gpointer owner, const gchar *signed_json, const GError *error)
{
  GhEndpoint *endpoint = owner;
  GhRelayScope *scope = endpoint->scope;
  endpoint->attempt = NULL; /* the attempt released itself */
  if (scope->cancelled || !endpoint->opened)
    return;
  /* The session verifies the signed event; only a verified one is sent. */
  if (!nostr_auth_session_signed(endpoint->session, endpoint->attempt_token, signed_json,
                                 error ? error->message : NULL, NULL)) {
    drain_auth(scope, endpoint);
    return;
  }
  g_autoptr(GError) send_error = NULL;
  if (!scope->auth_transport.send_auth(endpoint->handle, signed_json,
                                       scope->transport_data, &send_error))
    fail_auth(scope, endpoint, send_error ? send_error->message : "AUTH not sent");
}

/* Signs the session's @attempt (0: none) with the URL's identity. */
static void
start_auth(GhRelayScope *scope, GhEndpoint *endpoint, guint64 attempt)
{
  if (attempt) {
    g_autofree gchar *template_json = nostr_auth_session_attempt_template(endpoint->session, attempt);
    g_autoptr(GError) error = NULL;
    g_clear_pointer(&endpoint->attempt, gh_relay_auth_attempt_drop);
    endpoint->attempt_token = attempt;
    if (template_json)
      endpoint->attempt = gh_relay_auth_attempt_start(endpoint->auth_mode, scope->signer,
                                                      scope->generation, template_json,
                                                      on_auth_signed, endpoint, &error);
    if (!endpoint->attempt)
      nostr_auth_session_signed(endpoint->session, attempt, NULL,
                                error ? error->message : "AUTH not started", NULL);
  }
  drain_auth(scope, endpoint);
}

/* TRUE when the notice was consumed by NIP-42 handling. */
static gboolean
auth_notice(GhRelayScope *scope, GhEndpoint *endpoint, GhRelayNotice notice,
            const gchar *event_id, gboolean accepted, const gchar *detail)
{
  switch (notice) {
  case GH_RELAY_NOTICE_OK: {
    NostrAuthOkMatch match = nostr_auth_session_ok(endpoint->session, 0, event_id, accepted, detail);
    if (match == NOSTR_AUTH_OK_NOT_OURS)
      return FALSE;
    if (match == NOSTR_AUTH_OK_SUPERSEDED)
      return TRUE; /* our own dropped AUTH: never reported */
    if (match == NOSTR_AUTH_OK_REJECTED &&
        nostr_auth_session_get_rejections(endpoint->session) == 1 &&
        !gh_relay_auth_reason_is_prior_state(detail)) {
      GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_AUTH_REFUSED,
                               .url = endpoint->url, .event_id = event_id, .detail = detail };
      emit_update(scope, &update);
    }
    /* gh_relay_scope_notice() holds the scope (and endpoint) across
     * callbacks. A reentrant cancel/disconnect supersedes the held CLOSED. */
    drain_auth(scope, endpoint);
    return TRUE;
  }
  case GH_RELAY_NOTICE_CLOSED: {
    guint64 attempt = 0;
    if (nostr_auth_session_refused(endpoint->session, 0, GH_SCOPE_REQ_KEY, detail, &attempt) !=
        NOSTR_AUTH_REFUSAL_HELD)
      return FALSE; /* report now; before a challenge it still retries once */
    start_auth(scope, endpoint, attempt);
    return TRUE;
  }
  case GH_RELAY_NOTICE_ERROR:
    if (auth_in_flight(endpoint))
      fail_auth(scope, endpoint, detail);
    return FALSE;
  case GH_RELAY_NOTICE_DISCONNECTED:
    reset_auth(endpoint);
    return FALSE;
  case GH_RELAY_NOTICE_EVENT:
  case GH_RELAY_NOTICE_EOSE:
  case GH_RELAY_NOTICE_AUTH_REFUSED:
  case GH_RELAY_NOTICE_RELAY_NOTICE:
  case GH_RELAY_NOTICE_AUTH:
    return FALSE;
  }
  return FALSE;
}

gboolean
gh_relay_closed_is_overflow(const gchar *detail)
{
  return detail && g_str_has_prefix(detail, GH_RELAY_CLOSED_OVERFLOW_PREFIX);
}

/* The overflow retry: a fresh REQ on the same connection. From an idle, never
 * from inside the transport's own CLOSED callback. */
static gboolean
recover_now(gpointer data)
{
  GhEndpoint *endpoint = data;
  GhRelayScope *scope = endpoint->scope;
  endpoint->recover_source = 0;
  if (!scope->cancelled && endpoint->opened && scope->auth_transport.resubscribe) {
    g_debug("relay scope: re-issuing the REQ to %s after an overflow", endpoint->url);
    endpoint->eose = FALSE;
    endpoint->req_closed = FALSE;
    reset_paging(endpoint);
    scope->auth_transport.resubscribe(endpoint->handle, scope->transport_data);
  }
  return G_SOURCE_REMOVE;
}

static void
maybe_recover(GhRelayScope *scope, GhEndpoint *endpoint, const gchar *detail)
{
  if (scope->cancelled || !endpoint->opened || !gh_relay_closed_is_overflow(detail) ||
      !scope->auth_transport.resubscribe || endpoint->recover_source ||
      endpoint->overflow_retries >= GH_RELAY_SCOPE_OVERFLOW_RETRIES)
    return;
  endpoint->overflow_retries++;
  endpoint->recover_source = g_idle_add(recover_now, endpoint);
}

void
gh_relay_scope_notice(GhRelayScope *scope, const gchar *url,
                      GhRelayNotice notice, const gchar *event_id,
                      gboolean accepted, const gchar *detail)
{
  GhEndpoint *endpoint = active_endpoint(scope, url);
  if (!endpoint || notice == GH_RELAY_NOTICE_EVENT ||
      notice == GH_RELAY_NOTICE_EOSE || notice == GH_RELAY_NOTICE_AUTH_REFUSED)
    return;
  if (scope->live_only && notice == GH_RELAY_NOTICE_CLOSED)
    endpoint->req_closed = TRUE;
  if (notice == GH_RELAY_NOTICE_DISCONNECTED) {
    endpoint->eose = FALSE;
    endpoint->req_closed = FALSE;
    endpoint->overflow_retries = 0;   /* the next connection's REQ is new anyway */
    stop_recovery(endpoint);
    reset_paging(endpoint);           /* the next REQ's answer starts a new round */
  }
  gh_relay_scope_ref(scope);
  if (notice == GH_RELAY_NOTICE_DISCONNECTED)
    end_pages(endpoint);              /* before the session forgets the connection */
  gboolean consumed = !scope->cancelled &&
                      auth_notice(scope, endpoint, notice, event_id, accepted, detail);
  if ((!consumed || (scope->live_only && notice == GH_RELAY_NOTICE_CLOSED)) &&
      !scope->cancelled) {
    GhRelayUpdate update = { .notice = notice, .url = url,
                             .event_id = event_id, .detail = detail,
                             .accepted = accepted,
                             .auth_retry_pending = notice == GH_RELAY_NOTICE_CLOSED &&
                                                   nostr_auth_session_is_held(endpoint->session,
                                                                              GH_SCOPE_REQ_KEY) };
    if (notice == GH_RELAY_NOTICE_CLOSED && !endpoint->eose)
      reset_paging(endpoint);         /* no EOSE follows for this REQ */
    emit_update(scope, &update);
    if (notice == GH_RELAY_NOTICE_CLOSED)
      maybe_recover(scope, endpoint, detail);
  }
  gh_relay_scope_unref(scope);
}

gboolean
gh_relay_scope_set_url_address_trusted(GhRelayScope *self, const gchar *url,
                                         gboolean trusted, GError **error)
{
  GhEndpoint *endpoint = self && url ? g_hash_table_lookup(self->endpoints, url) : NULL;
  if (!endpoint) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Unknown relay URL");
    return FALSE;
  }
  if (self->started && endpoint->address_trusted != trusted) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                        "Choose relay address provenance before connecting");
    return FALSE;
  }
  endpoint->address_trusted = trusted;
  return TRUE;
}

gboolean
gh_relay_scope_url_address_trusted(const GhRelayScope *self, const gchar *url)
{
  GhEndpoint *endpoint = self && url ? g_hash_table_lookup(self->endpoints, url) : NULL;
  return endpoint && endpoint->address_trusted;
}


gboolean
gh_relay_scope_set_url_address_user_selected(GhRelayScope *self, const gchar *url,
                                         gboolean selected, GError **error)
{
  GhEndpoint *endpoint = self && url ? g_hash_table_lookup(self->endpoints, url) : NULL;
  if (!endpoint) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Unknown relay URL");
    return FALSE;
  }
  if (self->started && endpoint->address_user_selected != selected) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                        "Choose relay address provenance before connecting");
    return FALSE;
  }
  endpoint->address_user_selected = selected;
  return TRUE;
}

gboolean
gh_relay_scope_url_address_user_selected(const GhRelayScope *self, const gchar *url)
{
  GhEndpoint *endpoint = self && url ? g_hash_table_lookup(self->endpoints, url) : NULL;
  return endpoint && endpoint->address_user_selected;
}

gboolean
gh_relay_scope_set_url_auth(GhRelayScope *scope, const gchar *url,
                            GhRelayAuthMode mode, GError **error)
{
  g_return_val_if_fail(scope != NULL, FALSE);
  if (scope->cancelled) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "relay scope cancelled");
    return FALSE;
  }
  GhEndpoint *endpoint = url ? g_hash_table_lookup(scope->endpoints, url) : NULL;
  if (!endpoint) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        "relay URL is not in this scope");
    return FALSE;
  }
  if (mode == GH_RELAY_AUTH_ACCOUNT && !scope->signer) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "account AUTH needs this generation's account signer");
    return FALSE;
  }
  if (endpoint->auth_mode == mode)
    return TRUE;
  endpoint->auth_mode = mode;
  gh_relay_scope_ref(scope);
  /* An AUTH under the previous identity choice must not complete. */
  if (auth_in_flight(endpoint))
    fail_auth(scope, endpoint, "AUTH identity changed");
  if (!scope->cancelled)
    start_auth(scope, endpoint, sync_identity(scope, endpoint));
  gh_relay_scope_unref(scope);
  return TRUE;
}

void
gh_relay_scope_auth_challenge(GhRelayScope *scope, const gchar *url,
                              const gchar *challenge)
{
  GhEndpoint *endpoint = active_endpoint(scope, url);
  if (!endpoint || !challenge || !*challenge)
    return;
  gh_relay_scope_ref(scope);
  GhRelayUpdate update = { .notice = GH_RELAY_NOTICE_AUTH, .url = url,
                           .detail = "relay authentication requested" };
  emit_update(scope, &update);
  if (!scope->cancelled && endpoint->opened)
    start_auth(scope, endpoint, nostr_auth_session_challenge(endpoint->session, 0, challenge));
  gh_relay_scope_unref(scope);
}
