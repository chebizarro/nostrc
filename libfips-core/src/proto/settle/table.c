#include <fips/proto/settle/table.h>
#include <fips/proto/settle/faults.h>
#include <fips/proto/link.h>
#include <string.h>
#define TRY(call) do { fips_status status_=(call); if (status_!=FIPS_OK) return status_; } while (0)
typedef struct context { fips_settle_table *table; fips_settle_table_state *s; fips_instant now; } context;
static bool eq(const fips_node_addr *a,const fips_node_addr *b) { return !memcmp(a->bytes,b->bytes,16); }
static bool pair_eq(const fips_settle_pair *a,const fips_settle_pair *b) { return fips_settle_pair_equal(a,b); }
static fips_settle_table_state *current(const fips_settle_table *t) { return (fips_settle_table_state *)&t->states[t->active]; }
static fips_settle_held *held(fips_settle_table_state *s,const fips_node_addr *peer)
{
    for (size_t i=0;i<s->storage.capacity;++i) if (s->storage.held[i].active && eq(&s->storage.held[i].peer,peer)) return &s->storage.held[i];
    return NULL;
}
static fips_settle_held *hold_slot(fips_settle_table_state *s,fips_node_addr peer)
{
    fips_settle_held *h=held(s,&peer); if (h) return h;
    for (size_t i=0;i<s->storage.capacity;++i) if (!s->storage.held[i].active) return &s->storage.held[i];
    return NULL;
}
static fips_settle_meta *meta(fips_settle_table_state *s,uint64_t link)
{
    for (size_t i=0;i<s->storage.capacity;++i) if (s->storage.meta[i].active && s->storage.meta[i].link==link) return &s->storage.meta[i];
    return NULL;
}
static fips_settle_meta *redial(fips_settle_table_state *s,const fips_node_addr *peer)
{
    for (size_t i=0;i<s->storage.capacity;++i) if (s->storage.meta[i].active && s->storage.meta[i].pending_redial && eq(&s->storage.meta[i].peer,peer)) return &s->storage.meta[i];
    return NULL;
}
static void clear_meta(fips_settle_table_state *s,uint64_t link)
{ fips_settle_meta *m=meta(s,link); if (m) memset(m,0,sizeof(*m)); }
/* A leg's metadata without its msg1 copy, as a step reads it back after
 * clearing or rewriting the slot. Steps run on the node dispatcher's bounded
 * fiber stack and inline into run(), so none copies a whole fips_settle_meta
 * or fips_settle_leg (FIPS_SETTLE_MESSAGE_CAPACITY bytes each) onto it
 * (nostrc-4pg4o). */
typedef struct meta_head {
    bool active, asked, answered, connecting, redial, pending_redial;
    bool replaces, sent, has_cap, has_held, restart, staged_replace;
    fips_node_addr peer; uint64_t link, held; uint32_t cap;
    uint8_t ephemeral[32], epoch[8]; fips_instant armed;
} meta_head;
static meta_head head(const fips_settle_meta *m)
{
    meta_head a={.active=m->active,.asked=m->asked,.answered=m->answered,.connecting=m->connecting,.redial=m->redial,
        .pending_redial=m->pending_redial,.replaces=m->replaces,.sent=m->sent,.has_cap=m->has_cap,.has_held=m->has_held,
        .restart=m->restart,.staged_replace=m->staged_replace,.peer=m->peer,.link=m->link,.held=m->held,.cap=m->cap,.armed=m->armed};
    memcpy(a.ephemeral,m->ephemeral,32); memcpy(a.epoch,m->epoch,8); return a;
}
/* A missing redial-erase mutation retains the coalesced metadata slot until
 * reuse; production always erases it with its leg/answer. */
static void retain_redial(fips_settle_meta *slot,const meta_head *old)
{ *slot=(fips_settle_meta){.active=true,.link=old->link,.peer=old->peer,.pending_redial=true,.armed=old->armed}; }
static fips_settle_output *emit(context *c,fips_settle_output_kind kind)
{
    fips_settle_table_state *s=c->s; if (s->output_count==s->storage.output_capacity) return NULL;
    fips_settle_output *o=&s->storage.outputs[s->output_count++]; *o=(fips_settle_output){.kind=kind}; return o;
}
#define OUT(name,kind) fips_settle_output *name=emit(c,kind); if (!(name)) return FIPS_ERR_RANGE
static fips_status peer_out(context *c,fips_settle_output_kind kind,fips_node_addr peer)
{ OUT(o,kind); o->peer=peer; o->has_peer=true; return FIPS_OK; }
static fips_status reset(context *c,fips_node_addr peer,fips_settle_transition transition)
{ TRY(peer_out(c,FIPS_SETTLE_OUT_RESET,peer)); c->s->storage.outputs[c->s->output_count-1].transition=transition; return FIPS_OK; }
static fips_status swap(context *c,uint64_t link,const fips_settle_pair *from,fips_settle_why why,bool *ran);
/* FRC-1201 Section 5.6: the smaller node's dial wins a crossing. */
static bool crossed_dial_wins(const context *c,const fips_node_addr *peer) { return memcmp(c->table->me.bytes,peer->bytes,16)<0; }
/* Upstream crossed.retain(|_, l| *l != link). */
static void uncross(fips_settle_table_state *s,uint64_t link)
{ for (size_t i=0;i<s->storage.capacity;++i) if (s->storage.held[i].active && s->storage.held[i].has_crossed && s->storage.held[i].crossed==link) s->storage.held[i].has_crossed=false; }
/* Upstream redials.remove(peer): a slot kept only for its pending redial goes. */
static void unpend(fips_settle_table_state *s,const fips_node_addr *peer)
{
    fips_settle_meta *m=redial(s,peer); if (!m) return;
    m->pending_redial=false; if (!m->asked && !m->answered && !m->connecting) memset(m,0,sizeof(*m));
}
static bool restart_leg(fips_settle_table_state *s,uint64_t link)
{ const fips_settle_meta *m=meta(s,link); return m && m->answered && m->restart; }
static fips_status free_lease(context *c,fips_rekey_index_lease *lease)
{ OUT(o,FIPS_SETTLE_OUT_FREE); o->lease=*lease; *lease=(fips_rekey_index_lease){0}; return FIPS_OK; }
static fips_status reject(context *c,const fips_node_addr *peer,const fips_settle_source *source,fips_settle_denial denial,fips_settle_refusal refusal)
{
    OUT(o,FIPS_SETTLE_OUT_REJECT); o->has_peer=peer!=NULL; if (peer) o->peer=*peer;
    o->has_source=source!=NULL; if (source) o->source=*source; o->denial=denial; o->refusal=refusal; return FIPS_OK;
}
#ifdef FIPS_TEST_HOOKS
/* fips_settle_table_test_upstream (table.h): test builds only. */
static _Thread_local bool upstream_only;
void fips_settle_table_test_upstream(bool on) { upstream_only=on; }
#define UPSTREAM_ONLY upstream_only
#else
#define UPSTREAM_ONLY false
#endif
/* C-local H1 memory (table.h): a FIFO ring in the arena, so it commits and
 * aborts with the step. Insertion never fails; it overwrites the oldest. */
static void remember(fips_settle_table_state *s,const fips_node_addr *peer,const uint8_t *value,size_t length,const fips_instant *until)
{
    if (UPSTREAM_ONLY) return;
    fips_settle_retirements *r=&s->retired;
    if (!until) for (size_t i=0;i<FIPS_SETTLE_RETIRED_MAX;++i) {
        const fips_settle_retired *e=&r->slots[i];
        if (e->active && !e->cooldown && eq(&e->peer,peer) && !memcmp(e->value,value,length)) return;
    }
    if (SETTLE_FAULT(RetiredNeverEvicts) && r->slots[r->next].active) return;
    fips_settle_retired *e=&r->slots[r->next]; r->next=(r->next+1)%FIPS_SETTLE_RETIRED_MAX;
    *e=(fips_settle_retired){.active=true,.cooldown=until!=NULL,.peer=*peer}; memcpy(e->value,value,length);
    if (until) e->until=*until;
}
/* The epoch the peer was held at before an input that left it held at
 * another one (a LegHeard swap or an own Msg2's restart install). */
static void retire_epoch(context *c,const fips_node_addr *peer,bool was_held,const uint8_t before[8])
{
    const fips_settle_held *h=held(c->s,peer);
    if (!was_held || !h || !memcmp(h->epoch,before,8) || SETTLE_FAULT(RetiredEpochForgotten)) return;
    remember(c->s,peer,before,8,NULL);
}
/* Whether a held peer's msg1 is one the H1 memory refuses, and as what. */
static fips_settle_refusal remembered(context *c,const fips_settle_read *read)
{
    if (UPSTREAM_ONLY) return FIPS_SETTLE_GATE_ACCEPT;
    if (!held(c->s,&read->peer) && !SETTLE_FAULT(RetiredRefusesUnheld)) return FIPS_SETTLE_GATE_ACCEPT;
    for (size_t i=0;i<FIPS_SETTLE_RETIRED_MAX;++i) {
        const fips_settle_retired *e=&c->s->retired.slots[i];
        if (!e->active || (!eq(&e->peer,&read->peer) && !SETTLE_FAULT(RetiredAnyPeer))) continue;
        if (!e->cooldown && !SETTLE_FAULT(RetiredEpochIgnored) && !memcmp(e->value,read->epoch,8)) return FIPS_SETTLE_GATE_RETIRED;
        if (e->cooldown && (SETTLE_FAULT(CooldownNeverLapses) || c->now.ops->compare(c->now,e->until)<(SETTLE_FAULT(CooldownInclusive) ? 1 : 0)) &&
            !memcmp(e->value,read->ephemeral,32)) return FIPS_SETTLE_GATE_COOLING;
    }
    return FIPS_SETTLE_GATE_ACCEPT;
}
/* An answered candidate held beside an incumbent, reaped unproven at its
 * deadline: its ephemeral cools for one more handshake window. */
static void cool(context *c,const meta_head *m)
{
    if (!m->active || !m->answered || !m->redial || SETTLE_FAULT(CooldownForgotten)) return;
    fips_instant until=settle_deadline(c->now,c->table->params.handshake);
    remember(c->s,&m->peer,m->ephemeral,32,&until);
}
static fips_status open_link(context *c,const fips_settle_pair *pair,fips_link_direction direction,uint64_t *link)
{
    TRY(fips_settle_link_open(&c->s->links,pair,direction,(fips_settle_holder){0},link));
    const fips_settle_link *r=fips_settle_link_get(&c->s->links,*link);
    size_t slot=(size_t)(r-c->s->storage.links);
    c->s->storage.meta[slot]=(fips_settle_meta){.active=true,.link=*link}; return FIPS_OK;
}
static fips_status retire(context *c,uint64_t link,bool output,bool keep)
{
    fips_settle_table_state *s=c->s; size_t offset=s->close_count,n=0;
    TRY(fips_settle_link_retire(&s->links,link,s->storage.closes ? s->storage.closes+offset : NULL,s->storage.close_capacity-offset,&n));
    clear_meta(s,link);
    if (!keep) s->close_count+=n;
    if (output) { OUT(o,FIPS_SETTLE_OUT_RETIRE); o->link=link; o->close_offset=offset; o->close_count=keep ? 0 : n; }
    return FIPS_OK;
}
static fips_settle_liveness liveness(const fips_settle_held *h)
{ return (fips_settle_liveness){.heard=h->heard,.has_last=h->has_last,.installed=h->installed,.last=h->last}; }
static bool unkept(const fips_settle_link *r,const fips_settle_pair *sending,const fips_settle_pair *p)
{
    if (!r || !r->capable || (sending && pair_eq(sending,p))) return false;
    for (size_t i=0;i<r->path_count;++i) if (pair_eq(&r->paths[i].pair,p)) return true;
    return false;
}
static bool path_named(const fips_settle_link *r,const fips_settle_pair *pair)
{ for (size_t i=0;i<r->path_count;++i) if (pair_eq(&r->paths[i].pair,pair)) return true; return false; }
static fips_status remove_peer(context *c,fips_node_addr peer,fips_settle_why why)
{
    fips_settle_held *slot=held(c->s,&peer); if (!slot) return FIPS_OK;
    fips_settle_held h=*slot;
    if (SETTLE_FAULT(SilentReadsHeard) ? !h.heard : !h.has_last) {
        bool started; fips_duration length;
        TRY(fips_settle_gate_ended(&c->s->gates,peer,h.epoch,h.has_setup ? h.setup : NULL,c->now,NULL,&c->table->params,&started,&length));
    }
    memset(slot,0,sizeof(*slot));
    const fips_settle_link *r=fips_settle_link_get(&c->s->links,h.link);
    fips_settle_link old=r ? *r : (fips_settle_link){0};
    size_t offset=c->s->close_count; TRY(retire(c,h.link,false,false)); size_t end=c->s->close_count;
    bool all_closes=SETTLE_FAULT(RemovalClosesEveryPair) && (why==FIPS_SETTLE_WHY_ORPHANED || why==FIPS_SETTLE_WHY_ADMIN);
    if (why!=FIPS_SETTLE_WHY_CLOSED && !all_closes) {
        size_t n=offset;
        for (size_t i=offset;i<end;++i) if (SETTLE_FAULT(TeardownIgnoresKeep) ? (r && ((old.path_count==0 && !old.released && pair_eq(&old.setup,&c->s->storage.closes[i])) || path_named(&old,&c->s->storage.closes[i]))) : unkept(r ? &old : NULL,h.has_sending ? &h.sending : NULL,&c->s->storage.closes[i])) c->s->storage.closes[n++]=c->s->storage.closes[i];
        c->s->close_count=n;
        if (why==FIPS_SETTLE_WHY_ADMIN) {
            bool found=false; for (size_t i=offset;i<n;++i) if (pair_eq(&c->s->storage.closes[i],&h.current)) found=true;
            if (!found) {
                if (n==c->s->storage.close_capacity) return FIPS_ERR_RANGE;
                memmove(c->s->storage.closes+offset+1,c->s->storage.closes+offset,(n-offset)*sizeof(h.current));
                c->s->storage.closes[offset]=h.current; ++c->s->close_count;
            }
        }
    }
    if (SETTLE_FAULT(TeardownIgnoresKeep) && why!=FIPS_SETTLE_WHY_ORPHANED && why!=FIPS_SETTLE_WHY_ADMIN && why!=FIPS_SETTLE_WHY_CLOSED) c->s->close_count=offset;
    TRY(peer_out(c,FIPS_SETTLE_OUT_REMOVE,peer)); c->s->storage.outputs[c->s->output_count-1].why=why;
    OUT(o,FIPS_SETTLE_OUT_RETIRE); o->link=h.link; o->close_offset=offset; o->close_count=c->s->close_count-offset;
    bool retry=why!=FIPS_SETTLE_WHY_ENDED && why!=FIPS_SETTLE_WHY_ADMIN && why!=FIPS_SETTLE_WHY_CLOSED;
    if ((why==FIPS_SETTLE_WHY_ORPHANED && SETTLE_FAULT(OrphanedNoRetry)) || (why==FIPS_SETTLE_WHY_REDIAL && SETTLE_FAULT(RedialNoRetry)) || ((why==FIPS_SETTLE_WHY_RESTART || why==FIPS_SETTLE_WHY_REPLACEMENT || why==FIPS_SETTLE_WHY_OWN_RESTART) && SETTLE_FAULT(RestartNoRetry))) retry=false;
    if (retry) TRY(peer_out(c,FIPS_SETTLE_OUT_RETRY,peer));
    return FIPS_OK;
}
static fips_status abandon(context *c,uint64_t link)
{
    fips_settle_meta *m=meta(c->s,link);
    if (m && m->connecting) return retire(c,link,true,!SETTLE_FAULT(ConnectingCloses));
    fips_settle_leg_owned leg;
    if (!fips_settle_leg_take_owned(&c->s->legs,link,&leg)) return FIPS_OK;
    uncross(c->s,link); TRY(free_lease(c,&leg.lease)); return retire(c,link,true,false);
}
static bool capped(context *c,const fips_node_addr *peer)
{
    if (SETTLE_FAULT(CapNotCounted) || !c->table->params.peers || held(c->s,peer)) return false;
    size_t n=0; for (size_t i=0;i<c->s->storage.capacity;++i) n+=c->s->storage.held[i].active;
    return n>=c->table->params.peers;
}
static bool full(context *c)
{
    size_t n=fips_settle_legs_answering(&c->s->legs);
    for (size_t i=0;i<c->s->storage.capacity;++i) n+=c->s->storage.meta[i].active && c->s->storage.meta[i].asked;
    return !SETTLE_FAULT(CapLifted) && n>=c->table->params.pending;
}
static fips_status ask_answer(context *c,const fips_settle_read *read,bool replaces,bool leg,bool restart)
{
    uint64_t link; TRY(open_link(c,&read->from,FIPS_LINK_INBOUND,&link)); fips_settle_meta *m=meta(c->s,link);
    m->peer=read->peer; m->asked=true; m->replaces=replaces; m->redial=leg; m->restart=restart;
    memcpy(m->ephemeral,read->ephemeral,32); memcpy(m->epoch,read->epoch,8);
    m->msg1_len=read->bytes.length; if (m->msg1_len) memcpy(m->msg1,read->bytes.bytes,m->msg1_len);
    OUT(o,FIPS_SETTLE_OUT_ASK); o->link=link; o->peer=read->peer; o->has_peer=true; o->leg=leg; return FIPS_OK;
}
/* The slot rule: another leg of the peer, a redial or a restart, is pending
 * and younger than the unheard floor. */
static bool slotted(context *c,const fips_node_addr *peer)
{
    fips_settle_meta *pending=redial(c->s,peer); if (!pending || SETTLE_FAULT(RedialSlotIgnored)) return false;
    fips_duration d=c->now.ops->saturating_duration_since(c->now,pending->armed), floor=c->table->params.unheard;
    return d.secs<floor.secs || (d.secs==floor.secs && d.nanos<floor.nanos);
}
/* Rule 2 for a held peer: the restart is held beside the peering as a leg,
 * which the peer's first frame under it swaps in. Nothing here stamps. */
static fips_status restart(context *c,const fips_settle_read *read,const fips_settle_held *h)
{
    fips_settle_source source=FIPS_SETTLE_SOURCE_RESTART;
    if (full(c)) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_FULL,FIPS_SETTLE_GATE_ACCEPT);
    if (slotted(c,&read->peer)) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_HELD,FIPS_SETTLE_GATE_ACCEPT);
    fips_settle_ask a={.source=source,.has_held=true,.held=liveness(h),.has_ephemeral=true,.has_epoch=true};
    memcpy(a.ephemeral,read->ephemeral,32); memcpy(a.epoch,read->epoch,8); fips_settle_refusal refusal;
    TRY(fips_settle_gate_admit_leg(&c->s->gates,read->peer,&a,c->now,&c->table->params,&refusal));
    if (refusal!=FIPS_SETTLE_GATE_ACCEPT) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_GATE,refusal);
    return ask_answer(c,read,false,true,true);
}
static fips_status admit(context *c,fips_settle_source source,const fips_settle_read *read)
{
    fips_settle_held *h=held(c->s,&read->peer);
    if (!h && capped(c,&read->peer)) return reject(c,&read->peer,NULL,FIPS_SETTLE_DENIAL_CAP,FIPS_SETTLE_GATE_ACCEPT);
    if (!h) source=FIPS_SETTLE_SOURCE_NOT_HELD;
    if (h && source==FIPS_SETTLE_SOURCE_RESTART && !SETTLE_FAULT(RestartTearsDownAtMsg1)) return restart(c,read,h);
    if (full(c)) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_FULL,FIPS_SETTLE_GATE_ACCEPT);
    fips_settle_ask a={.source=source,.has_held=h!=NULL,.has_ephemeral=true,.has_epoch=true};
    if (h) a.held=liveness(h);
    memcpy(a.ephemeral,read->ephemeral,32); memcpy(a.epoch,read->epoch,8); fips_settle_refusal refusal;
    refusal=FIPS_SETTLE_GATE_ACCEPT;
    if (!(source==FIPS_SETTLE_SOURCE_REPLACEMENT && SETTLE_FAULT(ReplacementUngated))) TRY(fips_settle_gate(&c->s->gates,read->peer,&a,c->now,&c->table->params,&refusal));
    if (refusal!=FIPS_SETTLE_GATE_ACCEPT) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_GATE,refusal);
    bool replaces=h!=NULL;
    if (replaces) TRY(remove_peer(c,read->peer,source==FIPS_SETTLE_SOURCE_RESTART ? FIPS_SETTLE_WHY_RESTART : FIPS_SETTLE_WHY_REPLACEMENT));
    return ask_answer(c,read,replaces,false,false);
}
/* C-local FIPS_SETTLE_IN_STAGE_REPLACE: a same-epoch replacement held beside
 * the incumbent, as a restart is, until its proof. Not held: as Replace. */
static fips_status stage_replace(context *c,const fips_settle_read *read)
{
    fips_settle_held *h=held(c->s,&read->peer);
    if (!h) return admit(c,FIPS_SETTLE_SOURCE_REPLACEMENT,read);
    fips_settle_source source=FIPS_SETTLE_SOURCE_REPLACEMENT;
    if (full(c)) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_FULL,FIPS_SETTLE_GATE_ACCEPT);
    if (slotted(c,&read->peer)) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_HELD,FIPS_SETTLE_GATE_ACCEPT);
    fips_settle_ask a={.source=source,.has_held=true,.held=liveness(h),.has_ephemeral=true,.has_epoch=true};
    memcpy(a.ephemeral,read->ephemeral,32); memcpy(a.epoch,read->epoch,8); fips_settle_refusal refusal;
    TRY(fips_settle_gate_admit_leg(&c->s->gates,read->peer,&a,c->now,&c->table->params,&refusal));
    if (refusal!=FIPS_SETTLE_GATE_ACCEPT) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_GATE,refusal);
    TRY(ask_answer(c,read,false,true,true));
    fips_settle_meta *m=meta(c->s,c->s->storage.outputs[c->s->output_count-1].link); if (!m) return FIPS_ERR_RANGE;
    m->staged_replace=true; return FIPS_OK;
}
static fips_status redial_read(context *c,const fips_settle_read *read)
{
    fips_settle_held *h=held(c->s,&read->peer);
    if (!h) return admit(c,FIPS_SETTLE_SOURCE_NOT_HELD,read);
    fips_settle_source source=FIPS_SETTLE_SOURCE_REDIAL;
    if (full(c)) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_FULL,FIPS_SETTLE_GATE_ACCEPT);
    if (fips_settle_gate_silenced(&c->s->gates,&read->peer,read->epoch,c->now)) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_GATE,FIPS_SETTLE_GATE_SILENT);
    if (!SETTLE_FAULT(RedialTearsDownAtMsg1) && slotted(c,&read->peer)) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_HELD,FIPS_SETTLE_GATE_ACCEPT);
    fips_settle_ask a={.source=source,.has_held=true,.held=liveness(h),.has_ephemeral=!SETTLE_FAULT(RedialMemoryIgnored),.has_epoch=true};
    memcpy(a.ephemeral,read->ephemeral,32); memcpy(a.epoch,read->epoch,8); fips_settle_refusal refusal;
    refusal=FIPS_SETTLE_GATE_ACCEPT;
    if (!SETTLE_FAULT(RedialTearsDownAtMsg1)) TRY(fips_settle_gate(&c->s->gates,read->peer,&a,c->now,&c->table->params,&refusal));
    if (refusal==FIPS_SETTLE_GATE_DAMPENED && SETTLE_FAULT(RedialSkipsDampener)) refusal=FIPS_SETTLE_GATE_ACCEPT;
    if (refusal!=FIPS_SETTLE_GATE_ACCEPT) return reject(c,&read->peer,&source,FIPS_SETTLE_DENIAL_GATE,refusal);
    return ask_answer(c,read,false,true,false);
}
static fips_status install(context *c,fips_settle_held value,fips_settle_build build,bool initiator,fips_rekey_index_lease *lease,fips_settle_transition transition)
{
    fips_settle_held *slot=hold_slot(c->s,value.peer); if (!slot) return FIPS_ERR_RANGE;
    value.active=true; *slot=value; fips_settle_holder holder={.peer=true,.identity=value.peer}; fips_settle_link_hold(&c->s->links,value.link,holder);
    OUT(o,FIPS_SETTLE_OUT_INSTALL); o->has_peer=true; o->peer=value.peer; o->link=value.link; o->pair=value.current; o->build=build; o->initiator=initiator;
    o->lease=*lease; *lease=(fips_rekey_index_lease){0}; return reset(c,value.peer,transition);
}
static fips_status refuse_leg(context *c,fips_node_addr peer,fips_settle_leg_owned *leg)
{
    TRY(reject(c,&peer,NULL,FIPS_SETTLE_DENIAL_CAP,FIPS_SETTLE_GATE_ACCEPT)); TRY(free_lease(c,&leg->lease)); return retire(c,leg->link,true,false);
}
static fips_status sent(context *c,uint64_t link)
{
    const fips_settle_leg *found=fips_settle_leg_get(&c->s->legs,link); if (!found) return FIPS_OK;
    if (!found->answer) { fips_settle_leg_resent(&c->s->legs,link,c->now,&c->table->params); return FIPS_OK; }
    if (!found->has_peer) return FIPS_OK;
    fips_node_addr peer=found->peer; fips_settle_meta *m=meta(c->s,link);
    if (held(c->s,&peer)) { if (m && m->answered && m->redial && SETTLE_FAULT(RedialInstallsAtSent)) return swap(c,link,NULL,m->staged_replace ? FIPS_SETTLE_WHY_REPLACEMENT : m->restart ? FIPS_SETTLE_WHY_RESTART : FIPS_SETTLE_WHY_REDIAL,NULL); if (m && m->answered) m->sent=true; return FIPS_OK; }
    bool keep=m && m->pending_redial && (SETTLE_FAULT(RedialLegKept) || SETTLE_FAULT(RedialEntryKeptAtPromote));
    if (m && !keep) m->pending_redial=false;
    fips_settle_leg_owned leg;
    if (capped(c,&peer)) { if (fips_settle_leg_take_owned(&c->s->legs,link,&leg)) return refuse_leg(c,peer,&leg); return FIPS_OK; }
    const fips_settle_link *r=fips_settle_link_get(&c->s->links,link);
    if (!m || !m->answered || !r) return FIPS_OK;
    meta_head a=head(m); if (!fips_settle_leg_take_owned(&c->s->legs,link,&leg)) return FIPS_OK;
    clear_meta(c->s,link); if (keep) retain_redial(m,&a);
    fips_settle_held h={.peer=peer,.link=link,.current=r->setup,.installed=c->now,.has_setup=true};
    memcpy(h.epoch,a.epoch,8); memcpy(h.setup,a.ephemeral,32);
    TRY(fips_settle_gate_promoted(&c->s->gates,peer,a.ephemeral,c->now,NULL,&c->table->params));
    return install(c,h,FIPS_SETTLE_BUILD_FRESH,false,&leg.lease,a.replaces ? FIPS_SETTLE_TRANSITION_REPLACE : FIPS_SETTLE_TRANSITION_PROMOTE);
}
/* Whether a redial leg of the peer answered now crossed the own dial its
 * peering was moved onto: still on that dial, no frame since, in the window. */
static bool inside(context *c,const fips_node_addr *peer)
{
    const fips_settle_held *h=held(c->s,peer);
    return h && h->has_moved && h->link==h->moved &&
        (c->now.ops->compare(c->now,h->moved_until)<0 || SETTLE_FAULT(CrossingWindowOutlivesTimeout));
}
static fips_status hello(context *c,uint64_t link,fips_settle_bytes msg2,fips_rekey_index_lease *lease)
{
    fips_settle_meta *m=meta(c->s,link); if (!m || !m->asked) return free_lease(c,lease);
    meta_head a=head(m);
    if (a.redial) {
        /* Another link's pending redial: this asked slot is not one. */
        fips_settle_meta *old=redial(c->s,&a.peer); if (old) TRY(abandon(c,old->link));
        if (!SETTLE_FAULT(RedialMemoryIgnored)) TRY(fips_settle_gate_redialed(&c->s->gates,a.peer,a.ephemeral,c->now,&c->table->params));
    }
    /* Nothing above wrote this link's slot: its msg1 opens the leg in place. */
    m=meta(c->s,link); if (!m) return FIPS_ERR_RANGE;
    fips_settle_start start={.link=link,.has_peer=true,.peer=a.peer,.msg1=m->msg1,.msg1_len=m->msg1_len,.lease=lease}; fips_settle_leg_owned old;
    TRY(fips_settle_leg_open_owned(&c->s->legs,&start,true,msg2.bytes,msg2.length,c->now,&c->table->params,&old));
    if (old.active) TRY(free_lease(c,&old.lease));
    m->asked=false; m->answered=true; m->pending_redial=a.redial; m->armed=c->now;
    /* A peer that restarted holds no session on this node's dial. */
    if (a.redial && !a.restart && inside(c,&a.peer)) { fips_settle_held *h=held(c->s,&a.peer); h->has_crossed=true; h->crossed=link; }
    if (a.redial && SETTLE_FAULT(RedialNeverExpires)) for (size_t i=0;i<c->s->legs.capacity;++i) if (c->s->legs.slots[i].active && c->s->legs.slots[i].link==link) c->s->legs.slots[i].deadline=settle_deadline(c->now,(fips_duration){86400,0});
    OUT(o,FIPS_SETTLE_OUT_ANSWER); o->link=link; o->length=msg2.length; if (o->length) memcpy(o->bytes,msg2.bytes,o->length);
    return a.redial && !a.restart && SETTLE_FAULT(RedialTearsDownAtMsg1) ? swap(c,link,NULL,FIPS_SETTLE_WHY_REDIAL,NULL) : FIPS_OK;
}
static fips_status dial(context *c,const fips_settle_dial *d)
{
    uint64_t link=d->link; bool opened=!d->has_link; meta_head connect={.peer=d->peer,.has_cap=d->has_cap,.cap=d->cap};
    fips_settle_held *h=held(c->s,&d->peer); if (h) { connect.has_held=true; connect.held=h->link; }
    if (d->has_link) {
        fips_settle_meta *m=meta(c->s,link);
        if (m && m->connecting) {
            connect=head(m); memset(m,0,sizeof(*m));
            if (!fips_settle_link_get(&c->s->links,link)) opened=true;
        } else if (!fips_settle_link_get(&c->s->links,link)) return free_lease(c,d->lease);
    }
    if (opened) TRY(open_link(c,&d->to,FIPS_LINK_OUTBOUND,&link));
    fips_settle_start start={.link=link,.has_peer=true,.peer=connect.peer,.has_cap=connect.has_cap,.cap=connect.cap,
        .has_held=connect.has_held,.held=connect.held,.msg1=d->msg1.bytes,.msg1_len=d->msg1.length,.lease=d->lease};
    fips_settle_leg_owned old; TRY(fips_settle_leg_open_owned(&c->s->legs,&start,false,NULL,0,c->now,&c->table->params,&old));
    if (old.active) TRY(free_lease(c,&old.lease));
    if (opened) { OUT(o,FIPS_SETTLE_OUT_OPENED); o->link=link; }
    return FIPS_OK;
}
static bool expects(void *ctx,uint64_t link,fips_node_addr *peer)
{
    fips_settle_table_state *s=ctx; const fips_settle_leg *leg=fips_settle_leg_get(&s->legs,link);
    if (!leg || !leg->has_peer) return false;
    *peer=leg->peer; return true;
}
static const fips_settle_leg *stored(context *c,const fips_settle_pair *from,fips_settle_bytes bytes)
{
    const fips_settle_leg *best=NULL;
    for (size_t i=0;i<c->s->legs.capacity;++i) {
        const fips_settle_leg *leg=&c->s->legs.slots[i];
        if (!leg->active || !leg->answer || SETTLE_FAULT(AnswerFresh) || !fips_settle_link_indexed(&c->s->links,leg->link,from)) continue;
        fips_settle_meta *m=meta(c->s,leg->link);
        bool any=!SETTLE_FAULT(StoredByBytes) && m && m->answered && (!m->sent || SETTLE_FAULT(StoredAnswersAny));
        if (!any && (leg->msg1_len!=bytes.length || (bytes.length && memcmp(leg->msg1,bytes.bytes,bytes.length)))) continue;
        if (!best || leg->link<best->link) best=leg;
    }
    return best;
}
static fips_status answer_stored(context *c,const fips_settle_leg *leg)
{
    OUT(o,FIPS_SETTLE_OUT_ANSWER); o->link=leg->link; o->stored=true; o->length=leg->msg2_len;
    if (o->length) memcpy(o->bytes,leg->msg2,o->length);
    return FIPS_OK;
}
static fips_status dialed(context *c,fips_node_addr peer,uint64_t link,const uint8_t epoch[8],const fips_settle_pair *from,fips_settle_transition transition)
{
    fips_settle_leg_owned leg; if (!fips_settle_leg_take_owned(&c->s->legs,link,&leg)) return FIPS_OK;
    if (capped(c,&peer)) return refuse_leg(c,peer,&leg);
    clear_meta(c->s,link); fips_settle_held h={.peer=peer,.link=link,.current=*from,.heard=true,.installed=c->now}; memcpy(h.epoch,epoch,8);
    return install(c,h,FIPS_SETTLE_BUILD_FRESH,true,&leg.lease,transition);
}
static fips_status moveto(context *c,fips_node_addr peer,uint64_t link,const fips_settle_pair *from,bool own)
{
    fips_settle_held *h=held(c->s,&peer); fips_settle_leg_owned leg;
    const fips_settle_meta *redialing=redial(c->s,&peer);
    bool pending=redialing && !(redialing->answered && redialing->restart); uint64_t crossing=redialing ? redialing->link : 0;
    if (!h || !fips_settle_leg_take_owned(&c->s->legs,link,&leg)) return FIPS_OK;
    uint64_t old=h->link; bool unpin=own || (leg.has_held && leg.held==old && !SETTLE_FAULT(UnpinOwnOnly));
    bool has_sending=h->has_sending; fips_settle_pair sending=h->sending; h->has_sending=false;
    const fips_settle_link *newrec=fips_settle_link_get(&c->s->links,link);
    bool answered=newrec && pair_eq(&newrec->setup,from), unheard=!h->heard;
    h->link=link; if (!SETTLE_FAULT(MoveKeepsOldPair)) h->current=*from;
    if (!SETTLE_FAULT(MoveLeavesUnheard)) h->heard=true;
    bool first=unheard && h->heard; clear_meta(c->s,link);
    fips_settle_link_hold(&c->s->links,link,(fips_settle_holder){.peer=true,.identity=peer});
    if (!SETTLE_FAULT(MoveClosesNewPair)) TRY(fips_settle_link_path(&c->s->links,link,&h->current,FIPS_SETTLE_LIVE));
    if (first && !SETTLE_FAULT(MoveKeepsReplayMemory)) fips_settle_gate_forget(&c->s->gates,&peer);
    OUT(o,FIPS_SETTLE_OUT_INSTALL); o->has_peer=true; o->peer=peer; o->link=link; o->pair=h->current; o->build=FIPS_SETTLE_BUILD_FROM_CARRY; o->initiator=true; o->lease=leg.lease; leg.lease=(fips_rekey_index_lease){0};
    if (!SETTLE_FAULT(MoveNoReset)) TRY(reset(c,peer,FIPS_SETTLE_TRANSITION_MOVE));
    OUT(sw,FIPS_SETTLE_OUT_SWAPPED); sw->has_peer=true; sw->peer=peer; sw->own=own; sw->unpin=unpin;
    /* A redial leg still pending crossed this dial: its first frame is
     * decided by the tie-break; a leg answered in the window crosses too. */
    if (pending) { h->has_crossed=true; h->crossed=crossing; }
    if (!SETTLE_FAULT(LateLegUncrossed)) { h->has_moved=true; h->moved=link; h->moved_until=settle_deadline(c->now,c->table->params.handshake); }
    if (SETTLE_FAULT(MoveKeepsInboundLink) || (own && SETTLE_FAULT(ModelFallbackInCore))) return FIPS_OK;
    const fips_settle_link *oldrec=fips_settle_link_get(&c->s->links,old); fips_settle_link before=oldrec ? *oldrec : (fips_settle_link){0};
    size_t offset=c->s->close_count; TRY(retire(c,old,false,false)); size_t n=offset;
    for (size_t i=offset;i<c->s->close_count;++i) {
        fips_settle_pair *p=&c->s->storage.closes[i];
        if (SETTLE_FAULT(TeardownIgnoresKeep) || !oldrec || pair_eq(&before.setup,p) || unkept(&before,has_sending ? &sending : NULL,p)) c->s->storage.closes[n++]=*p;
    }
    c->s->close_count=n;
    if (!answered && !SETTLE_FAULT(MoveLeavesDialOpen)) {
        newrec=fips_settle_link_get(&c->s->links,link);
        if (newrec && !fips_settle_link_in_use(&c->s->links,&newrec->setup,old)) {
            bool found=false; for (size_t i=offset;i<n;++i) if (pair_eq(&c->s->storage.closes[i],&newrec->setup)) found=true;
            if (!found) { if (n==c->s->storage.close_capacity) return FIPS_ERR_RANGE; c->s->storage.closes[c->s->close_count++]=newrec->setup; }
        }
    }
    OUT(ret,FIPS_SETTLE_OUT_RETIRE); ret->link=old; ret->close_offset=offset; ret->close_count=c->s->close_count-offset; return FIPS_OK;
}
/* This node's own completed dial on `link` is given up: its lease returns
 * and its link is retired by the close rule. */
static fips_status drop_dial(context *c,uint64_t link,bool *dropped)
{
    fips_settle_leg_owned gone; *dropped=fips_settle_leg_take_owned(&c->s->legs,link,&gone); if (!*dropped) return FIPS_OK;
    TRY(free_lease(c,&gone.lease)); return retire(c,link,true,false);
}
/* The restart leg of the peer this dial, whose msg2 at `epoch` proves the
 * restart, crossed: pending, its msg2 sent, answering a msg1 at that epoch. */
static bool restart_crossing(context *c,const fips_node_addr *peer,const uint8_t epoch[8],uint64_t *leg)
{
    if (SETTLE_FAULT(RestartLegUncrossed)) return false;
    const fips_settle_meta *p=redial(c->s,peer); if (!p) return false;
    const fips_settle_meta *a=meta(c->s,p->link);
    if (!a || !a->answered || !a->restart || !a->sent || memcmp(a->epoch,epoch,8)) return false;
    *leg=p->link; return true;
}
static fips_status msg2(context *c,uint64_t link,const uint8_t epoch[8],const fips_settle_pair *from)
{
    const fips_settle_leg *leg=fips_settle_leg_get(&c->s->legs,link);
    if (!leg || leg->answer || !leg->has_peer) return FIPS_OK;
    fips_node_addr peer=leg->peer; fips_settle_held *h=held(c->s,&peer);
    if (!h) {
        /* A barred identity is never held, so only a dial to one not held
         * meets its bar here. */
        if (!SETTLE_FAULT(BarredMsg2Admitted) && fips_settle_gate_refuse_barred(&c->s->gates,&peer,c->now)) {
            fips_settle_source source=FIPS_SETTLE_SOURCE_OWN_MSG2;
            TRY(reject(c,&peer,&source,FIPS_SETTLE_DENIAL_GATE,FIPS_SETTLE_GATE_BARRED)); return abandon(c,link);
        }
        return dialed(c,peer,link,epoch,from,FIPS_SETTLE_TRANSITION_PROMOTE);
    }
    if (memcmp(h->epoch,epoch,8)) {
        fips_settle_ask a={.source=FIPS_SETTLE_SOURCE_OWN_MSG2,.has_held=true,.held=liveness(h),.has_epoch=true}; memcpy(a.epoch,epoch,8); fips_settle_refusal refusal;
        TRY(fips_settle_gate(&c->s->gates,peer,&a,c->now,&c->table->params,&refusal));
        if (refusal!=FIPS_SETTLE_GATE_ACCEPT) { TRY(reject(c,&peer,&a.source,FIPS_SETTLE_DENIAL_GATE,refusal)); return abandon(c,link); }
        /* A restart leg at this epoch crossed the dial: the tie-break decides
         * between the two, so both ends take the same session. */
        uint64_t crossing=0; bool crossed=restart_crossing(c,&peer,epoch,&crossing);
        if (crossed && !crossed_dial_wins(c,&peer)) {
            bool dropped; TRY(drop_dial(c,link,&dropped)); return swap(c,crossing,NULL,FIPS_SETTLE_WHY_RESTART,NULL);
        }
        TRY(remove_peer(c,peer,FIPS_SETTLE_WHY_OWN_RESTART)); TRY(dialed(c,peer,link,epoch,from,FIPS_SETTLE_TRANSITION_REPLACE));
        if (crossed && (h=held(c->s,&peer))!=NULL) { h->has_crossed=true; h->crossed=crossing; }
        return FIPS_OK;
    }
    const fips_settle_link *r=fips_settle_link_get(&c->s->links,h->link);
    bool own=!SETTLE_FAULT(IgnoreOwnDial) && r && r->direction==FIPS_LINK_OUTBOUND && !(h->has_adopted && h->adopted==h->link);
    bool later=leg->has_held && leg->held==h->link;
    if (own || (crossed_dial_wins(c,&peer) && (later || !SETTLE_FAULT(CrossedRunsKeep)))) return moveto(c,peer,link,from,own);
    bool dropped; TRY(drop_dial(c,link,&dropped)); return dropped ? reset(c,peer,FIPS_SETTLE_TRANSITION_KEEP) : FIPS_OK;
}
/* Upstream Table::swappable: its leg, its answer and its link record. */
static bool swappable(context *c,uint64_t link)
{
    const fips_settle_meta *m=meta(c->s,link);
    return fips_settle_leg_get(&c->s->legs,link) && m && m->answered && fips_settle_link_get(&c->s->links,link);
}
/* Replace the peer held, if any, by the leg on `link`, proven by a frame from
 * `from` (its setup pair when NULL); `ran` says whether the swap ran. */
static fips_status swap(context *c,uint64_t link,const fips_settle_pair *from,fips_settle_why why,bool *ran)
{
    if (ran) *ran=false;
    if (!swappable(c,link)) return FIPS_OK;
    meta_head a=head(meta(c->s,link)); const fips_settle_link *r=fips_settle_link_get(&c->s->links,link);
    fips_settle_pair pair=from ? *from : r->setup; fips_settle_leg_owned leg; (void)fips_settle_leg_take_owned(&c->s->legs,link,&leg);
    clear_meta(c->s,link); unpend(c->s,&a.peer);
    fips_settle_held *old=held(c->s,&a.peer); bool existed=old!=NULL, heard_before=old && old->heard;
    if (old) { old->has_crossed=false; old->has_moved=false; }
    if (existed) TRY(remove_peer(c,a.peer,why));
    TRY(fips_settle_gate_swapped(&c->s->gates,a.peer,heard_before,c->now));
    fips_settle_held h={.peer=a.peer,.link=link,.current=pair,.installed=c->now,.has_setup=true}; memcpy(h.epoch,a.epoch,8); memcpy(h.setup,a.ephemeral,32);
    if (SETTLE_FAULT(RedialSwapHeard)) { h.heard=true; h.has_last=true; h.last=c->now; fips_settle_gate_heard(&c->s->gates,&a.peer); }
    else TRY(fips_settle_gate_promoted(&c->s->gates,a.peer,a.ephemeral,c->now,NULL,&c->table->params));
    if (ran) *ran=true;
    return install(c,h,FIPS_SETTLE_BUILD_FRESH,false,&leg.lease,existed ? FIPS_SETTLE_TRANSITION_REPLACE : FIPS_SETTLE_TRANSITION_PROMOTE);
}
/* Whether a msg1 from `from` is on the held link, as the node judges it. */
static bool attributed(context *c,const fips_settle_held *h,const fips_settle_pair *from)
{
    fips_settle_table_state *s=c->s;
    if (SETTLE_FAULT(AttributeByCurrent)) {
        const fips_settle_link *r=fips_settle_link_get(&s->links,h->link); if (!r) return false;
        if ((!r->capable && pair_eq(&r->setup,from)) || pair_eq(&h->current,from)) return true;
        for (size_t i=0;i<r->path_count;++i) if (pair_eq(&r->paths[i].pair,from) && (r->paths[i].state!=FIPS_SETTLE_PROBING || SETTLE_FAULT(ProbingCounts))) return true;
        return false;
    }
    return fips_settle_place(&s->links,from,h->link,expects,s).on_link;
}
static bool counting(fips_settle_proven p) { return p!=FIPS_SETTLE_PROBING || SETTLE_FAULT(ProbingCounts); }
/* Whether a redial swap proven from `from` alternates: from's transport is
 * neither one the held link is on nor the held pair's. */
static bool alternates(context *c,const fips_node_addr *peer,const fips_settle_pair *from)
{
    const fips_settle_held *h=held(c->s,peer); if (!h) return false;
    const fips_settle_link *r=fips_settle_link_get(&c->s->links,h->link); if (!r) return false;
    bool same=fips_transport_id_equal(h->current.transport,from->transport);
    if (SETTLE_FAULT(FlipReadsCurrentOnly)) return !same;
    if (SETTLE_FAULT(FlipComparesPair)) {
        bool on=false, any=false;
        for (size_t i=0;i<r->path_count;++i) if (counting(r->paths[i].state)) { any=true; if (pair_eq(&r->paths[i].pair,from)) on=true; }
        if (!any && pair_eq(&r->setup,from)) on=true;
        return !(pair_eq(&h->current,from) || on);
    }
    return !(same || fips_settle_link_on(r,from->transport));
}
/* The proof arrived on a transport other than the leg's setup, at a pair
 * attributed to the held link: the peer adopted the redial's session there. */
static bool proven_off(context *c,const fips_node_addr *peer,uint64_t link,const fips_settle_pair *from)
{
    if (SETTLE_FAULT(RedialProofLeavesHeldLink)) return false;
    const fips_settle_held *h=held(c->s,peer); const fips_settle_link *r=fips_settle_link_get(&c->s->links,link);
    if (!h || !r) return false;
    return (!fips_transport_id_equal(r->setup.transport,from->transport) || SETTLE_FAULT(RedialProofAnyTransport)) && attributed(c,h,from);
}
/* Hold `peer` on `link` at `pair`, as a responder leg's install seats it,
 * keeping the per-identity entries of the same peer held before. */
static fips_status seat(context *c,fips_node_addr peer,uint64_t link,const fips_settle_pair *pair,const uint8_t epoch[8],const uint8_t ephemeral[32])
{
    fips_settle_held *slot=hold_slot(c->s,peer); if (!slot) return FIPS_ERR_RANGE;
    fips_settle_held v={.active=true,.peer=peer,.link=link,.current=*pair,.installed=c->now,.has_setup=true};
    memcpy(v.epoch,epoch,8); memcpy(v.setup,ephemeral,32);
    if (slot->active) {
        v.has_crossed=slot->has_crossed; v.crossed=slot->crossed; v.has_moved=slot->has_moved; v.moved=slot->moved;
        v.moved_until=slot->moved_until; v.has_adopted=slot->has_adopted; v.adopted=slot->adopted;
    }
    *slot=v; return fips_settle_gate_promoted(&c->s->gates,peer,ephemeral,c->now,NULL,&c->table->params);
}
static void relive(fips_settle_held *h,fips_settle_liveness live)
{ h->heard=live.heard; h->installed=live.installed; h->has_last=live.has_last; h->last=live.last; }
/* The held link's bundle renewed, the peer's machine rebuilt from the carry
 * as responder with `lease`, told as a move. */
static fips_status rehold(context *c,fips_node_addr peer,uint64_t link,const fips_settle_pair *pair,fips_rekey_index_lease *lease)
{
    fips_settle_link_renewed(&c->s->links,link);
    OUT(o,FIPS_SETTLE_OUT_INSTALL); o->has_peer=true; o->peer=peer; o->link=link; o->pair=*pair; o->build=FIPS_SETTLE_BUILD_FROM_CARRY;
    o->lease=*lease; *lease=(fips_rekey_index_lease){0}; return reset(c,peer,FIPS_SETTLE_TRANSITION_MOVE);
}
/* Keep the held peer on its link, at its pair, with the redial leg's session:
 * an adoption, which counts as a swap for the dampener. */
static fips_status hold_redial(context *c,fips_node_addr peer,uint64_t link)
{
    fips_settle_held *h=held(c->s,&peer); if (!h) return FIPS_OK;
    uint64_t on=h->link; fips_settle_pair pair=h->current; fips_settle_liveness live=liveness(h);
    fips_settle_meta *m=meta(c->s,link); bool answered=m && m->answered; meta_head a=answered ? head(m) : (meta_head){0};
    fips_settle_leg_owned leg; bool took=fips_settle_leg_take_owned(&c->s->legs,link,&leg);
    if (answered) clear_meta(c->s,link);
    if (!took || !answered) { if (took) fips_rekey_index_lease_drop(&leg.lease); return FIPS_OK; }
    unpend(c->s,&peer); h->has_crossed=false; h->has_moved=false;
    if (!SETTLE_FAULT(LoopCountsAdoption)) fips_settle_gate_unchain(&c->s->gates,&peer);
    if (!SETTLE_FAULT(FlipSurvivesAdoption)) fips_settle_gate_unflip(&c->s->gates,&peer);
    TRY(seat(c,peer,on,&pair,a.epoch,a.ephemeral)); relive(held(c->s,&peer),live);
    TRY(fips_settle_gate_swapped(&c->s->gates,peer,true,c->now));
    TRY(rehold(c,peer,on,&pair,&leg.lease));
    /* The session held now is the peer's dial: a later dial of this node is
     * decided by the tie-break (FRC-1201 Section 5.6). */
    if (!SETTLE_FAULT(AdoptedRedialCountsOwn)) { h=held(c->s,&peer); h->has_adopted=true; h->adopted=on; }
    return retire(c,link,true,false);
}
/* Give up the redial leg that crossed this node's dial and lost the
 * tie-break: the held peer stays; the leg's lease returns. */
static fips_status yield_leg(context *c,fips_node_addr peer,uint64_t link)
{
    unpend(c->s,&peer); fips_settle_held *h=held(c->s,&peer); if (h) h->has_crossed=false;
    clear_meta(c->s,link); fips_settle_leg_owned leg;
    if (fips_settle_leg_take_owned(&c->s->legs,link,&leg)) TRY(free_lease(c,&leg.lease));
    return retire(c,link,true,false);
}
/* The operator disconnected `peer`: its pending redial goes with it. */
static fips_status admin(context *c,fips_node_addr peer)
{
    bool was_held=held(c->s,&peer)!=NULL; TRY(remove_peer(c,peer,FIPS_SETTLE_WHY_ADMIN));
    fips_settle_meta *pending=redial(c->s,&peer); return was_held && pending && !SETTLE_FAULT(RedialKeptAtDisconnect) ? abandon(c,pending->link) : FIPS_OK;
}
/* The smallest link above `after` of this node's own dials to `peer`:
 * dial legs first, then the dials still connecting (upstream dials_of). */
static bool next_dial(context *c,const fips_node_addr *peer,bool connecting,uint64_t *link)
{
    bool found=false;
    if (!connecting) for (size_t i=0;i<c->s->legs.capacity;++i) {
        const fips_settle_leg *l=&c->s->legs.slots[i];
        if (l->active && !l->answer && l->has_peer && eq(&l->peer,peer) && (!found || l->link<*link)) { *link=l->link; found=true; }
    }
    else for (size_t i=0;i<c->s->storage.capacity;++i) {
        const fips_settle_meta *m=&c->s->storage.meta[i];
        if (m->active && m->connecting && eq(&m->peer,peer) && (!found || m->link<*link)) { *link=m->link; found=true; }
    }
    return found;
}
/* The redial loop's bar: the proof is not swapped, the identity is barred and
 * removed as an operator disconnect removes it, with its own dials given up. */
static fips_status bar(context *c,fips_node_addr peer,fips_settle_refusal rule)
{
    fips_settle_source source=FIPS_SETTLE_SOURCE_REDIAL; fips_duration length;
    TRY(reject(c,&peer,&source,FIPS_SETTLE_DENIAL_GATE,rule));
    TRY(fips_settle_gate_bar(&c->s->gates,peer,c->now,&c->table->params,&length));
    TRY(admin(c,peer));
    if (SETTLE_FAULT(BarKeepsDials)) return FIPS_OK;
    /* Abandoning one dial never opens another, so the order is upstream's. */
    for (unsigned pass=0;pass<2;++pass) { uint64_t link; while (next_dial(c,&peer,pass==1,&link)) TRY(abandon(c,link)); }
    return FIPS_OK;
}
/* Record a swap that ran in both chains. */
static fips_status chain(context *c,const fips_node_addr *peer,const uint8_t epoch[8],const fips_settle_seen *seen,bool alternating,bool flip)
{
    TRY(fips_settle_gate_chained(&c->s->gates,*peer,epoch,seen,c->now,&c->table->params));
    return flip ? fips_settle_gate_flipped(&c->s->gates,*peer,epoch,alternating,c->now,&c->table->params) : FIPS_OK;
}
/* A frame authenticated under the redial leg on `link`: the leg replaces the
 * held peer, unless it lost a crossing, was adopted on the held link, or the
 * swap would make a split or alternating chain trip the bar. */
static fips_status leg_heard(context *c,uint64_t link,const fips_settle_pair *from,const fips_settle_seen *seen)
{
    const fips_settle_meta *m=meta(c->s,link); if (!m || !m->pending_redial) return FIPS_OK;
    fips_node_addr peer=m->peer; const fips_settle_held *h=held(c->s,&peer);
    if (h && h->has_crossed && h->crossed==link && crossed_dial_wins(c,&peer) && !SETTLE_FAULT(CrossedLegSwaps)) return yield_leg(c,peer,link);
    const fips_settle_meta *a=meta(c->s,link); bool has_epoch=a && a->answered; uint8_t epoch[8]={0};
    if (has_epoch) memcpy(epoch,a->epoch,8);
    bool is_held=h!=NULL, alt=alternates(c,&peer,from), ran;
    /* A restart's leg is swapped in at its first frame: the peer holds no
     * session of the peering's, so no adoption applies. */
    if (restart_leg(c->s,link)) {
        TRY(swap(c,link,from,a->staged_replace ? FIPS_SETTLE_WHY_REPLACEMENT : FIPS_SETTLE_WHY_RESTART,&ran));
        return ran && is_held && SETTLE_FAULT(LoopCountsRestart) && has_epoch ? chain(c,&peer,epoch,seen,alt,true) : FIPS_OK;
    }
    const fips_settle_params *p=&c->table->params; fips_settle_gates *g=&c->s->gates;
    bool can=is_held && swappable(c,link) && has_epoch;
    bool split=can && fips_settle_gate_trips(g,&peer,epoch,seen,c->now,p);
    fips_settle_refusal rule=split ? FIPS_SETTLE_GATE_LOOPED_SPLIT :
        can && alt && fips_settle_gate_flips(g,&peer,epoch,c->now,p) ? FIPS_SETTLE_GATE_LOOPED_ALTERNATING : FIPS_SETTLE_GATE_ACCEPT;
    if (proven_off(c,&peer,link,from)) {
        if (!SETTLE_FAULT(LoopCountsAdoption)) return hold_redial(c,peer,link);
        if (split) return bar(c,peer,FIPS_SETTLE_GATE_LOOPED_SPLIT);
        TRY(hold_redial(c,peer,link));
        return has_epoch ? chain(c,&peer,epoch,seen,false,false) : FIPS_OK;
    }
    if (rule!=FIPS_SETTLE_GATE_ACCEPT) return bar(c,peer,rule);
    TRY(swap(c,link,from,FIPS_SETTLE_WHY_REDIAL,&ran));
    return (ran || SETTLE_FAULT(LoopRecordsUnswapped)) && is_held && has_epoch ? chain(c,&peer,epoch,seen,alt,true) : FIPS_OK;
}
/* The held peer adopted a rekey answer sent on the msg1's own connection
 * (FRC-1201 Section 5.7): the peer set the held link up now. */
static fips_status adopted(context *c,fips_node_addr peer)
{
    const fips_settle_held *h=held(c->s,&peer); if (!h || SETTLE_FAULT(AdoptedKeepsDir)) return FIPS_OK;
    if (!fips_settle_link_turn(&c->s->links,h->link,FIPS_LINK_INBOUND)) return FIPS_OK;
    OUT(o,FIPS_SETTLE_OUT_TURNED); o->link=h->link; o->direction=FIPS_LINK_INBOUND; return FIPS_OK;
}
/* In the production rules a heard report cannot fail or emit an action.
 * Keep it separate so the per-frame path does not checkpoint entire arenas. */
static fips_status heard_report(context *c,const fips_settle_input *in)
{
    fips_settle_table_state *s=c->s; fips_settle_held *h=held(s,&in->data.heard.peer); if (!h) return FIPS_OK;
    if (!SETTLE_FAULT(CrossingWindowOutlivesFrame)) h->has_moved=false;
    uint8_t kind=in->data.heard.kind;
    if (kind!=FIPS_LINK_SessionDatagram && kind!=FIPS_LINK_PathProbe && kind!=FIPS_LINK_PathAck && kind!=FIPS_LINK_PathClose) {
        const fips_settle_link *r=fips_settle_link_get(&s->links,h->link); h->has_sending=false;
        if (r) for (size_t i=0;i<r->path_count;++i) if (pair_eq(&r->paths[i].pair,&in->data.heard.from)) { h->has_sending=true; h->sending=in->data.heard.from; break; }
    }
    bool unheard=!h->heard, framed=h->has_last; h->heard=true;
    h->last=SETTLE_FAULT(TouchKeepsHeardInstant) ? (h->has_last ? h->last : h->installed) : c->now; h->has_last=true;
    if (unheard || SETTLE_FAULT(FrameForgetsReplays)) fips_settle_gate_heard(&s->gates,&h->peer); else if (!framed) fips_settle_gate_framed(&s->gates,&h->peer);
    if (SETTLE_FAULT(HeardMovesPeer) && !pair_eq(&h->current,&in->data.heard.from)) { h->current=in->data.heard.from; return reset(c,h->peer,FIPS_SETTLE_TRANSITION_ROAM); }
    return FIPS_OK;
}
static fips_status run(context *c,const fips_settle_input *in)
{
    fips_settle_table_state *s=c->s;
    switch (in->kind) {
    case FIPS_SETTLE_IN_DIAL: case FIPS_SETTLE_IN_PUNCHED:
        if (in->kind==FIPS_SETTLE_IN_PUNCHED && SETTLE_FAULT(PunchedDropped)) return free_lease(c,in->data.dial.lease);
        return dial(c,&in->data.dial);
    case FIPS_SETTLE_IN_CONNECTING: {
        if (!SETTLE_FAULT(BarredConnecting) && fips_settle_gate_refuse_barred(&s->gates,&in->data.connecting.peer,c->now)) {
            fips_settle_source source=FIPS_SETTLE_SOURCE_DIAL;
            return reject(c,&in->data.connecting.peer,&source,FIPS_SETTLE_DENIAL_GATE,FIPS_SETTLE_GATE_BARRED);
        }
        uint64_t link; TRY(open_link(c,&in->data.connecting.to,FIPS_LINK_OUTBOUND,&link)); fips_settle_meta *m=meta(s,link);
        m->connecting=true; m->peer=in->data.connecting.peer; m->has_cap=in->data.connecting.has_cap; m->cap=in->data.connecting.cap;
        fips_settle_held *h=held(s,&m->peer); if (h) { m->has_held=true; m->held=h->link; }
        if (SETTLE_FAULT(ConnectingUnlinked)) { size_t n; TRY(fips_settle_link_retire(&s->links,link,s->storage.closes,s->storage.close_capacity,&n)); }
        OUT(o,FIPS_SETTLE_OUT_OPENED); o->link=link; return FIPS_OK;
    }
    case FIPS_SETTLE_IN_CONNECT_FAILED: return abandon(c,in->data.link);
    case FIPS_SETTLE_IN_ARRIVED: {
        const fips_settle_leg *leg=stored(c,&in->data.arrived.from,in->data.arrived.bytes);
        if (leg) return answer_stored(c,leg);
        return full(c) ? reject(c,NULL,NULL,FIPS_SETTLE_DENIAL_FULL,FIPS_SETTLE_GATE_ACCEPT) : FIPS_OK;
    }
    case FIPS_SETTLE_IN_MSG1: {
        const fips_settle_read *read=&in->data.msg1.read; const fips_settle_leg *leg=stored(c,&read->from,read->bytes); if (leg) return answer_stored(c,leg);
        fips_settle_refusal h1=remembered(c,read); /* C-local, before classification */
        if (h1!=FIPS_SETTLE_GATE_ACCEPT) return reject(c,&read->peer,NULL,FIPS_SETTLE_DENIAL_GATE,h1);
        if (SETTLE_FAULT(AnswerBeforeAdmit)) TRY(ask_answer(c,read,false,false,false));
        if (capped(c,&read->peer)) return reject(c,&read->peer,NULL,FIPS_SETTLE_DENIAL_CAP,FIPS_SETTLE_GATE_ACCEPT);
        fips_settle_held *h=held(s,&read->peer);
        if (h && !memcmp(h->epoch,read->epoch,8)) {
            fips_settle_placement place=fips_settle_place(&s->links,&read->from,h->link,expects,s);
            bool on_link=place.on_link;
            if (SETTLE_FAULT(AttributeByCurrent)) { const fips_settle_link *r=fips_settle_link_get(&s->links,h->link); on_link=r && ((!r->capable && pair_eq(&r->setup,&read->from)) || pair_eq(&h->current,&read->from)); if (r) for (size_t i=0;i<r->path_count;++i) if (pair_eq(&r->paths[i].pair,&read->from) && (r->paths[i].state!=FIPS_SETTLE_PROBING || SETTLE_FAULT(ProbingCounts))) on_link=true; }
            OUT(o,FIPS_SETTLE_OUT_REKEY); o->has_peer=true; o->peer=read->peer; o->on_link=on_link; o->reachable=in->data.msg1.reachable; o->heard=h->heard; return FIPS_OK;
        }
        return admit(c,h ? FIPS_SETTLE_SOURCE_RESTART : FIPS_SETTLE_SOURCE_NOT_HELD,read);
    }
    case FIPS_SETTLE_IN_REPLACE: return admit(c,FIPS_SETTLE_SOURCE_REPLACEMENT,&in->data.read);
    case FIPS_SETTLE_IN_STAGE_REPLACE: return stage_replace(c,&in->data.read);
    case FIPS_SETTLE_IN_REDIAL: return redial_read(c,&in->data.read);
    case FIPS_SETTLE_IN_LEG_HEARD: {
        if (SETTLE_FAULT(LegHeardIgnored)) return FIPS_OK;
        const fips_settle_meta *m=meta(s,in->data.leg_heard.link); fips_node_addr peer=m ? m->peer : (fips_node_addr){{0}};
        const fips_settle_held *h=m ? held(s,&peer) : NULL; uint8_t before[8]={0}; if (h) memcpy(before,h->epoch,8);
        TRY(leg_heard(c,in->data.leg_heard.link,&in->data.leg_heard.from,&in->data.leg_heard.seen));
        retire_epoch(c,&peer,h!=NULL,before); return FIPS_OK;
    }
    case FIPS_SETTLE_IN_HELLO: return hello(c,in->data.hello.link,in->data.hello.msg2,in->data.hello.lease);
    case FIPS_SETTLE_IN_ABANDON: {
        fips_settle_meta *m=meta(s,in->data.abandon.link); if (!m || !m->asked) return FIPS_OK;
        if (in->data.abandon.authorized && m->redial && !SETTLE_FAULT(AuthorizedRedialUnnoted) && !SETTLE_FAULT(RedialMemoryIgnored)) TRY(fips_settle_gate_redialed(&s->gates,m->peer,m->ephemeral,c->now,&c->table->params));
        return retire(c,m->link,true,false);
    }
    case FIPS_SETTLE_IN_MSG2: {
        const fips_settle_leg *leg=fips_settle_leg_get(&s->legs,in->data.msg2.link); fips_node_addr peer=leg && leg->has_peer ? leg->peer : (fips_node_addr){{0}};
        const fips_settle_held *h=leg && leg->has_peer ? held(s,&peer) : NULL; uint8_t before[8]={0}; if (h) memcpy(before,h->epoch,8);
        TRY(msg2(c,in->data.msg2.link,in->data.msg2.epoch,&in->data.msg2.from));
        retire_epoch(c,&peer,h!=NULL,before); return FIPS_OK;
    }
    case FIPS_SETTLE_IN_RESTARTED: case FIPS_SETTLE_IN_PEER_EPOCH: {
        if (in->kind==FIPS_SETTLE_IN_PEER_EPOCH && SETTLE_FAULT(EpochAtCutover)) return FIPS_OK;
        fips_settle_held *h=held(s,&in->data.epoch.peer); if (!h) return FIPS_OK;
        if (in->kind==FIPS_SETTLE_IN_RESTARTED) {
            fips_settle_ask a={.source=FIPS_SETTLE_SOURCE_REKEY_MSG2,.has_held=true,.held=liveness(h),.has_epoch=true}; memcpy(a.epoch,in->data.epoch.epoch,8); fips_settle_refusal refusal;
            TRY(fips_settle_gate(&s->gates,h->peer,&a,c->now,&c->table->params,&refusal));
            if (refusal!=FIPS_SETTLE_GATE_ACCEPT) return reject(c,&h->peer,&a.source,FIPS_SETTLE_DENIAL_GATE,refusal);
        }
        memcpy(h->epoch,in->data.epoch.epoch,8);
        return in->kind==FIPS_SETTLE_IN_RESTARTED ? reset(c,h->peer,FIPS_SETTLE_TRANSITION_RESTARTED) : FIPS_OK;
    }
    case FIPS_SETTLE_IN_ENDED: return remove_peer(c,in->data.peer,FIPS_SETTLE_WHY_ENDED);
    case FIPS_SETTLE_IN_ORPHANED: if (SETTLE_FAULT(OrphanedIgnored)) return FIPS_OK; return remove_peer(c,in->data.peer,FIPS_SETTLE_WHY_ORPHANED);
    case FIPS_SETTLE_IN_DISCONNECT: return remove_peer(c,in->data.peer,FIPS_SETTLE_WHY_DISCONNECT);
    case FIPS_SETTLE_IN_DEAD: return remove_peer(c,in->data.peer,FIPS_SETTLE_WHY_DEAD);
    case FIPS_SETTLE_IN_ADMIN: return admin(c,in->data.peer);
    case FIPS_SETTLE_IN_UNBAR: (void)fips_settle_gate_unbar(&s->gates,&in->data.peer,c->now); return FIPS_OK;
    case FIPS_SETTLE_IN_ADOPTED: return adopted(c,in->data.peer);
    case FIPS_SETTLE_IN_HEARD: return heard_report(c,in);
    case FIPS_SETTLE_IN_SENT: return sent(c,in->data.link);
    case FIPS_SETTLE_IN_SEND_FAILED: {
        const fips_settle_leg *leg=fips_settle_leg_get(&s->legs,in->data.link);
        if (leg && !leg->answer) fips_settle_leg_unsent(&s->legs,in->data.link,c->now,&c->table->params);
        else { if (SETTLE_FAULT(SendFailedDropsLeg)) return abandon(c,in->data.link); fips_settle_meta *m=meta(s,in->data.link); if (m && m->answered) m->replaces=false; }
        return FIPS_OK;
    }
    case FIPS_SETTLE_IN_UNSENDABLE: {
        const fips_settle_leg *leg=fips_settle_leg_get(&s->legs,in->data.link); if (!leg || !leg->answer) return FIPS_OK;
        fips_settle_leg_owned gone; if (!fips_settle_leg_take_owned(&s->legs,in->data.link,&gone)) return FIPS_OK;
        fips_settle_meta *m=meta(s,in->data.link); meta_head saved=m ? head(m) : (meta_head){0};
        uncross(s,in->data.link); TRY(free_lease(c,&gone.lease)); TRY(retire(c,in->data.link,true,!SETTLE_FAULT(UnsendableCloses)));
        if (m && saved.pending_redial && SETTLE_FAULT(UnsendableKeepsRedial)) retain_redial(m,&saved);
        if (SETTLE_FAULT(CooldownOnDenial)) cool(c,&saved); /* production: a denial starts no cooldown */
        return FIPS_OK;
    }
    case FIPS_SETTLE_IN_MOVED: {
        if (SETTLE_FAULT(PathMoveIgnored)) return FIPS_OK;
        if (SETTLE_FAULT(MovedLeavesEntry)) TRY(fips_settle_link_path(&s->links,in->data.moved.link,&in->data.moved.to,FIPS_SETTLE_LIVE));
        else TRY(fips_settle_link_moved(&s->links,in->data.moved.link,&in->data.moved.from,&in->data.moved.to));
        if (SETTLE_FAULT(HeardMovesPeer)) return FIPS_OK;
        for (size_t i=0;i<s->storage.capacity;++i) {
            fips_settle_held *h=&s->storage.held[i]; if (!h->active || h->link!=in->data.moved.link || !pair_eq(&h->current,&in->data.moved.from)) continue;
            h->current=in->data.moved.to; return in->data.moved.roam || SETTLE_FAULT(FollowResets) ? reset(c,h->peer,FIPS_SETTLE_TRANSITION_ROAM) : FIPS_OK;
        }
        return FIPS_OK;
    }
    case FIPS_SETTLE_IN_SWITCHED: {
        if (SETTLE_FAULT(SwitchIgnored)) return FIPS_OK;
        TRY(fips_settle_link_path(&s->links,in->data.switched.link,&in->data.switched.to,SETTLE_FAULT(SwitchWritesLive) ? FIPS_SETTLE_LIVE : in->data.switched.proven));
        if (SETTLE_FAULT(SwitchLeavesPeer)) return FIPS_OK;
        for (size_t i=0;i<s->storage.capacity;++i) if (s->storage.held[i].active && s->storage.held[i].link==in->data.switched.link) { s->storage.held[i].current=in->data.switched.to; break; }
        return FIPS_OK;
    }
    case FIPS_SETTLE_IN_RELEASED: {
        size_t offset=s->close_count,n;
        TRY(fips_settle_link_release(&s->links,in->data.released.link,&in->data.released.pair,in->data.released.keep,s->storage.closes ? s->storage.closes+offset : NULL,s->storage.close_capacity-offset,&n));
        if (SETTLE_FAULT(ReleaseKeepsPair)) TRY(fips_settle_link_path(&s->links,in->data.released.link,&in->data.released.pair,FIPS_SETTLE_LIVE));
        s->close_count+=n; OUT(o,FIPS_SETTLE_OUT_RELEASE); o->link=in->data.released.link; o->close_offset=offset; o->close_count=n; return FIPS_OK;
    }
    case FIPS_SETTLE_IN_CAPABLE: fips_settle_link_capable(&s->links,in->data.link); return FIPS_OK;
    case FIPS_SETTLE_IN_STATE: if (SETTLE_FAULT(StateIgnored)) return FIPS_OK; return fips_settle_link_path(&s->links,in->data.state.link,&in->data.state.pair,in->data.state.proven);
    }
    return FIPS_ERR_RANGE;
}
static bool storage_valid(const fips_settle_table_storage *s)
{
    size_t n=s->capacity;
    return n<=SIZE_MAX/sizeof(*s->links) && n<=SIZE_MAX/sizeof(*s->legs) &&
        n<=SIZE_MAX/sizeof(*s->meta) && n<=SIZE_MAX/sizeof(*s->held) &&
        (!n || s->paths_per_link<=SIZE_MAX/sizeof(*s->paths)/n) &&
        s->gate_capacity<=SIZE_MAX/sizeof(*s->memory) && s->output_capacity<=SIZE_MAX/sizeof(*s->outputs) &&
        s->close_capacity<=SIZE_MAX/sizeof(*s->closes);
}
fips_status fips_settle_table_init(fips_settle_table *t,fips_node_addr me,const fips_settle_params *p,const fips_settle_table_storage storage[2])
{
    if (!storage_valid(&storage[0]) || !storage_valid(&storage[1]) || p->replays>FIPS_SETTLE_GATE_EPHEMERALS_MAX ||
        !p->counted || p->counted>FIPS_SETTLE_GATE_EPHEMERALS_MAX || p->loops>=FIPS_SETTLE_GATE_CHAIN_MAX ||
        p->flips>=FIPS_SETTLE_GATE_CHAIN_MAX) return FIPS_ERR_RANGE;
    const fips_settle_table_storage *a=&storage[0], *b=&storage[1];
    if (a->capacity!=b->capacity || a->paths_per_link!=b->paths_per_link || a->gate_capacity!=b->gate_capacity ||
        a->output_capacity!=b->output_capacity || a->close_capacity!=b->close_capacity) return FIPS_ERR_RANGE;
    fips_settle_table value={.me=me,.params=*p};
    for (unsigned i=0;i<2;++i) {
        fips_settle_table_state *s=&value.states[i]; s->storage=storage[i];
        TRY(fips_settle_links_init(&s->links,s->storage.links,s->storage.capacity,s->storage.paths,s->storage.paths_per_link));
        fips_settle_legs_init(&s->legs,s->storage.legs,s->storage.capacity);
        TRY(fips_settle_gates_init(&s->gates,s->storage.memory,s->storage.gate_capacity));
        if (s->storage.capacity) { memset(s->storage.meta,0,s->storage.capacity*sizeof(*s->storage.meta)); memset(s->storage.held,0,s->storage.capacity*sizeof(*s->storage.held)); }
    }
    *t=value; return FIPS_OK;
}
static bool owners_drained(const fips_settle_table_state *s)
{
    for (size_t i=0;i<s->output_count;++i) if (s->storage.outputs[i].lease.live) return false;
    return true;
}
static fips_status begin(fips_settle_table *t,fips_instant now,context *c)
{
    fips_settle_table_state *a=current(t), *b=&t->states[t->active^1u];
    if (t->staged || !owners_drained(a)) return FIPS_ERR_RANGE;
    size_t n=a->storage.capacity;
    if (n) {
        memcpy(b->storage.links,a->storage.links,n*sizeof(*a->storage.links));
        memcpy(b->storage.legs,a->storage.legs,n*sizeof(*a->storage.legs));
        memcpy(b->storage.meta,a->storage.meta,n*sizeof(*a->storage.meta));
        memcpy(b->storage.held,a->storage.held,n*sizeof(*a->storage.held));
        if (a->storage.paths_per_link) memcpy(b->storage.paths,a->storage.paths,n*a->storage.paths_per_link*sizeof(*a->storage.paths));
        for (size_t i=0;i<n;++i) b->storage.links[i].paths=b->storage.paths_per_link ? b->storage.paths+i*b->storage.paths_per_link : NULL;
    }
    if (a->storage.gate_capacity) memcpy(b->storage.memory,a->storage.memory,a->storage.gate_capacity*sizeof(*a->storage.memory));
    if (!SETTLE_FAULT(RetiredSkipsCheckpoint)) b->retired=a->retired;
    b->links.next=a->links.next; b->output_count=0; b->close_count=0;
    *c=(context){.table=t,.s=b,.now=now}; return FIPS_OK;
}
static void commit(fips_settle_table *t) { t->active^=1u; }
static bool pair_valid(const fips_settle_pair *p) { return p->addr.len<=FIPS_TRANSPORT_ADDR_CAPACITY; }
static bool read_valid(const fips_settle_read *r) { return r->bytes.length<=FIPS_SETTLE_MESSAGE_CAPACITY && pair_valid(&r->from); }
static bool input_valid(const fips_settle_input *i)
{
    switch (i->kind) {
    case FIPS_SETTLE_IN_DIAL: case FIPS_SETTLE_IN_PUNCHED: return i->data.dial.msg1.length<=FIPS_SETTLE_MESSAGE_CAPACITY && pair_valid(&i->data.dial.to) && i->data.dial.lease && i->data.dial.lease->live;
    case FIPS_SETTLE_IN_HELLO: return i->data.hello.msg2.length<=FIPS_SETTLE_MESSAGE_CAPACITY && i->data.hello.lease && i->data.hello.lease->live;
    case FIPS_SETTLE_IN_MSG1: return read_valid(&i->data.msg1.read);
    case FIPS_SETTLE_IN_REPLACE: case FIPS_SETTLE_IN_REDIAL: case FIPS_SETTLE_IN_STAGE_REPLACE: return read_valid(&i->data.read);
    case FIPS_SETTLE_IN_ARRIVED: return pair_valid(&i->data.arrived.from) && i->data.arrived.bytes.length<=FIPS_SETTLE_MESSAGE_CAPACITY;
    case FIPS_SETTLE_IN_CONNECTING: return pair_valid(&i->data.connecting.to);
    case FIPS_SETTLE_IN_LEG_HEARD: return pair_valid(&i->data.leg_heard.from);
    case FIPS_SETTLE_IN_MSG2: return pair_valid(&i->data.msg2.from);
    case FIPS_SETTLE_IN_HEARD: return pair_valid(&i->data.heard.from);
    case FIPS_SETTLE_IN_MOVED: return pair_valid(&i->data.moved.from) && pair_valid(&i->data.moved.to);
    case FIPS_SETTLE_IN_SWITCHED: return pair_valid(&i->data.switched.to) && (unsigned)i->data.switched.proven<=FIPS_SETTLE_PROBING;
    case FIPS_SETTLE_IN_RELEASED: return pair_valid(&i->data.released.pair);
    case FIPS_SETTLE_IN_STATE: return pair_valid(&i->data.state.pair) && (unsigned)i->data.state.proven<=FIPS_SETTLE_PROBING;
    case FIPS_SETTLE_IN_CONNECT_FAILED: case FIPS_SETTLE_IN_ABANDON: case FIPS_SETTLE_IN_RESTARTED:
    case FIPS_SETTLE_IN_PEER_EPOCH: case FIPS_SETTLE_IN_ENDED: case FIPS_SETTLE_IN_ORPHANED:
    case FIPS_SETTLE_IN_DISCONNECT: case FIPS_SETTLE_IN_DEAD: case FIPS_SETTLE_IN_ADMIN:
    case FIPS_SETTLE_IN_SENT: case FIPS_SETTLE_IN_SEND_FAILED: case FIPS_SETTLE_IN_UNSENDABLE: case FIPS_SETTLE_IN_CAPABLE:
    case FIPS_SETTLE_IN_UNBAR: case FIPS_SETTLE_IN_ADOPTED: return true;
    }
    return false;
}
fips_status fips_settle_table_step(fips_settle_table *t,const fips_settle_input *input,fips_instant now)
{
    if (!input_valid(input)) return FIPS_ERR_RANGE;
    if (input->kind==FIPS_SETTLE_IN_HEARD && !SETTLE_FAULT(HeardMovesPeer)) {
        fips_settle_table_state *s=current(t); if (t->staged || !owners_drained(s)) return FIPS_ERR_RANGE;
        context c={.table=t,.s=s,.now=now}; (void)heard_report(&c,input);
        s->output_count=0; s->close_count=0; return FIPS_OK;
    }
    context c; TRY(begin(t,now,&c)); fips_settle_input in=*input; fips_rekey_index_lease *owner=NULL, local={0};
    if (in.kind==FIPS_SETTLE_IN_DIAL || in.kind==FIPS_SETTLE_IN_PUNCHED) { owner=in.data.dial.lease; local=*owner; in.data.dial.lease=&local; }
    if (in.kind==FIPS_SETTLE_IN_HELLO) { owner=in.data.hello.lease; local=*owner; in.data.hello.lease=&local; }
    TRY(run(&c,&in)); commit(t); if (owner && !local.live) *owner=(fips_rekey_index_lease){0}; return FIPS_OK;
}
fips_status fips_settle_table_stage(fips_settle_table *t,const fips_settle_input *input,fips_instant now)
{
    if (t->staged || !input_valid(input)) return FIPS_ERR_RANGE;
    context c; TRY(begin(t,now,&c)); fips_settle_input in=*input; fips_rekey_index_lease *owner=NULL, local={0};
    if (in.kind==FIPS_SETTLE_IN_DIAL || in.kind==FIPS_SETTLE_IN_PUNCHED) { owner=in.data.dial.lease; local=*owner; in.data.dial.lease=&local; }
    if (in.kind==FIPS_SETTLE_IN_HELLO) { owner=in.data.hello.lease; local=*owner; in.data.hello.lease=&local; }
    TRY(run(&c,&in));
    t->staged=true; t->staged_owner=owner; t->staged_lease=local; return FIPS_OK;
}
fips_settle_outputs fips_settle_table_staged_outputs(const fips_settle_table *t)
{
    if (!t->staged) return (fips_settle_outputs){0};
    const fips_settle_table_state *s=&t->states[t->active^1u];
    return (fips_settle_outputs){.items=s->storage.outputs,.count=s->output_count,.closes=s->storage.closes,.close_count=s->close_count};
}
const fips_settle_held *fips_settle_table_staged_held(const fips_settle_table *t,const fips_node_addr *peer)
{ return t->staged ? held((fips_settle_table_state *)&t->states[t->active^1u],peer) : NULL; }
fips_status fips_settle_table_commit(fips_settle_table *t)
{
    if (!t->staged) return FIPS_ERR_RANGE;
    commit(t); if (t->staged_owner && !t->staged_lease.live) *t->staged_owner=(fips_rekey_index_lease){0};
    t->staged=false; t->staged_owner=NULL; t->staged_lease=(fips_rekey_index_lease){0}; return FIPS_OK;
}
fips_status fips_settle_table_abort(fips_settle_table *t)
{
    if (!t->staged) return FIPS_ERR_RANGE;
    t->staged=false; t->staged_owner=NULL; t->staged_lease=(fips_rekey_index_lease){0}; return FIPS_OK;
}
static bool timer_due(fips_instant at,fips_instant now)
{
    if (SETTLE_FAULT(PollAhead)) { fips_instant ahead; if (now.ops->checked_add(now,(fips_duration){0,1000000},&ahead)!=FIPS_OK) return true; now=ahead; }
    return at.ops->compare(at,now)<=0;
}
static fips_settle_leg *first_leg(fips_settle_legs *legs,bool timed,fips_instant now,const uint64_t *only)
{
    fips_settle_leg *best=NULL;
    for (size_t i=0;i<legs->capacity;++i) {
        fips_settle_leg *l=&legs->slots[i]; if (!l->active || (only && l->link!=*only)) continue;
        if (timed && (SETTLE_FAULT(LegNeverReaped) || !timer_due(l->deadline,now))) continue;
        if (!best || l->link<best->link) best=l;
    }
    return best;
}
static fips_status reap(context *c,const uint64_t *only)
{
    fips_settle_leg *found;
    while ((found=first_leg(&c->s->legs,true,c->now,only))!=NULL) {
        uint64_t link=found->link; fips_settle_leg_owned leg; (void)fips_settle_leg_take_owned(&c->s->legs,link,&leg);
        fips_settle_meta *m=meta(c->s,link); meta_head saved=m ? head(m) : (meta_head){0};
        uncross(c->s,link); TRY(free_lease(c,&leg.lease)); TRY(retire(c,link,true,false));
        if (m && saved.pending_redial && SETTLE_FAULT(RedialLegKept)) retain_redial(m,&saved);
        cool(c,&saved);
    }
    return FIPS_OK;
}
fips_status fips_settle_table_poll(fips_settle_table *t,fips_instant now)
{
    context c; TRY(begin(t,now,&c)); TRY(reap(&c,NULL));
    /* Reaps precede resends; both groups are sorted by link number. */
    uint64_t previous=0; bool first=true;
    for (;;) {
        const fips_settle_leg *best=NULL;
        for (size_t i=0;i<c.s->legs.capacity;++i) {
            const fips_settle_leg *l=&c.s->legs.slots[i];
            if (!l->active || (!first && l->link<=previous) || !(l->retry || (l->has_next && timer_due(l->next,now)))) continue;
            if (!best || l->link<best->link) best=l;
        }
        if (!best) break;
        previous=best->link; first=false;
        context *cp=&c; fips_settle_output *o=emit(cp,FIPS_SETTLE_OUT_RESEND); if (!o) return FIPS_ERR_RANGE;
        o->link=best->link; o->length=best->msg1_len; if (o->length) memcpy(o->bytes,best->msg1,o->length);
        if (SETTLE_FAULT(ResendFresh)) { if (o->length==sizeof(o->bytes)) return FIPS_ERR_RANGE; o->bytes[o->length++]=0; }
    }
    commit(t); return FIPS_OK;
}
fips_status fips_settle_table_reap_leg(fips_settle_table *t,uint64_t link,fips_instant now)
{ context c; TRY(begin(t,now,&c)); TRY(reap(&c,&link)); commit(t); return FIPS_OK; }
fips_status fips_settle_table_close(fips_settle_table *t,fips_instant now)
{
    context c; TRY(begin(t,now,&c)); fips_settle_leg *found; bool first_lease=true;
    while ((found=first_leg(&c.s->legs,false,now,NULL))!=NULL) {
        uint64_t link=found->link; fips_settle_leg_owned leg; (void)fips_settle_leg_take_owned(&c.s->legs,link,&leg);
        if (first_lease && SETTLE_FAULT(LeaseKept)) fips_rekey_index_lease_drop(&leg.lease); else TRY(free_lease(&c,&leg.lease));
        first_lease=false; TRY(retire(&c,link,false,false));
    }
    for (size_t i=0;i<c.s->storage.capacity;++i) { fips_settle_meta *m=&c.s->storage.meta[i]; if (m->active && m->pending_redial) { m->pending_redial=false; if (!m->asked && !m->answered && !m->connecting) memset(m,0,sizeof(*m)); } }
    for (unsigned pass=0;pass<2;++pass) for (;;) {
        fips_settle_meta *best=NULL;
        for (size_t i=0;i<c.s->storage.capacity;++i) {
            fips_settle_meta *m=&c.s->storage.meta[i];
            if (m->active && (pass==0 ? m->connecting : m->asked) && (!best || m->link<best->link)) best=m;
        }
        if (!best) break;
        TRY(retire(&c,best->link,false,false));
    }
    if (c.s->close_count) {
        fips_settle_output *o=emit(&c,FIPS_SETTLE_OUT_CLOSE); if (!o) return FIPS_ERR_RANGE;
        o->close_count=c.s->close_count;
    }
    for (;;) {
        fips_settle_held *best=NULL;
        for (size_t i=0;i<c.s->storage.capacity;++i) {
            fips_settle_held *h=&c.s->storage.held[i];
            if (h->active && (!best || memcmp(h->peer.bytes,best->peer.bytes,16)<0)) best=h;
        }
        if (!best) break;
        TRY(remove_peer(&c,best->peer,FIPS_SETTLE_WHY_CLOSED));
    }
    commit(t); return FIPS_OK;
}
fips_settle_outputs fips_settle_table_outputs(fips_settle_table *t)
{
    fips_settle_table_state *s=current(t); return (fips_settle_outputs){.items=s->storage.outputs,.count=s->output_count,.closes=s->storage.closes,.close_count=s->close_count};
}
const fips_settle_held *fips_settle_table_held(const fips_settle_table *t,const fips_node_addr *peer) { return held(current(t),peer); }
const fips_settle_links *fips_settle_table_links(const fips_settle_table *t) { return &current(t)->links; }
const fips_settle_legs *fips_settle_table_legs(const fips_settle_table *t) { return &current(t)->legs; }
const fips_settle_gates *fips_settle_table_gates(const fips_settle_table *t) { return &current(t)->gates; }
const fips_settle_retirements *fips_settle_table_retirements(const fips_settle_table *t) { return &current(t)->retired; }
bool fips_settle_table_redialing(const fips_settle_table *t,const fips_node_addr *peer,uint64_t *link)
{ fips_settle_meta *m=redial(current(t),peer); if (!m) return false; *link=m->link; return true; }
bool fips_settle_table_next_wake(const fips_settle_table *t,fips_instant *out) { return fips_settle_legs_next_wake(&current(t)->legs,out); }
bool fips_settle_table_count_refused(fips_settle_table *t,const fips_node_addr *peer,uint32_t *out)
{ return !t->staged && fips_settle_gate_count_refused(&current(t)->gates,peer,out); }
uint32_t fips_settle_table_take_refused(fips_settle_table *t,const fips_node_addr *peer)
{ return t->staged ? 0 : fips_settle_gate_take_refused(&current(t)->gates,peer); }
fips_status fips_settle_table_open_link(fips_settle_table *t,const fips_settle_pair *setup,fips_link_direction direction,uint64_t *link)
{
    context c; TRY(begin(t,(fips_instant){0},&c)); uint64_t value; TRY(open_link(&c,setup,direction,&value)); commit(t); *link=value; return FIPS_OK;
}
fips_status fips_settle_table_drop_leg(fips_settle_table *t,uint64_t link,bool *found,fips_rekey_index_lease *lease)
{
    context c; TRY(begin(t,(fips_instant){0},&c)); fips_settle_leg_owned leg; bool got=fips_settle_leg_take_owned(&c.s->legs,link,&leg);
    if (got) { clear_meta(c.s,link); uncross(c.s,link); }
    commit(t); *found=got; if (got) *lease=leg.lease; return FIPS_OK;
}
fips_status fips_settle_table_unadopt(fips_settle_table *t,const fips_node_addr *peer,bool *found,fips_settle_held *out)
{
    context c; TRY(begin(t,(fips_instant){0},&c)); fips_settle_held *h=held(c.s,peer), value={0}; bool got=h!=NULL;
    if (h) { value=*h; memset(h,0,sizeof(*h)); }
    commit(t); *found=got; if (got) *out=value; return FIPS_OK;
}
#ifdef FIPS_TEST_HOOKS
static fips_status answer_leg(context *c,uint64_t link,fips_settle_leg_owned *leg)
{ if (!fips_settle_leg_take_owned(&c->s->legs,link,leg)) return FIPS_ERR_RANGE; clear_meta(c->s,link); uncross(c->s,link); return FIPS_OK; }
fips_status fips_settle_table_hold_answer(fips_settle_table *t,fips_node_addr peer,uint64_t link,const fips_settle_pair *pair,
    const uint8_t epoch[8],const uint8_t ephemeral[32],fips_instant now)
{
    context cx, *c=&cx; TRY(begin(t,now,c)); fips_settle_leg_owned leg; TRY(answer_leg(c,link,&leg));
    fips_settle_held *h=held(c->s,&peer);
    if (h) { uint64_t on=h->link; TRY(seat(c,peer,on,pair,epoch,ephemeral)); TRY(rehold(c,peer,on,pair,&leg.lease)); }
    else TRY(free_lease(c,&leg.lease));
    TRY(retire(c,link,true,true)); commit(t); return FIPS_OK;
}
fips_status fips_settle_table_move_answer(fips_settle_table *t,fips_node_addr peer,uint64_t link,const fips_settle_pair *pair,
    const uint8_t epoch[8],const uint8_t ephemeral[32],fips_instant now)
{
    context cx, *c=&cx; TRY(begin(t,now,c)); fips_settle_leg_owned leg; TRY(answer_leg(c,link,&leg));
    fips_settle_held *h=held(c->s,&peer);
    if (!h) { TRY(free_lease(c,&leg.lease)); TRY(retire(c,link,true,true)); commit(t); return FIPS_OK; }
    uint64_t old=h->link; fips_settle_liveness live=liveness(h);
    fips_settle_link_hold(&c->s->links,link,(fips_settle_holder){.peer=true,.identity=peer});
    TRY(seat(c,peer,link,pair,epoch,ephemeral)); relive(held(c->s,&peer),live);
    OUT(o,FIPS_SETTLE_OUT_INSTALL); o->has_peer=true; o->peer=peer; o->link=link; o->pair=*pair; o->build=FIPS_SETTLE_BUILD_FROM_CARRY;
    o->lease=leg.lease; leg.lease=(fips_rekey_index_lease){0};
    TRY(reset(c,peer,FIPS_SETTLE_TRANSITION_MOVE)); TRY(retire(c,old,true,false)); commit(t); return FIPS_OK;
}
#endif
