/* Bounded settlement explorers (nostrc-f12v2.8). Upstream retired its own
 * explorers at 983ef66f; these are C-local qualification, not ports.
 *
 * gates: every history up to a depth over the event constructors of upstream
 *   tests/gates.rs `the_gates_agree_with_the_model_on_every_gate_history`
 *   (repl, restart msg1, resend, frames, waits, own-msg2 and rekey restarts),
 *   from three roots, plus seeded long walks. The production gates run beside
 *   the independent model judge by upstream's `Beside` rule: every refusal and
 *   the dampener's stamp must agree. A refusal the model has no name for
 *   (replay/silent/redial memory, loops, bar) prunes the history, as upstream
 *   states no gate history reaches one.
 * table: every sequence up to a depth over a shell-driven alphabet of
 *   production table inputs for two identities either side of this node,
 *   plus seeded long walks with a redial cycle letter that reaches the bar.
 *   The shell answers every Ask with a Hello and reports every answer Sent;
 *   a Rekey it classifies as a replacement, a redial or the rekey machine's.
 *   After every step: transactional
 *   failure, input-lease moves, lease conservation, owner kinds, held/link
 *   coherence, legs on live links, a barred identity never held, a refused
 *   identity's msg1/msg2/connect refused as Barred, and determinism (every
 *   prefix replays to the same output digest). Close returns every lease.
 * Both report coverage counts and fail if a named outcome was never reached. */
#include "fakes/settle_table.h"
#include "fakes/settle_beside.h"
#include "fakes/host.h"
#include "fakes/settle_faults.h"
#include <fips/proto/link.h>
#include <fips/proto/settle/output.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"settle:%d: %s\n",__LINE__,#x); fail_trace(); abort(); } } while (0)
#define MAX_DEPTH 64
static unsigned trace[MAX_DEPTH*4], trace_len; static const char *trace_what="";
static void fail_trace(void)
{
    fprintf(stderr,"explore %s history:",trace_what);
    for (unsigned i=0;i<trace_len;++i) fprintf(stderr," %u",trace[i]);
    fputc('\n',stderr);
}
static uint64_t rng_state; static bool verbose;
static uint32_t rng(void)
{ rng_state^=rng_state<<13; rng_state^=rng_state>>7; rng_state^=rng_state<<17; return (uint32_t)(rng_state>>11); }

/* ---- gates beside the model ---- */
enum { G_REPL, G_RESTART, G_RESEND, G_FRAME_LEG, G_FRAME_HELD, G_WAIT_1, G_WAIT_999, G_WAIT_14S, G_OWN_RESTART, G_REKEY_RESTART, G_LETTERS };
typedef struct gm {
    fips_settle_model_judge j;
    fips_test_settle_beside b;
    uint32_t hs, epoch, link, last_hs;
    uint16_t port;
    bool has_last1;
    fips_settle_model_event last1;
} gm;
static struct { uint64_t histories, events, pruned, bounded, asked, accepted, refused[6], stamps; } gs;
static fips_settle_model_addr at(uint16_t port) { return (fips_settle_model_addr){1,port}; }
static fips_settle_model_event msg1(uint32_t hs, uint32_t bytes, uint32_t epoch, uint32_t link, uint16_t from)
{ return (fips_settle_model_event){.kind=FIPS_MODEL_MSG1,.hs=hs,.bytes=bytes,.epoch=epoch,.link=link,.from=at(from),.binding=FIPS_MODEL_CONNECTIONLESS,.sent=true}; }
static fips_settle_model_event wait_ms(uint64_t ms) { return (fips_settle_model_event){.kind=FIPS_MODEL_ADVANCE,.ms=ms}; }
static void gm_init(gm *s)
{
    memset(s,0,sizeof(*s)); fips_settle_model_init(&s->j,1,2,fips_settle_model_params_default());
    fips_test_settle_beside_init(&s->b); s->hs=11; s->epoch=1; s->link=2; s->port=8;
}
static void gm_copy(gm *to, const gm *from) { *to=*from; fips_test_settle_beside_copy(&to->b,&from->b); }
/* 0: ran, 1: pruned (outside the model's vocabulary or its arena bound). */
static int gm_event(gm *s, fips_settle_model_event e)
{
    bool had=s->j.has_stamp; uint64_t before=s->j.stamp; fips_settle_model_step step;
    fips_status st=fips_settle_model_step_event(&s->j,e,&step);
    if (st==FIPS_ERR_RANGE) { ++gs.bounded; return 1; }
    CHECK(st==FIPS_OK); ++gs.events;
    if (e.kind==FIPS_MODEL_MSG1) { s->has_last1=true; s->last1=e; }
    if (e.kind==FIPS_MODEL_MSG1 || e.kind==FIPS_MODEL_DIAL || e.kind==FIPS_MODEL_REKEY_START) s->last_hs=e.hs;
    bool stamped=s->j.has_stamp!=had || (had && s->j.stamp!=before);
    const fips_settle_memory *m0=fips_settle_gate_get(&s->b.gates,&(fips_node_addr){{2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2}});
    bool stamp0=m0 && m0->has_stamp; uint64_t at0=stamp0 ? m0->stamp.opaque[0] : 0;
    const char *why=fips_test_settle_beside_step(&s->b,&s->j,e,&step,stamped);
    if (why==fips_test_settle_beside_outside) { ++gs.pruned; return 1; }
    if (why) {
        fprintf(stderr,"settle:%d: gate/model disagreement: %s (event kind %d hs %u epoch %u at %llu; model class %d/%d refused %d/%d change %d/%d rule %d/%d)\n",
            __LINE__,why,(int)e.kind,e.hs,e.epoch,(unsigned long long)s->j.now,step.has_class,(int)step.class_,step.has_refused,(int)step.refused,
            step.has_change,(int)step.change,step.has_rule,(int)step.rule);
        fail_trace(); abort();
    }
    if (step.has_refused) { CHECK((unsigned)step.refused<6); ++gs.refused[step.refused]; }
    const fips_settle_memory *m1=fips_settle_gate_get(&s->b.gates,&(fips_node_addr){{2,2,2,2,2,2,2,2,2,2,2,2,2,2,2,2}});
    if (m1 && m1->has_stamp && (!stamp0 || m1->stamp.opaque[0]!=at0)) ++gs.stamps;
    bool question=(e.kind==FIPS_MODEL_MSG1 && step.has_class && (step.class_==FIPS_MODEL_CLASS_NOT_HELD || step.class_==FIPS_MODEL_CLASS_RESTART || step.class_==FIPS_MODEL_CLASS_REPLACEMENT))
        || (e.kind==FIPS_MODEL_MSG2 && step.has_change && step.change==FIPS_MODEL_TRANSITION_REPLACE)
        || (e.kind==FIPS_MODEL_REKEY_CUTOVER && step.has_change && step.change==FIPS_MODEL_TRANSITION_RESTARTED);
    if (question) { ++gs.asked; if (!step.has_refused) ++gs.accepted; }
    return 0;
}
/* 0: ran, 1: pruned, 2: not applicable here (an equivalent letter covers it). */
static int gm_letter(gm *s, unsigned letter)
{
    uint32_t h;
    switch (letter) {
    case G_REPL: h=s->hs++; return gm_event(s,msg1(h,h*10,s->epoch,h,9));
    case G_RESTART: h=s->hs++; ++s->epoch; { int r=gm_event(s,msg1(h,h*10,s->epoch,s->link++,s->port)); s->port=s->port>2 ? (uint16_t)(s->port-1) : 8; return r; }
    case G_RESEND: if (!s->has_last1) return 2; return gm_event(s,s->last1);
    /* Frames come only under a session: the held peering's, or the pending
     * redial leg's, whose first frame proves it. A frame under a handshake
     * with no session never reaches the core as Heard. */
    case G_FRAME_LEG:
        if (!s->j.has_redial || (s->j.has_peering && s->j.redial.leg.hs==s->j.peering.hs)) return 2;
        return gm_event(s,fips_settle_model_frame(s->j.redial.leg.hs,at(9)));
    case G_FRAME_HELD:
        if (!s->j.has_peering) return 2;
        return gm_event(s,fips_settle_model_frame(s->j.peering.hs,at(9)));
    case G_WAIT_1: return gm_event(s,wait_ms(1));
    case G_WAIT_999: return gm_event(s,wait_ms(999));
    case G_WAIT_14S: return gm_event(s,wait_ms(14000));
    case G_OWN_RESTART: {
        h=s->hs++; ++s->epoch; uint32_t l=s->link++; uint16_t p=s->port; s->port=s->port>2 ? (uint16_t)(s->port-1) : 8;
        fips_settle_model_event d={.kind=FIPS_MODEL_DIAL,.hs=h,.link=l,.to=at(p),.binding=FIPS_MODEL_CONNECTIONLESS};
        if (gm_event(s,d)) return 1;
        return gm_event(s,(fips_settle_model_event){.kind=FIPS_MODEL_MSG2,.hs=h,.epoch=s->epoch,.from=at(p)});
    }
    case G_REKEY_RESTART: {
        if (!s->j.has_peering) return 2;
        h=s->hs++; ++s->epoch;
        if (gm_event(s,(fips_settle_model_event){.kind=FIPS_MODEL_REKEY_START,.hs=h})) return 1;
        if (gm_event(s,(fips_settle_model_event){.kind=FIPS_MODEL_REKEY_MSG2,.hs=h,.epoch=s->epoch})) return 1;
        return gm_event(s,(fips_settle_model_event){.kind=FIPS_MODEL_REKEY_CUTOVER});
    }
    }
    CHECK(false); return 1;
}
static void gm_root(gm *s, unsigned root)
{
    gm_init(s); trace_len=0;
    if (root==0) { CHECK(!gm_event(s,msg1(10,100,1,1,9))); }
    else if (root==1) {
        CHECK(!gm_event(s,(fips_settle_model_event){.kind=FIPS_MODEL_DIAL,.hs=1,.link=1,.to=at(9),.binding=FIPS_MODEL_CONNECTIONLESS}));
        CHECK(!gm_event(s,wait_ms(2000)));
        CHECK(!gm_event(s,(fips_settle_model_event){.kind=FIPS_MODEL_MSG2,.hs=1,.epoch=1,.from=at(9)}));
    }
}
static void gm_dfs(gm *states, unsigned depth, unsigned limit)
{
    ++gs.histories; if (depth==limit) return;
    for (unsigned l=0;l<G_LETTERS;++l) {
        gm_copy(&states[depth+1],&states[depth]); trace[trace_len++]=l;
        int r=gm_letter(&states[depth+1],l);
        if (r==0) gm_dfs(states,depth+1,limit);
        --trace_len;
    }
}
static void explore_gates(unsigned depth, unsigned walks, unsigned length)
{
    trace_what="gates"; gm *states=fips_test_settle_array(MAX_DEPTH+1,sizeof(*states));
    for (unsigned root=0;root<3;++root) { gm_root(&states[0],root); gm_dfs(states,0,depth); }
    uint64_t exhaustive=gs.histories;
    for (unsigned w=0;w<walks;++w) {
        rng_state=0x9e3779b97f4a7c15ull^(uint64_t)(w+1)*0xbf58476d1ce4e5b9ull; gm_root(&states[0],w%3);
        for (unsigned i=0;i<length && i<MAX_DEPTH;++i) {
            unsigned l=rng()%G_LETTERS; trace[trace_len++]=l; int r=gm_letter(&states[0],l);
            if (r==1) break;
            if (r==2) --trace_len;
        }
        ++gs.histories;
    }
    free(states);
    printf("settle explore gates: %llu exhaustive histories (depth %u, 3 roots) + %u seeded walks of %u; %llu model events,"
        " %llu gate questions (%llu accepted; refused unheard %llu, heard %llu, dampened %llu), %llu stamps;"
        " %llu pruned outside the model's vocabulary, %llu at its arena bound; 0 disagreements\n",
        (unsigned long long)exhaustive,depth,walks,length,(unsigned long long)gs.events,(unsigned long long)gs.asked,(unsigned long long)gs.accepted,
        (unsigned long long)gs.refused[0],(unsigned long long)gs.refused[1],(unsigned long long)gs.refused[2],(unsigned long long)gs.stamps,
        (unsigned long long)gs.pruned,(unsigned long long)gs.bounded);
    CHECK(gs.accepted && gs.refused[FIPS_MODEL_GATE_UNHEARD] && gs.refused[FIPS_MODEL_GATE_HEARD] && gs.refused[FIPS_MODEL_GATE_DAMPENED] && gs.stamps);
}

/* ---- the production table driven by a shell ---- */
enum { T_HELLO_A, T_HELLO_NEW_PAIR_A, T_RESTART_A, T_RESEND_A, T_HEARD_A, T_LEG_SPLIT_A, T_LEG_WORKING_A,
       T_DIAL_A, T_MSG2_A, T_CONNECTING_A, T_WAIT_1S, T_WAIT_20S, T_UNBAR_A, T_ADOPTED_A, T_DEAD_A,
       T_HELLO_B, T_HEARD_B, T_DIAL_B, T_MSG2_B, T_LETTERS, T_REDIAL_CYCLE_A=T_LETTERS, T_WALK_LETTERS };
#define CAPACITY 8
typedef struct ident { uint32_t epoch; uint8_t pair; bool has_last; uint8_t last_pair; uint32_t last_hs; uint64_t leg, dial; bool has_leg, has_dial; } ident;
typedef struct world {
    fips_test_settle_table *f; fips_settle_table *t;
    uint32_t next_lease, hs; size_t returned; uint64_t now, digest;
    bool rekeyed, rekey_on_link, rekey_heard; /* the last Rekey output, for the shell */
    ident who[2];
} world;
static struct { uint64_t sequences, steps, failed, classified, outputs[FIPS_SETTLE_OUT_TURNED+1], refusals[FIPS_SETTLE_GATE_COOLING+1], bars, closes; } ts;
static fips_node_addr ident_addr(unsigned w) { fips_node_addr p; memset(p.bytes,w ? 9 : 1,16); return p; }
static fips_settle_pair tpair(uint8_t n) { fips_settle_pair p={.transport={1u+(n>=40u)}}; CHECK(fips_transport_addr_new(&n,1,&p.addr)==FIPS_OK); return p; }
static void world_init(world *w)
{
    memset(w,0,sizeof(*w)); fips_settle_params p=fips_settle_params_default(); fips_node_addr me; memset(me.bytes,5,16);
    w->f=fips_test_settle_table_create(me,&p,CAPACITY,4,64,64); w->t=&w->f->table; w->next_lease=1; w->hs=1; w->digest=1469598103934665603ull;
    for (unsigned i=0;i<2;++i) { w->who[i].epoch=1; w->who[i].pair=(uint8_t)(10+20*i); }
}
static bool barred(const world *w, unsigned i)
{ fips_settle_barring b; fips_node_addr a=ident_addr(i); return fips_settle_gate_barred(fips_settle_table_gates(w->t),&a,fips_test_instant(w->now),&b); }
static void mix(world *w, uint64_t v) { w->digest=(w->digest^v)*1099511628211ull; }
static void invariants(world *w)
{
    const fips_settle_table_state *s=&w->t->states[w->t->active]; size_t own=0;
    const fips_settle_legs *legs=fips_settle_table_legs(w->t); const fips_settle_links *links=fips_settle_table_links(w->t);
    for (size_t i=0;i<legs->capacity;++i) if (legs->slots[i].active) {
        CHECK(legs->slots[i].lease.live); ++own;
        const fips_settle_link *r=fips_settle_link_get(links,legs->slots[i].link); CHECK(r && r->active);
    }
    CHECK(own+w->returned==w->next_lease-1);
    for (size_t i=0;i<s->storage.capacity;++i) {
        const fips_settle_held *h=&s->storage.held[i]; if (!h->active) continue;
        const fips_settle_link *r=fips_settle_link_get(links,h->link);
        CHECK(r && r->holder.peer && !memcmp(r->holder.identity.bytes,h->peer.bytes,16));
        for (size_t k=i+1;k<s->storage.capacity;++k) if (s->storage.held[k].active) CHECK(s->storage.held[k].link!=h->link && memcmp(s->storage.held[k].peer.bytes,h->peer.bytes,16));
    }
    for (unsigned i=0;i<2;++i) if (barred(w,i)) { fips_node_addr a=ident_addr(i); CHECK(!fips_settle_table_held(w->t,&a)); }
}
static fips_status table_do(world *w, fips_settle_input *in, bool poll, bool close);
/* After a successful step: drain owners, record coverage and the digest,
 * then answer each Ask as a shell would. */
static void settle_outputs(world *w, int barred_peer)
{
    fips_settle_outputs out=fips_settle_table_outputs(w->t); uint64_t asks[16], sent[16]; size_t nasks=0, nsent=0;
    for (size_t i=0;i<out.count;++i) {
        fips_settle_output *o=&out.items[i];
        if (verbose) fprintf(stderr,"  out kind %d link %llu peer %d refusal %d transition %d why %d\n",(int)o->kind,(unsigned long long)o->link,o->has_peer ? o->peer.bytes[0] : -1,(int)o->refusal,(int)o->transition,(int)o->why);
        CHECK((unsigned)o->kind<=FIPS_SETTLE_OUT_TURNED); ++ts.outputs[o->kind];
        mix(w,o->kind); mix(w,o->link); mix(w,o->has_peer ? o->peer.bytes[0] : 0); mix(w,o->refusal); mix(w,o->transition);
        if (o->lease.live) {
            CHECK(o->kind==FIPS_SETTLE_OUT_INSTALL || o->kind==FIPS_SETTLE_OUT_FREE);
            uint32_t index; CHECK(fips_rekey_index_lease_release(&o->lease,&index)); ++w->returned;
        }
        if (o->kind==FIPS_SETTLE_OUT_REJECT) { CHECK((unsigned)o->refusal<=FIPS_SETTLE_GATE_COOLING); ++ts.refusals[o->refusal]; }
        if (o->kind==FIPS_SETTLE_OUT_REJECT && (o->refusal==FIPS_SETTLE_GATE_LOOPED_SPLIT || o->refusal==FIPS_SETTLE_GATE_LOOPED_ALTERNATING)) {
            ++ts.bars; CHECK(o->has_peer); unsigned who=o->peer.bytes[0]==9; CHECK(barred(w,who));
        }
        if (barred_peer>=0 && o->has_peer && !memcmp(o->peer.bytes,ident_addr((unsigned)barred_peer).bytes,16))
            CHECK(o->kind!=FIPS_SETTLE_OUT_INSTALL && o->kind!=FIPS_SETTLE_OUT_SWAPPED);
        if (o->kind==FIPS_SETTLE_OUT_ASK && nasks<16) asks[nasks++]=o->link;
        if (o->kind==FIPS_SETTLE_OUT_ANSWER && nsent<16) sent[nsent++]=o->link;
        if (o->kind==FIPS_SETTLE_OUT_REKEY) { w->rekeyed=true; w->rekey_on_link=o->on_link; w->rekey_heard=o->heard; }
    }
    /* The shell sends each answer and says so. */
    for (size_t i=0;i<nsent;++i) { fips_settle_input in={.kind=FIPS_SETTLE_IN_SENT,.data.link=sent[i]}; (void)table_do(w,&in,false,false); }
    for (size_t i=0;i<nasks;++i) {
        uint8_t msg2[5]={2,0,0,0,(uint8_t)asks[i]}; fips_rekey_index_lease lease={.index=w->next_lease++,.live=true};
        fips_settle_input hello={.kind=FIPS_SETTLE_IN_HELLO,.data.hello={.link=asks[i],.msg2={msg2,5},.lease=&lease}};
        if (table_do(w,&hello,false,false)!=FIPS_OK) continue;
        const fips_settle_leg *leg=fips_settle_leg_get(fips_settle_table_legs(w->t),asks[i]); if (!leg) continue;
        for (unsigned k=0;k<2;++k) if (leg->has_peer && !memcmp(leg->peer.bytes,ident_addr(k).bytes,16)) { w->who[k].leg=asks[i]; w->who[k].has_leg=true; }
    }
}
static fips_status table_do(world *w, fips_settle_input *in, bool poll, bool close)
{
    fips_settle_table *t=w->t; unsigned active=t->active; fips_settle_outputs previous=fips_settle_table_outputs(t);
    fips_rekey_index_lease *lease=NULL;
    if (in && (in->kind==FIPS_SETTLE_IN_DIAL || in->kind==FIPS_SETTLE_IN_PUNCHED)) lease=in->data.dial.lease;
    if (in && in->kind==FIPS_SETTLE_IN_HELLO) lease=in->data.hello.lease;
    int barred_peer=-1;
    for (unsigned i=0;i<2;++i) if (barred(w,i)) barred_peer=(int)i;
    fips_status st=poll ? fips_settle_table_poll(t,fips_test_instant(w->now)) : close ? fips_settle_table_close(t,fips_test_instant(w->now))
        : fips_settle_table_step(t,in,fips_test_instant(w->now));
    ++ts.steps; mix(w,(uint64_t)st);
    if (verbose) fprintf(stderr," step %s kind %d -> %d\n",poll ? "poll" : close ? "close" : "input",in ? (int)in->kind : -1,(int)st);
    if (st!=FIPS_OK) {
        ++ts.failed;
        CHECK(t->active==active && fips_settle_table_outputs(t).items==previous.items && fips_settle_table_outputs(t).count==previous.count);
        if (lease) { CHECK(lease->live); uint32_t index; CHECK(fips_rekey_index_lease_release(lease,&index)); ++w->returned; }
        return st;
    }
    if (lease) CHECK(!lease->live);
    if (in && barred_peer>=0) {
        /* A barred identity's msg1, connect and msg2 are refused as Barred. */
        const fips_node_addr *p=in->kind==FIPS_SETTLE_IN_MSG1 ? &in->data.msg1.read.peer : in->kind==FIPS_SETTLE_IN_CONNECTING ? &in->data.connecting.peer : NULL;
        if (p && !memcmp(p->bytes,ident_addr((unsigned)barred_peer).bytes,16)) {
            fips_settle_outputs out=fips_settle_table_outputs(t); bool refused=false;
            for (size_t i=0;i<out.count;++i) refused|=out.items[i].kind==FIPS_SETTLE_OUT_REJECT && out.items[i].refusal==FIPS_SETTLE_GATE_BARRED;
            CHECK(refused);
        }
    }
    if (in && in->kind==FIPS_SETTLE_IN_DIAL) {
        fips_settle_outputs out=fips_settle_table_outputs(t);
        for (size_t i=0;i<out.count;++i) if (out.items[i].kind==FIPS_SETTLE_OUT_OPENED)
            for (unsigned k=0;k<2;++k) if (!memcmp(in->data.dial.peer.bytes,ident_addr(k).bytes,16)) { w->who[k].dial=out.items[i].link; w->who[k].has_dial=true; }
    }
    settle_outputs(w,barred_peer); invariants(w); return FIPS_OK;
}
static void msg1_from(world *w, unsigned k, uint8_t pair, bool resend)
{
    ident *id=&w->who[k]; uint32_t hs=resend && id->has_last ? id->last_hs : w->hs++;
    if (resend && id->has_last) pair=id->last_pair;
    uint8_t bytes[4]={(uint8_t)(hs>>24),(uint8_t)(hs>>16),(uint8_t)(hs>>8),(uint8_t)hs};
    fips_settle_input in={.kind=FIPS_SETTLE_IN_MSG1,.data.msg1={.read={.peer=ident_addr(k),.from=tpair(pair),.bytes={bytes,4}},.reachable=true}};
    memset(in.data.msg1.read.ephemeral,0,32); memcpy(in.data.msg1.read.ephemeral,bytes,4); in.data.msg1.read.ephemeral[31]=(uint8_t)(k+1);
    memset(in.data.msg1.read.epoch,(int)id->epoch,8);
    id->has_last=true; id->last_hs=hs; id->last_pair=pair; w->rekeyed=false;
    if (table_do(w,&in,false,false)!=FIPS_OK || !w->rekeyed) return;
    /* A held peer's msg1 at its epoch goes back to the shell's classifier:
     * an unheard peering's is a replacement, a heard one's off the link a
     * redial, and the rest the rekey machine's. */
    fips_settle_input again={.kind=!w->rekey_heard ? FIPS_SETTLE_IN_REPLACE : !w->rekey_on_link ? FIPS_SETTLE_IN_REDIAL : FIPS_SETTLE_IN_STATE};
    if (again.kind==FIPS_SETTLE_IN_STATE) return;
    again.data.read=in.data.msg1.read; ++ts.classified; (void)table_do(w,&again,false,false);
}
static void leg_heard(world *w, unsigned k, bool split)
{
    ident *id=&w->who[k]; if (!id->has_leg) return;
    fips_settle_input in={.kind=FIPS_SETTLE_IN_LEG_HEARD,.data.leg_heard={.link=id->leg,.from=tpair(id->last_pair)}};
    if (split) in.data.leg_heard.seen=(fips_settle_seen){.unreadable=20,.has_lastbad=true,.lastbad={19,0}};
    else in.data.leg_heard.seen=(fips_settle_seen){.readable=10};
    (void)table_do(w,&in,false,false);
}
/* The next of 10..13 on transport 1 and 50..53 on transport 2, alternating
 * transports: a msg1 from another transport is off the held link. */
static uint8_t next_pair(uint8_t p) { return p<40 ? (uint8_t)(p+40) : (uint8_t)(p==53 ? 10 : p-39); }
static void advance(world *w, uint64_t ms) { w->now+=ms; (void)table_do(w,NULL,true,false); }
static void peer_input(world *w, fips_settle_input_kind kind, unsigned k)
{ fips_settle_input in={.kind=kind}; in.data.peer=ident_addr(k); (void)table_do(w,&in,false,false); }
/* This node's dial to identity k, and the msg2 that completes the last one:
 * against 1 this node is the larger, against 9 the smaller. */
static void dial(world *w, unsigned k)
{
    uint32_t hs=w->hs++; uint8_t bytes[4]={(uint8_t)(hs>>24),(uint8_t)(hs>>16),(uint8_t)(hs>>8),(uint8_t)hs};
    fips_rekey_index_lease lease={.index=w->next_lease++,.live=true};
    fips_settle_input in={.kind=FIPS_SETTLE_IN_DIAL,.data.dial={.peer=ident_addr(k),.to=tpair(w->who[k].pair),.msg1={bytes,4},.lease=&lease}};
    (void)table_do(w,&in,false,false);
}
static void msg2(world *w, unsigned k)
{
    ident *id=&w->who[k]; if (!id->has_dial) return;
    fips_settle_input in={.kind=FIPS_SETTLE_IN_MSG2,.data.msg2={.link=id->dial,.from=tpair(id->pair)}}; memset(in.data.msg2.epoch,(int)id->epoch,8);
    (void)table_do(w,&in,false,false);
}
static void t_letter(world *w, unsigned l)
{
    ident *a=&w->who[0];
    switch (l) {
    case T_HELLO_A: msg1_from(w,0,a->pair,false); break;
    case T_HELLO_NEW_PAIR_A: a->pair=next_pair(a->pair); msg1_from(w,0,a->pair,false); break;
    case T_RESTART_A: ++a->epoch; a->pair=next_pair(a->pair); msg1_from(w,0,a->pair,false); break;
    case T_RESEND_A: msg1_from(w,0,a->pair,true); break;
    case T_HEARD_A: {
        fips_node_addr p=ident_addr(0); const fips_settle_held *h=fips_settle_table_held(w->t,&p);
        fips_settle_input in={.kind=FIPS_SETTLE_IN_HEARD,.data.heard={.peer=p,.from=h ? h->current : tpair(a->pair),.kind=FIPS_LINK_Heartbeat}};
        (void)table_do(w,&in,false,false); break;
    }
    case T_LEG_SPLIT_A: leg_heard(w,0,true); break;
    case T_LEG_WORKING_A: leg_heard(w,0,false); break;
    case T_DIAL_A: dial(w,0); break;
    case T_MSG2_A: msg2(w,0); break;
    case T_CONNECTING_A: {
        fips_settle_input in={.kind=FIPS_SETTLE_IN_CONNECTING,.data.connecting={.peer=ident_addr(0),.to=tpair(a->pair)}};
        (void)table_do(w,&in,false,false); break;
    }
    case T_WAIT_1S: advance(w,1000); break;
    case T_WAIT_20S: advance(w,20000); break;
    case T_UNBAR_A: peer_input(w,FIPS_SETTLE_IN_UNBAR,0); break;
    case T_ADOPTED_A: peer_input(w,FIPS_SETTLE_IN_ADOPTED,0); break;
    case T_DEAD_A: peer_input(w,FIPS_SETTLE_IN_DEAD,0); break;
    case T_HELLO_B: msg1_from(w,1,w->who[1].pair,false); break;
    case T_DIAL_B: dial(w,1); break;
    case T_MSG2_B: msg2(w,1); break;
    case T_HEARD_B: {
        fips_node_addr p=ident_addr(1); const fips_settle_held *h=fips_settle_table_held(w->t,&p);
        fips_settle_input in={.kind=FIPS_SETTLE_IN_HEARD,.data.heard={.peer=p,.from=h ? h->current : tpair(w->who[1].pair),.kind=FIPS_LINK_Heartbeat}};
        (void)table_do(w,&in,false,false); break;
    }
    case T_REDIAL_CYCLE_A:
        /* The peer's link frame, a redial of the heard peering from the other
         * transport, its proof with split evidence, then the time a real loop
         * takes: the bar's road. */
        t_letter(w,T_HEARD_A); a->pair=next_pair(a->pair); msg1_from(w,0,a->pair,false);
        leg_heard(w,0,true); advance(w,20000); break;
    default: CHECK(false);
    }
}
static void world_close(world *w)
{
    CHECK(table_do(w,NULL,false,true)==FIPS_OK); ++ts.closes;
    fips_node_addr a=ident_addr(0), b=ident_addr(1); CHECK(!fips_settle_table_held(w->t,&a) && !fips_settle_table_held(w->t,&b));
    CHECK(w->returned==w->next_lease-1);
    fips_test_settle_table_destroy(w->f,fips_test_instant(w->now));
}
/* Replays `seq` from a fresh table, checking every prefix's digest against
 * the one recorded when it was first reached. */
static uint64_t digests[MAX_DEPTH+1];
enum { RECORD_LAST, RECORD_ALL };
static void t_replay(const unsigned *seq, unsigned n, int record)
{
    world w; world_init(&w);
    for (unsigned i=0;i<n;++i) {
        trace_len=i+1; t_letter(&w,seq[i]);
        if (record==RECORD_ALL || i+1==n) digests[i+1]=w.digest; else CHECK(digests[i+1]==w.digest);
    }
    world_close(&w); ++ts.sequences;
}
static void t_dfs(unsigned *seq, unsigned depth, unsigned limit)
{
    if (depth==limit) return;
    for (unsigned l=0;l<T_LETTERS;++l) { seq[depth]=l; memcpy(trace,seq,(depth+1)*sizeof(*seq)); t_replay(seq,depth+1,RECORD_LAST); t_dfs(seq,depth+1,limit); }
}
static void explore_table(unsigned depth, unsigned walks, unsigned length)
{
    trace_what="table"; unsigned seq[MAX_DEPTH]; digests[0]=0;
    t_dfs(seq,0,depth); uint64_t exhaustive=ts.sequences;
    for (unsigned k=0;k<walks;++k) {
        rng_state=0xd1b54a32d192ed03ull^(uint64_t)(k+1)*0x94d049bb133111ebull; unsigned n=length<MAX_DEPTH ? length : MAX_DEPTH;
        for (unsigned i=0;i<n;++i) seq[i]=rng()%3==0 ? T_REDIAL_CYCLE_A : rng()%T_LETTERS;
        memcpy(trace,seq,n*sizeof(*seq)); t_replay(seq,n,RECORD_ALL); world w; world_init(&w);
        for (unsigned i=0;i<n;++i) { trace_len=i+1; t_letter(&w,seq[i]); CHECK(w.digest==digests[i+1]); } world_close(&w); /* the walk replays to the same digest */
    }
    printf("settle explore table: %llu exhaustive sequences (depth %u, %u letters) + %u seeded walks of %u, each replayed twice;"
        " %llu table steps (%llu transactional failures), %llu closes; outputs:",
        (unsigned long long)exhaustive,depth,(unsigned)T_LETTERS,walks,length,(unsigned long long)ts.steps,(unsigned long long)ts.failed,(unsigned long long)ts.closes);
    static const char *const names[]={"opened","ask","answer","resend","rekey","install","reset","remove","retire","release","close","free","swapped","retry","reject","turned"};
    for (unsigned i=0;i<=FIPS_SETTLE_OUT_TURNED;++i) printf(" %s %llu",names[i],(unsigned long long)ts.outputs[i]);
    printf("; bars %llu, barred refusals %llu, H1 retired/cooling refusals %llu/%llu; 0 invariant failures\n",(unsigned long long)ts.bars,(unsigned long long)ts.refusals[FIPS_SETTLE_GATE_BARRED],
        (unsigned long long)ts.refusals[FIPS_SETTLE_GATE_RETIRED],(unsigned long long)ts.refusals[FIPS_SETTLE_GATE_COOLING]);
    CHECK(ts.outputs[FIPS_SETTLE_OUT_ASK] && ts.outputs[FIPS_SETTLE_OUT_INSTALL] && ts.outputs[FIPS_SETTLE_OUT_SWAPPED] && ts.outputs[FIPS_SETTLE_OUT_REJECT]);
    CHECK(ts.bars && ts.refusals[FIPS_SETTLE_GATE_BARRED]);
}
int main(int argc, char **argv)
{
    unsigned gdepth=5, gwalks=2000, glen=48, tdepth=3, twalks=400, tlen=40;
    if (argc==2 && !strcmp(argv[1],"--deep")) { gdepth=6; gwalks=20000; tdepth=4; twalks=4000; argc=1; }
    else if (argc==3 && !strcmp(argv[1],"--replay")) {
        /* Print one table sequence's outputs, letter by letter. */
        verbose=true; world w; world_init(&w);
        for (char *tok=strtok(argv[2],","); tok; tok=strtok(NULL,",")) { fprintf(stderr,"letter %s at %llu\n",tok,(unsigned long long)w.now); t_letter(&w,(unsigned)atoi(tok)); }
        world_close(&w); return 0;
    }
    /* --fault NAME runs both explorers under one mutation, as the other runners. */
    const char *fixture; fips_settle_faults *faults=fips_test_settle_fault_args(argc,argv,&fixture);
    if (fixture) { fprintf(stderr,"usage: %s [--deep | --replay L,L,... | --fault NAME | --list-faults]\n",argv[0]); return 2; }
    explore_gates(gdepth,gwalks,glen); explore_table(tdepth,twalks,tlen);
    if (faults) fips_test_settle_fault_done(faults);
    return 0;
}
