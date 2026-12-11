/* The table contract the node executor codes against (nostrc-qtpj9.1/.2):
 * H1 incumbent retention through Ask/Hello/Sent until the candidate's proof,
 * the proof-required replacement (C-local FIPS_SETTLE_IN_STAGE_REPLACE), and
 * precommit stage/abort/commit with live state, outputs and leases intact. */
#include "fakes/settle_table.h"
#include "fakes/host.h"
#include <fips/proto/link.h>
#include <stdio.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"table:%d: %s\n",__LINE__,#x); abort(); } } while (0)
static const uint8_t E1[8]={1,1,1,1,1,1,1,1}, E2[8]={2,2,2,2,2,2,2,2};
static fips_node_addr peer(unsigned n) { fips_node_addr p; memset(p.bytes,(int)n,16); return p; }
static fips_settle_pair pair(unsigned n)
{ fips_settle_pair p={.transport={1}}; uint8_t b=(uint8_t)n; CHECK(fips_transport_addr_new(&b,1,&p.addr)==FIPS_OK); return p; }
static void drain(fips_settle_table *t)
{
    fips_settle_outputs out=fips_settle_table_outputs(t);
    for (size_t i=0;i<out.count;++i) if (out.items[i].lease.live) { uint32_t n; CHECK(fips_rekey_index_lease_release(&out.items[i].lease,&n)); }
}
static fips_settle_outputs go(fips_settle_table *t, fips_settle_input *in, uint64_t now)
{ CHECK(fips_settle_table_step(t,in,fips_test_instant(now))==FIPS_OK); return fips_settle_table_outputs(t); }
static size_t count(fips_settle_outputs out, fips_settle_output_kind kind)
{ size_t n=0; for (size_t i=0;i<out.count;++i) n+=out.items[i].kind==kind; return n; }
static const fips_settle_output *find(fips_settle_outputs out, fips_settle_output_kind kind)
{ for (size_t i=0;i<out.count;++i) if (out.items[i].kind==kind) return &out.items[i]; return NULL; }
static uint64_t held_link(fips_settle_table *t) { fips_node_addr p=peer(2); const fips_settle_held *h=fips_settle_table_held(t,&p); CHECK(h); return h->link; }
typedef struct world { fips_test_settle_table *f; fips_settle_table *t; uint64_t incumbent, candidate; fips_settle_pair current; } world;
/* This node peer(1) holds peer(2) on its own Dial/Msg2 at pair(1), no frame heard yet. */
static world incumbent(void)
{
    fips_settle_params p=fips_settle_params_default(); world w={0};
    w.f=fips_test_settle_table_create(peer(1),&p,8,4,64,64); w.t=&w.f->table;
    uint8_t m1[4]={0,0,0,1}; fips_rekey_index_lease lease={.index=1,.live=true};
    fips_settle_input in={.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=peer(2),.to=pair(1),.msg1={m1,4},.lease=&lease}};
    fips_settle_outputs out=go(w.t,&in,0); CHECK(find(out,FIPS_SETTLE_OUT_OPENED)); uint64_t link=find(out,FIPS_SETTLE_OUT_OPENED)->link;
    in=(fips_settle_input){.kind=FIPS_SETTLE_IN_MSG2,.data.msg2={.link=link,.from=pair(1)}}; memcpy(in.data.msg2.epoch,E1,8);
    out=go(w.t,&in,0); CHECK(find(out,FIPS_SETTLE_OUT_INSTALL)); drain(w.t);
    w.incumbent=held_link(w.t); CHECK(w.incumbent==link); w.current=pair(1);
    fips_node_addr q=peer(2); CHECK(!fips_settle_table_held(w.t,&q)->has_last); /* no frame heard on it yet */
    return w;
}
static fips_settle_input msg1(fips_settle_input_kind kind, const uint8_t epoch[8], unsigned from, uint8_t *bytes)
{
    fips_settle_input in={.kind=kind};
    fips_settle_read r={.peer=peer(2),.from=pair(from),.bytes={bytes,4}}; memset(r.ephemeral,0,32); r.ephemeral[0]=bytes[3]; memcpy(r.epoch,epoch,8);
    if (kind==FIPS_SETTLE_IN_MSG1) { in.data.msg1.read=r; in.data.msg1.reachable=true; } else in.data.read=r;
    return in;
}
/* The candidate asked for at `now`: Ask on a new link, the incumbent kept,
 * then its Hello and Sent, the incumbent still kept. */
static void candidate(world *w, fips_settle_input *in, uint64_t now)
{
    fips_settle_outputs out=go(w->t,in,now);
    CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1 && !count(out,FIPS_SETTLE_OUT_REMOVE) && !count(out,FIPS_SETTLE_OUT_RETIRE));
    w->candidate=find(out,FIPS_SETTLE_OUT_ASK)->link; CHECK(w->candidate!=w->incumbent && held_link(w->t)==w->incumbent);
    uint8_t m2[5]={2,0,0,0,9}; fips_rekey_index_lease lease={.index=2,.live=true};
    fips_settle_input hello={.kind=FIPS_SETTLE_IN_HELLO,.data.hello={.link=w->candidate,.msg2={m2,5},.lease=&lease}};
    out=go(w->t,&hello,now); CHECK(!lease.live && find(out,FIPS_SETTLE_OUT_ANSWER) && !count(out,FIPS_SETTLE_OUT_REMOVE) && !count(out,FIPS_SETTLE_OUT_INSTALL));
    CHECK(held_link(w->t)==w->incumbent);
    fips_settle_input sent={.kind=FIPS_SETTLE_IN_SENT,.data.link=w->candidate};
    out=go(w->t,&sent,now); CHECK(!count(out,FIPS_SETTLE_OUT_REMOVE) && !count(out,FIPS_SETTLE_OUT_INSTALL) && held_link(w->t)==w->incumbent);
}
/* The proof: the shell's fresh AEAD open under the candidate, ACL rechecked. */
static fips_settle_outputs proof(world *w, unsigned from, uint64_t now)
{ fips_settle_input in={.kind=FIPS_SETTLE_IN_LEG_HEARD,.data.leg_heard={.link=w->candidate,.from=pair(from)}}; return go(w->t,&in,now); }
static void proven(world *w, fips_settle_why why, uint64_t now)
{
    fips_settle_outputs out=proof(w,3,now); const fips_settle_output *rm=find(out,FIPS_SETTLE_OUT_REMOVE), *in=find(out,FIPS_SETTLE_OUT_INSTALL);
    CHECK(rm && rm->why==why && in && in->link==w->candidate && in->lease.index==2);
    CHECK(rm<in); /* the incumbent goes only with the proof, in the same plan */
    const fips_settle_output *reset=find(out,FIPS_SETTLE_OUT_RESET); /* the cause and the replace intent carried */
    CHECK(in->build==FIPS_SETTLE_BUILD_FRESH && reset && reset>in && reset->transition==FIPS_SETTLE_TRANSITION_REPLACE);
    drain(w->t); CHECK(held_link(w->t)==w->candidate);
}
/* Denied after the answer (the shell's ACL recheck failed on the fresh
 * proof, or it gives the answer up): Unsendable. Only the candidate goes,
 * with its own lease; a late proof for it evicts no one. */
static void denied(world *w, uint64_t now)
{
    fips_settle_input in={.kind=FIPS_SETTLE_IN_UNSENDABLE,.data.link=w->candidate};
    fips_settle_outputs out=go(w->t,&in,now); const fips_settle_output *free_=find(out,FIPS_SETTLE_OUT_FREE), *ret=find(out,FIPS_SETTLE_OUT_RETIRE);
    CHECK(free_ && free_->lease.index==2 && ret && ret->link==w->candidate && !count(out,FIPS_SETTLE_OUT_REMOVE) && !count(out,FIPS_SETTLE_OUT_INSTALL));
    for (size_t i=0;i<out.count;++i) CHECK(out.items[i].kind!=FIPS_SETTLE_OUT_CLOSE || !fips_settle_pair_equal(&out.items[i].pair,&w->current));
    drain(w->t); CHECK(held_link(w->t)==w->incumbent);
    out=proof(w,3,now+1); CHECK(!count(out,FIPS_SETTLE_OUT_REMOVE) && !count(out,FIPS_SETTLE_OUT_INSTALL) && held_link(w->t)==w->incumbent);
}
/* Denied at the ask (ACL or no index): Abandon, before any lease is drawn. */
static void abandoned(world *w, fips_settle_input *in, uint64_t now)
{
    fips_settle_outputs out=go(w->t,in,now); CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1 && !count(out,FIPS_SETTLE_OUT_REMOVE));
    w->candidate=find(out,FIPS_SETTLE_OUT_ASK)->link;
    fips_settle_input ab={.kind=FIPS_SETTLE_IN_ABANDON,.data.abandon={.link=w->candidate,.authorized=false}};
    out=go(w->t,&ab,now); const fips_settle_output *ret=find(out,FIPS_SETTLE_OUT_RETIRE);
    CHECK(ret && ret->link==w->candidate && !count(out,FIPS_SETTLE_OUT_FREE) && !count(out,FIPS_SETTLE_OUT_REMOVE) && held_link(w->t)==w->incumbent);
    out=proof(w,3,now+1); CHECK(!count(out,FIPS_SETTLE_OUT_REMOVE) && !count(out,FIPS_SETTLE_OUT_INSTALL) && held_link(w->t)==w->incumbent);
}
static void done(world *w, uint64_t now) { drain(w->t); fips_test_settle_table_destroy(w->f,fips_test_instant(now)); }
static void h1_a_new_epoch_msg1_keeps_the_incumbent_until_the_proof(void)
{
    world w=incumbent(); uint8_t b[4]={0,0,0,3}; fips_settle_input in=msg1(FIPS_SETTLE_IN_MSG1,E2,3,b);
    candidate(&w,&in,16000); proven(&w,FIPS_SETTLE_WHY_RESTART,16500); done(&w,16500);
}
static void h1_a_denied_restart_retires_only_the_candidate(void)
{
    world w=incumbent(); uint8_t b[4]={0,0,0,3}; fips_settle_input in=msg1(FIPS_SETTLE_IN_MSG1,E2,3,b);
    candidate(&w,&in,16000); denied(&w,16500); done(&w,17000);
    w=incumbent(); abandoned(&w,&in,16000); done(&w,16000);
}
static void h1_an_unproven_candidate_expires_alone(void)
{
    world w=incumbent(); uint8_t b[4]={0,0,0,3}; fips_settle_input in=msg1(FIPS_SETTLE_IN_MSG1,E2,3,b);
    candidate(&w,&in,16000); uint64_t at=16000+fips_settle_params_default().handshake.secs*1000;
    CHECK(fips_settle_table_poll(w.t,fips_test_instant(at))==FIPS_OK); fips_settle_outputs out=fips_settle_table_outputs(w.t);
    const fips_settle_output *free_=find(out,FIPS_SETTLE_OUT_FREE), *ret=find(out,FIPS_SETTLE_OUT_RETIRE);
    CHECK(free_ && free_->lease.index==2 && ret && ret->link==w.candidate && !count(out,FIPS_SETTLE_OUT_REMOVE)); drain(w.t);
    CHECK(held_link(w.t)==w.incumbent); out=proof(&w,3,at+1); CHECK(!count(out,FIPS_SETTLE_OUT_REMOVE) && !count(out,FIPS_SETTLE_OUT_INSTALL) && held_link(w.t)==w.incumbent); done(&w,at+1);
}
static void parity_replace_still_removes_the_incumbent_before_its_ask(void)
{
    world w=incumbent(); uint8_t b[4]={0,0,0,3}; fips_settle_input in=msg1(FIPS_SETTLE_IN_REPLACE,E1,3,b);
    fips_settle_outputs out=go(w.t,&in,16000); const fips_settle_output *rm=find(out,FIPS_SETTLE_OUT_REMOVE), *ask=find(out,FIPS_SETTLE_OUT_ASK);
    CHECK(rm && rm->why==FIPS_SETTLE_WHY_REPLACEMENT && ask && rm<ask); /* upstream 6e44e88b Table::admit */
    fips_node_addr p=peer(2); CHECK(!fips_settle_table_held(w.t,&p)); done(&w,16000);
}
static void stage_replace_keeps_the_incumbent_until_the_proof(void)
{
    world w=incumbent(); uint8_t b[4]={0,0,0,3}; fips_settle_input in=msg1(FIPS_SETTLE_IN_STAGE_REPLACE,E1,3,b);
    candidate(&w,&in,16000); proven(&w,FIPS_SETTLE_WHY_REPLACEMENT,16500); done(&w,16500);
    w=incumbent(); candidate(&w,&in,16000); denied(&w,16500); done(&w,17000);
    w=incumbent(); abandoned(&w,&in,16000); done(&w,16000);
    /* Through the same gate floors as Replace: refused inside the heard floor. */
    w=incumbent(); fips_settle_outputs out=go(w.t,&in,500); const fips_settle_output *r=find(out,FIPS_SETTLE_OUT_REJECT);
    CHECK(r && r->has_source && r->source==FIPS_SETTLE_SOURCE_REPLACEMENT && r->refusal==FIPS_SETTLE_GATE_HEARD);
    CHECK(!count(out,FIPS_SETTLE_OUT_REMOVE) && !count(out,FIPS_SETTLE_OUT_ASK) && held_link(w.t)==w.incumbent); done(&w,500);
    /* With no peer held it admits as Replace does. */
    fips_settle_params p=fips_settle_params_default(); fips_test_settle_table *f=fips_test_settle_table_create(peer(1),&p,8,4,64,64);
    out=go(&f->table,&in,0); CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1 && !count(out,FIPS_SETTLE_OUT_REMOVE));
    fips_test_settle_table_destroy(f,fips_test_instant(0));
}
static void a_staged_plan_aborts_with_the_live_table_outputs_and_leases_unchanged(void)
{
    world w=incumbent(); fips_settle_table *t=w.t; fips_node_addr q=peer(2);
    CHECK(fips_settle_table_commit(t)==FIPS_ERR_RANGE && fips_settle_table_abort(t)==FIPS_ERR_RANGE);
    fips_settle_outputs live=fips_settle_table_outputs(t); fips_settle_output first=live.items[0]; size_t n=live.count;
    fips_settle_held before=*fips_settle_table_held(t,&q); uint64_t next=fips_settle_table_links(t)->next; unsigned active=t->active;
    /* The host denies a plan that removes the live incumbent without proof. */
    uint8_t b[4]={0,0,0,3}; fips_settle_input in=msg1(FIPS_SETTLE_IN_REPLACE,E1,3,b);
    CHECK(fips_settle_table_stage(t,&in,fips_test_instant(16000))==FIPS_OK);
    fips_settle_outputs plan=fips_settle_table_staged_outputs(t); const fips_settle_output *rm=find(plan,FIPS_SETTLE_OUT_REMOVE);
    CHECK(rm && !memcmp(rm->peer.bytes,q.bytes,16) && !fips_settle_table_staged_held(t,&q) && fips_settle_table_held(t,&q));
    /* While staged, every other mutation is refused. */
    CHECK(fips_settle_table_step(t,&in,fips_test_instant(16000))==FIPS_ERR_RANGE);
    CHECK(fips_settle_table_stage(t,&in,fips_test_instant(16000))==FIPS_ERR_RANGE);
    CHECK(fips_settle_table_poll(t,fips_test_instant(16000))==FIPS_ERR_RANGE && fips_settle_table_close(t,fips_test_instant(16000))==FIPS_ERR_RANGE);
    fips_settle_input heard={.kind=FIPS_SETTLE_IN_HEARD,.data.heard={.peer=q,.from=pair(1),.kind=FIPS_LINK_Heartbeat}};
    CHECK(fips_settle_table_step(t,&heard,fips_test_instant(16000))==FIPS_ERR_RANGE);
    uint32_t refused; CHECK(!fips_settle_table_count_refused(t,&q,&refused) && !fips_settle_table_take_refused(t,&q));
    CHECK(fips_settle_table_abort(t)==FIPS_OK && !fips_settle_table_staged_outputs(t).count);
    live=fips_settle_table_outputs(t); const fips_settle_held *after=fips_settle_table_held(t,&q);
    CHECK(t->active==active && live.count==n && !memcmp(&live.items[0],&first,sizeof(first)) && fips_settle_table_links(t)->next==next);
    CHECK(after && after->link==before.link && after->heard==before.heard && !memcmp(&after->current,&before.current,sizeof(before.current)));
    /* An aborted Dial leaves its lease with the host. */
    uint8_t m1[4]={0,0,0,7}; fips_rekey_index_lease lease={.index=7,.live=true};
    fips_settle_input dial={.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=peer(3),.to=pair(5),.msg1={m1,4},.lease=&lease}};
    CHECK(fips_settle_table_stage(t,&dial,fips_test_instant(16000))==FIPS_OK && lease.live && find(fips_settle_table_staged_outputs(t),FIPS_SETTLE_OUT_OPENED));
    CHECK(fips_settle_table_abort(t)==FIPS_OK && lease.live && !fips_settle_leg_get(fips_settle_table_legs(t),next));
    /* A committed one moves it, once: the leg owns it, the host's object is empty. */
    CHECK(fips_settle_table_stage(t,&dial,fips_test_instant(16000))==FIPS_OK && lease.live);
    CHECK(fips_settle_table_commit(t)==FIPS_OK && !lease.live && fips_settle_table_commit(t)==FIPS_ERR_RANGE);
    live=fips_settle_table_outputs(t); CHECK(find(live,FIPS_SETTLE_OUT_OPENED) && fips_settle_leg_get(fips_settle_table_legs(t),find(live,FIPS_SETTLE_OUT_OPENED)->link)->lease.index==7);
    /* A staged plan that fails stages nothing and leaves the lease with the host. */
    lease=(fips_rekey_index_lease){.index=8,.live=true}; dial.data.dial.msg1.length=FIPS_SETTLE_MESSAGE_CAPACITY+1;
    CHECK(fips_settle_table_stage(t,&dial,fips_test_instant(16000))==FIPS_ERR_RANGE && lease.live && !t->staged);
    uint32_t index; CHECK(fips_rekey_index_lease_release(&lease,&index) && index==8);
    /* The proof-required replacement commits as staged: Ask, no Remove. */
    in=msg1(FIPS_SETTLE_IN_STAGE_REPLACE,E1,3,b);
    CHECK(fips_settle_table_stage(t,&in,fips_test_instant(16000))==FIPS_OK); plan=fips_settle_table_staged_outputs(t);
    CHECK(count(plan,FIPS_SETTLE_OUT_ASK)==1 && !count(plan,FIPS_SETTLE_OUT_REMOVE) && fips_settle_table_staged_held(t,&q)->link==before.link);
    fips_settle_output staged=*find(plan,FIPS_SETTLE_OUT_ASK);
    CHECK(fips_settle_table_commit(t)==FIPS_OK); live=fips_settle_table_outputs(t);
    CHECK(live.count==1 && !memcmp(&live.items[0],&staged,sizeof(staged)) && held_link(t)==before.link);
    done(&w,16000);
}
void fips_test_settle_contract(void)
{
    h1_a_new_epoch_msg1_keeps_the_incumbent_until_the_proof();
    h1_a_denied_restart_retires_only_the_candidate();
    h1_an_unproven_candidate_expires_alone();
    parity_replace_still_removes_the_incumbent_before_its_ask();
    stage_replace_keeps_the_incumbent_until_the_proof();
    a_staged_plan_aborts_with_the_live_table_outputs_and_leases_unchanged();
    puts("settle contract: H1 incumbent retention, proof-required replacement and precommit stage/abort/commit passed");
}
