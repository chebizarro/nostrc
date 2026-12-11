#include <fips/proto/settle/gates.h>
#include <fips/proto/settle/faults.h>
#include <string.h>

_Static_assert(FIPS_SETTLE_GATE_EPHEMERALS_MAX >= FIPS_SETTLE_DEFAULT_REPLAYS,
               "gate arena holds upstream default replay memory");
_Static_assert(FIPS_SETTLE_GATE_EPHEMERALS_MAX >= FIPS_SETTLE_DEFAULT_COUNTED,
               "gate arena holds upstream default counted sessions");
static bool same(const fips_node_addr *a, const fips_node_addr *b) { return memcmp(a->bytes,b->bytes,16)==0; }
static int cmp(fips_instant a, fips_instant b) { return a.ops->compare(a,b); }
static int dcmp(fips_duration a, fips_duration b)
{ return a.secs!=b.secs ? (a.secs>b.secs ? 1 : -1) : a.nanos!=b.nanos ? (a.nanos>b.nanos ? 1 : -1) : 0; }
static bool recent(fips_instant at, fips_instant now, const fips_settle_params *p)
{ return dcmp(now.ops->saturating_duration_since(now,at),p->interval)<0; }
static fips_settle_memory *find(const fips_settle_gates *g, const fips_node_addr *peer)
{
    for (size_t i=0;i<g->capacity;++i) if (g->slots[i].active && same(&g->slots[i].peer,peer)) return &g->slots[i];
    return NULL;
}
const fips_settle_memory *fips_settle_gate_get(const fips_settle_gates *g, const fips_node_addr *peer) { return find(g,peer); }
fips_status fips_settle_gates_init(fips_settle_gates *g, fips_settle_memory *slots, size_t capacity)
{
    if (capacity>SIZE_MAX/sizeof(*slots)) return FIPS_ERR_RANGE;
    if (capacity) memset(slots,0,capacity*sizeof(*slots));
    *g=(fips_settle_gates){.slots=slots,.capacity=capacity}; return FIPS_OK;
}
static bool valid(const fips_settle_params *p)
{
    return p->replays<=FIPS_SETTLE_GATE_EPHEMERALS_MAX && p->counted>0 && p->counted<=FIPS_SETTLE_GATE_EPHEMERALS_MAX &&
        p->loops<FIPS_SETTLE_GATE_CHAIN_MAX && p->flips<FIPS_SETTLE_GATE_CHAIN_MAX;
}
static bool expired(const fips_settle_silence *r, fips_instant now, const fips_settle_params *p)
{ return cmp(now,settle_deadline(r->has_until ? r->until : r->last,p->horizon))>=0; }
static bool bar_expired(const fips_settle_bar *b, fips_instant now, const fips_settle_params *p)
{ return cmp(now,settle_deadline(b->has_until ? b->until : b->last,p->barhorizon))>=0; }
/* Upstream barring(): a bar refuses while it runs. */
static bool barring(const fips_settle_bar *b, fips_instant now)
{ return b->present && b->has_until && (cmp(b->until,now)>0 || SETTLE_FAULT(BarNeverLapses)); }
/* Upstream Chain::joins: a swap close enough to the last one joins it. */
static bool joins(const fips_settle_chain *c, fips_instant now, const fips_settle_params *p)
{
    if (SETTLE_FAULT(LoopWindowUnbounded)) return true;
    return c->present && c->count && dcmp(now.ops->saturating_duration_since(now,c->at[c->count-1]),p->loopwindow)<=0;
}
static bool live(const fips_settle_memory *m, fips_instant now, fips_instant memory, const fips_settle_params *p)
{
    if (SETTLE_FAULT(MemoryNeverDropped)) return true;
    if (m->has_stamp && recent(m->stamp,now,p)) return true;
    for (size_t i=0;i<m->replay_count;++i) if (recent(m->replays[i].at,memory,p)) return true;
    for (size_t i=0;i<m->redial_count;++i) if (!SETTLE_FAULT(RedialMemoryLapses) && recent(m->redials[i].at,memory,p)) return true;
    if (m->silence.present && !expired(&m->silence,now,p)) return true;
    if ((m->chain.present && joins(&m->chain,now,p)) || (m->flips.present && joins(&m->flips,now,p))) return true;
    return m->bar.present && (barring(&m->bar,now) || !bar_expired(&m->bar,now,p));
}
/* Upstream Memory::idle: nothing is held at any age. */
static bool idle(const fips_settle_memory *m)
{
    return !m->has_stamp && !m->replay_count && !m->silence.present &&
        (!m->redial_count || SETTLE_FAULT(RedialMemoryLapses)) &&
        !m->chain.present && !m->flips.present && !m->bar.present;
}
static void drop_idle(fips_settle_memory *m)
{ if (idle(m) && !SETTLE_FAULT(MemoryNeverDropped)) memset(m,0,sizeof(*m)); }
static size_t prune(fips_settle_remembered *entries, size_t count, fips_instant now, const fips_settle_params *p)
{
    size_t n=0;
    for (size_t i=0;i<count;++i) if (recent(entries[i].at,now,p)) entries[n++]=entries[i];
    return n;
}
/* Capacity is checked against the post-lapse view before any state is changed. */
static bool room(const fips_settle_gates *g, const fips_node_addr *peer,
    fips_instant now, fips_instant memory, const fips_settle_params *p)
{
    if (find(g,peer)) return true;
    for (size_t i=0;i<g->capacity;++i)
        if (!g->slots[i].active || !live(&g->slots[i],now,memory,p)) return true;
    return false;
}
static void lapse(fips_settle_gates *g, fips_instant now, fips_instant memory, const fips_settle_params *p)
{
    if (SETTLE_FAULT(MemoryNeverDropped)) return;
    for (size_t i=0;i<g->capacity;++i) {
        fips_settle_memory *m=&g->slots[i]; if (!m->active) continue;
        m->replay_count=prune(m->replays,m->replay_count,memory,p);
        if (!live(m,now,memory,p)) memset(m,0,sizeof(*m));
    }
}
static fips_settle_memory *entry(fips_settle_gates *g, fips_node_addr peer)
{
    fips_settle_memory *m=find(g,&peer); if (m) return m;
    for (size_t i=0;i<g->capacity;++i) if (!g->slots[i].active) {
        m=&g->slots[i]; *m=(fips_settle_memory){.active=true,.peer=peer}; return m;
    }
    return NULL;
}
static bool silencing(const fips_settle_memory *m, const uint8_t *epoch, fips_instant now)
{
    const fips_settle_silence *r=&m->silence;
    return r->present && r->has_until && cmp(r->until,now)>0 &&
        !(epoch && r->has_epoch && memcmp(epoch,r->epoch,8));
}
/* Upstream Memory::judge: the replay memory, floors and dampener. */
static fips_settle_refusal judge(const fips_settle_memory *m, const fips_settle_ask *a,
    fips_instant now, fips_instant memory, const fips_settle_params *p)
{
    fips_settle_refusal r=FIPS_SETTLE_GATE_ACCEPT;
    if (a->source<=FIPS_SETTLE_SOURCE_REDIAL && !a->held.heard && a->has_ephemeral) {
        size_t n=0;
        if (m) for (size_t i=0;i<m->replay_count;++i) {
            if (!recent(m->replays[i].at,memory,p)) continue;
            if (!SETTLE_FAULT(ReplaySeenIgnored) && !memcmp(m->replays[i].ephemeral,a->ephemeral,32)) return FIPS_SETTLE_GATE_REPLAYED;
            ++n;
        }
        if (!SETTLE_FAULT(ReplayUnbounded) && n>=p->replays) return FIPS_SETTLE_GATE_REPLAY_FULL;
    }
    fips_instant from=a->held.heard && a->held.has_last && !SETTLE_FAULT(HeardFromInstall) ? a->held.last : a->held.installed;
    fips_duration floor=a->held.heard ? p->interval : p->unheard;
    int age=dcmp(now.ops->saturating_duration_since(now,from),floor);
    bool young=age<0 || (!a->held.heard && SETTLE_FAULT(UnheardInclusive) && age==0);
    if (a->held.heard && !a->held.has_last && SETTLE_FAULT(HeardNeedsFrame)) young=false;
    if (young) r=a->held.heard ? FIPS_SETTLE_GATE_HEARD : FIPS_SETTLE_GATE_UNHEARD;
    else if (m && m->has_stamp && recent(m->stamp,now,p)) r=FIPS_SETTLE_GATE_DAMPENED;
    return r;
}
/* Upstream Memory::remembered: the redial memory's refusal of the ephemeral. */
static fips_settle_refusal remembered(const fips_settle_memory *m, const fips_settle_ask *a,
    fips_instant memory, const fips_settle_params *p)
{
    if (!a->has_ephemeral) return FIPS_SETTLE_GATE_ACCEPT;
    size_t n=0; bool seen=false;
    if (m) for (size_t i=0;i<m->redial_count;++i) {
        if (!recent(m->redials[i].at,memory,p)) continue;
        ++n;
        if (!memcmp(m->redials[i].ephemeral,a->ephemeral,32)) seen=true;
    }
    return seen || n>=p->replays ? FIPS_SETTLE_GATE_REDIALED : FIPS_SETTLE_GATE_ACCEPT;
}
/* The bar check every source meets first, after the lapse (BarredAdmitted
 * skips it). The refusal is counted on the bar: no new slot is needed. */
static bool barred_now(const fips_settle_memory *m, fips_instant now)
{ return m && !SETTLE_FAULT(BarredAdmitted) && barring(&m->bar,now); }
static void count_bar(fips_settle_gates *g, const fips_node_addr *peer)
{ fips_settle_memory *m=find(g,peer); if (m && m->bar.refused<UINT32_MAX) ++m->bar.refused; }
fips_status fips_settle_gate(fips_settle_gates *g, fips_node_addr peer,
    const fips_settle_ask *a, fips_instant now, const fips_settle_params *p, fips_settle_refusal *out)
{
    if (!valid(p) || (unsigned)a->source>FIPS_SETTLE_SOURCE_DIAL) return FIPS_ERR_RANGE;
    fips_instant memory=a->has_memory ? a->memory : now;
    const fips_settle_memory *m=find(g,&peer);
    if (m && !live(m,now,memory,p)) m=NULL;
    fips_settle_refusal r=FIPS_SETTLE_GATE_ACCEPT;
    bool stamp=false, bar=barred_now(m,now);
    if (bar) r=FIPS_SETTLE_GATE_BARRED;
    else if (m && (a->source==FIPS_SETTLE_SOURCE_NOT_HELD || a->source==FIPS_SETTLE_SOURCE_REPLACEMENT ||
        a->source==FIPS_SETTLE_SOURCE_REDIAL) && silencing(m,a->has_epoch ? a->epoch : NULL,now)) r=FIPS_SETTLE_GATE_SILENT;
    else if (a->source!=FIPS_SETTLE_SOURCE_NOT_HELD && a->has_held) {
        if (a->source==FIPS_SETTLE_SOURCE_REDIAL) {
            if (!SETTLE_FAULT(RedialUngated)) {
                r=remembered(m,a,memory,p);
                if (r==FIPS_SETTLE_GATE_ACCEPT && SETTLE_FAULT(RedialHeardFloored) && a->held.heard && recent(a->held.has_last ? a->held.last : a->held.installed,now,p)) r=FIPS_SETTLE_GATE_HEARD;
                if (r==FIPS_SETTLE_GATE_ACCEPT && m && m->has_stamp && recent(m->stamp,now,p)) r=FIPS_SETTLE_GATE_DAMPENED;
            }
        } else if (a->source<=FIPS_SETTLE_SOURCE_REDIAL || (a->source==FIPS_SETTLE_SOURCE_OWN_MSG2 && SETTLE_FAULT(OutboundGated))) {
            r=judge(m,a,now,memory,p);
            stamp=(r==FIPS_SETTLE_GATE_ACCEPT && a->held.heard) || (r!=FIPS_SETTLE_GATE_ACCEPT && SETTLE_FAULT(DampenerFromRefusal));
        } else if (SETTLE_FAULT(DampenerAtMsg2)) stamp=true;
    }
    if ((stamp || SETTLE_FAULT(MemoryNeverDropped)) && !room(g,&peer,now,memory,p)) return FIPS_ERR_RANGE;
    lapse(g,now,memory,p);
    if (SETTLE_FAULT(MemoryNeverDropped)) (void)entry(g,peer);
    if (bar) count_bar(g,&peer);
    if (stamp) { fips_settle_memory *w=entry(g,peer); w->has_stamp=true; w->stamp=now; }
    *out=r; return FIPS_OK;
}
fips_status fips_settle_gate_admit_leg(fips_settle_gates *g, fips_node_addr peer,
    const fips_settle_ask *a, fips_instant now, const fips_settle_params *p, fips_settle_refusal *out)
{
    if (!valid(p) || (unsigned)a->source>FIPS_SETTLE_SOURCE_DIAL) return FIPS_ERR_RANGE;
    fips_instant memory=a->has_memory ? a->memory : now;
    const fips_settle_memory *m=find(g,&peer);
    if (m && !live(m,now,memory,p)) m=NULL;
    fips_settle_refusal r=FIPS_SETTLE_GATE_ACCEPT;
    bool stamp=false, bar=barred_now(m,now);
    if (bar) r=FIPS_SETTLE_GATE_BARRED;
    else if (a->has_held) {
        r=judge(m,a,now,memory,p);
        if (r==FIPS_SETTLE_GATE_ACCEPT) r=remembered(m,a,memory,p);
        stamp=(r==FIPS_SETTLE_GATE_ACCEPT && a->held.heard && SETTLE_FAULT(RestartStampsAtOpen)) ||
            (r!=FIPS_SETTLE_GATE_ACCEPT && SETTLE_FAULT(DampenerFromRefusal));
    }
    if ((stamp || SETTLE_FAULT(MemoryNeverDropped)) && !room(g,&peer,now,memory,p)) return FIPS_ERR_RANGE;
    lapse(g,now,memory,p);
    if (SETTLE_FAULT(MemoryNeverDropped)) (void)entry(g,peer);
    if (bar) count_bar(g,&peer);
    if (stamp) { fips_settle_memory *w=entry(g,peer); w->has_stamp=true; w->stamp=now; }
    *out=r; return FIPS_OK;
}
static void remember(fips_settle_remembered *entries, size_t *count,
    const uint8_t ephemeral[32], fips_instant at, size_t limit)
{
    bool seen=false, trimmed=false;
    for (size_t i=0;i<*count;++i) if (!memcmp(entries[i].ephemeral,ephemeral,32)) seen=true;
    if (!seen) {
        if (*count==FIPS_SETTLE_GATE_EPHEMERALS_MAX) {
            memmove(entries,entries+1,(*count-1)*sizeof(*entries)); --*count; trimmed=true;
        }
        memcpy(entries[*count].ephemeral,ephemeral,32); entries[(*count)++].at=at;
    }
    /* Rust appends if absent, then removes exactly one oldest entry if over
     * the configured limit, including when the parameters were reduced. */
    if (*count>limit && !trimmed) {
        memmove(entries,entries+1,(*count-1)*sizeof(*entries)); --*count;
    }
}
fips_status fips_settle_gate_promoted(fips_settle_gates *g, fips_node_addr peer,
    const uint8_t ephemeral[32], fips_instant now, const fips_instant *memory, const fips_settle_params *p)
{
    fips_instant at=memory ? *memory : now;
    if (!valid(p) || !room(g,&peer,now,at,p)) return FIPS_ERR_RANGE;
    lapse(g,now,at,p); fips_settle_memory *m=entry(g,peer);
    remember(m->replays,&m->replay_count,ephemeral,at,SETTLE_FAULT(ReplayUnbounded) ? FIPS_SETTLE_GATE_EPHEMERALS_MAX : p->replays); return FIPS_OK;
}
static void forget(fips_settle_gates *g, const fips_node_addr *peer, bool replays, bool silence)
{
    fips_settle_memory *m=find(g,peer); if (!m) return;
    if (replays) m->replay_count=0;
    if (silence) memset(&m->silence,0,sizeof(m->silence));
    if (replays && silence && SETTLE_FAULT(ChainLostOnHeard)) { memset(&m->chain,0,sizeof(m->chain)); memset(&m->flips,0,sizeof(m->flips)); }
    drop_idle(m);
}
void fips_settle_gate_heard(fips_settle_gates *g, const fips_node_addr *peer) { if (!SETTLE_FAULT(HeardKeepsMemory)) forget(g,peer,true,true); }
void fips_settle_gate_framed(fips_settle_gates *g, const fips_node_addr *peer) { if (!SETTLE_FAULT(HeardKeepsMemory)) forget(g,peer,false,true); }
void fips_settle_gate_forget(fips_settle_gates *g, const fips_node_addr *peer) { forget(g,peer,true,false); }
fips_status fips_settle_gate_ended(fips_settle_gates *g, fips_node_addr peer,
    const uint8_t *epoch, const uint8_t *setup, fips_instant now, const fips_instant *memory,
    const fips_settle_params *p, bool *started, fips_duration *length)
{
    fips_instant at=memory ? *memory : now;
    if (!valid(p) || !room(g,&peer,now,at,p)) return FIPS_ERR_RANGE;
    const fips_settle_memory *prior=find(g,&peer);
    if (setup && prior && live(prior,now,at,p)) {
        const fips_settle_silence *s=&prior->silence;
        bool reset=!s->present || expired(s,now,p) || (s->has_epoch && epoch && memcmp(s->epoch,epoch,8));
        bool seen=false;
        for (size_t i=0;i<s->counted_count;++i) if (!memcmp(s->counted[i],setup,32)) seen=true;
        if (!reset && !seen && s->counted_count==FIPS_SETTLE_GATE_EPHEMERALS_MAX && s->counted_count!=p->counted)
            return FIPS_ERR_RANGE;
    }
    lapse(g,now,at,p); fips_settle_memory *m=entry(g,peer); fips_settle_silence *r=&m->silence;
    if (!r->present || expired(r,now,p) || (r->has_epoch && epoch && memcmp(r->epoch,epoch,8)))
        *r=(fips_settle_silence){.present=true,.last=now};
    if (!r->has_epoch && epoch) { r->has_epoch=true; memcpy(r->epoch,epoch,8); }
    *started=false; *length=(fips_duration){0};
    if (setup) {
        for (size_t i=0;i<r->counted_count;++i) if (!memcmp(r->counted[i],setup,32)) return FIPS_OK;
        if (r->counted_count==p->counted) {
            memmove(r->counted,r->counted+1,(r->counted_count-1)*32); --r->counted_count;
        }
        memcpy(r->counted[r->counted_count++],setup,32);
    }
    if (r->count<UINT32_MAX) ++r->count;
    r->last=now;
    uint32_t limit=SETTLE_FAULT(SilentEarly) && p->silent ? p->silent-1 : p->silent;
    if (r->count<limit) return FIPS_OK;
    *length=fips_backoff(SETTLE_FAULT(SilentFlat) ? 0 : r->count-limit,p->silentbase,p->silentcap); *started=true;
    r->until=settle_deadline(now,*length); r->has_until=true; return FIPS_OK;
}
fips_status fips_settle_gate_redialed(fips_settle_gates *g, fips_node_addr peer,
    const uint8_t ephemeral[32], fips_instant now, const fips_settle_params *p)
{
    if (!valid(p)) return FIPS_ERR_RANGE;
    if (SETTLE_FAULT(RedialUngated)) return FIPS_OK;
    fips_settle_memory *m=find(g,&peer);
    if (!m) { m=entry(g,peer); if (!m) return FIPS_ERR_RANGE; }
    m->redial_count=prune(m->redials,m->redial_count,now,p);
    remember(m->redials,&m->redial_count,ephemeral,now,p->replays); return FIPS_OK;
}
fips_status fips_settle_gate_swapped(fips_settle_gates *g, fips_node_addr peer, bool heard, fips_instant now)
{
    fips_settle_memory *m=find(g,&peer);
    if (heard) { if (!m) m=entry(g,peer); if (!m) return FIPS_ERR_RANGE; m->has_stamp=true; m->stamp=now; }
    if (m) m->redial_count=0;
    return FIPS_OK;
}
bool fips_settle_gate_silenced(const fips_settle_gates *g, const fips_node_addr *peer, const uint8_t *epoch, fips_instant now)
{ const fips_settle_memory *m=find(g,peer); return m && silencing(m,epoch,now); }
bool fips_settle_gate_refusing(const fips_settle_gates *g, const fips_node_addr *peer, fips_instant now, fips_settle_silencing *out)
{
    const fips_settle_memory *m=find(g,peer);
    if (!m || !m->silence.present || !m->silence.has_until || cmp(m->silence.until,now)<=0) return false;
    const fips_settle_silence *r=&m->silence;
    *out=(fips_settle_silencing){.has_epoch=r->has_epoch,.silent=r->count,
        .remaining=now.ops->saturating_duration_since(r->until,now)};
    if (r->has_epoch) memcpy(out->epoch,r->epoch,8);
    return true;
}
bool fips_settle_gate_count_refused(fips_settle_gates *g, const fips_node_addr *peer, uint32_t *out)
{
    fips_settle_memory *m=find(g,peer); if (!m || !m->silence.present) return false;
    if (m->silence.refused<UINT32_MAX) ++m->silence.refused;
    *out=m->silence.refused; return true;
}
uint32_t fips_settle_gate_take_refused(fips_settle_gates *g, const fips_node_addr *peer)
{
    fips_settle_memory *m=find(g,peer); if (!m || !m->silence.present) return 0;
    uint32_t n=m->silence.refused; m->silence.refused=0; return n;
}
bool fips_settle_gate_split(const fips_settle_seen *seen, const fips_settle_params *p)
{
    fips_duration grace=SETTLE_FAULT(SplitGraceIgnored) ? (fips_duration){0,0} : p->splitgrace;
    bool unread=seen->readable==0 || SETTLE_FAULT(SplitIgnoresReadable);
    return unread && seen->has_lastbad && dcmp(seen->lastbad,grace)>=0;
}
/* Upstream Memory::extends / Memory::alternates. */
static bool extends(const fips_settle_memory *m, const uint8_t epoch[8], const fips_settle_seen *seen,
    fips_instant now, const fips_settle_params *p)
{
    const fips_settle_chain *c=&m->chain; if (!c->present) return false;
    bool split=fips_settle_gate_split(seen,p) || SETTLE_FAULT(LoopIgnoresSplit);
    bool epoch_ok=!memcmp(c->epoch,epoch,8) || SETTLE_FAULT(LoopSpansEpochs);
    return split && epoch_ok && joins(c,now,p);
}
static bool alternates(const fips_settle_memory *m, const uint8_t epoch[8], fips_instant now, const fips_settle_params *p)
{
    const fips_settle_chain *c=&m->flips;
    return c->present && (!memcmp(c->epoch,epoch,8) || SETTLE_FAULT(FlipSpansEpochs)) && joins(c,now,p);
}
bool fips_settle_gate_trips(const fips_settle_gates *g, const fips_node_addr *peer, const uint8_t epoch[8],
    const fips_settle_seen *seen, fips_instant now, const fips_settle_params *p)
{
    if (SETTLE_FAULT(LoopNeverBars)) return false;
    const fips_settle_memory *m=find(g,peer);
    return m && extends(m,epoch,seen,now,p) && m->chain.count+1+(SETTLE_FAULT(LoopEarly) ? 1u : 0u)>=p->loops;
}
bool fips_settle_gate_flips(const fips_settle_gates *g, const fips_node_addr *peer, const uint8_t epoch[8],
    fips_instant now, const fips_settle_params *p)
{
    if (SETTLE_FAULT(FlipNeverBars)) return false;
    const fips_settle_memory *m=find(g,peer);
    return m && alternates(m,epoch,now,p) && m->flips.count+1+(SETTLE_FAULT(FlipEarly) ? 1u : 0u)>=p->flips;
}
static void start_chain(fips_settle_chain *c, const uint8_t epoch[8], fips_instant now)
{ *c=(fips_settle_chain){.present=true,.count=1}; memcpy(c->epoch,epoch,8); c->at[0]=now; }
/* A chain longer than the trip, which only a broken trip makes, keeps its
 * last swaps; valid() bounds trip+1 by the array. */
static void push_chain(fips_settle_chain *c, fips_instant now, uint32_t trip)
{
    c->at[c->count++]=now;
    size_t keep=trip ? trip : 1;
    while (c->count>keep) { memmove(c->at,c->at+1,(c->count-1)*sizeof(*c->at)); --c->count; }
}
fips_status fips_settle_gate_chained(fips_settle_gates *g, fips_node_addr peer, const uint8_t epoch[8],
    const fips_settle_seen *seen, fips_instant now, const fips_settle_params *p)
{
    if (!valid(p) || !room(g,&peer,now,now,p)) return FIPS_ERR_RANGE;
    lapse(g,now,now,p); fips_settle_memory *m=entry(g,peer);
    if (extends(m,epoch,seen,now,p)) {
        push_chain(&m->chain,now,p->loops);
        uint64_t sum=(uint64_t)m->chain.unreadable+seen->unreadable;
        m->chain.unreadable=sum>UINT32_MAX ? UINT32_MAX : (uint32_t)sum;
        return FIPS_OK;
    }
    start_chain(&m->chain,epoch,now); return FIPS_OK;
}
fips_status fips_settle_gate_flipped(fips_settle_gates *g, fips_node_addr peer, const uint8_t epoch[8],
    bool alternating, fips_instant now, const fips_settle_params *p)
{
    /* A swap that does not alternate only clears: upstream's transient
     * entry for an unknown identity is dropped again, so it needs no slot. */
    if (!valid(p) || ((alternating || SETTLE_FAULT(MemoryNeverDropped)) && !room(g,&peer,now,now,p))) return FIPS_ERR_RANGE;
    lapse(g,now,now,p);
    if (!alternating) {
        fips_settle_memory *m=find(g,&peer);
        if (!m && SETTLE_FAULT(MemoryNeverDropped)) m=entry(g,peer);
        if (!m) return FIPS_OK;
        if (!SETTLE_FAULT(FlipSurvivesSameTransport)) memset(&m->flips,0,sizeof(m->flips));
        drop_idle(m); return FIPS_OK;
    }
    fips_settle_memory *m=entry(g,peer);
    if (alternates(m,epoch,now,p)) { push_chain(&m->flips,now,p->flips); return FIPS_OK; }
    start_chain(&m->flips,epoch,now); return FIPS_OK;
}
static void unlink_chain(fips_settle_gates *g, const fips_node_addr *peer, bool flips)
{
    fips_settle_memory *m=find(g,peer); if (!m) return;
    fips_settle_chain *c=flips ? &m->flips : &m->chain; memset(c,0,sizeof(*c)); drop_idle(m);
}
void fips_settle_gate_unchain(fips_settle_gates *g, const fips_node_addr *peer) { unlink_chain(g,peer,false); }
void fips_settle_gate_unflip(fips_settle_gates *g, const fips_node_addr *peer) { unlink_chain(g,peer,true); }
static bool looping(const fips_settle_chain *c, fips_settle_looping *out)
{
    if (!c->present || !c->count) return false;
    *out=(fips_settle_looping){.swaps=c->count>UINT32_MAX ? UINT32_MAX : (uint32_t)c->count,.unreadable=c->unreadable,.first=c->at[0]};
    return true;
}
bool fips_settle_gate_looping(const fips_settle_gates *g, const fips_node_addr *peer, fips_settle_looping *out)
{ const fips_settle_memory *m=find(g,peer); return m && looping(&m->chain,out); }
bool fips_settle_gate_flipping(const fips_settle_gates *g, const fips_node_addr *peer, fips_settle_looping *out)
{ const fips_settle_memory *m=find(g,peer); return m && looping(&m->flips,out); }
fips_status fips_settle_gate_bar(fips_settle_gates *g, fips_node_addr peer, fips_instant now,
    const fips_settle_params *p, fips_duration *length)
{
    if (!valid(p) || !room(g,&peer,now,now,p)) return FIPS_ERR_RANGE;
    lapse(g,now,now,p); fips_settle_memory *m=entry(g,peer); fips_settle_bar b=m->bar;
    if (!b.present || bar_expired(&b,now,p)) b=(fips_settle_bar){.present=true,.last=now};
    if (b.count<UINT32_MAX) ++b.count;
    b.last=now; b.refused=0;
    *length=fips_backoff(SETTLE_FAULT(BarFlat) ? 0 : b.count-1,p->barbase,p->barcap);
    b.until=settle_deadline(now,*length); b.has_until=true;
    m->bar=b; memset(&m->chain,0,sizeof(m->chain)); memset(&m->flips,0,sizeof(m->flips)); m->redial_count=0;
    return FIPS_OK;
}
bool fips_settle_gate_barred(const fips_settle_gates *g, const fips_node_addr *peer, fips_instant now, fips_settle_barring *out)
{
    const fips_settle_memory *m=find(g,peer); if (!m || !barring(&m->bar,now)) return false;
    fips_duration remaining={0,0};
    if (cmp(m->bar.until,now)>0) remaining=now.ops->saturating_duration_since(m->bar.until,now);
    *out=(fips_settle_barring){.remaining=remaining,.trips=m->bar.count,.refused=m->bar.refused}; return true;
}
bool fips_settle_gate_refuse_barred(fips_settle_gates *g, const fips_node_addr *peer, fips_instant now)
{
    fips_settle_memory *m=find(g,peer); if (!m || !barring(&m->bar,now)) return false;
    if (m->bar.refused<UINT32_MAX) ++m->bar.refused;
    return true;
}
bool fips_settle_gate_unbar(fips_settle_gates *g, const fips_node_addr *peer, fips_instant now)
{
    if (SETTLE_FAULT(UnbarIgnored)) return false;
    fips_settle_memory *m=find(g,peer); if (!m) return false;
    memset(&m->chain,0,sizeof(m->chain)); memset(&m->flips,0,sizeof(m->flips));
    if (!barring(&m->bar,now)) return false;
    m->bar.until=now; m->bar.last=now; return true;
}
size_t fips_settle_gate_bars(const fips_settle_gates *g, fips_instant now, fips_node_addr *peers,
    fips_settle_barring *bars, size_t capacity)
{
    size_t total=0;
    for (size_t i=0;i<g->capacity;++i) {
        const fips_settle_memory *m=&g->slots[i]; fips_settle_barring b;
        if (!m->active || !fips_settle_gate_barred(g,&m->peer,now,&b)) continue;
        size_t at=total<capacity ? total : capacity;
        /* Insertion into the written prefix keeps it ascending; an entry that
         * sorts past a full prefix is counted but not written. */
        size_t j=at;
        while (j>0 && memcmp(peers[j-1].bytes,m->peer.bytes,16)>0) --j;
        if (j<capacity) {
            size_t move=(at<capacity ? at : capacity-1)-j;
            memmove(peers+j+1,peers+j,move*sizeof(*peers)); memmove(bars+j+1,bars+j,move*sizeof(*bars));
            peers[j]=m->peer; bars[j]=b;
        }
        ++total;
    }
    return total;
}
