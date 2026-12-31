/* Included only by the generated benchmark stack.c. Everything here except
 * queue_bridge_read runs on the stack owner fiber. */
#include "perf_ustack_queue.h"
#include <sys/ioctl.h>

queue_config queue_cfg;
queue_trace queue_taken, queue_copied, queue_sent;
queue_occupancy *queue_samples;
size_t queue_sample_count;
unsigned queue_drops, queue_data_packets, queue_peak_packets;
uint64_t queue_wake_late_us;
static ustack_conn *queue_tx, *queue_rx;  /* one flow per process; assigned before pumps start */
static uint32_t queue_base_seq;
static _Atomic unsigned queue_messages;
static uint64_t queue_sample_due;

static void trace_advance(queue_trace *t, uint64_t end, uint64_t now)
{
    if (t->n == t->cap) {
        t->cap = t->cap ? t->cap * 2 : 4096;
        queue_point *v = realloc(t->v, t->cap * sizeof *v);
        if (!v) abort();
        t->v = v;
    }
    t->v[t->n++] = (queue_point){end, now};
}
static uint64_t trace_end(const queue_trace *t) { return t->n ? t->v[t->n - 1].end : 0; }

void queue_bridge_read(const struct ustack_conn *c, size_t n)
{
    if (c == queue_tx) {
        trace_advance(&queue_taken, trace_end(&queue_taken) + n, queue_now());
        atomic_fetch_add_explicit(&queue_messages, 1, memory_order_relaxed);
    }
}
static void queue_written(const struct tcp_pcb *p, uint16_t n)
{
    if (!queue_copied.n) queue_base_seq = p->snd_lbb - n;
    trace_advance(&queue_copied, trace_end(&queue_copied) + n, queue_now());
}

/* Two independent FIFO serializers, followed by half-RTT propagation.
 * The TCP stack sees acceptance into the link, not delivery. A drop still
 * consumes forward serialization time. ACKs are serialized but not dropped.
 * After propagation, deliver into the ordinary mesh/shim path. */
typedef struct queue_packet {
    struct queue_packet *next;
    uint64_t due;
    uint16_t len;
    uint8_t data[];
} queue_packet;
static struct {
    queue_packet *head, *tail;
    uint64_t serial_until;
    fipsd_ipv6_pipe *pipe;
    unsigned count;
} queue_links[2];

static void queue_path_enqueue(ustack_if *u, const uint8_t *data, uint16_t len)
{
    size_t i = (size_t)(u - u->st->pipes);
    uint64_t now = queue_now();
    if (i >= 2 || len < 60 || data[6] != 6) abort();  /* only harness IPv6 TCP, no extension headers */
    unsigned headers = 40u + (unsigned)(data[52] >> 4) * 4u;
    if (headers > len || headers < 60) abort();
    uint64_t serial = queue_links[i].serial_until;
    if (serial < now) serial = now;
    serial += ((uint64_t)len * 8 + queue_cfg.rate_mbps - 1) / queue_cfg.rate_mbps;
    queue_links[i].serial_until = serial;
    if (i == 0 && len > headers) {
        if (!queue_copied.n) abort();
        uint32_t seq = (uint32_t)data[44] << 24 | (uint32_t)data[45] << 16 |
                       (uint32_t)data[46] << 8 | (uint32_t)data[47];
        uint64_t start = (uint32_t)(seq - queue_base_seq), end = start + len - headers;
        if (end > trace_end(&queue_sent)) {
            if (start > trace_end(&queue_sent) || end > trace_end(&queue_copied)) abort();
            trace_advance(&queue_sent, end, now);
        }
        ++queue_data_packets;
        unsigned x = queue_cfg.seed;
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        queue_cfg.seed = x;
        if (x % 100 < queue_cfg.loss_pct) { ++queue_drops; return; }
    }
    queue_packet *p = malloc(sizeof *p + len);
    if (!p || ++queue_links[i].count > 4096) abort();
    if (queue_links[i].count > queue_peak_packets) queue_peak_packets = queue_links[i].count;
    p->next = NULL; p->due = serial + 500u * queue_cfg.rtt_ms; p->len = len;
    memcpy(p->data, data, len);
    if (queue_links[i].tail) queue_links[i].tail->next = p; else queue_links[i].head = p;
    queue_links[i].tail = p;
    queue_links[i].pipe = u->pipe;
}

static u32_t queue_wait(u32_t sleep)
{
    uint64_t now = queue_now(), due = queue_sample_due ? queue_sample_due : now;
    for (size_t i = 0; i < 2; ++i)
        if (queue_links[i].head && queue_links[i].head->due < due) due = queue_links[i].head->due;
    u32_t ms = due > now ? (u32_t)((due - now + 999) / 1000) : 0;
    return ms < sleep ? ms : sleep;
}
static void queue_deliver(void)
{
    uint64_t now = queue_now();
    for (size_t i = 0; i < 2; ++i) {
        queue_packet *p;
        while ((p = queue_links[i].head) && p->due <= now) {
            if (now - p->due > queue_wake_late_us) queue_wake_late_us = now - p->due;
            if (fipsd_ipv6_pipe_send(queue_links[i].pipe, p->data, p->len) != 0) abort();
            queue_links[i].head = p->next;
            if (!p->next) queue_links[i].tail = NULL;
            --queue_links[i].count;
            free(p);
        }
    }
}

static void queue_path_clear(void)
{
    for (size_t i = 0; i < 2; ++i) {
        queue_packet *p = queue_links[i].head;
        while (p) { queue_packet *next = p->next; free(p); p = next; }
    }
}

static void queue_sample(const fipsd_ustack *st)
{
    uint64_t now = queue_now();
    if (now < queue_sample_due) return;
    queue_sample_due = now + 5000;
    const ustack_conn *tx = NULL, *rx = NULL;
    for (const ustack_conn *c = st->conns; c; c = c->next) {
        if (c == queue_tx) tx = c;
        if (c == queue_rx) rx = c;
    }
    if (!tx || !tx->pcb || !rx || !rx->pcb) return;
    static size_t cap;
    if (queue_sample_count == cap) {
        cap = cap ? cap * 2 : 2048;
        queue_occupancy *v = realloc(queue_samples, cap * sizeof *v);
        if (!v) abort();
        queue_samples = v;
    }
    queue_occupancy *s = &queue_samples[queue_sample_count++];
    *s = (queue_occupancy){.us = now};
    int readable;
    s->bytes[Q_SOCKET] = ioctl(tx->fd, FIONREAD, &readable) == 0 ? readable : -1;
    s->bytes[Q_BRIDGE] = (int)atomic_load_explicit(&tx->up_pending, memory_order_acquire);
    for (const ustack_msg *m = tx->head; m; m = m->next) s->bytes[Q_BRIDGE] += (int)(m->len - m->off);
    s->bytes[Q_MESSAGES] = (int)atomic_load_explicit(&queue_messages, memory_order_relaxed);
    s->bytes[Q_CREDITS] = USTACK_CREDITS - (int)go_channel_get_depth(tx->credits);
    const struct tcp_pcb *p = tx->pcb;
    /* Use the first-output high water rather than the live TCP cursor:
     * a retransmit can be on unsent, but it is not new not-sent payload. */
    for (const struct tcp_seg *seg = p->unsent; seg; seg = seg->next) {
        uint64_t offset = (uint32_t)(lwip_ntohl(seg->tcphdr->seqno) - queue_base_seq);
        uint64_t first_unsent = trace_end(&queue_sent);
        if (first_unsent < offset) first_unsent = offset;
        if (offset + seg->len > first_unsent)
            s->bytes[Q_UNSENT] += (int)(offset + seg->len - first_unsent);
    }
    if (s->bytes[Q_UNSENT] != (int)(trace_end(&queue_copied) - trace_end(&queue_sent))) abort();
    /* Cumulative sequence span includes retransmits moved to unsent, once.
     * Clamp to payload offsets so SYN/FIN are not charged. */
    if (queue_copied.n && TCP_SEQ_GT(p->lastack, queue_base_seq)) {
        uint64_t acked = (uint32_t)(p->lastack - queue_base_seq);
        if (trace_end(&queue_sent) > acked) s->bytes[Q_UNACKED] = (int)(trace_end(&queue_sent) - acked);
    } else {
        s->bytes[Q_UNACKED] = (int)trace_end(&queue_sent);
    }
    s->bytes[Q_RX] = (int)(rx->received - rx->consumed);
    for (const struct tcp_seg *seg = rx->pcb->ooseq; seg; seg = seg->next) s->bytes[Q_OOSEQ] += seg->len;
    s->bytes[Q_NOT_SENT] = s->bytes[Q_BRIDGE] + s->bytes[Q_UNSENT];
}
