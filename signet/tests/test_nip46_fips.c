/* SPDX-License-Identifier: MIT */
/* Separate-process mesh peer, using W2's status/event-fd and WebSocket helpers.
 * Keep RPC crypto in backend_admission_fixture so identical signed bytes can
 * be submitted through both transports. stdin/stdout are control pipes. */
#include "door.h"
#include <nostr-keys.h>
#include <nostr/nip19/nip19.h>
#include <sodium.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(ok) do { if (!(ok)) { fprintf(stderr, "FIPS fixture: %s:%d: %s\n", \
    __FILE__, __LINE__, #ok); exit(1); } } while (0)
#define OK(expr) do { int result_ = (expr); if (result_) { \
    fprintf(stderr, "FIPS fixture: %s: %d\n", #expr, result_); exit(1); } } while (0)

static struct timespec deadline(void) { return door_until(door_now() + 15000); }

static void wait_route(fips_node *node, const char *peer) {
  int fd;
  OK(fips_node_event_fd(node, &fd));
  int64_t until = door_now() + 10000;
  for (;;) {
    fips_event event;
    while (fips_node_next_event(node, &event) == 0) {}
    fips_peer_status status;
    OK(fips_node_peer_status(node, peer, &status));
    if (status.route_usable) return;
    struct pollfd p = {fd, POLLIN, 0};
    int n = poll(&p, 1, door_wait_ms(door_now(), until));
    if (n < 0 && errno == EINTR) continue;
    CHECK(n == 1);
  }
}

static void npub(const char *secret) {
  char *pub = nostr_key_get_public(secret), *encoded = NULL;
  uint8_t bytes[32];
  CHECK(pub && strlen(pub) == 64);
  OK(sodium_hex2bin(bytes, sizeof(bytes), pub, 64, NULL, NULL, NULL));
  OK(nostr_nip19_encode_npub(bytes, &encoded));
  puts(encoded);
  free(encoded);
  free(pub);
}

int main(int argc, char **argv) {
  CHECK(sodium_init() >= 0);
  if (argc == 2) { npub(argv[1]); return 0; }
  CHECK(argc == 7);
  const char *peer = argv[1];
  uint16_t port = (uint16_t)atoi(argv[2]);
  char yaml[512];
  int n = snprintf(yaml, sizeof(yaml),
      "transports: {udp: {bind_addr: '127.0.0.1:%s'}}\n"
      "peers: [{npub: '%s', addresses: [{transport: udp, addr: '127.0.0.1:%s'}]}]\n",
      argv[3], peer, argv[4]);
  CHECK(n > 0 && (size_t)n < sizeof(yaml));
  fips_node_config *cfg = NULL;
  fips_node *node = NULL;
  uint8_t sk[32];
  CHECK(strlen(argv[6]) == 64);
  OK(sodium_hex2bin(sk, sizeof(sk), argv[6], 64, NULL, NULL, NULL));
  OK(fips_node_config_new(&cfg));
  OK(fips_node_config_set_yaml(cfg, yaml, (size_t)n));
  OK(fips_node_config_set_secret_key(cfg, sk));
  sodium_memzero(sk, sizeof(sk));
  OK(fips_node_config_set_state_dir(cfg, argv[5]));
  OK(fips_node_create(cfg, &node, NULL, 0));
  fips_node_config_free(cfg);
  OK(fips_node_start(node));
  wait_route(node, peer);
  setvbuf(stdout, NULL, _IOLBF, 0);
  puts("\"ready\"");

  char *line = NULL;
  size_t cap = 0;
  ssize_t len;
  Nip46Ws *ws = NULL;
  int fd = -1;
  while ((len = getline(&line, &cap, stdin)) > 0) {
    line[--len] = 0;
    if (!strcmp(line, "open")) {
      CHECK(fd == -1);
      OK(fips_stream_connect(node, peer, port, 5000, &fd));
      OK(door_set_nonblocking(fd));
      OK(nip46_ws_new(&ws, fd, -1, NIP46_WS_CLIENT, DOOR_INBOUND));
      OK(nip46_ws_upgrade(ws, "signet-fixture.fips", deadline()));
    } else if (!strcmp(line, "close")) {
      nip46_ws_free(ws);
      ws = NULL;
      if (fd >= 0) close(fd);
      fd = -1;
    } else if (!strcmp(line, "recv")) {
      CHECK(ws);
      const uint8_t *data;
      size_t size;
      Nip46WsEvent event;
      int rc = nip46_ws_recv(ws, &event, &data, &size, deadline());
      if (rc == EPIPE || rc == ECONNRESET || (!rc && event == NIP46_WS_CLOSE))
        puts("\"eof\"");
      else {
        OK(rc);
        CHECK(event == NIP46_WS_TEXT);
        printf("%.*s\n", (int)size, (const char *)data);
      }
      continue;
    } else {
      CHECK(ws && len > 0 && line[0] == '[');
      OK(nip46_ws_send_text(ws, line, (size_t)len, deadline()));
    }
    puts("\"ok\"");
  }
  free(line);
  nip46_ws_free(ws);
  if (fd >= 0) close(fd);
  OK(fips_node_stop(node, FIPS_NODE_STOP_IMMEDIATE));
  fips_node_destroy(node);
  return 0;
}
