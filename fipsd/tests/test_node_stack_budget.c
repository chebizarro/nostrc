/* nostrc-4pg4o: the node dispatcher runs on a 256 KB fiber stack, and the
 * handshake settlement it drives (dial -> settle -> the core's stage/run, and
 * the msg1/msg2/restart installs with their removals) once used ~243 KB of it
 * under ASan+UBSan Debug: one inlining change overflowed it (nostrc-fz3ea).
 * This drives those chains on a production dispatcher with libgo's stack
 * paint on and holds the deepest the dispatcher's stack has gone to a budget,
 * so a large local or an inlined callee on the chain fails here, in every
 * build this runs in, rather than as a guard-page hang elsewhere. Where libgo
 * does not own fiber stacks (Windows) nothing is painted and the test skips;
 * fipsd's -Wframe-larger-than on the chain's sources guards frames there. */
#include "handshake_fixture.h"
#include <libgo/fiber.h>
#include <stdio.h>
#include <string.h>

/* Half the stack: wave 38's chain needed ~243 KB of the 256 KB under ASan
 * Debug; this one needs well under a quarter of it (see the printed peak). */
#define STACK_BUDGET_PERCENT 50u

static void dial_remote(handshake_fixture *f, void *arg)
{
    (void)arg;
    assert(hs_dial(f->h, &f->remote, (fips_transport_id){1}, fipsd_loopback_transport_address(f->client), false));
}
static void disconnect(handshake_fixture *f, void *arg)
{ (void)arg; assert(hs_disconnect(f->h, &f->remote.node_addr, FIPS_FMP_Shutdown, true)); }

/* The deepest any dispatcher's stack has been used so far, and its size. */
static size_t dispatcher_peak(size_t *stack_size)
{
    gof_info list[512];
    size_t n = gof_list(list, sizeof list / sizeof *list), peak = 0;
    *stack_size = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!list[i].name || strcmp(list[i].name, "fipsd-dispatch")) continue;
        if (list[i].stack_used > peak) peak = list[i].stack_used;
        *stack_size = list[i].stack_size;
    }
    return peak;
}
static size_t worst, worst_size;
static void measure(const char *chain)
{
    size_t size = 0, peak = dispatcher_peak(&size);
    assert(size);
    printf("%s: dispatcher stack peak %zu of %zu bytes (headroom %zu)\n", chain, peak, size, size - peak);
    if (peak > worst) { worst = peak; worst_size = size; }
}

/* This node dials the wire peer, which answers; the link comes up and the
 * operator disconnects it: hs_dial_from -> dial_open/dial_start -> settle ->
 * stage/run, then the own-msg2 install and the Disconnect removal. */
static void dial_chain(void)
{
    handshake_fixture f; hf_init(&f);
    memset(f.local.epoch, 0xd1, sizeof f.local.epoch);
    hf_call(&f, dial_remote, NULL);
    fipsd_transport_event *msg1 = hf_wire(&f, 1);
    fips_fmp_ik_msg1 token = {0};
    assert(fips_fmp_rekey_read_msg1(&f.local, msg1->bytes, msg1->size, &token));
    fips_rekey_completed done = {0};
    fips_rekey_wire msg2 = {0};
    assert(fips_fmp_rekey_profile.msg1_answer(&token, &f.local, (fips_rekey_index){41, true}, &done, &msg2));
    free(msg1); fips_fmp_rekey_msg1_clear(&token);
    hf_send(&f, f.client, msg2.bytes, msg2.len);
    hf_state s; hf_snapshot(&f, &s); assert(s.peers == 1 && s.legs == 0);
    hf_call(&f, disconnect, NULL);
    hf_snapshot(&f, &s); assert(s.peers == 0);
    measure("dial, own msg2 install, disconnect");
    fips_rekey_completed_clear(&done);
    hf_destroy(&f);
}
/* The wire peer dials the node, then restarts: its msg1 at a new epoch is
 * held beside the link and its first frame proves it, which removes the
 * incumbent and installs the candidate in one settlement. */
static void inbound_chain(void)
{
    handshake_fixture f; hf_init(&f);
    hf_start(&f, 0x42);
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat(&f);
    hf_state live; hf_snapshot(&f, &live); assert(live.peers == 1);
    hf_start(&f, 0x43);
    hf_advance(&f, 16000); /* past the 15 s heard/restart dampener */
    hf_send(&f, f.client, f.msg1.bytes, f.msg1.len);
    hf_finish(&f); hf_heartbeat(&f);
    hf_state now; hf_snapshot(&f, &now);
    assert(now.peers == 1 && now.restarts == live.restarts + 1);
    hf_call(&f, disconnect, NULL);
    measure("msg1 install, proven restart, disconnect");
    hf_destroy(&f);
}
int main(void)
{
    gof_stack_paint(1); /* before the fixtures spawn their dispatchers */
    dial_chain();
    if (!worst) {
        puts("fiber stacks are not painted here (the fiber owns its stack): skipped");
        return 77;
    }
    inbound_chain();
    size_t budget = worst_size / 100u * STACK_BUDGET_PERCENT;
    printf("deepest: %zu bytes; budget %zu (%u%% of %zu)\n", worst, budget, STACK_BUDGET_PERCENT, worst_size);
    assert(worst <= budget);
    puts("stack budget: the dispatcher's handshake settlement chains fit: ok");
    return 0;
}
