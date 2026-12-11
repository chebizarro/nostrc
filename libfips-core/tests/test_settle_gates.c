#include <fips/proto/settle/output.h>
#include "fakes/host.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"gates:%d: %s\n",__LINE__,#x); abort(); } } while (0)
static fips_node_addr peer(unsigned n) { fips_node_addr p={{0}}; p.bytes[0]=(uint8_t)(n>>8); p.bytes[15]=(uint8_t)n; return p; }
static void eph(unsigned n, uint8_t out[32]) { memset(out,0,32); out[0]=(uint8_t)(n>>8); out[31]=(uint8_t)n; }
static fips_settle_liveness unheard(uint64_t at) { return (fips_settle_liveness){.installed=fips_test_instant(at)}; }
static fips_settle_liveness heard(uint64_t at, bool has_last, uint64_t last)
{ return (fips_settle_liveness){.heard=true,.installed=fips_test_instant(at),.has_last=has_last,.last=fips_test_instant(last)}; }
static fips_settle_ask ask(fips_settle_source source, const fips_settle_liveness *held, unsigned hs)
{
    fips_settle_ask a={.source=source,.has_held=held!=NULL,.has_ephemeral=true,.has_epoch=true};
    if (held) a.held=*held;
    eph(hs,a.ephemeral); memset(a.epoch,1,8); return a;
}
static fips_settle_refusal gate(fips_settle_gates *g, fips_settle_ask a, uint64_t now)
{
    fips_settle_params p=fips_settle_params_default(); fips_settle_refusal r;
    CHECK(fips_settle_gate(g,peer(2),&a,fips_test_instant(now),&p,&r)==FIPS_OK); return r;
}
static void promoted(fips_settle_gates *g, unsigned n, uint64_t now)
{
    uint8_t e[32]; eph(n,e); fips_settle_params p=fips_settle_params_default();
    CHECK(fips_settle_gate_promoted(g,peer(2),e,fips_test_instant(now),NULL,&p)==FIPS_OK);
}
static uint64_t ended(fips_settle_gates *g, unsigned n, uint8_t epoch, uint64_t now)
{
    uint8_t e[32], ep[8]; eph(n,e); memset(ep,epoch,8); bool started; fips_duration length;
    fips_settle_params p=fips_settle_params_default();
    CHECK(fips_settle_gate_ended(g,peer(2),ep,e,fips_test_instant(now),NULL,&p,&started,&length)==FIPS_OK);
    return started ? length.secs : 0;
}
static void redialed(fips_settle_gates *g, unsigned n, uint64_t now)
{
    uint8_t e[32]; eph(n,e); fips_settle_params p=fips_settle_params_default();
    CHECK(fips_settle_gate_redialed(g,peer(2),e,fips_test_instant(now),&p)==FIPS_OK);
}
#define TEST(name) static void name(fips_settle_gates *g)
TEST(the_unheard_floor_refuses_until_one_second_and_accepts_at_it)
{
    fips_settle_liveness h=unheard(0); fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,2);
    CHECK(gate(g,a,999)==FIPS_SETTLE_GATE_UNHEARD); CHECK(gate(g,a,1000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(the_heard_floor_counts_from_the_last_frame)
{
    fips_settle_liveness h=heard(0,true,5000); fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_RESTART,&h,2);
    CHECK(gate(g,a,19999)==FIPS_SETTLE_GATE_HEARD); CHECK(gate(g,a,20000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(the_heard_floor_counts_from_installation_when_no_frame_has_arrived)
{
    fips_settle_liveness h=heard(2000,false,0); fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,2);
    CHECK(gate(g,a,16999)==FIPS_SETTLE_GATE_HEARD); CHECK(gate(g,a,17000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(the_dampener_refuses_until_its_ceiling_after_the_last_accepted_restart)
{
    fips_settle_liveness h=heard(0,true,0); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_RESTART,&h,2),15000)==FIPS_SETTLE_GATE_ACCEPT);
    CHECK(fips_settle_gate_get(g,&(fips_node_addr){{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,2}})->stamp.opaque[0]==15000);
    h=unheard(15000); fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_RESTART,&h,3);
    CHECK(gate(g,a,29999)==FIPS_SETTLE_GATE_DAMPENED); CHECK(gate(g,a,30000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(an_own_msg2_restart_goes_through_the_gate_and_is_accepted_inside_its_floors)
{
    fips_settle_liveness h=heard(0,true,0); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_RESTART,&h,2),15000)==FIPS_SETTLE_GATE_ACCEPT);
    h=heard(15000,true,16000); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_RESTART,&h,3),17000)==FIPS_SETTLE_GATE_HEARD);
    fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_OWN_MSG2,&h,0); a.has_ephemeral=false;
    CHECK(gate(g,a,17000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(an_own_msg2_restart_does_not_stamp_the_dampener)
{
    fips_settle_liveness h=heard(0,true,0); fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_OWN_MSG2,&h,0); a.has_ephemeral=false;
    CHECK(gate(g,a,20000)==FIPS_SETTLE_GATE_ACCEPT); a.source=FIPS_SETTLE_SOURCE_REKEY_MSG2;
    CHECK(gate(g,a,20000)==FIPS_SETTLE_GATE_ACCEPT); fips_node_addr p=peer(2); CHECK(!fips_settle_gate_get(g,&p));
}
TEST(the_replay_memory_refuses_an_ephemeral_that_already_promoted_an_unheard_peering)
{
    promoted(g,1,0); fips_settle_liveness h=unheard(0);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,2),1000)==FIPS_SETTLE_GATE_ACCEPT);
    promoted(g,2,1000); h=unheard(1000); fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,1);
    CHECK(gate(g,a,2000)==FIPS_SETTLE_GATE_REPLAYED); CHECK(gate(g,a,15000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(the_replay_memory_holds_at_most_eight)
{
    promoted(g,0,0);
    for (unsigned i=1;i<8;++i) { fips_settle_liveness h=unheard((i-1)*1000); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,i),i*1000)==FIPS_SETTLE_GATE_ACCEPT); promoted(g,i,i*1000); }
    fips_settle_liveness h=unheard(7000); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,8),8000)==FIPS_SETTLE_GATE_REPLAY_FULL);
}
TEST(a_frame_forgets_the_replay_memory_and_the_silent_sessions)
{
    promoted(g,1,0); for (unsigned i=10;i<13;++i) (void)ended(g,i,1,0);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,20),1000)==FIPS_SETTLE_GATE_SILENT);
    fips_node_addr p=peer(2); fips_settle_gate_heard(g,&p);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,20),1000)==FIPS_SETTLE_GATE_ACCEPT);
    fips_settle_liveness h=unheard(0); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,1),2000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(silent_sessions_start_a_refusal_at_the_third_in_a_row)
{
    CHECK(!ended(g,1,1,0)); CHECK(!ended(g,1,1,0)); CHECK(!ended(g,2,1,0));
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,9),0)==FIPS_SETTLE_GATE_ACCEPT);
    CHECK(ended(g,3,1,0)==30); fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,9);
    CHECK(gate(g,a,29999)==FIPS_SETTLE_GATE_SILENT); memset(a.epoch,7,8);
    CHECK(gate(g,a,1000)==FIPS_SETTLE_GATE_ACCEPT); memset(a.epoch,1,8); CHECK(gate(g,a,30000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(each_further_silent_session_doubles_the_refusal_up_to_its_cap)
{
    const uint64_t want[]={0,0,30,60,120,240,480,600,600};
    for (unsigned i=1;i<=9;++i) CHECK(ended(g,i,1,i)==want[i-1]);
}
TEST(gate_memory_holds_no_entry_once_an_identitys_state_has_lapsed)
{
    fips_settle_params p=fips_settle_params_default(); fips_settle_refusal r;
    for (unsigned i=0;i<10000;++i) { fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,i); CHECK(fips_settle_gate(g,peer(i),&a,fips_test_instant(i),&p,&r)==FIPS_OK && r==FIPS_SETTLE_GATE_ACCEPT); }
    for (unsigned i=20000;i<20100;++i) {
        uint8_t e[32], ep[8]={1}; eph(i,e); CHECK(fips_settle_gate_promoted(g,peer(i),e,fips_test_instant(20000),NULL,&p)==FIPS_OK);
        for (unsigned j=0;j<3;++j) { eph(i*4+j,e); bool started; fips_duration length; CHECK(fips_settle_gate_ended(g,peer(i),ep,e,fips_test_instant(20000),NULL,&p,&started,&length)==FIPS_OK); }
        fips_settle_liveness h=heard(0,true,0); fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_RESTART,&h,i); memset(a.epoch,2,8);
        CHECK(fips_settle_gate(g,peer(i),&a,fips_test_instant(20000),&p,&r)==FIPS_OK && r==FIPS_SETTLE_GATE_ACCEPT);
    }
    size_t n=0; for (size_t i=0;i<g->capacity;++i) n+=g->slots[i].active; CHECK(n>=100);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,1),3600000)==FIPS_SETTLE_GATE_ACCEPT);
    n=0; for (size_t i=0;i<g->capacity;++i) n+=g->slots[i].active; CHECK(!n);
}
TEST(the_refused_count_goes_with_its_silent_session_record)
{
    fips_node_addr p=peer(2); uint32_t n; CHECK(!fips_settle_gate_count_refused(g,&p,&n));
    for (unsigned i=1;i<=3;++i) (void)ended(g,i,1,0);
    CHECK(fips_settle_gate_count_refused(g,&p,&n) && n==1); CHECK(fips_settle_gate_count_refused(g,&p,&n) && n==2);
    CHECK(ended(g,4,1,1000)); CHECK(fips_settle_gate_take_refused(g,&p)==2);
    CHECK(fips_settle_gate_count_refused(g,&p,&n) && n==1); (void)ended(g,5,2,2000); CHECK(!fips_settle_gate_take_refused(g,&p));
    CHECK(fips_settle_gate_count_refused(g,&p,&n) && n==1);
    fips_settle_params params=fips_settle_params_default(); bool started; fips_duration length;
    CHECK(fips_settle_gate_ended(g,peer(1),NULL,NULL,fips_test_instant(3600000),NULL,&params,&started,&length)==FIPS_OK);
    CHECK(!fips_settle_gate_count_refused(g,&p,&n));
}
TEST(a_redial_is_not_held_by_the_heard_floor)
{
    fips_settle_liveness h=heard(0,true,40000);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,2),40100)==FIPS_SETTLE_GATE_HEARD);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,3),40100)==FIPS_SETTLE_GATE_ACCEPT);
    fips_node_addr p=peer(2); CHECK(!fips_settle_gate_get(g,&p));
}
TEST(the_redial_memory_refuses_a_seen_ephemeral_and_a_full_memory_until_it_ages_out)
{
    fips_settle_liveness h=heard(0,true,0); redialed(g,2,40000);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,2),41000)==FIPS_SETTLE_GATE_REDIALED);
    for (unsigned i=3;i<10;++i) redialed(g,i,41000);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,99),42000)==FIPS_SETTLE_GATE_REDIALED);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,99),56000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(the_swap_stamps_the_dampener_only_for_a_heard_peering_and_clears_the_redial_memory)
{
    redialed(g,2,40000); CHECK(fips_settle_gate_swapped(g,peer(2),false,fips_test_instant(40500))==FIPS_OK);
    fips_settle_liveness h=heard(40500,true,40500); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,2),41000)==FIPS_SETTLE_GATE_ACCEPT);
    CHECK(fips_settle_gate_swapped(g,peer(2),true,fips_test_instant(41000))==FIPS_OK);
    h=heard(41000,true,41000); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,3),55999)==FIPS_SETTLE_GATE_DAMPENED);
    CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,3),56000)==FIPS_SETTLE_GATE_ACCEPT);
}
TEST(the_redial_memory_outlives_a_frame_and_the_lapse_of_the_rest_of_the_identitys_memory)
{
    redialed(g,2,40000); fips_node_addr p=peer(2); fips_settle_gate_heard(g,&p);
    fips_settle_liveness h=heard(0,true,40500); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,2),41000)==FIPS_SETTLE_GATE_REDIALED);
}
TEST(the_redial_memory_outlives_the_first_frame_of_a_heard_session_and_a_move)
{
    redialed(g,2,40000); fips_node_addr p=peer(2); fips_settle_gate_framed(g,&p); fips_settle_gate_forget(g,&p);
    fips_settle_liveness h=heard(0,true,40500); CHECK(gate(g,ask(FIPS_SETTLE_SOURCE_REDIAL,&h,2),41000)==FIPS_SETTLE_GATE_REDIALED);
}
/* Seen evidence of a split interval: no readable frame, n unreadable, the
 * last of them last_ms after the promotion. */
static fips_settle_seen split(uint32_t n, uint64_t last_ms)
{ return (fips_settle_seen){.unreadable=n,.has_lastbad=true,.lastbad={last_ms/1000,(uint32_t)(last_ms%1000)*1000000u}}; }
static fips_settle_seen working(void) { return (fips_settle_seen){.readable=10}; }
static const uint8_t E1[8]={1,1,1,1,1,1,1,1}, E2[8]={2,2,2,2,2,2,2,2};
static bool trips(fips_settle_gates *g, const uint8_t e[8], fips_settle_seen s, uint64_t now)
{ fips_settle_params p=fips_settle_params_default(); fips_node_addr a=peer(2); return fips_settle_gate_trips(g,&a,e,&s,fips_test_instant(now),&p); }
static void chained(fips_settle_gates *g, const uint8_t e[8], fips_settle_seen s, uint64_t now)
{ fips_settle_params p=fips_settle_params_default(); CHECK(fips_settle_gate_chained(g,peer(2),e,&s,fips_test_instant(now),&p)==FIPS_OK); }
static bool flips(fips_settle_gates *g, const uint8_t e[8], uint64_t now)
{ fips_settle_params p=fips_settle_params_default(); fips_node_addr a=peer(2); return fips_settle_gate_flips(g,&a,e,fips_test_instant(now),&p); }
static void flipped(fips_settle_gates *g, fips_node_addr who, const uint8_t e[8], bool alternates, uint64_t now)
{ fips_settle_params p=fips_settle_params_default(); CHECK(fips_settle_gate_flipped(g,who,e,alternates,fips_test_instant(now),&p)==FIPS_OK); }
static uint64_t bar(fips_settle_gates *g, fips_node_addr who, uint64_t now)
{
    fips_settle_params p=fips_settle_params_default(); fips_duration l;
    CHECK(fips_settle_gate_bar(g,who,fips_test_instant(now),&p,&l)==FIPS_OK); CHECK(!l.nanos); return l.secs;
}
static bool barred(fips_settle_gates *g, fips_node_addr who, uint64_t now, fips_settle_barring *b)
{ fips_settle_barring x; return fips_settle_gate_barred(g,&who,fips_test_instant(now),b?b:&x); }
static bool looping(fips_settle_gates *g, fips_settle_looping *l)
{ fips_settle_looping x; fips_node_addr a=peer(2); return fips_settle_gate_looping(g,&a,l?l:&x); }
static bool flipping(fips_settle_gates *g, fips_settle_looping *l)
{ fips_settle_looping x; fips_node_addr a=peer(2); return fips_settle_gate_flipping(g,&a,l?l:&x); }
static bool known(fips_settle_gates *g, fips_node_addr who) { return fips_settle_gate_get(g,&who)!=NULL; }
/* The chain's first swap at `at` (any evidence starts it), then a split swap
 * every `every` ms after it, n swaps in all. */
static uint64_t chain(fips_settle_gates *g, uint64_t at, uint64_t every, unsigned n)
{
    chained(g,E1,working(),at); uint64_t now=at;
    for (unsigned i=1;i<n;++i) { now+=every; chained(g,E1,split(20,every-1000),now); }
    return now;
}
static uint64_t flips_chain(fips_settle_gates *g, uint64_t at, uint64_t every, unsigned n)
{
    uint64_t now=at;
    for (unsigned i=0;i<n;++i) { if (i) now+=every; flipped(g,peer(2),E1,true,now); }
    return now;
}
TEST(the_proof_that_would_make_four_consecutive_split_redial_swaps_of_one_identity_trips)
{
    uint64_t last=chain(g,1000,20000,3); CHECK(trips(g,E1,split(20,19000),last+20000));
    fips_settle_looping l; CHECK(looping(g,&l) && l.swaps==3 && l.unreadable==40);
}
TEST(three_consecutive_split_redial_swaps_do_not_trip)
{ uint64_t last=chain(g,1000,20000,2); CHECK(!trips(g,E1,split(20,19000),last+20000)); }
TEST(a_redial_swap_with_a_readable_frame_since_the_last_starts_a_new_chain)
{
    uint64_t last=chain(g,1000,20000,3); fips_settle_seen s=split(20,19000); s.readable=1;
    CHECK(!trips(g,E1,s,last+20000)); chained(g,E1,s,last+20000);
    fips_settle_looping l; CHECK(looping(g,&l) && l.swaps==1);
}
TEST(a_redial_swap_whose_unreadable_frames_all_fall_within_the_grace_starts_a_new_chain)
{
    uint64_t last=chain(g,1000,20000,3);
    CHECK(!trips(g,E1,split(3,4999),last+20000)); CHECK(trips(g,E1,split(3,5000),last+20000));
}
TEST(a_redial_swap_with_no_unreadable_frame_since_the_last_starts_a_new_chain)
{ uint64_t last=chain(g,1000,20000,3); CHECK(!trips(g,E1,(fips_settle_seen){0},last+20000)); }
TEST(split_redial_swaps_more_than_the_window_apart_do_not_join)
{
    uint64_t last=chain(g,1000,20000,3);
    CHECK(!trips(g,E1,split(20,600000),last+600001)); CHECK(trips(g,E1,split(20,599000),last+600000));
}
TEST(split_redial_swaps_two_hundred_seconds_apart_trip)
{ uint64_t last=chain(g,1000,200000,3); CHECK(trips(g,E1,split(20,199000),last+200000)); }
TEST(a_redial_swap_at_a_new_epoch_starts_a_new_chain)
{ uint64_t last=chain(g,1000,20000,3); CHECK(!trips(g,E2,split(20,19000),last+20000)); }
TEST(a_bar_lasts_its_length_and_then_lapses)
{
    CHECK(bar(g,peer(2),1000)==1800); fips_settle_barring b;
    CHECK(barred(g,peer(2),1000,&b) && b.trips==1 && b.remaining.secs==1800 && !b.remaining.nanos);
    CHECK(barred(g,peer(2),1000+1799999,NULL)); CHECK(!barred(g,peer(2),1000+1800000,NULL));
}
TEST(a_second_bar_within_the_horizon_doubles_up_to_the_cap)
{
    const uint64_t want[]={30,60,120,240,480,480}; uint64_t now=1000;
    for (unsigned i=0;i<6;++i) { uint64_t l=bar(g,peer(2),now); CHECK(l/60==want[i]); now+=l*1000+60000; }
}
TEST(a_bar_after_the_horizon_starts_again_at_the_base_length)
{
    const uint64_t day=24*3600000ull; uint64_t end=1000+bar(g,peer(2),1000)*1000;
    uint64_t second=bar(g,peer(2),end+day-1); CHECK(second==3600);
    end=end+day-1+second*1000; CHECK(bar(g,peer(2),end+day)==1800);
}
TEST(unbar_clears_the_bar_and_the_chain_and_keeps_the_escalation)
{
    (void)bar(g,peer(2),1000); chained(g,E1,working(),2000); flipped(g,peer(2),E1,true,2000);
    fips_node_addr a=peer(2); CHECK(fips_settle_gate_unbar(g,&a,fips_test_instant(3000)));
    CHECK(!barred(g,peer(2),3000,NULL)); CHECK(!looping(g,NULL)); CHECK(!flipping(g,NULL));
    CHECK(!fips_settle_gate_unbar(g,&a,fips_test_instant(4000))); CHECK(bar(g,peer(2),5000)==3600);
}
TEST(gate_refuses_every_source_from_a_barred_identity)
{
    (void)bar(g,peer(2),1000); fips_settle_liveness h=heard(0,true,0);
    fips_settle_ask asks[6]={ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,1),ask(FIPS_SETTLE_SOURCE_RESTART,&h,2),
        ask(FIPS_SETTLE_SOURCE_REPLACEMENT,&h,3),ask(FIPS_SETTLE_SOURCE_REDIAL,&h,4),
        ask(FIPS_SETTLE_SOURCE_OWN_MSG2,&h,0),ask(FIPS_SETTLE_SOURCE_REKEY_MSG2,&h,0)};
    for (unsigned i=4;i<6;++i) { asks[i].has_ephemeral=false; memset(asks[i].epoch,2,8); }
    for (unsigned i=0;i<6;++i) CHECK(gate(g,asks[i],60000)==FIPS_SETTLE_GATE_BARRED);
    fips_settle_barring b; CHECK(barred(g,peer(2),60000,&b) && b.refused==6);
}
TEST(heard_framed_and_forget_never_drop_a_running_bar_or_chain)
{
    chained(g,E1,working(),1000); flipped(g,peer(2),E1,true,1000);
    fips_node_addr a=peer(2); fips_settle_gate_heard(g,&a); fips_settle_gate_framed(g,&a); fips_settle_gate_forget(g,&a);
    fips_settle_looping l; CHECK(looping(g,&l) && l.swaps==1); CHECK(flipping(g,&l) && l.swaps==1);
    fips_node_addr other=peer(9); (void)bar(g,other,1000);
    fips_settle_gate_heard(g,&other); fips_settle_gate_framed(g,&other); fips_settle_gate_forget(g,&other);
    CHECK(barred(g,other,2000,NULL));
}
TEST(lapse_keeps_an_identity_with_a_running_bar_and_drops_a_lapsed_one)
{
    fips_settle_params p=fips_settle_params_default(); fips_settle_refusal r; (void)bar(g,peer(2),0);
    fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,1);
    CHECK(fips_settle_gate(g,peer(7),&a,fips_test_instant(1799000),&p,&r)==FIPS_OK);
    CHECK(known(g,peer(2))); CHECK(barred(g,peer(2),1799000,NULL));
    a=ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,2);
    CHECK(fips_settle_gate(g,peer(7),&a,fips_test_instant(1800000+24*3600000ull),&p,&r)==FIPS_OK);
    CHECK(!known(g,peer(2)));
}
TEST(the_proof_that_would_make_six_consecutive_alternating_redial_swaps_of_one_identity_trips)
{
    uint64_t last=flips_chain(g,1000,20000,5); CHECK(flips(g,E1,last+20000));
    fips_settle_looping l; CHECK(flipping(g,&l) && l.swaps==5 && l.first.opaque[0]==1000 && !l.unreadable);
    CHECK(!looping(g,NULL));
}
TEST(five_consecutive_alternating_redial_swaps_do_not_trip)
{ uint64_t last=flips_chain(g,1000,20000,4); CHECK(!flips(g,E1,last+20000)); }
TEST(a_redial_swap_on_the_held_transport_clears_the_alternating_chain)
{
    uint64_t last=flips_chain(g,1000,20000,5); flipped(g,peer(2),E1,false,last+20000);
    CHECK(!flipping(g,NULL)); CHECK(!flips(g,E1,last+40000));
}
TEST(alternating_redial_swaps_more_than_the_window_apart_do_not_join)
{ uint64_t last=flips_chain(g,1000,20000,5); CHECK(!flips(g,E1,last+600001)); CHECK(flips(g,E1,last+600000)); }
TEST(an_alternating_redial_swap_at_a_new_epoch_starts_a_new_chain)
{ uint64_t last=flips_chain(g,1000,20000,5); CHECK(!flips(g,E2,last+20000)); }
TEST(lapse_keeps_an_identity_whose_alternating_chain_still_joins)
{
    fips_settle_params p=fips_settle_params_default(); fips_settle_refusal r; flipped(g,peer(2),E1,true,0);
    fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,1);
    CHECK(fips_settle_gate(g,peer(7),&a,fips_test_instant(600000),&p,&r)==FIPS_OK);
    fips_settle_looping l; CHECK(flipping(g,&l) && l.swaps==1);
    a=ask(FIPS_SETTLE_SOURCE_NOT_HELD,NULL,2);
    CHECK(fips_settle_gate(g,peer(7),&a,fips_test_instant(600001),&p,&r)==FIPS_OK); CHECK(!known(g,peer(2)));
}
TEST(an_alternating_trip_within_the_horizon_of_a_split_bar_doubles_it)
{
    uint64_t end=1000+bar(g,peer(2),1000)*1000; uint64_t last=flips_chain(g,end+60000,20000,5);
    CHECK(flips(g,E1,last+20000)); CHECK(bar(g,peer(2),last+20000)==3600); CHECK(!flipping(g,NULL));
}
static void transactional(fips_settle_gates *g)
{
    g->capacity=1; promoted(g,1,0); fips_settle_memory before=g->slots[0];
    fips_settle_params p=fips_settle_params_default(); fips_settle_liveness h=heard(0,true,0);
    fips_settle_ask a=ask(FIPS_SETTLE_SOURCE_RESTART,&h,1); fips_settle_refusal r=FIPS_SETTLE_GATE_REDIALED;
    CHECK(fips_settle_gate(g,peer(3),&a,fips_test_instant(15000),&p,&r)==FIPS_OK); /* lapsed slot can be reused */
    before=g->slots[0];
    CHECK(fips_settle_gate(g,peer(4),&a,fips_test_instant(15001),&p,&r)==FIPS_ERR_RANGE);
    CHECK(!memcmp(&before,g->slots,sizeof before));
    p.replays=65; CHECK(fips_settle_gate(g,peer(4),&a,fips_test_instant(50000),&p,&r)==FIPS_ERR_RANGE);
    CHECK(!memcmp(&before,g->slots,sizeof before));
    p=fips_settle_params_default(); p.counted=0; bool started=true; fips_duration length={7,8};
    CHECK(fips_settle_gate_ended(g,peer(4),NULL,NULL,fips_test_instant(50000),NULL,&p,&started,&length)==FIPS_ERR_RANGE);
    CHECK(started && length.secs==7 && length.nanos==8 && !memcmp(&before,g->slots,sizeof before));
}
void fips_test_settle_gates(void)
{
    fips_settle_memory *slots=calloc(128,sizeof(*slots)); CHECK(slots); fips_settle_gates g;
#define RUN(name) do { CHECK(fips_settle_gates_init(&g,slots,128)==FIPS_OK); name(&g); } while (0)
    RUN(the_unheard_floor_refuses_until_one_second_and_accepts_at_it);
    RUN(the_heard_floor_counts_from_the_last_frame);
    RUN(the_heard_floor_counts_from_installation_when_no_frame_has_arrived);
    RUN(the_dampener_refuses_until_its_ceiling_after_the_last_accepted_restart);
    RUN(an_own_msg2_restart_goes_through_the_gate_and_is_accepted_inside_its_floors);
    RUN(an_own_msg2_restart_does_not_stamp_the_dampener);
    RUN(the_replay_memory_refuses_an_ephemeral_that_already_promoted_an_unheard_peering);
    RUN(the_replay_memory_holds_at_most_eight);
    RUN(a_frame_forgets_the_replay_memory_and_the_silent_sessions);
    RUN(silent_sessions_start_a_refusal_at_the_third_in_a_row);
    RUN(each_further_silent_session_doubles_the_refusal_up_to_its_cap);
    RUN(gate_memory_holds_no_entry_once_an_identitys_state_has_lapsed);
    RUN(the_refused_count_goes_with_its_silent_session_record);
    RUN(a_redial_is_not_held_by_the_heard_floor);
    RUN(the_redial_memory_refuses_a_seen_ephemeral_and_a_full_memory_until_it_ages_out);
    RUN(the_swap_stamps_the_dampener_only_for_a_heard_peering_and_clears_the_redial_memory);
    RUN(the_redial_memory_outlives_a_frame_and_the_lapse_of_the_rest_of_the_identitys_memory);
    RUN(the_redial_memory_outlives_the_first_frame_of_a_heard_session_and_a_move);
    RUN(the_proof_that_would_make_four_consecutive_split_redial_swaps_of_one_identity_trips);
    RUN(three_consecutive_split_redial_swaps_do_not_trip);
    RUN(a_redial_swap_with_a_readable_frame_since_the_last_starts_a_new_chain);
    RUN(a_redial_swap_whose_unreadable_frames_all_fall_within_the_grace_starts_a_new_chain);
    RUN(a_redial_swap_with_no_unreadable_frame_since_the_last_starts_a_new_chain);
    RUN(split_redial_swaps_more_than_the_window_apart_do_not_join);
    RUN(split_redial_swaps_two_hundred_seconds_apart_trip);
    RUN(a_redial_swap_at_a_new_epoch_starts_a_new_chain);
    RUN(a_bar_lasts_its_length_and_then_lapses);
    RUN(a_second_bar_within_the_horizon_doubles_up_to_the_cap);
    RUN(a_bar_after_the_horizon_starts_again_at_the_base_length);
    RUN(unbar_clears_the_bar_and_the_chain_and_keeps_the_escalation);
    RUN(gate_refuses_every_source_from_a_barred_identity);
    RUN(heard_framed_and_forget_never_drop_a_running_bar_or_chain);
    RUN(lapse_keeps_an_identity_with_a_running_bar_and_drops_a_lapsed_one);
    RUN(the_proof_that_would_make_six_consecutive_alternating_redial_swaps_of_one_identity_trips);
    RUN(five_consecutive_alternating_redial_swaps_do_not_trip);
    RUN(a_redial_swap_on_the_held_transport_clears_the_alternating_chain);
    RUN(alternating_redial_swaps_more_than_the_window_apart_do_not_join);
    RUN(an_alternating_redial_swap_at_a_new_epoch_starts_a_new_chain);
    RUN(lapse_keeps_an_identity_whose_alternating_chain_still_joins);
    RUN(an_alternating_trip_within_the_horizon_of_a_split_bar_doubles_it);
    RUN(transactional);
#undef RUN
    free(slots); puts("settle gates: 40 upstream tests and transactional boundary checks passed");
}
