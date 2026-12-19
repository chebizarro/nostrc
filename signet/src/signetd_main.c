/* SPDX-License-Identifier: MIT
 *
 * signetd_main.c - Signet daemon entrypoint.
 *
 * Phase 7:
 * - Full daemon lifecycle with graceful shutdown (SIGINT/SIGTERM).
 * - Module initialization order + reverse-order cleanup.
 * - Relay event callback dispatches NIP-46 request events to nip46_server.
 * - Health server serves GET /health using a fast snapshot (no blocking probes).
 * - Startup/shutdown audit entries.
 *
 * Notes:
 * - SIGHUP is handled here (fp-56t) by an unconditional GLib main-loop source:
 *   it re-reads the whole config, retains the last-valid one if the candidate
 *   is invalid, reconfigures the relay pool, reconciles provisioner
 *   authorization under decision D2, and reloads policy eagerly instead of
 *   waiting for the next policy lookup. Audit log reopen is triggered from the
 *   same source.
 */

#include "secret_input.h"
#include <sodium.h>
#include "signet/signet_config.h"
#include "memory_hardening.h"
#include "signet/config_reload.h"
#include "signet/audit_logger.h"
#include "replay_cache_private.h"
#include "signet/key_store.h"
#include "signet/policy_store.h"
#include "signet/policy_engine.h"
#include "relay_pool_private.h"
#include "nip46_server_private.h"
#ifdef SIGNET_ENABLE_FIPS
#include "key_store_private.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <nostr-keys.h>
#include <nostr/nip19/nip19.h>
#include <nostr/nip46/nip46_fips.h>
#endif
#include "signet/mgmt_protocol.h"
#include "signet/cascadia.h"
#include "signet/health_server.h"
#include "signet/bootstrap_server.h"
#include "signet/nostr_auth.h"
#include "signet/revocation.h"
#include "signet/store.h"
#include "signet/store_leases.h"
#include "signet/capability.h"
#include "signet/dbus_unix.h"
#include "signet/dbus_tcp.h"
#include "signet/nip5l_transport.h"
#include "signet/ssh_agent.h"
#ifdef SIGNET_ENABLE_PASSKEYS
#include "signet/fido.h"
#include "signet/fido_ctaphid.h"
#endif
#include <nip11.h>
#include <nostr-event.h>
#include <nostr/nip17/nip17.h>

/* NIP-59/NIP-17 gift-wraps may backdate the outer event by up to ~2 days.
 * Subscribe back far enough to catch legitimate fresh commands without forcing
 * signetctl to override normal wrap timestamps. */
#define SIGNET_MGMT_GIFT_WRAP_WINDOW_SEC ((int64_t)((2 * 24 * 3600) + 3600))

/* Subscribe the relay pool to the event kinds signetd must receive: NIP-46
 * signing requests (24133), Cascadia ContextVM management intents (25910), and
 * NIP-59 gift-wraps (1059) that carry them.
 * Scoped to the bunker pubkey (#p) when available to reduce relay bandwidth.
 * Used for the initial subscription and every resubscribe so they can never
 * drift (previously the resubscribe paths dropped 25910/1059, which broke
 * ContextVM management after a relay CLOSED/reconnect). */
static int64_t signetd_mgmt_since_floor(void) {
  int64_t now = (int64_t)time(NULL);
  int64_t since = now - SIGNET_MGMT_GIFT_WRAP_WINDOW_SEC;
  return since > 0 ? since : 0;
}

static int signetd_subscribe_mgmt_kinds(SignetRelayPool *relays,
                                        const char *bunker_pk,
                                        int64_t since) {
  int kinds[3];
  size_t n = 0;
  kinds[n++] = 24133;            /* NIP-46 signing requests */
  kinds[n++] = CAS_INTENT;       /* 25910 Cascadia ContextVM management */
  kinds[n++] = NIP59_GIFT_WRAP;  /* 1059 carrying canonical management intents */
  return signet_relay_pool_subscribe_scoped(relays, kinds, n, bunker_pk, since);
}

#include <errno.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Process hardening */
#ifdef SIGNET_ENABLE_TEST_HOOKS
#include <sys/types.h>
#include <unistd.h>
#endif
#if defined(__linux__)
#include <sys/prctl.h>
#endif

#include <glib.h>
#include <glib-unix.h>
#include <json-glib/json-glib.h>

#define SIGNET_VERSION "0.11.0"
#define SIGNET_NIP46_KIND_CIPHERTEXT 24133

static volatile sig_atomic_t g_shutdown_requested = 0;

#ifndef SIGNET_ENABLE_TEST_HOOKS
/* Resolve a local-transport peer UID (SO_PEERCRED / getpeereid) to an agent_id
 * using the [uid_map] config section. Returns a newly-allocated agent_id
 * (caller frees) or NULL when the UID is not mapped, in which case the
 * transport rejects the caller. */
static char *signetd_uid_resolver(uid_t uid, void *user_data) {
  const SignetConfig *cfg = (const SignetConfig *)user_data;
  if (!cfg) return NULL;
  for (size_t i = 0; i < cfg->n_uid_map; i++) {
    if (cfg->uid_map_uids[i] == (uint32_t)uid && cfg->uid_map_agents[i])
      return g_strdup(cfg->uid_map_agents[i]);
  }
  return NULL;
}
#endif
static GMainLoop *g_main_loop = NULL;

static void signet_on_term(int signo) {
  (void)signo;
  g_shutdown_requested = 1;
  /* NPA-07: Wake GMainLoop so it exits immediately instead of blocking
   * until the next timeout fires. */
  if (g_main_loop) g_main_loop_quit(g_main_loop);
}

static int64_t signet_now_unix(void) {
  return (int64_t)time(NULL);
}

static bool signet_env_truthy(const char *value) {
  return value && (strcmp(value, "1") == 0 ||
                   g_ascii_strcasecmp(value, "true") == 0 ||
                   g_ascii_strcasecmp(value, "yes") == 0 ||
                   g_ascii_strcasecmp(value, "on") == 0);
}

#ifdef SIGNET_ENABLE_TEST_HOOKS
typedef struct {
  uid_t uid;
  char agent_id[SIGNET_MAX_STR];
} SignetTestUidMap;

static char *signet_test_uid_resolver(uid_t uid, void *user_data) {
  SignetTestUidMap *map = (SignetTestUidMap *)user_data;
  if (!map || !map->agent_id[0] || uid != map->uid) return NULL;
  return g_strdup(map->agent_id);
}
#endif

static void signet_usage(FILE *out) {
  fprintf(out, "Usage: signetd [-c <config_path>]\n");
}

/* ---- Fleet registry adapter -------------------------------------------- */

/* Forward declaration — struct defined below. */
typedef struct {
  const SignetConfig *cfg;
  SignetRelayPool *relays;
  SignetNip46Server *nip46;
  SignetMgmtHandler *mgmt;
  SignetDenyList *deny;
  SignetKeyStore *keys;
} SignetDaemonCtx;

/* Fleet membership: a pubkey is in-fleet if it belongs to a provisioned agent.
 * Full NIP-51 fleet list sync is a future enhancement, but checking the agents
 * table is a real authorization gate — unprovisioned pubkeys are rejected. */
static bool signet_fleet_is_in_fleet(const char *pubkey_hex, void *user_data) {
  SignetDaemonCtx *ctx = (SignetDaemonCtx *)user_data;
  if (!ctx || !ctx->keys || !pubkey_hex) return false;

  /* Check if any agent has this pubkey registered. */
  char **ids = NULL;
  size_t count = 0;
  if (signet_key_store_list_agents(ctx->keys, &ids, &count) != 0)
    return false;

  bool found = false;
  for (size_t i = 0; i < count && !found; i++) {
    char pk[65];
    if (signet_key_store_get_agent_pubkey(ctx->keys, ids[i], pk, sizeof(pk))) {
      if (strcmp(pk, pubkey_hex) == 0)
        found = true;
    }
  }
  for (size_t i = 0; i < count; i++) g_free(ids[i]);
  g_free(ids);
  return found;
}

/* Check the deny list. */
static bool signet_fleet_is_denied(const char *pubkey_hex, void *user_data) {
  SignetDaemonCtx *ctx = (SignetDaemonCtx *)user_data;
  if (!ctx || !ctx->deny) return false;
  return signet_deny_list_contains(ctx->deny, pubkey_hex);
}

/* Look up an agent's pubkey from the key store. */
static char *signet_fleet_get_agent_pubkey(const char *agent_id, void *user_data) {
  SignetDaemonCtx *ctx = (SignetDaemonCtx *)user_data;
  if (!ctx || !ctx->keys || !agent_id) return NULL;

  char pubkey[65];
  if (signet_key_store_get_agent_pubkey(ctx->keys, agent_id, pubkey, sizeof(pubkey))) {
    return g_strdup(pubkey);
  }
  return NULL;
}



static void signet_audit_daemon_event(SignetAuditLogger *audit,
                                      SignetAuditEventType type,
                                      int64_t now,
                                      const char *action,
                                      const char *version,
                                      const char *config_path) {
  if (!audit) return;

  JsonBuilder *b = json_builder_new();
  if (!b) return;

  json_builder_begin_object(b);

  json_builder_set_member_name(b, "ts");
  json_builder_add_int_value(b, (gint64)now);

  json_builder_set_member_name(b, "component");
  json_builder_add_string_value(b, "signetd");

  json_builder_set_member_name(b, "action");
  json_builder_add_string_value(b, action ? action : "");

  json_builder_set_member_name(b, "version");
  json_builder_add_string_value(b, version ? version : "");

  if (config_path) {
    json_builder_set_member_name(b, "config_path");
    json_builder_add_string_value(b, config_path);
  }

  json_builder_end_object(b);

  JsonGenerator *g = json_generator_new();
  if (!g) {
    g_object_unref(b);
    return;
  }

  JsonNode *root = json_builder_get_root(b);
  json_generator_set_root(g, root);
  json_generator_set_pretty(g, FALSE);
  char *json = json_generator_to_data(g, NULL);

  json_node_free(root);
  g_object_unref(g);
  g_object_unref(b);

  if (!json) return;

  (void)signet_audit_log_json(audit, type, json);
  g_free(json);
}

/* NPA-08: Fetch NIP-11 relay information documents at startup.
 * Converts ws(s):// URLs to http(s):// and fetches the NIP-11 JSON
 * document for each configured relay. Logs capabilities and warns
 * about auth requirements or restrictive limits. */
static void signet_discover_relays(const char *const *relay_urls, size_t n_relays,
                                   bool have_auth_key) {
  for (size_t i = 0; i < n_relays; i++) {
    const char *url = relay_urls[i];
    if (!url) continue;

    /* Convert ws(s):// to http(s):// for the NIP-11 HTTP fetch. */
    char http_url[512];
    if (g_str_has_prefix(url, "wss://")) {
      snprintf(http_url, sizeof(http_url), "https://%s", url + 6);
    } else if (g_str_has_prefix(url, "ws://")) {
      snprintf(http_url, sizeof(http_url), "http://%s", url + 5);
    } else {
      snprintf(http_url, sizeof(http_url), "%s", url);
    }

    RelayInformationDocument *info = nostr_nip11_fetch_info(http_url);
    if (!info) {
      g_message("[signetd] NIP-11: %s — no information document available", url);
      continue;
    }

    /* Log relay identity and capabilities. */
    GString *nips_str = g_string_new(NULL);
    for (int n = 0; n < info->supported_nips_count; n++) {
      if (n > 0) g_string_append(nips_str, ",");
      g_string_append_printf(nips_str, "%d", info->supported_nips[n]);
    }
    g_message("[signetd] NIP-11: %s — name=\"%s\" software=%s/%s NIPs=[%s]",
              url,
              info->name ? info->name : "",
              info->software ? info->software : "?",
              info->version ? info->version : "?",
              nips_str->str);
    g_string_free(nips_str, TRUE);

    /* Warn about relay limitations. */
    if (info->limitation) {
      if (info->limitation->auth_required) {
        if (!have_auth_key) {
          g_warning("[signetd] NIP-11: %s requires AUTH but no auth key configured", url);
        } else {
          g_message("[signetd] NIP-11: %s requires AUTH (key configured)", url);
        }
      }
      if (info->limitation->payment_required) {
        g_warning("[signetd] NIP-11: %s requires payment", url);
      }
      if (info->limitation->max_message_length > 0) {
        g_message("[signetd] NIP-11: %s max_message_length=%d",
                  url, info->limitation->max_message_length);
      }
      if (info->limitation->max_event_tags > 0 && info->limitation->max_event_tags < 10) {
        g_warning("[signetd] NIP-11: %s max_event_tags=%d (may be restrictive)",
                  url, info->limitation->max_event_tags);
      }
    }

    nostr_nip11_free_info(info);
  }
}

/* NPA-07: Health timer context and callback at file scope (ISO C11). */
typedef struct {
  SignetHealthServer *health;
  SignetRelayPool *relays;
  SignetKeyStore *keys;
  SignetPolicyStore *store;
  const SignetConfig *cfg;
  int64_t started_at;
  int64_t last_reconnect_attempt;
  int64_t fleet_sync_last_ts;
  SignetStore *lease_store;
  gint64 next_lease_prune_us;
} HealthTimerCtx;

static gboolean signetd_health_tick(gpointer data) {
  HealthTimerCtx *ctx = (HealthTimerCtx *)data;
  if (g_shutdown_requested) return G_SOURCE_REMOVE;

  /* Use monotonic time for scheduling and wall time for persisted expirations. */
  gint64 monotonic_now = g_get_monotonic_time();
  if (ctx->lease_store && monotonic_now >= ctx->next_lease_prune_us) {
    ctx->next_lease_prune_us = monotonic_now + 3600 * G_TIME_SPAN_SECOND;
    int pruned = signet_store_cleanup_expired_leases(ctx->lease_store,
                                                    signet_now_unix() - 24 * 3600);
    if (pruned > 0)
      g_message("[signetd] pruned %d expired leases", pruned);
    else if (pruned < 0)
      g_warning("[signetd] expired lease pruning failed");
  }

  if (!ctx->health) return G_SOURCE_CONTINUE;

  SignetHealthSnapshot snap;
  memset(&snap, 0, sizeof(snap));
  snap.relay_connected = signet_relay_pool_is_connected(ctx->relays);

  /* NPA-06: CLOSED subscription detection. */
  if (snap.relay_connected && signet_relay_pool_check_sub_closed(ctx->relays)) {
    /* The pool reissues it: after AUTH, after backoff, or on reconnect. */
    g_warning("[signetd] subscription CLOSED by relay \u2014 not ready until reissued");
  }

  /* fp-rym6: reconnecting and re-subscribing are libnostr's.
   *
   * This used to bounce the pool -- stop() then start() -- because before
   * fp-ieg8 that bounce, and specifically the subscribe that followed it, was
   * the only thing that ever dialled a relay again. Both halves now belong to
   * libnostr, and between them they cover every relay the bounce did:
   *
   *   * a relay that connected and then dropped keeps its own message_loop.
   *     The loop does NOT exit on a drop -- it backs off on the same
   *     1s->5min jittered curve, reconnects in place, and re-fires that
   *     relay's live subscriptions itself. It exits only when the relay's
   *     context is cancelled or auto-reconnect is off, i.e. when the relay is
   *     deliberately finished, and stop()/start() would not have revived
   *     those either.
   *   * a relay with no live loop -- never connected, or the loop exited --
   *     is claimed by the pool's redial worker on the same curve, and the
   *     pool worker's reconcile pass fires the shared filter set on it as it
   *     comes up (signet sets auto_unsub_on_eose false, which is what keeps
   *     that pass armed).
   *
   * So the bounce reconnected nothing. What it did do was take rp->mu and,
   * holding it, join the pool worker and drop every subscription -- once every
   * 30s for as long as any relay was unreachable. Publishes did not fail
   * during that window (they take the same mutex, so they queue behind it),
   * they stalled; and the ordering is the deadlock fp-e08y already documents
   * on the reconfigure path, where the fix was to stop the pool WITHOUT
   * rp->mu: the worker being joined can itself be blocked on rp->mu inside
   * signet_pool_event_middleware, which it reaches whenever it drains an
   * event -- including events buffered before the disconnect this branch is
   * reacting to. signet_relay_pool_stop() still holds rp->mu across the join
   * (fp-d6a0); this path, the most frequent way to reach it, no longer calls
   * it at all.
   *
   * start() stays, and is not redundant: signet_relay_pool_set_relays()
   * publishes the replacement pool as not-started and lets the reconfigure
   * worker or this tick claim the transition, whichever gets there first, and
   * the pool worker must be running for the reconcile pass to subscribe on
   * relays as they come back. It is idempotent and dials nothing.
   *
   * nostrc-c8rjw: the re-subscribe that used to follow is gone. It added one
   * more REQ per outage, and hid that the reconnect refire itself resumed from
   * an event-derived `since`; the pool's recovery window now gives every
   * refire the same floor, on every relay, whether or not this tick ran. */
  if (!snap.relay_connected) {
    int64_t now_ts = signet_now_unix();
    if (now_ts - ctx->last_reconnect_attempt >= 30) {
      ctx->last_reconnect_attempt = now_ts;
      g_message("[signetd] relay disconnected — libnostr is redialling");
      (void)signet_relay_pool_start(ctx->relays);
      snap.relay_connected = signet_relay_pool_is_connected(ctx->relays);
    }
  }

  snap.db_open = signet_key_store_is_open(ctx->keys);
  snap.agents_active = signet_key_store_cache_count(ctx->keys);
  snap.cache_entries = signet_key_store_cache_count(ctx->keys);
  snap.relay_count = snap.relay_connected ? (uint32_t)ctx->cfg->n_relays : 0;
  snap.policy_store_loaded = (ctx->store != NULL);
  snap.key_store_available = (ctx->keys != NULL);
  snap.fleet_synced = snap.relay_connected &&
                      signet_relay_pool_is_subscribed(ctx->relays);
  if (snap.fleet_synced)
    ctx->fleet_sync_last_ts = signet_now_unix();
  snap.fleet_sync_last_ts = ctx->fleet_sync_last_ts;

  SignetReplyAckStats reply_acks = {0};
  signet_relay_pool_get_reply_ack_stats(ctx->relays, &reply_acks);
  snap.nip46_reply_undelivered = signet_relay_pool_get_nip46_undelivered(ctx->relays);
  snap.nip46_reply_ack_accept = reply_acks.accepted;
  snap.nip46_reply_ack_reject = reply_acks.rejected;
  snap.nip46_reply_ack_timeout = reply_acks.timed_out;
  snap.nip46_reply_ack_transport_aborted = reply_acks.transport_aborted;
  snap.relay_queue_overflows = signet_relay_pool_get_queue_overflows(ctx->relays);

  snap.sign_total = (uint64_t)g_atomic_int_get(&g_signet_metrics.sign_total);
  snap.auth_total_ok = (uint64_t)g_atomic_int_get(&g_signet_metrics.auth_ok);
  snap.auth_total_denied = (uint64_t)g_atomic_int_get(&g_signet_metrics.auth_denied);
  snap.auth_total_error = (uint64_t)g_atomic_int_get(&g_signet_metrics.auth_error);
  snap.bootstrap_total = (uint64_t)g_atomic_int_get(&g_signet_metrics.bootstrap_total);
  snap.revoke_total = (uint64_t)g_atomic_int_get(&g_signet_metrics.revoke_total);
  snap.active_sessions = (uint32_t)g_atomic_int_get(&g_signet_metrics.active_sessions);
  snap.active_leases = (uint32_t)g_atomic_int_get(&g_signet_metrics.active_leases);
  snap.nip5l_connections_denied =
      (uint64_t)g_atomic_int_get(&g_signet_metrics.nip5l_connections_denied);
  snap.ssh_agent_connections_denied =
      (uint64_t)g_atomic_int_get(&g_signet_metrics.ssh_agent_connections_denied);
  snap.provisioner_writeback_failures =
      (uint64_t)g_atomic_int_get(&g_signet_metrics.provisioner_writeback_failures);
  snap.provisioner_writeback_failed =
      g_atomic_int_get(&g_signet_metrics.provisioner_writeback_failed) != 0;

  int64_t now = signet_now_unix();
  snap.uptime_sec = (now >= ctx->started_at) ? (uint64_t)(now - ctx->started_at) : 0;

  signet_health_server_set_snapshot(ctx->health, &snap);
  return G_SOURCE_CONTINUE;
}

/* ---- SIGHUP reload (fp-56t) --------------------------------------------- */

typedef struct {
  SignetReloadCtx reload;
  SignetAuditLogger *audit;
  const char *config_path;
} SignetSighupCtx;

/* Re-establish the management subscription on the new relay connections.
 * signet_relay_pool_set_relays() already replays the cached subscription
 * intent; this additionally re-arms the accept delay so buffered history from
 * the new relays cannot be mistaken for fresh commands. */
static void signetd_on_relays_changed(void *user_data) {
  SignetSighupCtx *ctx = (SignetSighupCtx *)user_data;
  if (!ctx || !ctx->reload.relays) return;

  SignetRelayPool *relays = (SignetRelayPool *)ctx->reload.relays;
  const SignetConfig *cfg = ctx->reload.live;


  const char *bunker_pk = (cfg && cfg->remote_signer_pubkey_hex[0])
                            ? cfg->remote_signer_pubkey_hex : NULL;
  if (signetd_subscribe_mgmt_kinds(relays, bunker_pk,
                                   signetd_mgmt_since_floor()) != 0) {
    g_warning("[signetd] reload: failed to resubscribe after relay change");
  } else {
    g_message("[signetd] reload: resubscribed to management kinds on the new "
              "relay set");
  }
}

/* Unconditional main-loop SIGHUP source. Unlike the policy store's lazy flag
 * — which only takes effect on the next policy lookup, i.e. never on an idle
 * daemon — this runs the moment the signal is delivered. */
static gboolean signetd_on_sighup(gpointer data) {
  SignetSighupCtx *ctx = (SignetSighupCtx *)data;
  if (!ctx) return G_SOURCE_CONTINUE;

  g_message("[signetd] SIGHUP received — reloading configuration");

  /* Log rotation stays wired to the same signal. */
  signet_audit_logger_request_reopen();

  SignetReloadReport report;
  memset(&report, 0, sizeof(report));
  if (signet_config_reload_apply(&ctx->reload, signet_now_unix(), &report) != 0) {
    g_warning("[signetd] SIGHUP reload rejected: %s (still running on the "
              "last-valid configuration)", report.error);
  }

  signet_audit_daemon_event(ctx->audit,
                            report.applied ? SIGNET_AUDIT_EVENT_MGMT_APPLIED
                                           : SIGNET_AUDIT_EVENT_ERROR,
                            signet_now_unix(),
                            report.applied ? "config_reload"
                                           : "config_reload_rejected",
                            SIGNET_VERSION, ctx->config_path);

  return G_SOURCE_CONTINUE;
}

#ifdef SIGNET_ENABLE_FIPS
typedef struct {
  SignetNip46Server *server;
  char signer_pubkey[65];
  char signer_secret[65];
} SignetFipsIngress;

static NostrNip46FipsAdmission signet_fips_ingress(const char *json, size_t len,
    const char *peer, NostrNip46ReplySink *sink, void *data) {
  const SignetFipsIngress *in = data;
  switch (signet_nip46_server_ingest_event(in->server, in->signer_pubkey,
      in->signer_secret, json, len, peer, sink, signet_now_unix())) {
    case SIGNET_NIP46_PAIRED: return NOSTR_NIP46_FIPS_ADMITTED_PAIRED;
    case SIGNET_NIP46_REPLY_ONLY: return NOSTR_NIP46_FIPS_ADMITTED_REPLY_ONLY;
    case SIGNET_NIP46_REJECTED: return NOSTR_NIP46_FIPS_NOT_FOR_US;
  }
  return NOSTR_NIP46_FIPS_NOT_FOR_US;
}

static void signet_fips_log(void *data, fips_log_level level,
                             const char *module, const char *message) {
  (void)data;
  (void)message; /* Library text may contain raw configuration diagnostics. */
  g_message("[signetd] FIPS %s in %s", level == FIPS_LOG_ERROR ? "error" : "warning",
            module ? module : "node");
}

static int signet_fips_load_yaml(fips_node_config *config, const char *path) {
  const size_t limit = 256 * 1024;
  int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return errno;
  struct stat st;
  int rc = EINVAL;
  size_t len = 0;
  g_autofree char *buf = g_malloc(limit + 1);
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      (uint64_t)st.st_size > limit) goto done;
  while (len <= limit) {
    ssize_t n = read(fd, buf + len, limit + 1 - len);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) goto done;
    if (n == 0) break;
    len += (size_t)n;
  }
  if (len && len <= limit && !memchr(buf, 0, len))
    rc = fips_node_config_set_yaml(config, buf, len);
done:
  sodium_memzero(buf, len);
  close(fd);
  return rc;
}

static int signet_fips_load_key(fips_node_config *config, const char *signer_pubkey) {
  char *key = NULL;
  if (signet_secret_input_file(g_getenv("SIGNET_FIPS_NSEC_FILE"), &key) != 0)
    return EINVAL;
  unsigned char bytes[32] = {0};
  char hex[65] = {0};
  int rc = EINVAL;
  if ((g_ascii_strncasecmp(key, "nsec1", 5) == 0 &&
       nostr_nip19_decode_nsec(key, bytes) == 0) ||
      (strlen(key) == 64 &&
       sodium_hex2bin(bytes, sizeof(bytes), key, 64, NULL, NULL, NULL) == 0)) {
    sodium_bin2hex(hex, sizeof(hex), bytes, sizeof(bytes));
    char *pubkey = nostr_key_get_public(hex);
    if (pubkey && g_ascii_strcasecmp(pubkey, signer_pubkey) != 0)
      rc = fips_node_config_set_secret_key(config, bytes);
    free(pubkey);
  }
  sodium_memzero(hex, sizeof(hex));
  sodium_memzero(bytes, sizeof(bytes));
  sodium_free(key);
  return rc;
}

static int signet_fips_start(const SignetConfig *cfg, SignetFipsIngress *in,
    SignetKeyStore *keys, fips_node **node, NostrNip46FipsListener **listener) {
  if (fips_node_abi_version() < 6 || !in->server ||
      !cfg->remote_signer_pubkey_hex[0] || !cfg->remote_signer_secret_key_hex[0]) {
    g_printerr("signetd: FIPS requires node ABI >= 6 and a bunker identity\n");
    return -1;
  }
  fips_node_config *profile = NULL;
  int rc = fips_node_config_new(&profile);
  const char *stage = "allocate node config";
  if (!rc) {
    stage = "read node YAML";
    rc = signet_fips_load_yaml(profile, cfg->fips_node_yaml);
  }
  if (!rc) {
    stage = "read protected SIGNET_FIPS_NSEC_FILE (must be a separate usable mesh key)";
    rc = signet_fips_load_key(profile, cfg->remote_signer_pubkey_hex);
  }
  if (!rc && cfg->fips_state_dir[0]) {
    stage = "set node state directory";
    rc = fips_node_config_set_state_dir(profile, cfg->fips_state_dir);
  }
  if (!rc) {
    stage = "configure node diagnostics";
    rc = fips_node_config_set_log(profile, signet_fips_log, NULL, FIPS_LOG_WARN);
  }
  if (!rc) {
    stage = "create node (check YAML)";
    rc = fips_node_create(profile, node, NULL, 0);
  }
  fips_node_config_free(profile);
  if (!rc) {
    stage = "start node";
    rc = fips_node_start(*node);
  }
  fips_node_status status = {0};
  if (!rc) {
    stage = "read node identity";
    rc = fips_node_status_get(*node, &status);
    if (!rc && !status.npub[0]) rc = EINVAL;
  }
  if (!rc) {
    stage = "start listener";
    memcpy(in->signer_pubkey, cfg->remote_signer_pubkey_hex, sizeof(in->signer_pubkey));
    memcpy(in->signer_secret, cfg->remote_signer_secret_key_hex, sizeof(in->signer_secret));
    rc = nostr_nip46_fips_listener_start(*node, (uint16_t)cfg->fips_port,
                                       signet_fips_ingress, in, listener);
  }
  if (rc) {
    g_printerr("signetd: FIPS startup failed: %s (error %d)\n", stage, rc);
    return -1;
  }
  signet_key_store_set_fips_endpoint(keys, status.npub, (uint16_t)cfg->fips_port);
  g_message("[signetd] FIPS listener started (node %.8s, mesh port %d); reachability not checked",
            status.npub, cfg->fips_port);
  return 0;
}
#endif

static void signet_on_relay_event(const SignetRelayEventView *ev, void *user_data) {
  SignetDaemonCtx *ctx = (SignetDaemonCtx *)user_data;
  if (!ctx || !ctx->cfg || !ctx->nip46 || !ev) return;

  if (ev->kind == SIGNET_NIP46_KIND_CIPHERTEXT) {
    (void)signet_nip46_server_handle_event(ctx->nip46,
                                          ctx->cfg->remote_signer_pubkey_hex,
                                          ctx->cfg->remote_signer_secret_key_hex,
                                          ev->pubkey_hex ? ev->pubkey_hex : "",
                                          ev->content ? ev->content : "",
                                          ev->created_at,
                                          ev->event_id_hex ? ev->event_id_hex : "",
                                          signet_now_unix());
    return;
  }

  /* Admission uses the source relay's current EOSE boundary. History is
   * audited and dropped; gift wraps compare the authenticated rumor time. */
  if ((ev->kind == CAS_INTENT || ev->kind == NIP59_GIFT_WRAP) && ctx->mgmt)
    (void)signet_mgmt_handler_handle_relay_event(ctx->mgmt, ev, signet_now_unix());

}

int main(int argc, char **argv) {
  const char *config_path = NULL;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "-c") == 0 && (i + 1) < argc) {
      config_path = argv[++i];
    } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      signet_usage(stdout);
      return 0;
    } else {
      signet_usage(stderr);
      return 2;
    }
  }

  /* ---- Process hardening (before any secrets are loaded) ---- */

  /* Prevent core dumps and /proc/self/mem reads that could leak key material. */
#if defined(__linux__)
  if (prctl(PR_SET_DUMPABLE, 0) != 0) {
    fprintf(stderr, "signetd: warning: prctl(PR_SET_DUMPABLE, 0) failed: %s\n",
            strerror(errno));
  }
#endif

  signet_memory_apply_allocator_policy();
  /* Resolve the startup-only policy before config loading can read secrets.
   * Keep this ahead of durable boot admission and every transport listener. */
  {
    char message[512];
    int rc = signet_memory_harden(g_getenv("SIGNET_MLOCK_MODE"), NULL,
                                  message, sizeof(message));
    if (rc < 0) {
      fprintf(stderr, "signetd: %s\n", message);
      return 1;
    }
    if (rc > 0)
      fprintf(stderr, "signetd: warning: %s\n"
              "  Guarded sodium allocations still attempt per-allocation locking; "
              "this is not a guarantee against swap.\n", message);
    else
      g_message("[signetd] %s", message);
  }

  /* ---- Signal handling ---- */

  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = signet_on_term;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  (void)sigaction(SIGINT, &sa, NULL);
  (void)sigaction(SIGTERM, &sa, NULL);

  int exit_code = 1;

  SignetConfig cfg;
  if (signet_config_load(config_path, &cfg) != 0) {
    fprintf(stderr, "signetd: failed to load config\n");
    return 1;
  }

#ifndef SIGNET_ENABLE_FIPS
  if (cfg.fips_enabled) {
    g_printerr("signetd: [fips] enabled but FIPS support was not built\n");
    signet_config_clear(&cfg);
    return 1;
  }
#endif

#ifdef SIGNET_ENABLE_TEST_HOOKS
  const char *test_dbus_agent_id = g_getenv("SIGNET_DBUS_TEST_AGENT_ID");
  bool test_dbus_session_bus = signet_env_truthy(g_getenv("SIGNET_DBUS_SESSION_BUS"));
  bool test_dbus_provision_agent = signet_env_truthy(g_getenv("SIGNET_DBUS_TEST_PROVISION_AGENT"));
  bool test_dbus_grant_passkeys = signet_env_truthy(g_getenv("SIGNET_DBUS_TEST_GRANT_PASSKEYS"));
  bool test_dbus_skip_relay = signet_env_truthy(g_getenv("SIGNET_DBUS_TEST_SKIP_RELAY"));
  SignetTestUidMap test_uid_map;
  memset(&test_uid_map, 0, sizeof(test_uid_map));
  if (test_dbus_agent_id && test_dbus_agent_id[0]) {
    test_uid_map.uid = geteuid();
    g_strlcpy(test_uid_map.agent_id, test_dbus_agent_id, sizeof(test_uid_map.agent_id));
  }
#endif

  /* Validate required configuration before proceeding. */
  {
    char err_buf[256];
    if (signet_config_validate(&cfg, err_buf, sizeof(err_buf)) != 0) {
      fprintf(stderr, "signetd: configuration error: %s\n", err_buf);
      signet_config_clear(&cfg);
      return 1;
    }
  }

  char *db_key = NULL;
  int key_rc = signet_secret_input_resolve("SIGNET_DB_KEY", "SIGNET_DB_KEY_FILE", &db_key);
  bool require_encrypted = signet_env_truthy(g_getenv("SIGNET_REQUIRE_ENCRYPTED_DB"));
  if (key_rc < 0 || (require_encrypted &&
      (!db_key || !db_key[0] || !cfg.db_path[0]))) {
    fprintf(stderr, "signetd: required database key or path unavailable\n");
    sodium_free(db_key);
    signet_config_clear(&cfg);
    return 1;
  }

  /* A finite durable TTL requires a timestamp window. Detect the same
   * persistent-store selection as signet_key_store_new, before any writes. */
  if (db_key && db_key[0] && cfg.db_path[0] && !cfg.replay_skew_seconds) {
    fprintf(stderr, "signetd: configuration error: [replay] skew_seconds must be "
                    "in 1..%d with a persistent store\n", SIGNET_REPLAY_MAX_SKEW_SECONDS);
    sodium_free(db_key);
    signet_config_clear(&cfg);
    return 1;
  }

  /* 1) Audit logger */
  SignetAuditLoggerConfig audit_cfg = {
    .path = cfg.audit_path,
    .to_stdout = cfg.audit_stdout,
    .flush_each_write = true,
  };
  SignetAuditLogger *audit = signet_audit_logger_new(&audit_cfg);
  if (!audit) {
    fprintf(stderr, "signetd: configured audit logger unavailable\n");
    sodium_free(db_key);
    signet_config_clear(&cfg);
    return 1;
  }
  signet_audit_daemon_event(audit, SIGNET_AUDIT_EVENT_STARTUP, signet_now_unix(),
                            "startup", SIGNET_VERSION, config_path);

  /* 2) Replay cache */
  SignetReplayCacheConfig replay_cfg = {
    .max_entries = cfg.replay_max_entries,
    .ttl_seconds = cfg.replay_ttl_seconds,
    .skew_seconds = cfg.replay_skew_seconds,
    .max_entries_per_scope = 512,
    .refuse_when_full = true,
  };
  SignetReplayCache *replay = signet_replay_cache_new(&replay_cfg);
  if (!replay) {
    sodium_free(db_key);
    signet_audit_logger_free(audit);
    signet_config_clear(&cfg);
    return 1;
  }

  /* SG-02 (security review 2026-11-29): separate hard-capped budget for
   * NIP-46 senders with no active binding, so junk envelopes cannot exhaust
   * the bound-client replay cache (availability, not a replay bypass). */
  size_t unpaired_max = cfg.replay_max_entries / 8;
  if (unpaired_max < 1024) unpaired_max = 1024;
  SignetReplayCacheConfig replay_unpaired_cfg = {
    .max_entries = unpaired_max,
    .ttl_seconds = cfg.replay_ttl_seconds,
    .skew_seconds = cfg.replay_skew_seconds,
    .max_entries_per_scope = 64,
    .refuse_when_full = true,
  };
  SignetReplayCache *replay_unpaired = signet_replay_cache_new(&replay_unpaired_cfg);
  if (!replay_unpaired) {
    signet_replay_cache_free(replay);
    sodium_free(db_key);
    signet_audit_logger_free(audit);
    signet_config_clear(&cfg);
    return 1;
  }

  /* 3) Key store (SQLCipher + mlock'd hot cache) */
  SignetKeyStoreConfig ks_cfg = {
    .db_path = cfg.db_path,
    .master_key = db_key ? db_key : "",
  };
  SignetKeyStore *keys = signet_key_store_new(audit, &ks_cfg);
  sodium_free(db_key);
  db_key = NULL;
  if (!keys || (require_encrypted && !signet_key_store_get_store(keys))) {
    fprintf(stderr, "signetd: persistent encrypted key store unavailable\n");
    signet_key_store_free(keys);
    signet_replay_cache_free(replay);
    signet_replay_cache_free(replay_unpaired);
    signet_audit_logger_free(audit);
    signet_config_clear(&cfg);
    return 1;
  }
#ifdef SIGNET_ENABLE_TEST_HOOKS
  if (keys && test_uid_map.agent_id[0] && test_dbus_provision_agent) {
    char existing_pubkey[65];
    if (!signet_key_store_get_agent_pubkey(keys, test_uid_map.agent_id,
                                           existing_pubkey, sizeof(existing_pubkey))) {
      char agent_pubkey[65];
      char *bunker_uri = NULL;
      int prc = signet_key_store_provision_agent(
          keys, test_uid_map.agent_id,
          cfg.remote_signer_pubkey_hex,
          (const char *const *)cfg.relays, cfg.n_relays,
          agent_pubkey, sizeof(agent_pubkey), &bunker_uri);
      if (prc == 0) {
        g_message("[signetd] test D-Bus provisioned agent_id=%s pubkey=%s",
                  test_uid_map.agent_id, agent_pubkey);
      } else {
        g_warning("[signetd] test D-Bus failed to provision agent_id=%s",
                  test_uid_map.agent_id);
      }
      g_free(bunker_uri);
    }
  }
#endif
  SignetStore *base_store = signet_key_store_get_store(keys);
  signet_replay_cache_attach(replay, base_store, SIGNET_REPLAY_NIP46_BOUND);
  signet_replay_cache_attach(replay_unpaired, base_store, SIGNET_REPLAY_NIP46_UNPAIRED);

  /* Bootstrap seed for a database that has never carried provisioner policy.
   * From the first seed onward the persisted set is the source of truth for
   * authorization decisions; reloads reconcile config against it under D2. */
  if (base_store && cfg.n_provisioner_pubkeys > 0) {
    int seed_rc = signet_store_seed_provisioners(
        base_store, (const char *const *)cfg.provisioner_pubkeys,
        cfg.n_provisioner_pubkeys, signet_now_unix());
    if (seed_rc < 0) {
      g_critical("[signetd] failed to seed persisted provisioner policy");
      signet_config_clear(&cfg);
      return 1;
    }
    if (seed_rc == 0)
      g_message("[signetd] seeded persisted provisioner policy from legacy configuration");
  }

  /* Backfill agents.pubkey for rows created before the v3.1 pubkey column.
   * Until backfilled, those rows are invisible to pubkey-collision checks
   * (agent/adopt-existing could silently bind an already-custodied key to a
   * second agent_id). Idempotent; rows whose secret cannot be decrypted are
   * skipped and surfaced by `signetctl list-agents --verify`. */
  if (keys && base_store) {
    size_t bf_updated = 0, bf_failed = 0;
    if (signet_key_store_backfill_pubkeys(keys, &bf_updated, &bf_failed) == 0) {
      if (bf_updated > 0 || bf_failed > 0) {
        g_message("[signetd] pubkey backfill: %zu row(s) updated, %zu failed",
                  bf_updated, bf_failed);
      }
    } else {
      g_warning("[signetd] pubkey backfill pass failed");
    }
  }

bool passkeys_start_failed = false;
#ifdef SIGNET_ENABLE_PASSKEYS
  SignetFidoService *fido = NULL;
  SignetFidoCtapHid *ctaphid = NULL;
  {
    uint8_t ctaphid_aaguid[SIGNET_FIDO_AAGUID_LEN];
    uint8_t aaguid[SIGNET_FIDO_AAGUID_LEN];
    if (signet_fido_parse_aaguid(cfg.passkeys_aaguid, aaguid) != 0) {
      (void)signet_fido_parse_aaguid(SIGNET_FIDO_DEFAULT_AAGUID, aaguid);
      g_warning("[signetd] invalid passkeys AAGUID in config; using default %s",
                SIGNET_FIDO_DEFAULT_AAGUID);
    }
    SignetFidoServiceConfig fido_cfg = {
      .enabled = cfg.passkeys_enabled,
      .store = base_store,
      .audit = audit,
      .fleet_psk = cfg.passkeys_sync_psk_set ? cfg.passkeys_sync_psk : NULL,
      .fleet_psk_len = cfg.passkeys_sync_psk_set ? sizeof(cfg.passkeys_sync_psk) : 0,
      .backend = cfg.passkeys_backend,
      .attestation = cfg.passkeys_attestation,
      .allow_headless_uv = cfg.passkeys_allow_headless_uv,
    };
    memcpy(fido_cfg.aaguid, aaguid, sizeof(aaguid));
    memcpy(ctaphid_aaguid, aaguid, sizeof(ctaphid_aaguid));
    fido = signet_fido_service_new(&fido_cfg);
    if (cfg.passkeys_enabled && (!fido || !base_store)) {
      g_printerr("signetd: configured passkey service unavailable\n");
      passkeys_start_failed = true;
    }
    if (cfg.passkeys_enabled && !passkeys_start_failed) {
      g_message("[signetd] passkeys enabled backend=%s attestation=%s headless_uv=%s virtual_ctap=%s",
                cfg.passkeys_backend, cfg.passkeys_attestation,
                cfg.passkeys_allow_headless_uv ? "true" : "false",
                cfg.passkeys_virtual_ctap ? "true" : "false");
    }
    if (cfg.passkeys_virtual_ctap && !passkeys_start_failed) {
      SignetFidoCtapHidConfig hid_cfg = {
        .enabled = true,
        .fido = fido,
        .agent_id = cfg.identity,
        .aaguid = ctaphid_aaguid,
      };
      ctaphid = signet_fido_ctaphid_new(&hid_cfg);
      if (!ctaphid || signet_fido_ctaphid_start(ctaphid) != 0) {
        g_printerr("signetd: virtual CTAP-HID requested but not started\n");
        passkeys_start_failed = true;
      }
    }
  }
#else
  struct SignetFidoService *fido = NULL;
  if (cfg.passkeys_enabled || cfg.passkeys_virtual_ctap) {
    g_printerr("signetd: configured passkeys/CTAP unavailable: build lacks SIGNET_ENABLE_PASSKEYS\n");
    passkeys_start_failed = true;
  }
#endif
  if (passkeys_start_failed) {
#ifdef SIGNET_ENABLE_PASSKEYS
    signet_fido_ctaphid_free(ctaphid);
    signet_fido_service_free(fido);
#endif
    signet_key_store_free(keys);
    signet_replay_cache_free(replay);
    signet_replay_cache_free(replay_unpaired);
    signet_audit_logger_free(audit);
    signet_config_clear(&cfg);
    return 1;
  }

  /* 4) Policy store (file-backed) */
  SignetPolicyStore *store = signet_policy_store_file_new(cfg.policy_file_path);

  /* 5) Policy engine */
  SignetPolicyEngineConfig pe_cfg = {
    .default_decision = (strcmp(cfg.policy_default_decision, "allow") == 0)
                            ? SIGNET_POLICY_DECISION_ALLOW
                            : SIGNET_POLICY_DECISION_DENY,
  };
  SignetPolicyEngine *policy = signet_policy_engine_new(store, audit, &pe_cfg);

  /* 5b) Capability-based policy registry for transport-level access control.
   * Transports (D-Bus, NIP-5L, SSH) use this to enforce per-agent capabilities
   * and rate limits. A default policy is registered with core capabilities
   * and assigned via wildcard ("*") so all agents get baseline enforcement.
   * Provisioned agents can later be assigned more specific policies. */
  SignetPolicyRegistry *cap_registry =
      signet_policy_registry_new_daemon_default();
  if (!cap_registry) {
    g_critical("[signetd] failed to initialize capability registry");
    return 1;
  }
#ifdef SIGNET_ENABLE_TEST_HOOKS
  if (test_uid_map.agent_id[0] && test_dbus_grant_passkeys) {
    char *passkey_caps[] = {
      (char *)SIGNET_CAP_NOSTR_SIGN,
      (char *)SIGNET_CAP_NOSTR_ENCRYPT,
      (char *)SIGNET_CAP_SSH_SIGN,
      (char *)SIGNET_CAP_SSH_LIST_KEYS,
      (char *)SIGNET_CAP_PASSKEY_GET_INFO,
      (char *)SIGNET_CAP_PASSKEY_MAKE_CREDENTIAL,
      (char *)SIGNET_CAP_PASSKEY_GET_ASSERTION,
      (char *)SIGNET_CAP_PASSKEY_EXPORT,
      (char *)SIGNET_CAP_PASSKEY_IMPORT,
    };
    SignetAgentPolicy passkey_pol = {
      .name = (char *)"test-dbus-passkeys",
      .capabilities = passkey_caps,
      .n_capabilities = G_N_ELEMENTS(passkey_caps),
      .allowed_event_kinds = NULL,
      .n_allowed_kinds = 0,
      .disallowed_credential_types = NULL,
      .n_disallowed_types = 0,
      .rate_limit_per_hour = 1000,
    };
    if (signet_policy_registry_add(cap_registry, &passkey_pol) == 0 &&
        signet_policy_registry_assign(cap_registry, test_uid_map.agent_id,
                                      "test-dbus-passkeys") == 0) {
      g_message("[signetd] test D-Bus granted passkey capabilities to agent_id=%s",
                test_uid_map.agent_id);
    }
  }
#endif

  /* 6) Relay pool */
  SignetDaemonCtx dctx;
  memset(&dctx, 0, sizeof(dctx));
  dctx.cfg = &cfg;
  dctx.keys = keys;

  SignetRelayPoolConfig rp_cfg = {
    .relays = (const char *const *)cfg.relays,
    .n_relays = cfg.n_relays,
    .on_event = signet_on_relay_event,
    .recovery_window_s = (unsigned)SIGNET_MGMT_GIFT_WRAP_WINDOW_SEC,
    .user_data = &dctx,
    /* NIP-42: sign AUTH challenges with the bunker's own key */
    .auth_sk_hex = cfg.remote_signer_secret_key_hex[0]
                   ? cfg.remote_signer_secret_key_hex
                   : NULL,
    /* NIP-42: override relay tag URL (e.g. connect via internal address,
     * sign AUTH with public URL). Reads SIGNET_AUTH_RELAY_URL env var. */
    .auth_relay_tag_url = g_getenv("SIGNET_AUTH_RELAY_URL"),
  };
  SignetRelayPool *relays = signet_relay_pool_new(&rp_cfg);
  dctx.relays = relays;

  /* 7) NIP-46 server */
  SignetNip46ServerConfig n46_cfg = {
    .identity = cfg.identity,
    .fido = fido,
  };
  SignetNip46Server *nip46 = signet_nip46_server_new(relays, policy, keys, replay, audit, &n46_cfg);
    signet_nip46_server_set_unpaired_replay_cache(nip46, replay_unpaired);
    dctx.nip46 = nip46;

  /* 7b) Management handler */
  SignetMgmtHandlerConfig mgmt_cfg = {
    .provisioner_pubkeys = (const char *const *)cfg.provisioner_pubkeys,
    .n_provisioner_pubkeys = cfg.n_provisioner_pubkeys,
    .backend_authority_id = cfg.backend_authority_id,
    .backend_operator_pubkey = cfg.backend_operator_pubkey,
    .bunker_secret_key_hex = cfg.remote_signer_secret_key_hex,
    .bunker_pubkey_hex = cfg.remote_signer_pubkey_hex,
    .relay_urls = (const char *const *)cfg.relays,
    .n_relay_urls = cfg.n_relays,
  };
  SignetMgmtHandler *mgmt = signet_mgmt_handler_new(keys, relays, audit, store, &mgmt_cfg);
  if (!mgmt) {
    g_critical("[signetd] management/admission authority initialization failed");
    return 1;
  }
  dctx.mgmt = mgmt;

  /* Runtime grants/revocations must be mirrored back into the config file.
   * Config is the desired state (D2), so a revocation that never reaches
   * config would be undone by the next SIGHUP. */
  signet_mgmt_handler_set_config_path(mgmt, config_path);

  /* Independent MAC keys and replay sets isolate the three transports. */
  SignetChallengeStore *challenges = signet_challenge_store_new();
  SignetChallengeStore *tcp_challenges = signet_challenge_store_new();
  SignetChallengeStore *nip5l_challenges = signet_challenge_store_new();

  /* 8b) Deny list + fleet registry for auth */
  SignetDenyList *deny = base_store ? signet_deny_list_new(base_store) : NULL;
  dctx.deny = deny;

  /* Give the management handler the SAME live deny list so that
   * agent/revoke deny-lists the pubkey, burns leases, and takes
   * effect immediately via deny-list precedence. */
  signet_mgmt_handler_set_deny_list(mgmt, deny);
  signet_mgmt_handler_set_policy_registry(mgmt, cap_registry);

  /* And the NIP-46 server, so suspended (deny-listed) agents are refused on
   * pairing, binding reconnect, and per-request resolution. */
  signet_nip46_server_set_deny_list(nip46, deny);

  /* Dedicated management replay cache so each 25910 management event id
   * executes at most once per TTL — without this, redelivered/replayed
   * gift-wrapped intents re-run non-idempotent commands (rotate-key,
   * reissue-connect, provision). Deliberately NOT the NIP-46 cache: sharing
   * would couple management replay retention to signing traffic volume, and
   * high NIP-46 load could evict a management event id before its TTL.
   * The handler owns one cache per sender class, bounded by a clock window
   * on each request's authenticated created_at ([replay] skew_seconds; ids
   * live twice that), with per-sender quotas for non-provisioners and
   * refuse-not-evict, so an id seen once can never execute again. */
  if (signet_mgmt_handler_enable_replay(mgmt, cfg.replay_skew_seconds) != 0) {
    g_critical("[signetd] management replay protection could not be set up");
    return 1;
  }

  /* Build a fleet registry adapter.
   * is_in_fleet: all provisioned agents are fleet members.
   * is_denied: check the deny list.
   * get_agent_pubkey: look up from key store. */
  SignetFleetRegistry fleet_reg;
  memset(&fleet_reg, 0, sizeof(fleet_reg));
  fleet_reg.user_data = &dctx;
  fleet_reg.is_in_fleet = signet_fleet_is_in_fleet;
  fleet_reg.is_denied = signet_fleet_is_denied;
  fleet_reg.get_agent_pubkey = signet_fleet_get_agent_pubkey;

  /* 8c) Bootstrap server */
  SignetBootstrapServer *bootstrap = NULL;
  SignetDbusServer *dbus_unix = NULL;
  SignetDbusTcpServer *dbus_tcp = NULL;
  SignetNip5lServer *nip5l = NULL;
  SignetSshAgent *ssh_agent = NULL;
  SignetHealthServer *health = NULL;
#ifdef SIGNET_ENABLE_FIPS
  fips_node *fips = NULL;
  NostrNip46FipsListener *fips_listener = NULL;
  SignetFipsIngress fips_ingress = { .server = nip46 };
#endif
  if (cfg.bootstrap_port > 0) {
    char bs_listen[64];
    snprintf(bs_listen, sizeof(bs_listen), "127.0.0.1:%d", cfg.bootstrap_port);
    SignetBootstrapServerConfig bs_cfg = {
      .listen = bs_listen,
      .keys = keys,
      .store = base_store,
      .challenges = challenges,
      .audit = audit,
      .fleet = &fleet_reg,
      .bunker_pubkey_hex = cfg.remote_signer_pubkey_hex,
      .relay_urls = (const char *const *)cfg.relays,
      .n_relay_urls = cfg.n_relays,
      .require_tls = cfg.bootstrap_require_tls,
      .trusted_proxy_cidrs = (const char *const *)cfg.bootstrap_trusted_proxy_cidrs,
      .n_trusted_proxy_cidrs = cfg.n_bootstrap_trusted_proxy_cidrs,
    };
    bootstrap = signet_bootstrap_server_new(&bs_cfg);
    if (!bootstrap || signet_bootstrap_server_start(bootstrap) != 0) {
      fprintf(stderr, "signetd: failed to start bootstrap server on %s\n", bs_listen);
      goto cleanup;
    } else if (bootstrap) {
      g_message("[signetd] bootstrap server listening on %s", bs_listen);
    }
  }

  /* 8d) D-Bus Unix transport */
  if (cfg.dbus_unix_enabled) {
    SignetDbusServerConfig du_cfg = {
      .identity_policy = store,
      .keys = keys,
      .policy = cap_registry,
      .store = base_store,
      .audit = audit,
      .fido = fido,
      .deny = deny,
#ifdef SIGNET_ENABLE_TEST_HOOKS
      .uid_resolver = test_uid_map.agent_id[0] ? signet_test_uid_resolver : NULL,
      .uid_resolver_data = test_uid_map.agent_id[0] ? &test_uid_map : NULL,
      .use_system_bus = !test_dbus_session_bus,
#else
      .uid_resolver = cfg.n_uid_map ? signetd_uid_resolver : NULL,
      .uid_resolver_data = cfg.n_uid_map ? &cfg : NULL,
      .use_system_bus = true,
#endif
    };
    dbus_unix = signet_dbus_server_new(&du_cfg);
    if (dbus_unix && signet_dbus_server_start(dbus_unix) != 0) {
      fprintf(stderr, "signetd: failed to start D-Bus Unix transport\n");
      signet_dbus_server_free(dbus_unix);
      dbus_unix = NULL;
    } else if (dbus_unix) {
      g_message("[signetd] D-Bus Unix transport started");
    }
  }

  /* 8e) D-Bus TCP transport */
  if (cfg.dbus_tcp_enabled) {
    g_autofree char *host = g_dbus_address_escape_value(cfg.dbus_tcp_host);
    g_autofree char *tcp_addr = g_strdup_printf("tcp:host=%s,port=%d", host,
        cfg.dbus_tcp_port > 0 ? cfg.dbus_tcp_port : 47472);
    SignetDbusTcpServerConfig dt_cfg = {
      .listen_address = tcp_addr,
      .allow_credentials = cfg.dbus_tcp_allow_credentials,
      .keys = keys,
      .policy = cap_registry,
      .store = base_store,
      .challenges = tcp_challenges,
      .identity_policy = store,
      .audit = audit,
      .fido = fido,
      .deny = deny,
      .fleet = &fleet_reg,
    };
    dbus_tcp = signet_dbus_tcp_server_new(&dt_cfg);
    if (dbus_tcp && signet_dbus_tcp_server_start(dbus_tcp) != 0) {
      fprintf(stderr, "signetd: failed to start D-Bus TCP transport on %s\n", tcp_addr);
      signet_dbus_tcp_server_free(dbus_tcp);
      dbus_tcp = NULL;
    } else if (dbus_tcp) {
      g_message("[signetd] D-Bus TCP transport started on %s", tcp_addr);
      if (cfg.dbus_tcp_allow_credentials)
        g_warning("[signetd] [dbus] tcp_allow_credentials=true: D-Bus TCP may send credentials in plaintext");
    }
  }

  /* 8f) NIP-5L transport */
  if (cfg.nip5l_enabled) {
    const char *nip5l_path = cfg.nip5l_socket_path[0]
        ? cfg.nip5l_socket_path : "/run/signet/nip5l.sock";
    SignetNip5lServerConfig n5_cfg = {
      .socket_path = nip5l_path,
      .keys = keys,
      .policy = cap_registry,
      .store = base_store,
      .challenges = nip5l_challenges,
      .audit = audit,
      .fleet = &fleet_reg,
      .relays = relays,
    };
    nip5l = signet_nip5l_server_new(&n5_cfg);
    if (nip5l && signet_nip5l_server_start(nip5l) != 0) {
      fprintf(stderr, "signetd: failed to start NIP-5L transport on %s\n", nip5l_path);
      signet_nip5l_server_free(nip5l);
      nip5l = NULL;
    } else if (nip5l) {
      g_message("[signetd] NIP-5L transport started on %s", nip5l_path);
    }
  }

  /* 8g) SSH agent */
  if (cfg.ssh_agent_enabled) {
    const char *ssh_path = cfg.ssh_agent_socket_path[0]
        ? cfg.ssh_agent_socket_path : "/run/signet/ssh-agent.sock";
    SignetSshAgentConfig sa_cfg = {
      .socket_path = ssh_path,
      .keys = keys,
      .policy = cap_registry,
      .audit = audit,
#ifdef SIGNET_ENABLE_TEST_HOOKS
      .uid_resolver = test_uid_map.agent_id[0] ? signet_test_uid_resolver : NULL,
      .uid_resolver_data = test_uid_map.agent_id[0] ? &test_uid_map : NULL,
#else
      .uid_resolver = cfg.n_uid_map ? signetd_uid_resolver : NULL,
      .uid_resolver_data = cfg.n_uid_map ? &cfg : NULL,
#endif
    };
    ssh_agent = signet_ssh_agent_new(&sa_cfg);
    if (ssh_agent && signet_ssh_agent_start(ssh_agent) != 0) {
      fprintf(stderr, "signetd: failed to start SSH agent on %s\n", ssh_path);
      signet_ssh_agent_free(ssh_agent);
      ssh_agent = NULL;
    } else if (ssh_agent) {
      g_message("[signetd] SSH agent started on %s", ssh_path);
    }
  }

  /* 8) Health server */
  if (cfg.health_port > 0) {
    char listen_buf[64];
    snprintf(listen_buf, sizeof(listen_buf), "127.0.0.1:%d", cfg.health_port);
    SignetHealthServerConfig hs_cfg = { .listen = listen_buf };
    health = signet_health_server_new(&hs_cfg);
    if (!health || signet_health_server_start(health) != 0) {
      fprintf(stderr, "signetd: failed to start health server on %s\n", listen_buf);
      goto cleanup;
    }
  }

#ifdef SIGNET_ENABLE_TEST_HOOKS
  if (test_dbus_skip_relay && !cfg.fips_enabled) {
    g_message("[signetd] test D-Bus skipping relay discovery/start/subscribe");
  } else
#endif
  {
    /* NPA-08: Discover relay capabilities via NIP-11 before connecting.
     * Non-fatal — relays that don't serve NIP-11 are simply logged. */
    {
      bool have_auth = (cfg.remote_signer_secret_key_hex[0] != '\0');
      signet_discover_relays((const char *const *)cfg.relays, cfg.n_relays, have_auth);
    }

    /* Start relay pool after everything is ready. */
    if (!relays || !nip46 || !policy || !store || !keys || !replay) {
      fprintf(stderr, "signetd: initialization failed\n");
      goto cleanup;
    }

    if (signet_relay_pool_start(relays) != 0) {
      fprintf(stderr, "signetd: failed to start relay pool\n");
      goto cleanup;
    }

    /* Subscribe to canonical ContextVM management and NIP-46 requests.
     * Without this subscription the daemon connects to the relay but never receives
     * incoming management commands or signing requests.
     *
     * NPA-04: Use scoped subscribe with our bunker pubkey as #p tag filter.
     * This tells the relay to only send us events tagged with our pubkey,
     * dramatically reducing bandwidth on shared relays. */
    {
      const char *bunker_pk = cfg.remote_signer_pubkey_hex[0]
                                ? cfg.remote_signer_pubkey_hex : NULL;
      if (signetd_subscribe_mgmt_kinds(relays, bunker_pk,
                                       signetd_mgmt_since_floor()) != 0) {
        fprintf(stderr, "signetd: failed to subscribe to event kinds\n");
        goto cleanup;
      }
      g_message("[signetd] subscribed to canonical management kinds on relay pool "
                "(p-tag=%s)",
                bunker_pk ? bunker_pk : "unscoped");
    }
  }

#ifdef SIGNET_ENABLE_FIPS
  if (cfg.fips_enabled && signet_fips_start(&cfg, &fips_ingress, keys, &fips,
                                          &fips_listener) != 0)
    goto cleanup;
#endif

  /* NPA-07: Event-driven main loop using GMainLoop.
   * Replaces the old 250ms g_usleep poll loop. GMainLoop blocks efficiently
   * on I/O readiness, drains GLib sources (timers, idle callbacks) properly,
   * and wakes immediately on SIGINT/SIGTERM via g_main_loop_quit().
   *
   * A 250ms GLib timeout source handles:
   * - Hourly pruning of expired leases
   * - Health snapshot updates
   * - CLOSED subscription reporting (libnostr/relay_pool reissue it) */
  int64_t started_at = signet_now_unix();

  HealthTimerCtx htctx = {
    .health = health,
    .relays = relays,
    .keys = keys,
    .store = store,
    .cfg = &cfg,
    .started_at = started_at,
    .last_reconnect_attempt = 0,
    .fleet_sync_last_ts = 0,
    .lease_store = base_store,
  };

  /* SIGHUP reload wiring (fp-56t). Installed unconditionally so an operator
   * always has a way to apply configuration without restarting the signer. */
  SignetSighupCtx hupctx;
  memset(&hupctx, 0, sizeof(hupctx));
  hupctx.reload.config_path = config_path;
  hupctx.reload.live = &cfg;
  hupctx.reload.relays = relays;
  hupctx.reload.mgmt = mgmt;
  hupctx.reload.policy = store;
  hupctx.reload.engine = policy;
  hupctx.reload.store = base_store;
  hupctx.reload.on_relays_changed = signetd_on_relays_changed;
  hupctx.reload.user_data = &hupctx;
  hupctx.audit = audit;
  hupctx.config_path = config_path;

  /* Converge config with persisted authorization once, before any reload can
   * run, so "config wins" can never resurrect a revocation that predates
   * tombstoning. */
  if (base_store) {
    bool adopted = false;
    (void)signet_config_reload_adopt_persisted(&hupctx.reload, signet_now_unix(),
                                               &adopted);
  }

  g_main_loop = g_main_loop_new(NULL, FALSE);
  g_timeout_add(250, signetd_health_tick, &htctx);
  g_unix_signal_add(SIGHUP, signetd_on_sighup, &hupctx);
  g_message("[signetd] entering event-driven main loop");
  g_main_loop_run(g_main_loop);
  g_main_loop_unref(g_main_loop);
  g_main_loop = NULL;

  exit_code = 0;

cleanup:
#ifdef SIGNET_ENABLE_FIPS
  if (fips_listener) {
    signet_key_store_set_fips_endpoint(keys, NULL, 0);
    nostr_nip46_fips_listener_free(fips_listener);
  }
  if (fips) {
    (void)fips_node_stop(fips, FIPS_NODE_STOP_IMMEDIATE);
    fips_node_destroy(fips);
  }
  sodium_memzero(&fips_ingress, sizeof(fips_ingress));
#endif
  signet_audit_daemon_event(audit, SIGNET_AUDIT_EVENT_SHUTDOWN, signet_now_unix(),
                            "shutdown", SIGNET_VERSION, config_path);

  /* Shutdown v2 transports (reverse order). */
  if (ssh_agent) {
    signet_ssh_agent_stop(ssh_agent);
    signet_ssh_agent_free(ssh_agent);
    ssh_agent = NULL;
  }
  if (nip5l) {
    signet_nip5l_server_stop(nip5l);
    signet_nip5l_server_free(nip5l);
    nip5l = NULL;
  }
  if (dbus_tcp) {
    signet_dbus_tcp_server_stop(dbus_tcp);
    signet_dbus_tcp_server_free(dbus_tcp);
    dbus_tcp = NULL;
  }
  if (dbus_unix) {
    signet_dbus_server_stop(dbus_unix);
    signet_dbus_server_free(dbus_unix);
    dbus_unix = NULL;
  }
  if (bootstrap) {
    signet_bootstrap_server_stop(bootstrap);
    signet_bootstrap_server_free(bootstrap);
    bootstrap = NULL;
  }

  if (health) {
    signet_health_server_stop(health);
    signet_health_server_free(health);
    health = NULL;
  }

  if (relays) {
    signet_relay_pool_stop(relays);
  }

  signet_mgmt_handler_free(mgmt);
  signet_nip46_server_free(nip46);

#ifdef SIGNET_ENABLE_PASSKEYS
  signet_fido_ctaphid_free(ctaphid);
  signet_fido_service_free(fido);
#endif

  if (relays) signet_relay_pool_free(relays);

  signet_policy_engine_free(policy);
  signet_policy_registry_free(cap_registry);
  signet_policy_store_free(store);

  signet_key_store_free(keys);

  signet_replay_cache_free(replay);
  signet_replay_cache_free(replay_unpaired);

  signet_deny_list_free(deny);
  signet_challenge_store_free(challenges);
  signet_challenge_store_free(tcp_challenges);
  signet_challenge_store_free(nip5l_challenges);

  signet_audit_logger_free(audit);

  signet_config_clear(&cfg);

  return exit_code;
}
