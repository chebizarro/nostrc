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
/* ---- C-local H1 memory (table.h): retired epochs and expiry cooldowns ---- */
static const uint64_t HS=30000; /* the default handshake window, ms */
/* A msg1 of peer(2) from pair(3) at `epoch` (all bytes) with ephemeral `eph`. */
static fips_settle_input h1_msg1(fips_settle_input_kind kind, unsigned epoch, unsigned eph, uint8_t bytes[4])
{
    bytes[0]=0xa1; bytes[1]=(uint8_t)(eph>>8); bytes[2]=(uint8_t)eph; bytes[3]=(uint8_t)epoch;
    fips_settle_input in={.kind=kind}; fips_settle_read r={.peer=peer(2),.from=pair(3),.bytes={bytes,4}};
    memset(r.ephemeral,0,32); r.ephemeral[0]=0xa1; r.ephemeral[1]=bytes[1]; r.ephemeral[2]=bytes[2]; memset(r.epoch,(int)epoch,8);
    if (kind==FIPS_SETTLE_IN_MSG1) { in.data.msg1.read=r; in.data.msg1.reachable=true; } else in.data.read=r;
    return in;
}
static size_t live_legs(const fips_settle_table *t)
{ const fips_settle_legs *l=fips_settle_table_legs(t); size_t n=0; for (size_t i=0;i<l->capacity;++i) n+=l->slots[i].active; return n; }
static size_t entries(const fips_settle_retirements *r, bool cooldown)
{ size_t n=0; for (size_t i=0;i<FIPS_SETTLE_RETIRED_MAX;++i) n+=r->slots[i].active && r->slots[i].cooldown==cooldown; return n; }
static size_t epoch_entries(const fips_settle_retirements *r, unsigned epoch)
{
    uint8_t e[8]; memset(e,(int)epoch,8); size_t n=0;
    for (size_t i=0;i<FIPS_SETTLE_RETIRED_MAX;++i) n+=r->slots[i].active && !r->slots[i].cooldown && !memcmp(r->slots[i].value,e,8);
    return n;
}
/* Refused before classification: one Reject (peer, no source, Gate, why);
 * no Ask, Rekey, lease or leg; the held record and its gate memory as before. */
static void h1_refused(fips_settle_table *t, fips_settle_input *in, uint64_t now, fips_settle_refusal why)
{
    fips_node_addr q=peer(2); fips_settle_held before=*fips_settle_table_held(t,&q); size_t legs=live_legs(t);
    const fips_settle_memory *g=fips_settle_gate_get(fips_settle_table_gates(t),&q); bool had=g!=NULL;
    fips_settle_memory gb=had ? *g : (fips_settle_memory){0};
    fips_settle_outputs out=go(t,in,now); const fips_settle_output *r=out.count==1 ? &out.items[0] : NULL;
    CHECK(r && r->kind==FIPS_SETTLE_OUT_REJECT && r->has_peer && !memcmp(r->peer.bytes,q.bytes,16) && !r->has_source);
    CHECK(r->denial==FIPS_SETTLE_DENIAL_GATE && r->refusal==why && !r->lease.live);
    const fips_settle_held *after=fips_settle_table_held(t,&q);
    CHECK(after && after->link==before.link && !memcmp(after->epoch,before.epoch,8) && after->heard==before.heard &&
        after->has_last==before.has_last && fips_settle_pair_equal(&after->current,&before.current));
    CHECK(live_legs(t)==legs);
    g=fips_settle_gate_get(fips_settle_table_gates(t),&q);
    CHECK((g!=NULL)==had && (!g || (g->has_stamp==gb.has_stamp && g->replay_count==gb.replay_count && g->redial_count==gb.redial_count)));
}
/* Not refused by the H1 memory (another rule may still decide). */
static fips_settle_outputs h1_passed(fips_settle_table *t, fips_settle_input *in, uint64_t now)
{
    fips_settle_outputs out=go(t,in,now);
    for (size_t i=0;i<out.count;++i) CHECK(out.items[i].kind!=FIPS_SETTLE_OUT_REJECT ||
        (out.items[i].refusal!=FIPS_SETTLE_GATE_RETIRED && out.items[i].refusal!=FIPS_SETTLE_GATE_COOLING));
    return out;
}
/* peer(2) restarts from its held epoch to `epoch` through a held candidate
 * and its proof at `now` (which must clear the restart floors). */
static void h1_restart(world *w, unsigned epoch, unsigned eph, uint64_t now)
{
    uint8_t b[4]; fips_settle_input in=h1_msg1(FIPS_SETTLE_IN_MSG1,epoch,eph,b);
    candidate(w,&in,now); proven(w,FIPS_SETTLE_WHY_RESTART,now+100); w->incumbent=w->candidate; w->current=pair(3);
    fips_node_addr q=peer(2); uint8_t e[8]; memset(e,(int)epoch,8); CHECK(!memcmp(fips_settle_table_held(w->t,&q)->epoch,e,8));
}
static void h1_a_proven_restart_retires_the_old_epoch(void)
{
    world w=incumbent(); fips_settle_table *t=w.t; fips_node_addr q=peer(2); uint8_t b[4];
    CHECK(!entries(fips_settle_table_retirements(t),false) && !entries(fips_settle_table_retirements(t),true));
    h1_restart(&w,2,1,16000); /* E1 -> E2: E1 is retired, once */
    CHECK(entries(fips_settle_table_retirements(t),false)==1 && epoch_entries(fips_settle_table_retirements(t),1)==1);
    /* A recording at E1 (any ephemeral) is refused before Ask while E2 is held. */
    fips_settle_input stale=h1_msg1(FIPS_SETTLE_IN_MSG1,1,7,b); h1_refused(t,&stale,40000,FIPS_SETTLE_GATE_RETIRED);
    stale=h1_msg1(FIPS_SETTLE_IN_MSG1,1,8,b); h1_refused(t,&stale,40001,FIPS_SETTLE_GATE_RETIRED);
    /* The live epoch is unaffected: a same-epoch msg1 goes to the classifier. */
    fips_settle_input live=h1_msg1(FIPS_SETTLE_IN_MSG1,2,9,b); fips_settle_outputs out=h1_passed(t,&live,40002);
    CHECK(count(out,FIPS_SETTLE_OUT_REKEY)==1);
    /* Survives the gates' memory being reset: a first frame (heard forgets the
     * replay memory) and hours of quiet (the identity lapses past its horizon). */
    fips_settle_input heard={.kind=FIPS_SETTLE_IN_HEARD,.data.heard={.peer=q,.from=pair(3),.kind=FIPS_LINK_Heartbeat}};
    (void)go(t,&heard,40003); CHECK(fips_settle_table_held(t,&q)->heard);
    uint64_t later=40003+3*3600*1000ull; stale=h1_msg1(FIPS_SETTLE_IN_MSG1,1,10,b); h1_refused(t,&stale,later,FIPS_SETTLE_GATE_RETIRED);
    /* Never another identity's: peer(3), held at E1 on its own dial, rekeys. */
    uint8_t m1[4]={0,0,0,0x33}; fips_rekey_index_lease lease={.index=9,.live=true};
    fips_settle_input dial={.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=peer(3),.to=pair(6),.msg1={m1,4},.lease=&lease}};
    out=go(t,&dial,later); uint64_t link=find(out,FIPS_SETTLE_OUT_OPENED)->link;
    fips_settle_input m2={.kind=FIPS_SETTLE_IN_MSG2,.data.msg2={.link=link,.from=pair(6)}}; memcpy(m2.data.msg2.epoch,E1,8);
    out=go(t,&m2,later); CHECK(find(out,FIPS_SETTLE_OUT_INSTALL)); drain(t);
    fips_settle_input other=h1_msg1(FIPS_SETTLE_IN_MSG1,1,11,b); other.data.msg1.read.peer=peer(3); other.data.msg1.read.from=pair(6);
    out=h1_passed(t,&other,later+1); CHECK(count(out,FIPS_SETTLE_OUT_REKEY)==1);
    /* Only while held: once peer(2) has gone, E1 is admitted afresh. */
    fips_settle_input ended={.kind=FIPS_SETTLE_IN_ENDED,.data.peer=q}; (void)go(t,&ended,later+2); drain(t);
    stale=h1_msg1(FIPS_SETTLE_IN_MSG1,1,12,b); out=h1_passed(t,&stale,later+3); CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1);
    CHECK(epoch_entries(fips_settle_table_retirements(t),1)==1); /* remembered, not forgotten */
    done(&w,later+3);
}
static void h1_an_own_msg2_restart_retires_the_old_epoch(void)
{
    world w=incumbent(); fips_settle_table *t=w.t; uint8_t b[4]; uint32_t index=10;
    /* This node's own dial authenticates the peer's msg2 at another epoch:
     * OwnRestart removes the incumbent and installs the dial. */
    const unsigned epochs[]={2,1,2};
    for (unsigned k=0;k<3;++k) {
        uint8_t m1[4]={0,0,1,(uint8_t)k}; fips_rekey_index_lease lease={.index=index++,.live=true};
        fips_settle_input dial={.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=peer(2),.to=pair(1),.msg1={m1,4},.lease=&lease}};
        uint64_t now=16000+k*20000; fips_settle_outputs out=go(t,&dial,now); uint64_t link=find(out,FIPS_SETTLE_OUT_OPENED)->link;
        fips_settle_input m2={.kind=FIPS_SETTLE_IN_MSG2,.data.msg2={.link=link,.from=pair(1)}}; memset(m2.data.msg2.epoch,(int)epochs[k],8);
        out=go(t,&m2,now); const fips_settle_output *rm=find(out,FIPS_SETTLE_OUT_REMOVE);
        CHECK(rm && rm->why==FIPS_SETTLE_WHY_OWN_RESTART && find(out,FIPS_SETTLE_OUT_INSTALL)); drain(t);
        if (k==0) { fips_settle_input stale=h1_msg1(FIPS_SETTLE_IN_MSG1,1,20,b); h1_refused(t,&stale,now+1,FIPS_SETTLE_GATE_RETIRED); }
    }
    /* E1 retired twice (by the first and third installs) is one entry. */
    const fips_settle_retirements *r=fips_settle_table_retirements(t);
    CHECK(epoch_entries(r,1)==1 && epoch_entries(r,2)==1 && entries(r,false)==2);
    fips_settle_input stale=h1_msg1(FIPS_SETTLE_IN_MSG1,1,21,b); h1_refused(t,&stale,60001,FIPS_SETTLE_GATE_RETIRED);
    done(&w,60001);
}
static void h1_the_memory_is_bounded_and_forgets_oldest_first(void)
{
    world w=incumbent(); fips_settle_table *t=w.t; uint8_t b[4]; uint64_t now=16000;
    /* 64 proven restarts E1 -> ... -> E65 retire E1..E64: the ring is full. */
    for (unsigned e=2;e<=FIPS_SETTLE_RETIRED_MAX+1;++e) { h1_restart(&w,e,100+e,now); now+=20000; }
    const fips_settle_retirements *r=fips_settle_table_retirements(t);
    CHECK(entries(r,false)==FIPS_SETTLE_RETIRED_MAX && epoch_entries(r,1)==1 && epoch_entries(r,FIPS_SETTLE_RETIRED_MAX)==1);
    fips_settle_input stale=h1_msg1(FIPS_SETTLE_IN_MSG1,1,1,b); h1_refused(t,&stale,now,FIPS_SETTLE_GATE_RETIRED);
    /* One more retirement overwrites the oldest entry (E1), never refuses. */
    h1_restart(&w,FIPS_SETTLE_RETIRED_MAX+2,300,now+1); now+=20000; r=fips_settle_table_retirements(t);
    CHECK(entries(r,false)==FIPS_SETTLE_RETIRED_MAX && !epoch_entries(r,1) && epoch_entries(r,FIPS_SETTLE_RETIRED_MAX+1)==1);
    stale=h1_msg1(FIPS_SETTLE_IN_MSG1,2,2,b); h1_refused(t,&stale,now,FIPS_SETTLE_GATE_RETIRED);
    /* Forgotten, E1 is held as a candidate again: it still needs its proof. */
    stale=h1_msg1(FIPS_SETTLE_IN_MSG1,1,3,b); fips_settle_outputs out=h1_passed(t,&stale,now+1);
    CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1 && find(out,FIPS_SETTLE_OUT_ASK)->leg && !count(out,FIPS_SETTLE_OUT_REMOVE));
    done(&w,now+1);
}
static void h1_an_expired_candidate_cools_for_one_handshake_window(void)
{
    uint8_t b[4]; fips_node_addr q=peer(2);
    /* A restart candidate reaped unproven at its deadline. */
    world w=incumbent(); fips_settle_input in=h1_msg1(FIPS_SETTLE_IN_MSG1,2,40,b); candidate(&w,&in,16000);
    uint64_t at=16000+HS; CHECK(fips_settle_table_poll(w.t,fips_test_instant(at))==FIPS_OK); drain(w.t);
    CHECK(!fips_settle_leg_get(fips_settle_table_legs(w.t),w.candidate) && held_link(w.t)==w.incumbent);
    const fips_settle_retirements *r=fips_settle_table_retirements(w.t); CHECK(entries(r,true)==1 && !entries(r,false));
    h1_refused(w.t,&in,at,FIPS_SETTLE_GATE_COOLING);
    h1_refused(w.t,&in,at+HS-1,FIPS_SETTLE_GATE_COOLING);
    /* Only that ephemeral: another at the same epoch is held as a candidate. */
    fips_settle_input other=h1_msg1(FIPS_SETTLE_IN_MSG1,2,41,b); fips_settle_outputs out=h1_passed(w.t,&other,at+1);
    CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1); uint64_t second=find(out,FIPS_SETTLE_OUT_ASK)->link;
    fips_settle_input ab={.kind=FIPS_SETTLE_IN_ABANDON,.data.abandon={.link=second,.authorized=false}}; (void)go(w.t,&ab,at+1);
    /* Exactly one window: at its end the same msg1 is challenged afresh. */
    out=h1_passed(w.t,&in,at+HS); CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1 && !count(out,FIPS_SETTLE_OUT_REMOVE));
    w.candidate=find(out,FIPS_SETTLE_OUT_ASK)->link;
    /* Reaped again, it cools again from the new reap. */
    uint8_t m2[5]={2,0,0,0,9}; fips_rekey_index_lease lease={.index=2,.live=true};
    fips_settle_input hello={.kind=FIPS_SETTLE_IN_HELLO,.data.hello={.link=w.candidate,.msg2={m2,5},.lease=&lease}}; (void)go(w.t,&hello,at+HS);
    uint64_t again=at+2*HS; CHECK(fips_settle_table_poll(w.t,fips_test_instant(again))==FIPS_OK); drain(w.t);
    h1_refused(w.t,&in,again+HS-1,FIPS_SETTLE_GATE_COOLING);
    /* Only while held. */
    fips_settle_input ended={.kind=FIPS_SETTLE_IN_ENDED,.data.peer=q}; (void)go(w.t,&ended,again+1); drain(w.t);
    out=h1_passed(w.t,&in,again+2); CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1); done(&w,again+2);
    /* A StageReplace (redial-style) candidate's reap cools its ephemeral too:
     * the same msg1 at the live epoch is refused before the Rekey. */
    w=incumbent(); in=h1_msg1(FIPS_SETTLE_IN_STAGE_REPLACE,1,42,b); candidate(&w,&in,16000);
    CHECK(fips_settle_table_reap_leg(w.t,w.candidate,fips_test_instant(at))==FIPS_OK); drain(w.t);
    fips_settle_input same=h1_msg1(FIPS_SETTLE_IN_MSG1,1,42,b); h1_refused(w.t,&same,at,FIPS_SETTLE_GATE_COOLING);
    done(&w,at);
}
static void h1_a_denial_or_abandonment_starts_no_cooldown(void)
{
    uint8_t b[4];
    /* Unsendable after the answer (the shell's ACL recheck). */
    world w=incumbent(); fips_settle_input in=h1_msg1(FIPS_SETTLE_IN_MSG1,2,50,b); candidate(&w,&in,16000); denied(&w,16500);
    CHECK(!entries(fips_settle_table_retirements(w.t),true)); (void)h1_passed(w.t,&in,17000); done(&w,17000);
    /* Abandon at the ask, then an authorised retry. */
    w=incumbent(); abandoned(&w,&in,16000); CHECK(!entries(fips_settle_table_retirements(w.t),true));
    fips_settle_outputs out=h1_passed(w.t,&in,16001); CHECK(count(out,FIPS_SETTLE_OUT_ASK)==1); done(&w,16001);
    /* This node's own unanswered dial reaped at its deadline is not a candidate. */
    w=incumbent(); uint8_t m1[4]={0,0,2,1}; fips_rekey_index_lease lease={.index=12,.live=true};
    fips_settle_input dial={.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=peer(2),.to=pair(4),.msg1={m1,4},.lease=&lease}};
    (void)go(w.t,&dial,16000); CHECK(fips_settle_table_poll(w.t,fips_test_instant(16000+HS))==FIPS_OK); drain(w.t);
    CHECK(!entries(fips_settle_table_retirements(w.t),true)); done(&w,16000+HS);
}
static void h1_memory_commits_once_and_aborts_untouched(void)
{
    world w=incumbent(); fips_settle_table *t=w.t; uint8_t b[4];
    fips_settle_input in=h1_msg1(FIPS_SETTLE_IN_MSG1,2,60,b); candidate(&w,&in,16000);
    fips_settle_input proof_in={.kind=FIPS_SETTLE_IN_LEG_HEARD,.data.leg_heard={.link=w.candidate,.from=pair(3)}};
    /* Staged: the plan's arena retires E1; the live memory does not. */
    CHECK(fips_settle_table_stage(t,&proof_in,fips_test_instant(16500))==FIPS_OK);
    CHECK(find(fips_settle_table_staged_outputs(t),FIPS_SETTLE_OUT_REMOVE));
    CHECK(epoch_entries(&t->states[t->active^1u].retired,1)==1 && !entries(fips_settle_table_retirements(t),false));
    CHECK(fips_settle_table_abort(t)==FIPS_OK && !entries(fips_settle_table_retirements(t),false));
    /* Aborted: E1 is still the held epoch and its msg1 rekeys, unrefused. */
    fips_settle_input live=h1_msg1(FIPS_SETTLE_IN_MSG1,1,61,b); fips_settle_outputs out=h1_passed(t,&live,16600);
    CHECK(count(out,FIPS_SETTLE_OUT_REKEY)==1);
    /* Committed: published exactly once. */
    CHECK(fips_settle_table_stage(t,&proof_in,fips_test_instant(16700))==FIPS_OK && fips_settle_table_commit(t)==FIPS_OK);
    drain(t); const fips_settle_retirements *r=fips_settle_table_retirements(t);
    CHECK(entries(r,false)==1 && epoch_entries(r,1)==1 && !entries(r,true));
    live=h1_msg1(FIPS_SETTLE_IN_MSG1,1,62,b); h1_refused(t,&live,16800,FIPS_SETTLE_GATE_RETIRED);
    /* A failed step (here: output capacity) leaves the memory as it was. */
    fips_settle_retirements before=*fips_settle_table_retirements(t);
    size_t cap=t->states[0].storage.output_capacity; t->states[0].storage.output_capacity=t->states[1].storage.output_capacity=0;
    live=h1_msg1(FIPS_SETTLE_IN_MSG1,1,63,b);
    CHECK(fips_settle_table_step(t,&live,fips_test_instant(16900))==FIPS_ERR_RANGE);
    t->states[0].storage.output_capacity=t->states[1].storage.output_capacity=cap;
    r=fips_settle_table_retirements(t); CHECK(r->next==before.next && entries(r,false)==1 && epoch_entries(r,1)==1);
    done(&w,16900);
}
void fips_test_settle_contract(void)
{
    h1_a_new_epoch_msg1_keeps_the_incumbent_until_the_proof();
    h1_a_denied_restart_retires_only_the_candidate();
    h1_an_unproven_candidate_expires_alone();
    parity_replace_still_removes_the_incumbent_before_its_ask();
    stage_replace_keeps_the_incumbent_until_the_proof();
    a_staged_plan_aborts_with_the_live_table_outputs_and_leases_unchanged();
    h1_a_proven_restart_retires_the_old_epoch();
    h1_an_own_msg2_restart_retires_the_old_epoch();
    h1_the_memory_is_bounded_and_forgets_oldest_first();
    h1_an_expired_candidate_cools_for_one_handshake_window();
    h1_a_denial_or_abandonment_starts_no_cooldown();
    h1_memory_commits_once_and_aborts_untouched();
    puts("settle contract: H1 incumbent retention, proof-required replacement and precommit stage/abort/commit passed");
    puts("settle contract: C-local H1 memory: retired epochs, expiry cooldowns, bound/eviction, reset survival and abort atomicity passed");
}
