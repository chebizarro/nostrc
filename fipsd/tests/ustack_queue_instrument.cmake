# Apply narrow, checked seams to the two benchmark archive replacements.
function(seam anchor replacement)
  string(FIND "${source}" "${anchor}" at)
  if(at LESS 0)
    message(FATAL_ERROR "queue benchmark seam not found: ${anchor}")
  endif()
  string(LENGTH "${anchor}" length)
  math(EXPR end "${at} + ${length}")
  string(SUBSTRING "${source}" ${end} -1 tail)
  string(FIND "${tail}" "${anchor}" extra)
  if(NOT extra LESS 0)
    message(FATAL_ERROR "ambiguous queue benchmark seam: ${anchor}")
  endif()
  string(REPLACE "${anchor}" "${replacement}" source "${source}")
  set(source "${source}" PARENT_SCOPE)
endfunction()

file(READ "${SOURCE_DIR}/stack.c" source)
seam([[#define MOD "ustack"]] [[#include "perf_ustack_queue_stack.h"
#define MOD "ustack"]])
seam([[    tcp_nagle_disable(pcb);
    rec_attach(pcb, r);]] [[#if FIPSD_QUEUE_NAGLE_ON
    tcp_nagle_enable(pcb);
#else
    tcp_nagle_disable(pcb);
#endif
    rec_attach(pcb, r);]])
seam([[        c->remote = r->remote;]] [[        queue_tx = c;
        c->remote = r->remote;]])
seam([[    get_ip(&c->remote, &pcb->remote_ip);]] [[    queue_rx = c;
    get_ip(&c->remote, &pcb->remote_ip);]])
seam([[        k->off += n;]] [[        if (c == queue_tx) queue_written(c->pcb, n);
        k->off += n;]])
seam([[        if (k->off == k->len) {]] [[        if (k->off == k->len) {
            if (c == queue_tx) atomic_fetch_sub_explicit(&queue_messages, 1, memory_order_relaxed);]])
seam([[    drop_fn drop = atomic_load_explicit(&g_drop, memory_order_relaxed);]] [[    if (queue_cfg.rate_mbps) {
        queue_path_enqueue(u, bytes, p->tot_len);
        USTACK_COUNT(u->st, frames_out);
        return ERR_OK;
    }
    drop_fn drop = atomic_load_explicit(&g_drop, memory_order_relaxed);]])
seam([[        int i = sleep == SYS_TIMEOUTS_SLEEPTIME_INFINITE ? go_select(cases, n)]] [[        sleep = queue_wait(sleep);
        int i = sleep == SYS_TIMEOUTS_SLEEPTIME_INFINITE ? go_select(cases, n)]])
seam([[        if (i == 1) break;]] [[        if (i == 1) break;
        queue_deliver();]])
seam([[        st->loss_due = loss_timers(st);]] [[        st->loss_due = loss_timers(st);
        queue_sample(st);]])
seam([[    teardown(st);]] [[    teardown(st);
    queue_path_clear();]])
file(WRITE "${OUTPUT_DIR}/stack.c" "${source}")

file(READ "${SOURCE_DIR}/stream.c" source)
seam([[static void pump_up(void *arg)]] [[#include "perf_ustack_queue.h"
static void pump_up(void *arg)]])
seam([[            ustack_seam(USTACK_SEAM_PUMP_TAKEN, c, false);]] [[            queue_bridge_read(c, (size_t)n);
            ustack_seam(USTACK_SEAM_PUMP_TAKEN, c, false);]])
file(WRITE "${OUTPUT_DIR}/stream.c" "${source}")
