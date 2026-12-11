#include "fakes/settle_table.h"
#include "fakes/host.h"
#include <fips/proto/link.h>
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"table:%d: %s\n",__LINE__,#x); abort(); } } while (0)
static fips_node_addr peer(unsigned n) { fips_node_addr p; memset(p.bytes,(int)n,16); return p; }
static fips_settle_pair pair(unsigned n)
{ fips_settle_pair p={.transport={1}}; uint8_t b=(uint8_t)n; CHECK(fips_transport_addr_new(&b,1,&p.addr)==FIPS_OK); return p; }
static void step(fips_settle_table *t,fips_settle_input *in,uint64_t now)
{ CHECK(fips_settle_table_step(t,in,fips_test_instant(now))==FIPS_OK); }
/* Upstream tests/table.rs: Ops::hold_answer and Ops::move_answer, reached
 * through the test hooks. The larger node peer(2) holds peer(1) on its own
 * dial to pair(1), beside an answer to peer(1)'s msg1 2 from pair(3). */
static const uint8_t E1[8]={1,1,1,1,1,1,1,1};
static void digest(unsigned n, uint8_t out[32]) { memset(out,0,32); out[0]=(uint8_t)n; out[31]=0xe5; }
static fips_settle_outputs go(fips_settle_table *t, fips_settle_input *in, uint64_t now)
{ step(t,in,now); return fips_settle_table_outputs(t); }
typedef struct beside { fips_test_settle_table *f; fips_settle_table *t; uint64_t dialed, inbound; } beside;
static beside held_beside_an_answer(void)
{
    fips_settle_params p=fips_settle_params_default(); beside b={0};
    b.f=fips_test_settle_table_create(peer(2),&p,8,4,64,64); b.t=&b.f->table;
    uint8_t one[4]={0,0,0,1}, two[4]={0,0,0,2}, answer[5]={2,0,0,0,2};
    fips_rekey_index_lease lease={.index=1,.live=true};
    fips_settle_input in={.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=peer(1),.to=pair(1),.msg1={one,4},.lease=&lease}};
    fips_settle_outputs out=go(b.t,&in,0); CHECK(out.count && out.items[0].kind==FIPS_SETTLE_OUT_OPENED);
    b.dialed=out.items[0].link; fips_test_settle_drain(b.t);
    in=(fips_settle_input){.kind=FIPS_SETTLE_IN_MSG1,.data.msg1={.read={.peer=peer(1),.from=pair(3),.bytes={two,4}},.reachable=true}};
    digest(2,in.data.msg1.read.ephemeral); memcpy(in.data.msg1.read.epoch,E1,8);
    out=go(b.t,&in,0); uint64_t ask=0; bool asked=false;
    for (size_t i=0;i<out.count;++i) if (out.items[i].kind==FIPS_SETTLE_OUT_ASK) { asked=true; ask=out.items[i].link; }
    CHECK(asked); fips_test_settle_drain(b.t);
    lease=(fips_rekey_index_lease){.index=2,.live=true};
    in=(fips_settle_input){.kind=FIPS_SETTLE_IN_HELLO,.data.hello={.link=ask,.msg2={answer,5},.lease=&lease}};
    out=go(b.t,&in,0); CHECK(!lease.live); bool sent=false;
    for (size_t i=0;i<out.count;++i) if (out.items[i].kind==FIPS_SETTLE_OUT_ANSWER && !out.items[i].stored) { sent=true; b.inbound=out.items[i].link; }
    CHECK(sent); fips_test_settle_drain(b.t);
    in=(fips_settle_input){.kind=FIPS_SETTLE_IN_MSG2,.data.msg2={.link=b.dialed,.from=pair(1)}}; memcpy(in.data.msg2.epoch,E1,8);
    (void)go(b.t,&in,0); fips_test_settle_drain(b.t);
    fips_node_addr small=peer(1); const fips_settle_held *h=fips_settle_table_held(b.t,&small);
    CHECK(h && h->link==b.dialed); CHECK(fips_settle_leg_get(fips_settle_table_legs(b.t),b.inbound));
    return b;
}
static void done(beside *b, uint64_t now) { fips_test_settle_drain(b->t); fips_test_settle_table_destroy(b->f,fips_test_instant(now)); }
static fips_status hold(beside *b, unsigned who, uint64_t now)
{
    uint8_t e[32]; digest(2,e); fips_settle_pair to=pair(4);
    return fips_settle_table_hold_answer(b->t,peer(who),b->inbound,&to,E1,e,fips_test_instant(now));
}
static fips_status move(beside *b, unsigned who, uint64_t now)
{
    uint8_t e[32]; digest(2,e); fips_settle_pair to=pair(3);
    return fips_settle_table_move_answer(b->t,peer(who),b->inbound,&to,E1,e,fips_test_instant(now));
}
static bool same_link(const fips_settle_link *a, const fips_settle_link *b, bool capable)
{
    if (a->active!=b->active || a->released!=b->released || (capable && a->capable!=b->capable) || a->number!=b->number
        || !fips_settle_pair_equal(&a->setup,&b->setup) || a->direction!=b->direction || a->holder.peer!=b->holder.peer
        || memcmp(a->holder.identity.bytes,b->holder.identity.bytes,16) || a->path_count!=b->path_count) return false;
    for (size_t i=0;i<a->path_count;++i)
        if (a->paths[i].state!=b->paths[i].state || !fips_settle_pair_equal(&a->paths[i].pair,&b->paths[i].pair)) return false;
    return true;
}
static void holding_installs_the_answers_lease_and_retires_the_answers_link(void)
{
    beside b=held_beside_an_answer(); fips_settle_link record=*fips_settle_link_get(fips_settle_table_links(b.t),b.dialed);
    CHECK(hold(&b,1,10)==FIPS_OK); fips_settle_outputs out=fips_settle_table_outputs(b.t);
    CHECK(out.count==3 && out.items[0].kind==FIPS_SETTLE_OUT_INSTALL && out.items[0].link==b.dialed && out.items[0].lease.live && out.items[0].lease.index==2);
    CHECK(out.items[1].kind==FIPS_SETTLE_OUT_RESET && !memcmp(out.items[1].peer.bytes,peer(1).bytes,16) && out.items[1].transition==FIPS_SETTLE_TRANSITION_MOVE);
    CHECK(out.items[2].kind==FIPS_SETTLE_OUT_RETIRE && out.items[2].link==b.inbound && !out.items[2].close_count);
    fips_node_addr small=peer(1); const fips_settle_held *h=fips_settle_table_held(b.t,&small); fips_settle_pair four=pair(4); uint8_t e[32]; digest(2,e);
    CHECK(h && h->link==b.dialed && fips_settle_pair_equal(&h->current,&four) && h->has_setup && !memcmp(h->setup,e,32) && !h->heard);
    CHECK(same_link(fips_settle_link_get(fips_settle_table_links(b.t),b.dialed),&record,true));
    CHECK(!fips_settle_link_get(fips_settle_table_links(b.t),b.inbound)); done(&b,10);
}
static void holding_on_a_link_known_capable_leaves_its_record_not_capable(void)
{
    beside b=held_beside_an_answer();
    fips_settle_input in={.kind=FIPS_SETTLE_IN_CAPABLE,.data.link=b.dialed}; (void)go(b.t,&in,0); fips_test_settle_drain(b.t);
    fips_settle_link before=*fips_settle_link_get(fips_settle_table_links(b.t),b.dialed); CHECK(before.capable);
    CHECK(hold(&b,1,10)==FIPS_OK); const fips_settle_link *after=fips_settle_link_get(fips_settle_table_links(b.t),b.dialed);
    CHECK(!after->capable && same_link(after,&before,false)); done(&b,10);
}
static void holding_rebuilds_from_the_carry_as_responder(void)
{
    beside b=held_beside_an_answer(); CHECK(hold(&b,1,10)==FIPS_OK); fips_settle_outputs out=fips_settle_table_outputs(b.t);
    fips_settle_pair four=pair(4); bool found=false;
    for (size_t i=0;i<out.count;++i) { const fips_settle_output *o=&out.items[i];
        found|=o->kind==FIPS_SETTLE_OUT_INSTALL && o->link==b.dialed && fips_settle_pair_equal(&o->pair,&four) && o->build==FIPS_SETTLE_BUILD_FROM_CARRY && !o->initiator; }
    CHECK(found); done(&b,10);
}
static void holding_a_peer_not_held_frees_the_answers_lease_and_retires_its_link(void)
{
    beside b=held_beside_an_answer(); CHECK(hold(&b,2,10)==FIPS_OK); fips_settle_outputs out=fips_settle_table_outputs(b.t);
    CHECK(out.count==2 && out.items[0].kind==FIPS_SETTLE_OUT_FREE && out.items[0].lease.index==2);
    CHECK(out.items[1].kind==FIPS_SETTLE_OUT_RETIRE && out.items[1].link==b.inbound && !out.items[1].close_count);
    fips_node_addr large=peer(2); CHECK(!fips_settle_table_held(b.t,&large));
    CHECK(!fips_settle_link_get(fips_settle_table_links(b.t),b.inbound)); done(&b,10);
}
static void moving_onto_an_answers_link_installs_the_answers_lease_there_and_retires_the_link_it_held(void)
{
    beside b=held_beside_an_answer(); CHECK(move(&b,1,10)==FIPS_OK); fips_settle_outputs out=fips_settle_table_outputs(b.t);
    fips_settle_pair one=pair(1), three=pair(3);
    CHECK(out.count==3 && out.items[0].kind==FIPS_SETTLE_OUT_INSTALL && out.items[0].link==b.inbound && fips_settle_pair_equal(&out.items[0].pair,&three)
        && out.items[0].build==FIPS_SETTLE_BUILD_FROM_CARRY && !out.items[0].initiator && out.items[0].lease.live && out.items[0].lease.index==2);
    CHECK(out.items[1].kind==FIPS_SETTLE_OUT_RESET && !memcmp(out.items[1].peer.bytes,peer(1).bytes,16) && out.items[1].transition==FIPS_SETTLE_TRANSITION_MOVE);
    CHECK(out.items[2].kind==FIPS_SETTLE_OUT_RETIRE && out.items[2].link==b.dialed && out.items[2].close_count==1
        && fips_settle_pair_equal(&out.closes[out.items[2].close_offset],&one));
    fips_node_addr small=peer(1); const fips_settle_held *h=fips_settle_table_held(b.t,&small); uint8_t e[32]; digest(2,e);
    CHECK(h && h->link==b.inbound && fips_settle_pair_equal(&h->current,&three) && h->has_setup && !memcmp(h->setup,e,32) && h->heard);
    const fips_settle_link *r=fips_settle_link_get(fips_settle_table_links(b.t),b.inbound);
    CHECK(r && r->holder.peer && !memcmp(r->holder.identity.bytes,small.bytes,16));
    CHECK(!fips_settle_link_get(fips_settle_table_links(b.t),b.dialed)); done(&b,10);
}
static void moving_keeps_whether_it_was_heard_its_install_instant_and_its_last_frame(void)
{
    beside b=held_beside_an_answer();
    fips_settle_input in={.kind=FIPS_SETTLE_IN_HEARD,.data.heard={.peer=peer(1),.from=pair(1),.kind=FIPS_LINK_Heartbeat}};
    (void)go(b.t,&in,1000); fips_test_settle_drain(b.t);
    fips_node_addr small=peer(1); fips_settle_held before=*fips_settle_table_held(b.t,&small);
    CHECK(before.has_last && before.last.opaque[0]==1000);
    CHECK(move(&b,1,30000)==FIPS_OK); const fips_settle_held *after=fips_settle_table_held(b.t,&small);
    CHECK(after && after->heard==before.heard && after->installed.opaque[0]==before.installed.opaque[0]
        && after->has_last==before.has_last && after->last.opaque[0]==before.last.opaque[0]);
    done(&b,30000);
}
static void moving_a_peer_not_held_frees_the_answers_lease_and_retires_its_link(void)
{
    beside b=held_beside_an_answer(); CHECK(move(&b,2,10)==FIPS_OK); fips_settle_outputs out=fips_settle_table_outputs(b.t);
    CHECK(out.count==2 && out.items[0].kind==FIPS_SETTLE_OUT_FREE && out.items[0].lease.index==2);
    CHECK(out.items[1].kind==FIPS_SETTLE_OUT_RETIRE && out.items[1].link==b.inbound && !out.items[1].close_count);
    fips_node_addr large=peer(2); CHECK(!fips_settle_table_held(b.t,&large));
    CHECK(!fips_settle_link_get(fips_settle_table_links(b.t),b.inbound) && fips_settle_link_get(fips_settle_table_links(b.t),b.dialed));
    /* With the leg gone the hook has nothing to take: ERR_RANGE, nothing changed. */
    CHECK(move(&b,1,10)==FIPS_ERR_RANGE && hold(&b,1,10)==FIPS_ERR_RANGE); done(&b,10);
}
static void answers(void)
{
    holding_installs_the_answers_lease_and_retires_the_answers_link();
    holding_on_a_link_known_capable_leaves_its_record_not_capable();
    holding_rebuilds_from_the_carry_as_responder();
    holding_a_peer_not_held_frees_the_answers_lease_and_retires_its_link();
    moving_onto_an_answers_link_installs_the_answers_lease_there_and_retires_the_link_it_held();
    moving_keeps_whether_it_was_heard_its_install_instant_and_its_last_frame();
    moving_a_peer_not_held_frees_the_answers_lease_and_retires_its_link();
}
void fips_test_settle_table_boundaries(void)
{
    fips_settle_params p=fips_settle_params_default(); fips_test_settle_table *f=fips_test_settle_table_create(peer(1),&p,2,4,32,32); fips_settle_table *t=&f->table;
    fips_settle_input in={.kind=FIPS_SETTLE_IN_CONNECTING,.data.connecting={.peer=peer(2),.to=pair(1),.has_cap=true,.cap=1}};
    step(t,&in,0); fips_settle_outputs out=fips_settle_table_outputs(t); CHECK(out.count==1 && out.items[0].kind==FIPS_SETTLE_OUT_OPENED); uint64_t link=out.items[0].link;
    uint8_t msg[]={1,2,3}; fips_rekey_index_lease lease={.index=1,.live=true};
    in=(fips_settle_input){.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=peer(3),.to=pair(9),.msg1={msg,3},.lease=&lease,.has_link=true,.link=link,.has_cap=true,.cap=5}};
    step(t,&in,0); CHECK(!lease.live);
    const fips_settle_leg *leg=fips_settle_leg_get(fips_settle_table_legs(t),link);
    CHECK(leg && !memcmp(leg->peer.bytes,peer(2).bytes,16) && leg->resends==1);
    lease=(fips_rekey_index_lease){.index=2,.live=true}; in.data.dial.has_link=false; step(t,&in,0); CHECK(!lease.live);
    lease=(fips_rekey_index_lease){.index=3,.live=true};
    unsigned active=t->active; const fips_settle_legs *before=fips_settle_table_legs(t); out=fips_settle_table_outputs(t); fips_settle_output saved=out.items[0];
    CHECK(fips_settle_table_step(t,&in,fips_test_instant(0))==FIPS_ERR_RANGE && lease.live && t->active==active);
    CHECK(fips_settle_table_legs(t)==before && fips_settle_table_outputs(t).items==out.items && !memcmp(&saved,out.items,sizeof(saved)));
    CHECK(fips_settle_leg_get(before,link)->lease.live && !memcmp(fips_settle_leg_get(before,link)->msg1,msg,3));
    uint32_t index; CHECK(fips_rekey_index_lease_release(&lease,&index) && index==3);
    in=(fips_settle_input){.kind=FIPS_SETTLE_IN_MSG2,.data.msg2={.link=link,.from=pair(1)}}; memset(in.data.msg2.epoch,1,8); step(t,&in,1);
    out=fips_settle_table_outputs(t); CHECK(out.count==2 && out.items[0].kind==FIPS_SETTLE_OUT_INSTALL && out.items[0].lease.live); active=t->active;
    CHECK(fips_settle_table_poll(t,fips_test_instant(2))==FIPS_ERR_RANGE && t->active==active && out.items[0].lease.live);
    in=(fips_settle_input){.kind=FIPS_SETTLE_IN_HEARD,.data.heard={.peer=peer(2),.from=pair(1),.kind=FIPS_LINK_Heartbeat}};
    CHECK(fips_settle_table_step(t,&in,fips_test_instant(2))==FIPS_ERR_RANGE);
    CHECK(!fips_settle_table_held(t,&in.data.heard.peer)->has_last && out.items[0].lease.live);
    CHECK(fips_rekey_index_lease_release(&out.items[0].lease,&index) && index==1);
    step(t,&in,2);
    const fips_settle_held *h=fips_settle_table_held(t,&in.data.heard.peer);
    CHECK(h && h->has_last && h->last.opaque[0]==2 && !fips_settle_table_outputs(t).count);
    CHECK(fips_settle_table_poll(t,fips_test_instant(2))==FIPS_OK);
    lease=(fips_rekey_index_lease){.index=4,.live=true}; in=(fips_settle_input){.kind=FIPS_SETTLE_IN_HELLO,.data.hello={.link=999,.msg2={msg,3},.lease=&lease}}; step(t,&in,3);
    out=fips_settle_table_outputs(t); CHECK(!lease.live && out.count==1 && out.items[0].kind==FIPS_SETTLE_OUT_FREE && out.items[0].lease.index==4); fips_test_settle_drain(t);
    CHECK(fips_settle_table_close(t,fips_test_instant(4))==FIPS_OK); fips_test_settle_drain(t); CHECK(!fips_settle_table_held(t,&(fips_node_addr){{2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2}}));
    CHECK(fips_settle_table_close(t,fips_test_instant(5))==FIPS_OK && !fips_settle_table_outputs(t).count);
    fips_test_settle_table_destroy(f,fips_test_instant(5));

    /* A reap can fill scratch outputs before its close arena fails. Neither
     * the live leg/lease nor the previous live output may be touched. */
    f=fips_test_settle_table_create(peer(1),&p,1,0,8,0); t=&f->table; lease=(fips_rekey_index_lease){.index=7,.live=true};
    in=(fips_settle_input){.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=peer(2),.to=pair(1),.msg1={msg,3},.lease=&lease}}; step(t,&in,0);
    out=fips_settle_table_outputs(t); saved=out.items[0]; active=t->active; link=out.items[0].link;
    CHECK(fips_settle_table_poll(t,fips_test_instant(30000))==FIPS_ERR_RANGE && t->active==active);
    CHECK(!memcmp(&saved,out.items,sizeof(saved)) && fips_settle_leg_get(fips_settle_table_legs(t),link)->lease.live);
    bool found=false; CHECK(fips_settle_table_drop_leg(t,link,&found,&lease)==FIPS_OK && found); CHECK(fips_rekey_index_lease_release(&lease,&index) && index==7);
    fips_test_settle_table_destroy(f,fips_test_instant(30000));
    answers();
    puts("settle table: arena rollback, input lease moves, connect facts, output ownership, close checks and 7 upstream hold/move-answer tests passed");
}
