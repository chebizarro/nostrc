/* nostrc-3r1yt: the control `connect` (a fresh dial) and `disconnect` replies
 * are upstream 6e44e88b's, byte for byte. api_connect answers a dial with
 * {npub, address, transport, refreshed: false}; api_disconnect answers
 * {npub, disconnected: true}, and "peer not found: <npub>" for a peer it does
 * not hold. Upstream's serde_json (no preserve_order) sorts keys, as fipsd's
 * control protocol does, so each reply's data is compared with the upstream
 * serialization as a string. Every wait is a notice or a converged view;
 * nothing sleeps.
 * nostrc-jck95: a disconnect for a peer this node is only dialling is
 * "peer not found" and the dial runs on, as api_disconnect consults only
 * its peers; an npub it cannot read is refused in PeerIdentity::from_npub's
 * words, each case's text taken from upstream (the daemon's bech32 0.12
 * links its std feature). */
#include "node_test.h"
#include <ctype.h>

static const char *yaml_a =
    "node: {identity: {nsec: '1111111111111111111111111111111111111111111111111111111111111111', persistent: true}, control: {enabled: false}}";
static const char *yaml_b =
    "node: {identity: {nsec: '2222222222222222222222222222222222222222222222222222222222222222', persistent: true}, control: {enabled: false}}";

static json_t *command(test_node *n, const char *name, json_t *params)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    fipsd_control_request_context rc = {
        .deadline_ns = (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec + NT_WAIT_MS * UINT64_C(1000000)};
    fipsd_control_provider provider = fipsd_node_handlers_provider(n->h);
    json_t *reply = provider.command(provider.user, name, params, &rc);
    json_decref(params);
    assert(reply);
    return reply;
}
/* The reply's data (or, for an error, its message), as fipsd serializes it,
 * must be the upstream text `want`. */
static void expect(const char *what, json_t *reply, const char *status, const char *want)
{
    assert(!strcmp(json_string_value(json_object_get(reply, "status")), status));
    char *got = !strcmp(status, "ok") ? json_dumps(json_object_get(reply, "data"), JSON_SORT_KEYS | JSON_COMPACT)
                                      : strdup(json_string_value(json_object_get(reply, "message")));
    printf("%s: %s\n", what, got ? got : "(null)"); fflush(stdout);
    assert(got && !strcmp(got, want));
    free(got); json_decref(reply);
}

/* Pending handshake legs in the view a command published before replying. */
static size_t legs(test_node *n)
{
    GoRefPtr ref = nt_snapshot(n);
    assert(ref.ptr);
    size_t count = ((const fipsd_control_snapshot *)ref.ptr)->connections_count;
    go_refptr_release(&ref);
    return count;
}
/* Each of from_npub's refusals, and upstream 6e44e88b's reply text for it. */
static const struct { const char *npub, *reason; } refused[] = {
    {"", "bech32 decoding error: parsing failed"},
    {"npub1notvalid", "bech32 decoding error: parsing failed"},
    {"npubxnlkhgjxc3r5e9lw28ugl2zwwy6dkyt7t7xuhyx7hhd4rp9syddayjjwrnm", "bech32 decoding error: parsing failed"},
    {"npub1wk2wppsg8ey24a4r4g6zps6egmsmuux3q5r7t0ppp7jr8844whvszey6jt",
     "bech32 decoding error: no valid bech32 or bech32m checksum"},
    {"A1", "bech32 decoding error: no valid bech32 or bech32m checksum"},
    {"nprofile17zn67ls97la6h7lur8utyxpj0zz7464y53zcqRux7v25plgcfztqdw9z9t",
     "invalid npub: expected 'npub' prefix, got 'nprofile'"},
    {"npub106246s", "invalid npub: expected 32 bytes, got 0"},
    {"NPUB19DWXSKM2GP4ZHJL30RH8QNE6X5VCU550N7DXMJ5Z8H2GV20LKV5HNJCD", "invalid npub: expected 32 bytes, got 31"},
    {"npub1drsqe47j2zauz4f6hsn572v9f7edxjnker7j3eykx47kapqs9w2sf4p2ne", "invalid secret key: malformed public key"},
    {"npub1nlkhgjxc3r5e9lw28ugl2zwwy6dkyt7t7xuhyx7hhd4rp9syddayjjwrnm",
     "invalid npub: not the NIP-19 form (bech32 checksum, zero padding bits)"},
};
/* A valid npub no node here holds: a dial to it is never answered. */
static const char *npub_c = "npub1wk2wppsg8ey24a4r4g6zps6egmsmuux3q7r7t0ppp7jr8844whvszey6jt";

int main(void)
{
    fipsd_runtime_config rcfg; fipsd_runtime_config_default(&rcfg);
    rcfg.workers = 2; rcfg.handle_signals = false;
    fipsd_runtime *rt = fipsd_runtime_create(&rcfg); assert(rt);
    fipsd_loopback_network *net = fipsd_loopback_network_create(); assert(net);
    fipsd_node_handlers_config cfg; fipsd_node_handlers_config_default(&cfg);
    cfg.peer_capacity = 4; cfg.tree_peer_capacity = 4; cfg.session_capacity = 4;
    cfg.cache_entries = 64; cfg.notice_capacity = 256;
    test_node a, b;
    assert(nt_init(&a, net, "A", "loop:a", yaml_a, &cfg, 1));
    assert(nt_init(&b, net, "B", "loop:b", yaml_b, &cfg, 1));
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(a.node)) == 0);
    assert(fipsd_runtime_register(rt, fipsd_node_subsystem(b.node)) == 0);
    assert(fipsd_runtime_start(rt) == 0);
    nt_identity(&a); nt_identity(&b);
    char npub[FIPS_NIP19_CAPACITY], want[512];
    assert(fips_peer_identity_npub(&b.identity, npub, sizeof npub) == FIPS_IDENTITY_OK);

    /* A fresh dial: upstream api_connect's initiate_peer_connection reply. */
    snprintf(want, sizeof want, "{\"address\":\"loop:b\",\"npub\":\"%s\",\"refreshed\":false,\"transport\":\"loopback\"}", npub);
    expect("connect (fresh dial)", command(&a, "connect",
        json_pack("{s:s,s:s,s:s}", "npub", npub, "address", "loop:b", "transport", "loopback")), "ok", want);
    fipsd_node_notice *e = nt_await(&a, FIPSD_NOTICE_LINK_UP, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    e = nt_await(&b, FIPSD_NOTICE_LINK_UP, &a.identity.node_addr, NT_WAIT_MS); assert(e); free(e);

    /* A held peer: api_disconnect's reply. */
    snprintf(want, sizeof want, "{\"disconnected\":true,\"npub\":\"%s\"}", npub);
    expect("disconnect (held)", command(&a, "disconnect", json_pack("{s:s}", "npub", npub)), "ok", want);
    e = nt_await(&a, FIPSD_NOTICE_LINK_DOWN, &b.identity.node_addr, NT_WAIT_MS); assert(e); free(e);
    size_t none = 0;
    assert(nt_await_converged(&a, nt_peer_count, &none, nt_ms() + NT_WAIT_MS));

    /* Nothing held: api_disconnect's error. */
    snprintf(want, sizeof want, "peer not found: %s", npub);
    expect("disconnect (not held)", command(&a, "disconnect", json_pack("{s:s}", "npub", npub)), "error", want);
    /* from_npub folds case; the reply names the npub as given. */
    char upper[FIPS_NIP19_CAPACITY];
    for (size_t i = 0; i <= strlen(npub); ++i) upper[i] = (char)toupper((unsigned char)npub[i]);
    snprintf(want, sizeof want, "peer not found: %s", upper);
    expect("disconnect (not held, upper case)", command(&a, "disconnect", json_pack("{s:s}", "npub", upper)), "error", want);

    /* Only dialling (nostrc-jck95): no peer, so upstream's "peer not found",
     * and the dial is left running. B cannot read a msg1 for C, so nothing
     * answers it while this runs. */
    snprintf(want, sizeof want, "{\"address\":\"loop:b\",\"npub\":\"%s\",\"refreshed\":false,\"transport\":\"loopback\"}", npub_c);
    expect("connect (C, unanswered)", command(&a, "connect",
        json_pack("{s:s,s:s,s:s}", "npub", npub_c, "address", "loop:b", "transport", "loopback")), "ok", want);
    assert(legs(&a) == 1);
    snprintf(want, sizeof want, "peer not found: %s", npub_c);
    expect("disconnect (dialling)", command(&a, "disconnect", json_pack("{s:s}", "npub", npub_c)), "error", want);
    assert(legs(&a) == 1);

    /* An npub upstream cannot read. Connect includes the input and says
     * 'peer'; probe omits the input; all three path verbs match unbar. */
    static const char *verbs[] = {"disconnect", "unbar", "path_show", "path_pin", "path_unpin", "connect", "probe_start"};
    for (size_t i = 0; i < sizeof refused / sizeof *refused; ++i) {
        for (size_t j = 0; j < sizeof verbs / sizeof *verbs; ++j) {
            const char *verb = verbs[j];
            bool connect = !strcmp(verb, "connect"), probe = !strcmp(verb, "probe_start");
            if (probe) snprintf(want, sizeof want, "invalid peer npub: %s", refused[i].reason);
            else snprintf(want, sizeof want, "invalid %snpub '%s': %s", connect ? "peer " : "", refused[i].npub, refused[i].reason);
            json_t *params = json_pack("{s:s,s:s,s:s}", "npub", refused[i].npub, "transport", "loopback", "address", "bob");
            expect(verb, command(&a, verb, params), "error", want);
        }
    }
    assert(legs(&a) == 1);

    fipsd_runtime_shutdown(rt);
    assert(fipsd_runtime_run(rt) == FIPSD_RUN_OK);
    nt_drain(&a); nt_drain(&b);
    nt_print_trace("control connect/disconnect replies");
    fipsd_runtime_destroy(rt);
    nt_destroy(&a); nt_destroy(&b);
    fipsd_loopback_network_destroy(net);
    puts("control connect/disconnect replies: upstream api_connect/api_disconnect, byte for byte; a dial survives a disconnect: ok");
    return 0;
}
