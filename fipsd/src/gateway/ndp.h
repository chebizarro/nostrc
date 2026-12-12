#ifndef FIPSD_GATEWAY_NDP_H
#define FIPSD_GATEWAY_NDP_H
#include "gateway/net.h"

#define FIPSD_GW_NDP_CONCURRENCY 8u
typedef struct fipsd_gw_ndp_job fipsd_gw_ndp_job;
typedef struct fipsd_gw_ndp {
    nsync_mu mu;
    nsync_cv idle;
    fipsd_gw_net *net;
    fipsd_gw_cmd_group commands;
    fipsd_gw_ndp_log log;
    GoChannel *slots, *cancel;
    fipsd_gw_ndp_job *jobs;
    bool stopping;
} fipsd_gw_ndp;

int fipsd_gw_ndp_init(fipsd_gw_ndp *ndp, fipsd_gw_net *net);
int fipsd_gw_ndp_submit(fipsd_gw_ndp *ndp, const fipsd_gw_pool_event *event, fipsd_gw_spawn_fn spawn, void *user);
/* Close admission, allow the jobs until the caller's shutdown deadline, then
 * cancel queued jobs and kill running children. Caller joins its tasks before
 * clearing the runner and sweeping the kernel entries. */
void fipsd_gw_ndp_stop(fipsd_gw_ndp *ndp, nsync_time deadline);
void fipsd_gw_ndp_clear(fipsd_gw_ndp *ndp);
#endif
