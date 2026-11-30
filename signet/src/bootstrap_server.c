/* SPDX-License-Identifier: MIT
 *
 * bootstrap_server.c - HTTP endpoints for Signet v2 bootstrap and re-auth.
 *
 * POST /bootstrap  - Verify token and possession proof, mint single-use handoff URI
 * GET  /challenge  - Issue challenge for agent re-authentication
 * POST /auth       - Verify signed auth event, persist and return session lease/token
 *
 * Uses libmicrohttpd following the same pattern as health_server.c.
 */

#include "signet/bootstrap_server.h"
#include "signet/health_server.h"  /* g_signet_metrics */
#include "signet/key_store.h"
#include "signet/store.h"
#include "signet/store_tokens.h"
#include "signet/store_leases.h"
#include "signet/nostr_auth.h"
#include "nostr_auth_private.h"
#include "secret_json.h"
#include "signet/audit_logger.h"

#include <inttypes.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <glib.h>
/* glib.h is found via pkg-config glib-2.0 --cflags */
#include <json-glib/json-glib.h>
#include <microhttpd.h>
#include <sodium.h>
#include <arpa/inet.h>
#include "http_listen.h"

/* Max POST body size (8 KiB — bootstrap tokens and auth events are small). */
#define MAX_POST_SIZE 8192

struct SignetBootstrapServer {
  char *listen;
  SignetHttpListen address;
  SignetHttpCidr *proxy_masks;
  size_t n_proxy_masks;
  struct MHD_Daemon *mhd;
  SignetKeyStore *keys;
  SignetStore *store;
  SignetChallengeStore *challenges;
  SignetAuditLogger *audit;
  const SignetFleetRegistry *fleet;
  char *bunker_pubkey_hex;
  char **relay_urls;
  size_t n_relay_urls;
  bool require_tls;
};

/* Per-connection context for accumulating POST body. */
typedef struct {
  char *buf;
  size_t len;
  size_t cap;
} PostCtx;

static int64_t signet_now_unix(void) {
  return (int64_t)time(NULL);
}

typedef struct {
  unsigned int count;
  bool https;
} ForwardedProto;

static enum MHD_Result forwarded_proto(void *cls, enum MHD_ValueKind kind,
                                       const char *key, const char *value) {
  (void)kind;
  ForwardedProto *proto = cls;
  if (key && g_ascii_strcasecmp(key, "X-Forwarded-Proto") == 0) {
    proto->count++;
    char *trimmed = g_strdup(value ? value : "");
    g_strstrip(trimmed);
    proto->https = g_ascii_strcasecmp(trimmed, "https") == 0;
    g_free(trimmed);
  }
  return MHD_YES;
}

static bool signet_bootstrap_is_tls(SignetBootstrapServer *bs, struct MHD_Connection *conn) {
  const union MHD_ConnectionInfo *info = MHD_get_connection_info(conn, MHD_CONNECTION_INFO_CLIENT_ADDRESS);
  if (!info || !info->client_addr) return false;
  bool trusted = false;
  for (size_t i = 0; i < bs->n_proxy_masks; i++)
    if (signet_http_cidr_matches(&bs->proxy_masks[i], info->client_addr)) trusted = true;
  if (!trusted) return false;
  ForwardedProto proto = {0};
  MHD_get_connection_values(conn, MHD_HEADER_KIND, forwarded_proto, &proto);
  return proto.count == 1 && proto.https;
}

/* ----------------------------- JSON helpers ------------------------------- */

static char *json_response(JsonObject *object) {
  JsonNode *root = json_node_new(JSON_NODE_OBJECT);
  json_node_take_object(root, object);
  JsonGenerator *gen = json_generator_new();
  json_generator_set_root(gen, root);
  char *out = json_generator_to_data(gen, NULL);
  signet_secret_json_generator_unref(gen);
  signet_secret_json_node_unref(root);
  return out;
}

static char *json_error(const char *message) {
  JsonObject *o = json_object_new();
  json_object_set_string_member(o, "error", message);
  return json_response(o);
}

static void signet_sha256_hex(const char *input, char out_hex[crypto_hash_sha256_BYTES * 2 + 1]) {
  uint8_t hash_raw[crypto_hash_sha256_BYTES];
  crypto_hash_sha256(hash_raw, (const uint8_t *)input, strlen(input));
  for (size_t i = 0; i < crypto_hash_sha256_BYTES; i++) {
    sprintf(out_hex + (i * 2), "%02x", hash_raw[i]);
  }
  out_hex[crypto_hash_sha256_BYTES * 2] = '\0';
  sodium_memzero(hash_raw, sizeof(hash_raw));
}

static void signet_response_free(void *data) {
  signet_secret_gfree(data);
}

static enum MHD_Result
send_json(struct MHD_Connection *conn, unsigned int status, char *json) {
  struct MHD_Response *resp = MHD_create_response_from_buffer_with_free_callback(
      strlen(json), json, signet_response_free);
  if (!resp) {
    signet_secret_gfree(json);
    return MHD_NO;
  }
  MHD_add_response_header(resp, "Content-Type", "application/json");
  MHD_add_response_header(resp, "Cache-Control", "no-store");
  enum MHD_Result ret = MHD_queue_response(conn, status, resp);
  MHD_destroy_response(resp);
  return ret;
}

/* ----------------------------- POST /bootstrap --------------------------- */

/* Request JSON:
 *   {"token": "<raw_token>", "agent_id": "<id>", "bootstrap_pubkey": "<hex>",
 *    "auth_event": <signed kind SIGNET_AUTH_KIND event object>}
 * Signed tags: challenge, agent, purpose=signet-bootstrap, token=SHA256(raw_token).
 * Response JSON (200):
 *   {"uri": "bunker://...", "pubkey": "<hex>"}
 * Errors: 400, 403, 404, 409, 500
 */
static enum MHD_Result
handle_bootstrap(SignetBootstrapServer *bs, struct MHD_Connection *conn,
                 const char *body, size_t body_len) {
  (void)body_len;

  /* Parse JSON body. */
  JsonParser *parser = json_parser_new();
  if (!parser)
    return send_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                     json_error("internal error"));

  GError *err = NULL;
  if (!json_parser_load_from_data(parser, body, -1, &err)) {
    signet_secret_json_parser_unref(parser);
    if (err) g_error_free(err);
    return send_json(conn, MHD_HTTP_BAD_REQUEST,
                     json_error("invalid JSON"));
  }

  JsonNode *root = json_parser_get_root(parser);
  JsonObject *obj = (root && JSON_NODE_HOLDS_OBJECT(root))
                        ? json_node_get_object(root)
                        : NULL;
  if (!obj) {
    signet_secret_json_parser_unref(parser);
    return send_json(conn, MHD_HTTP_BAD_REQUEST,
                     json_error("expected JSON object"));
  }

  const char *token = json_object_has_member(obj, "token")
                          ? json_object_get_string_member(obj, "token")
                          : NULL;
  const char *agent_id = json_object_has_member(obj, "agent_id")
                             ? json_object_get_string_member(obj, "agent_id")
                             : NULL;
  const char *bootstrap_pubkey = json_object_has_member(obj, "bootstrap_pubkey")
                                     ? json_object_get_string_member(obj, "bootstrap_pubkey")
                                     : NULL;

  if (!token || !token[0] || !agent_id || !agent_id[0] ||
      !bootstrap_pubkey || !bootstrap_pubkey[0]) {
    signet_secret_json_parser_unref(parser);
    return send_json(conn, MHD_HTTP_BAD_REQUEST,
                     json_error("missing token, agent_id, or bootstrap_pubkey"));
  }

  /* Increment bootstrap attempt counter. */
  g_atomic_int_inc(&g_signet_metrics.bootstrap_total);

  /* Hash the raw token for store lookup. */
  char token_hash[crypto_hash_sha256_BYTES * 2 + 1];
  signet_sha256_hex(token, token_hash);

  int64_t now = signet_now_unix();
  JsonNode *auth_node = json_object_get_member(obj, "auth_event");
  char *auth_json = auth_node && JSON_NODE_HOLDS_OBJECT(auth_node)
      ? json_to_string(auth_node, FALSE) : NULL;
  SignetAuthResult ar = signet_bootstrap_auth_verify(bs->challenges, auth_json,
      now, agent_id, bootstrap_pubkey, token_hash);
  signet_secret_gfree(auth_json);
  if (ar != SIGNET_AUTH_OK) {
    signet_secret_json_parser_unref(parser);
    return send_json(conn, MHD_HTTP_FORBIDDEN, json_error("bootstrap possession proof required"));
  }

  /* A signature by the claimed key is authority only if the token binds it. */
  SignetTokenResult tr = signet_store_verify_bootstrap_token(
      bs->store, token_hash, agent_id, bootstrap_pubkey, now);

  if (tr != SIGNET_TOKEN_OK) {
    signet_secret_json_parser_unref(parser);
    const char *msg = "token verification failed";
    unsigned int status = MHD_HTTP_FORBIDDEN;
    switch (tr) {
    case SIGNET_TOKEN_NOT_FOUND:     msg = "unknown token"; break;
    case SIGNET_TOKEN_EXPIRED:       msg = "token expired"; break;
    case SIGNET_TOKEN_ALREADY_USED:  msg = "token already used"; break;
    case SIGNET_TOKEN_MAX_ATTEMPTS:  msg = "max attempts exceeded"; break;
    case SIGNET_TOKEN_PUBKEY_MISMATCH: msg = "pubkey mismatch"; break;
    case SIGNET_TOKEN_AGENT_MISMATCH:  msg = "agent_id mismatch"; break;
    default: status = MHD_HTTP_INTERNAL_SERVER_ERROR; msg = "internal error"; break;
    }
    return send_json(conn, status, json_error(msg));
  }

  /* Bootstrap may rotate a pairing secret, never mint a new identity. */
  SignetAgentRecord rec;
  memset(&rec, 0, sizeof(rec));
  if (signet_store_get_agent(bs->store, agent_id, &rec) != 0) {
    signet_secret_json_parser_unref(parser);
    return send_json(conn, MHD_HTTP_NOT_FOUND,
                     json_error("agent not provisioned"));
  }

  char pubkey_hex[65];
  if (!signet_key_store_get_agent_pubkey(bs->keys, agent_id, pubkey_hex, sizeof(pubkey_hex))) {
    signet_agent_record_clear(&rec);
    signet_secret_json_parser_unref(parser);
    return send_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                     json_error("failed to resolve agent pubkey"));
  }

  if (bs->fleet) {
    if (bs->fleet->is_denied && bs->fleet->is_denied(pubkey_hex, bs->fleet->user_data)) {
      signet_agent_record_clear(&rec);
      signet_secret_json_parser_unref(parser);
      return send_json(conn, MHD_HTTP_FORBIDDEN, json_error("agent is denied"));
    }
    if (bs->fleet->is_in_fleet && !bs->fleet->is_in_fleet(pubkey_hex, bs->fleet->user_data)) {
      signet_agent_record_clear(&rec);
      signet_secret_json_parser_unref(parser);
      return send_json(conn, MHD_HTTP_FORBIDDEN, json_error("agent not authorized in fleet"));
    }
  }

  /* Claim before mutation: losers must not rotate the winner's secret.
   * Failure after this point deliberately burns the token and returns no URI. */
  if (signet_store_consume_bootstrap_token(bs->store, token_hash, now) != 0) {
    signet_agent_record_clear(&rec);
    signet_secret_json_parser_unref(parser);
    return send_json(conn, MHD_HTTP_FORBIDDEN, json_error("token already used"));
  }

  char *connect_secret = NULL;
  char *bunker_uri = NULL;
  int rc = signet_key_store_reissue_connect_secret(bs->keys, agent_id, pubkey_hex,
      bs->bunker_pubkey_hex, (const char *const *)bs->relay_urls, bs->n_relay_urls,
      pubkey_hex, &connect_secret, &bunker_uri);
  if (rc != 0 || !connect_secret || !bunker_uri ||
      signet_store_bind_bootstrap_token_handoff(bs->store, token_hash, connect_secret) != 0) {
    if (connect_secret) sodium_memzero(connect_secret, strlen(connect_secret));
    g_free(connect_secret);
    if (bunker_uri) sodium_memzero(bunker_uri, strlen(bunker_uri));
    g_free(bunker_uri);
    signet_agent_record_clear(&rec);
    signet_secret_json_parser_unref(parser);
    return send_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR, json_error("bootstrap handoff failed"));
  }
  sodium_memzero(connect_secret, strlen(connect_secret));
  g_free(connect_secret);

  JsonObject *response = json_object_new();
  json_object_set_string_member(response, "uri", bunker_uri ? bunker_uri : "");
  json_object_set_string_member(response, "pubkey", pubkey_hex);
  char *resp_json = json_response(response);

  signet_agent_record_clear(&rec);
  sodium_memzero(bunker_uri, strlen(bunker_uri));
  g_free(bunker_uri);
  signet_secret_json_parser_unref(parser);

  return send_json(conn, MHD_HTTP_OK, resp_json);
}

/* ----------------------------- GET /challenge ----------------------------- */

/* Query params: ?agent_id=<id>
 * Response JSON (200): {"challenge": "<hex>"}
 */
static enum MHD_Result
handle_challenge(SignetBootstrapServer *bs, struct MHD_Connection *conn) {
  const char *agent_id = MHD_lookup_connection_value(
      conn, MHD_GET_ARGUMENT_KIND, "agent_id");

  if (!agent_id || !agent_id[0] ||
      strnlen(agent_id, SIGNET_AUTH_AGENT_ID_MAX + 1) > SIGNET_AUTH_AGENT_ID_MAX)
    return send_json(conn, MHD_HTTP_BAD_REQUEST,
                     json_error("invalid agent_id query parameter"));

  SignetAgentMeta meta = {0};
  int rc = signet_store_get_agent_meta(bs->store, agent_id, &meta);
  signet_agent_meta_clear(&meta);
  if (rc != 0)
    return send_json(conn, rc > 0 ? MHD_HTTP_NOT_FOUND : MHD_HTTP_INTERNAL_SERVER_ERROR,
                     json_error("agent not provisioned"));

  int64_t now = signet_now_unix();
  char *challenge = signet_challenge_issue(bs->challenges, agent_id, now);
  if (!challenge)
    return send_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                     json_error("failed to issue challenge"));

  JsonObject *response = json_object_new();
  json_object_set_string_member(response, "challenge", challenge);
  char *resp_json = json_response(response);
  g_free(challenge);

  return send_json(conn, MHD_HTTP_OK, resp_json);
}

/* ----------------------------- POST /auth -------------------------------- */

/* Request JSON: the signed Nostr auth event (kind SIGNET_AUTH_KIND).
 * Response JSON (200):
 *   {"session_token": "<hex>", "lease_id": "<hex>", "agent_id": "<id>",
 *    "pubkey": "<hex>", "expires_at": <unix_ts>}
 * Errors: 400, 401, 403, 500
 */
static enum MHD_Result
handle_auth(SignetBootstrapServer *bs, struct MHD_Connection *conn,
            const char *body, size_t body_len) {
  (void)body_len;

  if (!body || !body[0])
    return send_json(conn, MHD_HTTP_BAD_REQUEST,
                     json_error("empty body"));

  int64_t now = signet_now_unix();
  char *agent_id = NULL;
  char *pubkey_hex = NULL;

  if (!bs->fleet || !bs->fleet->get_agent_pubkey)
    return send_json(conn, MHD_HTTP_SERVICE_UNAVAILABLE, json_error("fleet registry unavailable"));

  SignetAuthResult ar = signet_auth_verify(
      bs->challenges, bs->fleet, body, now, &agent_id, &pubkey_hex);

  if (ar != SIGNET_AUTH_OK) {
    g_free(agent_id);
    g_free(pubkey_hex);
    unsigned int status = (ar == SIGNET_AUTH_ERR_DENIED ||
                           ar == SIGNET_AUTH_ERR_NOT_IN_FLEET)
                              ? MHD_HTTP_FORBIDDEN
                              : MHD_HTTP_UNAUTHORIZED;
    return send_json(conn, status,
                     json_error(signet_auth_result_string(ar)));
  }

  /* Generate an authoritative persisted session lease. */
  uint8_t session_raw[32];
  randombytes_buf(session_raw, sizeof(session_raw));
  char session_hex[65];
  for (int i = 0; i < 32; i++)
    sprintf(session_hex + i * 2, "%02x", session_raw[i]);
  session_hex[64] = '\0';
  sodium_memzero(session_raw, sizeof(session_raw));

  uint8_t lease_raw[16];
  randombytes_buf(lease_raw, sizeof(lease_raw));
  char lease_id[33];
  for (int i = 0; i < 16; i++)
    sprintf(lease_id + i * 2, "%02x", lease_raw[i]);
  lease_id[32] = '\0';
  sodium_memzero(lease_raw, sizeof(lease_raw));

  char session_token_hash[crypto_hash_sha256_BYTES * 2 + 1];
  signet_sha256_hex(session_hex, session_token_hash);

  int64_t expires_at = now + SIGNET_SESSION_TTL_S;
  JsonObject *metadata = json_object_new();
  json_object_set_string_member(metadata, "session_token_hash", session_token_hash);
  json_object_set_string_member(metadata, "transport", "http");
  json_object_set_string_member(metadata, "auth_method", "keypair");
  json_object_set_string_member(metadata, "pubkey", pubkey_hex ? pubkey_hex : "");
  char *meta = json_response(metadata);

  if (signet_store_issue_lease(bs->store, lease_id, "session", agent_id,
                               now, expires_at, meta) != 0) {
    g_free(meta);
    g_free(agent_id);
    g_free(pubkey_hex);
    sodium_memzero(session_hex, sizeof(session_hex));
    return send_json(conn, MHD_HTTP_INTERNAL_SERVER_ERROR,
                     json_error("failed to persist session"));
  }
  g_free(meta);

  JsonObject *response = json_object_new();
  json_object_set_string_member(response, "session_token", session_hex);
  sodium_memzero(session_hex, sizeof(session_hex));
  json_object_set_string_member(response, "lease_id", lease_id);
  json_object_set_string_member(response, "agent_id", agent_id ? agent_id : "");
  json_object_set_string_member(response, "pubkey", pubkey_hex ? pubkey_hex : "");
  json_object_set_int_member(response, "expires_at", expires_at);
  char *resp_json = json_response(response);

  g_free(agent_id);
  g_free(pubkey_hex);

  return send_json(conn, MHD_HTTP_OK, resp_json);
}

/* ----------------------------- MHD handler ------------------------------- */

static enum MHD_Result
signet_bootstrap_handler(void *cls,
                         struct MHD_Connection *connection,
                         const char *url,
                         const char *method,
                         const char *version,
                         const char *upload_data,
                         size_t *upload_data_size,
                         void **con_cls) {
  (void)version;
  SignetBootstrapServer *bs = (SignetBootstrapServer *)cls;

  /* First call for a new connection: allocate POST context. */
  if (*con_cls == NULL) {
    PostCtx *pc = g_new0(PostCtx, 1);
    *con_cls = pc;
    return MHD_YES;
  }

  PostCtx *pc = (PostCtx *)*con_cls;

  /* Reject before accumulating an untrusted request body. */
  if (bs->require_tls && !signet_bootstrap_is_tls(bs, connection)) {
    return send_json(connection, MHD_HTTP_FORBIDDEN,
                     json_error("trusted TLS proxy required"));
  }

  /* Accumulate POST body. */
  if (*upload_data_size > 0) {
    size_t needed = pc->len + *upload_data_size;
    if (needed > MAX_POST_SIZE) {
      *upload_data_size = 0;
      return send_json(connection, MHD_HTTP_CONTENT_TOO_LARGE,
                       json_error("request too large"));
    }
    if (needed > pc->cap) {
      size_t capacity = needed + 256;
      char *buffer = g_malloc0(capacity + 1);
      if (pc->len) memcpy(buffer, pc->buf, pc->len);
      signet_secret_bytes_free(pc->buf, pc->cap + 1);
      pc->buf = buffer;
      pc->cap = capacity;
    }
    memcpy(pc->buf + pc->len, upload_data, *upload_data_size);
    pc->len += *upload_data_size;
    pc->buf[pc->len] = '\0';
    *upload_data_size = 0;
    return MHD_YES;
  }

  /* POST body fully received — dispatch. */

  /* GET /challenge */
  if (strcmp(method, "GET") == 0 && strcmp(url, "/challenge") == 0) {
    return handle_challenge(bs, connection);
  }

  /* POST /bootstrap */
  if (strcmp(method, "POST") == 0 && strcmp(url, "/bootstrap") == 0) {
    return handle_bootstrap(bs, connection, pc->buf, pc->len);
  }

  /* POST /auth */
  if (strcmp(method, "POST") == 0 && strcmp(url, "/auth") == 0) {
    return handle_auth(bs, connection, pc->buf, pc->len);
  }

  return send_json(connection, MHD_HTTP_NOT_FOUND,
                   json_error("not found"));
}

static void signet_post_ctx_free(void *cls,
                                 struct MHD_Connection *connection,
                                 void **con_cls,
                                 enum MHD_RequestTerminationCode toe) {
  (void)cls;
  (void)connection;
  (void)toe;
  PostCtx *pc = (PostCtx *)*con_cls;
  if (pc) {
    signet_secret_bytes_free(pc->buf, pc->cap + 1);
    g_free(pc);
  }
  *con_cls = NULL;
}

/* ------------------------------ public API -------------------------------- */

SignetBootstrapServer *signet_bootstrap_server_new(const SignetBootstrapServerConfig *cfg) {
  if (!cfg || !cfg->listen || !cfg->keys || !cfg->store || !cfg->challenges ||
      (cfg->n_trusted_proxy_cidrs && !cfg->trusted_proxy_cidrs))
    return NULL;

  SignetBootstrapServer *bs = (SignetBootstrapServer *)calloc(1, sizeof(*bs));
  if (!bs) return NULL;

  if (signet_http_listen_parse(cfg->listen, &bs->address) != 0) {
    free(bs);
    return NULL;
  }
  bs->listen = g_strdup(cfg->listen);
  bs->keys = cfg->keys;
  bs->store = cfg->store;
  bs->challenges = cfg->challenges;
  bs->audit = cfg->audit;
  bs->fleet = cfg->fleet;
  bs->bunker_pubkey_hex = g_strdup(cfg->bunker_pubkey_hex);
  bs->require_tls = cfg->require_tls;
  bs->n_proxy_masks = cfg->n_trusted_proxy_cidrs;
  bs->proxy_masks = g_new0(SignetHttpCidr, bs->n_proxy_masks);
  for (size_t i = 0; i < bs->n_proxy_masks; i++) {
    if (signet_http_cidr_parse(cfg->trusted_proxy_cidrs[i], &bs->proxy_masks[i])) {
      signet_bootstrap_server_free(bs);
      return NULL;
    }
  }

  /* Copy relay URLs. */
  if (cfg->relay_urls && cfg->n_relay_urls > 0) {
    bs->relay_urls = g_new0(char *, cfg->n_relay_urls + 1);
    for (size_t i = 0; i < cfg->n_relay_urls; i++)
      bs->relay_urls[i] = g_strdup(cfg->relay_urls[i]);
    bs->n_relay_urls = cfg->n_relay_urls;
  }

  return bs;
}

void signet_bootstrap_server_free(SignetBootstrapServer *bs) {
  if (!bs) return;
  signet_bootstrap_server_stop(bs);
  g_free(bs->listen);
  g_free(bs->proxy_masks);
  g_free(bs->bunker_pubkey_hex);
  if (bs->relay_urls) {
    for (size_t i = 0; i < bs->n_relay_urls; i++)
      g_free(bs->relay_urls[i]);
    g_free(bs->relay_urls);
  }
  free(bs);
}

int signet_bootstrap_server_start(SignetBootstrapServer *bs) {
  if (!bs || !bs->listen) return -1;
  if (bs->mhd) return 0; /* already started */
  if (!bs->require_tls) {
    g_warning("bootstrap TLS enforcement is disabled; set SIGNET_BOOTSTRAP_REQUIRE_TLS=true in production");
  }

  bs->mhd = MHD_start_daemon(
      MHD_USE_INTERNAL_POLLING_THREAD | MHD_USE_ERROR_LOG |
          (bs->address.family == AF_INET6 ? MHD_USE_IPv6 : 0),
      0,
      NULL, NULL,
      signet_bootstrap_handler, bs,
      MHD_OPTION_SOCK_ADDR, (struct sockaddr *)&bs->address.address,
      MHD_OPTION_CONNECTION_TIMEOUT, (unsigned int)5,
      MHD_OPTION_CONNECTION_LIMIT, (unsigned int)128,
      MHD_OPTION_PER_IP_CONNECTION_LIMIT, (unsigned int)32,
      MHD_OPTION_NOTIFY_COMPLETED, signet_post_ctx_free, bs,
      MHD_OPTION_END);

  return bs->mhd ? 0 : -1;
}

uint16_t signet_bootstrap_server_bound_port(SignetBootstrapServer *bs) {
  if (!bs || !bs->mhd) return 0;
  const union MHD_DaemonInfo *info = MHD_get_daemon_info(bs->mhd, MHD_DAEMON_INFO_LISTEN_FD);
  struct sockaddr_storage addr;
  socklen_t len = sizeof(addr);
  if (!info || getsockname(info->listen_fd, (struct sockaddr *)&addr, &len)) return 0;
  return ntohs(addr.ss_family == AF_INET
      ? ((struct sockaddr_in *)&addr)->sin_port
      : ((struct sockaddr_in6 *)&addr)->sin6_port);
}

void signet_bootstrap_server_stop(SignetBootstrapServer *bs) {
  if (!bs || !bs->mhd) return;
  MHD_stop_daemon(bs->mhd);
  bs->mhd = NULL;
}
