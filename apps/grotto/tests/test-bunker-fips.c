/* Real daemon, private bus and relay. Only the two fixture processes embed
 * nodes. Reuse W2's test-side WebSocket codec to send the exact signed event
 * on both routes and to close a door before an approval is granted. */
#include <gio/gio.h>
#include <glib/gstdio.h>
#include <libsecret/secret.h>
#include <signal.h>
#include <string.h>
#include "bunker_test_relay.h"
#include "nostrc-test-bus.h"
#include "nostrc-test-keychain-guard.h"
#include "nostrc-profile-guard.h"

#ifdef GROTTO_TEST_FIPS
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>
#include <nostr-event.h>
#include <nostr-tag.h>
#include <nostr-keys.h>
#include <nostr-utils.h>
#include <nostr/nip19/nip19.h>
#include <nostr/nip46/nip46_fips.h>
#include <nostr/nip46/nip46_msg.h>
#include <nostr/nip46/nip46_uri.h>
#include "json.h"
#include "ws_codec.h"
#endif

#define SIGNER "org.nostr.Signer"
#define SIGNER_PATH "/org/nostr/signer"
#define CONTROL "org.nostr.Grotto.Control1"
#define CONTROL_PATH SIGNER_PATH "/grotto"
#define MESH_PORT 4846
#define HEX_KEY(n) "000000000000000000000000000000000000000000000000000000000000000" n
#define ACCOUNT_PUB "79be667ef9dcbbac55a06295ce870b07029bfcdb2dce28d959f2815b16f81798"

static GDBusConnection *bus;
static guint status_revision;
static gchar *approval;
static gchar *approval_principal;
static gchar *approval_operation;
static GSubprocess *daemon_child;

static GVariant *call(const char *path, const char *interface, const char *method, GVariant *args) {
    g_autoptr(GError) error = NULL;
    GVariant *reply = g_dbus_connection_call_sync(bus, SIGNER, path, interface, method, args,
        NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 5000, NULL, &error);
    g_assert_no_error(error);
    return reply;
}

static GVariant *status(void) {
    g_autoptr(GVariant) reply = call(CONTROL_PATH, CONTROL, "GetStatus", NULL);
    return g_variant_get_child_value(reply, 0);
}

static void name_ready(GDBusConnection *connection, const char *name, const char *owner, gpointer data) {
    (void)connection; (void)name; (void)owner;
    *(gboolean *)data = TRUE;
}

#ifdef GROTTO_TEST_FIPS
static void name_replaced(GDBusConnection *connection, const char *name, gpointer data) {
    name_ready(connection, name, NULL, data);
}
#endif

static void signal_received(GDBusConnection *connection, const char *sender, const char *path,
                            const char *interface, const char *name, GVariant *args, gpointer data) {
    (void)connection; (void)sender; (void)path; (void)interface; (void)data;
    if (!strcmp(name, "StatusChanged")) {
        status_revision++;
    } else {
        const char *who, *identity, *op, *preview, *id;
        g_variant_get(args, "(&s&s&s&s&s)", &who, &identity, &op, &preview, &id);
        g_assert_null(approval);
        approval = g_strdup(id);
        approval_principal = g_strdup(who);
        approval_operation = g_strdup(op);
    }
}

static gboolean deadline_expired(gpointer data) {
    *(gboolean *)data = TRUE;
    return G_SOURCE_REMOVE;
}

#define WAIT_UNTIL(condition, seconds) do { \
    gboolean expired = FALSE; \
    g_autoptr(GSource) timer = g_timeout_source_new((seconds) * 1000); \
    g_source_set_callback(timer, deadline_expired, &expired, NULL); \
    g_source_attach(timer, NULL); \
    while (!(condition) && !expired) g_main_context_iteration(NULL, TRUE); \
    g_source_destroy(timer); \
    g_assert_true(condition); \
} while (0)

static GVariant *await_status(const char *state, int pending_acks, unsigned seconds) {
    gboolean expired = FALSE;
    g_autoptr(GSource) timer = g_timeout_source_new(seconds * 1000);
    g_source_set_callback(timer, deadline_expired, &expired, NULL);
    g_source_attach(timer, NULL);
    for (;;) {
        guint revision = status_revision;
        GVariant *row = status();
        const char *actual = NULL;
        guint acks = 0;
        g_assert_true(g_variant_lookup(row, "bunker_state", "&s", &actual));
        g_assert_true(g_variant_lookup(row, "bunker_pending_pairing_acks", "u", &acks));
        if ((!state || !strcmp(actual, state)) && (pending_acks < 0 || acks == (guint)pending_acks)) {
            g_source_destroy(timer);
            return row;
        }
        g_variant_unref(row);
        while (!expired && revision == status_revision) g_main_context_iteration(NULL, TRUE);
        if (expired) g_error("Timed out waiting for bunker state %s, pending ACKs %d", state ? state : "any", pending_acks);
    }
}

static void configure(gboolean enabled, BunkerTestRelay *relay, BunkerTestRelay *extra) {
    const char *urls[] = {bunker_test_relay_url(relay), extra ? bunker_test_relay_url(extra) : NULL, NULL};
    const char *methods[] = {"sign_event", "get_public_key", NULL};
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "enabled", g_variant_new_boolean(enabled));
    g_variant_builder_add(&b, "{sv}", "relays", g_variant_new_strv(urls, -1));
    g_variant_builder_add(&b, "{sv}", "allowed-methods", g_variant_new_strv(methods, -1));
    g_variant_unref(call(CONTROL_PATH, CONTROL, "ConfigureBunker", g_variant_new("(a{sv})", &b)));
}

static gchar *offer(void) {
    g_autoptr(GVariant) reply = call(CONTROL_PATH, CONTROL, "CreatePairing", g_variant_new("(ss)", ACCOUNT_PUB, "Loopback fixture"));
    g_autoptr(GVariant) row = g_variant_get_child_value(reply, 0);
    gchar *uri = NULL;
    g_assert_true(g_variant_lookup(row, "uri", "s", &uri));
    return uri;
}

static void store_transport(void) {
    static const SecretSchema schema = {"org.nostr.Grotto.BunkerTransport", SECRET_SCHEMA_NONE,
        {{"slot", SECRET_SCHEMA_ATTRIBUTE_STRING}, {NULL, 0}}};
    g_autoptr(GError) error = NULL;
    g_assert_false(nostrc_profile_guard_refuses_session_keyring());
    gboolean ok = secret_password_store_sync(&schema, SECRET_COLLECTION_SESSION, "Disposable bunker", HEX_KEY("2"),
        NULL, &error, "slot", "default", NULL);
    g_assert_no_error(error);
    g_assert_true(ok);
}

#ifdef GROTTO_TEST_FIPS
static gboolean has_log(GFile *log, const char *message) {
    g_autofree char *contents = NULL;
    return g_file_load_contents(log, NULL, &contents, NULL, NULL, NULL) && strstr(contents, message);
}

static void assert_node_creates(GFile *log, guint expected) {
    if (!g_getenv("GROTTO_W4_FAULTS")) return;
    g_autofree char *contents = NULL;
    g_assert_true(g_file_load_contents(log, NULL, &contents, NULL, NULL, NULL));
    g_auto(GStrv) starts = g_strsplit(contents, "W4 fixture: node create\n", -1);
    g_assert_cmpuint(g_strv_length(starts) - 1, ==, expected);
}

static char *npub(const char *sk);

static void assert_local_signer(void) {
    g_autoptr(GVariant) identities = call(SIGNER_PATH, SIGNER, "ListIdentities", NULL);
    g_autofree gchar *identity = npub(HEX_KEY("1"));
    g_auto(GStrv) ids = NULL;
    g_variant_get(identities, "(^as)", &ids);
    g_assert_true(g_strv_contains((const gchar *const *)ids, identity));
}

static void log_changed(GFileMonitor *monitor, GFile *file, GFile *other,
                        GFileMonitorEvent event, gpointer data) {
    (void)monitor; (void)file; (void)other; (void)event;
    /* Wakes the main context; the test rechecks the current log snapshot. */
    (void)data;
}

static char *yaml(unsigned port, unsigned peer_port, const char *peer) {
    return g_strdup_printf("transports: {udp: {bind_addr: '127.0.0.1:%u'}}\n"
        "peers: [{npub: '%s', addresses: [{transport: udp, addr: '127.0.0.1:%u'}]}]\n", port, peer, peer_port);
}

static int reserve_udp(guint16 *port) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    g_assert_cmpint(fd, >=, 0);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    g_assert_cmpint(bind(fd, (struct sockaddr *)&addr, sizeof addr), ==, 0);
    socklen_t len = sizeof addr;
    g_assert_cmpint(getsockname(fd, (struct sockaddr *)&addr, &len), ==, 0);
    *port = ntohs(addr.sin_port);
    return fd;
}

static char *npub(const char *sk) {
    g_autofree char *hex = nostr_key_get_public(sk);
    guint8 pk[32]; char *encoded = NULL;
    g_assert_true(nostr_hex2bin(pk, hex, 32));
    g_assert_cmpint(nostr_nip19_encode_npub(pk, &encoded), ==, 0);
    return encoded;
}

static fips_node *client_node(const char *config, const char *state, const char *secret) {
    fips_node_config *cfg = NULL;
    uint8_t key[32];
    g_assert_true(nostr_hex2bin(key, secret, 32));
    g_assert_cmpint(fips_node_config_new(&cfg), ==, 0);
    g_assert_cmpint(fips_node_config_set_yaml(cfg, config, strlen(config)), ==, 0);
    g_assert_cmpint(fips_node_config_set_secret_key(cfg, key), ==, 0);
    g_assert_cmpint(fips_node_config_set_state_dir(cfg, state), ==, 0);
    fips_node *node = NULL;
    g_assert_cmpint(fips_node_create(cfg, &node, NULL, 0), ==, 0);
    fips_node_config_free(cfg);
    g_assert_cmpint(fips_node_start(node), ==, 0);
    return node;
}

static void wait_route(fips_node *node, const char *peer) {
    int fd;
    g_assert_cmpint(fips_node_event_fd(node, &fd), ==, 0);
    gint64 until = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;
    for (;;) {
        fips_event event;
        while (!fips_node_next_event(node, &event)) {}
        fips_peer_status peer_status;
        g_assert_cmpint(fips_node_peer_status(node, peer, &peer_status), ==, 0);
        if (peer_status.route_usable) return;
        struct pollfd p = {fd, POLLIN, 0};
        int ms = MAX(0, (until - g_get_monotonic_time() + 999) / 1000);
        int rc = poll(&p, 1, ms);
        if (rc < 0 && errno == EINTR) continue;
        g_assert_cmpint(rc, ==, 1);
    }
}

typedef struct { int fd; Nip46Ws *ws; const char *sk; char *pk; } Door;
static struct timespec deadline(void) {
    struct timespec until;
    g_assert_cmpint(clock_gettime(CLOCK_MONOTONIC, &until), ==, 0);
    until.tv_sec += 7;
    return until;
}
static void send_text(Door *door, const char *text) {
    g_assert_cmpint(nip46_ws_send_text(door->ws, text, strlen(text), deadline()), ==, 0);
}
static char *read_text(Door *door) {
    Nip46WsEvent op;
    const uint8_t *bytes;
    size_t len;
    g_assert_cmpint(nip46_ws_recv(door->ws, &op, &bytes, &len, deadline()), ==, 0);
    g_assert_cmpint(op, ==, NIP46_WS_TEXT);
    return g_strndup((const char *)bytes, len);
}
static Door dial(fips_node *node, const char *peer, const char *sk) {
    Door door = {.sk = sk, .pk = nostr_key_get_public(sk)};
    g_assert_cmpint(fips_stream_connect(node, peer, MESH_PORT, 5000, &door.fd), ==, 0);
    int flags = fcntl(door.fd, F_GETFL);
    g_assert_cmpint(flags, >=, 0);
    g_assert_cmpint(fcntl(door.fd, F_SETFL, flags | O_NONBLOCK), ==, 0);
    g_assert_cmpint(nip46_ws_new(&door.ws, door.fd, -1, NIP46_WS_CLIENT, 131072), ==, 0);
    g_assert_cmpint(nip46_ws_upgrade(door.ws, "fixture.fips:4846", deadline()), ==, 0);
    g_autofree char *req = g_strdup_printf("[\"REQ\",\"fixture\",{\"kinds\":[24133],\"#p\":[\"%s\"]}]", door.pk);
    send_text(&door, req);
    g_autofree char *eose = read_text(&door);
    g_assert_cmpstr(eose, ==, "[\"EOSE\",\"fixture\"]");
    return door;
}
static void close_door(Door *door) {
    nip46_ws_free(door->ws);
    close(door->fd);
    g_free(door->pk);
}

static char *event(Door *door, const char *signer, const char *id, const char *method,
                   const char **params, size_t n) {
    NostrNip46Session *client = nostr_nip46_client_new();
    g_assert_cmpint(nostr_nip46_client_set_secret(client, door->sk), ==, 0);
    g_autofree char *rpc = nostr_nip46_request_build(id, method, params, n);
    char *cipher = NULL;
    g_assert_cmpint(nostr_nip46_client_nip44_encrypt(client, signer, rpc, &cipher), ==, 0);
    nostr_nip46_session_free(client);
    NostrEvent *ev = nostr_event_new();
    nostr_event_set_kind(ev, 24133);
    nostr_event_set_created_at(ev, g_get_real_time() / G_USEC_PER_SEC);
    nostr_event_set_content(ev, cipher);
    g_free(cipher);
    nostr_event_set_tags(ev, nostr_tags_new(1, nostr_tag_new("p", signer, NULL)));
    g_assert_cmpint(nostr_event_sign(ev, door->sk), ==, 0);
    char *serialized = nostr_event_serialize_compact(ev);
    nostr_event_free(ev);
    return serialized;
}
static void send_event(Door *door, const char *ev) {
    g_autofree char *frame = g_strdup_printf("[\"EVENT\",%s]", ev);
    send_text(door, frame);
    g_autofree char *ok = read_text(door);
    g_assert_true(g_str_has_prefix(ok, "[\"OK\","));
    g_assert_true(g_str_has_suffix(ok, ",true,\"\"]"));
}
static NostrNip46Response parse_response(const char *event_json, const char *sk, const char *signer) {
    NostrEvent *ev = nostr_event_new();
    g_assert_cmpint(nostr_event_deserialize(ev, event_json), ==, 0);
    g_assert_true(nostr_event_check_signature(ev));
    g_assert_cmpstr(nostr_event_get_pubkey(ev), ==, signer);
    NostrNip46Session *client = nostr_nip46_client_new();
    g_assert_cmpint(nostr_nip46_client_set_secret(client, sk), ==, 0);
    g_autofree char *plain = NULL;
    g_assert_cmpint(nostr_nip46_client_nip44_decrypt(client, signer, nostr_event_get_content(ev), &plain), ==, 0);
    NostrNip46Response rpc = {0};
    g_assert_cmpint(nostr_nip46_response_parse(plain, &rpc), ==, 0);
    nostr_nip46_session_free(client);
    nostr_event_free(ev);
    return rpc;
}
static NostrNip46Response reply(Door *door, const char *signer, const char *id) {
    g_autofree char *frame = read_text(door);
    g_autoptr(JsonParser) parser = json_parser_new();
    g_assert_true(json_parser_load_from_data(parser, frame, -1, NULL));
    JsonArray *a = json_node_get_array(json_parser_get_root(parser));
    g_assert_cmpstr(json_array_get_string_element(a, 0), ==, "EVENT");
    g_assert_cmpstr(json_array_get_string_element(a, 1), ==, "fixture");
    g_autofree char *serialized = json_to_string(json_array_get_element(a, 2), FALSE);
    NostrNip46Response rpc = parse_response(serialized, door->sk, signer);
    g_assert_cmpstr(rpc.id, ==, id);
    return rpc;
}

static char *take_approval(const Door *door, const char *operation) {
    WAIT_UNTIL(approval != NULL, 8);
    g_autofree char *expected = g_strconcat("nip46:", door->pk, NULL);
    g_assert_cmpstr(approval_principal, ==, expected);
    g_assert_cmpstr(approval_operation, ==, operation);
    g_clear_pointer(&approval_principal, g_free);
    g_clear_pointer(&approval_operation, g_free);
    return g_steal_pointer(&approval);
}
static void decide(const char *id, gboolean allow) {
    g_variant_unref(call(SIGNER_PATH, SIGNER, "ApproveRequest", g_variant_new("(sbbt)", id, allow, FALSE, (guint64)0)));
}
static void connect_event(Door *door, const NostrNip46FipsLink *link, const char *id) {
    const char *p[] = {link->signer_hex, link->secret};
    g_autofree char *ev = event(door, link->signer_hex, id, "connect", p, G_N_ELEMENTS(p));
    send_event(door, ev);
}
static NostrNip46FipsLink fips_offer(const char *peer) {
    g_autofree char *uri = offer();
    NostrNip46FipsLink link = {0};
    g_assert_cmpint(nostr_nip46_uri_parse_fips_link(uri, &link), ==, NOSTR_NIP46_FIPS_LINK_VALID);
    g_assert_cmpstr(link.endpoint.node_npub, ==, peer);
    g_assert_cmpuint(link.endpoint.port, ==, MESH_PORT);
    g_assert_nonnull(strstr(uri, "relay="));
    return link;
}

static void assert_client(const char *pk, gboolean paired, gboolean pending) {
    g_autofree char *principal = g_strconcat("nip46:", pk, NULL);
    g_autoptr(GVariant) reply = call(CONTROL_PATH, CONTROL, "ListClients", NULL);
    g_autoptr(GVariant) rows = g_variant_get_child_value(reply, 0);
    for (gsize i = 0; i < g_variant_n_children(rows); i++) {
        g_autoptr(GVariant) row = g_variant_get_child_value(rows, i);
        const char *p = NULL;
        g_variant_lookup(row, "principal", "&s", &p);
        if (!g_strcmp0(p, principal)) {
            gboolean is_paired, is_pending;
            g_assert_true(g_variant_lookup(row, "paired", "b", &is_paired));
            g_assert_true(g_variant_lookup(row, "pairing-pending-ack", "b", &is_pending));
            g_assert_cmpint(is_paired, ==, paired);
            g_assert_cmpint(is_pending, ==, pending);
            return;
        }
    }
    g_error("Pairing not durable in daemon state");
}

static void capture(const gchar *json, gpointer data) {
    char **captured = data;
    if (!*captured) *captured = g_strdup(json);
}

static void restart(NostrcTestBus *test_bus, fips_node *node, const char *peer,
                    BunkerTestRelay *relay, BunkerTestRelay *extra) {
    configure(FALSE, relay, NULL);
    g_variant_unref(await_status("DISABLED", 0, 8));
    int fd;
    g_assert_cmpint(fips_stream_connect(node, peer, MESH_PORT, 1000, &fd), !=, 0);
    configure(TRUE, relay, extra);
    g_variant_unref(await_status("LISTENING", 0, 8));
    nostrc_test_bus_dump_log(test_bus, "daemon.log");
    NostrNip46FipsLink restarted = fips_offer(peer);
    Door reopened = dial(node, peer, HEX_KEY("5"));
    g_subprocess_send_signal(daemon_child, SIGTERM);
    g_assert_true(g_subprocess_wait_check(daemon_child, NULL, NULL));
    close_door(&reopened);
    nostr_nip46_uri_fips_link_clear(&restarted);
}

static void expect_unproved_close(Door *door) {
    Nip46WsEvent op;
    const uint8_t *payload;
    size_t len;
    struct timespec until = deadline();
    until.tv_sec += 6; /* Watchdog; completion is the door's prove deadline. */
    int rc = nip46_ws_recv(door->ws, &op, &payload, &len, until);
    g_assert_true(rc == ECONNRESET || (rc == 0 && op == NIP46_WS_CLOSE));
}

static void fresh_fips_pair(Door *door, const char *peer, const char *id) {
    NostrNip46FipsLink link = fips_offer(peer);
    connect_event(door, &link, id);
    g_autofree char *review = take_approval(door, "connect");
    decide(review, TRUE);
    NostrNip46Response ack = reply(door, link.signer_hex, id);
    g_assert_cmpstr(ack.result, ==, "ack");
    nostr_nip46_response_free(&ack);
    g_variant_unref(await_status(NULL, 0, 8));
    assert_client(door->pk, TRUE, FALSE);
    nostr_nip46_uri_fips_link_clear(&link);
}

static fips_node *switch_client_node(fips_node *current, const char *config,
                                     const char *state, const char *secret, const char *peer) {
    g_assert_cmpint(fips_node_stop(current, FIPS_NODE_STOP_IMMEDIATE), ==, 0);
    fips_node_destroy(current);
    fips_node *next = client_node(config, state, secret);
    wait_route(next, peer);
    return next;
}

static fips_node *check_mesh_pin(fips_node *a, const char *b_yaml, const char *b_state, const char *b_key,
                                 const char *peer, BunkerTestRelay *relay) {
    Door first = dial(a, peer, HEX_KEY("8"));
    NostrNip46FipsLink link = fips_offer(peer);
    const char *pair_params[] = {link.signer_hex, link.secret};
    g_autofree char *pair = event(&first, link.signer_hex, "relay-pair", "connect", pair_params, 2);
    g_autofree char *received = NULL;
    bunker_test_relay_set_event_callback(relay, capture, &received);
    bunker_test_relay_inject(relay, pair);
    g_autofree char *review = take_approval(&first, "connect");
    decide(review, TRUE);
    WAIT_UNTIL(received != NULL, 8);
    NostrNip46Response response = parse_response(received, first.sk, link.signer_hex);
    g_assert_cmpstr(response.result, ==, "ack");
    nostr_nip46_response_free(&response);
    g_clear_pointer(&received, g_free);
    g_variant_unref(await_status(NULL, 0, 8));
    assert_client(first.pk, TRUE, FALSE);

    const char *sign_params[] = {"{\"kind\":1,\"tags\":[],\"content\":\"pin fixture\"}"};
    g_autofree char *sign = event(&first, link.signer_hex, "relay-after-fips", "sign_event", sign_params, 1);
    send_event(&first, sign);
    expect_unproved_close(&first);
    bunker_test_relay_inject(relay, sign);
    g_clear_pointer(&review, g_free);
    review = take_approval(&first, "event");
    decide(review, TRUE);
    WAIT_UNTIL(received != NULL, 8);
    response = parse_response(received, first.sk, link.signer_hex);
    g_assert_cmpstr(response.id, ==, "relay-after-fips");
    g_assert_nonnull(response.result);
    nostr_nip46_response_free(&response);
    bunker_test_relay_set_event_callback(relay, NULL, NULL);
    g_autofree char *principal = g_strconcat("nip46:", first.pk, NULL);
    close_door(&first);

    g_variant_unref(call(CONTROL_PATH, CONTROL, "RevokeClient", g_variant_new("(s)", principal)));
    first = dial(a, peer, HEX_KEY("8"));
    fresh_fips_pair(&first, peer, "pair-a");
    const char *reconnect_params[] = {link.signer_hex};
    g_autofree char *legitimate = event(&first, link.signer_hex, "still-a", "connect", reconnect_params, 1);
    send_event(&first, legitimate);
    response = reply(&first, link.signer_hex, "still-a");
    g_assert_cmpstr(response.result, ==, "ack");
    nostr_nip46_response_free(&response);
    close_door(&first);

    /* libfips permits only one node per process. Change the fixture mesh
     * identity without changing the daemon or the NIP-46 client key. */
    fips_node *b = switch_client_node(a, b_yaml, b_state, b_key, peer);
    Door second = dial(b, peer, HEX_KEY("8"));
    g_autofree char *reconnect = event(&second, link.signer_hex, "plain-b", "connect", reconnect_params, 1);
    send_event(&second, reconnect);
    expect_unproved_close(&second);
    close_door(&second);

    g_variant_unref(call(CONTROL_PATH, CONTROL, "RevokeClient", g_variant_new("(s)", principal)));
    second = dial(b, peer, HEX_KEY("8"));
    fresh_fips_pair(&second, peer, "pair-b");
    close_door(&second);
    nostr_nip46_uri_fips_link_clear(&link);
    return b;
}

static void exercise(NostrcTestBus *test_bus, fips_node *node, const char *peer,
                     BunkerTestRelay *relay, BunkerTestRelay *extra, gboolean restart_only) {
    NostrNip46FipsLink link = fips_offer(peer);
    Door paired = dial(node, peer, HEX_KEY("5"));
    connect_event(&paired, &link, "pair");
    g_autofree char *review = take_approval(&paired, "connect");
    if (restart_only) {
        decide(review, TRUE);
        NostrNip46Response ack = reply(&paired, link.signer_hex, "pair");
        g_assert_cmpstr(ack.result, ==, "ack");
        nostr_nip46_response_free(&ack);
        g_variant_unref(await_status(NULL, 0, 8));
        assert_client(paired.pk, TRUE, FALSE);
        restart(test_bus, node, peer, relay, extra);
        close_door(&paired);
        nostr_nip46_uri_fips_link_clear(&link);
        return;
    }
    /* Exercise the actual ten-second proof deadline. The timer controls the
     * approval delay, not readiness: the RPC has already emitted its review. */
    gboolean held = FALSE;
    g_timeout_add_seconds(11, deadline_expired, &held);
    WAIT_UNTIL(held, 15);
    decide(review, TRUE);
    NostrNip46Response ack = reply(&paired, link.signer_hex, "pair");
    g_assert_cmpstr(ack.result, ==, "ack");
    nostr_nip46_response_free(&ack);
    g_variant_unref(await_status(NULL, 0, 8));
    assert_client(paired.pk, TRUE, FALSE);
    /* The pending exception ends when the ACK settles. A connection whose
     * original proof window elapsed can close even after a successful ACK. */
    close_door(&paired);
    paired = dial(node, peer, HEX_KEY("5"));
    /* Pair over the primary first; a relay pinned by pairing cannot be
     * removed from the effective relay list by a configuration edit. */
    configure(TRUE, relay, extra);
    g_variant_unref(await_status("LISTENING", 0, 8));

    NostrNip46FipsLink waiting_link = fips_offer(peer), lost_link = fips_offer(peer);
    Door waiting = dial(node, peer, HEX_KEY("6")), lost = dial(node, peer, HEX_KEY("7"));
    connect_event(&waiting, &waiting_link, "waiting");
    g_autofree char *waiting_review = take_approval(&waiting, "connect");
    connect_event(&lost, &lost_link, "lost");
    g_autofree char *lost_review = take_approval(&lost, "connect");

    /* Two pending peers must not prevent an already-paired peer from signing. */
    const char *sign_params[] = {"{\"kind\":1,\"tags\":[],\"content\":\"FIPS fixture\"}"};
    g_autofree char *sign = event(&paired, link.signer_hex, "sign", "sign_event", sign_params, 1);
    send_event(&paired, sign);
    g_autofree char *sign_review = take_approval(&paired, "event");
    decide(sign_review, TRUE);
    NostrNip46Response signed_rpc = reply(&paired, link.signer_hex, "sign");
    g_assert_null(signed_rpc.error);
    NostrEvent *signed_event = nostr_event_new();
    g_assert_cmpint(nostr_event_deserialize(signed_event, signed_rpc.result), ==, 0);
    g_assert_true(nostr_event_check_signature(signed_event));
    g_autofree char *account = nostr_key_get_public(HEX_KEY("1"));
    g_assert_cmpstr(nostr_event_get_pubkey(signed_event), ==, account);
    nostr_event_free(signed_event);
    nostr_nip46_response_free(&signed_rpc);

    g_autofree char *relay_reply = NULL;
    bunker_test_relay_set_event_callback(relay, capture, &relay_reply);
    bunker_test_relay_inject(relay, sign);
    WAIT_UNTIL(relay_reply != NULL, 8);
    NostrNip46Response replay = parse_response(relay_reply, paired.sk, link.signer_hex);
    g_assert_cmpstr(replay.error, ==, "replayed_request");
    nostr_nip46_response_free(&replay);
    bunker_test_relay_set_event_callback(relay, NULL, NULL);
    close_door(&paired);

    decide(waiting_review, FALSE);
    NostrNip46Response denied = reply(&waiting, waiting_link.signer_hex, "waiting");
    g_assert_nonnull(denied.error);
    nostr_nip46_response_free(&denied);
    close_door(&waiting);
    /* A WebSocket close acknowledgement proves that the server has consumed
     * the close, before approval can cause any response write. */
    g_assert_cmpint(nip46_ws_send_close(lost.ws, 1000, NULL, 0, deadline()), ==, 0);
    Nip46WsEvent close_op;
    const uint8_t *payload;
    size_t length;
    g_assert_cmpint(nip46_ws_recv(lost.ws, &close_op, &payload, &length, deadline()), ==, 0);
    g_assert_cmpint(close_op, ==, NIP46_WS_CLOSE);
    g_autofree char *lost_pk = g_strdup(lost.pk);
    close_door(&lost);
    decide(lost_review, TRUE);
    g_variant_unref(await_status(NULL, 1, 8));
    assert_client(lost_pk, FALSE, TRUE);
    /* Let the real hold expire; listen for the terminal delivery notification. */
    g_variant_unref(await_status(NULL, 0, 137));
    assert_client(lost_pk, FALSE, TRUE);
    lost = dial(node, peer, HEX_KEY("7"));
    connect_event(&lost, &lost_link, "lost");
    NostrNip46Response spent = reply(&lost, lost_link.signer_hex, "lost");
    g_assert_cmpstr(spent.error, ==, "invalid_pairing_token");
    nostr_nip46_response_free(&spent);
    assert_client(lost_pk, FALSE, TRUE);
    close_door(&lost);
    nostr_nip46_uri_fips_link_clear(&waiting_link);
    nostr_nip46_uri_fips_link_clear(&lost_link);

    paired = dial(node, peer, HEX_KEY("5"));
    g_autofree char *live = event(&paired, link.signer_hex, "relay-edit", "sign_event", sign_params, 1);
    send_event(&paired, live);
    g_autofree char *live_review = take_approval(&paired, "event");
    configure(TRUE, relay, NULL);
    decide(live_review, TRUE);
    NostrNip46Response after_edit = reply(&paired, link.signer_hex, "relay-edit");
    g_assert_null(after_edit.error);
    g_assert_nonnull(after_edit.result);
    nostr_nip46_response_free(&after_edit);
    close_door(&paired);
    restart(test_bus, node, peer, relay, extra);
    nostr_nip46_uri_fips_link_clear(&link);
}
#endif

int main(int argc, char **argv) {
    g_assert_true(argc == 3 || argc == 4);
#ifdef GROTTO_TEST_FIPS
    const char *mode = argc == 4 ? argv[3] : "";
    gboolean bad_key = g_str_has_prefix(mode, "--bad-key-");
    gboolean disabled = !strcmp(mode, "--disabled");
    gboolean restart_only = !strcmp(mode, "--restart");
    gboolean pending_stop = !strcmp(mode, "--pending-stop");
    gboolean startup_stop = !strcmp(mode, "--startup-stop");
    gboolean name_loss = !strcmp(mode, "--name-loss");
    gboolean relay_failure = !strcmp(mode, "--relay-failure");
    g_assert_true(argc == 3 || bad_key || disabled || restart_only || pending_stop || startup_stop || name_loss || relay_failure);
    if (!strcmp(mode, "--bad-key-owner") && geteuid() != 0) {
        g_print("Wrong-owner fixture needs root in a disposable namespace to create a readable 0600 file owned by another UID\n");
        return 77;
    }
#endif
    g_assert_cmpstr(g_getenv("NOSTRC_TEST_ISOLATION"), ==, "1");
    g_autofree char *keyring = g_find_program_in_path("gnome-keyring-daemon");
    if (!keyring || !nostrc_test_bus_available()) {
        g_print("Requires gnome-keyring-daemon and dbus-daemon for private Secret Service\n");
        return 77;
    }
    nostrc_test_keychain_guard_begin();
    g_setenv("GSETTINGS_BACKEND", "memory", TRUE);
    g_setenv("GSETTINGS_SCHEMA_DIR", argv[2], TRUE);
    g_setenv("NOSTR_SIGNER_SECKEY_HEX", HEX_KEY("1"), TRUE);
    g_unsetenv("NOSTR_SIGNER_NSEC");
    g_unsetenv("NOSTR_SIGNER_ENDPOINT");
    g_unsetenv("NOSTR_SIGNER_SOCK");
    g_unsetenv("NOSTR_SIGNER_TEST_TRANSPORT_BACKEND");
    g_autofree char *approver = g_canonicalize_filename(argv[0], NULL);
    g_setenv("NOSTR_SIGNER_TEST_APPROVERS", approver, TRUE);
    g_setenv("GROTTO_FIPS_ENABLED", "1", TRUE);
    g_setenv("GROTTO_FIPS_PORT", "4846", TRUE);
#ifdef GROTTO_TEST_FIPS
    if (disabled) g_unsetenv("GROTTO_FIPS_ENABLED");
#endif
    NostrcTestBus *test_bus = nostrc_test_bus_new(NOSTRC_TEST_BUS_FLAGS_PRIVATE_RUNTIME);
    nostrc_test_bus_up(test_bus);
#ifdef GROTTO_TEST_FIPS
    nostr_json_init();
    g_autofree char *peer = npub(HEX_KEY("3")), *client = npub(HEX_KEY("4"));
    guint16 server_port, client_port, other_port;
    int server_reservation = reserve_udp(&server_port), client_reservation = reserve_udp(&client_port);
    int other_reservation = reserve_udp(&other_port);
    const char *other_key = HEX_KEY("9");
    g_autofree char *other = npub(other_key);
    const char *dir = nostrc_test_bus_get_dir(test_bus);
    g_autofree char *profile = g_build_filename(dir, "mesh.yaml", NULL);
    g_autofree char *keyfile = g_build_filename(dir, "mesh.key", NULL);
    g_autofree char *server_state = g_build_filename(dir, "server-state", NULL);
    g_autofree char *client_state = g_build_filename(dir, "client-state", NULL);
    g_autofree char *other_state = g_build_filename(dir, "other-client-state", NULL);
    g_autofree char *server_yaml = g_strdup_printf(
        "transports: {udp: {bind_addr: '127.0.0.1:%u'}}\n"
        "peers: [{npub: '%s', addresses: [{transport: udp, addr: '127.0.0.1:%u'}]},"
        "{npub: '%s', addresses: [{transport: udp, addr: '127.0.0.1:%u'}]}]\n",
        server_port, client, client_port, other, other_port);
    g_autofree char *other_yaml = yaml(other_port, server_port, peer);
    g_autofree char *client_yaml = yaml(client_port, server_port, peer);
    const gchar *key_contents = HEX_KEY("3") "\r\n";
    g_autofree gchar *oversize = NULL;
    if (!strcmp(mode, "--bad-key-size")) {
        oversize = g_strnfill(4097, '3');
        key_contents = oversize;
    }
    if (!strcmp(mode, "--bad-key-format")) key_contents = HEX_KEY("3") "\n" HEX_KEY("4") "\n";
    g_assert_true(g_file_set_contents_full(keyfile, key_contents, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL));
    if (!strcmp(mode, "--bad-key-group")) g_assert_cmpint(g_chmod(keyfile, 0640), ==, 0);
    if (!strcmp(mode, "--bad-key-world")) g_assert_cmpint(g_chmod(keyfile, 0604), ==, 0);
    if (!strcmp(mode, "--bad-key-owner")) g_assert_cmpint(chown(keyfile, 65534, (gid_t)-1), ==, 0);
    g_assert_true(g_file_set_contents(profile, server_yaml, -1, NULL));
    g_assert_cmpint(g_mkdir(server_state, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(client_state, 0700), ==, 0);
    g_assert_cmpint(g_mkdir(other_state, 0700), ==, 0);
    g_setenv("GROTTO_FIPS_NODE_YAML", profile, TRUE);
    g_autofree char *keylink = g_build_filename(dir, "mesh-link.key", NULL);
    gboolean symlinked = !strcmp(mode, "--bad-key-symlink");
    if (symlinked) g_assert_cmpint(symlink(keyfile, keylink), ==, 0);
    g_setenv("GROTTO_FIPS_NSEC_FILE", symlinked ? keylink : keyfile, TRUE);
    g_setenv("GROTTO_FIPS_STATE_DIR", server_state, TRUE);
#endif
    bus = nostrc_test_bus_connect(test_bus);
    gboolean secrets_ready = FALSE;
    guint sw = g_bus_watch_name_on_connection(bus, "org.freedesktop.secrets", 0, name_ready, NULL, &secrets_ready, NULL);
    const char *secrets[] = {keyring, "--foreground", "--components=secrets", NULL};
    g_assert_nonnull(nostrc_test_bus_spawn_supervised(test_bus, "secrets.log", NULL, secrets));
    WAIT_UNTIL(secrets_ready, 8);
    store_transport();
    g_bus_unwatch_name(sw);
    guint sg = g_dbus_connection_signal_subscribe(bus, SIGNER, CONTROL, "StatusChanged",
        CONTROL_PATH, NULL, 0, signal_received, NULL, NULL);
    guint ag = g_dbus_connection_signal_subscribe(bus, SIGNER, SIGNER, "ApprovalRequested",
        SIGNER_PATH, NULL, 0, signal_received, NULL, NULL);
    guint own = g_bus_own_name_on_connection(bus, "org.nostr.Grotto", 0, NULL, NULL, NULL, NULL);
    BunkerTestRelay *relay = bunker_test_relay_new(), *extra = bunker_test_relay_new();
    gboolean daemon_ready = FALSE;
    guint dw = g_bus_watch_name_on_connection(bus, SIGNER, 0, name_ready, NULL, &daemon_ready, NULL);
#ifdef GROTTO_TEST_FIPS
    g_autofree char *log_path = g_build_filename(dir, "daemon.log", NULL);
    g_autoptr(GFile) log = g_file_new_for_path(log_path);
    g_autoptr(GFileMonitor) monitor = g_file_monitor_file(log, 0, NULL, NULL);
    g_assert_nonnull(monitor);
    g_signal_connect(monitor, "changed", G_CALLBACK(log_changed), NULL);
#endif
    g_autoptr(GPtrArray) cmd = g_ptr_array_new();
#ifdef GROTTO_TEST_FIPS_FAULTS
    const gchar *faults = g_getenv("GROTTO_W4_FAULTS");
    g_assert_nonnull(faults);
    g_autofree gchar *preload = g_strconcat("LD_PRELOAD=", faults, NULL);
    g_ptr_array_add(cmd, (gpointer)"env");
    g_ptr_array_add(cmd, preload);
    if (name_loss) g_ptr_array_add(cmd, (gpointer)"W4_REPLACE_NAME=1");
    if (relay_failure) g_ptr_array_add(cmd, (gpointer)"W4_FAIL_RELAY_LISTEN=1");
    g_autofree gchar *barrier = g_build_filename(dir, "start-barrier", NULL);
    g_autofree gchar *gate = g_strconcat("W4_START_BARRIER=", barrier, NULL);
    int release = -1;
    if (startup_stop) {
        g_assert_cmpint(mkfifo(barrier, 0600), ==, 0);
        release = open(barrier, O_RDWR | O_CLOEXEC | O_NONBLOCK);
        g_assert_cmpint(release, >=, 0);
        g_ptr_array_add(cmd, gate);
    }
#endif
    g_ptr_array_add(cmd, argv[1]);
    g_ptr_array_add(cmd, NULL);
    daemon_child = nostrc_test_bus_spawn_supervised(test_bus, "daemon.log", NULL, (const char *const *)cmd->pdata);
    g_assert_nonnull(daemon_child);
    WAIT_UNTIL(daemon_ready, 8);
#ifdef GROTTO_TEST_FIPS
    g_variant_unref(await_status("DISABLED", 0, 8));
    assert_node_creates(log, 0);
    close(server_reservation);
    configure(TRUE, relay, NULL);
    g_variant_unref(await_status(relay_failure ? "ERROR" : "LISTENING", 0, 8));
    close(client_reservation);
    close(other_reservation);
    if (relay_failure) {
        g_assert_true(has_log(log, "W4 fixture: relay listen failed"));
        assert_local_signer();
        g_subprocess_send_signal(daemon_child, SIGTERM);
        g_assert_true(g_subprocess_wait_check(daemon_child, NULL, NULL));
        assert_node_creates(log, 0);
        g_assert_false(has_log(log, "Grotto FIPS listener started"));
#ifdef GROTTO_TEST_FIPS_FAULTS
    } else if (startup_stop) {
        WAIT_UNTIL(has_log(log, "W4 fixture: node start blocked"), 8);
        g_subprocess_send_signal(daemon_child, SIGTERM);
        WAIT_UNTIL(has_log(log, "BUNKER_STATE state=STOPPING"), 8);
        g_assert_cmpint(write(release, "!", 1), ==, 1);
        close(release);
        g_assert_true(g_subprocess_wait_check(daemon_child, NULL, NULL));
        assert_node_creates(log, 1);
        g_assert_false(has_log(log, "Grotto FIPS listener started"));
#endif
    } else if (!bad_key && !disabled) {
        WAIT_UNTIL(has_log(log, "Grotto FIPS listener started"), 8);
        fips_node *node = client_node(client_yaml, client_state, HEX_KEY("4"));
        wait_route(node, peer);
        if (pending_stop || name_loss) {
            NostrNip46FipsLink link = fips_offer(peer);
            Door pending = dial(node, peer, HEX_KEY("5"));
            connect_event(&pending, &link, "pending-stop");
            g_autofree gchar *review = take_approval(&pending, "connect");
            if (name_loss) {
                gboolean replaced = FALSE;
                guint owner = g_bus_own_name_on_connection(bus, SIGNER, G_BUS_NAME_OWNER_FLAGS_REPLACE,
                    name_replaced, NULL, &replaced, NULL);
                WAIT_UNTIL(replaced, 8);
                /* The bus supervisor stays alive after its child exits until
                 * its lifeline closes or it is signalled. Observe the daemon's
                 * own shutdown status before reaping the supervisor. */
                WAIT_UNTIL(has_log(log, "grotto-daemon shutdown complete (status 1)"), 8);
                g_assert_true(has_log(log, "NAME_TAKEN"));
                g_subprocess_send_signal(daemon_child, SIGTERM);
                g_assert_true(g_subprocess_wait_check(daemon_child, NULL, NULL));
                g_bus_unown_name(owner);
            } else {
                g_subprocess_send_signal(daemon_child, SIGTERM);
                g_assert_true(g_subprocess_wait_check(daemon_child, NULL, NULL));
            }
            /* No ACK or other success may escape after fencing ingress. */
            Nip46WsEvent op;
            const uint8_t *payload;
            size_t len;
            int rc = nip46_ws_recv(pending.ws, &op, &payload, &len, deadline());
            g_assert_true(rc == ECONNRESET || (rc == 0 && op == NIP46_WS_CLOSE));
            close_door(&pending);
            nostr_nip46_uri_fips_link_clear(&link);
        } else {
            if (!restart_only)
                node = check_mesh_pin(node, other_yaml, other_state, other_key, peer, relay);
            exercise(test_bus, node, peer, relay, extra, restart_only);
        }
        assert_node_creates(log, 1);
        g_assert_cmpint(fips_node_stop(node, FIPS_NODE_STOP_IMMEDIATE), ==, 0);
        fips_node_destroy(node);
    } else {
        if (bad_key) {
            WAIT_UNTIL(has_log(log, "Grotto FIPS profile or node startup failed"), 8);
            assert_local_signer();
        }
        assert_node_creates(log, 0);
        g_autofree char *uri = offer();
        g_assert_null(strstr(uri, "fips="));
        g_subprocess_send_signal(daemon_child, SIGTERM);
        g_assert_true(g_subprocess_wait_check(daemon_child, NULL, NULL));
        g_assert_false(has_log(log, "Grotto FIPS listener started"));
    }
    g_file_monitor_cancel(monitor);
    nostr_json_cleanup();
#else
    g_variant_unref(await_status("DISABLED", 0, 8));
    configure(TRUE, relay, extra);
    g_variant_unref(await_status("LISTENING", 0, 8));
    g_autofree char *uri = offer();
    g_assert_null(strstr(uri, "fips="));
    g_subprocess_send_signal(daemon_child, SIGTERM);
    g_assert_true(g_subprocess_wait_check(daemon_child, NULL, NULL));
#endif
    nostrc_test_bus_dump_log(test_bus, "daemon.log");
    g_bus_unwatch_name(dw);
    g_bus_unown_name(own);
    g_dbus_connection_signal_unsubscribe(bus, sg);
    g_dbus_connection_signal_unsubscribe(bus, ag);
    bunker_test_relay_free(relay);
    bunker_test_relay_free(extra);
    secret_service_disconnect();
    nostrc_test_bus_down(test_bus);
    nostrc_test_keychain_guard_end();
    return 0;
}
