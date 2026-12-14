#include "common/nostrc-test-env.h"
#include "nostr-relay.h"
#include "go.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

int main(void) {
    // Ensure deterministic, no-network run when possible
    nostrc_test_setenv("NOSTR_TEST_MODE", "1");

    GoContext *bg = go_context_background();
    Error *err = NULL;
    NostrRelay *r = nostr_relay_new(bg, "wss://example.invalid", &err);
    if (!r) {
        fprintf(stderr, "nostr_relay_new failed: %s\n", err ? err->message : "unknown");
        free_error(err);
        go_context_free(bg);
        return 1;
    }

    // Do not connect; just ensure nostr_relay_free returns promptly
    long long t0 = now_ms();
    nostr_relay_free(r);
    long long t1 = now_ms();
    go_context_free(bg);

    long long dur = t1 - t0;
    if (dur > 2000) { // 2s threshold
        fprintf(stderr, "nostr_relay_free took too long: %lld ms\n", dur);
        return 2;
    }

    return 0;
}
