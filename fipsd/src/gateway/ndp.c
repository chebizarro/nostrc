#include "gateway/ndp.h"
#include "log.h"
#include <blocking_executor.h>
#include <select.h>
#include <stdlib.h>

struct fipsd_gw_ndp_job {
    fipsd_gw_ndp_job *next;
    fipsd_gw_ndp *ndp;
    fipsd_gw_pool_event event;
    GoChannel *predecessor, *done;
    int rc;
    char err[1024];
};

int fipsd_gw_ndp_init(fipsd_gw_ndp *d, fipsd_gw_net *net)
{
    *d = (fipsd_gw_ndp){.net = net};
    nsync_mu_init(&d->mu);
    nsync_cv_init(&d->idle);
    if (fipsd_gw_cmd_group_init(&d->commands) != 0) return -1;
    d->slots = go_channel_create(FIPSD_GW_NDP_CONCURRENCY);
    d->cancel = go_channel_create(0);
    if (!d->slots || !d->cancel) { fipsd_gw_ndp_clear(d); return -1; }
    for (unsigned i = 0; i < FIPSD_GW_NDP_CONCURRENCY; ++i) (void)go_channel_try_send(d->slots, d);
    net->ndp_group = &d->commands;
    return 0;
}
static bool wait_for(fipsd_gw_ndp *d, GoChannel *ch)
{
    if (!ch) return true;
    void *token = NULL;
    GoSelectCase cases[] = {
        {.op = GO_SELECT_RECEIVE, .chan = d->cancel, .recv_buf = &token},
        {.op = GO_SELECT_RECEIVE, .chan = ch, .recv_buf = &token},
    };
    return go_select(cases, 2) == 1;
}
static void *run_ndp(void *arg)
{
    fipsd_gw_ndp_job *j = arg;
    fipsd_gw_net *net = j->ndp->net;
    j->rc = j->event.kind == FIPSD_GW_EVENT_MAPPING_CREATED
        ? fipsd_gw_net_add_proxy_ndp(net, &j->event.virtual_ip, j->err, sizeof j->err)
        : fipsd_gw_net_remove_proxy_ndp(net, &j->event.virtual_ip, j->err, sizeof j->err);
    return NULL;
}
static void finish(fipsd_gw_ndp_job *j)
{
    fipsd_gw_ndp *d = j->ndp;
    nsync_mu_lock(&d->mu);
    fipsd_gw_ndp_job **link = &d->jobs;
    while (*link != j) link = &(*link)->next;
    *link = j->next;
    go_channel_close(j->done);
    if (!d->jobs) nsync_cv_broadcast(&d->idle);
    nsync_mu_unlock(&d->mu);
    if (j->predecessor) go_channel_unref(j->predecessor);
    go_channel_unref(j->done);
    fipsd_gw_rules_unref(j->event.rules);
    free(j);
}
static void change(void *arg)
{
    fipsd_gw_ndp_job *j = arg;
    fipsd_gw_ndp *d = j->ndp;
    bool add = j->event.kind == FIPSD_GW_EVENT_MAPPING_CREATED;
    fipsd_gw_rules *rules = j->event.rules;
    if (wait_for(d, j->predecessor) &&
        (!add || (wait_for(d, fipsd_gw_rules_nat_done(rules)) && fipsd_gw_rules_has_nat(rules))) &&
        wait_for(d, d->slots)) {
        /* The command group checks the abort gate under the PID lock. A
         * slot that raced cancellation cannot start a late subprocess. */
        if (!go_channel_is_closed(d->cancel) && (!add || fipsd_gw_rules_has_nat(rules))) {
            (void)go_blocking_submit(run_ndp, j);
            if (!go_channel_is_closed(d->cancel)) {
                nsync_mu_lock(&d->mu);
                fipsd_gw_retry_report report = fipsd_gw_ndp_observe(&d->log, add, &j->event.virtual_ip, j->rc, j->err);
                nsync_mu_unlock(&d->mu);
                fipsd_gw_report_proxy_ndp(report, add, &j->event.virtual_ip, j->rc, j->err);
                fipsd_gw_rules_ready(rules);
            } else fipsd_gw_rules_fail(rules);
        } else fipsd_gw_rules_fail(rules);
        (void)go_channel_try_send(d->slots, d);
    } else fipsd_gw_rules_fail(rules);
    finish(j);
}
int fipsd_gw_ndp_submit(fipsd_gw_ndp *d, const fipsd_gw_pool_event *e, fipsd_gw_spawn_fn spawn, void *user)
{
    if (e->kind == FIPSD_GW_EVENT_MAPPING_CREATED && !e->rules) return -1;
    fipsd_gw_ndp_job *j = calloc(1, sizeof *j);
    if (!j) return -1;
    j->done = go_channel_create(0);
    if (!j->done) { free(j); return -1; }
    j->ndp = d; j->event = *e;
    j->event.rules = fipsd_gw_rules_ref(e->rules);
    nsync_mu_lock(&d->mu);
    if (d->stopping) {
        nsync_mu_unlock(&d->mu);
        go_channel_unref(j->done); fipsd_gw_rules_unref(j->event.rules); free(j); return -1;
    }
    for (fipsd_gw_ndp_job *p = d->jobs; p; p = p->next) {
        if (fipsd_gw_ip6_eq(&p->event.virtual_ip, &e->virtual_ip)) { j->predecessor = go_channel_ref(p->done); break; }
    }
    j->next = d->jobs; d->jobs = j;
    nsync_mu_unlock(&d->mu);
    /* One submitting loop: no successor can be queued before spawn returns. */
    if (spawn(user, change, j) == 0) return 0;
    fipsd_gw_rules_fail(j->event.rules);
    finish(j);
    return -1;
}
void fipsd_gw_ndp_stop(fipsd_gw_ndp *d, nsync_time deadline)
{
    nsync_mu_lock(&d->mu);
    d->stopping = true;
    while (d->jobs)
        if (nsync_cv_wait_with_deadline(&d->idle, &d->mu, deadline, NULL) != 0) break;
    if (d->jobs) {
        FIPSD_WARN("gateway", "Proxy NDP changes did not stop in time; abandoning them");
        go_channel_close(d->cancel);
        fipsd_gw_cmd_group_abort(&d->commands);
    }
    nsync_mu_unlock(&d->mu);
}
void fipsd_gw_ndp_clear(fipsd_gw_ndp *d)
{
    d->net->ndp_group = NULL;
    fipsd_gw_cmd_group_clear(&d->commands);
    if (d->cancel) go_channel_unref(d->cancel);
    if (d->slots) go_channel_unref(d->slots);
}
