#ifndef FIPSD_PERF_USTACK_QUEUE_H
#define FIPSD_PERF_USTACK_QUEUE_H
#include <stdint.h>
#include <stddef.h>
#include <time.h>
#include <stdlib.h>

static inline uint64_t queue_now(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) abort();
    return (uint64_t)ts.tv_sec * 1000000 + (uint64_t)ts.tv_nsec / 1000;
}

/* Cumulative stream offsets and timestamps, one writer per series. Read only
 * after runtime shutdown joins the pumps and owner. */
typedef struct { uint64_t end, us; } queue_point;
typedef struct { queue_point *v; size_t n, cap; } queue_trace;
enum { Q_SOCKET, Q_BRIDGE, Q_UNSENT, Q_UNACKED, Q_RX, Q_OOSEQ, Q_NOT_SENT, Q_MESSAGES, Q_CREDITS, Q_STAGES };
typedef struct { uint64_t us; int bytes[Q_STAGES]; } queue_occupancy;

typedef struct {
    unsigned rate_mbps, rtt_ms, loss_pct, seed;
} queue_config;
extern queue_config queue_cfg;
extern queue_trace queue_taken, queue_copied, queue_sent;
extern queue_occupancy *queue_samples;
extern size_t queue_sample_count;
extern unsigned queue_drops, queue_data_packets, queue_peak_packets;
extern uint64_t queue_wake_late_us;
struct ustack_conn;
void queue_bridge_read(const struct ustack_conn *c, size_t n);
#endif
