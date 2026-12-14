#include "node/handlers/internal.h"
static bool epoch_matches(const fips_rekey *m, const fipsd_dp_snapshot *s, uint64_t want, bool session,
    const fips_node_addr *peer)
{
    const fipsd_dp_epoch *old = NULL;
    for (size_t i = 0; i < s->epoch_count; ++i) {
        const fipsd_dp_epoch *e = &s->epochs[i];
        if (e->tag == want && e->session == session && !memcmp(e->peer.bytes, peer->bytes, 16)) { old = e; break; }
    }
    if (!old) return false;
    for (int slot = FIPS_REKEY_Current; slot <= FIPS_REKEY_Previous; ++slot) {
        uint64_t tag;
        if (!fips_rekey_tag(m, (fips_rekey_slot)slot, &tag) || tag != want) continue;
        const fips_noise_session *keys = fips_rekey_keys(m, (fips_rekey_slot)slot);
        fips_cipher_state clone = {0};
        bool ok = keys && fips_noise_session_recv_cipher_clone(keys, &clone) == FIPS_NOISE_OK &&
            sodium_memcmp(clone.key.bytes, old->recv.key.bytes, sizeof clone.key.bytes) == 0;
        fips_cipher_state_destroy(&clone);
        return ok;
    }
    return false;
}
static bool generation_matches(const fips_rekey *m, const fipsd_dp_packet *p)
{ return epoch_matches(m, p->snapshot.ptr, p->tag, p->session, &p->peer); }
bool fipsd_dp_preopened(handlers *h, peer_rec *carrier, fips_session_entry *entry,
    const fips_node_addr *src, const uint8_t *frame, size_t len)
{
    fipsd_dataplane *d = h->dataplane;
    fipsd_dp_packet *p = d ? d->preopened : NULL;
    if (!p) return false;
    d->preopened = NULL; /* one session frame per link frame */
    /* A failed pre-open is not a verdict: its keys are those of the link
     * packet's snapshot, taken when that frame was submitted, which can
     * predate a session epoch installed by an earlier frame still completing
     * then (rekey, msg3). The ordinary open takes a fresh snapshot and runs the
     * full candidate sequence and its accounting. */
    if (!p->fsp_ok || memcmp(p->fsp_src.bytes, src->bytes, 16) || p->fsp_frame != len || p->fsp_body > len)
        return false;
    /* An FSP open completion's admission, in its order: the epoch that opened
     * it must still be live, then the machine step. */
    if (!h->running || !epoch_matches(&entry->machine, p->snapshot.ptr, p->fsp_tag, true, src)) {
        ++d->stats.stale; return true;
    }
    size_t n = p->fsp_body + p->fsp_plain;
    if (n > FIPSD_DP_WIRE) return true;
    memcpy(p->output, frame, p->fsp_body); memcpy(p->output + p->fsp_body, p->input, p->fsp_plain);
    fips_rekey_input in = {.kind = FIPS_REKEY_IN_AuthenticatedFrame, .tag = p->fsp_tag,
        .buf = p->output, .bytes = p->output, .len = n, .hint = {p->fsp_counter, p->fsp_k, 0, p->fsp_body}};
    session_ext *x = hs_session_ext(h, entry); if (x) x->carrier = carrier->addr;
    fips_rekey_env env; hs_env(h, &env, 0); hs_outputs_clear(&h->session_out);
    if (fips_rekey_step(&entry->machine, hs_now(h), in, &env, &h->session_out) == FIPS_OK)
        (void)hs_session_execute(h, entry, p->output, n);
    return true;
}
/* A link frame left on the wire: count it, and while its epoch still matches,
 * account it to the link (statistics, MMP, the machine's DataSent). */
static void link_sent(handlers *h, peer_rec *rec, fips_rekey *m, const fipsd_dp_packet *p,
    const fipsd_crypto_job *j, size_t len)
{
    ++h->counters.frames_sent;
    if (!rec || !m || !generation_matches(m, p)) return;
    ++rec->frames_out; rec->bytes_out += len;
    fips_link_stats_record_sent(&fipsd_active_peer_data(rec->peer)->link_stats, len);
    hs_mmp_frame_sent(h, rec, j->counter, p->timestamp, len);
    if (!p->prompt) {
        link_exec_result r = {0};
        (void)hs_link_step(h, rec, (fips_rekey_input){.kind = FIPS_REKEY_IN_DataSent}, NULL, NULL, 0, &r);
        if (r.teardown) hs_remove_peer(h, rec, FIPS_REKEY_CLOSE_Admin, false, FIPS_FMP_ResourceExhaustion);
    }
}
static void bloom_result(handlers *h, peer_rec *rec, const fipsd_dp_packet *p,
    const fipsd_crypto_job *j, bool sent)
{
    uint32_t ts; const uint8_t *message; size_t len;
    if (!rec || p->session || j->operation != FIPSD_CRYPTO_SEAL ||
        !fips_fmp_strip_inner_header(p->input, j->input_size, &ts, &message, &len) ||
        !len || message[0] != FIPS_LINK_FilterAnnounce) return;
    /* The planner emits at most peer_capacity SENDs. Its extra scratch slot
     * is safe here: submission queues completion, never dispatches it inline. */
    fips_bloom_action *a = &h->bloom_actions[h->cfg.peer_capacity];
    memset(a, 0, sizeof *a);
    a->kind = FIPS_BLOOM_SEND; a->peer = rec->addr;
    fips_reader rd; fips_reader_init(&rd, message + 1, len - 1);
    if (fips_filter_announce_decode(&rd, &a->announce, NULL) == FIPS_OK)
        hs_bloom_complete(h, rec, a, sent, p->tag, j->counter);
}
/* All asynchronous send failures return to the dispatcher in the existing
 * completion. UDP supplies a per-frame status even for sendmmsg/GSO;
 * never infer which nonce was dropped from the aggregate batch count. */
static void send_unsent(handlers *h, peer_rec *rec, const fipsd_dp_packet *p)
{
    if (p->session) hs_mmp_session_unsent(h, &p->peer, p->tag, p->job.counter);
    else {
        if (rec) hs_mmp_link_unsent(h, rec, p->tag, p->job.counter);
        if (p->has_session_send)
            hs_mmp_session_unsent(h, &p->session_dest, p->session_tag, p->session_counter);
    }
}
static void host_complete(handlers *h, const fipsd_dp_packet *p, bool sent)
{
    if (p->host_attempt) hs_host_complete(h, p->session ? &p->peer : &p->session_dest, p->host_attempt, sent);
}
bool fipsd_dp_result(handlers *h, const fipsd_crypto_job *j)
{
    FIPSD_PERF_BEGIN(perf_start);
    if (!j->recycle || !h->dataplane) FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
    fipsd_dp_packet *p = j->owner;
    if (p->restart) FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, hs_restart_result(h, j));
    peer_rec *rec = hs_rec_find(h, &p->peer);
    fips_session_entry *entry = p->session ? fips_session_table_by_peer(&h->sessions, p->peer) : NULL;
    fips_rekey *m = p->session ? (entry ? &entry->machine : NULL) :
        (rec ? fipsd_active_peer_link_machine(rec->peer) : NULL);
    if (p->worker_sent) {
        /* Sent from the worker on its submit-time pair under an unmoved gate
         * (fipsd_dp_gate): the send the completion below would have made. */
        bloom_result(h, rec, p, j, p->send_rc == 0);
        if (p->send_rc == 0) link_sent(h, rec, h->running ? m : NULL, p, j, p->body + j->output_size);
        else { send_unsent(h, rec, p); fipsd_dp_reject_frame(h, FIPSD_DP_SEND); ++h->counters.send_failed; }
        host_complete(h, p, p->send_rc == 0);
        FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
    }
    if (!h->running || (!p->farewell && (!m || !generation_matches(m, p)))) {
        if (j->operation == FIPSD_CRYPTO_SEAL) send_unsent(h, rec, p);
        bloom_result(h, rec, p, j, false);
        host_complete(h, p, false);
        ++h->dataplane->stats.stale; FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
    }
    if (j->result != FIPS_NOISE_OK) {
        if (j->operation == FIPSD_CRYPTO_OPEN && p->session && fipsd_dp_open_retry(h, p)) FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
        /* Every held session epoch refused it (upstream FrameUnauthenticated). */
        if (j->operation == FIPSD_CRYPTO_OPEN && p->session) hs_session_seen(h, &p->peer, &p->carrier, false);
        if (j->operation == FIPSD_CRYPTO_SEAL) send_unsent(h, rec, p);
        bloom_result(h, rec, p, j, false);
        host_complete(h, p, false);
        ++h->dataplane->stats.authentication_failed;
        fipsd_dp_reject_frame(h, j->operation == FIPSD_CRYPTO_OPEN ? FIPSD_DP_AUTH : FIPSD_DP_SEND);
        FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
    }
    size_t len = p->body + j->output_size;
    if (j->operation == FIPSD_CRYPTO_SEAL) {
        bool ok;
        if (p->session) {
            fips_session_datagram dg; fips_session_datagram_init(&dg, h->me, p->peer, p->output, len);
            ok = fipsd_dp_route(h, &dg, NULL, false, p);
            session_ext *x = hs_session_ext(h, entry);
            if (ok && x && x->mmp_live) fips_mmp_sender_record_sent(&x->mmp.roles.sender, j->counter, p->timestamp, len);
            if (ok && !p->prompt) {
                fips_rekey_env env; hs_env(h, &env, 0); hs_outputs_clear(&h->session_out);
                if (fips_rekey_step(m, hs_now(h), (fips_rekey_input){.kind = FIPS_REKEY_IN_DataSent}, &env, &h->session_out) == FIPS_OK)
                    (void)hs_session_execute(h, entry, NULL, 0);
            }
        } else {
            fipsd_transport *t = hs_transport(h, p->transport);
            /* Workers only seal bytes. Resolve ordinary traffic on the
             * dispatcher at completion, so a job queued before a switch cannot
             * send via its captured old pair. Path control is deliberately
             * addressed, but a released path must not send queued probes. */
            if (rec && !p->farewell) {
                if (p->path_message) {
                    if (rec->path_live && fips_path_set_find(&rec->path->set, p->transport, &p->endpoint) == SIZE_MAX) {
                        send_unsent(h, rec, p);
                        ++h->dataplane->stats.stale; FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
                    }
                } else {
                    const fipsd_peer_info *info = fipsd_active_peer_info(rec->peer);
                    p->transport = info->transport; p->endpoint = info->addr;
                }
                t = hs_transport(h, p->transport);
                uint16_t mtu = p->path_message && t ? t->ops->mtu(t, &p->endpoint) :
                    fipsd_dp_link_mtu(h, rec, p->transport, &p->endpoint);
                if (len > mtu) {
                    send_unsent(h, rec, p);
                    bloom_result(h, rec, p, j, false);
                    host_complete(h, p, false);
                    fipsd_dp_reject_frame(h, FIPSD_DP_MTU); FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
                }
            }
            /* A farewell is sealed as its link's removal begins, and the node
             * closes the link's connection in that same step, so it returns
             * here after the close. It goes only on a connection the transport
             * still holds: one that connects on a miss (BLE, as upstream
             * send_lane) must not dial the address the node just closed, which
             * upstream never meets because it sends the farewell before the
             * close (nostrc-n8pt0). */
            if (p->farewell && t && t->ops->connection_state &&
                t->ops->connection_state(t, &p->endpoint) != FIPSD_TRANSPORT_CONN_CONNECTED) t = NULL;
            ok = t && fipsd_transport_send_lane(t, p->path_message ? FIPSD_TRANSPORT_LANE_CONTROL :
                FIPSD_TRANSPORT_LANE_DATA, &p->endpoint, p->output, len) == 0;
            bloom_result(h, rec, p, j, ok);
            if (ok) link_sent(h, rec, m, p, j, len);
        }
        if (!ok) { send_unsent(h, rec, p); fipsd_dp_reject_frame(h, FIPSD_DP_SEND); ++h->counters.send_failed; }
        /* A successful FSP completion handed ownership to the link job. */
        if (!p->session || !ok) host_complete(h, p, ok);
        FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
    }
    /* AEAD succeeded, but the tag and replay window may have changed since
     * dispatch. Only this dispatcher-side machine input can mark the window. */
    memcpy(p->output, p->ad, p->body);
    fips_rekey_input in = {.kind = FIPS_REKEY_IN_AuthenticatedFrame, .tag = p->tag,
        .buf = p->output, .bytes = p->output, .len = len,
        .hint = {j->counter, p->k, (uint32_t)j->token, p->body}};
    if (p->session) {
        peer_rec *carrier = hs_rec_find(h, &p->carrier);
        if (!carrier) { ++h->dataplane->stats.stale; FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true); }
        session_ext *x = hs_session_ext(h, entry); if (x) x->carrier = carrier->addr;
        fips_rekey_env env; hs_env(h, &env, 0); hs_outputs_clear(&h->session_out);
        if (fips_rekey_step(m, hs_now(h), in, &env, &h->session_out) == FIPS_OK) {
            (void)hs_session_execute(h, entry, p->output, len);
        }
    } else {
        link_exec_result result = {.counter = j->counter};
        (void)hs_link_step(h, rec, in, &p->endpoint, p->output, len, &result);
        if (result.teardown) hs_remove_peer(h, rec, FIPS_REKEY_CLOSE_Admin, false, FIPS_FMP_ProtocolError);
        else if (result.delivered && result.begin <= result.end && result.end <= len) {
            h->dataplane->preopened = p->fsp_tried ? p : NULL;
            fipsd_dp_link_deliver(h, rec, p, p->output + result.begin, result.end - result.begin);
            h->dataplane->preopened = NULL;
        }
    }
    /* No publish per authenticated frame: state transitions (session up/down,
     * link teardown, tree/bloom/lookup/path/rekey handlers) mark the snapshot
     * dirty themselves; counters and link statistics are published from the
     * tick, as upstream does. A per-packet snapshot build was the dataplane's
     * dominant cost (nostrc-pxwaj). */
    FIPSD_PERF_RETURN(perf_start, LINK_DISPATCH, true);
}
