#define _POSIX_C_SOURCE 200809L
#include "nostr/sweep_wait.h"
#include "nostr/runtime.h"
#include "nostr/internal.h"
#include "nostr/signal_gate.h"
#include "nostr/signal_route.h"
#include "host_os.h"
#include "transport/presence.h"
#include "rendezvous_test_socket.h"
#if !defined(_WIN32)
#include <netdb.h>
#endif
#include <fips/identity/encoding.h>
#include <nostr/nip17/nip17.h>
#include <nostr/nip40/nip40.h>
#include <nostr/nip59/nip59.h>
#include "nostr_relay_fixture.h"
#include <select.h>
#include <ticker.h>
#include <sodium.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
typedef enum { DIAL, BOUNDARY, PUBLISHED, FETCHED, OFFERED, ANSWERED, ADMISSION, CACHED } notice_kind;
typedef struct { notice_kind kind; bool ok; int value; char text[129]; uint64_t at; } notice;
static uint64_t mono_ms(void)
{ struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
typedef struct { GoChannel *notices; atomic_uint dials, offers, answers; notice pending[256]; size_t count; } observer;
static void notify(observer *o, notice_kind kind, bool ok, int value, const char *text)
{
    notice *n = calloc(1, sizeof(*n)); CHECK(n); n->kind = kind; n->ok = ok; n->value = value; n->at = mono_ms();
    if (text) snprintf(n->text, sizeof(n->text), "%s", text);
    CHECK(go_channel_try_send(o->notices, n) == 0);
}
static bool dial(void *user, const char *key, const fipsd_nostr_advert *a, bool sweep)
{
    (void)sweep; observer *o = user; CHECK(a->endpoint_count == 1); atomic_fetch_add(&o->dials, 1);
    notify(o, DIAL, true, 0, key); return true;
}
static bool local(void *user, fipsd_nostr_advert *a)
{
    (void)user; a->endpoint_count = 1; a->endpoints[0] = (fipsd_nostr_endpoint){FIPSD_NOSTR_TCP, "fips.example.com:2121"}; return true;
}
static bool offer(void *user, const fipsd_nostr_traversal *p)
{
    observer *o = user; atomic_fetch_add(&o->offers, 1); notify(o, OFFERED, true, 0, p->session_id); return true;
}
static bool answer(void *user, const fipsd_nostr_traversal *p)
{
    observer *o = user; atomic_fetch_add(&o->answers, 1); notify(o, ANSWERED, true, 0, p->session_id); return true;
}
static void cached(void *user, const char *key, bool live) { notify(user, CACHED, live, 0, key); }
static void admission(void *user, const char *id, bool ok) { notify(user, ADMISSION, ok, 0, id); }
static void boundary(void *user, const char *url, bool live, const char *reason)
{ notify(user, BOUNDARY, live, 0, reason ? reason : url); }
static void published(void *user, const char *url, int kind, bool ok) { notify(user, PUBLISHED, ok, kind, url); }
static void fetched(void *user, const char *peer, fipsd_nostr_refetch_outcome outcome) { notify(user, FETCHED, true, outcome, peer); }
static bool wanted(const notice *n, notice_kind kind, int value, const char *text)
{ return n->kind == kind && (value < 0 || n->value == value) && (!text || !strcmp(n->text, text)); }
/* The next notice of `kind` (and `value`, `text` when given); others stay pending. */
static notice wait_text(observer *o, notice_kind kind, int value, const char *text)
{
    for (size_t i = 0; i < o->count; ++i) {
        notice n = o->pending[i];
        if (wanted(&n, kind, value, text)) {
            memmove(&o->pending[i], &o->pending[i + 1], (--o->count - i) * sizeof(n)); return n;
        }
    }
    for (;;) {
        void *p = NULL;
        GoSelectCase c = {.op = GO_SELECT_RECEIVE, .chan = o->notices, .recv_buf = &p};
        GoSelectResult result = go_select_timeout(&c, 1, 15000);
        CHECK(result.selected_case == 0 && p);
        notice n = *(notice *)p; free(p);
        if (wanted(&n, kind, value, text)) return n;
        CHECK(o->count < 256); o->pending[o->count++] = n;
    }
}
static notice wait_notice(observer *o, notice_kind kind, int value) { return wait_text(o, kind, value, NULL); }
static uint64_t now_ms(void)
{ struct timespec t; clock_gettime(CLOCK_REALTIME, &t); return (uint64_t)t.tv_sec * 1000 + (uint64_t)t.tv_nsec / 1000000; }
static char *advert(fips_identity *id, uint64_t at, const char *app)
{
    fipsd_nostr_advert a = {.endpoint_count = 1, .endpoints = {{FIPSD_NOSTR_TCP, "peer.example.com:2121"}}};
    NostrEvent *e = NULL; CHECK(fipsd_nostr_advert_build(id, &a, app, at, 3600, &e) == FIPSD_NOSTR_OK);
    char *json = fipsd_nostr_event_json(e, true); CHECK(json); nostr_event_free(e); return json;
}
static char *forge(char *signed_json)
{
    json_t *e = json_loads(signed_json, 0, NULL); CHECK(e); free(signed_json);
    const char *sig = json_string_value(json_object_get(e, "sig")); CHECK(sig && strlen(sig) == 128);
    char tampered[129]; memcpy(tampered, sig, sizeof tampered);
    tampered[0] = tampered[0] == '0' ? '1' : '0';
    CHECK(json_object_set_new(e, "sig", json_string(tampered)) == 0);
    char *out = json_dumps(e, JSON_COMPACT); CHECK(out); json_decref(e); return out;
}
static struct sockaddr_in dns_private, dns_public;
static struct addrinfo dns_answers[3];
static pthread_t dns_caller;
static int synthetic_lookup(const char *host, const char *service, const struct addrinfo *hints,
    struct addrinfo **answers)
{
    CHECK(!pthread_equal(pthread_self(), dns_caller)); /* libc work never runs on the caller */
    CHECK(!service && hints->ai_socktype == SOCK_STREAM);
    if (!strcmp(host, "private.example")) *answers = &dns_answers[2];
    else { CHECK(!strcmp(host, "dial.example")); *answers = dns_answers; }
    return 0;
}
static void synthetic_release(struct addrinfo *answers) { CHECK(answers == dns_answers || answers == &dns_answers[2]); }
static void resolved_hostname(void)
{
    const fipsd_nostr_resolver fake = {synthetic_lookup, synthetic_release};
    dns_caller = pthread_self();
    dns_private.sin_family = dns_public.sin_family = AF_INET;
    CHECK(inet_pton(AF_INET, "10.1.2.3", &dns_private.sin_addr) == 1);
    CHECK(inet_pton(AF_INET, "8.8.4.4", &dns_public.sin_addr) == 1);
    dns_answers[0] = (struct addrinfo){.ai_family = AF_INET, .ai_addrlen = sizeof dns_private,
        .ai_addr = (struct sockaddr *)&dns_private};
    dns_answers[1] = (struct addrinfo){.ai_family = AF_INET, .ai_addrlen = sizeof dns_public,
        .ai_addr = (struct sockaddr *)&dns_public};
    dns_answers[2] = dns_answers[0];
    dns_answers[0].ai_next = &dns_answers[1];
    fips_transport_addr target = {0};
    CHECK(!fipsd_nostr_open_hostname("private.example:2121", AF_INET, SOCK_STREAM,
        fipsd_transport_now_ms() + 250, &fake, &target));
    CHECK(fipsd_nostr_open_hostname("dial.example:2121", AF_INET, SOCK_STREAM,
        fipsd_transport_now_ms() + 250, &fake, &target));
    const char *text; size_t size;
    CHECK(fips_transport_addr_as_str(&target, &text, &size) == FIPS_OK);
    CHECK(size == strlen("8.8.4.4:2121") && !memcmp(text, "8.8.4.4:2121", size));
}
static void pure(void)
{
    fn_sweep_wait wait;
    CHECK(fn_sweep_wait_init(&wait));
    CHECK(fn_sweep_wait_for(&wait, 0) == 0);
    fn_sweep_wait_stop(&wait);
    CHECK(fn_sweep_wait_for(&wait, 1000) == 1); /* stop before the deadline wakes the waiter */
    fn_sweep_wait_destroy(&wait);
    fn_sweep sweep = {0};
    CHECK(!fn_sweep_take(&sweep, 999999)); /* no elapsed time substitutes for EOSE */
    fn_sweep_eose(&sweep, 100, 5000);
    fn_sweep_eose(&sweep, 200, 5000);
    CHECK(sweep.due == 5100 && !fn_sweep_take(&sweep, 5099));
    CHECK(fn_sweep_take(&sweep, 5100));
    fn_sweep_eose(&sweep, 5200, 5000); /* reconnect cannot re-arm startup */
    CHECK(!fn_sweep_take(&sweep, 10200));
    fipsd_signal_gate g; fipsd_signal_gate_init(&g, 100);
    for (int i = 0; i < 20; ++i) CHECK(fipsd_signal_gate_admit(&g, false, 100) == FIPSD_SIGNAL_ADMIT);
    CHECK(fipsd_signal_gate_admit(&g, false, 100) == FIPSD_SIGNAL_SHED_SHARED);
    for (int i = 0; i < 20; ++i) CHECK(fipsd_signal_gate_admit(&g, true, 100) == FIPSD_SIGNAL_ADMIT);
    CHECK(fipsd_signal_gate_admit(&g, true, 100) == FIPSD_SIGNAL_SHED_RESERVE);
    CHECK(fipsd_signal_gate_admit(&g, false, 300) == FIPSD_SIGNAL_ADMIT);
    CHECK(fipsd_signal_gate_admit(&g, false, 100) == FIPSD_SIGNAL_SHED_SHARED);
    fipsd_nostr_failure_state state; CHECK(fipsd_nostr_failure_init(&state, 2, 2, 1000, 100));
    const char *a = "1111111111111111111111111111111111111111111111111111111111111111";
    const char *b = "2222222222222222222222222222222222222222222222222222222222222222";
    const char *c = "3333333333333333333333333333333333333333333333333333333333333333";
    fipsd_nostr_failure_decision d = fipsd_nostr_failure_record(&state, a, 0); CHECK(d.warn && !d.crossed_threshold && d.streak == 1);
    d = fipsd_nostr_failure_record(&state, a, 1); CHECK(!d.warn && d.crossed_threshold && d.cooldown_ms == 1001);
    d = fipsd_nostr_failure_record(&state, a, 101); CHECK(d.warn && !d.crossed_threshold);
    CHECK(fipsd_nostr_failure_mismatch(&state, a, 102, 10000));
    CHECK(!fipsd_nostr_failure_mismatch(&state, a, 103, 10000));
    CHECK(fipsd_nostr_failure_get(&state, a)->cooldown_ms == 10102);
    fipsd_nostr_failure_skew(&state, a, -42, 104); fipsd_nostr_failure_success(&state, a, 105);
    CHECK(!fipsd_nostr_failure_get(&state, a)->streak && fipsd_nostr_failure_get(&state, a)->skew_ms == -42);
    fipsd_nostr_failure_record(&state, b, 106); fipsd_nostr_failure_record(&state, c, 107);
    CHECK(!fipsd_nostr_failure_get(&state, a)); fipsd_nostr_failure_refresh(&state, c);
    CHECK(!fipsd_nostr_failure_get(&state, c)->streak); fipsd_nostr_failure_clear(&state);
    struct { bool complete, any, author, valid, room, cached; uint64_t old, next; fipsd_nostr_refetch_outcome want; } cases[] = {
        {false, false, false, false, true, true, 10, 0, FIPSD_REFETCH_SKIPPED},
        {true, false, false, false, true, true, 10, 0, FIPSD_REFETCH_EVICTED},
        {true, true, false, true, true, true, 10, 11, FIPSD_REFETCH_SKIPPED},
        {true, true, true, false, true, true, 10, 10, FIPSD_REFETCH_SAME_ADVERT},
        {true, true, true, true, true, true, 10, 9, FIPSD_REFETCH_SAME_ADVERT},
        {true, true, true, false, true, true, 10, 11, FIPSD_REFETCH_SKIPPED},
        {true, true, true, true, false, false, 0, 11, FIPSD_REFETCH_SKIPPED},
        {true, true, true, true, true, true, 10, 11, FIPSD_REFETCH_REFRESHED},
        {true, true, true, true, true, false, 0, 11, FIPSD_REFETCH_REFRESHED}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        CHECK(fipsd_nostr_refetch_decide(cases[i].complete, cases[i].any, cases[i].author, cases[i].valid,
            cases[i].room, cases[i].cached, cases[i].old, cases[i].next) == cases[i].want);
    fipsd_nostr_freshness fresh;
    CHECK(fipsd_nostr_traversal_freshness(100000, 220000, 39999, 120000, &fresh) == FIPSD_NOSTR_FUTURE);
    CHECK(fipsd_nostr_traversal_freshness(100000, 220000, 40000, 120000, &fresh) == FIPSD_NOSTR_OK && fresh == FIPSD_NOSTR_SKEW);
    CHECK(fipsd_nostr_traversal_freshness(100000, 220000, 280001, 120000, &fresh) == FIPSD_NOSTR_STALE);
    RelayInformationDocument *info = nostr_nip11_parse_info("{\"supported_nips\":[1,40,42]}");
    CHECK(fipsd_nostr_relay_capable(info, true, true)); nostr_nip11_free_info(info);
    info = nostr_nip11_parse_info("{\"supported_nips\":[1],\"limitation\":{\"payment_required\":true}}");
    CHECK(!fipsd_nostr_relay_capable(info, true, false)); nostr_nip11_free_info(info);
    /* nostrc-bubmr: one filter per REQ; concurrency is max_subscriptions'.
     * nostrc-iyyk8: the refetch counts: a signal relay carries 1 REQ, an
     * advert relay 2 (advert, refetch), a relay that is both 3. */
    info = nostr_nip11_parse_info("{\"supported_nips\":[1,40],\"limitation\":{\"max_filters\":1,\"max_subscriptions\":2}}");
    CHECK(fipsd_nostr_relay_capable(info, true, false) && fipsd_nostr_relay_capable(info, false, true));
    CHECK(!fipsd_nostr_relay_capable(info, true, true)); nostr_nip11_free_info(info);
    info = nostr_nip11_parse_info("{\"supported_nips\":[1,40],\"limitation\":{\"max_filters\":1,\"max_subscriptions\":3}}");
    CHECK(fipsd_nostr_relay_capable(info, true, true)); nostr_nip11_free_info(info);
    info = nostr_nip11_parse_info("{\"supported_nips\":[1,40],\"limitation\":{\"max_filters\":1,\"max_subscriptions\":1}}");
    CHECK(fipsd_nostr_relay_capable(info, false, true) && !fipsd_nostr_relay_capable(info, true, false));
    nostr_nip11_free_info(info);
    /* A one-hour publish ticker must not delay cancellation for an hour. */
    Ticker *ticker = create_ticker(3600000); CHECK(ticker); stop_ticker(ticker);
}
typedef struct { fixture *f; observer o; fipsd_runtime *host; fipsd_nostr_runtime *r; } scenario;
static void scenario_start(scenario *sc, fixture *f, fips_identity *me)
{
    *sc = (scenario){.f = f, .o = {.notices = go_channel_create(256)}};
    char yaml[2048]; snprintf(yaml, sizeof(yaml), "node:\n  rendezvous:\n    nostr:\n      enabled: true\n      policy: open\n      advertise: true\n      advert_relays: ['%s', '%s']\n      dm_relays: ['%s', '%s']\n", fixture_url(f, 0), fixture_url(f, 1), fixture_url(f, 0), fixture_url(f, 1));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    fipsd_rendezvous_driver driver = {.user = &sc->o, .dial_candidate = dial, .local_advert = local,
        .boundary = boundary, .publish_result = published, .refetch_result = fetched};
    sc->r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(sc->r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    sc->host = fipsd_runtime_create(&rc); CHECK(sc->host);
    CHECK(fipsd_runtime_register(sc->host, fipsd_nostr_runtime_subsystem(sc->r)) == 0 && fipsd_runtime_start(sc->host) == 0);
}
static void scenario_stop(scenario *sc)
{
    fipsd_runtime_shutdown(sc->host); CHECK(fipsd_runtime_run(sc->host) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(sc->host); fipsd_nostr_runtime_destroy(sc->r); fixture_destroy(sc->f);
    void *n; while (go_channel_try_receive(sc->o.notices, &n) == 0) free(n); go_channel_unref(sc->o.notices);
}
/* Next advert publish result, by relay. */
static notice advert_result(observer *o) { return wait_notice(o, PUBLISHED, NOSTR_KIND_FIPS_OVERLAY_ADVERT); }
/* A refetch result is FIFO behind every command and message the actor took
 * before it: whatever that work published has been answered by then. */
static void barrier(scenario *sc)
{
    CHECK(fipsd_nostr_runtime_refetch(sc->r, "1111111111111111111111111111111111111111111111111111111111111111"));
    (void)wait_notice(&sc->o, FETCHED, -1);
}
static notice boundary_of(observer *o, const char *text) { return wait_text(o, BOUNDARY, -1, text); }
/* nostrc-nlekg: OK false is classified by its NIP-01 prefix. rate-limited:
 * rides relay 0's backoff ladder to an accepted republish; blocked: at relay 1
 * is final for this endpoint set, across a reconnect's EOSE republish too. */
static void advert_refusals(fips_identity *me)
{
    fixture *f = fixture_start();
    fixture_reject(f, 0, NOSTR_KIND_FIPS_OVERLAY_ADVERT, 1, "rate-limited: slow down");
    fixture_reject(f, 1, NOSTR_KIND_FIPS_OVERLAY_ADVERT, -1, "blocked: no overlay adverts here");
    scenario sc; scenario_start(&sc, f, me);
    bool refused[2] = {false, false}; uint64_t refused_at = 0;
    for (;;) {
        notice n = advert_result(&sc.o); size_t i = strcmp(n.text, fixture_url(f, 0)) ? 1 : 0;
        /* The republish waited out relay 0's first 1 s backoff step. */
        if (n.ok) { CHECK(i == 0 && refused[0] && n.at - refused_at >= 900); break; }
        CHECK(!refused[i]); refused[i] = true; if (!i) refused_at = n.at;
    }
    CHECK(refused[1]);
    fixture_call(f, DISCONNECT, 1, NULL);
    (void)boundary_of(&sc.o, "connection lost"); CHECK(boundary_of(&sc.o, fixture_url(f, 1)).ok);
    barrier(&sc);
    size_t rejected[2], stored; char *json;
    fixture_counts(f, 0, &rejected[0], NULL); fixture_counts(f, 1, &rejected[1], NULL);
    CHECK(rejected[0] == 1 && rejected[1] == 1);
    char key[65]; fips_xonly_pubkey pk = fips_identity_pubkey(me); sodium_bin2hex(key, sizeof(key), pk.bytes, 32);
    json = fixture_latest(f, 0, NOSTR_KIND_FIPS_OVERLAY_ADVERT, key, &stored); CHECK(json && stored >= 1); free(json);
    json = fixture_latest(f, 1, NOSTR_KIND_FIPS_OVERLAY_ADVERT, key, &stored); CHECK(!json && !stored);
    scenario_stop(&sc);
    puts("advert OK false: rate-limited republished after backoff; blocked not retried across reconnect: OK");
}
/* nostrc-tukt2: a failed NIP-11 fetch is not a verdict. Relay 0 is re-probed
 * on its backoff ladder and joins without a restart; relay 1's document lacks
 * NIP-40 and it stays refused, never fetched again. */
static void nip11_ladder(fips_identity *me)
{
    fixture *f = fixture_start();
    fixture_nip11(f, 0, 1, false); fixture_nip11(f, 1, 0, true);
    scenario sc; scenario_start(&sc, f, me);
    CHECK(!boundary_of(&sc.o, "NIP-11 incompatible").ok);
    CHECK(!boundary_of(&sc.o, "NIP-11 unavailable; retrying").ok);
    CHECK(boundary_of(&sc.o, fixture_url(f, 0)).ok);
    notice n = advert_result(&sc.o); CHECK(n.ok && !strcmp(n.text, fixture_url(f, 0)));
    barrier(&sc);
    size_t fetches[2], stored;
    fixture_counts(f, 0, NULL, &fetches[0]); fixture_counts(f, 1, NULL, &fetches[1]);
    CHECK(fetches[0] == 2 && fetches[1] == 1);
    char key[65]; fips_xonly_pubkey pk = fips_identity_pubkey(me); sodium_bin2hex(key, sizeof(key), pk.bytes, 32);
    char *json = fixture_latest(f, 1, NOSTR_KIND_FIPS_OVERLAY_ADVERT, key, &stored); CHECK(!json && !stored);
    scenario_stop(&sc);
    puts("NIP-11: fetch failure re-probed on the backoff ladder and relay joined; unsupported document stays refused: OK");
}
/* nostrc-qtpj9.8: the node answers an open-discovery advert. An EOSE
 * catch-up offers it as the startup sweep; a refusal keeps it undelivered,
 * so the node's re-offer (not a sweep) offers it again; only an accepted
 * answer marks it delivered, after which a re-offer offers nothing. */
static bool pending_dial(void *user, const char *key, const fipsd_nostr_advert *a, bool sweep)
{
    observer *o = user; CHECK(a->endpoint_count == 1 && a->created_at); atomic_fetch_add(&o->dials, 1);
    (void)key; notify(o, DIAL, true, sweep, a->event_id); return false; /* handed to the node, not yet taken */
}
static void overlay_feedback(fips_identity *me, fips_identity *them)
{
    fixture *f = fixture_start(); fixture_call(f, HOLD_EOSE, 1, NULL);
    char key[65]; fips_xonly_pubkey pk = fips_identity_pubkey(them); sodium_bin2hex(key, sizeof key, pk.bytes, 32);
    char *old = advert(them, now_ms() / 1000 - 10, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, SEED, -1, old); free(old);
    char yaml[1024]; snprintf(yaml, sizeof yaml, "node:\n  rendezvous:\n    nostr:\n      enabled: true\n      policy: open\n      advertise: false\n      startup_sweep_delay_secs: 0\n      advert_relays: ['%s', '%s']\n      dm_relays: ['%s']\n", fixture_url(f, 0), fixture_url(f, 1), fixture_url(f, 0));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .dial_candidate = pending_dial, .local_advert = local,
        .advert_cached = cached, .boundary = boundary, .publish_result = published, .refetch_result = fetched};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    notice first = wait_notice(&o, DIAL, 1); CHECK(first.ok && strlen(first.text) == 64);
    CHECK(!wait_notice(&o, CACHED, -1).ok); /* E1 from history */
    CHECK(fipsd_nostr_runtime_overlay_result(r, key, first.text, false, "no overlay budget"));
    CHECK(fipsd_nostr_runtime_reoffer(r, 1));
    CHECK(wait_text(&o, DIAL, 0, first.text).ok);

    char *newer = advert(them, now_ms() / 1000, FIPSD_NOSTR_IDENTIFIER);
    fixture_call(f, INJECT, 1, newer); free(newer);
    CHECK(!wait_notice(&o, CACHED, -1).ok); /* E2 arrives before relay 1's EOSE */
    CHECK(atomic_load(&o.dials) == 2);
    CHECK(fipsd_nostr_runtime_overlay_result(r, key, first.text, true, "enqueued late"));
    CHECK(fipsd_nostr_runtime_refetch(r, key)); /* FIFO after the obsolete ACK */
    fixture_wait_refetch_req(f, 1);
    fixture_call(f, RELEASE_EOSE, 1, NULL);
    notice second = wait_notice(&o, DIAL, 0); CHECK(second.ok && strcmp(second.text, first.text));
    CHECK(wait_notice(&o, FETCHED, -1).value == FIPSD_REFETCH_SAME_ADVERT);
    CHECK(fipsd_nostr_runtime_overlay_result(r, key, second.text, true, "enqueued"));
    CHECK(fipsd_nostr_runtime_reoffer(r, 1));
    CHECK(fipsd_nostr_runtime_refetch(r, key)); (void)wait_notice(&o, FETCHED, -1); /* FIFO barrier */
    CHECK(atomic_load(&o.dials) == 3);
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
    puts("overlay feedback: catch-up is the startup sweep; a refusal is re-offered; only an accepted advert is delivered: OK");
}
/* The same authenticated offer takes a slot only for a configured traversal
 * peer. Startup/ingress are real: the relay's EOSE is the readiness barrier. */
static void offer_policy(fips_identity *me, fips_identity *them, const char *policy,
                         const char *peer_settings, bool expect_admitted)
{
    fixture *f = fixture_start();
    char npub[FIPS_NIP19_CAPACITY]; CHECK(fips_identity_npub(them, npub, sizeof npub) == FIPS_IDENTITY_OK);
    char yaml[2048];
    snprintf(yaml, sizeof yaml,
        "node: {rendezvous: {nostr: {enabled: true, policy: %s, advert_relays: ['%s'], dm_relays: ['%s'], stun_servers: ['stun.example.com:3478']}}}\n"
        "peers: [{npub: '%s', %s}]\n", policy, fixture_url(f, 0), fixture_url(f, 0), npub, peer_settings);
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    GoSwap *configs = go_swap_create(config, fipsd_config_free); CHECK(configs);
    fipsd_node *node = fipsd_node_create(configs, NULL); CHECK(node);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .traversal_offer = offer, .signal_admission = admission, .boundary = boundary};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, fipsd_node_get_context(node), driver); CHECK(r);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    fips_xonly_pubkey recipient = fips_identity_pubkey(me);
    char key[65]; sodium_bin2hex(key, sizeof key, recipient.bytes, 32);
    fipsd_nostr_traversal p = {.issued_at = now_ms(), .expires_at = now_ms() + 120000};
    strcpy(p.sender_npub, npub);
    CHECK(fips_identity_npub(me, p.recipient_npub, sizeof p.recipient_npub) == FIPS_IDENTITY_OK);
    unsigned want_offers = 0;
    for (unsigned i = 0; i < (strcmp(policy, "open") ? 3u : 1u); ++i) {
        if (i == 1) {
            fipsd_config *updated = fipsd_config_parse("peers: []", strlen("peers: []"), NULL); CHECK(updated);
            CHECK(go_swap_store(configs, updated)); /* remove */
        } else if (i == 2) {
            snprintf(yaml, sizeof yaml, "node: {rendezvous: {nostr: {enabled: true}}}\n"
                "peers: [{npub: '%s', addresses: [{transport: udp, addr: nat}]}]\n", npub);
            fipsd_config *updated = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(updated);
            CHECK(go_swap_store(configs, updated)); /* add via UDP NAT */
        }
        snprintf(p.session_id, sizeof p.session_id, "policy-%u", i);
        snprintf(p.nonce, sizeof p.nonce, "policy-nonce-%u", i);
        NostrEvent *e; CHECK(fipsd_nostr_traversal_build(them, key, &p, now_ms() / 1000, 120, &e) == FIPSD_NOSTR_OK);
        char *json = fipsd_nostr_event_json(e, true); CHECK(json); fixture_call(f, INJECT, 0, json); free(json); nostr_event_free(e);
        bool want = i == 0 ? expect_admitted : i == 2;
        CHECK(wait_text(&o, ADMISSION, -1, p.session_id).ok == want);
        if (want) { ++want_offers; CHECK(wait_text(&o, OFFERED, -1, p.session_id).ok); }
    }
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    CHECK(atomic_load(&o.offers) == want_offers);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    fipsd_node_destroy(node); go_swap_free(configs);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
}

/* nostrc-da3zw: a host peer_add/_remove replaces only the advert REQ, make
 * before break. The relay fans an offer out as the change's new REQ arrives,
 * the gap a re-REQ that drops its old subscription first leaves; it must
 * meet the traversal REQ and be admitted with no sender retry, ahead of an
 * offer sent after the change on the same connection. */
static char *offer_json(fips_identity *from, fips_identity *to, const char *session)
{
    fips_xonly_pubkey recipient = fips_identity_pubkey(to);
    char key[65]; sodium_bin2hex(key, sizeof key, recipient.bytes, 32);
    fipsd_nostr_traversal p = {.issued_at = now_ms(), .expires_at = now_ms() + 120000};
    CHECK(fips_identity_npub(from, p.sender_npub, sizeof p.sender_npub) == FIPS_IDENTITY_OK);
    CHECK(fips_identity_npub(to, p.recipient_npub, sizeof p.recipient_npub) == FIPS_IDENTITY_OK);
    snprintf(p.session_id, sizeof p.session_id, "%s", session);
    snprintf(p.nonce, sizeof p.nonce, "%s-nonce", session);
    NostrEvent *e; CHECK(fipsd_nostr_traversal_build(from, key, &p, now_ms() / 1000, 120, &e) == FIPSD_NOSTR_OK);
    char *json = fipsd_nostr_event_json(e, true); CHECK(json); nostr_event_free(e); return json;
}
/* A notice already received, without waiting for more. */
static bool received(observer *o, notice_kind kind, const char *text, bool *ok)
{
    for (size_t i = 0; i < o->count; ++i) if (wanted(&o->pending[i], kind, -1, text)) {
        *ok = o->pending[i].ok; memmove(&o->pending[i], &o->pending[i + 1], (--o->count - i) * sizeof(notice)); return true;
    }
    return false;
}
static void offer_in_gap(fixture *f, observer *o, fipsd_nostr_runtime *r, fips_identity *me, fips_identity *from,
    const char *session, const fips_identity *change, bool add, size_t burst, fips_identity **extra)
{
    char *json = offer_json(from, me, session); fixture_arm_on_req(f, 0, json); free(json);
    fips_xonly_pubkey k = fips_identity_pubkey(change);
    CHECK((add ? fipsd_nostr_runtime_add_peer(r, k.bytes) : fipsd_nostr_runtime_remove_peer(r, k.bytes)) == 0);
    for (size_t i = 0; i < burst; ++i) { k = fips_identity_pubkey(extra[i]); CHECK(fipsd_nostr_runtime_add_peer(r, k.bytes) == 0); }
    size_t reached, open; fixture_wait_req_fanout(f, 0, &reached, &open);
    char after[64]; snprintf(after, sizeof after, "%s-after", session);
    json = offer_json(from, me, after); fixture_call(f, INJECT, 0, json); free(json);
    CHECK(wait_text(o, ADMISSION, -1, after).ok);
    bool ok = false;
    CHECK(received(o, ADMISSION, session, &ok) && ok); /* in order on one connection: not lost */
    CHECK(reached == 1);
    /* Traversal and the one advert REQ: a superseded advert REQ is CLOSEd
     * (on the actor, before this REQ was opened). */
    CHECK(open == 2);
    CHECK(wait_text(o, OFFERED, -1, session).ok); CHECK(wait_text(o, OFFERED, -1, after).ok);
    CHECK(fipsd_nostr_runtime_session_finished(r, session)); CHECK(fipsd_nostr_runtime_session_finished(r, after));
}
static void offer_during_peer_change(fips_identity *me, fips_identity *them, fips_secp *secp)
{
    fixture *f = fixture_start();
    char yaml[1024]; snprintf(yaml, sizeof yaml, "node: {rendezvous: {nostr: {enabled: true, policy: configured_only, "
        "advertise: false, advert_relays: ['%s'], dm_relays: ['%s']}}}\n", fixture_url(f, 0), fixture_url(f, 0));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .traversal_offer = offer, .signal_admission = admission, .boundary = boundary};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    fips_identity *others[4];
    for (size_t i = 0; i < 4; ++i) CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &others[i]) == FIPS_IDENTITY_OK);
    offer_in_gap(f, &o, r, me, them, "added", them, true, 0, NULL);
    offer_in_gap(f, &o, r, me, them, "added-other", others[0], true, 0, NULL);
    offer_in_gap(f, &o, r, me, them, "removed", others[0], false, 0, NULL);
    /* A burst coalesces or supersedes a replacement still awaiting EOSE. */
    offer_in_gap(f, &o, r, me, them, "burst", others[0], true, 3, &others[1]);
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    CHECK(atomic_load(&o.offers) == 8);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    for (size_t i = 0; i < 4; ++i) fips_identity_destroy(others[i]);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
    puts("peer add/remove: advert REQ replaced make-before-break; an offer sent as it is re-REQd is admitted: OK");
}

/* Deliver an offer before external admission (as when the traversal gift
 * wrap overtakes the application acceptance). No resend or advert can help. */
static void early_offer(fips_identity *me, fips_identity *them, fips_secp *secp)
{
    fixture *f = fixture_start();
    char yaml[1024];
    snprintf(yaml, sizeof yaml, "node: {rendezvous: {nostr: {enabled: true, policy: configured_only, "
        "advertise: false, advert_relays: ['%s'], dm_relays: ['%s']}}}\n", fixture_url(f, 0), fixture_url(f, 0));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .traversal_offer = offer, .signal_admission = admission, .boundary = boundary};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_nostr_runtime_defer_early_offers(r);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);

    fips_identity *other;
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &other) == FIPS_IDENTITY_OK);
    char *json = offer_json(them, me, "before-admission");
    fixture_call(f, INJECT, 0, json); free(json);
    CHECK(!wait_text(&o, ADMISSION, -1, "before-admission").ok);
    json = offer_json(other, me, "stranger");
    fixture_call(f, INJECT, 0, json); free(json);
    CHECK(!wait_text(&o, ADMISSION, -1, "stranger").ok);
    CHECK(atomic_load(&o.offers) == 0);
    fips_xonly_pubkey key = fips_identity_pubkey(them);
    CHECK(fipsd_nostr_runtime_add_peer(r, key.bytes) == 0);
    CHECK(wait_text(&o, ADMISSION, -1, "before-admission").ok);
    CHECK(wait_text(&o, OFFERED, -1, "before-admission").ok);
    /* A valid new envelope of the consumed session cannot bypass replay
     * protection; the still-unadmitted other sender never gets an offer slot. */
    json = offer_json(them, me, "before-admission");
    fixture_call(f, INJECT, 0, json); free(json);
    CHECK(!wait_text(&o, ADMISSION, -1, "before-admission").ok);
    CHECK(atomic_load(&o.offers) == 1);

    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    fips_identity_destroy(other);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
}

/* nostrc-q9vyo: a relay may send any event on any REQ. A traversal offer it
 * sends on the advert REQ is not a signal: taken there, it would be routed
 * ahead of an earlier offer still queued on the traversal REQ, because the
 * pool drains one REQ after another. The advert sent after it on the same
 * REQ is the barrier (that REQ is delivered in order): once it has been
 * dialed, the stray offer had already reached the router if it was taken,
 * so it would be admitted before the offer sent next on the traversal REQ. */
static void stray_signal(fips_identity *me, fips_identity *them)
{
    fixture *f = fixture_start();
    char key[65]; fips_xonly_pubkey k = fips_identity_pubkey(them); sodium_bin2hex(key, sizeof key, k.bytes, 32);
    char *json = advert(them, now_ms() / 1000 - 10, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, SEED, 0, json); free(json);
    char yaml[1024]; snprintf(yaml, sizeof yaml, "node: {rendezvous: {nostr: {enabled: true, policy: configured_only, "
        "advertise: false, startup_sweep_delay_secs: 0, advert_relays: ['%s'], dm_relays: ['%s']}}}\n", fixture_url(f, 0), fixture_url(f, 0));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .dial_candidate = dial, .traversal_offer = offer,
        .signal_admission = admission, .boundary = boundary};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    CHECK(fipsd_nostr_runtime_add_peer(r, k.bytes) == 0);
    CHECK(wait_text(&o, DIAL, -1, key).ok); /* the replacement advert REQ, holding them, at its EOSE */
    json = offer_json(them, me, "stray"); fixture_call(f, INJECT_STRAY, 0, json); free(json);
    json = advert(them, now_ms() / 1000, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, INJECT_MATCHING, 0, json); free(json);
    CHECK(wait_text(&o, DIAL, -1, key).ok); /* after the stray offer, on the same REQ */
    json = offer_json(them, me, "sent"); fixture_call(f, INJECT_MATCHING, 0, json); free(json);
    CHECK(wait_text(&o, ADMISSION, -1, "sent").ok);
    bool ok; CHECK(!received(&o, ADMISSION, "stray", &ok));
    CHECK(wait_text(&o, OFFERED, -1, "sent").ok);
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    CHECK(atomic_load(&o.offers) == 1);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
    puts("an offer a relay sends on the advert REQ is not a signal; the traversal REQ's stay in order: OK");
}

/* Same wire envelope as traversal, but with the Metadesk presence body. */
static char *presence_json(fips_identity *sender, fips_identity *recipient, const char *body)
{
    const int64_t at = (int64_t)(now_ms() / 1000);
    char from[65], to[65], sk[65];
    fips_xonly_pubkey key = fips_identity_pubkey(sender);
    sodium_bin2hex(from, sizeof from, key.bytes, 32);
    key = fips_identity_pubkey(recipient);
    sodium_bin2hex(to, sizeof to, key.bytes, 32);

    NostrEvent *rumor = nostr_nip17_create_rumor(from, to, body, at); CHECK(rumor);
    fn_secret(sender, sk);
    NostrEvent *seal = nostr_nip17_create_seal(rumor, sk, to); CHECK(seal);
    sodium_memzero(sk, sizeof sk); nostr_event_free(rumor);

    char *esk = NULL, *epk = NULL;
    CHECK(nostr_nip59_create_ephemeral_key(&esk, &epk) == 0);
    NostrEvent *wrap = nostr_nip59_wrap(seal, to, esk); CHECK(wrap);
    nostr_event_free(seal); free(epk);
    nostr_event_set_kind(wrap, NOSTR_KIND_FIPS_TRAVERSAL);
    nostr_event_set_created_at(wrap, at);
    CHECK(nostr_nip40_set_expiration(wrap, at + 120) == 0);
    CHECK(nostr_event_sign(wrap, esk) == 0);
    sodium_memzero(esk, strlen(esk)); free(esk);
    CHECK(wrap->tags->count == 2 && !strcmp(fn_tag(wrap, "p"), to));

    /* Prove the fixture opens as presence, not merely that bad ciphertext
     * would be ignored. Both envelope signatures and the unsigned id bind. */
    fn_secret(recipient, sk);
    seal = nostr_nip59_unwrap_kind(wrap, sk, NOSTR_KIND_FIPS_TRAVERSAL);
    CHECK(seal && seal->kind == NOSTR_KIND_SEAL && seal->tags->count == 0 && !strcmp(seal->pubkey, from));
    rumor = nostr_nip17_unwrap_seal(seal, sk);
    sodium_memzero(sk, sizeof sk);
    CHECK(rumor && rumor->kind == NOSTR_KIND_DIRECT_MESSAGE && !rumor->sig);
    CHECK(!strcmp(rumor->pubkey, from) && !strcmp(fn_tag(rumor, "p"), to));
    CHECK(!strcmp(rumor->content, body));
    nostr_event_free(rumor); nostr_event_free(seal);

    fipsd_nostr_traversal out = {.session_id = "untouched"};
    fipsd_nostr_freshness fresh = FIPSD_NOSTR_FRESH;
    CHECK(fipsd_nostr_traversal_open(recipient, wrap, (uint64_t)at * 1000, 120000, &out, &fresh)
        == FIPSD_NOSTR_INVALID);
    CHECK(!strcmp(out.session_id, "untouched") && fresh == FIPSD_NOSTR_FRESH);
    char *json = fipsd_nostr_event_json(wrap, true); CHECK(json);
    nostr_event_free(wrap); return json;
}

static void presence_not_traversal(fips_identity *me, fips_identity *configured, fips_secp *secp)
{
    static const char *const bodies[] = {
        "{\"type\":\"presence_query\",\"v\":1,\"nonce\":\"0123456789abcdef0123456789abcdef\"}",
        "{\"type\":\"presence_reply\",\"v\":1,\"nonce\":\"0123456789abcdef0123456789abcdef\",\"available_to_request\":true}",
    };
    fips_identity *unknown;
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &unknown) == FIPS_IDENTITY_OK);
    fixture *f = fixture_start();
    char npub[FIPS_NIP19_CAPACITY];
    CHECK(fips_identity_npub(configured, npub, sizeof npub) == FIPS_IDENTITY_OK);
    char yaml[1024];
    snprintf(yaml, sizeof yaml,
        "node: {rendezvous: {nostr: {enabled: true, policy: configured_only, advertise: false, "
        "seen_sessions_max_entries: 1, advert_relays: ['%s'], dm_relays: ['%s']}}}\n"
        "peers: [{npub: '%s', via_nostr: true}]\n", fixture_url(f, 0), fixture_url(f, 0), npub);
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)}; CHECK(o.notices);
    fipsd_rendezvous_driver driver = {.user = &o, .dial_candidate = dial, .traversal_offer = offer,
        .traversal_answer = answer, .signal_admission = admission, .boundary = boundary, .publish_result = published};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r);
    fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);

    fips_identity *senders[] = {configured, unknown};
    for (size_t i = 0; i < sizeof senders / sizeof *senders; ++i)
        for (size_t j = 0; j < sizeof bodies / sizeof *bodies; ++j) {
            char *json = presence_json(senders[i], me, bodies[j]);
            fixture_call(f, INJECT_MATCHING, 0, json); free(json);
        }

    /* A genuine offer is the in-order barrier on the same traversal REQ.
     * Only it reaches admission and the worker handoff (where punch, answer
     * and peer setup would start). It must also get the sole replay slot. */
    char *json = offer_json(configured, me, "after-presence");
    fixture_call(f, INJECT_MATCHING, 0, json); free(json);
    notice admitted = wait_notice(&o, ADMISSION, -1);
    CHECK(admitted.ok && !strcmp(admitted.text, "after-presence"));
    CHECK(wait_text(&o, OFFERED, -1, "after-presence").ok);
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    CHECK(atomic_load(&o.offers) == 1 && atomic_load(&o.answers) == 0 && atomic_load(&o.dials) == 0);
    CHECK(o.count == 0);
    void *n; CHECK(go_channel_try_receive(o.notices, &n) != 0);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    go_channel_unref(o.notices); fips_identity_destroy(unknown);
    puts("kind 21059 presence query/reply rejected at traversal rumor parsing; next offer admitted: OK");
}

/* A relay that refuses a replacement advert REQ: a verdict on the connection
 * (restricted:) keeps the advert REQ it serves, so a held author's live advert
 * still arrives; a cap (error:) makes room, and the pool's reissue after its
 * backoff brings every held author's advert. */
static void replacement_refused(fips_identity *me, fips_secp *secp)
{
    fixture *f = fixture_start();
    fips_identity *peers[3]; char keys[3][65];
    for (size_t i = 0; i < 3; ++i) {
        CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &peers[i]) == FIPS_IDENTITY_OK);
        fips_xonly_pubkey k = fips_identity_pubkey(peers[i]); sodium_bin2hex(keys[i], sizeof keys[i], k.bytes, 32);
        char *json = advert(peers[i], now_ms() / 1000 - 10, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, SEED, 0, json); free(json);
    }
    char yaml[1024]; snprintf(yaml, sizeof yaml, "node: {rendezvous: {nostr: {enabled: true, policy: configured_only, "
        "advertise: false, startup_sweep_delay_secs: 0, advert_relays: ['%s'], dm_relays: ['%s']}}}\n", fixture_url(f, 0), fixture_url(f, 0));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .dial_candidate = dial, .boundary = boundary};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    fips_xonly_pubkey k = fips_identity_pubkey(peers[0]);
    CHECK(fipsd_nostr_runtime_add_peer(r, k.bytes) == 0);
    CHECK(wait_text(&o, DIAL, -1, keys[0]).ok); /* replaced at its EOSE */
    fixture_refuse_req(f, 0, "restricted: not for this key");
    k = fips_identity_pubkey(peers[1]); CHECK(fipsd_nostr_runtime_add_peer(r, k.bytes) == 0);
    CHECK(fixture_wait_req_refused(f, 0) == 2);
    char *json = advert(peers[0], now_ms() / 1000, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, INJECT, 0, json); free(json);
    CHECK(wait_text(&o, DIAL, -1, keys[0]).ok); /* the kept advert REQ, after the CLOSED (one connection) */
    fixture_refuse_req(f, 0, "error: too many subscriptions");
    k = fips_identity_pubkey(peers[2]); CHECK(fipsd_nostr_runtime_add_peer(r, k.bytes) == 0);
    CHECK(fixture_wait_req_refused(f, 0) == 2); /* traversal and the kept advert REQ */
    CHECK(!wait_notice(&o, BOUNDARY, -1).ok); /* room made: no advert REQ until the reissue */
    CHECK(wait_text(&o, DIAL, -1, keys[1]).ok && wait_text(&o, DIAL, -1, keys[2]).ok);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    for (size_t i = 0; i < 3; ++i) fips_identity_destroy(peers[i]);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
    puts("refused replacement advert REQ: restricted keeps the served one; a cap makes room and recovers: OK");
}
/* nostrc-bubmr: every REQ carries one filter, so a relay whose NIP-11 caps
 * limitation.max_filters at 1 is usable. Both relays enforce that cap (CLOSED
 * on a REQ with more): the traversal and advert REQs, the advert REQ's
 * replacement and the one-result refetch all reach them, none over it. */
static void one_filter_relays(fips_identity *me, fips_secp *secp)
{
    fixture *f = fixture_start();
    fixture_max_filters(f, 0, 1); fixture_max_filters(f, 1, 1);
    fips_identity *peer; char key[65];
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &peer) == FIPS_IDENTITY_OK);
    fips_xonly_pubkey k = fips_identity_pubkey(peer); sodium_bin2hex(key, sizeof key, k.bytes, 32);
    char *json = advert(peer, now_ms() / 1000 - 10, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, SEED, -1, json); free(json);
    char yaml[1024]; snprintf(yaml, sizeof yaml, "node: {rendezvous: {nostr: {enabled: true, policy: configured_only, "
        "advertise: true, startup_sweep_delay_secs: 0, advert_relays: ['%s', '%s'], dm_relays: ['%s', '%s']}}}\n",
        fixture_url(f, 0), fixture_url(f, 1), fixture_url(f, 0), fixture_url(f, 1));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .dial_candidate = dial, .local_advert = local,
        .boundary = boundary, .publish_result = published, .refetch_result = fetched};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    /* Live at both, not "NIP-11 incompatible". */
    notice live[2] = {wait_notice(&o, BOUNDARY, -1), wait_notice(&o, BOUNDARY, -1)};
    CHECK(live[0].ok && live[1].ok && strcmp(live[0].text, live[1].text));
    CHECK(advert_result(&o).ok && advert_result(&o).ok);
    CHECK(fipsd_nostr_runtime_add_peer(r, k.bytes) == 0);
    CHECK(wait_text(&o, DIAL, -1, key).ok); /* from the replacement advert REQ's replay */
    CHECK(fipsd_nostr_runtime_refetch(r, key));
    CHECK(wait_notice(&o, FETCHED, -1).value == FIPSD_REFETCH_SAME_ADVERT); /* answered by both relays */
    for (size_t i = 0; i < 2; ++i) {
        size_t reqs, over;
        fixture_req_counts(f, i, &reqs, &over);
        /* Traversal, advert, its replacement (sent to both in one pass,
         * before the DIAL), the refetch (same connection, answered). */
        CHECK(reqs >= 4 && over == 0);
    }
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f); fips_identity_destroy(peer);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
    puts("NIP-11 max_filters 1: both relays usable, every REQ (traversal, advert, replacement, refetch) one filter: OK");
}

/* nostrc-iyyk8: the one-result refetch shares the relay's connection, so it
 * counts against max_subscriptions. Relay 0, the advert and signal relay,
 * enforces 3 open REQs per connection. A held author's replacement advert
 * REQ is in flight (its EOSE held: traversal, advert and replacement open)
 * when a refetch starts. When the cap is stated in NIP-11 the refetch is
 * counted: the replacement takes over at once and the refetch fits, with
 * no refusal. When it is not stated the relay CLOSEs the refetch ("error:")
 * and the replacement takes over then, as at a replacement's CLOSED
 * (nostrc-da3zw), and the refetch is sent again. Either way the refetch
 * reaches the relay and completes rather than reporting SKIPPED. */
static void capped_subscriptions(fips_identity *me, fips_secp *secp, bool stated)
{
    fixture *f = fixture_start();
    fixture_max_subscriptions(f, 0, 3, stated);
    fips_identity *peer, *stranger; char key[65];
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &peer) == FIPS_IDENTITY_OK);
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &stranger) == FIPS_IDENTITY_OK);
    fips_xonly_pubkey k = fips_identity_pubkey(peer); sodium_bin2hex(key, sizeof key, k.bytes, 32);
    char *json = advert(peer, now_ms() / 1000 - 10, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, SEED, 0, json); free(json);
    char yaml[1024]; snprintf(yaml, sizeof yaml, "node: {rendezvous: {nostr: {enabled: true, policy: configured_only, "
        "advertise: false, startup_sweep_delay_secs: 0, advert_relays: ['%s'], dm_relays: ['%s']}}}\n", fixture_url(f, 0), fixture_url(f, 0));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .dial_candidate = dial, .boundary = boundary, .refetch_result = fetched};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    /* The replacement's EOSE is held; its REQ's arrival is the barrier (an
     * advert by an author no filter holds fans out to nothing). */
    fixture_call(f, HOLD_EOSE, 0, NULL);
    json = advert(stranger, now_ms() / 1000, FIPSD_NOSTR_IDENTIFIER); fixture_arm_on_req(f, 0, json); free(json);
    CHECK(fipsd_nostr_runtime_add_peer(r, k.bytes) == 0);
    size_t reached, open; fixture_wait_req_fanout(f, 0, &reached, &open);
    CHECK(reached == 0 && open == 2); /* traversal and advert, then the replacement */
    CHECK(fipsd_nostr_runtime_refetch(r, key));
    fixture_wait_refetch_req(f, 0); /* registered: under the cap */
    fixture_call(f, RELEASE_EOSE, 0, NULL);
    int outcome = wait_notice(&o, FETCHED, -1).value;
    CHECK(outcome == FIPSD_REFETCH_SAME_ADVERT || outcome == FIPSD_REFETCH_REFRESHED);
    CHECK(fixture_subs_refused(f, 0) == (stated ? 0u : 1u));
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    fips_identity_destroy(peer); fips_identity_destroy(stranger);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
    printf("max_subscriptions 3 (%s): a refetch beside a replacement advert REQ %s: OK\n",
        stated ? "stated" : "unstated", stated ? "is counted; the replacement takes over first" :
        "is CLOSED once; the replacement takes over and it is sent again");
}

/* Audit follow-up to nostrc-iyyk8: a refetch the relay CLOSEs with
 * "rate-limited:" is sent again once, and not before the relay's backoff
 * deadline (its ladder, at least 1000 ms once live): never at once, even
 * where a replacement advert REQ is in flight (its EOSE held) and an
 * "error:" cap would make room and resend at once. The second REQ is
 * registered and the refetch completes. */
static void rate_limited_refetch(fips_identity *me, fips_secp *secp)
{
    fixture *f = fixture_start();
    fips_identity *peer, *stranger; char key[65];
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &peer) == FIPS_IDENTITY_OK);
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &stranger) == FIPS_IDENTITY_OK);
    fips_xonly_pubkey k = fips_identity_pubkey(peer); sodium_bin2hex(key, sizeof key, k.bytes, 32);
    char *json = advert(peer, now_ms() / 1000 - 10, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, SEED, 0, json); free(json);
    char yaml[1024]; snprintf(yaml, sizeof yaml, "node: {rendezvous: {nostr: {enabled: true, policy: configured_only, "
        "advertise: false, startup_sweep_delay_secs: 0, advert_relays: ['%s'], dm_relays: ['%s']}}}\n", fixture_url(f, 0), fixture_url(f, 0));
    fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), NULL); CHECK(config);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .dial_candidate = dial, .boundary = boundary, .refetch_result = fetched};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    fixture_call(f, HOLD_EOSE, 0, NULL);
    json = advert(stranger, now_ms() / 1000, FIPSD_NOSTR_IDENTIFIER); fixture_arm_on_req(f, 0, json); free(json);
    CHECK(fipsd_nostr_runtime_add_peer(r, k.bytes) == 0);
    size_t reached, open; fixture_wait_req_fanout(f, 0, &reached, &open);
    CHECK(open == 2); /* traversal and advert, then the replacement */
    fixture_refuse_req(f, 0, "rate-limited: slow down");
    uint64_t asked = mono_ms();
    CHECK(fipsd_nostr_runtime_refetch(r, key));
    CHECK(fixture_wait_req_refused(f, 0) == 3); /* the refetch; traversal, advert, replacement open */
    fixture_wait_refetch_req(f, 0);             /* sent again, registered */
    uint64_t waited = mono_ms() - asked;
    CHECK(waited >= 1000);
    fixture_call(f, RELEASE_EOSE, 0, NULL);
    int outcome = wait_notice(&o, FETCHED, -1).value;
    CHECK(outcome != FIPSD_REFETCH_SKIPPED);
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r); fixture_destroy(f);
    fips_identity_destroy(peer); fips_identity_destroy(stranger);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
    printf("refetch CLOSED rate-limited: sent again after %llu ms (the relay's backoff), not at once; completed: OK\n",
        (unsigned long long)waited);
}

int main(void)
{
    CHECK(sodium_init() >= 0); pure(); resolved_hostname();
    fixture *f = fixture_start();
    fixture_call(f, HOLD_EOSE, -1, NULL);
    fips_secp *secp; CHECK(fips_identity_init_secp(fipsd_host_os_entropy(), &secp) == FIPS_IDENTITY_OK);
    fips_identity *me, *them;
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &me) == FIPS_IDENTITY_OK);
    CHECK(fips_identity_generate(secp, fipsd_host_os_entropy(), &them) == FIPS_IDENTITY_OK);
    fips_xonly_pubkey their_key = fips_identity_pubkey(them), my_key = fips_identity_pubkey(me);
    char key[65], mine[65]; sodium_bin2hex(key, sizeof(key), their_key.bytes, 32); sodium_bin2hex(mine, sizeof(mine), my_key.bytes, 32);
    uint64_t at = now_ms() / 1000;
    char *old = advert(them, at - 10, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, SEED, -1, old); free(old);
    char yaml[2048]; snprintf(yaml, sizeof(yaml), "node:\n  rendezvous:\n    nostr:\n      enabled: true\n      policy: open\n      seen_sessions_max_entries: 2\n      startup_sweep_delay_secs: 1\n      advert_relays: ['%s', '%s']\n      dm_relays: ['%s', '%s']\n", fixture_url(f, 0), fixture_url(f, 1), fixture_url(f, 0), fixture_url(f, 1));
    fipsd_config_log log = {0}; fipsd_config *config = fipsd_config_parse(yaml, strlen(yaml), &log); CHECK(config); fipsd_config_log_clear(&log);
    observer o = {.notices = go_channel_create(256)};
    fipsd_rendezvous_driver driver = {.user = &o, .dial_candidate = dial, .local_advert = local,
        .traversal_offer = offer, .traversal_answer = answer, .signal_admission = admission,
        .advert_cached = cached, .boundary = boundary, .publish_result = published, .refetch_result = fetched};
    fipsd_nostr_runtime *r = fipsd_nostr_runtime_create(config, me, NULL, driver); CHECK(r); fipsd_config_free(config);
    fipsd_runtime_config rc; fipsd_runtime_config_default(&rc); rc.handle_signals = false; rc.workers = 2;
    fipsd_runtime *host = fipsd_runtime_create(&rc); CHECK(host);
    CHECK(fipsd_runtime_register(host, fipsd_nostr_runtime_subsystem(r)) == 0 && fipsd_runtime_start(host) == 0);
    CHECK(!wait_notice(&o, CACHED, -1).ok); CHECK(atomic_load(&o.dials) == 0);
    uint64_t released_at = mono_ms();
    fixture_call(f, RELEASE_EOSE, -1, NULL);
    notice swept = wait_notice(&o, DIAL, -1);
    CHECK(swept.ok && swept.at >= released_at + 1000);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    CHECK(wait_notice(&o, PUBLISHED, NOSTR_KIND_FIPS_OVERLAY_ADVERT).ok);
    CHECK(wait_notice(&o, BOUNDARY, -1).ok);
    CHECK(atomic_load(&o.dials) == 1); /* identical history at two relays */
    char *newer = advert(them, at - 5, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, SEED, 0, newer); free(newer);
    char *forged = forge(advert(them, at - 1, FIPSD_NOSTR_IDENTIFIER));
    fixture_call(f, SEED_FORGED, 1, forged);
    CHECK(fipsd_nostr_runtime_refetch(r, key)); CHECK(wait_notice(&o, FETCHED, -1).value == FIPSD_REFETCH_REFRESHED);
    CHECK(fipsd_nostr_runtime_refetch(r, key)); CHECK(wait_notice(&o, FETCHED, -1).value == FIPSD_REFETCH_SAME_ADVERT);
    char *live = advert(them, at, FIPSD_NOSTR_IDENTIFIER); fixture_call(f, INJECT, -1, live); free(live);
    CHECK(wait_notice(&o, DIAL, -1).ok); CHECK(fipsd_nostr_runtime_refetch(r, key));
    CHECK(wait_notice(&o, FETCHED, -1).value == FIPSD_REFETCH_SAME_ADVERT); CHECK(atomic_load(&o.dials) == 2);
    fixture_call(f, AUTH_CLOSED, 0, NULL); CHECK(wait_notice(&o, PUBLISHED, NOSTR_KIND_CLIENT_AUTHENTICATION).ok);
    CHECK(!wait_notice(&o, BOUNDARY, -1).ok);
    notice resumed;
    do { resumed = wait_notice(&o, BOUNDARY, -1); } while (!resumed.ok || strcmp(resumed.text, fixture_url(f, 0)));
    CHECK(atomic_load(&o.dials) == 2); /* re-REQ backfill is idempotent */
    fixture_call(f, DISCONNECT, 0, NULL); CHECK(!wait_notice(&o, BOUNDARY, -1).ok);
    do { resumed = wait_notice(&o, BOUNDARY, -1); } while (!resumed.ok || strcmp(resumed.text, fixture_url(f, 0)));
    CHECK(atomic_load(&o.dials) == 2);
    fixture_call(f, CLEAR, -1, NULL); fixture_call(f, SEED_FORGED, 1, forged); free(forged);
    CHECK(fipsd_nostr_runtime_refetch(r, key)); CHECK(wait_notice(&o, FETCHED, -1).value == FIPSD_REFETCH_EVICTED);
    fixture_call(f, CLEAR, -1, NULL);
    char *wrong = advert(them, at + 1, "other-overlay"); fixture_call(f, SEED, -1, wrong); free(wrong);
    CHECK(fipsd_nostr_runtime_refetch(r, key)); CHECK(wait_notice(&o, FETCHED, -1).value == FIPSD_REFETCH_SKIPPED);
    for (int i = 0; i < 3; ++i) {
        fipsd_nostr_traversal p = {.issued_at = now_ms(), .expires_at = now_ms() + 120000};
        CHECK(fips_identity_npub(them, p.sender_npub, sizeof(p.sender_npub)) == FIPS_IDENTITY_OK);
        CHECK(fips_identity_npub(me, p.recipient_npub, sizeof(p.recipient_npub)) == FIPS_IDENTITY_OK);
        snprintf(p.session_id, sizeof(p.session_id), "session-%d", i); snprintf(p.nonce, sizeof(p.nonce), "nonce-%d", i);
        NostrEvent *e; CHECK(fipsd_nostr_traversal_build(them, mine, &p, now_ms() / 1000, 120, &e) == FIPSD_NOSTR_OK);
        char *json = fipsd_nostr_event_json(e, true); CHECK(json); fixture_call(f, INJECT, -1, json); free(json); nostr_event_free(e);
        notice n = wait_notice(&o, ADMISSION, -1); CHECK(n.ok == (i < 2));
        if (i < 2) CHECK(wait_notice(&o, OFFERED, -1).ok);
    }
    CHECK(atomic_load(&o.offers) == 2);
    /* Full responder replay memory must not prevent our own pending answer. */
    fipsd_nostr_traversal sent = {.issued_at = now_ms(), .expires_at = now_ms() + 120000};
    CHECK(fips_identity_npub(me, sent.sender_npub, sizeof(sent.sender_npub)) == FIPS_IDENTITY_OK);
    CHECK(fips_identity_npub(them, sent.recipient_npub, sizeof(sent.recipient_npub)) == FIPS_IDENTITY_OK);
    strcpy(sent.session_id, "outbound"); strcpy(sent.nonce, "outbound-nonce");
    CHECK(fipsd_nostr_runtime_send_signal(r, key, &sent));
    CHECK(wait_notice(&o, PUBLISHED, NOSTR_KIND_FIPS_TRAVERSAL).ok);
    CHECK(wait_notice(&o, PUBLISHED, NOSTR_KIND_FIPS_TRAVERSAL).ok);
    fipsd_nostr_traversal reply = {.answer = true, .has_reason = true, .has_offer_received_at = true, .offer_received_at = now_ms(),
        .issued_at = now_ms(), .expires_at = now_ms() + 120000};
    strcpy(reply.reason, "busy"); strcpy(reply.session_id, sent.session_id); strcpy(reply.in_reply_to, sent.nonce);
    strcpy(reply.sender_npub, sent.recipient_npub); strcpy(reply.recipient_npub, sent.sender_npub);
    NostrEvent *answer_event; CHECK(fipsd_nostr_traversal_build(them, mine, &reply, now_ms() / 1000, 120, &answer_event) == FIPSD_NOSTR_OK);
    char *answer_json = fipsd_nostr_event_json(answer_event, true); CHECK(answer_json);
    fixture_call(f, INJECT, -1, answer_json); free(answer_json); nostr_event_free(answer_event);
    CHECK(wait_notice(&o, ANSWERED, -1).ok); CHECK(atomic_load(&o.answers) == 1);
    /* Every publish checks negative OK too, not just successful sends. */
    fixture_call(f, REJECT_PUBLISH, 1, NULL);
    fipsd_nostr_traversal outgoing = {.issued_at = now_ms(), .expires_at = now_ms() + 120000, .answer = true};
    CHECK(fips_identity_npub(me, outgoing.sender_npub, sizeof(outgoing.sender_npub)) == FIPS_IDENTITY_OK);
    CHECK(fips_identity_npub(them, outgoing.recipient_npub, sizeof(outgoing.recipient_npub)) == FIPS_IDENTITY_OK);
    strcpy(outgoing.session_id, "refusal"); strcpy(outgoing.in_reply_to, "offer-nonce");
    CHECK(fipsd_nostr_runtime_send_signal(r, key, &outgoing));
    CHECK(wait_notice(&o, PUBLISHED, NOSTR_KIND_FIPS_TRAVERSAL).ok);
    CHECK(!wait_notice(&o, PUBLISHED, NOSTR_KIND_FIPS_TRAVERSAL).ok);
    fipsd_runtime_shutdown(host); CHECK(fipsd_runtime_run(host) == FIPSD_RUN_OK);
    fipsd_runtime_destroy(host); fipsd_nostr_runtime_destroy(r);
    fixture_destroy(f);
    void *n; while (go_channel_try_receive(o.notices, &n) == 0) free(n); go_channel_unref(o.notices);
    advert_refusals(me); nip11_ladder(me); overlay_feedback(me, them);
    offer_policy(me, them, "configured_only", "addresses: [{transport: udp, addr: '8.8.8.8:2121'}]", false);
    offer_policy(me, them, "configured_only", "addresses: [{transport: udp, addr: nat}]", true);
    offer_policy(me, them, "disabled", "via_nostr: true", true);
    offer_during_peer_change(me, them, secp);
    early_offer(me, them, secp);
    stray_signal(me, them);
    presence_not_traversal(me, them, secp);
    replacement_refused(me, secp);
    one_filter_relays(me, secp);
    capped_subscriptions(me, secp, true);
    capped_subscriptions(me, secp, false);
    rate_limited_refetch(me, secp);
    fips_identity_destroy(them); fips_identity_destroy(me); fips_identity_destroy_secp(secp);
    puts("Nostr runtime: local WebSocket relay, OK/EOSE/CLOSED/AUTH, dedupe, refetch, sessions, freshness, failures passed");
    return 0;
}
