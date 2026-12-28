/* Real shared service; disposable environment key, no key-store mutations.
 * Synchronisation is callback/source driven; timeouts are failure bounds. */
#include "signer_approval_service.h"
#include "nip55l_dbus_errors.h"
#include <glib/gstdio.h>
#include <stdlib.h>
#include <string.h>
#include <nostr-kinds.h>
#include <sys/resource.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

static const gchar KEY[] = "0000000000000000000000000000000000000000000000000000000000000001";
static const gchar PEER[] = "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798";
typedef struct { guint count; gchar *error, *result; } Reply;
typedef struct { guint count; gboolean ok; gchar *error; } Decision;
typedef struct { GPtrArray *pending; guint completed; } Watch;
static void reply(gpointer data, const gchar *error, const gchar *message, const gchar *result) {
  (void)message;
  Reply *r = data; g_assert_cmpuint(++r->count, ==, 1);
  r->error = g_strdup(error); r->result = g_strdup(result);
}
static void reply_clear(Reply *r) {
  g_free(r->error); if (r->result) { memset(r->result, 0, strlen(r->result)); g_free(r->result); }
}
static void decided(gpointer data, gboolean ok, const gchar *error, const gchar *message) {
  (void)message;
  Decision *d = data; g_assert_cmpuint(++d->count, ==, 1); d->ok = ok; d->error = g_strdup(error);
}
static void changed(gpointer data, GVariant *snapshot) {
  Watch *w = data; const gchar *state = NULL;
  g_assert_true(g_variant_lookup(snapshot, "state", "&s", &state));
  if (!strcmp(state, "PENDING")) g_ptr_array_add(w->pending, g_variant_ref(snapshot));
  else w->completed++;
}
static gboolean failure_bound(gpointer data) { (void)data; g_error("shared service did not complete"); return G_SOURCE_REMOVE; }
static void wait_count(guint *count, guint target) {
  guint bound = g_timeout_add_seconds(20, failure_bound, NULL);
  while (*count < target) g_main_context_iteration(NULL, TRUE);
  g_source_remove(bound);
}
static void wait_prompts(Watch *w, guint target) {
  guint bound = g_timeout_add_seconds(20, failure_bound, NULL);
  while (w->pending->len < target) g_main_context_iteration(NULL, TRUE);
  g_source_remove(bound);
}
static const gchar *request_id(Watch *w, guint index) {
  const gchar *id = NULL;
  g_assert_true(g_variant_lookup(w->pending->pdata[index], "request_id", "&s", &id));
  g_assert_cmpuint(strlen(id), ==, 64); return id;
}
static SignerApprovalService *start(Watch *w) {
  const gchar *files[] = {"signer-grants.ini", "signer-permissions-v2.ini"};
  for (guint i = 0; i < G_N_ELEMENTS(files); i++) {
    g_autofree gchar *path = g_build_filename(g_get_user_config_dir(), "gnostr", files[i], NULL);
    g_unlink(path);
  }
  w->pending = g_ptr_array_new_with_free_func((GDestroyNotify)g_variant_unref);
  SignerApprovalService *s = signer_approval_service_new(NULL);
  signer_approval_service_subscribe(s, changed, w); return s;
}
static void stop(SignerApprovalService *s, Watch *w) {
  signer_approval_service_shutdown(s); signer_approval_service_unref(s); g_ptr_array_unref(w->pending);
}
static SignerCaller local_caller(void) {
  return (SignerCaller){.kind=SIGNER_CALLER_EXE, .principal="exe:/test/client", .sender="test", .same_uid=TRUE};
}
static SignerGateHandle *submit(SignerApprovalService *s, SignerCaller *who, const gchar *connection,
    SignerGateOp op, const gchar *a, const gchar *b, Reply *r) {
  SignerGateContext context = {.transport=who->kind == SIGNER_CALLER_NIP46 ? SIGNER_TRANSPORT_NIP46 : SIGNER_TRANSPORT_DBUS,
      .no_identity=op==SIGNER_GATE_PING || op==SIGNER_GATE_CONNECT};
  return signer_approval_service_submit(s, who, connection, op, a, b, "", &context, reply, r);
}
#ifdef NIP55L_TEST_TRUST_ENV
static gint64 fixed_prompt_time(void) { return G_USEC_PER_SEC; }
static void test_nip46_prompt_throttle(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w);
  signer_approval_service_test_prompt_clock(s, fixed_prompt_time);
  g_autoptr(SignerCaller) first = signer_caller_for_nip46(PEER);
  g_autoptr(SignerCaller) second = signer_caller_for_nip46(
      "c6047f9441ed7d6d3045406e95c07cd85c778e4b8cef3ca7abac09b95c709ee5");
  const gchar *shared = "bunker-connection";
  const gchar *event = "{\"kind\":1,\"tags\":[],\"content\":\"review\"}";
  Reply connect = {0}, sign = {0}, other = {0}, spam = {0}, allowed = {0};
  Decision paired = {0}, signed_once = {0};
  g_autoptr(SignerGateHandle) hc = submit(s, first, shared, SIGNER_GATE_CONNECT, "", NULL, &connect);
  wait_prompts(&w, 1);
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &paired);
  wait_count(&connect.count, 1); g_assert_null(connect.error);
  g_autoptr(SignerGateHandle) hs = submit(s, first, shared, SIGNER_GATE_SIGN_EVENT, event, NULL, &sign);
  wait_prompts(&w, 2);
  signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &signed_once);
  wait_count(&sign.count, 1); g_assert_null(sign.error);
  g_autoptr(SignerGateHandle) ho = submit(s, second, shared, SIGNER_GATE_SIGN_EVENT, event, NULL, &other);
  wait_prompts(&w, 3);
  g_autoptr(SignerGateHandle) hp = submit(s, first, shared, SIGNER_GATE_SIGN_EVENT, event, NULL, &spam);
  wait_count(&spam.count, 1); g_assert_cmpstr(spam.error, ==, ORG_NOSTR_SIGNER_ERR_RATELIMIT);
  const gchar *identity = NULL;
  g_assert_true(g_variant_lookup(w.pending->pdata[1], "identity", "&s", &identity));
  g_assert_true(signer_permissions_remember(signer_approval_service_permissions(s), first->principal, identity, "event", 1, TRUE, 600, NULL));
  g_autoptr(SignerGateHandle) ha = submit(s, first, shared, SIGNER_GATE_SIGN_EVENT, event, NULL, &allowed);
  wait_count(&allowed.count, 1); g_assert_null(allowed.error); g_assert_nonnull(allowed.result);
  g_assert_cmpuint(w.pending->len, ==, 3);
  stop(s, &w);
  reply_clear(&connect); reply_clear(&sign); reply_clear(&other); reply_clear(&spam); reply_clear(&allowed);
  g_free(paired.error); g_free(signed_once.error);
}
static gint64 flow_snapshot_clock(gpointer data) { return *(gint64 *)data; }
static void test_flow_snapshot_anchor(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  SignerPermissions *p = signer_approval_service_permissions(s);
  gint64 now = g_get_monotonic_time(); signer_permissions_set_flow_clock_for_test(p, flow_snapshot_clock, &now);
  SignerGateContext context = {.transport=SIGNER_TRANSPORT_DBUS, .flow_id="staggered", .flow_size=4, .purpose="nip17-room-send"};
  Reply first = {0}, later = {0};
  g_autoptr(SignerGateHandle) a = signer_approval_service_submit(s, &who, "flow-first", SIGNER_GATE_NIP44_ENCRYPT,
      "first", PEER, "", &context, reply, &first);
  wait_prompts(&w, 1);
  const gchar *identity = NULL; g_variant_lookup(w.pending->pdata[0], "identity", "&s", &identity);
  now += 540 * G_USEC_PER_SEC;
  g_autoptr(GVariant) before = signer_approval_service_info(s, request_id(&w, 0)); guint remaining = 0;
  g_assert_true(g_variant_lookup(before, "flow_remaining_seconds", "u", &remaining)); g_assert_cmpuint(remaining, ==, 60);
  /* A prior consent can shorten, never reset, the shared first-arrival window. */
  g_assert_true(signer_permissions_consent_room(p, who.principal, identity, SIGNER_TRANSPORT_DBUS,
      "staggered", 4, FALSE, TRUE, 570, NULL));
  g_autoptr(SignerGateHandle) b = signer_approval_service_submit(s, &who, "flow-later", SIGNER_GATE_NIP44_ENCRYPT,
      "later", PEER, "", &context, reply, &later);
  wait_prompts(&w, 2);
  g_autoptr(GVariant) after = signer_approval_service_info(s, request_id(&w, w.pending->len - 1));
  g_assert_true(g_variant_lookup(after, "flow_remaining_seconds", "u", &remaining)); g_assert_cmpuint(remaining, ==, 30);
  now += 30 * G_USEC_PER_SEC;
  g_clear_pointer(&after, g_variant_unref); after = signer_approval_service_info(s, request_id(&w, w.pending->len - 1));
  g_assert_true(g_variant_lookup(after, "flow_remaining_seconds", "u", &remaining)); g_assert_cmpuint(remaining, ==, 0);
  stop(s, &w); reply_clear(&first); reply_clear(&later);
}
#endif
static void test_nip46_caller(void) {
  g_autofree gchar *upper = g_ascii_strup(PEER, -1);
  g_autoptr(SignerCaller) who = signer_caller_for_nip46(upper);
  g_autofree gchar *principal = g_strconcat("nip46:", PEER, NULL);
  g_assert_cmpstr(who->principal, ==, principal); g_assert_cmpstr(who->sender, ==, principal);
  g_assert_false(who->same_uid); g_assert_false(who->unattested); g_assert_false(signer_caller_is_approver(who));
  /* Even an accidentally copied local trust flag can never make it a UI. */
  who->same_uid = TRUE; who->unattested = TRUE;
  g_assert_false(signer_caller_is_approver(who));
  g_assert_null(signer_caller_for_nip46("bad"));
}
static void test_join_cancel(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Reply a = {0}, b = {0}, other = {0};
  g_autoptr(SignerGateHandle) ha = submit(s, &who, "connection-a", SIGNER_GATE_NIP44_ENCRYPT, "same", PEER, &a);
  g_autofree gchar *upper = g_ascii_strup(PEER, -1);
  g_autoptr(SignerGateHandle) hb = submit(s, &who, "connection-b", SIGNER_GATE_NIP44_ENCRYPT, "same", upper, &b);
  g_autoptr(SignerGateHandle) hc = submit(s, &who, "connection-c", SIGNER_GATE_NIP44_ENCRYPT, "different", PEER, &other);
  wait_prompts(&w, 2);
  g_autoptr(GVariant) info = signer_approval_service_info(s, request_id(&w, 0));
  guint calls = 0; g_assert_true(g_variant_lookup(info, "calls", "u", &calls)); g_assert_cmpuint(calls, ==, 2);
  signer_approval_service_connection_closed(s, "connection-a");
  g_assert_cmpuint(a.count, ==, 1); g_assert_cmpstr(a.error, ==, ORG_NOSTR_SIGNER_ERR_CANCELLED);
  signer_gate_cancel(ha); g_assert_cmpuint(a.count, ==, 1); /* idempotent */
  Decision d = {0}, e = {0};
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &d);
  signer_approval_service_decide(s, request_id(&w, 1), FALSE, FALSE, 0, decided, &e);
  wait_count(&b.count, 1); wait_count(&d.count, 1);
  g_assert_nonnull(b.result); g_assert_null(b.error); g_assert_true(d.ok);
  g_assert_cmpstr(other.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL);
  g_assert_cmpuint(w.completed, ==, 2); g_assert_cmpuint(signer_approval_service_pending_count(s), ==, 0);
  reply_clear(&a); reply_clear(&b); reply_clear(&other); stop(s, &w);
}
static void test_canonical_event_and_scope(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Reply a = {0}, b = {0}, other = {0};
  g_autoptr(SignerGateHandle) ha = submit(s, &who, "a", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":1,\"tags\":[],\"content\":\"same\"}", NULL, &a);
  g_autoptr(SignerGateHandle) hb = submit(s, &who, "b", SIGNER_GATE_SIGN_EVENT,
      "{ \"content\":\"same\", \"tags\":[], \"kind\":1 }", NULL, &b);
  SignerCaller different = who; different.principal = "exe:/test/other";
  g_autoptr(SignerGateHandle) hc = submit(s, &different, "c", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":1,\"tags\":[],\"content\":\"same\"}", NULL, &other);
  wait_prompts(&w, 2);
  g_autoptr(GVariant) info = signer_approval_service_info(s, request_id(&w, 0));
  guint calls = 0, kind = 99;
  g_assert_true(g_variant_lookup(info, "calls", "u", &calls)); g_assert_cmpuint(calls, ==, 2);
  g_assert_true(g_variant_lookup(info, "event_kind", "u", &kind)); g_assert_cmpuint(kind, ==, 1);
  signer_gate_cancel(ha); signer_gate_cancel(hb); signer_gate_cancel(hc);
  g_assert_cmpuint(w.completed, ==, 2); reply_clear(&a); reply_clear(&b); reply_clear(&other); stop(s, &w);
}
static void test_flow_invalidation(void) {
  /* Exercise the service boundaries with unused consent, not old requests that
   * pause/cancel already removed. Durable errors must not resurrect authority. */
  for (guint mode = 0; mode < 4; mode++) {
    Watch w = {0}; SignerApprovalService *s = start(&w);
    SignerPermissions *p = signer_approval_service_permissions(s);
    const gchar *principal = "exe:/test/client", *identity = "disposable-flow-identity";
    g_assert_cmpint(signer_permissions_evaluate_flow(p, principal, identity, 0, "event", NOSTR_KIND_SEAL,
        "lifecycle", 3, 0, "first", FALSE, NULL), ==, SIGNER_PERMISSION_ASK);
    g_assert_true(signer_permissions_consent_room(p, principal, identity, 0, "lifecycle", 3, TRUE, TRUE, 600, NULL));
    /* Flow consent writes no rows. An independently saved grant forces the
     * fallible durable revocation path, without confusing it with flow scope. */
    g_assert_true(signer_permissions_remember(p, principal, identity, "nip44_decrypt", -1, TRUE, 0, NULL));
    g_assert_cmpint(signer_permissions_evaluate_flow(p, principal, identity, 0, "event", NOSTR_KIND_SEAL,
        "lifecycle", 3, 0, "used", FALSE, NULL), ==, SIGNER_PERMISSION_ALLOW);
    g_autofree gchar *path = g_build_filename(g_get_user_config_dir(), "gnostr", "signer-permissions-v2.ini", NULL);
    g_autofree gchar *original = NULL;
    g_assert_true(g_file_get_contents(path, &original, NULL, NULL));
    guint64 revision = signer_permissions_revision(p);
    gboolean removed = FALSE;
    if (mode == 0) {
      guint64 generation = signer_approval_service_generation(s);
      signer_approval_service_set_paused(s, TRUE);
      signer_approval_service_set_paused(s, FALSE);
      g_assert_cmpuint(signer_approval_service_generation(s), ==, generation + 1);
    } else if (mode == 1) {
      signer_approval_service_cancel_principal(s, principal); /* RevokeClient's first, infallible step */
    } else if (mode == 2) {
      g_assert_true(g_file_set_contents(path, "[permissions]\nversion=999\n", -1, NULL));
      g_assert_false(signer_approval_service_revoke_grant(s, NULL, principal, identity, &removed));
      g_assert_true(removed);
      g_assert_true(g_file_set_contents(path, original, -1, NULL));
    } else {
      struct rlimit old, limited;
      g_assert_cmpint(getrlimit(RLIMIT_FSIZE, &old), ==, 0); limited = old; limited.rlim_cur = 1;
      void (*handler)(int) = signal(SIGXFSZ, SIG_IGN);
      g_assert_cmpint(setrlimit(RLIMIT_FSIZE, &limited), ==, 0);
      gboolean ok = signer_approval_service_revoke_grant(s, NULL, principal, identity, &removed);
      g_assert_cmpint(setrlimit(RLIMIT_FSIZE, &old), ==, 0); signal(SIGXFSZ, handler);
      g_assert_false(ok); g_assert_true(removed);
      g_autofree gchar *after = NULL; g_assert_true(g_file_get_contents(path, &after, NULL, NULL));
      g_assert_cmpstr(original, ==, after); /* explicit decryption survives failed write, flow does not */
    }
    g_assert_false(signer_permissions_revision_is_current(p, revision));
    g_assert_cmpint(signer_permissions_evaluate_flow(p, principal, identity, 0, "event", NOSTR_KIND_SEAL,
        "lifecycle", 3, 0, "fresh", FALSE, NULL), ==, SIGNER_PERMISSION_ASK);
    g_assert_cmpint(signer_permissions_evaluate_flow(p, principal, identity, 0, "event", NOSTR_KIND_SEAL,
        "lifecycle", 3, 0, "used", FALSE, NULL), ==, SIGNER_PERMISSION_ASK);
    g_assert_false(signer_permissions_consent_room(p, principal, identity, 0, "lifecycle", 3, FALSE, TRUE, 600, NULL));
    stop(s, &w);
  }
}
static void test_pause_generation_and_no_identity(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w);
  g_autoptr(SignerCaller) who = signer_caller_for_nip46(PEER);
  Reply ping = {0}; Decision d = {0};
  g_unsetenv("NOSTR_SIGNER_SECKEY_HEX"); /* PING and CONNECT need no custody */
  g_autoptr(SignerGateHandle) hp = submit(s, who, who->sender, SIGNER_GATE_PING, NULL, NULL, &ping);
  wait_prompts(&w, 1);
  g_autoptr(GVariant) info = signer_approval_service_info(s, request_id(&w, 0));
  const gchar *identity = NULL; g_assert_true(g_variant_lookup(info, "identity", "&s", &identity)); g_assert_cmpstr(identity, ==, "");
  g_assert_null(g_variant_lookup_value(info, "event_kind", NULL));
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &d);
  /* EXECUTING job hasn't handed its result to the transport. A pause/resume
   * must cancel it even if crypto finishes before the owner dispatches it. */
  guint64 generation = signer_approval_service_generation(s);
  signer_approval_service_set_paused(s, TRUE); signer_approval_service_set_paused(s, FALSE);
  g_assert_cmpuint(signer_approval_service_generation(s), ==, generation + 1);
  g_assert_cmpstr(ping.error, ==, ORG_NOSTR_SIGNER_ERR_PAUSED); g_assert_null(ping.result); g_assert_false(d.ok);
  Reply connect = {0}; Decision e = {0};
  g_autoptr(SignerGateHandle) hc = submit(s, who, "new-connection", SIGNER_GATE_CONNECT, NULL, NULL, &connect);
  wait_prompts(&w, 2); signer_approval_service_decide(s, request_id(&w, 1), TRUE, TRUE, 0, decided, &e);
  g_assert_cmpuint(e.count, ==, 1); g_assert_false(e.ok); g_assert_cmpuint(connect.count, ==, 0);
  g_free(e.error); e = (Decision){0};
  signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &e);
  wait_count(&connect.count, 1); wait_count(&e.count, 1);
  g_assert_cmpstr(connect.result, ==, "ack"); g_assert_true(e.ok);
  g_autoptr(GVariant) grants = signer_approval_service_list_grants(s); g_assert_cmpuint(g_variant_n_children(grants), ==, 0);
  reply_clear(&ping); reply_clear(&connect); stop(s, &w); g_setenv("NOSTR_SIGNER_SECKEY_HEX", KEY, TRUE);
}
#ifdef NIP55L_TEST_TRUST_ENV
typedef struct { GMutex lock; GCond cond; gboolean ready, release; guint executions; } Barrier;
static void after_backend(gpointer data) {
  Barrier *b = data;
  g_mutex_lock(&b->lock); b->executions++; b->ready = TRUE; g_cond_signal(&b->cond);
  while (!b->release) g_cond_wait(&b->cond, &b->lock);
  g_mutex_unlock(&b->lock);
}
static void test_deny_queued_execution(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  SignerCaller blocker = who; blocker.principal = "exe:/test/blocker";
  Barrier barrier = {0}; g_mutex_init(&barrier.lock); g_cond_init(&barrier.cond);
  signer_approval_service_test_after_backend(s, after_backend, &barrier);
  Reply occupied = {0}, queued = {0}, deny = {0};
  Decision occupied_decision = {0}, queued_decision = {0}, deny_decision = {0};
  g_autoptr(SignerGateHandle) h0 = submit(s, &blocker, "blocker", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &occupied);
  g_autoptr(SignerGateHandle) h1 = submit(s, &who, "queued", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":1,\"tags\":[],\"content\":\"queued A\"}", NULL, &queued);
  g_autoptr(SignerGateHandle) h2 = submit(s, &who, "deny", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":1,\"tags\":[],\"content\":\"deny B\"}", NULL, &deny);
  wait_prompts(&w, 3);
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &occupied_decision);
  g_mutex_lock(&barrier.lock);
  gint64 bound = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
  while (!barrier.ready) g_assert_true(g_cond_wait_until(&barrier.cond, &barrier.lock, bound));
  g_mutex_unlock(&barrier.lock);
  /* The worker cannot start A: it is still occupied by the first job. */
  signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &queued_decision);
  g_assert_cmpuint(queued.count, ==, 0);
  signer_approval_service_decide(s, request_id(&w, 2), FALSE, TRUE, 0, decided, &deny_decision);
  g_assert_cmpuint(queued.count, ==, 1); g_assert_false(queued_decision.ok);
  g_assert_cmpstr(queued.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL); g_assert_null(queued.result);
  g_assert_cmpstr(deny.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL);
  g_mutex_lock(&barrier.lock); barrier.release = TRUE; g_cond_signal(&barrier.cond); g_mutex_unlock(&barrier.lock);
  wait_count(&occupied.count, 1);
  /* FIFO sentinel proves the cancelled job passed through the worker.
   * Result suppression alone is insufficient: A must never call perform. */
  Reply sentinel = {0}; Decision sentinel_decision = {0};
  g_autoptr(SignerGateHandle) h3 = submit(s, &blocker, "sentinel", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &sentinel);
  wait_prompts(&w, 4);
  signer_approval_service_decide(s, request_id(&w, 3), TRUE, FALSE, 0, decided, &sentinel_decision);
  wait_count(&sentinel.count, 1); wait_count(&sentinel_decision.count, 1);
  g_mutex_lock(&barrier.lock); g_assert_cmpuint(barrier.executions, ==, 2); g_mutex_unlock(&barrier.lock);
  g_assert_cmpuint(queued.count, ==, 1); g_assert_nonnull(sentinel.result);
  gchar *file = g_build_filename(g_get_user_config_dir(), "gnostr", "signer-permissions-v2.ini", NULL);
  g_assert_cmpint(g_unlink(file), ==, 0); g_free(file);
  reply_clear(&occupied); reply_clear(&queued); reply_clear(&deny); reply_clear(&sentinel);
  signer_approval_service_test_after_backend(s, NULL, NULL); stop(s, &w);
  g_mutex_clear(&barrier.lock); g_cond_clear(&barrier.cond);
}
static void test_revoke_queued_scope(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  SignerCaller blocker = who; blocker.principal = "exe:/test/blocker";
  Barrier barrier = {0}; g_mutex_init(&barrier.lock); g_cond_init(&barrier.cond);
  signer_approval_service_test_after_backend(s, after_backend, &barrier);
  Reply occupied = {0}, event = {0}, read = {0}; Decision first = {0}, de = {0}, dr = {0};
  g_autofree gchar *note = g_strdup_printf("{\"kind\":%d,\"tags\":[],\"content\":\"revoked\"}", NOSTR_KIND_TEXT_NOTE);
  g_autoptr(SignerGateHandle) h0 = submit(s, &blocker, "blocker", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &occupied);
  g_autoptr(SignerGateHandle) he = submit(s, &who, "event", SIGNER_GATE_SIGN_EVENT, note, NULL, &event);
  g_autoptr(SignerGateHandle) hr = submit(s, &who, "read", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &read);
  wait_prompts(&w, 3);
  g_autoptr(GVariant) info = signer_approval_service_info(s, request_id(&w, 1));
  const gchar *identity = NULL; g_assert_true(g_variant_lookup(info, "identity", "&s", &identity));
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &first);
  g_mutex_lock(&barrier.lock); gint64 bound = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
  while (!barrier.ready) g_assert_true(g_cond_wait_until(&barrier.cond, &barrier.lock, bound));
  g_mutex_unlock(&barrier.lock);
  /* A grant now retires eligible pending work immediately. Occupy the worker
   * first, then grant, so the event is queued (not already executed) at revoke. */
  g_assert_true(signer_permissions_remember(signer_approval_service_permissions(s), who.principal,
      identity, "event", NOSTR_KIND_TEXT_NOTE, TRUE, 0, NULL));
  signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &de);
  g_assert_cmpuint(de.count, ==, 1); g_assert_false(de.ok); /* already auto-admitted */
  g_assert_cmpstr(de.error, ==, ORG_NOSTR_SIGNER_ERR_NOT_FOUND);
  g_clear_pointer(&de.error, g_free);
  signer_approval_service_decide(s, request_id(&w, 2), TRUE, FALSE, 0, decided, &dr);
  gboolean removed = FALSE;
  g_assert_true(signer_approval_service_revoke_grant(s, "event", who.principal, identity, &removed));
  g_assert_true(removed); g_assert_cmpstr(event.error, ==, ORG_NOSTR_SIGNER_ERR_CANCELLED);
  g_assert_null(event.result); g_assert_false(de.ok); g_assert_cmpuint(read.count, ==, 0);
  g_mutex_lock(&barrier.lock); barrier.release = TRUE; g_cond_signal(&barrier.cond); g_mutex_unlock(&barrier.lock);
  wait_count(&read.count, 1); wait_count(&dr.count, 1); g_assert_true(dr.ok);
  g_assert_nonnull(read.result); g_assert_null(read.error);
  g_mutex_lock(&barrier.lock); g_assert_cmpuint(barrier.executions, ==, 2); g_mutex_unlock(&barrier.lock);
  reply_clear(&occupied); reply_clear(&event); reply_clear(&read);
  signer_approval_service_test_after_backend(s, NULL, NULL); stop(s, &w);
  g_mutex_clear(&barrier.lock); g_cond_clear(&barrier.cond);
}
typedef struct { GMutex lock; GCond cond; guint executions, waiting, released; } RememberBarrier;
static void after_remember_backend(gpointer data) {
  RememberBarrier *b = data; g_mutex_lock(&b->lock); b->executions++;
  if (b->executions == 1 || b->executions == 3) {
    b->waiting = b->executions; g_cond_signal(&b->cond);
    while (b->released < b->waiting) g_cond_wait(&b->cond, &b->lock);
  }
  g_mutex_unlock(&b->lock);
}
static void wait_remember_barrier(RememberBarrier *b, guint stage) {
  g_mutex_lock(&b->lock); gint64 bound = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
  while (b->waiting < stage) g_assert_true(g_cond_wait_until(&b->cond, &b->lock, bound));
  g_mutex_unlock(&b->lock);
}
static void release_remember_barrier(RememberBarrier *b, guint stage) {
  g_mutex_lock(&b->lock); b->released = stage; g_cond_signal(&b->cond); g_mutex_unlock(&b->lock);
}
static void test_two_queued_remembers(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  SignerCaller blocker = who, middle = who;
  blocker.principal = "exe:/test/blocker"; middle.principal = "exe:/test/middle-blocker";
  RememberBarrier barrier = {0}; g_mutex_init(&barrier.lock); g_cond_init(&barrier.cond);
  signer_approval_service_test_after_backend(s, after_remember_backend, &barrier);
  g_autofree gchar *a_json = g_strdup_printf("{\"kind\":%d,\"tags\":[],\"content\":\"remember A\"}", NOSTR_KIND_TEXT_NOTE);
  g_autofree gchar *b_json = g_strdup_printf("{\"kind\":%d,\"tags\":[],\"content\":\"remember B\"}", NOSTR_KIND_TEXT_NOTE);
  Reply occupied = {0}, a = {0}, between = {0}, b = {0};
  Decision first = {0}, da = {0}, dm = {0}, db = {0};
  g_autoptr(SignerGateHandle) h0 = submit(s, &blocker, "blocker", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &occupied);
  g_autoptr(SignerGateHandle) ha = submit(s, &who, "a", SIGNER_GATE_SIGN_EVENT, a_json, NULL, &a);
  g_autoptr(SignerGateHandle) hm = submit(s, &middle, "middle", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &between);
  g_autoptr(SignerGateHandle) hb = submit(s, &who, "b", SIGNER_GATE_SIGN_EVENT, b_json, NULL, &b);
  wait_prompts(&w, 4);
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &first);
  wait_remember_barrier(&barrier, 1);
  signer_approval_service_decide(s, request_id(&w, 1), TRUE, TRUE, 600, decided, &da);
  signer_approval_service_decide(s, request_id(&w, 2), TRUE, FALSE, 0, decided, &dm);
  signer_approval_service_decide(s, request_id(&w, 3), TRUE, TRUE, 600, decided, &db);
  guint64 revision = signer_permissions_revision(signer_approval_service_permissions(s));
  release_remember_barrier(&barrier, 1);
  wait_count(&a.count, 1); wait_count(&da.count, 1); g_assert_true(da.ok);
  g_assert_cmpuint(signer_permissions_revision(signer_approval_service_permissions(s)), >, revision);
  /* The intervening worker is held after crypto, so A's remember is durable
   * while B is deterministically still queued under its earlier revision. */
  wait_remember_barrier(&barrier, 3); g_assert_cmpuint(b.count, ==, 0);
  release_remember_barrier(&barrier, 3); wait_count(&b.count, 1); wait_count(&db.count, 1);
  g_assert_nonnull(a.result); g_assert_null(a.error); g_assert_nonnull(b.result); g_assert_null(b.error); g_assert_true(db.ok);
  g_mutex_lock(&barrier.lock); g_assert_cmpuint(barrier.executions, ==, 4); g_mutex_unlock(&barrier.lock);
  reply_clear(&occupied); reply_clear(&a); reply_clear(&between); reply_clear(&b);
  signer_approval_service_test_after_backend(s, NULL, NULL); stop(s, &w);
  g_mutex_clear(&barrier.lock); g_cond_clear(&barrier.cond);
}
static SignerTrustTier full_trust(const gchar *principal, gboolean *consented, gpointer data) {
  (void)principal; *consented = TRUE; return *(SignerTrustTier *)data;
}
static void test_tier_lowered_queued_revision(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Barrier barrier = {0}; g_mutex_init(&barrier.lock); g_cond_init(&barrier.cond);
  SignerTrustTier tier = SIGNER_TRUST_FULL;
  SignerPermissions *permissions = signer_approval_service_permissions(s);
  signer_permissions_set_trust_lookup(permissions, full_trust, &tier);
  signer_approval_service_test_after_backend(s, after_backend, &barrier);
  Reply blocker = {0}, queued = {0}, sentinel = {0}; Decision first = {0}, last = {0};
  g_autoptr(SignerGateHandle) hb = submit(s, &who, "blocker", SIGNER_GATE_CONNECT, NULL, NULL, &blocker);
  wait_prompts(&w, 1); signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &first);
  g_mutex_lock(&barrier.lock); gint64 bound = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
  while (!barrier.ready) g_assert_true(g_cond_wait_until(&barrier.cond, &barrier.lock, bound));
  g_mutex_unlock(&barrier.lock);
  /* Full auto-admits PING, queued behind the blocked worker. No denial is
   * introduced: only a revision change can prevent the old auto-authority. */
  g_autoptr(SignerGateHandle) hq = submit(s, &who, "queued", SIGNER_GATE_PING, NULL, NULL, &queued);
  g_assert_cmpuint(w.pending->len, ==, 1); g_assert_cmpuint(queued.count, ==, 0);
  tier = SIGNER_TRUST_LOW; signer_permissions_policy_changed(permissions);
  g_mutex_lock(&barrier.lock); barrier.release = TRUE; g_cond_signal(&barrier.cond); g_mutex_unlock(&barrier.lock);
  wait_count(&queued.count, 1);
  g_assert_cmpstr(queued.error, ==, ORG_NOSTR_SIGNER_ERR_CANCELLED); g_assert_null(queued.result);
  g_autoptr(SignerGateHandle) hs = submit(s, &who, "sentinel", SIGNER_GATE_CONNECT, NULL, NULL, &sentinel);
  wait_prompts(&w, 2); signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &last);
  wait_count(&sentinel.count, 1); wait_count(&last.count, 1);
  g_mutex_lock(&barrier.lock); g_assert_cmpuint(barrier.executions, ==, 2); g_mutex_unlock(&barrier.lock);
  reply_clear(&blocker); reply_clear(&queued); reply_clear(&sentinel);
  signer_approval_service_test_after_backend(s, NULL, NULL); stop(s, &w);
  g_mutex_clear(&barrier.lock); g_cond_clear(&barrier.cond);
}
static void test_unrelated_revision_rechecks_auto_work(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Barrier barrier = {0}; g_mutex_init(&barrier.lock); g_cond_init(&barrier.cond);
  SignerTrustTier tier = SIGNER_TRUST_FULL;
  SignerPermissions *permissions = signer_approval_service_permissions(s);
  signer_permissions_set_trust_lookup(permissions, full_trust, &tier);
  signer_approval_service_test_after_backend(s, after_backend, &barrier);
  Reply blocker = {0}, automatic = {0}; Decision first = {0};
  g_autoptr(SignerGateHandle) hb = submit(s, &who, "blocker", SIGNER_GATE_CONNECT, NULL, NULL, &blocker);
  wait_prompts(&w, 1); signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &first);
  g_mutex_lock(&barrier.lock); gint64 bound = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
  while (!barrier.ready) g_assert_true(g_cond_wait_until(&barrier.cond, &barrier.lock, bound));
  g_mutex_unlock(&barrier.lock);
  g_autoptr(SignerGateHandle) ha = submit(s, &who, "automatic", SIGNER_GATE_PING, NULL, NULL, &automatic);
  g_assert_true(signer_permissions_remember(permissions, "exe:/unrelated-client", "*", "get_relays", -1, TRUE, 0, NULL));
  g_mutex_lock(&barrier.lock); barrier.release = TRUE; g_cond_signal(&barrier.cond); g_mutex_unlock(&barrier.lock);
  wait_count(&automatic.count, 1); g_assert_nonnull(automatic.result); g_assert_null(automatic.error);
  g_assert_cmpuint(w.pending->len, ==, 1); /* no unnecessary new consent */
  g_mutex_lock(&barrier.lock); g_assert_cmpuint(barrier.executions, ==, 2); g_mutex_unlock(&barrier.lock);
  reply_clear(&blocker); reply_clear(&automatic);
  signer_approval_service_test_after_backend(s, NULL, NULL); stop(s, &w);
  g_mutex_clear(&barrier.lock); g_cond_clear(&barrier.cond);
}
static gint64 permission_wall_clock(gpointer data) {
  return (gint64)1700000000 * G_USEC_PER_SEC + g_atomic_int_get((gint *)data);
}
static void test_expiry_before_queue(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  gint clock_offset = G_USEC_PER_SEC - 1;
  SignerPermissions *permissions = signer_approval_service_permissions(s);
  signer_permissions_set_wall_clock_for_test(permissions, permission_wall_clock, &clock_offset);
  g_assert_true(signer_permissions_remember(permissions, who.principal, NULL, "ping", -1, TRUE, 1, NULL));
  guint64 revision = signer_permissions_revision(permissions);
  g_assert_true(signer_permissions_revision_is_current(permissions, revision));
  /* A one-second grant created just before a whole-second boundary can
   * expire before submission (including during the durable remember write). */
  g_atomic_int_set(&clock_offset, G_USEC_PER_SEC);
  g_assert_false(signer_permissions_revision_is_current(permissions, revision));
  Reply expired = {0}; Decision denied = {0};
  g_autoptr(SignerGateHandle) h = submit(s, &who, "expired", SIGNER_GATE_PING, NULL, NULL, &expired);
  g_assert_cmpuint(w.pending->len, ==, 1); g_assert_cmpuint(expired.count, ==, 0);
  signer_approval_service_decide(s, request_id(&w, 0), FALSE, FALSE, 0, decided, &denied);
  g_assert_cmpuint(expired.count, ==, 1); g_assert_true(denied.ok);
  g_assert_cmpstr(expired.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL); g_assert_null(expired.result);
  reply_clear(&expired); stop(s, &w);
}
static void test_expiry_queued_revision(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  gint clock_offset = G_USEC_PER_SEC - 1;
  signer_permissions_set_wall_clock_for_test(signer_approval_service_permissions(s), permission_wall_clock, &clock_offset);
  Barrier barrier = {0}; g_mutex_init(&barrier.lock); g_cond_init(&barrier.cond);
  signer_approval_service_test_after_backend(s, after_backend, &barrier);
  Reply blocker = {0}, queued = {0}, sentinel = {0}; Decision first = {0}, last = {0};
  g_autoptr(SignerGateHandle) hb = submit(s, &who, "blocker", SIGNER_GATE_CONNECT, NULL, NULL, &blocker);
  wait_prompts(&w, 1); signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &first);
  g_mutex_lock(&barrier.lock); gint64 bound = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
  while (!barrier.ready) g_assert_true(g_cond_wait_until(&barrier.cond, &barrier.lock, bound));
  g_mutex_unlock(&barrier.lock);
  SignerPermissions *permissions = signer_approval_service_permissions(s);
  g_assert_true(signer_permissions_remember(permissions, who.principal, NULL, "ping", -1, TRUE, 1, NULL));
  g_assert_cmpint(signer_permissions_evaluate(permissions, who.principal, "", "ping", -1, FALSE, NULL), ==, SIGNER_PERMISSION_ALLOW);
  g_autoptr(GVariant) rows = signer_permissions_list(permissions, who.principal, NULL);
  g_assert_cmpuint(g_variant_n_children(rows), ==, 1);
  g_autoptr(GVariant) row = g_variant_get_child_value(rows, 0);
  guint64 expires = 0; g_assert_true(g_variant_lookup(row, "expires-at", "t", &expires));
  g_assert_cmpuint(expires, ==, 1700000001);
  guint64 revision = signer_permissions_revision(permissions);
  g_assert_true(signer_permissions_revision_is_current(permissions, revision));
  g_autoptr(SignerGateHandle) hq = submit(s, &who, "queued", SIGNER_GATE_PING, NULL, NULL, &queued);
  g_assert_cmpuint(w.pending->len, ==, 1); g_assert_cmpuint(queued.count, ==, 0);
  g_mutex_lock(&barrier.lock); g_assert_cmpuint(barrier.executions, ==, 1); g_mutex_unlock(&barrier.lock);
  /* Freeze the live grant through durable I/O and queue admission, then cross
   * its exact absolute expiry before dispatch. No policy mutation or timer. */
  g_atomic_int_set(&clock_offset, G_USEC_PER_SEC);
  g_assert_cmpuint(signer_permissions_revision(permissions), ==, revision);
  g_assert_false(signer_permissions_revision_is_current(permissions, revision));
  g_mutex_lock(&barrier.lock); barrier.release = TRUE; g_cond_signal(&barrier.cond); g_mutex_unlock(&barrier.lock);
  wait_count(&queued.count, 1);
  g_assert_cmpstr(queued.error, ==, ORG_NOSTR_SIGNER_ERR_CANCELLED); g_assert_null(queued.result);
  g_autoptr(SignerGateHandle) hs = submit(s, &who, "sentinel", SIGNER_GATE_CONNECT, NULL, NULL, &sentinel);
  wait_prompts(&w, 2); signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &last);
  wait_count(&sentinel.count, 1); wait_count(&last.count, 1);
  g_mutex_lock(&barrier.lock); g_assert_cmpuint(barrier.executions, ==, 2); g_mutex_unlock(&barrier.lock);
  reply_clear(&blocker); reply_clear(&queued); reply_clear(&sentinel);
  signer_approval_service_test_after_backend(s, NULL, NULL); stop(s, &w);
  g_mutex_clear(&barrier.lock); g_cond_clear(&barrier.cond);
}
static void test_pause_after_backend(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Barrier barrier = {0}; g_mutex_init(&barrier.lock); g_cond_init(&barrier.cond);
  signer_approval_service_test_after_backend(s, after_backend, &barrier);
  Reply crypto = {0}; Decision d = {0};
  g_autoptr(SignerGateHandle) h = submit(s, &who, "crypto", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":1,\"tags\":[],\"content\":\"delayed result\"}", NULL, &crypto);
  wait_prompts(&w, 1);
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, TRUE, 0, decided, &d);
  g_mutex_lock(&barrier.lock);
  gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;
  while (!barrier.ready) g_assert_true(g_cond_wait_until(&barrier.cond, &barrier.lock, deadline));
  g_mutex_unlock(&barrier.lock);
  /* Cryptography returned, but transport hasn't received anything. */
  g_assert_cmpuint(crypto.count, ==, 0);
  signer_approval_service_set_paused(s, TRUE); signer_approval_service_set_paused(s, FALSE);
  g_assert_cmpstr(crypto.error, ==, ORG_NOSTR_SIGNER_ERR_PAUSED); g_assert_null(crypto.result); g_assert_false(d.ok);
  g_mutex_lock(&barrier.lock); barrier.release = TRUE; g_cond_signal(&barrier.cond); g_mutex_unlock(&barrier.lock);
  signer_approval_service_test_after_backend(s, NULL, NULL);
  /* A subsequent serialized job is the barrier that proves the old worker
   * returned; its old-generation result must never resurrect a reply/grant. */
  Reply next = {0}; Decision e = {0};
  g_autoptr(SignerGateHandle) hn = submit(s, &who, "next", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &next);
  wait_prompts(&w, 2); signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &e);
  wait_count(&next.count, 1); wait_count(&e.count, 1);
  g_assert_cmpuint(crypto.count, ==, 1);
  g_autoptr(GVariant) grants = signer_approval_service_list_grants(s);
  for (gsize i = 0; i < g_variant_n_children(grants); i++) {
    GVariant *row = g_variant_get_child_value(grants, i);
    const gchar *kind = NULL; g_variant_get_child(row, 0, "&s", &kind);
    g_assert_cmpstr(kind, !=, "event"); g_variant_unref(row);
  }
  reply_clear(&crypto); reply_clear(&next); stop(s, &w);
  g_mutex_clear(&barrier.lock); g_cond_clear(&barrier.cond);
}
#endif
static void test_scoped_remember_and_revoke(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  g_autofree gchar *note = g_strdup_printf("{\"kind\":%d,\"tags\":[],\"content\":\"note\"}", NOSTR_KIND_TEXT_NOTE);
  g_autofree gchar *reaction = g_strdup_printf("{\"kind\":%d,\"tags\":[],\"content\":\"+\"}", NOSTR_KIND_REACTION);
  Reply first = {0}, repeat = {0}, other = {0}, after_revoke = {0}; Decision d = {0}, e = {0};
  g_autoptr(SignerGateHandle) h1 = submit(s, &who, "first", SIGNER_GATE_SIGN_EVENT, note, NULL, &first);
  wait_prompts(&w, 1);
  const gchar *identity = NULL; g_assert_true(g_variant_lookup(w.pending->pdata[0], "identity", "&s", &identity));
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, TRUE, 600, decided, &d);
  wait_count(&first.count, 1); g_assert_nonnull(first.result); g_assert_true(d.ok);
  g_autoptr(GVariant) legacy = signer_approval_service_list_grants(s);
  g_assert_cmpuint(g_variant_n_children(legacy), ==, 0);
  g_autoptr(GVariant) rows = signer_permissions_list(signer_approval_service_permissions(s), who.principal, NULL);
  g_assert_cmpuint(g_variant_n_children(rows), ==, 1);
  g_autoptr(GVariant) row = g_variant_get_child_value(rows, 0); gint kind;
  g_assert_true(g_variant_lookup(row, "event-kind", "i", &kind)); g_assert_cmpint(kind, ==, NOSTR_KIND_TEXT_NOTE);
  g_autoptr(SignerGateHandle) h2 = submit(s, &who, "repeat", SIGNER_GATE_SIGN_EVENT, note, NULL, &repeat);
  wait_count(&repeat.count, 1); g_assert_nonnull(repeat.result); g_assert_cmpuint(w.pending->len, ==, 1);
  g_autoptr(SignerGateHandle) h3 = submit(s, &who, "other", SIGNER_GATE_SIGN_EVENT, reaction, NULL, &other);
  wait_prompts(&w, 2); signer_approval_service_decide(s, request_id(&w, 1), FALSE, TRUE, 600, decided, &e);
  g_assert_cmpstr(other.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL); g_assert_true(e.ok);
  gboolean removed = FALSE;
  g_assert_true(signer_approval_service_revoke_grant(s, "event", who.principal, identity, &removed)); g_assert_true(removed);
  g_autoptr(SignerGateHandle) h4 = submit(s, &who, "after-revoke", SIGNER_GATE_SIGN_EVENT, note, NULL, &after_revoke);
  wait_prompts(&w, 3); signer_gate_cancel(h4);
  reply_clear(&first); reply_clear(&repeat); reply_clear(&other); reply_clear(&after_revoke); stop(s, &w);
}
static void test_remember_write_failure(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Reply result = {0}; Decision d = {0};
  g_autofree gchar *note = g_strdup_printf("{\"kind\":%d,\"tags\":[],\"content\":\"not delivered\"}", NOSTR_KIND_TEXT_NOTE);
  g_autoptr(SignerGateHandle) h = submit(s, &who, "failure", SIGNER_GATE_SIGN_EVENT, note, NULL, &result);
  wait_prompts(&w, 1);
  /* Real atomic-write failure, not a parser/load failure: cap file growth
   * only after successful policy load and restore the process limit afterwards. */
  struct rlimit original, limited;
  g_assert_cmpint(getrlimit(RLIMIT_FSIZE, &original), ==, 0); limited = original; limited.rlim_cur = 1;
  void (*handler)(int) = signal(SIGXFSZ, SIG_IGN);
  g_assert_cmpint(setrlimit(RLIMIT_FSIZE, &limited), ==, 0);
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, TRUE, 600, decided, &d);
  wait_count(&result.count, 1); wait_count(&d.count, 1);
  g_assert_cmpint(setrlimit(RLIMIT_FSIZE, &original), ==, 0); signal(SIGXFSZ, handler);
  g_assert_cmpstr(result.error, ==, ORG_NOSTR_SIGNER_ERR_INTERNAL); g_assert_null(result.result); g_assert_false(d.ok);
  g_autoptr(GVariant) rows = signer_permissions_list(signer_approval_service_permissions(s), who.principal, NULL);
  g_assert_nonnull(rows); g_assert_cmpuint(g_variant_n_children(rows), ==, 0);
  reply_clear(&result); stop(s, &w);
}
/* G18: a Groundhog-shaped client declares its whole set once; one review
 * covers join/message/DM/AUTH/lists; concurrent covered requests wait for that
 * review instead of prompting; undeclared kinds raise one extension review. */
static const gchar GROUNDHOG_SET[] =
  "sign_event:1,sign_event:5,sign_event:6,sign_event:7,sign_event:9,sign_event:13,sign_event:16,"
  "sign_event:450,sign_event:1621,sign_event:9000,sign_event:9001,sign_event:9002,sign_event:9005,"
  "sign_event:9007,sign_event:9009,sign_event:9021,sign_event:9022,sign_event:10002,sign_event:10009,"
  "sign_event:10050,sign_event:22242,sign_event:24242,sign_event:27001,sign_event:30443,"
  "nip04_decrypt,nip44_encrypt,nip44_decrypt";
#define GROUNDHOG_SET_COUNT 27
static gchar *event_of_kind(gint kind) {
  if (kind == NOSTR_KIND_CLIENT_AUTHENTICATION)
    return g_strdup_printf("{\"kind\":22242,\"created_at\":%" G_GINT64_FORMAT ",\"tags\":[[\"relay\",\"wss://nos.lol\"],[\"challenge\",\"c-%d\"]],\"content\":\"\"}",
        g_get_real_time() / G_USEC_PER_SEC, g_random_int());
  return g_strdup_printf("{\"kind\":%d,\"tags\":[[\"h\",\"group\"]],\"content\":\"%d\"}", kind, g_random_int());
}
static void settle(guint ms) {
  gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < until) g_main_context_iteration(NULL, FALSE);
}
static GVariant *declared_result(Reply *r) {
  g_assert_null(r->error); g_assert_nonnull(r->result);
  GVariant *dict = g_variant_parse(G_VARIANT_TYPE("a{sv}"), r->result, NULL, NULL, NULL);
  g_assert_nonnull(dict); return dict;
}
static guint declared_count(GVariant *dict, const gchar *key) {
  g_autoptr(GVariant) list = g_variant_lookup_value(dict, key, G_VARIANT_TYPE("aa{sv}"));
  g_assert_nonnull(list); return (guint)g_variant_n_children(list);
}
static gboolean trust_routine(const gchar *principal, const gchar *mode, gpointer data, GError **error) {
  (void)principal; (void)error;
  g_assert_cmpstr(mode, ==, "trust-routine"); *(SignerTrustTier *)data = SIGNER_TRUST_FULL; return TRUE;
}
static const gchar *resolved_npub(SignerApprovalService *s, SignerCaller *who, Watch *w) {
  /* Resolve the fixture identity once through a request that is then denied. */
  Reply probe = {0}; Decision no = {0};
  g_autofree gchar *json = event_of_kind(NOSTR_KIND_TEXT_NOTE);
  g_autoptr(SignerGateHandle) h = submit(s, who, "probe", SIGNER_GATE_SIGN_EVENT, json, NULL, &probe);
  wait_prompts(w, w->pending->len + 1);
  const gchar *npub = NULL;
  g_assert_true(g_variant_lookup(w->pending->pdata[w->pending->len - 1], "identity", "&s", &npub));
  signer_approval_service_decide(s, request_id(w, w->pending->len - 1), FALSE, FALSE, 0, decided, &no);
  wait_count(&probe.count, 1); reply_clear(&probe); g_free(no.error);
  return npub; /* owned by the retained snapshot */
}
static void test_declared_set_lifecycle(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  SignerPermissions *permissions = signer_approval_service_permissions(s);
  Reply declare = {0}, join = {0}, encrypt = {0}; Decision bad = {0}, ok = {0};
  g_autofree gchar *join_event = event_of_kind(NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST);
  /* An explicit block that predates the declaration (F1): it is shown as
   * denied in the one review and survives the approval of the set. */
  const gchar *pinned = resolved_npub(s, &who, &w);
  g_assert_true(signer_permissions_remember(permissions, who.principal, pinned, "event", 1621, FALSE, 0, NULL));
  g_autoptr(SignerGateHandle) hd = submit(s, &who, "declare", SIGNER_GATE_REQUEST_PERMISSIONS, GROUNDHOG_SET, NULL, &declare);
  wait_prompts(&w, 2);
  g_autoptr(GVariant) info = signer_approval_service_info(s, request_id(&w, 1));
  const gchar *operation = NULL, *npub = NULL; gboolean rememberable = FALSE, routine = FALSE, extends = TRUE;
  g_assert_true(g_variant_lookup(info, "operation", "&s", &operation)); g_assert_cmpstr(operation, ==, "permissions");
  g_assert_true(g_variant_lookup(info, "identity", "&s", &npub)); g_assert_true(g_str_has_prefix(npub, "npub1"));
  g_assert_cmpstr(npub, ==, pinned);
  g_assert_true(g_variant_lookup(info, "rememberable", "b", &rememberable)); g_assert_true(rememberable);
  g_assert_true(g_variant_lookup(info, "routine_trust_available", "b", &routine)); g_assert_true(routine);
  g_assert_true(g_variant_lookup(info, "declared_set", "b", &extends)); g_assert_false(extends);
  g_autoptr(GVariant) summary = g_variant_lookup_value(info, "event_summary", G_VARIANT_TYPE_VARDICT);
  g_autoptr(GVariant) declared = g_variant_lookup_value(summary, "declared_permissions", G_VARIANT_TYPE("aa{sv}"));
  g_assert_cmpuint(g_variant_n_children(declared), ==, GROUNDHOG_SET_COUNT);
  guint shown_denied = 0, any_relay = 0;
  for (gsize i = 0; i < g_variant_n_children(declared); i++) {
    g_autoptr(GVariant) entry = g_variant_get_child_value(declared, i); const gchar *state = NULL, *type = NULL, *relay = NULL; guint32 kind = 0;
    g_assert_true(g_variant_lookup(entry, "state", "&s", &state));
    g_assert_true(g_variant_lookup(entry, "type", "&s", &type));
    g_variant_lookup(entry, "kind", "u", &kind);
    if (kind == 1621) { g_assert_cmpstr(state, ==, "denied"); shown_denied++; }
    else g_assert_cmpstr(state, ==, "requested");
    if (g_variant_lookup(entry, "relay", "&s", &relay)) { g_assert_cmpuint(kind, ==, NOSTR_KIND_CLIENT_AUTHENTICATION); g_assert_cmpstr(relay, ==, "*"); any_relay++; }
  }
  g_assert_cmpuint(shown_denied, ==, 1); g_assert_cmpuint(any_relay, ==, 1);
  /* Covered requests arriving during the review wait silently behind it. */
  g_autoptr(SignerGateHandle) hj = submit(s, &who, "join", SIGNER_GATE_SIGN_EVENT, join_event, NULL, &join);
  g_autoptr(SignerGateHandle) he = submit(s, &who, "encrypt", SIGNER_GATE_NIP44_ENCRYPT, "hello group", PEER, &encrypt);
  settle(400);
  g_assert_cmpuint(w.pending->len, ==, 2); g_assert_cmpuint(join.count, ==, 0); g_assert_cmpuint(encrypt.count, ==, 0);
  g_assert_cmpuint(signer_approval_service_pending_count(s), ==, 3);
  /* A declared set is never "once" or 24 h. */
  signer_approval_service_decide_mode(s, request_id(&w, 1), "allow-once", decided, &bad);
  g_assert_cmpuint(bad.count, ==, 1); g_assert_false(bad.ok); g_assert_cmpstr(bad.error, ==, ORG_NOSTR_SIGNER_ERR_INVALID_INPUT);
  signer_approval_service_decide_mode(s, request_id(&w, 1), "allow", decided, &ok);
  wait_count(&declare.count, 1); wait_count(&ok.count, 1); g_assert_true(ok.ok);
  g_autoptr(GVariant) result = declared_result(&declare);
  const gchar *granted_to = NULL; g_assert_true(g_variant_lookup(result, "identity", "&s", &granted_to));
  g_assert_cmpstr(granted_to, ==, npub);
  g_assert_cmpuint(declared_count(result, "granted"), ==, GROUNDHOG_SET_COUNT - 1);
  g_assert_cmpuint(declared_count(result, "denied"), ==, 1);
  g_assert_true(signer_permissions_has_declared(permissions, who.principal, npub));
  g_assert_cmpint(signer_permissions_evaluate(permissions, who.principal, npub, "event", 1621, FALSE, NULL), ==, SIGNER_PERMISSION_DENY);
  wait_count(&join.count, 1); wait_count(&encrypt.count, 1);
  g_assert_null(join.error); g_assert_nonnull(join.result); g_assert_null(encrypt.error); g_assert_nonnull(encrypt.result);
  g_assert_cmpuint(w.pending->len, ==, 2);
  /* The whole Groundhog lifecycle without another prompt: group message, seal,
   * AUTH at two relays, relay/inbox lists, deletion, custom kinds, decrypt. */
  const gint kinds[] = {NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE, NOSTR_KIND_SEAL, NOSTR_KIND_CLIENT_AUTHENTICATION,
      NOSTR_KIND_RELAY_LIST_METADATA, NOSTR_KIND_DM_RELAY_LIST, NOSTR_KIND_DELETION, NOSTR_KIND_SIMPLE_GROUP_LIST, 30443, 27001};
  for (guint i = 0; i < G_N_ELEMENTS(kinds); i++) {
    Reply r = {0}; g_autofree gchar *json = event_of_kind(kinds[i]);
    g_autofree gchar *connection = g_strdup_printf("covered-%u", i);
    g_autoptr(SignerGateHandle) h = submit(s, &who, connection, SIGNER_GATE_SIGN_EVENT, json, NULL, &r);
    wait_count(&r.count, 1);
    if (r.error) g_test_message("kind %d: %s", kinds[i], r.error);
    g_assert_null(r.error); g_assert_nonnull(r.result); g_assert_cmpuint(w.pending->len, ==, 2); reply_clear(&r);
  }
  {
    /* The pre-existing block still wins at evaluation, without a prompt. */
    Reply blocked_kind = {0}; g_autofree gchar *issue = event_of_kind(1621);
    g_autoptr(SignerGateHandle) hb = submit(s, &who, "issue", SIGNER_GATE_SIGN_EVENT, issue, NULL, &blocked_kind);
    wait_count(&blocked_kind.count, 1); g_assert_cmpstr(blocked_kind.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL);
    g_assert_cmpuint(w.pending->len, ==, 2); reply_clear(&blocked_kind);
  }
  {
    Reply other_relay = {0}, decrypt = {0};
    g_autofree gchar *auth = g_strdup_printf("{\"kind\":22242,\"created_at\":%" G_GINT64_FORMAT ",\"tags\":[[\"relay\",\"wss://relay.nostr.band\"],[\"challenge\",\"other\"]],\"content\":\"\"}", g_get_real_time() / G_USEC_PER_SEC);
    g_autoptr(SignerGateHandle) ha = submit(s, &who, "auth-other", SIGNER_GATE_SIGN_EVENT, auth, NULL, &other_relay);
    wait_count(&other_relay.count, 1); g_assert_null(other_relay.error); g_assert_nonnull(other_relay.result);
    g_autoptr(SignerGateHandle) hx = submit(s, &who, "decrypt", SIGNER_GATE_NIP44_DECRYPT, encrypt.result, PEER, &decrypt);
    wait_count(&decrypt.count, 1); g_assert_cmpstr(decrypt.result, ==, "hello group");
    g_assert_cmpuint(w.pending->len, ==, 2); reply_clear(&other_relay); reply_clear(&decrypt);
  }
  /* An undeclared kind raises exactly one extension review, flagged as such;
   * a second event of that kind waits for the same review (F6). */
  Reply comment = {0}, comment_too = {0}; Decision once = {0};
  g_autofree gchar *comment_event = event_of_kind(NOSTR_KIND_COMMENT);
  g_autofree gchar *comment_event_too = event_of_kind(NOSTR_KIND_COMMENT);
  g_autoptr(SignerGateHandle) hc = submit(s, &who, "comment", SIGNER_GATE_SIGN_EVENT, comment_event, NULL, &comment);
  wait_prompts(&w, 3);
  g_autoptr(SignerGateHandle) hc2 = submit(s, &who, "comment-too", SIGNER_GATE_SIGN_EVENT, comment_event_too, NULL, &comment_too);
  settle(300);
  g_assert_cmpuint(w.pending->len, ==, 3); g_assert_cmpuint(comment_too.count, ==, 0);
  g_autoptr(GVariant) extension = signer_approval_service_info(s, request_id(&w, 2));
  g_assert_true(g_variant_lookup(extension, "declared_set", "b", &extends)); g_assert_true(extends);
  /* A one-time answer covers only its own event: the second then asks once. */
  signer_approval_service_decide(s, request_id(&w, 2), TRUE, FALSE, 0, decided, &once);
  wait_count(&comment.count, 1); g_assert_nonnull(comment.result);
  wait_prompts(&w, 4); g_assert_cmpuint(comment_too.count, ==, 0);
  Decision lasting = {0};
  signer_approval_service_decide_mode(s, request_id(&w, 3), "allow", decided, &lasting);
  wait_count(&comment_too.count, 1); g_assert_nonnull(comment_too.result); g_assert_true(lasting.ok);
  /* Re-declaring a covered set never prompts; an explicit block is reported, not re-asked. */
  Reply again = {0};
  g_autoptr(SignerGateHandle) hr = submit(s, &who, "again", SIGNER_GATE_REQUEST_PERMISSIONS, GROUNDHOG_SET, NULL, &again);
  wait_count(&again.count, 1); g_autoptr(GVariant) covered = declared_result(&again);
  g_assert_cmpuint(declared_count(covered, "granted"), ==, GROUNDHOG_SET_COUNT - 1); g_assert_cmpuint(w.pending->len, ==, 4);
  g_assert_true(signer_permissions_remember(permissions, who.principal, npub, "event", NOSTR_KIND_SIMPLE_GROUP_LEAVE_REQUEST, FALSE, 0, NULL));
  Reply blocked = {0};
  g_autoptr(SignerGateHandle) hb = submit(s, &who, "blocked", SIGNER_GATE_REQUEST_PERMISSIONS, GROUNDHOG_SET, NULL, &blocked);
  wait_count(&blocked.count, 1); g_autoptr(GVariant) partial = declared_result(&blocked);
  g_assert_cmpuint(declared_count(partial, "granted"), ==, GROUNDHOG_SET_COUNT - 2);
  g_assert_cmpuint(declared_count(partial, "denied"), ==, 2); g_assert_cmpuint(w.pending->len, ==, 4);
  g_assert_cmpint(signer_permissions_evaluate(permissions, who.principal, npub, "event", NOSTR_KIND_SIMPLE_GROUP_LEAVE_REQUEST, FALSE, NULL), ==, SIGNER_PERMISSION_DENY);
  /* Malformed or unidentified declarations fail before any prompt. */
  Reply invalid = {0}, anonymous = {0};
  g_autoptr(SignerGateHandle) hi = submit(s, &who, "invalid", SIGNER_GATE_REQUEST_PERMISSIONS, "sign_event:1,switch_relays", NULL, &invalid);
  g_assert_cmpstr(invalid.error, ==, ORG_NOSTR_SIGNER_ERR_INVALID_INPUT);
  SignerCaller nobody = {.kind=SIGNER_CALLER_UNKNOWN, .principal=NULL, .sender="anon", .same_uid=TRUE};
  g_autoptr(SignerGateHandle) hn = submit(s, &nobody, "anon", SIGNER_GATE_REQUEST_PERMISSIONS, "sign_event:1", NULL, &anonymous);
  wait_count(&anonymous.count, 1); g_assert_cmpstr(anonymous.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL);
  g_assert_cmpuint(w.pending->len, ==, 4);
  /* Routine trust on a declared set also grants its custom kinds. */
  SignerCaller other = {.kind=SIGNER_CALLER_EXE, .principal="exe:/test/other-client", .sender="other", .same_uid=TRUE};
  SignerTrustTier tier = SIGNER_TRUST_LOW;
  signer_permissions_set_trust_lookup(permissions, full_trust, &tier);
  signer_approval_service_set_trust_decision(s, trust_routine, &tier);
  Reply trusted = {0}; Decision trust = {0};
  g_autoptr(SignerGateHandle) ht = submit(s, &other, "trust", SIGNER_GATE_REQUEST_PERMISSIONS, "sign_event:27001,sign_event:13", NULL, &trusted);
  wait_prompts(&w, 5);
  signer_approval_service_decide_mode(s, request_id(&w, 4), "trust-routine", decided, &trust);
  wait_count(&trusted.count, 1); wait_count(&trust.count, 1); g_assert_true(trust.ok);
  g_assert_cmpint(tier, ==, SIGNER_TRUST_FULL);
  g_autoptr(GVariant) trusted_result = declared_result(&trusted);
  g_assert_cmpuint(declared_count(trusted_result, "granted"), ==, 2);
  g_assert_cmpint(signer_permissions_evaluate(permissions, other.principal, npub, "event", 27001, FALSE, NULL), ==, SIGNER_PERMISSION_ALLOW);
  signer_approval_service_set_trust_decision(s, NULL, NULL); signer_permissions_set_trust_lookup(permissions, NULL, NULL);
  reply_clear(&declare); reply_clear(&join); reply_clear(&encrypt); reply_clear(&comment); reply_clear(&comment_too); reply_clear(&again);
  reply_clear(&blocked); reply_clear(&invalid); reply_clear(&anonymous); reply_clear(&trusted);
  g_free(bad.error); g_free(ok.error); g_free(once.error); g_free(lasting.error); g_free(trust.error);
  stop(s, &w);
}
/* F3: a denied declaration answers for every request that waited on it. */
static void test_declared_set_denied(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  SignerPermissions *permissions = signer_approval_service_permissions(s);
  Reply declare = {0}, join = {0}, seal = {0}; Decision no = {0};
  g_autofree gchar *join_event = event_of_kind(NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST);
  g_autofree gchar *seal_event = event_of_kind(NOSTR_KIND_SEAL);
  g_autoptr(SignerGateHandle) hd = submit(s, &who, "declare", SIGNER_GATE_REQUEST_PERMISSIONS, GROUNDHOG_SET, NULL, &declare);
  wait_prompts(&w, 1);
  g_autoptr(SignerGateHandle) hj = submit(s, &who, "join", SIGNER_GATE_SIGN_EVENT, join_event, NULL, &join);
  g_autoptr(SignerGateHandle) hs = submit(s, &who, "seal", SIGNER_GATE_SIGN_EVENT, seal_event, NULL, &seal);
  settle(400);
  g_assert_cmpuint(w.pending->len, ==, 1); g_assert_cmpuint(signer_approval_service_pending_count(s), ==, 3);
  const gchar *npub = NULL; g_assert_true(g_variant_lookup(w.pending->pdata[0], "identity", "&s", &npub));
  signer_approval_service_decide_mode(s, request_id(&w, 0), "deny-once", decided, &no);
  wait_count(&declare.count, 1); wait_count(&join.count, 1); wait_count(&seal.count, 1);
  g_assert_true(no.ok);
  g_assert_cmpstr(declare.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL);
  g_assert_cmpstr(join.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL); g_assert_cmpstr(seal.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL);
  settle(300);
  g_assert_cmpuint(w.pending->len, ==, 1); /* no per-kind reviews followed the denial */
  g_assert_cmpuint(signer_approval_service_pending_count(s), ==, 0);
  g_assert_false(signer_permissions_has_declared(permissions, who.principal, npub));
  g_autoptr(GVariant) rows = signer_permissions_list(permissions, who.principal, NULL);
  g_assert_cmpuint(g_variant_n_children(rows), ==, 0); /* denial writes nothing */
  /* The app may ask again later: the next declaration is a fresh review. */
  Reply later = {0};
  g_autoptr(SignerGateHandle) hl = submit(s, &who, "later", SIGNER_GATE_REQUEST_PERMISSIONS, GROUNDHOG_SET, NULL, &later);
  wait_prompts(&w, 2); signer_gate_cancel(hl);
  reply_clear(&declare); reply_clear(&join); reply_clear(&seal); reply_clear(&later); g_free(no.error);
  stop(s, &w);
}
/* F1: explicit pairing consent grants the perms as a declared set, but an
 * explicit block of one of them is kept and shown, never replaced. */
static void test_pairing_keeps_deny(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w);
  SignerPermissions *permissions = signer_approval_service_permissions(s);
  g_autoptr(SignerCaller) who = signer_caller_for_nip46(PEER);
  SignerCaller local = local_caller();
  const gchar *npub = resolved_npub(s, &local, &w);
  g_assert_true(signer_permissions_remember(permissions, who->principal, npub, "event", NOSTR_KIND_SEAL, FALSE, 0, NULL));
  SignerGateContext context = {.transport=SIGNER_TRANSPORT_NIP46};
  Reply result = {0}; Decision pair = {0};
  g_autoptr(SignerGateHandle) handle = signer_approval_service_submit(s, who, who->principal, SIGNER_GATE_CONNECT,
      "sign_event:1,sign_event:13,sign_event:22242,nip44_encrypt", NULL, "", &context, reply, &result);
  wait_prompts(&w, 2);
  g_autoptr(GVariant) info = signer_approval_service_info(s, request_id(&w, 1));
  g_autoptr(GVariant) summary = g_variant_lookup_value(info, "event_summary", G_VARIANT_TYPE_VARDICT);
  gboolean on_pairing = FALSE; g_assert_true(g_variant_lookup(summary, "granted_on_pairing", "b", &on_pairing)); g_assert_true(on_pairing);
  g_autoptr(GVariant) declared = g_variant_lookup_value(summary, "declared_permissions", G_VARIANT_TYPE("aa{sv}"));
  g_assert_nonnull(declared); g_assert_cmpuint(g_variant_n_children(declared), ==, 4);
  guint denied = 0, requested = 0, any_relay = 0;
  for (gsize i = 0; i < g_variant_n_children(declared); i++) {
    g_autoptr(GVariant) entry = g_variant_get_child_value(declared, i); const gchar *state = NULL, *relay = NULL; guint32 kind = 0;
    g_variant_lookup(entry, "state", "&s", &state); g_variant_lookup(entry, "kind", "u", &kind);
    if (!strcmp(state, "denied")) { denied++; g_assert_cmpuint(kind, ==, NOSTR_KIND_SEAL); } else requested++;
    if (g_variant_lookup(entry, "relay", "&s", &relay)) { any_relay++; g_assert_cmpstr(relay, ==, "*"); }
  }
  g_assert_cmpuint(denied, ==, 1); g_assert_cmpuint(requested, ==, 3); g_assert_cmpuint(any_relay, ==, 1);
  signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &pair);
  wait_count(&result.count, 1); g_assert_null(result.error); g_assert_cmpstr(result.result, ==, "ack");
  g_assert_cmpint(signer_permissions_evaluate(permissions, who->principal, npub, "event", NOSTR_KIND_TEXT_NOTE, FALSE, NULL), ==, SIGNER_PERMISSION_ALLOW);
  g_assert_cmpint(signer_permissions_evaluate(permissions, who->principal, npub, "nip44_encrypt", -1, FALSE, NULL), ==, SIGNER_PERMISSION_ALLOW);
  g_assert_cmpint(signer_permissions_evaluate_scoped(permissions, who->principal, npub, "event", NOSTR_KIND_CLIENT_AUTHENTICATION, "wss://nos.lol", FALSE, NULL), ==, SIGNER_PERMISSION_ALLOW);
  g_assert_cmpint(signer_permissions_evaluate(permissions, who->principal, npub, "event", NOSTR_KIND_SEAL, FALSE, NULL), ==, SIGNER_PERMISSION_DENY);
  g_autoptr(GVariant) rows = signer_permissions_list(permissions, who->principal, NULL);
  guint deny_rows = 0, declared_rows = 0;
  for (gsize i = 0; i < g_variant_n_children(rows); i++) {
    g_autoptr(GVariant) row = g_variant_get_child_value(rows, i); const gchar *decision = NULL, *source = NULL; gint kind = -1;
    g_variant_lookup(row, "decision", "&s", &decision); g_variant_lookup(row, "event-kind", "i", &kind);
    if (!strcmp(decision, "deny")) { deny_rows++; g_assert_cmpint(kind, ==, NOSTR_KIND_SEAL); }
    if (g_variant_lookup(row, "source", "&s", &source) && !strcmp(source, "declared")) declared_rows++;
  }
  g_assert_cmpuint(deny_rows, ==, 1); g_assert_cmpuint(declared_rows, ==, 3);
  reply_clear(&result); g_free(pair.error); stop(s, &w);
}
/* F5: a declared get_relays covers the identity-less GetRelays entrypoint. */
static void test_declared_get_relays(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Reply declare = {0}, relays = {0}; Decision ok = {0};
  g_autoptr(SignerGateHandle) hd = submit(s, &who, "declare", SIGNER_GATE_REQUEST_PERMISSIONS, "get_relays,sign_event:1", NULL, &declare);
  wait_prompts(&w, 1);
  /* While the review is open, the identity-less call waits on it too. */
  g_autoptr(SignerGateHandle) hw = submit(s, &who, "relays-waiting", SIGNER_GATE_GET_RELAYS, NULL, NULL, &relays);
  settle(300); g_assert_cmpuint(w.pending->len, ==, 1); g_assert_cmpuint(relays.count, ==, 0);
  signer_approval_service_decide_mode(s, request_id(&w, 0), "allow", decided, &ok);
  wait_count(&declare.count, 1); g_autoptr(GVariant) result = declared_result(&declare);
  g_assert_cmpuint(declared_count(result, "granted"), ==, 2);
  wait_count(&relays.count, 1);
  /* The fixture has no relay configuration: a backend NotFound, not a prompt. */
  g_assert_cmpstr(relays.error, !=, ORG_NOSTR_SIGNER_ERR_APPROVAL); g_assert_cmpuint(w.pending->len, ==, 1);
  Reply again = {0};
  g_autoptr(SignerGateHandle) ha = submit(s, &who, "relays-again", SIGNER_GATE_GET_RELAYS, NULL, NULL, &again);
  wait_count(&again.count, 1); g_assert_cmpstr(again.error, !=, ORG_NOSTR_SIGNER_ERR_APPROVAL); g_assert_cmpuint(w.pending->len, ==, 1);
  reply_clear(&declare); reply_clear(&relays); reply_clear(&again); g_free(ok.error); stop(s, &w);
}
static gboolean block_app(const gchar *principal, const gchar *mode, gpointer data, GError **error) {
  (void)principal; (void)error;
  if (!strcmp(mode, "block-app")) *(SignerTrustTier *)data = SIGNER_TRUST_BLOCKED;
  else if (!strcmp(mode, "trust-routine")) *(SignerTrustTier *)data = SIGNER_TRUST_FULL;
  return TRUE;
}
/* F2: Block app retires the declared set; an unblock starts from nothing. */
static void test_block_app_retires_set(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  SignerPermissions *permissions = signer_approval_service_permissions(s);
  SignerTrustTier tier = SIGNER_TRUST_LOW;
  signer_permissions_set_trust_lookup(permissions, full_trust, &tier);
  signer_approval_service_set_trust_decision(s, block_app, &tier);
  Reply declare = {0}, comment = {0}; Decision ok = {0}, block = {0};
  g_autoptr(SignerGateHandle) hd = submit(s, &who, "declare", SIGNER_GATE_REQUEST_PERMISSIONS, GROUNDHOG_SET, NULL, &declare);
  wait_prompts(&w, 1);
  const gchar *npub = NULL; g_assert_true(g_variant_lookup(w.pending->pdata[0], "identity", "&s", &npub));
  signer_approval_service_decide_mode(s, request_id(&w, 0), "allow", decided, &ok);
  wait_count(&declare.count, 1); g_assert_true(signer_permissions_has_declared(permissions, who.principal, npub));
  g_assert_true(signer_permissions_remember(permissions, who.principal, npub, "event", NOSTR_KIND_REACTION, FALSE, 0, NULL));
  g_autofree gchar *comment_event = event_of_kind(NOSTR_KIND_COMMENT);
  g_autoptr(SignerGateHandle) hc = submit(s, &who, "comment", SIGNER_GATE_SIGN_EVENT, comment_event, NULL, &comment);
  wait_prompts(&w, 2);
  signer_approval_service_decide_mode(s, request_id(&w, 1), "block-app", decided, &block);
  wait_count(&comment.count, 1); g_assert_true(block.ok); g_assert_cmpstr(comment.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL);
  g_assert_cmpint(tier, ==, SIGNER_TRUST_BLOCKED);
  g_assert_false(signer_permissions_has_declared(permissions, who.principal, npub));
  g_autoptr(GVariant) rows = signer_permissions_list(permissions, who.principal, NULL);
  g_assert_cmpuint(g_variant_n_children(rows), ==, 1); /* only the explicit block remains */
  g_autoptr(GVariant) row = g_variant_get_child_value(rows, 0); const gchar *decision = NULL;
  g_assert_true(g_variant_lookup(row, "decision", "&s", &decision)); g_assert_cmpstr(decision, ==, "deny");
  /* Unblocked later: nothing declared survives, the set must be reviewed again. */
  tier = SIGNER_TRUST_LOW; signer_permissions_policy_changed(permissions);
  g_assert_cmpint(signer_permissions_evaluate(permissions, who.principal, npub, "event", NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST, FALSE, NULL), ==, SIGNER_PERMISSION_ASK);
  g_assert_cmpint(signer_permissions_evaluate(permissions, who.principal, npub, "event", NOSTR_KIND_REACTION, FALSE, NULL), ==, SIGNER_PERMISSION_DENY);
  Reply again = {0};
  g_autoptr(SignerGateHandle) ha = submit(s, &who, "again", SIGNER_GATE_REQUEST_PERMISSIONS, GROUNDHOG_SET, NULL, &again);
  wait_prompts(&w, 3); signer_gate_cancel(ha);
  signer_approval_service_set_trust_decision(s, NULL, NULL); signer_permissions_set_trust_lookup(permissions, NULL, NULL);
  reply_clear(&declare); reply_clear(&comment); reply_clear(&again); g_free(ok.error); g_free(block.error);
  stop(s, &w);
}
static void test_nip04_roundtrip(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Reply encrypted = {0}, decrypted = {0}; Decision a = {0}, b = {0};
  g_autoptr(SignerGateHandle) he = submit(s, &who, "encrypt", SIGNER_GATE_NIP04_ENCRYPT, "round trip", PEER, &encrypted);
  wait_prompts(&w, 1); signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &a);
  wait_count(&encrypted.count, 1); g_assert_null(encrypted.error); g_assert_nonnull(encrypted.result);
  g_autoptr(SignerGateHandle) hd = submit(s, &who, "decrypt", SIGNER_GATE_NIP04_DECRYPT, encrypted.result, PEER, &decrypted);
  wait_prompts(&w, 2); signer_approval_service_decide(s, request_id(&w, 1), TRUE, FALSE, 0, decided, &b);
  wait_count(&decrypted.count, 1); g_assert_cmpstr(decrypted.result, ==, "round trip");
  reply_clear(&encrypted); reply_clear(&decrypted); stop(s, &w);
}
static void test_validation_and_deadline(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Reply invalid = {0}, expired = {0};
  SignerGateContext context = {.transport=SIGNER_TRANSPORT_NIP46, .no_identity=TRUE};
  g_autoptr(SignerGateHandle) hi = signer_approval_service_submit(s, &who, "a", SIGNER_GATE_SIGN_EVENT,
      "{}", NULL, "", &context, reply, &invalid);
  g_assert_cmpstr(invalid.error, ==, ORG_NOSTR_SIGNER_ERR_INVALID_INPUT);
  context.deadline = g_get_monotonic_time() - 1;
  g_autoptr(SignerGateHandle) he = signer_approval_service_submit(s, &who, "b", SIGNER_GATE_PING,
      NULL, NULL, "", &context, reply, &expired);
  g_assert_cmpstr(expired.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL_TIMEOUT); g_assert_cmpuint(w.pending->len, ==, 0);
  reply_clear(&invalid); reply_clear(&expired); stop(s, &w);
}
static void test_metadata_and_revoke(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Reply zero = {0}, private = {0};
  g_autoptr(SignerGateHandle) hz = submit(s, &who, "zero", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":0,\"tags\":[],\"content\":\"profile\"}", NULL, &zero);
  g_autoptr(SignerGateHandle) hp = submit(s, &who, "private", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":4,\"tags\":[],\"content\":\"PRIVATE-CIPHERTEXT\"}", NULL, &private);
  wait_prompts(&w, 2);
  guint kind = 999;
  g_assert_true(g_variant_lookup(w.pending->pdata[0], "event_kind", "u", &kind)); g_assert_cmpuint(kind, ==, 0);
  GVariant *summary = g_variant_lookup_value(w.pending->pdata[1], "event_summary", G_VARIANT_TYPE_VARDICT);
  g_assert_nonnull(summary);
  gchar *dump = g_variant_print(summary, FALSE);
  g_assert_null(strstr(dump, "PRIVATE-CIPHERTEXT")); g_free(dump); g_variant_unref(summary);
  signer_approval_service_cancel_principal(s, who.principal);
  g_assert_cmpstr(zero.error, ==, ORG_NOSTR_SIGNER_ERR_CANCELLED);
  g_assert_cmpstr(private.error, ==, ORG_NOSTR_SIGNER_ERR_CANCELLED);
  Decision d = {0}; signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &d);
  g_assert_cmpstr(d.error, ==, ORG_NOSTR_SIGNER_ERR_NOT_FOUND); g_free(d.error);
  reply_clear(&zero); reply_clear(&private); stop(s, &w);
}
static void test_policy_recheck(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w); SignerCaller who = local_caller();
  Reply result = {0}; Decision decision = {0};
  g_autoptr(SignerGateHandle) h = submit(s, &who, "policy", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":1,\"tags\":[],\"content\":\"must not sign\"}", NULL, &result);
  wait_prompts(&w, 1);
  /* External v2 edit must be rechecked at admission; legacy is no longer authority. */
  g_autoptr(SignerPermissions) editor = signer_permissions_new(NULL);
  g_assert_true(signer_permissions_remember(editor, who.principal, "*", "event", -1, FALSE, 0, NULL));
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, TRUE, 0, decided, &decision);
  g_assert_cmpuint(decision.count, ==, 1); g_assert_false(decision.ok);
  g_assert_cmpstr(result.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL); g_assert_null(result.result);
  reply_clear(&result); stop(s, &w);
}
static void test_connect_scope_hints(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w);
  g_autoptr(SignerCaller) who = signer_caller_for_nip46(PEER);
  SignerGateContext context = {.transport=SIGNER_TRANSPORT_NIP46, .no_identity=TRUE};
  Reply result = {0}; Decision decision = {0};
  g_autoptr(SignerGateHandle) handle = signer_approval_service_submit(s, who, who->principal, SIGNER_GATE_CONNECT,
      "get_public_key,sign_event:1,nip44_encrypt,switch_relays,https://example.invalid/#not-authority,sign_event:65536",
      NULL, "", &context, reply, &result);
  wait_prompts(&w, 1);
  g_autoptr(GVariant) info = signer_approval_service_info(s, request_id(&w, 0));
  g_autoptr(GVariant) summary = g_variant_lookup_value(info, "event_summary", G_VARIANT_TYPE_VARDICT);
  g_autoptr(GVariant) hints = g_variant_lookup_value(summary, "requested_permissions_hint", G_VARIANT_TYPE("as"));
  g_assert_nonnull(hints);
  gsize count; const gchar **values = g_variant_get_strv(hints, &count);
  g_assert_cmpuint(count, ==, 3);
  g_assert_cmpstr(values[0], ==, "get_public_key"); g_assert_cmpstr(values[1], ==, "sign_event:1");
  g_assert_cmpstr(values[2], ==, "nip44_encrypt"); g_free(values);
  const gchar *source = NULL; g_assert_true(g_variant_lookup(summary, "requested_permissions_source", "&s", &source));
  g_assert_cmpstr(source, ==, "client-hints");
  gboolean rememberable = TRUE;
  g_assert_true(g_variant_lookup(info, "rememberable", "b", &rememberable)); g_assert_false(rememberable);
  signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &decision);
  wait_count(&result.count, 1); g_assert_null(result.error); g_assert_cmpstr(result.result, ==, "ack");
  g_assert_cmpint(signer_permissions_evaluate(signer_approval_service_permissions(s), who->principal, "*", "event", 1, FALSE, NULL), ==, SIGNER_PERMISSION_ASK);
  reply_clear(&result); g_free(decision.error); stop(s, &w);
}
static void test_remote_headless(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w);
  g_autoptr(SignerCaller) who = signer_caller_for_nip46(PEER);
  SignerGateContext context = {.transport=SIGNER_TRANSPORT_NIP46, .no_approval_ui=TRUE};
  /* Canonical public identity, no backend key: ASK is rejected before custody
   * resolution, rather than opening the keyring or summoning an approver. */
  g_unsetenv("NOSTR_SIGNER_SECKEY_HEX");
  Reply ask = {0};
  g_autoptr(SignerGateHandle) ha = signer_approval_service_submit(s, who, who->principal, SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":3,\"tags\":[],\"content\":\"headless review\"}", NULL, PEER, &context, reply, &ask);
  g_assert_cmpuint(ask.count, ==, 1); g_assert_cmpstr(ask.error, ==, ORG_NOSTR_SIGNER_ERR_NO_APPROVER);
  g_assert_cmpuint(w.pending->len, ==, 0);
  g_assert_true(signer_permissions_remember(signer_approval_service_permissions(s), who->principal, "*", "get_relays", -1, TRUE, 600, NULL));
  Reply configured = {0};
  g_autoptr(SignerGateHandle) hc = signer_approval_service_submit(s, who, who->principal, SIGNER_GATE_GET_RELAYS,
      "[\"wss://relay.example.org/\"]", NULL, "", &context, reply, &configured);
  wait_count(&configured.count, 1); g_assert_null(configured.error);
  g_assert_cmpstr(configured.result, ==, "[\"wss://relay.example.org\"]");
  g_assert_cmpuint(w.pending->len, ==, 0);
  reply_clear(&ask); reply_clear(&configured); stop(s, &w);
  g_setenv("NOSTR_SIGNER_SECKEY_HEX", KEY, TRUE);
}
static void test_headless_defaults(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w);
  gchar *exe = g_file_read_link("/proc/self/exe", NULL);
#ifdef __APPLE__
  if (!exe) exe = g_strdup(g_getenv("NIP55L_APPROVAL_TEST_EXE"));
#endif
  g_assert_nonnull(exe);
  GStatBuf st; g_assert_cmpint(g_stat(exe, &st), ==, 0);
  SignerCaller who = {.kind=SIGNER_CALLER_EXE, .same_uid=TRUE, .exe=exe,
    .exe_dev=st.st_dev, .exe_ino=st.st_ino, .principal="exe:/test/headless", .sender="default"};
  g_autofree gchar *defaults = g_strdup_printf("get_public_key,get_relays@%s+nip44_decrypt@%s", exe, exe);
  g_setenv("NOSTR_SIGNER_TEST_DEFAULT_GRANTS", defaults, TRUE);
  Reply pubkey = {0};
  g_autoptr(SignerGateHandle) hp = submit(s, &who, "default", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &pubkey);
  wait_count(&pubkey.count, 1); g_assert_nonnull(pubkey.result); g_assert_cmpuint(w.pending->len, ==, 0);
  Reply relays = {0}, encrypt = {0}, decrypt = {0}; Decision enc = {0};
  g_autoptr(SignerGateHandle) hrel = submit(s, &who, "relays", SIGNER_GATE_GET_RELAYS, NULL, NULL, &relays);
  wait_count(&relays.count, 1); g_assert_cmpuint(w.pending->len, ==, 0);
  g_assert_cmpstr(relays.error, ==, ORG_NOSTR_SIGNER_ERR_NOT_FOUND); /* no configured relays, not a consent failure */
  g_autoptr(SignerGateHandle) henc = submit(s, &who, "encrypt", SIGNER_GATE_NIP44_ENCRYPT, "headless", PEER, &encrypt);
  wait_prompts(&w, 1); signer_approval_service_decide(s, request_id(&w, 0), TRUE, FALSE, 0, decided, &enc);
  wait_count(&encrypt.count, 1); g_assert_nonnull(encrypt.result);
  g_autoptr(SignerGateHandle) hdec = submit(s, &who, "decrypt", SIGNER_GATE_NIP44_DECRYPT, encrypt.result, PEER, &decrypt);
  wait_count(&decrypt.count, 1); g_assert_cmpstr(decrypt.result, ==, "headless"); g_assert_cmpuint(w.pending->len, ==, 1);
  Reply sign = {0};
  g_autoptr(SignerGateHandle) hsign = submit(s, &who, "sign", SIGNER_GATE_SIGN_EVENT,
      "{\"kind\":1,\"tags\":[],\"content\":\"not implicit\"}", NULL, &sign);
  wait_prompts(&w, 2); signer_gate_cancel(hsign);
  /* No default for remote callers, even if a bad adapter copied executable
   * attributes. No grant for signing, seal/convkey or encryption either. */
  who.kind = SIGNER_CALLER_NIP46;
  Reply remote = {0};
  g_autoptr(SignerGateHandle) hr = submit(s, &who, "remote", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &remote);
  wait_prompts(&w, 3); signer_gate_cancel(hr);
  g_assert_cmpstr(remote.error, ==, ORG_NOSTR_SIGNER_ERR_CANCELLED);
  who.kind = SIGNER_CALLER_EXE; who.exe_ino++;
  Reply wrong_inode = {0};
  g_autoptr(SignerGateHandle) hw = submit(s, &who, "wrong-inode", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &wrong_inode);
  wait_prompts(&w, 4); signer_gate_cancel(hw);
  who.exe_ino--; /* Explicit wildcard deny beats a specific allow and defaults. */
  g_autoptr(SignerPermissions) editor = signer_permissions_new(NULL);
  g_assert_true(signer_permissions_remember(editor, who.principal, pubkey.result, "get_public_key", -1, TRUE, 0, NULL));
  g_assert_true(signer_permissions_remember(editor, who.principal, "*", "get_public_key", -1, FALSE, 0, NULL));
  Reply denied = {0};
  g_autoptr(SignerGateHandle) hdeny = submit(s, &who, "denied", SIGNER_GATE_GET_PUBLIC_KEY, NULL, NULL, &denied);
  wait_count(&denied.count, 1); g_assert_cmpstr(denied.error, ==, ORG_NOSTR_SIGNER_ERR_APPROVAL);
  g_assert_cmpuint(w.pending->len, ==, 4);
  reply_clear(&pubkey); reply_clear(&remote); reply_clear(&wrong_inode); reply_clear(&relays);
  reply_clear(&encrypt); reply_clear(&decrypt); reply_clear(&sign); reply_clear(&denied);
  stop(s, &w); g_unsetenv("NOSTR_SIGNER_TEST_DEFAULT_GRANTS"); g_free(exe);
}
static GVariant *event_summary(SignerApprovalService *s, Watch *w, guint32 kind,
                               const gchar *tags, const gchar *content) {
  guint index = w->pending->len;
  g_autofree gchar *json = g_strdup_printf("{\"kind\":%u,\"created_at\":%" G_GINT64_FORMAT ",\"tags\":%s,\"content\":\"%s\"}",
                                          kind, g_get_real_time() / G_USEC_PER_SEC, tags, content);
  g_autofree gchar *connection = g_strdup_printf("summary-%u", index);
  SignerCaller who = local_caller();
  Reply result = {0};
  g_autoptr(SignerGateHandle) h = submit(s, &who, connection, SIGNER_GATE_SIGN_EVENT, json, NULL, &result);
  wait_prompts(w, index + 1);
  g_autoptr(GVariant) info = signer_approval_service_info(s, request_id(w, index));
  GVariant *summary = g_variant_lookup_value(info, "event_summary", G_VARIANT_TYPE_VARDICT);
  g_assert_nonnull(summary);
  signer_gate_cancel(h);
  reply_clear(&result);
  return summary;
}
static void assert_summary_string(GVariant *summary, const gchar *key, const gchar *expected) {
  const gchar *value = NULL;
  g_assert_true(g_variant_lookup(summary, key, "&s", &value));
  g_assert_cmpstr(value, ==, expected);
}
static void invalid_auth(SignerApprovalService *s, Watch *w, const gchar *tags) {
  guint before = w->pending->len;
  g_autofree gchar *json = g_strdup_printf("{\"kind\":22242,\"created_at\":%" G_GINT64_FORMAT ",\"tags\":%s,\"content\":\"\"}",
      g_get_real_time() / G_USEC_PER_SEC, tags);
  SignerCaller who = local_caller(); Reply result = {0};
  g_autoptr(SignerGateHandle) h = submit(s, &who, "invalid-auth", SIGNER_GATE_SIGN_EVENT, json, NULL, &result);
  wait_count(&result.count, 1); g_assert_cmpstr(result.error, ==, ORG_NOSTR_SIGNER_ERR_INVALID_INPUT);
  g_assert_cmpuint(w->pending->len, ==, before); reply_clear(&result);
}
static void test_readable_summaries(void) {
  Watch w = {0}; SignerApprovalService *s = start(&w);
  g_autoptr(GVariant) auth = event_summary(s, &w, NOSTR_KIND_CLIENT_AUTHENTICATION,
      "[[\"relay\",\"wss://nos.lol\"],[\"challenge\",\"PAIRING-TOKEN\"]]", "");
  assert_summary_string(auth, "auth_relay", "wss://nos.lol/");
  g_autofree gchar *auth_dump = g_variant_print(auth, FALSE);
  g_assert_null(strstr(auth_dump, "PAIRING-TOKEN"));
  g_assert_null(strstr(auth_dump, "PRIVATE-PAYLOAD"));
  invalid_auth(s, &w, "[[\"relay\",\"wss://user:password@nos.lol/?token=SECRET\"],[\"challenge\",\"x\"]]");
  invalid_auth(s, &w, "[[\"relay\",\"wss://nos.lol\"],[\"relay\",\"wss://relay.nostr.band\"],[\"challenge\",\"x\"]]");
  g_autoptr(GVariant) deletion = event_summary(s, &w, NOSTR_KIND_DELETION,
      "[[\"e\",\"target-1\"],[\"e\",\"target-2\"],[\"a\",\"address\"],[\"k\",\"1\"]]", "");
  guint count = 0;
  g_assert_true(g_variant_lookup(deletion, "delete_target_count", "u", &count));
  g_assert_cmpuint(count, ==, 3);
  g_autofree gchar *targets = g_strdup_printf("[[\"e\",\"%s\"],[\"k\",\"%u\"]]", PEER, NOSTR_KIND_TEXT_NOTE);
  const guint32 kinds[] = {NOSTR_KIND_REPOST, NOSTR_KIND_GENERIC_REPOST, NOSTR_KIND_REACTION};
  for (guint i = 0; i < G_N_ELEMENTS(kinds); i++) {
    g_autoptr(GVariant) target = event_summary(s, &w, kinds[i], targets,
                                             kinds[i] == NOSTR_KIND_REACTION ? "♥" : "EMBEDDED-PRIVATE-JSON");
    assert_summary_string(target, "target_event_id", PEER);
    g_assert_true(g_variant_lookup(target, "target_kind", "u", &count));
    g_assert_cmpuint(count, ==, NOSTR_KIND_TEXT_NOTE);
    if (kinds[i] == NOSTR_KIND_REACTION) assert_summary_string(target, "reaction_value", "♥");
    g_autofree gchar *dump = g_variant_print(target, FALSE);
    g_assert_null(strstr(dump, "EMBEDDED-PRIVATE-JSON"));
  }
  g_autoptr(GVariant) invalid = event_summary(s, &w, NOSTR_KIND_REACTION,
      "[[\"e\",\"NOT-AN-ID\"],[\"k\",\"65536\"]]", "+");
  g_assert_null(g_variant_lookup_value(invalid, "target_event_id", NULL));
  g_assert_null(g_variant_lookup_value(invalid, "target_kind", NULL));
  const guint32 private_kinds[] = {NOSTR_KIND_ENCRYPTED_DIRECT_MESSAGE, NOSTR_KIND_SEAL,
      NOSTR_KIND_GIFT_WRAP, NOSTR_KIND_DIRECT_MESSAGE, NOSTR_KIND_FILE_MESSAGE, NOSTR_KIND_NOSTR_CONNECT};
  g_autofree gchar *recipient = g_strdup_printf("[[\"p\",\"%s\"],[\"secret\",\"SECRET-KEY\"]]", PEER);
  for (guint i = 0; i < G_N_ELEMENTS(private_kinds); i++) {
    g_autoptr(GVariant) private = event_summary(s, &w, private_kinds[i], recipient, "PRIVATE-CIPHERTEXT");
    assert_summary_string(private, "recipient_peer", PEER);
    g_autofree gchar *dump = g_variant_print(private, FALSE);
    g_assert_null(strstr(dump, "PRIVATE-CIPHERTEXT"));
    g_assert_null(strstr(dump, "SECRET-KEY"));
    g_assert_null(g_variant_lookup_value(private, "content", NULL));
  }
  g_autoptr(GVariant) custom = event_summary(s, &w, 65535,
      "[[\"x\",\"PRIVATE-TAG\"],[\"x\",\"TOKEN\"],[\"y\",\"KEY\"],[\"bad name\",\"PAYLOAD\"]]", "PRIVATE-CONTENT");
  g_autoptr(GVariant) names = g_variant_lookup_value(custom, "tag_counts", G_VARIANT_TYPE("a{su}"));
  g_assert_true(g_variant_lookup(names, "x", "u", &count)); g_assert_cmpuint(count, ==, 2);
  g_assert_true(g_variant_lookup(names, "y", "u", &count)); g_assert_cmpuint(count, ==, 1);
  g_assert_cmpuint(g_variant_n_children(names), ==, 2);
  g_autofree gchar *custom_dump = g_variant_print(custom, FALSE);
  g_assert_null(strstr(custom_dump, "PRIVATE-"));
  GString *long_text = g_string_new(NULL);
  for (guint i = 0; i < 281; i++) g_string_append(long_text, "界");
  g_autoptr(GVariant) public = event_summary(s, &w, NOSTR_KIND_TEXT_NOTE, "[]", long_text->str);
  const gchar *content = NULL;
  g_assert_true(g_variant_lookup(public, "content", "&s", &content));
  g_assert_true(g_utf8_validate(content, -1, NULL)); g_assert_cmpint(g_utf8_strlen(content, -1), ==, 280);
  g_string_free(long_text, TRUE);
  stop(s, &w);
}

/* ---- nostrc-mevv: the approval UI next to the daemon's own executable ---- */
static gchar *write_exe(const gchar *dir, const gchar *name, const gchar *body) {
  gchar *path = g_build_filename(dir, name, NULL);
  /* Atomic replace: every write is a new inode. */
  g_assert_true(g_file_set_contents(path, body, -1, NULL));
  g_assert_cmpint(g_chmod(path, 0755), ==, 0);
  return path;
}
/* A fresh directory by its canonical path: /proc/<pid>/exe and proc_pidpath
 * report resolved paths ($TMPDIR is a symlink on macOS). */
static gchar *sibling_root(void) {
  g_autofree gchar *tmp = g_dir_make_tmp("nip55l-sibling-XXXXXX", NULL); g_assert_nonnull(tmp);
  char *real = realpath(tmp, NULL); g_assert_nonnull(real);
  gchar *root = g_strdup(real); free(real);
  return root;
}
static gchar *make_dir(const gchar *parent, const gchar *name) {
  gchar *dir = g_build_filename(parent, name, NULL);
  g_assert_cmpint(g_mkdir(dir, 0755), ==, 0);
  return dir;
}
/* A same-uid caller whose /proc/<pid>/exe is @path, as resolution records it. */
static SignerCaller running_exe(const gchar *path) {
  GStatBuf st; g_assert_cmpint(g_stat(path, &st), ==, 0);
  SignerCaller c = { .sender = (gchar *)":1.42", .principal = (gchar *)"exe:test", .kind = SIGNER_CALLER_EXE,
                     .same_uid = TRUE, .pid = 42, .exe = (gchar *)path,
                     .exe_dev = (guint64)st.st_dev, .exe_ino = (guint64)st.st_ino };
  return c;
}
static void remove_tree(const gchar *path) {
  GStatBuf st;
  if (g_lstat(path, &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    GDir *d = g_dir_open(path, 0, NULL); const gchar *n;
    while (d && (n = g_dir_read_name(d))) { g_autofree gchar *c = g_build_filename(path, n, NULL); remove_tree(c); }
    if (d) g_dir_close(d);
    g_assert_cmpint(g_rmdir(path), ==, 0);
  } else g_assert_cmpint(g_unlink(path), ==, 0);
}
static void test_sibling_trusted(void) {
  g_autofree gchar *root = sibling_root();
  /* Two runs of one bundle, mounted at different paths. */
  g_autofree gchar *run1 = make_dir(root, "mount_run1"), *run2 = make_dir(root, "mount_run2");
  g_autofree gchar *daemon1 = write_exe(run1, "grotto-daemon", "daemon"), *ui1 = write_exe(run1, "grotto", "ui");
  g_autofree gchar *daemon2 = write_exe(run2, "grotto-daemon", "daemon"), *ui2 = write_exe(run2, "grotto", "ui");
  SignerCallerSibling s1, s2;
  g_assert_true(signer_caller_sibling_resolve(daemon1, "grotto", &s1)); g_assert_cmpstr(s1.path, ==, ui1);
  g_assert_true(signer_caller_sibling_resolve(daemon2, "grotto", &s2)); g_assert_cmpstr(s2.path, ==, ui2);
  SignerCaller c1 = running_exe(ui1), c2 = running_exe(ui2);
  g_assert_true(signer_caller_sibling_matches(&c1, &s1));
  g_assert_true(signer_caller_sibling_matches(&c2, &s2));
  /* Each daemon trusts only its own mount's UI. */
  g_assert_false(signer_caller_sibling_matches(&c2, &s1));
  g_assert_false(signer_caller_sibling_matches(&c1, &s2));
  /* Only an unsandboxed same-uid caller with a resolved executable. */
  c1.same_uid = FALSE; g_assert_false(signer_caller_sibling_matches(&c1, &s1)); c1.same_uid = TRUE;
  /* The daemon itself is not its approval UI. */
  SignerCallerSibling self;
  g_assert_false(signer_caller_sibling_resolve(daemon1, "grotto-daemon", &self)); g_assert_null(self.path);
  signer_caller_sibling_clear(&s1); signer_caller_sibling_clear(&s2);
  remove_tree(root);
}
static void test_sibling_elsewhere_refused(void) {
  g_autofree gchar *root = sibling_root();
  g_autofree gchar *bundle = make_dir(root, "bundle"), *other = make_dir(root, "other");
  g_autofree gchar *daemon = write_exe(bundle, "grotto-daemon", "daemon"), *ui = write_exe(bundle, "grotto", "ui");
  g_autofree gchar *impostor = write_exe(other, "grotto", "impostor");
  SignerCallerSibling s;
  g_assert_true(signer_caller_sibling_resolve(daemon, "grotto", &s));
  SignerCaller c = running_exe(impostor);
  g_assert_false(signer_caller_sibling_matches(&c, &s));
  /* Even a hard link to the trusted file is refused at another path (its
   * $ORIGIN-relative libraries would be the attacker's). */
  g_autofree gchar *linked_dir = make_dir(root, "linked");
  g_autofree gchar *hard = g_build_filename(linked_dir, "grotto", NULL);
  if (link(ui, hard) == 0) {
    c = running_exe(hard);
    g_assert_cmpuint(c.exe_ino, ==, s.ino);
    g_assert_false(signer_caller_sibling_matches(&c, &s));
  }
  /* A daemon in a directory without the UI trusts nothing. */
  g_autofree gchar *lonely = write_exe(other, "grotto-daemon", "daemon");
  g_assert_cmpint(g_unlink(impostor), ==, 0);
  SignerCallerSibling none;
  g_assert_false(signer_caller_sibling_resolve(lonely, "grotto", &none)); g_assert_null(none.path);
  /* A name is a file name, never a path out of the directory. */
  g_assert_false(signer_caller_sibling_resolve(daemon, "../other/grotto", &none));
  g_assert_false(signer_caller_sibling_resolve(daemon, "..", &none));
  g_assert_false(signer_caller_sibling_resolve(daemon, "", &none));
  g_assert_false(signer_caller_sibling_resolve(daemon, NULL, &none));
  signer_caller_sibling_clear(&s);
  remove_tree(root);
}
static void test_sibling_replaced_refused(void) {
  g_autofree gchar *root = sibling_root();
  g_autofree gchar *bundle = make_dir(root, "bundle"), *elsewhere = make_dir(root, "elsewhere");
  g_autofree gchar *daemon = write_exe(bundle, "grotto-daemon", "daemon"), *ui = write_exe(bundle, "grotto", "ui");
  SignerCallerSibling s;
  g_assert_true(signer_caller_sibling_resolve(daemon, "grotto", &s));
  SignerCaller old = running_exe(ui);
  g_assert_true(signer_caller_sibling_matches(&old, &s));
  /* Replaced after the daemon pinned it: neither the old file (no longer at
   * the path) nor the new one (not the pinned file) is trusted. */
  g_free(write_exe(bundle, "grotto", "replacement"));
  SignerCaller fresh = running_exe(ui);
  g_assert_cmpuint(fresh.exe_ino, !=, old.exe_ino);
  g_assert_false(signer_caller_sibling_matches(&old, &s));
  g_assert_false(signer_caller_sibling_matches(&fresh, &s));
  /* Relinked as a symlink to a binary elsewhere: refused, and never pinned. */
  g_autofree gchar *target = write_exe(elsewhere, "grotto", "target");
  g_assert_cmpint(g_unlink(ui), ==, 0);
  g_assert_cmpint(symlink(target, ui), ==, 0);
  SignerCaller via = running_exe(target);
  g_assert_false(signer_caller_sibling_matches(&via, &s));
  via.exe = ui; /* even a caller claiming the bundle path with the target's inode */
  g_assert_false(signer_caller_sibling_matches(&via, &s));
  SignerCallerSibling relinked;
  g_assert_false(signer_caller_sibling_resolve(daemon, "grotto", &relinked)); g_assert_null(relinked.path);
  /* Writable by others: never pinned (file or directory). */
  g_assert_cmpint(g_unlink(ui), ==, 0);
  g_free(write_exe(bundle, "grotto", "ui"));
  g_assert_cmpint(g_chmod(ui, 0777), ==, 0);
  g_assert_false(signer_caller_sibling_resolve(daemon, "grotto", &relinked));
  g_assert_cmpint(g_chmod(ui, 0755), ==, 0);
  g_assert_cmpint(g_chmod(bundle, 0775), ==, 0);
  g_assert_false(signer_caller_sibling_resolve(daemon, "grotto", &relinked));
  g_assert_cmpint(g_chmod(bundle, 0755), ==, 0);
  g_assert_true(signer_caller_sibling_resolve(daemon, "grotto", &relinked));
  signer_caller_sibling_clear(&relinked); signer_caller_sibling_clear(&s);
  remove_tree(root);
}
static void test_sibling_unresolvable_refused(void) {
  g_autofree gchar *root = sibling_root();
  g_autofree gchar *daemon = write_exe(root, "grotto-daemon", "daemon"), *ui = write_exe(root, "grotto", "ui");
  g_autofree gchar *deleted = g_strconcat(daemon, " (deleted)", NULL);
  g_autofree gchar *missing = g_build_filename(root, "gone", "grotto-daemon", NULL);
  SignerCallerSibling s;
  g_assert_false(signer_caller_sibling_resolve(NULL, "grotto", &s)); g_assert_null(s.path);
  g_assert_false(signer_caller_sibling_resolve("grotto-daemon", "grotto", &s));
  g_assert_false(signer_caller_sibling_resolve(deleted, "grotto", &s));
  g_assert_false(signer_caller_sibling_resolve(missing, "grotto", &s));
  /* An unresolved caller or no pinned sibling never matches. */
  g_assert_true(signer_caller_sibling_resolve(daemon, "grotto", &s));
  SignerCaller c = running_exe(ui);
  g_assert_false(signer_caller_sibling_matches(&c, NULL));
  SignerCallerSibling empty = {0};
  g_assert_false(signer_caller_sibling_matches(&c, &empty));
  c.exe_ino = 0; g_assert_false(signer_caller_sibling_matches(&c, &s));
  c = running_exe(ui); c.exe = NULL; g_assert_false(signer_caller_sibling_matches(&c, &s));
  g_assert_false(signer_caller_sibling_matches(NULL, &s));
  signer_caller_sibling_clear(&s);
  /* This process's own executable resolves to the running test binary. */
  g_autofree gchar *self = signer_caller_self_exe();
#if defined(__linux__) || defined(__APPLE__)
  g_assert_nonnull(self); g_assert_true(g_path_is_absolute(self));
  g_autofree gchar *base = g_path_get_basename(self);
  g_assert_cmpstr(base, ==, "test_nip55l_approval_service");
#else
  g_assert_null(self);
#endif
  remove_tree(root);
}
#ifdef NIP55L_TEST_TRUST_ENV
/* Child mode: this binary copied into a bundle directory acts as the daemon.
 * argv[2] must be trusted as approver, argv[3..] must not. */
static int sibling_probe(int argc, char **argv) {
  SignerCaller c = running_exe(argv[2]);
  if (!signer_caller_is_approver(&c)) return 2;
  for (int i = 3; i < argc; i++) { c = running_exe(argv[i]); if (signer_caller_is_approver(&c)) return 3; }
  return 0;
}
/* The production wiring: own executable -> sibling -> is_approver, from two
 * bundle locations (an AppImage mounts somewhere new on every run). */
static void test_sibling_is_approver(void) {
  g_autofree gchar *self = signer_caller_self_exe(); g_assert_nonnull(self);
  gchar *image = NULL; gsize len = 0;
  g_assert_true(g_file_get_contents(self, &image, &len, NULL));
  g_autofree gchar *root = sibling_root();
  g_autofree gchar *other = make_dir(root, "other");
  g_autofree gchar *impostor = write_exe(other, "grotto", "impostor");
  g_autofree gchar *previous_ui = NULL;
  for (int run = 0; run < 2; run++) {
    g_autofree gchar *name = g_strdup_printf("mount_run%d", run);
    g_autofree gchar *bundle = make_dir(root, name);
    g_autofree gchar *daemon = g_build_filename(bundle, "grotto-daemon", NULL);
    g_assert_true(g_file_set_contents(daemon, image, (gssize)len, NULL));
    g_assert_cmpint(g_chmod(daemon, 0755), ==, 0);
    g_autofree gchar *ui = write_exe(bundle, "grotto", "ui");
    gchar **env = g_get_environ();
    env = g_environ_setenv(env, "NOSTR_SIGNER_TEST_APPROVERS", "/nonexistent", TRUE);
    env = g_environ_setenv(env, "NOSTR_SIGNER_TEST_APPROVER_SIBLING", "grotto", TRUE);
    const gchar *argv[] = { daemon, "--sibling-probe", ui, impostor, previous_ui ? previous_ui : impostor, NULL };
    gint status = -1; GError *err = NULL;
    g_assert_true(g_spawn_sync(NULL, (gchar **)argv, env, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL, &status, &err));
    g_assert_no_error(err);
    g_assert_true(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* Off by name: the same bundle trusts no sibling. */
    env = g_environ_setenv(env, "NOSTR_SIGNER_TEST_APPROVER_SIBLING", "", TRUE);
    g_assert_true(g_spawn_sync(NULL, (gchar **)argv, env, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL, &status, &err));
    g_assert_no_error(err);
    g_assert_true(WIFEXITED(status) && WEXITSTATUS(status) == 2);
    g_strfreev(env);
    g_free(previous_ui); previous_ui = g_strdup(ui);
  }
  g_free(image);
  remove_tree(root);
}
#endif
/* nostrc-l1azx: a pidfd must name the attested PID in this namespace. */
static void test_fdinfo_pid_parse(void) {
  g_assert_cmpint(signer_caller_parse_fdinfo_pid(
      "pos:\t0\nflags:\t02000002\nmnt_id:\t15\nino:\t1057\nPid:\t1234\nNSpid:\t1234\n"), ==, 1234);
  /* Nested namespaces: Pid is this namespace's, NSpid lists them all. */
  g_assert_cmpint(signer_caller_parse_fdinfo_pid("NSpid:\t4321\t7\nPid:\t4321\n"), ==, 4321);
  g_assert_cmpint(signer_caller_parse_fdinfo_pid("pos:\t0\nPid:\t0\nNSpid:\t0\n"), ==, 0);
  g_assert_cmpint(signer_caller_parse_fdinfo_pid("pos:\t0\nPid:\t-1\n"), ==, -1);
  g_assert_cmpint(signer_caller_parse_fdinfo_pid("pos:\t0\nNSpid:\t5\n"), ==, -1);
  g_assert_cmpint(signer_caller_parse_fdinfo_pid("Pid:\t12x\n"), ==, -1);
  g_assert_cmpint(signer_caller_parse_fdinfo_pid("Pid:\t\n"), ==, -1);
  g_assert_cmpint(signer_caller_parse_fdinfo_pid(NULL), ==, -1);
}

static void test_pidfd_names_attested_pid(void) {
#if defined(__linux__) && defined(SYS_pidfd_open)
  int fd = (int)syscall(SYS_pidfd_open, getpid(), 0);
  if (fd < 0) { g_test_skip("pidfd_open unavailable"); return; }
  g_assert_cmpint(signer_caller_pidfd_pid(fd), ==, (gint64)getpid());
  /* The NIP-5F path: identified with the matching PID... */
  g_autoptr(SignerCaller) ok = signer_caller_for_peer("peer", TRUE, (guint32)getuid(), (guint32)getpid(), fd);
  g_assert_cmpint(ok->kind, ==, SIGNER_CALLER_EXE);
  g_assert_nonnull(ok->principal);
  /* ...but not when the reported PID is another process's (a PID from a
   * different namespace that happens to exist here). */
  g_autoptr(SignerCaller) other = signer_caller_for_peer("peer", TRUE, (guint32)getuid(), (guint32)getppid(), fd);
  g_assert_cmpint(other->kind, ==, SIGNER_CALLER_UNKNOWN);
  g_assert_null(other->principal);
  g_assert_null(other->exe);
  close(fd);
  /* An exited process: no PID at all. */
  pid_t child = fork();
  g_assert_cmpint(child, >=, 0);
  if (child == 0) _exit(0);
  int cfd = (int)syscall(SYS_pidfd_open, child, 0);
  g_assert_cmpint(cfd, >=, 0);
  int status = 0;
  g_assert_cmpint(waitpid(child, &status, 0), ==, child);
  g_assert_cmpint(signer_caller_pidfd_pid(cfd), ==, -1);
  close(cfd);
#else
  g_test_skip("Linux pidfds only");
#endif
}

int main(int argc, char **argv) {
#ifdef NIP55L_TEST_TRUST_ENV
  if (argc > 2 && !strcmp(argv[1], "--sibling-probe")) return sibling_probe(argc, argv);
#endif
  /* Fresh config for repeatable grant assertions; never the owner's store. */
  gchar *config = g_dir_make_tmp("nip55l-approval-XXXXXX", NULL);
  g_assert_nonnull(config); g_setenv("XDG_CONFIG_HOME", config, TRUE);
  g_test_init(&argc, &argv, NULL);
  g_setenv("NOSTR_SIGNER_SECKEY_HEX", KEY, TRUE);
  g_setenv("NIP55L_APPROVAL_TEST_EXE", argv[0], TRUE);
  g_test_add_func("/approval/nip46-caller", test_nip46_caller);
  g_test_add_func("/approval/join-cancel", test_join_cancel);
  g_test_add_func("/approval/canonical-event-scope", test_canonical_event_and_scope);
  g_test_add_func("/approval/pause-generation-no-identity", test_pause_generation_and_no_identity);
#ifdef NIP55L_TEST_TRUST_ENV
  g_test_add_func("/approval/nip46-prompt-throttle", test_nip46_prompt_throttle);
  g_test_add_func("/approval/pause-after-backend", test_pause_after_backend);
  g_test_add_func("/approval/deny-queued-execution", test_deny_queued_execution);
  g_test_add_func("/approval/two-queued-remembers", test_two_queued_remembers);
  g_test_add_func("/approval/revoke-queued-scope", test_revoke_queued_scope);
  g_test_add_func("/approval/flow-invalidation", test_flow_invalidation);
  g_test_add_func("/approval/flow-snapshot-anchor", test_flow_snapshot_anchor);
  g_test_add_func("/approval/unrelated-revision-auto-work", test_unrelated_revision_rechecks_auto_work);
  g_test_add_func("/approval/tier-lowered-queued-revision", test_tier_lowered_queued_revision);
  g_test_add_func("/approval/expiry-before-queue", test_expiry_before_queue);
  g_test_add_func("/approval/expiry-queued-revision", test_expiry_queued_revision);
#endif
  g_test_add_func("/caller/approval-ui-sibling/trusted", test_sibling_trusted);
  g_test_add_func("/caller/approval-ui-sibling/elsewhere-refused", test_sibling_elsewhere_refused);
  g_test_add_func("/caller/approval-ui-sibling/replaced-refused", test_sibling_replaced_refused);
  g_test_add_func("/caller/approval-ui-sibling/unresolvable-refused", test_sibling_unresolvable_refused);
#ifdef NIP55L_TEST_TRUST_ENV
  g_test_add_func("/caller/approval-ui-sibling/is-approver", test_sibling_is_approver);
  g_test_add_func("/caller/pidfd/fdinfo-parse", test_fdinfo_pid_parse);
  g_test_add_func("/caller/pidfd/names-attested-pid", test_pidfd_names_attested_pid);
#endif
  g_test_add_func("/approval/scoped-remember-revoke", test_scoped_remember_and_revoke);
  g_test_add_func("/approval/remember-write-failure", test_remember_write_failure);
  g_test_add_func("/approval/nip04-roundtrip", test_nip04_roundtrip);
  g_test_add_func("/approval/declared-set-lifecycle", test_declared_set_lifecycle);
  g_test_add_func("/approval/declared-set-denied", test_declared_set_denied);
  g_test_add_func("/approval/pairing-keeps-deny", test_pairing_keeps_deny);
  g_test_add_func("/approval/declared-get-relays", test_declared_get_relays);
  g_test_add_func("/approval/block-app-retires-set", test_block_app_retires_set);
  g_test_add_func("/approval/validation-deadline", test_validation_and_deadline);
  g_test_add_func("/approval/metadata-revoke", test_metadata_and_revoke);
  g_test_add_func("/approval/readable-summaries", test_readable_summaries);
  g_test_add_func("/approval/headless-defaults", test_headless_defaults);
  g_test_add_func("/approval/remote-headless", test_remote_headless);
  g_test_add_func("/approval/connect-scope-hints", test_connect_scope_hints);
  g_test_add_func("/approval/policy-recheck", test_policy_recheck);
  gint result = g_test_run();
  gchar *file = g_build_filename(config, "gnostr", "signer-grants.ini", NULL);
  g_unlink(file); g_free(file);
  file = g_build_filename(config, "gnostr", "signer-permissions-v2.ini", NULL); g_unlink(file); g_free(file);
  file = g_build_filename(config, "gnostr", NULL); g_rmdir(file); g_free(file);
  g_rmdir(config); g_free(config); return result;
}
