/* NIP-46 transport adapter. All policy and account cryptography belong to the
 * daemon gate, never the relay core ACL or a GUI-owned client session. */
#include "bunker_service.h"
#ifdef GROTTO_HAVE_FIPS
#include "bunker_fips.h"
#endif
#include "accounts_store.h"
#include "pairing_uri.h"
#include <openssl/rand.h>
#include "signer_gate.h"
#include "signer_approval_service.h"
#include "nip55l_dbus_errors.h"
#include <nostr/nip55l/signer_ops.h>
#include <nostr/nip55l/error.h>
#include <nostr/nip46/nip46_bunker.h>
#include <nostr/nip46/nip46_client.h>
#include <nostr/nip19/nip19.h>
#include <nostr-utils.h>
#include <nostr-gobject-1.0/nostr_nip46_bunker.h>
#include <nostr-gobject-1.0/nostr_nip19.h>
#include <nostrc-profile-guard.h>
#include <keys.h>
#include <secure_buf.h>
#include <json-glib/json-glib.h>
#include <glib/gstdio.h>
#include <glib/gi18n.h>
#include <string.h>
#include <time.h>

#define FRESHNESS 600
#define CACHE_MAX 1024
#define SEEN_MAX 16384

typedef struct {
  BunkerService *service;
  gchar *key, *client, *digest, *method, *identity, *offer_id, *fips_peer;
  GPtrArray *requests;
  SignerGateHandle *handle;
  NostrNip46CancelHandle *delivery_cancel;
  GSource *connect_delivery;
  gboolean completed, awaiting_ack, ack_accepted;
  guint ack_pending;
  gint pairing_tier;
  gint64 expires;
  guint64 generation, revision;
  gchar *result, *error;
} Rpc;
typedef struct {
  BunkerService *service;
  gchar *id, *identity, *label, *client, *hints, *name, *request_id;
  gchar **relays;
  nostr_secure_buf secret;
  gint64 deadline;
  guint generation;
  gboolean outbound, approved, consumed, terminal, connection_link;
  gint tier;
  SignerGateHandle *handle;
  NostrNip46CancelHandle *delivery_cancel;
  guint64 security_generation;
  GSource *expiry, *delivery;
} PairOffer;
static void offer_free(gpointer data) {
  PairOffer *o = data;
  if (o->expiry) { g_source_destroy(o->expiry); g_source_unref(o->expiry); }
  if (o->delivery) { g_source_destroy(o->delivery); g_source_unref(o->delivery); }
  nostr_nip46_cancel_handle_cancel(o->delivery_cancel); nostr_nip46_cancel_handle_unref(o->delivery_cancel);
  signer_gate_handle_unref(o->handle); secure_free(&o->secret);
  g_free(o->request_id); g_free(o->id); g_free(o->identity); g_free(o->label); g_free(o->client); g_free(o->hints); g_free(o->name);
  g_strfreev(o->relays); g_free(o);
}
static void deliver_offers(BunkerService *s);
/* Transport custody and its marker are shared across service instances,
 * including obsolete workers still finishing after stop/free and restart. */
static GMutex transport_mutex;

struct _BunkerService {
  gint refs;
  GMainContext *context;
  GMutex ack_mutex;
  gboolean allow_transport_creation;
  gint transport_jobs;
  GPtrArray *ack_sources, *pairing_waiters;
  guint generation;
  gboolean closing, starting, no_ui;
  BunkerState state;
  gchar *error_message, *identity_npub, *transport_pubkey, *seen_path;
  GNostrNip46Bunker *bunker;
#ifdef GROTTO_HAVE_FIPS
  GrottoBunkerFips *fips;
  gint64 pin_log_after;
#endif
  gchar **relays, **configured_relays, **allowed_methods, **allowed_pubkeys;
  GHashTable *connections, *rpcs, *relay_states, *offers;
  BunkerPairingCommitCb commit; gpointer commit_ud;
  GKeyFile *seen;
  gboolean seen_healthy;
  BunkerStateChangedCb state_cb; gpointer state_cb_ud;
  BunkerConnectionCb conn_cb; gpointer conn_cb_ud;
  BunkerClientLookupCb lookup; gpointer lookup_ud;
};
static void wipe(gchar *s) { if (s) { secure_wipe(s, strlen(s)); g_free(s); } }
void bunker_connection_free(BunkerConnection *c) {
  if (!c) return;
  g_free(c->client_pubkey); g_free(c->app_name); g_strfreev(c->permissions); g_free(c);
}
void bunker_sign_request_free(BunkerSignRequest *r) {
  if (!r) return;
  g_free(r->request_id); g_free(r->client_pubkey); g_free(r->method);
  wipe(r->event_json); g_free(r->preview); g_free(r);
}
static void rpc_free(gpointer data) {
  Rpc *r = data;
  if (r->connect_delivery) { g_source_destroy(r->connect_delivery); g_source_unref(r->connect_delivery); }
  nostr_nip46_cancel_handle_cancel(r->delivery_cancel); nostr_nip46_cancel_handle_unref(r->delivery_cancel);
  signer_gate_handle_unref(r->handle); g_ptr_array_unref(r->requests);
  g_free(r->key); g_free(r->client); g_free(r->digest); g_free(r->method); g_free(r->identity);
  g_free(r->offer_id); g_free(r->fips_peer); wipe(r->result); g_free(r->error); g_free(r);
}
static void set_state(BunkerService *s, BunkerState state, const gchar *error) {
  if (s->state == state && !g_strcmp0(s->error_message, error)) return;
  const gchar *names[] = {"DISABLED", "STARTING", "LISTENING", "ERROR", "DEGRADED", "OFFLINE", "STOPPING"};
  g_message("BUNKER_STATE state=%s error=%s", names[state], error ? error : "none");
  s->state = state; g_free(s->error_message); s->error_message = g_strdup(error);
  if (s->state_cb) s->state_cb(state, error, s->state_cb_ud);
}
static void service_unref(BunkerService *s) {
  if (!g_atomic_int_dec_and_test(&s->refs)) return;
  g_free(s->error_message); g_free(s->identity_npub); g_free(s->transport_pubkey); g_free(s->seen_path);
  g_strfreev(s->relays); g_strfreev(s->configured_relays); g_strfreev(s->allowed_methods); g_strfreev(s->allowed_pubkeys);
  g_hash_table_unref(s->connections); g_hash_table_unref(s->rpcs); g_hash_table_unref(s->relay_states);
  g_hash_table_unref(s->offers); g_key_file_unref(s->seen); g_main_context_unref(s->context);
  g_ptr_array_unref(s->ack_sources); g_ptr_array_unref(s->pairing_waiters); g_mutex_clear(&s->ack_mutex); g_free(s);
}
static gboolean contains(gchar **values, const gchar *value) {
  return values && g_strv_contains((const gchar *const *)values, value);
}
static gboolean hex64(const gchar *s) {
  if (!s || strlen(s) != 64) return FALSE;
  for (guint i = 0; i < 64; i++) if (!g_ascii_isxdigit(s[i])) return FALSE;
  return TRUE;
}
static gchar *string_token(const gchar *s) {
  JsonNode *node = json_node_new(JSON_NODE_VALUE); json_node_set_string(node, s ? s : "");
  gchar *out = json_to_string(node, FALSE); json_node_free(node); return out;
}
static gchar *configured_relays_token(BunkerService *s) {
  JsonBuilder *b = json_builder_new(); json_builder_begin_array(b);
  gchar **relays = s->configured_relays ? s->configured_relays : s->relays;
  for (guint i = 0; relays && relays[i]; i++) json_builder_add_string_value(b, relays[i]);
  json_builder_end_array(b); JsonNode *node = json_builder_get_root(b);
  gchar *token = json_to_string(node, FALSE); json_node_free(node); g_object_unref(b); return token;
}
static gchar *relay_map(const gchar *list) {
  g_autoptr(JsonParser) parser = json_parser_new();
  if (!list || !json_parser_load_from_data(parser, list, -1, NULL) || !JSON_NODE_HOLDS_ARRAY(json_parser_get_root(parser))) return NULL;
  JsonArray *urls = json_node_get_array(json_parser_get_root(parser));
  g_autoptr(JsonBuilder) builder = json_builder_new(); json_builder_begin_object(builder);
  for (guint i = 0; i < json_array_get_length(urls); i++) {
    json_builder_set_member_name(builder, json_array_get_string_element(urls, i)); json_builder_begin_object(builder);
    json_builder_set_member_name(builder, "read"); json_builder_add_boolean_value(builder, TRUE);
    json_builder_set_member_name(builder, "write"); json_builder_add_boolean_value(builder, TRUE);
    json_builder_end_object(builder);
  }
  json_builder_end_object(builder); g_autoptr(JsonNode) node = json_builder_get_root(builder);
  return json_to_string(node, FALSE);
}
static gboolean paired(BunkerService *s, const gchar *client, gchar **identity) {
  if (identity) *identity = NULL;
  return s->lookup && s->lookup(client, identity, NULL, NULL, s->lookup_ud);
}
static void request_received(GNostrNip46Bunker *, NostrNip46BunkerRequest *, gpointer);
typedef struct { NostrNip46BunkerRequest *request; gchar *identity; } PairingWaiter;
static void pairing_waiter_free(gpointer data) {
  PairingWaiter *w = data; nostr_nip46_bunker_request_unref(w->request); g_free(w->identity); g_free(w);
}
static void finish_pairing_waiters(BunkerService *s, const gchar *client, const gchar *identity, gboolean confirmed) {
  GPtrArray *ready = g_ptr_array_new_with_free_func(pairing_waiter_free);
  for (guint i = s->pairing_waiters->len; i > 0; i--) {
    PairingWaiter *w = s->pairing_waiters->pdata[i - 1];
    if ((!client || !g_strcmp0(nostr_nip46_bunker_request_client(w->request), client)) &&
        (!identity || !g_strcmp0(w->identity, identity)))
      g_ptr_array_add(ready, g_ptr_array_steal_index(s->pairing_waiters, i - 1));
  }
  for (guint i = 0; i < ready->len; i++) {
    PairingWaiter *w = ready->pdata[i];
    if (confirmed && s->bunker && !s->closing) request_received(s->bunker, w->request, s);
    else nostr_nip46_bunker_request_complete(w->request, NULL, "pairing_unconfirmed");
  }
  g_ptr_array_unref(ready);
}
static const gchar *pending_ack_identity(BunkerService *s, const gchar *client) {
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value; if (r->awaiting_ack && !g_strcmp0(r->client, client)) return r->identity;
  }
  g_hash_table_iter_init(&it, s->offers);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    PairOffer *o = value;
    if (o->outbound && o->approved && !o->terminal && !g_strcmp0(o->client, client)) return o->identity;
  }
  return NULL;
}
typedef struct {
  BunkerService *service;
  gchar *key, *client, *identity, *attempt;
  NostrNip46CancelHandle *cancel;
  guint generation;
  guint64 security_generation;
  gboolean outbound, accepted;
  GSource *source;
} AckDelivery;
static void ack_delivery_free(gpointer data) {
  AckDelivery *d = data; nostr_nip46_cancel_handle_unref(d->cancel); service_unref(d->service);
  g_free(d->key); g_free(d->client); g_free(d->identity); g_free(d->attempt); g_free(d);
}
static void pairing_status_changed(BunkerService *s) {
  if (s->state_cb && !s->closing) s->state_cb(s->state, s->error_message, s->state_cb_ud);
}
static gboolean ack_on_owner(gpointer data) {
  AckDelivery *d = data; BunkerService *s = d->service;
  g_mutex_lock(&s->ack_mutex); g_ptr_array_remove(s->ack_sources, d->source); g_mutex_unlock(&s->ack_mutex);
  Rpc *r = d->outbound ? NULL : g_hash_table_lookup(s->rpcs, d->key);
  SignerApprovalService *approval = signer_get_approval_service();
  gboolean live = !s->closing && s->generation == d->generation && approval &&
      !signer_approval_service_is_paused(approval) && !nostr_nip46_cancel_handle_is_cancelled(d->cancel) &&
      d->security_generation == signer_approval_service_generation(approval) &&
      (d->outbound ? g_hash_table_contains(s->offers, d->key) : r != NULL);
  g_autofree gchar *pinned = NULL;
  gboolean already_paired = paired(s, d->client, &pinned);
  gboolean active = d->outbound || (r && r->awaiting_ack) || already_paired;
  gboolean confirmed = live && active && d->accepted && ((already_paired && !g_strcmp0(pinned, d->identity)) ||
      (!already_paired && s->commit && s->commit(d->client, d->identity, NULL, NULL, -1, TRUE, d->attempt, NULL, s->commit_ud)));
  if (d->outbound) {
    finish_pairing_waiters(s, d->client, d->identity, confirmed);
    g_hash_table_remove(s->offers, d->key);
  } else if (r) {
    if (r->ack_pending) r->ack_pending--;
    if (confirmed) {
      r->ack_accepted = TRUE; r->awaiting_ack = FALSE;
      finish_pairing_waiters(s, d->client, d->identity, TRUE);
    } else if (!r->ack_pending && r->awaiting_ack && !r->ack_accepted) {
      r->awaiting_ack = FALSE; finish_pairing_waiters(s, d->client, d->identity, FALSE);
    }
  }
  pairing_status_changed(s); return G_SOURCE_REMOVE;
}
static void ack_published(int accepted, void *data) {
  AckDelivery *d = data; BunkerService *s = d->service; d->accepted = accepted;
  g_mutex_lock(&s->ack_mutex);
  if (s->closing) { g_mutex_unlock(&s->ack_mutex); ack_delivery_free(d); return; }
  d->source = g_idle_source_new();
  g_source_set_callback(d->source, ack_on_owner, d, ack_delivery_free);
  g_ptr_array_add(s->ack_sources, d->source);
  g_source_attach(d->source, s->context); g_mutex_unlock(&s->ack_mutex);
}
static AckDelivery *ack_delivery(BunkerService *s, const gchar *key, const gchar *client, const gchar *identity, gboolean outbound, NostrNip46CancelHandle *cancel) {
  AckDelivery *d = g_new0(AckDelivery, 1); d->service = s; g_atomic_int_inc(&s->refs);
  d->cancel = nostr_nip46_cancel_handle_ref(cancel);
  d->attempt = g_compute_checksum_for_string(G_CHECKSUM_SHA256, key, -1);
  d->key = g_strdup(key); d->client = g_strdup(client); d->identity = g_strdup(identity); d->outbound = outbound;
  d->generation = s->generation;
  d->security_generation = signer_approval_service_generation(signer_get_approval_service());
  return d;
}
static void complete(Rpc *r, const gchar *result, const gchar *error) {
  r->completed = TRUE; r->expires = time(NULL) + FRESHNESS;
  r->result = g_strdup(result); r->error = g_strdup(error);
  gboolean ack_queued = FALSE;
  for (guint i = 0; i < r->requests->len; i++) {
    AckDelivery *delivery = !error && !strcmp(r->method, "connect") ? ack_delivery(r->service, r->key, r->client, r->identity, FALSE, r->delivery_cancel) : NULL;
    gint rc = nostr_nip46_bunker_request_complete_full(r->requests->pdata[i], result, error, r->delivery_cancel,
        delivery ? ack_published : NULL, delivery);
    if (!rc && delivery) { ack_queued = TRUE; r->ack_pending++; }
    if (rc && delivery) ack_delivery_free(delivery);
  }
  g_ptr_array_set_size(r->requests, 0);
  if (r->awaiting_ack && !ack_queued) { r->awaiting_ack = FALSE; finish_pairing_waiters(r->service, r->client, r->identity, FALSE); }
  if (ack_queued) pairing_status_changed(r->service);
}
static gboolean connect_delivered(gpointer data) {
  Rpc *r = data; BunkerService *s = r->service;
  g_clear_pointer(&r->connect_delivery, g_source_unref);
  if (r->completed) return G_SOURCE_REMOVE;
  g_autofree gchar *identity = NULL;
  g_autofree gchar *attempt = g_compute_checksum_for_string(G_CHECKSUM_SHA256, r->key, -1);
  SignerApprovalService *current = signer_get_approval_service();
  if (!current || signer_approval_service_is_paused(current) ||
      r->generation != signer_approval_service_generation(current)) complete(r, NULL, "paused");
  else if (r->offer_id && !g_hash_table_contains(s->offers, r->offer_id)) complete(r, NULL, "pairing_expired");
  else if (!paired(s, r->client, &identity) &&
      (!s->commit || !s->commit(r->client, r->identity,
          r->offer_id ? ((PairOffer *)g_hash_table_lookup(s->offers, r->offer_id))->label : NULL, NULL,
          r->offer_id ? ((PairOffer *)g_hash_table_lookup(s->offers, r->offer_id))->tier : r->pairing_tier, FALSE, attempt, r->fips_peer, s->commit_ud)))
    complete(r, NULL, "pairing_persistence_failed");
  else {
    r->awaiting_ack = !identity;
    if (identity) { g_free(r->identity); r->identity = g_strdup(identity); }
    PairOffer *offer = r->offer_id ? g_hash_table_lookup(s->offers, r->offer_id) : NULL;
    if (offer) { offer->consumed = TRUE; secure_free(&offer->secret); }
    complete(r, "\"ack\"", NULL);
    if (r->offer_id) g_hash_table_remove(s->offers, r->offer_id);
    SignerApprovalService *approval = signer_get_approval_service();
    if (approval) {
      r->generation = signer_approval_service_generation(approval);
      r->revision = signer_permissions_revision(signer_approval_service_permissions(approval));
    }
  }
  return G_SOURCE_REMOVE;
}
static void gate_reply(gpointer data, const gchar *error, const gchar *message, const gchar *result) {
  (void)message;
  Rpc *r = data; BunkerService *s = r->service;
  if (r->completed) return;
  if (error) {
    complete(r, NULL, error);
    if (r->offer_id) bunker_service_cancel_pairing(s, r->offer_id);
    return;
  }
  if (!strcmp(r->method, "connect")) {
    PairOffer *offer = r->offer_id ? g_hash_table_lookup(s->offers, r->offer_id) : NULL;
    if (r->offer_id && (!offer || offer->terminal || offer->generation != s->generation || offer->deadline <= g_get_monotonic_time())) {
      complete(r, NULL, "pairing_expired"); return;
    }
    BunkerConnection *conn = g_new0(BunkerConnection, 1);
    conn->client_pubkey = g_strdup(r->client); conn->connected_at = time(NULL);
    g_hash_table_replace(s->connections, g_strdup(r->client), conn);
    if (s->conn_cb) s->conn_cb(conn, s->conn_cb_ud);
    /* The gate's terminal observer persists explicit consent before this
     * idle delivery. No acknowledgement is sent if durable pairing failed. */
    r->connect_delivery = g_idle_source_new();
    g_source_set_callback(r->connect_delivery, connect_delivered, r, NULL);
    g_source_attach(r->connect_delivery, g_main_context_get_thread_default());
    return;
  }
  gchar *token;
  if (!strcmp(r->method, "get_relays")) {
    g_autofree gchar *map = relay_map(result);
    if (!map) { complete(r, NULL, "invalid_configured_relays"); return; }
    token = string_token(map);
  } else if (!strcmp(r->method, "get_public_key")) {
    g_autoptr(GNostrNip19) decoded = result ? gnostr_nip19_decode(result, NULL) : NULL;
    const gchar *hex = decoded ? gnostr_nip19_get_pubkey(decoded) : result;
    if (!hex64(hex)) { complete(r, NULL, "invalid_account_key"); return; }
    token = string_token(hex);
  } else token = string_token(result);
  complete(r, token, NULL); wipe(token);
  SignerApprovalService *approval = signer_get_approval_service();
  if (approval) {
    r->generation = signer_approval_service_generation(approval);
    r->revision = signer_permissions_revision(signer_approval_service_permissions(approval));
  }
}
static void prune(BunkerService *s) {
  gint64 now = time(NULL);
  GHashTableIter it; gpointer value;
  g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value;
    if (r->completed && r->expires <= now) g_hash_table_iter_remove(&it);
  }
  gsize count = 0; g_auto(GStrv) groups = g_key_file_get_groups(s->seen, &count);
  for (gsize i = 0; i < count; i++) {
    if (!strcmp(groups[i], "meta")) continue;
    if (g_key_file_get_int64(s->seen, groups[i], "expires", NULL) < now)
      g_key_file_remove_group(s->seen, groups[i], NULL);
  }
}
static gboolean persist_seen(BunkerService *s) {
  g_autofree gchar *dir = g_path_get_dirname(s->seen_path);
  gsize len; g_autofree gchar *text = g_key_file_to_data(s->seen, &len, NULL);
  if (nostrc_profile_guard_refuses_path(s->seen_path) || g_mkdir_with_parents(dir, 0700) ||
      !g_file_set_contents_full(s->seen_path, text, len,
        G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL)) {
    s->seen_healthy = FALSE; return FALSE;
  }
  return TRUE;
}
static gboolean remember_seen(BunkerService *s, const gchar *event_id, const gchar *rpc_key, const gchar *digest, gint64 created, gboolean stream) {
  if (!s->seen_healthy || !event_id || !hex64(event_id)) return FALSE;
  gsize count; g_auto(GStrv) groups = g_key_file_get_groups(s->seen, &count);
  if (count + 2 > SEEN_MAX) return FALSE; /* never evict a still-fresh replay guard */
  g_key_file_set_int64(s->seen, event_id, "expires", created + FRESHNESS);
  if (stream) g_key_file_set_boolean(s->seen, event_id, "fips", TRUE);
  g_key_file_set_int64(s->seen, rpc_key, "expires", created + FRESHNESS);
  g_key_file_set_string(s->seen, rpc_key, "digest", digest);
  return persist_seen(s);
}
static const struct { const gchar *method; SignerGateOp op; guint min, max; } methods[] = {
  {"connect", SIGNER_GATE_CONNECT, 1, 4}, {"get_public_key", SIGNER_GATE_GET_PUBLIC_KEY, 0, 0},
  {"sign_event", SIGNER_GATE_SIGN_EVENT, 1, 1}, {"nip04_encrypt", SIGNER_GATE_NIP04_ENCRYPT, 2, 2},
  {"nip04_decrypt", SIGNER_GATE_NIP04_DECRYPT, 2, 2}, {"nip44_encrypt", SIGNER_GATE_NIP44_ENCRYPT, 2, 2},
  {"nip44_decrypt", SIGNER_GATE_NIP44_DECRYPT, 2, 2}, {"ping", SIGNER_GATE_PING, 0, 0},
  {"get_relays", SIGNER_GATE_GET_RELAYS, 0, 0}
};
#ifdef GROTTO_HAVE_FIPS
static void refuse_fips_pin(BunkerService *s, NostrNip46ReplySink *sink, const gchar *peer) {
  gint64 now = g_get_monotonic_time();
  if (now >= s->pin_log_after) {
    s->pin_log_after = now + 30 * G_USEC_PER_SEC;
    g_message("NIP-46 pin mismatch route=fips peer=%s", peer);
  }
  nostr_nip46_fips_classify(sink, NOSTR_NIP46_FIPS_NOT_FOR_US);
}
#endif

static void request_received(GNostrNip46Bunker *bunker, NostrNip46BunkerRequest *request, gpointer data) {
  (void)bunker;
  BunkerService *s = data;
  const NostrNip46Request *rpc = nostr_nip46_bunker_request_rpc(request);
  const gchar *client = nostr_nip46_bunker_request_client(request);
  const gchar *event_id = nostr_nip46_bunker_request_event_id(request);
  gint64 created = nostr_nip46_bunker_request_created_at(request), now = time(NULL);
#ifdef GROTTO_HAVE_FIPS
  NostrNip46ReplySink *sink = nostr_nip46_bunker_request_reply_sink(request);
  gboolean stream = sink != NULL;
  const gchar *peer = nostr_nip46_fips_reply_peer(sink);
#define CLASSIFY(kind) nostr_nip46_fips_classify(sink, NOSTR_NIP46_FIPS_ADMITTED_##kind)
#else
  gboolean stream = FALSE;
  const gchar *peer = NULL;
#define CLASSIFY(kind) ((void)0)
#endif
#define REJECT(code) do { CLASSIFY(REPLY_ONLY); nostr_nip46_bunker_request_complete(request, NULL, code); return; } while (0)
  g_autofree gchar *identity = NULL, *claimed_name = NULL;
  gboolean is_paired;
#ifdef GROTTO_HAVE_FIPS
  if (stream) {
    gboolean has_route = FALSE;
    g_autofree gchar *pinned_peer = NULL;
    if (!peer || !s->lookup) {
      nostr_nip46_fips_classify(sink, NOSTR_NIP46_FIPS_NOT_FOR_US);
      return;
    }
    is_paired = s->lookup(client, &identity, &has_route, &pinned_peer, s->lookup_ud);
    if (has_route && g_strcmp0(peer, pinned_peer)) {
      refuse_fips_pin(s, sink, peer);
      return;
    }
    /* Reserve the source peer during approval, before a durable pending
     * record exists. A different RPC id must not evade this check. */
    if (!has_route && !strcmp(rpc->method, "connect")) {
      GHashTableIter it;
      gpointer value;
      g_hash_table_iter_init(&it, s->rpcs);
      while (g_hash_table_iter_next(&it, NULL, &value)) {
        Rpc *pending = value;
        if (!pending->completed && !strcmp(pending->method, "connect") &&
            !strcmp(pending->client, client) && g_strcmp0(peer, pending->fips_peer)) {
          refuse_fips_pin(s, sink, peer);
          return;
        }
      }
    }
  } else
#endif
    is_paired = paired(s, client, &identity);
  if (s->closing || !s->bunker) REJECT("cancelled");
  if (created < now - FRESHNESS || created > now + FRESHNESS) REJECT("stale_request");
  guint index;
  for (index = 0; index < G_N_ELEMENTS(methods); index++) if (!strcmp(rpc->method, methods[index].method)) break;
  if (index == G_N_ELEMENTS(methods)) REJECT("unsupported_method");
  if (rpc->n_params < methods[index].min || rpc->n_params > methods[index].max) REJECT("invalid_params");
  if (strcmp(rpc->method, "connect") && !contains(s->allowed_methods, rpc->method)) REJECT("unsupported_method");
  if (!strcmp(rpc->method, "connect") && rpc->n_params > 3 && rpc->params[3] && *rpc->params[3]) {
    g_autoptr(JsonParser) metadata = json_parser_new();
    if (strlen(rpc->params[3]) > 4096 || !json_parser_load_from_data(metadata, rpc->params[3], -1, NULL) ||
        !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(metadata))) REJECT("invalid_params");
    JsonNode *name = json_object_get_member(json_node_get_object(json_parser_get_root(metadata)), "name");
    if (name) {
      if (!JSON_NODE_HOLDS_VALUE(name) || json_node_get_value_type(name) != G_TYPE_STRING) REJECT("invalid_params");
      const gchar *text = json_node_get_string(name);
      if (!text || strlen(text) > 160 || !g_utf8_validate(text, -1, NULL)) REJECT("invalid_params");
      for (const gchar *p = text; *p; p = g_utf8_next_char(p)) if (g_unichar_iscntrl(g_utf8_get_char(p))) REJECT("invalid_params");
      claimed_name = g_strdup(text);
    }
  }
  prune(s);
  g_autofree gchar *rpc_join = g_strdup_printf("%s:%s", client, rpc->id);
  g_autofree gchar *key = g_compute_checksum_for_string(G_CHECKSUM_SHA256, rpc_join, -1);
  GChecksum *hash = g_checksum_new(G_CHECKSUM_SHA256);
  g_checksum_update(hash, (const guchar *)rpc->method, strlen(rpc->method) + 1);
  for (gsize i = 0; i < rpc->n_params; i++) {
    if (!rpc->params[i]) { g_checksum_free(hash); REJECT("invalid_params"); }
    g_checksum_update(hash, (const guchar *)rpc->params[i], strlen(rpc->params[i]) + 1);
  }
  g_autofree gchar *digest = g_strdup(g_checksum_get_string(hash)); g_checksum_free(hash);
  if (!strcmp(rpc->method, "connect")) {
    if (!rpc->params || g_strcmp0(rpc->params[0], s->transport_pubkey)) REJECT("invalid_transport");
    /* Token admission is checked below after deduplication; possession never
     * marks a client paired and a reserved offer cannot move to another peer. */
  } else if (!is_paired) {
    const gchar *pending_identity = pending_ack_identity(s, client);
    if (pending_identity) {
      if (s->pairing_waiters->len >= 256) REJECT("rate_limited");
      guint caller_waiters = 0;
      for (guint i = 0; i < s->pairing_waiters->len; i++) {
        PairingWaiter *queued = s->pairing_waiters->pdata[i];
        if (!g_strcmp0(nostr_nip46_bunker_request_client(queued->request), client)) caller_waiters++;
      }
      if (caller_waiters >= 32) REJECT("rate_limited");
      PairingWaiter *w = g_new0(PairingWaiter, 1);
      w->request = nostr_nip46_bunker_request_ref(request); w->identity = g_strdup(pending_identity);
      CLASSIFY(REPLY_ONLY);
      g_ptr_array_add(s->pairing_waiters, w); pairing_status_changed(s); return;
    }
    /* Pairing later must not turn rejected historical requests into key use. */
    if (!g_key_file_has_group(s->seen, key) &&
        !remember_seen(s, event_id, key, digest, created, stream)) REJECT("replay_store_unavailable");
    REJECT("not_paired");
  }
  if (!identity || !*identity) { g_free(identity); identity = g_strdup(s->identity_npub); }
  PairOffer *offer = NULL;
  if (!strcmp(rpc->method, "connect") && !is_paired) {
    GHashTableIter offers; gpointer value; g_hash_table_iter_init(&offers, s->offers);
    while (g_hash_table_iter_next(&offers, NULL, &value)) {
      PairOffer *candidate = value;
      if (candidate->outbound || candidate->terminal || candidate->consumed || candidate->generation != s->generation ||
          candidate->deadline <= g_get_monotonic_time() || rpc->n_params < 2) continue;
      /* Constant-time comparison of the fixed-length URL-safe token. */
      const gchar *token = candidate->secret.ptr;
      if (strlen(rpc->params[1]) != 43) continue;
      guint diff = 0; for (guint j = 0; j < 43; j++) diff |= (guint8)token[j] ^ (guint8)rpc->params[1][j];
      if (diff) continue;
      if (candidate->client && strcmp(candidate->client, client)) REJECT("pairing_reserved");
      offer = candidate; break;
    }
    if (!offer && rpc->n_params > 1 && *rpc->params[1]) REJECT("invalid_pairing_token");
    if (!offer && !contains(s->allowed_pubkeys, client)) REJECT("not_paired");
    if (offer) { g_free(identity); identity = g_strdup(offer->identity); }
  }
  if (!identity || !*identity) REJECT("identity_required");
  SignerApprovalService *approval = signer_get_approval_service();
  if (!approval) REJECT("signer_unavailable");
  if (signer_approval_service_is_paused(approval)) REJECT("paused");
  if (!signer_permissions_reload(signer_approval_service_permissions(approval), NULL)) REJECT("policy_unavailable");
  guint64 generation = signer_approval_service_generation(approval);
  guint64 revision = signer_permissions_revision(signer_approval_service_permissions(approval));
  const gchar *pinned_identity = methods[index].op == SIGNER_GATE_PING || methods[index].op == SIGNER_GATE_GET_RELAYS ? NULL : identity;
  /* Keep same-route RPC coalescing, but never replay a signed event across
   * routes. Old event records without a route marker were relay-only. */
  if (event_id && g_key_file_has_group(s->seen, event_id) &&
      stream != g_key_file_get_boolean(s->seen, event_id, "fips", NULL)) REJECT("replayed_request");
  Rpc *r = g_hash_table_lookup(s->rpcs, key);
  if (r) {
#ifdef GROTTO_HAVE_FIPS
    if (stream && !is_paired && !strcmp(r->method, "connect") && g_strcmp0(peer, r->fips_peer)) {
      refuse_fips_pin(s, sink, peer);
      return;
    }
#endif
    if (strcmp(r->digest, digest)) REJECT("duplicate_rpc_changed_params");
    if (r->completed) {
      /* A result is not a continuing grant. Re-evaluate the exact pinned
       * scope without resolving an account or submitting another key use.
       * Paired CONNECT is admission-only; its ack conveys no signing scope. */
      if (!r->error && strcmp(r->method, "connect")) {
        gint kind = -1;
        const gchar *operation = r->method;
        if (!strcmp(operation, "sign_event")) {
          operation = "event";
          g_autoptr(JsonParser) event = json_parser_new();
          if (!json_parser_load_from_data(event, rpc->params[0], -1, NULL) ||
              !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(event))) REJECT("invalid_params");
          JsonObject *object = json_node_get_object(json_parser_get_root(event));
          if (!json_object_has_member(object, "kind")) REJECT("invalid_params");
          kind = json_object_get_int_member(object, "kind");
        }
        g_autofree gchar *principal = g_strdup_printf("nip46:%s", client);
        SignerPermissionResult permission = signer_permissions_evaluate(
            signer_approval_service_permissions(approval), principal, r->identity,
            operation, kind, FALSE, NULL);
        if (permission == SIGNER_PERMISSION_ERROR) REJECT("policy_unavailable");
        if (permission != SIGNER_PERMISSION_ALLOW) REJECT(ORG_NOSTR_SIGNER_ERR_APPROVAL);
      }
      if (r->generation != generation || g_strcmp0(r->identity, pinned_identity) ||
          (strcmp(r->method, "connect") && (r->revision != revision ||
           !signer_permissions_revision_is_current(signer_approval_service_permissions(approval), r->revision)))) REJECT("replay_policy_changed");
#ifdef GROTTO_HAVE_FIPS
      NostrNip46FipsEndpoint endpoint;
      if ((stream || grotto_bunker_fips_endpoint(s->fips, &endpoint)) &&
          (!event_id || !g_key_file_has_group(s->seen, event_id)) &&
          !remember_seen(s, event_id, key, digest, created, stream)) REJECT("replay_store_unavailable");
#endif
      if (r->error || !is_paired) CLASSIFY(REPLY_ONLY);
      else CLASSIFY(PAIRED);
      nostr_nip46_bunker_request_complete(request, r->result, r->error); return;
    }
    if (r->requests->len >= 32) REJECT("rate_limited");
    if (!remember_seen(s, event_id, key, digest, created, stream)) REJECT("replay_store_unavailable");
    if (is_paired) CLASSIFY(PAIRED);
    else CLASSIFY(UNPAIRED);
    g_ptr_array_add(r->requests, nostr_nip46_bunker_request_ref(request)); return;
  }
  if (g_key_file_has_group(s->seen, key)) {
    g_autofree gchar *previous = g_key_file_get_string(s->seen, key, "digest", NULL);
    REJECT(g_strcmp0(previous, digest) ? "duplicate_rpc_changed_params" : "replayed_request");
  }
  if (!event_id || g_key_file_has_group(s->seen, event_id)) REJECT("replayed_request");
  if (g_hash_table_size(s->rpcs) >= CACHE_MAX) {
    GHashTableIter it; gpointer v; Rpc *oldest = NULL;
    g_hash_table_iter_init(&it, s->rpcs);
    while (g_hash_table_iter_next(&it, NULL, &v)) { Rpc *c = v; if (c->completed && (!oldest || c->expires < oldest->expires)) oldest = c; }
    if (!oldest) REJECT("rate_limited");
    g_hash_table_remove(s->rpcs, oldest->key);
  }
  if (!remember_seen(s, event_id, key, digest, created, stream)) REJECT("replay_store_unavailable");
  r = g_new0(Rpc, 1); r->pairing_tier = -1; r->service = s; r->key = g_strdup(key); r->client = g_strdup(client);
  r->fips_peer = g_strdup(peer);
  r->digest = g_strdup(digest); r->method = g_strdup(rpc->method); r->identity = g_strdup(pinned_identity);
  r->generation = generation; r->revision = revision;
  r->delivery_cancel = nostr_nip46_cancel_handle_new();
  if (offer) {
    if (!offer->client) offer->client = g_strdup(client);
    r->offer_id = g_strdup(offer->id);
  }
  r->requests = g_ptr_array_new_with_free_func((GDestroyNotify)nostr_nip46_bunker_request_unref);
  g_ptr_array_add(r->requests, nostr_nip46_bunker_request_ref(request));
  g_hash_table_insert(s->rpcs, g_strdup(key), r);
  /* Only this callback from the core verified/decrypted envelope may create a
   * NIP-46 principal. Connect permissions are display hints, never authority. */
  g_autoptr(SignerCaller) who = signer_caller_for_nip46(client);
  if (!who) { CLASSIFY(REPLY_ONLY); complete(r, NULL, "invalid_client"); return; }
  if (is_paired) CLASSIFY(PAIRED);
  else CLASSIFY(UNPAIRED);
  SignerGateContext context = {.transport = SIGNER_TRANSPORT_NIP46, .no_approval_ui = s->no_ui,
      .existing_pairing = is_paired && !strcmp(rpc->method, "connect"),
      .pairing_relays = (const gchar *const *)(s->configured_relays ? s->configured_relays : s->relays), .claimed_name = claimed_name,
      .deadline = offer ? offer->deadline : 0};
  const gchar *a = "", *b = "";
  g_autofree gchar *relay_map = NULL;
  if (!strcmp(rpc->method, "get_relays")) { relay_map = configured_relays_token(s); a = relay_map; }
  else if (!strcmp(rpc->method, "sign_event")) a = rpc->params[0];
  else if (rpc->n_params == 2 && g_str_has_prefix(rpc->method, "nip")) { b = rpc->params[0]; a = rpc->params[1]; }
  else if (!strcmp(rpc->method, "connect") && rpc->n_params > 2) a = rpc->params[2];
  r->handle = signer_gate_submit_full(who, who->principal, methods[index].op, a, b, identity, &context, gate_reply, r);
#undef REJECT
#undef CLASSIFY
}
static void relay_state(GNostrNip46Bunker *bunker, const gchar *relay, const gchar *state, gpointer data) {
  (void)bunker; BunkerService *s = data;
  if (!contains(s->relays, relay)) return;
  /* A reply can be rejected even while the inbound subscription is healthy.
   * The publication completion still reports failure to any pairing waiter. */
  if (!g_strcmp0(state, "REJECTED")) return;
  const gchar *public_states[] = {"EOSE", "CLOSED", "AUTH", "OFFLINE", "STARTING", NULL};
  if (!state || !g_strv_contains(public_states, state)) state = "OFFLINE";
  g_hash_table_replace(s->relay_states, g_strdup(relay), g_strdup(state));
  guint ready = 0;
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->relay_states);
  while (g_hash_table_iter_next(&it, NULL, &value)) if (!strcmp(value, "EOSE")) ready++;
  if (ready) set_state(s, ready == g_strv_length(s->relays) ? BUNKER_STATE_RUNNING : BUNKER_STATE_DEGRADED, NULL);
  else {
    g_autofree gchar *origin = grotto_relay_public_name(relay);
    g_autofree gchar *reason = g_strdup_printf(_("Could not connect to %s (%s)"), origin ? origin : _("configured relay"), state);
    set_state(s, BUNKER_STATE_OFFLINE, reason);
  }
  if (s->state != BUNKER_STATE_RUNNING) {
    GList *keys = g_hash_table_get_keys(s->offers);
    for (GList *it = keys; it; it = it->next) {
      PairOffer *o = g_hash_table_lookup(s->offers, it->data);
      if (o && !o->outbound) bunker_service_cancel_pairing(s, it->data);
    }
    g_list_free(keys);
  }
  deliver_offers(s);
}
BunkerService *bunker_service_new(void) {
  BunkerService *s = g_new0(BunkerService, 1); s->refs = 1;
  s->context = g_main_context_ref_thread_default(); g_mutex_init(&s->ack_mutex);
  s->ack_sources = g_ptr_array_new_with_free_func((GDestroyNotify)g_source_unref);
  s->pairing_waiters = g_ptr_array_new_with_free_func(pairing_waiter_free);
  s->offers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, offer_free);
  s->connections = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)bunker_connection_free);
  s->rpcs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, rpc_free);
  s->relay_states = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  s->seen = g_key_file_new(); s->seen_healthy = TRUE;
  s->seen_path = g_build_filename(g_get_user_config_dir(), "grotto", "bunker-seen.ini", NULL);
  if (nostrc_profile_guard_refuses_path(s->seen_path)) s->seen_healthy = FALSE;
  else if (g_file_test(s->seen_path, G_FILE_TEST_EXISTS)) {
    s->seen_healthy = g_key_file_load_from_file(s->seen, s->seen_path, G_KEY_FILE_NONE, NULL) &&
        g_key_file_get_integer(s->seen, "meta", "version", NULL) == 1;
    gsize count; g_auto(GStrv) groups = g_key_file_get_groups(s->seen, &count);
    if (count > SEEN_MAX) s->seen_healthy = FALSE;
    for (gsize i = 0; i < count; i++) {
      if (!strcmp(groups[i], "meta")) continue;
      g_autoptr(GError) error = NULL;
      gint64 expiry = g_key_file_get_int64(s->seen, groups[i], "expires", &error);
      if (!hex64(groups[i]) || error || expiry <= 0 || expiry > (gint64)time(NULL) + 2 * FRESHNESS) s->seen_healthy = FALSE;
      if (g_key_file_has_key(s->seen, groups[i], "digest", NULL)) {
        g_autofree gchar *digest = g_key_file_get_string(s->seen, groups[i], "digest", NULL);
        if (!hex64(digest)) s->seen_healthy = FALSE;
      }
    }
  } else g_key_file_set_integer(s->seen, "meta", "version", 1);
  return s;
}
void bunker_service_free(BunkerService *s) {
  if (s) {
    g_mutex_lock(&s->ack_mutex); s->closing = TRUE; g_mutex_unlock(&s->ack_mutex);
    bunker_service_stop(s);
#ifdef GROTTO_HAVE_FIPS
    g_clear_pointer(&s->fips, grotto_bunker_fips_free);
#endif
    service_unref(s);
  }
}
typedef struct { BunkerService *service; guint generation; nostr_secure_buf key; gint result; gboolean initialize; } Start;
static void start_free(gpointer data) {
  Start *job = data; secure_free(&job->key); service_unref(job->service); g_free(job);
}
static void load_transport(GTask *task, gpointer source, gpointer data, GCancellable *cancel) {
  (void)source; (void)cancel; Start *job = data;
  /* The public marker distinguishes first use from lost credentials. Never
   * replace an established endpoint, or overwrite an unavailable keyring. */
  BunkerService *s = job->service;
  g_autofree gchar *marker = g_build_filename(g_get_user_config_dir(), "grotto", "bunker-transport-pubkey", NULL);
  g_mutex_lock(&transport_mutex);
  job->result = nostr_nip55l_bunker_transport_load(job->key.ptr);
  if (job->result == NOSTR_SIGNER_ERROR_NOT_FOUND && job->initialize &&
      !nostrc_profile_guard_refuses_path(marker) && !g_file_test(marker, G_FILE_TEST_EXISTS)) {
    char *secret = nostr_key_generate_private();
    job->result = secret && nostr_hex2bin(job->key.ptr, secret, 32) ?
        nostr_nip55l_bunker_transport_store(job->key.ptr) : NOSTR_SIGNER_ERROR_BACKEND;
    if (secret) { secure_wipe(secret, strlen(secret)); free(secret); }
  }
  if (!job->result) {
    char secret[65];
    for (guint i = 0; i < 32; i++) g_snprintf(secret + 2 * i, 3, "%02x", ((guint8 *)job->key.ptr)[i]);
    char *pubkey = nostr_key_get_public(secret); secure_wipe(secret, sizeof(secret));
    g_autofree gchar *dir = g_path_get_dirname(marker);
    if (!pubkey || nostrc_profile_guard_refuses_path(marker) || g_mkdir_with_parents(dir, 0700) ||
        !g_file_set_contents_full(marker, pubkey, -1, G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE, 0600, NULL))
      job->result = NOSTR_SIGNER_ERROR_BACKEND;
    free(pubkey);
  }
  g_mutex_unlock(&transport_mutex);
  g_atomic_int_add(&s->transport_jobs, -1);
  g_task_return_boolean(task, TRUE);
}
static void transport_ready(GObject *source, GAsyncResult *result, gpointer data) {
  (void)source; (void)data;
  Start *job = g_task_get_task_data(G_TASK(result)); BunkerService *s = job->service;
  if (job->generation != s->generation || s->closing) return;
  s->starting = FALSE;
  if (job->result) {
    set_state(s, BUNKER_STATE_ERROR, job->result == NOSTR_SIGNER_ERROR_NOT_FOUND ?
        _("Transport key missing; reset bunker endpoint") : _("Transport key unavailable")); return;
  }
  s->bunker = gnostr_nip46_bunker_new();
  gboolean installed = gnostr_nip46_bunker_set_transport_key(s->bunker, job->key.ptr, NULL) && gnostr_nip46_bunker_enable_requests(s->bunker);
  secure_wipe(job->key.ptr, job->key.len);
  if (!installed) { g_clear_object(&s->bunker); set_state(s, BUNKER_STATE_ERROR, "Invalid transport key"); return; }
  char *pk = NULL;
  nostr_nip46_bunker_get_transport_pubkey(gnostr_nip46_bunker_get_session(s->bunker), &pk);
  g_free(s->transport_pubkey); s->transport_pubkey = g_strdup(pk); free(pk);
  g_signal_connect(s->bunker, "request", G_CALLBACK(request_received), s);
  g_signal_connect(s->bunker, "relay-state", G_CALLBACK(relay_state), s);
  /* Opt-in core listen registers/dials asynchronously; no owning-thread wait. */
  if (!gnostr_nip46_bunker_listen(s->bunker, (const gchar *const *)s->relays, g_strv_length(s->relays), NULL)) {
    gnostr_nip46_bunker_stop(s->bunker); g_clear_object(&s->bunker);
    set_state(s, BUNKER_STATE_ERROR, "Failed to start bunker listener");
    return;
  }
#ifdef GROTTO_HAVE_FIPS
  grotto_bunker_fips_start(s->fips, gnostr_nip46_bunker_get_session(s->bunker));
#endif
}
void bunker_service_configure_daemon_fips(BunkerService *s) {
  g_return_if_fail(s && !s->closing && !s->starting && !s->bunker);
#ifdef GROTTO_HAVE_FIPS
  g_return_if_fail(!s->fips);
  s->fips = grotto_bunker_fips_new(s->context);
#else
  const gchar *enabled = g_getenv("GROTTO_FIPS_ENABLED");
  if (enabled && strcmp(enabled, "0"))
    g_warning("Grotto FIPS route unavailable in this build; relay bunker unchanged");
#endif
}
gboolean bunker_service_transport_busy(BunkerService *s) {
  return s && g_atomic_int_get(&s->transport_jobs) > 0;
}
void bunker_service_allow_transport_creation(BunkerService *s, gboolean allowed) {
  if (s) s->allow_transport_creation = allowed;
}
gboolean bunker_service_start(BunkerService *s, const gchar *const *relays, const gchar *identity) {
  if (!s || s->closing) return FALSE;
  gboolean initialize = s->allow_transport_creation && !s->transport_pubkey;
  /* Initial client-URI approval may be waiting for its first transport. Keep
   * that offer alive; ordinary explicit starts retain stop/start semantics. */
  if (s->bunker || s->starting || !g_hash_table_size(s->offers)) bunker_service_stop(s);
  if (identity && *identity && accounts_store_is_watch_only(accounts_store_get_default(), identity)) {
    set_state(s, BUNKER_STATE_ERROR, "A signable identity is required"); return FALSE;
  }
  if (!relays || !relays[0]) { set_state(s, BUNKER_STATE_ERROR, _("No relays configured")); return FALSE; }
  if (!s->seen_healthy) { set_state(s, BUNKER_STATE_ERROR, "Replay protection unavailable"); return FALSE; }
  guint relay_count = 0;
  for (; relays[relay_count]; relay_count++) {
    if (relay_count >= 64 || strlen(relays[relay_count]) > 2048) {
      set_state(s, BUNKER_STATE_ERROR, "Relay configuration exceeds bounds"); return FALSE;
    }
  }
  if (!grotto_relays_validate(relays, relay_count, NULL)) {
    set_state(s, BUNKER_STATE_ERROR, "Invalid or unsupported relay URL"); return FALSE;
  }
  g_autofree gchar *canonical = NULL;
  if (nostr_nip55l_relays_from_list(relays, relay_count, &canonical)) {
    set_state(s, BUNKER_STATE_ERROR, "Invalid or unsupported relay URL"); return FALSE;
  }
  g_autoptr(JsonParser) parsed = json_parser_new();
  if (!json_parser_load_from_data(parsed, canonical, -1, NULL) || !JSON_NODE_HOLDS_ARRAY(json_parser_get_root(parsed))) {
    set_state(s, BUNKER_STATE_ERROR, "Invalid relay configuration"); return FALSE;
  }
  JsonArray *urls = json_node_get_array(json_parser_get_root(parsed));
  g_auto(GStrv) candidate_relays = g_new0(gchar *, json_array_get_length(urls) + 1);
  for (guint i = 0; i < json_array_get_length(urls); i++) candidate_relays[i] = g_strdup(json_array_get_string_element(urls, i));
  g_autofree gchar *candidate_identity = NULL;
  if (hex64(identity)) {
    guint8 public_key[32]; char *npub = NULL;
    if (!nostr_hex2bin(public_key, identity, sizeof(public_key)) || nostr_nip19_encode_npub(public_key, &npub)) {
      set_state(s, BUNKER_STATE_ERROR, "Invalid identity"); return FALSE;
    }
    candidate_identity = npub;
  } else candidate_identity = g_strdup(identity ? identity : "");
  g_strfreev(s->relays); s->relays = g_steal_pointer(&candidate_relays);
  g_free(s->identity_npub); s->identity_npub = g_steal_pointer(&candidate_identity);
  Start *job = g_new0(Start, 1); job->service = s; job->generation = s->generation;
  job->initialize = initialize;
  job->key = secure_alloc(32);
  if (!job->key.ptr) { g_free(job); set_state(s, BUNKER_STATE_ERROR, "Transport key allocation failed"); return FALSE; }
  g_atomic_int_inc(&s->refs);
  g_autoptr(GTask) task = g_task_new(NULL, NULL, transport_ready, NULL);
  g_task_set_task_data(task, job, start_free);
  s->starting = TRUE; set_state(s, BUNKER_STATE_STARTING, NULL);
  g_atomic_int_inc(&s->transport_jobs);
  g_task_run_in_thread(task, load_transport);
  return TRUE;
}
void bunker_service_stop(BunkerService *s) {
  if (!s) return;
  if (s->bunker) set_state(s, BUNKER_STATE_STOPPING, NULL);
  s->generation++;
#ifdef GROTTO_HAVE_FIPS
  grotto_bunker_fips_stop(s->fips);
#endif
  finish_pairing_waiters(s, NULL, NULL, FALSE);
  GHashTableIter offers; gpointer value_offer; g_hash_table_iter_init(&offers, s->offers);
  while (g_hash_table_iter_next(&offers, NULL, &value_offer)) signer_gate_cancel(((PairOffer *)value_offer)->handle);
  g_hash_table_remove_all(s->offers);
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value;
    if (!r->completed) { signer_gate_cancel(r->handle); if (!r->completed) complete(r, NULL, "cancelled"); }
  }
  if (s->bunker) {
    g_signal_handlers_disconnect_by_data(s->bunker, s);
    gnostr_nip46_bunker_stop(s->bunker);
    g_clear_object(&s->bunker);
  }
  g_mutex_lock(&s->ack_mutex);
  for (guint i = 0; i < s->ack_sources->len; i++) g_source_destroy(s->ack_sources->pdata[i]);
  g_ptr_array_set_size(s->ack_sources, 0); g_mutex_unlock(&s->ack_mutex);
  s->starting = FALSE;
  g_hash_table_remove_all(s->connections); g_hash_table_remove_all(s->rpcs); g_hash_table_remove_all(s->relay_states);
  set_state(s, BUNKER_STATE_STOPPED, NULL);
}
gboolean bunker_service_reset_replay(BunkerService *s) {
  if (!s || s->bunker || s->starting) return FALSE;
  g_key_file_unref(s->seen); s->seen = g_key_file_new();
  g_key_file_set_integer(s->seen, "meta", "version", 1);
  s->seen_healthy = TRUE; return persist_seen(s);
}
gboolean bunker_service_replay_healthy(BunkerService *s) { return s && s->seen_healthy; }
gboolean bunker_service_restart(BunkerService *s) {
  if (!s) return FALSE;
  g_auto(GStrv) relays = g_strdupv(s->relays);
  g_autofree gchar *identity = g_strdup(s->identity_npub);
  return bunker_service_start(s, (const gchar *const *)relays, identity);
}
void bunker_service_fail_configuration(BunkerService *s) {
  if (s) { bunker_service_stop(s); set_state(s, BUNKER_STATE_ERROR, "Could not safely apply desired bunker configuration"); }
}
void bunker_service_fail_transport(BunkerService *s) {
  if (s) set_state(s, BUNKER_STATE_ERROR, "Transport key reset failed");
}
BunkerState bunker_service_get_state(BunkerService *s) { return s ? s->state : BUNKER_STATE_STOPPED; }
const gchar *bunker_service_get_error(BunkerService *s) { return s ? s->error_message : NULL; }
const gchar *bunker_service_get_transport_pubkey(BunkerService *s) { return s ? s->transport_pubkey : NULL; }
gchar *bunker_service_get_bunker_uri(BunkerService *s, const gchar *secret) {
  if (!s || !s->bunker || s->state != BUNKER_STATE_RUNNING) return NULL;
  gchar **relays = s->configured_relays ? s->configured_relays : s->relays;
  if (!relays || !relays[0]) return NULL;
  gchar *uri = NULL;
#ifdef GROTTO_HAVE_FIPS
  NostrNip46FipsEndpoint endpoint;
  if (grotto_bunker_fips_endpoint(s->fips, &endpoint)) {
    char *built = NULL;
    if (nostr_nip46_bunker_issue_bunker_uri_with_fips(gnostr_nip46_bunker_get_session(s->bunker),
          s->transport_pubkey, (const gchar *const *)relays, g_strv_length(relays), secret, &endpoint, &built))
      return NULL;
    uri = g_strdup(built);
    secure_wipe(built, strlen(built)); free(built);
    return uri;
  }
#endif
  gnostr_nip46_bunker_issue_uri(s->bunker, s->transport_pubkey, (const gchar *const *)relays, g_strv_length(relays), secret, &uri, NULL);
  return uri;
}
gboolean bunker_service_disconnect_client(BunkerService *s, const gchar *client) {
  if (!s || !hex64(client)) return FALSE;
  g_autofree gchar *principal = g_strdup_printf("nip46:%s", client);
  signer_gate_connection_closed(principal);
  finish_pairing_waiters(s, client, NULL, FALSE);
  GList *offers = g_hash_table_get_keys(s->offers);
  for (GList *it = offers; it; it = it->next) {
    PairOffer *o = g_hash_table_lookup(s->offers, it->data);
    if (o && !g_strcmp0(o->client, client)) bunker_service_cancel_pairing(s, it->data);
  }
  g_list_free(offers);
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value;
    if (strcmp(r->client, client)) continue;
    /* Also fence a connect ack queued after the gate has terminalized, when
     * there is no longer a live gate continuation to cancel. */
    if (!r->completed) { signer_gate_cancel(r->handle); if (!r->completed) complete(r, NULL, "cancelled"); }
    g_hash_table_iter_remove(&it);
  }
  return g_hash_table_remove(s->connections, client);
}
GPtrArray *bunker_service_list_connections(BunkerService *s) {
  if (!s) return NULL;
  GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)bunker_connection_free);
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->connections);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    BunkerConnection *c = value, *copy = g_new0(BunkerConnection, 1); *copy = *c;
    copy->client_pubkey = g_strdup(c->client_pubkey); copy->app_name = g_strdup(c->app_name); copy->permissions = g_strdupv(c->permissions);
    g_ptr_array_add(out, copy);
  }
  return out;
}
void bunker_service_set_configured_relays(BunkerService *s, const gchar *const *relays) {
  if (!s) return;
  g_strfreev(s->configured_relays); s->configured_relays = g_strdupv((gchar **)relays);
}
void bunker_service_set_allowed_methods(BunkerService *s, const gchar *const *values) {
  if (!s) return;
  g_strfreev(s->allowed_methods); s->allowed_methods = g_strdupv((gchar **)values);
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value;
    if (!r->completed && strcmp(r->method, "connect") && !contains(s->allowed_methods, r->method)) {
      signer_gate_cancel(r->handle); if (!r->completed) complete(r, NULL, "unsupported_method");
    }
  }
}
void bunker_service_set_allowed_pubkeys(BunkerService *s, const gchar *const *values) {
  if (!s) return;
  g_strfreev(s->allowed_pubkeys); s->allowed_pubkeys = g_strdupv((gchar **)values);
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value;
    if (!r->completed && !strcmp(r->method, "connect") && !contains(s->allowed_pubkeys, r->client) && !paired(s, r->client, NULL)) {
      signer_gate_cancel(r->handle); if (!r->completed) complete(r, NULL, "cancelled");
    }
  }
}
void bunker_service_set_state_callback(BunkerService *s, BunkerStateChangedCb cb, gpointer data) { if (s) { s->state_cb = cb; s->state_cb_ud = data; } }
void bunker_service_set_connection_callback(BunkerService *s, BunkerConnectionCb cb, gpointer data) { if (s) { s->conn_cb = cb; s->conn_cb_ud = data; } }
void bunker_service_set_client_lookup(BunkerService *s, BunkerClientLookupCb cb, gpointer data) { if (s) { s->lookup = cb; s->lookup_ud = data; } }
void bunker_service_set_no_approval_ui(BunkerService *s, gboolean no_ui) { if (s) s->no_ui = no_ui; }
void bunker_service_set_pairing_commit(BunkerService *s, BunkerPairingCommitCb cb, gpointer data) {
  if (s) { s->commit = cb; s->commit_ud = data; }
}
static gboolean pairing_error(GError **error, GIOErrorEnum code) {
  g_set_error_literal(error, G_IO_ERROR, code, "Pairing unavailable; check the identity and bunker relay status"); return FALSE;
}
gboolean bunker_service_cancel_pairing(BunkerService *s, const gchar *id) {
  PairOffer *o = s && id ? g_hash_table_lookup(s->offers, id) : NULL;
  if (!o && s && id) {
    GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->offers);
    while (g_hash_table_iter_next(&it, NULL, &value)) {
      PairOffer *candidate = value;
      if (!g_strcmp0(candidate->request_id, id)) { o = candidate; break; }
    }
  }
  if (!o || o->terminal) return FALSE;
  g_autofree gchar *owned_id = g_strdup(o->id); id = owned_id;
  if (o->outbound && o->client) finish_pairing_waiters(s, o->client, o->identity, FALSE);
  o->terminal = TRUE; signer_gate_cancel(o->handle);
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value;
    if (!g_strcmp0(r->offer_id, id) && !r->completed) {
      signer_gate_cancel(r->handle); if (!r->completed) complete(r, NULL, "pairing_cancelled");
    }
  }
  return g_hash_table_remove(s->offers, id);
}
gboolean bunker_service_pairing_tier(BunkerService *s, const gchar *client, gint tier) {
  if (!s || tier < SIGNER_TRUST_LOW || tier > SIGNER_TRUST_FULL) return FALSE;
  gboolean found = FALSE; GHashTableIter it; gpointer value;
  g_hash_table_iter_init(&it, s->offers);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    PairOffer *o = value;
    if (!o->terminal && !o->consumed && !g_strcmp0(o->client, client)) { o->tier = tier; found = TRUE; }
  }
  g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value;
    if (!r->completed && !strcmp(r->method, "connect") && !g_strcmp0(r->client, client)) { r->pairing_tier = tier; found = TRUE; }
  }
  return found;
}
void bunker_service_invalidate_pairings(BunkerService *s) {
  if (!s) return;
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    Rpc *r = value;
    if (r->awaiting_ack) { r->awaiting_ack = FALSE; nostr_nip46_cancel_handle_cancel(r->delivery_cancel); }
  }
  finish_pairing_waiters(s, NULL, NULL, FALSE);
  GList *keys = g_hash_table_get_keys(s->offers);
  for (GList *it = keys; it; it = it->next) bunker_service_cancel_pairing(s, it->data);
  g_list_free(keys);
}
static gboolean retire_offer(gpointer data) {
  PairOffer *o = data; g_clear_pointer(&o->delivery, g_source_unref);
  g_hash_table_remove(o->service->offers, o->id); return G_SOURCE_REMOVE;
}
static void finish_offer(PairOffer *o) {
  o->terminal = TRUE; secure_free(&o->secret);
  if (!o->delivery) {
    o->delivery = g_idle_source_new(); g_source_set_callback(o->delivery, retire_offer, o, NULL);
    g_source_attach(o->delivery, o->service->context);
  }
}
static void wipe_variant_string(gpointer data) { wipe(data); }
static gboolean offer_expired(gpointer data) {
  PairOffer *o = data; BunkerService *s = o->service; gboolean connection_link = o->connection_link;
  bunker_service_cancel_pairing(s, o->id);
  if (connection_link) pairing_status_changed(s);
  return G_SOURCE_REMOVE;
}
static PairOffer *offer_new(BunkerService *s, const gchar *identity, const gchar *label, GError **error) {
  SignerApprovalService *approval = signer_get_approval_service();
  if (!s || s->closing || s->no_ui || !s->seen_healthy || !approval || signer_approval_service_is_paused(approval)) {
    pairing_error(error, G_IO_ERROR_NOT_CONNECTED); return NULL;
  }
  GHashTableIter retired; gpointer old; g_hash_table_iter_init(&retired, s->offers);
  while (g_hash_table_iter_next(&retired, NULL, &old))
    if (((PairOffer *)old)->terminal) g_hash_table_iter_remove(&retired);
  if (g_hash_table_size(s->offers) >= 4) { pairing_error(error, G_IO_ERROR_BUSY); return NULL; }
  guint8 pubkey[32]; char *npub = NULL;
  gboolean valid = identity && (hex64(identity) ? nostr_hex2bin(pubkey, identity, sizeof(pubkey)) : !nostr_nip19_decode_npub(identity, pubkey));
  if (!valid || nostr_nip19_encode_npub(pubkey, &npub) || accounts_store_is_watch_only(accounts_store_get_default(), identity) ||
      !label || strlen(label) > 160 || !g_utf8_validate(label, -1, NULL)) {
    free(npub); pairing_error(error, G_IO_ERROR_INVALID_ARGUMENT); return NULL;
  }
  PairOffer *o = g_new0(PairOffer, 1); o->tier = -1; o->service = s;
  o->id = g_uuid_string_random(); o->identity = g_strdup(npub); free(npub);
  o->label = g_strdup(label); o->generation = s->generation;
  o->security_generation = signer_approval_service_generation(approval);
  o->delivery_cancel = nostr_nip46_cancel_handle_new();
  if (!o->delivery_cancel) { offer_free(o); pairing_error(error, G_IO_ERROR_FAILED); return NULL; }
  guint ttl_ms = 300000;
  if (nostrc_profile_guard_under_test()) {
    const gchar *value = g_getenv("GROTTO_TEST_PAIRING_TTL_MS");
    guint64 test_ttl = value ? g_ascii_strtoull(value, NULL, 10) : 0;
    if (test_ttl >= 100 && test_ttl <= 300000) ttl_ms = test_ttl;
  }
  o->deadline = g_get_monotonic_time() + (gint64)ttl_ms * 1000;
  o->expiry = g_timeout_source_new(ttl_ms);
  g_source_set_callback(o->expiry, offer_expired, o, NULL);
  g_source_attach(o->expiry, g_main_context_get_thread_default());
  g_hash_table_insert(s->offers, g_strdup(o->id), o); return o;
}
static GVariant *pairing_offer(BunkerService *s, PairOffer *o, GError **error);
GVariant *bunker_service_create_pairing(BunkerService *s, const gchar *identity, const gchar *label, GError **error) {
  if (!s || s->state != BUNKER_STATE_RUNNING) { pairing_error(error, G_IO_ERROR_NOT_CONNECTED); return NULL; }
  PairOffer *o = offer_new(s, identity, label, error); if (!o) return NULL;
  nostr_secure_buf random = secure_alloc(32); o->secret = secure_alloc(44);
  if (!random.ptr || !o->secret.ptr || RAND_bytes(random.ptr, 32) != 1) {
    secure_free(&random); bunker_service_cancel_pairing(s, o->id); pairing_error(error, G_IO_ERROR_FAILED); return NULL;
  }
  gchar *encoded = g_base64_encode(random.ptr, 32); secure_free(&random);
  for (guint i = 0; i < 43; i++) ((gchar *)o->secret.ptr)[i] = encoded[i] == '+' ? '-' : encoded[i] == '/' ? '_' : encoded[i];
  ((gchar *)o->secret.ptr)[43] = 0; wipe(encoded);
  return pairing_offer(s, o, error);
}
static GVariant *pairing_offer(BunkerService *s, PairOffer *o, GError **error) {
  gchar *uri = bunker_service_get_bunker_uri(s, o->secret.ptr);
  if (!uri) { bunker_service_cancel_pairing(s, o->id); pairing_error(error, G_IO_ERROR_FAILED); return NULL; }
  GVariantBuilder b; g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
  g_variant_builder_add(&b, "{sv}", "pairing_id", g_variant_new_string(o->id));
  g_variant_builder_add(&b, "{sv}", "identity", g_variant_new_string(o->identity));
  g_variant_builder_add(&b, "{sv}", "uri", g_variant_new_from_data(G_VARIANT_TYPE_STRING,
      uri, strlen(uri) + 1, TRUE, wipe_variant_string, uri));
  g_variant_builder_add(&b, "{sv}", "expires_at", g_variant_new_uint64(time(NULL) + (o->deadline - g_get_monotonic_time() + G_USEC_PER_SEC - 1) / G_USEC_PER_SEC));
  return g_variant_ref_sink(g_variant_builder_end(&b));
}
GVariant *bunker_service_connection_link(BunkerService *s, const gchar *identity, GError **error) {
  SignerApprovalService *approval = signer_get_approval_service();
  if (!s || s->closing || s->no_ui || !s->seen_healthy || !approval || signer_approval_service_is_paused(approval) || s->state != BUNKER_STATE_RUNNING) { pairing_error(error, G_IO_ERROR_NOT_CONNECTED); return NULL; }
  GHashTableIter it; gpointer value;
  g_hash_table_iter_init(&it, s->offers);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    PairOffer *o = value;
    if (o->connection_link && !g_strcmp0(o->identity, identity) && !o->consumed && !o->terminal &&
        o->generation == s->generation && o->security_generation == signer_approval_service_generation(approval) &&
        o->deadline > g_get_monotonic_time() && o->secret.ptr)
      return pairing_offer(s, o, error);
  }
  GVariant *offer = bunker_service_create_pairing(s, identity, "", error);
  if (offer) {
    const gchar *id = NULL; g_variant_lookup(offer, "pairing_id", "&s", &id);
    PairOffer *o = g_hash_table_lookup(s->offers, id); o->connection_link = TRUE;
  }
  return offer;
}
static void deliver_offers(BunkerService *s) {
  GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->offers);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    PairOffer *o = value;
    if (!o->outbound || !o->approved || o->consumed || o->terminal || o->deadline <= g_get_monotonic_time()) continue;
    SignerApprovalService *approval = signer_get_approval_service();
    if (!approval || signer_approval_service_is_paused(approval) || o->security_generation != signer_approval_service_generation(approval)) {
      finish_offer(o); continue;
    }
    gboolean ready = FALSE;
    for (guint i = 0; o->relays && o->relays[i]; i++)
      if (!g_strcmp0(g_hash_table_lookup(s->relay_states, o->relays[i]), "EOSE")) ready = TRUE;
    if (!ready) continue;
    AckDelivery *delivery = ack_delivery(s, o->id, o->client, o->identity, TRUE, o->delivery_cancel);
    if (!nostr_nip46_bunker_connect_response(gnostr_nip46_bunker_get_session(s->bunker), o->client, o->secret.ptr,
        (const gchar *const *)o->relays, g_strv_length(o->relays), o->delivery_cancel, ack_published, delivery)) {
      o->consumed = TRUE; secure_free(&o->secret);
    } else { ack_delivery_free(delivery); finish_offer(o); }
  }
}
static gboolean outbound_delivered(gpointer data) {
  PairOffer *o = data; BunkerService *s = o->service;
  g_clear_pointer(&o->delivery, g_source_unref);
  SignerApprovalService *approval = signer_get_approval_service();
  if (o->terminal || o->generation != s->generation || o->deadline <= g_get_monotonic_time() ||
      !approval || signer_approval_service_is_paused(approval) || o->security_generation != signer_approval_service_generation(approval)) {
    finish_offer(o); return G_SOURCE_REMOVE;
  }
  o->approved = TRUE;
  g_autofree gchar *id = g_strdup(o->id);
  g_autofree gchar *attempt = g_compute_checksum_for_string(G_CHECKSUM_SHA256, o->id, -1);
  gboolean committed = s->commit && s->commit(o->client, o->identity, o->label,
      (const gchar *const *)o->relays, o->tier, FALSE, attempt, NULL, s->commit_ud);
  /* A failed live diff stops the service and may have destroyed this offer. */
  o = g_hash_table_lookup(s->offers, id);
  if (!o) return G_SOURCE_REMOVE;
  if (!committed) { finish_offer(o); return G_SOURCE_REMOVE; }
  deliver_offers(s); return G_SOURCE_REMOVE;
}
static void outbound_reply(gpointer data, const gchar *error, const gchar *message, const gchar *result) {
  (void)message; (void)result; PairOffer *o = data;
  if (error || o->terminal) { finish_offer(o); return; }
  o->delivery = g_idle_source_new();
  g_source_set_callback(o->delivery, outbound_delivered, o, NULL);
  g_source_attach(o->delivery, g_main_context_get_thread_default());
}
gchar *bunker_service_accept_connect_uri(BunkerService *s, const gchar *text, const gchar *identity, GError **error) {
  NostrNip46ConnectURI uri;
  if (!grotto_connect_parse(text, &uri, error)) return NULL;
  PairOffer *o = offer_new(s, identity, "", error);
  if (!o) { grotto_connect_clear(&uri); return NULL; }
  o->outbound = TRUE; o->client = g_strdup(uri.client_pubkey_hex);
  o->name = g_strdup(uri.name); o->hints = g_strdup(uri.perms_csv);
  o->relays = g_new0(gchar *, uri.n_relays + 1);
  for (gsize i = 0; i < uri.n_relays; i++) o->relays[i] = g_strdup(uri.relays[i]);
  o->secret = secure_alloc(strlen(uri.secret) + 1);
  if (!o->secret.ptr) {
    grotto_connect_clear(&uri); bunker_service_cancel_pairing(s, o->id); pairing_error(error, G_IO_ERROR_FAILED); return NULL;
  }
  strcpy(o->secret.ptr, uri.secret); grotto_connect_clear(&uri);
  g_autoptr(SignerCaller) who = signer_caller_for_nip46(o->client);
  SignerGateContext context = {.transport = SIGNER_TRANSPORT_NIP46, .claimed_name = o->name,
      .pairing_relays = (const gchar *const *)o->relays, .deadline = o->deadline, .flow_id = o->id};
  o->handle = signer_gate_submit_full(who, who->principal, SIGNER_GATE_CONNECT, o->hints ? o->hints : "",
      o->id, o->identity, &context, outbound_reply, o);
  gchar *id = signer_gate_handle_request_id(o->handle); o->request_id = g_strdup(id);
  if (!id) { bunker_service_cancel_pairing(s, o->id); pairing_error(error, G_IO_ERROR_FAILED); }
  return id;
}
gboolean bunker_service_reconfigure(BunkerService *s, const gchar *const *relays, const gchar *identity) {
  if (!s) return FALSE;
  if (!relays || !relays[0]) {
    bunker_service_stop(s); set_state(s, BUNKER_STATE_ERROR, _("No relays configured")); return FALSE;
  }
  if (!grotto_relays_validate(relays, g_strv_length((gchar **)relays), NULL)) return FALSE;
  g_autofree gchar *canonical = NULL;
  if (nostr_nip55l_relays_from_list(relays, g_strv_length((gchar **)relays), &canonical)) return FALSE;
  g_autoptr(JsonParser) parser = json_parser_new();
  if (!json_parser_load_from_data(parser, canonical, -1, NULL)) return FALSE;
  JsonArray *array = json_node_get_array(json_parser_get_root(parser));
  g_auto(GStrv) normalized = g_new0(gchar *, json_array_get_length(array) + 1);
  for (guint i = 0; i < json_array_get_length(array); i++) normalized[i] = g_strdup(json_array_get_string_element(array, i));
  relays = (const gchar *const *)normalized;
  if (!s->bunker) {
    if (s->starting) {
      g_strfreev(s->relays); s->relays = g_strdupv((gchar **)relays); return TRUE;
    }
    return bunker_service_start(s, relays, identity);
  }
  if (nostr_nip46_bunker_reconfigure_relays(gnostr_nip46_bunker_get_session(s->bunker), relays, g_strv_length((gchar **)relays))) return FALSE;
  for (guint i = s->pairing_waiters->len; i > 0; i--) {
    PairingWaiter *w = s->pairing_waiters->pdata[i - 1];
    const gchar *source = nostr_nip46_bunker_request_relay(w->request);
    if (source && !g_strv_contains(relays, source)) {
      nostr_nip46_bunker_request_complete(w->request, NULL, "relay_removed");
      g_ptr_array_remove_index(s->pairing_waiters, i - 1);
    }
  }
  GHashTableIter requests; gpointer value; g_hash_table_iter_init(&requests, s->rpcs);
  while (g_hash_table_iter_next(&requests, NULL, &value)) {
    Rpc *r = value; if (r->completed) continue;
    for (guint i = r->requests->len; i > 0; i--) {
      NostrNip46BunkerRequest *request = r->requests->pdata[i - 1];
      const gchar *source = nostr_nip46_bunker_request_relay(request);
      if (source && !g_strv_contains(relays, source)) {
        nostr_nip46_bunker_request_complete(request, NULL, "relay_removed");
        g_ptr_array_remove_index(r->requests, i - 1);
      }
    }
    if (!r->requests->len) { signer_gate_cancel(r->handle); if (!r->completed) complete(r, NULL, "relay_removed"); }
  }
  g_strfreev(s->relays); s->relays = g_strdupv((gchar **)relays);
  GHashTableIter it; gpointer key; g_hash_table_iter_init(&it, s->relay_states);
  while (g_hash_table_iter_next(&it, &key, NULL)) if (!contains(s->relays, key)) g_hash_table_iter_remove(&it);
  guint ready = 0;
  for (guint i = 0; s->relays[i]; i++) if (!g_strcmp0(g_hash_table_lookup(s->relay_states, s->relays[i]), "EOSE")) ready++;
  set_state(s, ready ? (ready == g_strv_length(s->relays) ? BUNKER_STATE_RUNNING : BUNKER_STATE_DEGRADED) : BUNKER_STATE_STARTING, NULL);
  return TRUE;
}
guint bunker_service_pending_acks(BunkerService *s) {
  if (!s) return 0;
  guint count = 0; GHashTableIter it; gpointer value; g_hash_table_iter_init(&it, s->rpcs);
  while (g_hash_table_iter_next(&it, NULL, &value)) count += ((Rpc *)value)->ack_pending;
  g_hash_table_iter_init(&it, s->offers);
  while (g_hash_table_iter_next(&it, NULL, &value)) {
    PairOffer *o = value; if (o->outbound && o->consumed && !o->terminal) count++;
  }
  return count;
}
guint bunker_service_pending_pairing_requests(BunkerService *s) { return s ? s->pairing_waiters->len : 0; }
GVariant *bunker_service_relay_status(BunkerService *s) {
  GVariantBuilder rows; g_variant_builder_init(&rows, G_VARIANT_TYPE("a{ss}"));
  for (guint i = 0; s && s->relays && s->relays[i]; i++) {
    const gchar *state = g_hash_table_lookup(s->relay_states, s->relays[i]);
    g_autofree gchar *origin = grotto_relay_public_name(s->relays[i]);
    g_autofree gchar *fallback = origin ? NULL : g_strdup_printf("relay-%u", i + 1);
    g_variant_builder_add(&rows, "{ss}", origin ? origin : fallback, state ? state : "STARTING");
  }
  return g_variant_ref_sink(g_variant_builder_end(&rows));
}
