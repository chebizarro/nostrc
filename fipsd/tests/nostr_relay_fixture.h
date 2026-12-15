#ifndef FIPSD_NOSTR_RELAY_FIXTURE_H
#define FIPSD_NOSTR_RELAY_FIXTURE_H
#include <stdbool.h>
#include <stddef.h>
typedef struct fixture fixture;
typedef enum { INJECT, SEED, CLEAR, CHALLENGE, CLOSE_SUBS, REJECT_PUBLISH, AUTH_CLOSED, DISCONNECT, HOLD_EOSE, RELEASE_EOSE, STOP, QUERY,
    REJECT_KIND, NIP11_MODE, COUNTS, SEED_FORGED, ARM_ON_REQ, REFUSE_REQ, MAX_FILTERS, REQ_COUNTS, MAX_SUBS,
    /* Unstored, on the open REQs whose filters it matches / does not match. */
    INJECT_MATCHING, INJECT_STRAY } operation;
fixture *fixture_start(void);
const char *fixture_url(fixture *, size_t index);
void fixture_call(fixture *, operation, int relay, const char *json);
void fixture_destroy(fixture *);
/* Barrier for the first one-result refetch REQ seen at this relay. */
void fixture_wait_refetch_req(fixture *, size_t index);
/* Every accepted EVENT of `kind` by `author` (x-only hex) at relay `index`,
 * replaceable ones included (stored on each publish): how many, and the last
 * as JSON (owned; NULL when none). Ordered after every earlier OK it sent. */
char *fixture_latest(fixture *, size_t index, int kind, const char *author, size_t *count);
/* Answer the next `count` EVENTs of `kind` at relay `index` with OK false and
 * `reason` (a NIP-01 prefixed string); count < 0: every one. */
void fixture_reject(fixture *, size_t index, int kind, int count, const char *reason);
/* NIP-11 at relay `index`: fail the next `failures` fetches with 503; when
 * `unsupported`, serve a document without NIP-40. Set before a client starts. */
void fixture_nip11(fixture *, size_t index, int failures, bool unsupported);
/* At relay `index`: EVENTs refused by fixture_reject, NIP-11 requests seen.
 * Ordered after every earlier frame the relay handled. */
void fixture_counts(fixture *, size_t index, size_t *rejected, size_t *nip11);
/* nostrc-da3zw: at relay `index`, fan the (ephemeral) event `json` out to
 * the matching subscriptions when the next REQ arrives, before the relay
 * registers it: the gap of a re-REQ that drops its old subscription first. */
void fixture_arm_on_req(fixture *, size_t index, const char *json);
/* Barrier for that fan-out: the subscriptions it reached, and how many were
 * open (all clients) when that REQ arrived. */
void fixture_wait_req_fanout(fixture *, size_t index, size_t *reached, size_t *open);
/* At relay `index`, answer the next REQ with CLOSED `reason` (a NIP-01
 * prefixed string) instead of registering it. */
void fixture_refuse_req(fixture *, size_t index, const char *reason);
/* Barrier for that refusal: how many subscriptions were open (all clients). */
size_t fixture_wait_req_refused(fixture *, size_t index);
/* nostrc-bubmr: relay `index` advertises NIP-11 limitation.max_filters
 * `max` (default 2) and enforces it: a REQ with more filters is answered
 * CLOSED "error: too many filters" and never registered. Set before a
 * client starts. */
void fixture_max_filters(fixture *, size_t index, int max);
/* At relay `index`: REQs seen, and how many exceeded max_filters. Ordered
 * after every earlier frame the relay handled. */
void fixture_req_counts(fixture *, size_t index, size_t *reqs, size_t *over_cap);
/* nostrc-iyyk8: relay `index` enforces `max` subscriptions per connection
 * (default 8): a REQ under a new id while `max` are open is answered CLOSED
 * "error: too many subscriptions" and never registered. Its NIP-11
 * limitation.max_subscriptions says `max` when `stated`, nothing otherwise.
 * Set before a client starts. */
void fixture_max_subscriptions(fixture *, size_t index, int max, bool stated);
/* At relay `index`: REQs refused for max_subscriptions. Ordered as above. */
size_t fixture_subs_refused(fixture *, size_t index);
#endif
