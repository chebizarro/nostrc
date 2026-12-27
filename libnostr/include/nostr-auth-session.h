#ifndef NOSTR_AUTH_SESSION_H
#define NOSTR_AUTH_SESSION_H

#include "nostr-export.h"
#include "nostr-relay.h" /* NostrRelayAuthState, NostrRelayAuthPolicy */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ========================================================================
 * Transport-neutral NIP-42 client session (nostrc-090as). Since: 2.7
 *
 * The per-connection NIP-42 state machine of NostrRelay (see nostr-relay.h,
 * "NIP-42 authentication session") without the connection: no I/O, no
 * threads, no locks. A transport that does not use NostrRelay (a libsoup or
 * proxied WebSocket, a test double) feeds it the relay's frames and performs
 * the writes it asks for, so every transport answers AUTH the same way:
 *
 *  - one session per relay URL; nostr_auth_session_new_connection() at each
 *    new connection forgets the challenge, the attempt and the holds;
 *  - a challenge is only recorded; ON_DEMAND signs once the relay has
 *    refused something with "auth-required:" (ON_CHALLENGE at once), at most
 *    once per challenge, with the caller's identity;
 *  - the template is kind 22242 with ["relay",url], ["challenge",c] and a
 *    per-attempt ["nonce",n]; the signed event is verified locally (id,
 *    signature, kind, tags, nonce, empty content, created_at within ten
 *    minutes, expected pubkey) before the caller may send ["AUTH",event];
 *  - the result is the relay's OK for that AUTH event id only;
 *  - a request refused "auth-required:" is held, keyed by the caller (a
 *    subscription id, an event id), until the AUTH ends: on OK true each hold
 *    resolves RETRY (re-issue it once on this connection), otherwise REPORT
 *    (report the held refusal). A refusal after this challenge's AUTH ended
 *    (accepted, rejected or failed) is reported at once: the identity is not
 *    enough, or the attempt already failed, and nothing escalates.
 *
 * Frames carry the connection generation they arrived on (0: the current
 * one); a frame of an earlier connection changes nothing. Holds are keyed
 * per request, so a caller with several subscriptions on one connection can
 * route each refusal and retry by subscription id.
 *
 * Not thread-safe: the owner serializes every call (e.g. on one main
 * context). Resolutions are queued and taken with
 * nostr_auth_session_pop_resolution(), so a caller whose reporting may
 * cancel it can stop between two.
 * ======================================================================== */

typedef struct NostrAuthSession NostrAuthSession;

/**
 * NostrAuthSessionFlags:
 * @NOSTR_AUTH_SESSION_REPORT_UNCHALLENGED: a refusal that arrives before any
 *   challenge on the connection is not held: it is returned as
 *   NOSTR_AUTH_REFUSAL_REPORT_RETRY_PENDING (report it now) and still
 *   retried once after a later challenge's AUTH is accepted. Without it such
 *   a refusal is held until a challenge arrives or the caller gives up
 *   (nostr_auth_session_fail()).
 */
typedef enum {
    NOSTR_AUTH_SESSION_DEFAULT = 0,
    NOSTR_AUTH_SESSION_REPORT_UNCHALLENGED = 1u << 0
} NostrAuthSessionFlags;

/**
 * NostrAuthRefusal:
 * @NOSTR_AUTH_REFUSAL_REPORT: report the refusal now: not "auth-required:",
 *   AUTH disabled, or this challenge's AUTH already ended
 * @NOSTR_AUTH_REFUSAL_HELD: held; resolved RETRY or REPORT when the AUTH ends
 * @NOSTR_AUTH_REFUSAL_REPORT_RETRY_PENDING: see
 *   NOSTR_AUTH_SESSION_REPORT_UNCHALLENGED
 * @NOSTR_AUTH_REFUSAL_STALE: the frame belongs to an earlier connection
 */
typedef enum {
    NOSTR_AUTH_REFUSAL_REPORT = 0,
    NOSTR_AUTH_REFUSAL_HELD,
    NOSTR_AUTH_REFUSAL_REPORT_RETRY_PENDING,
    NOSTR_AUTH_REFUSAL_STALE
} NostrAuthRefusal;

/**
 * NostrAuthOkMatch:
 * @NOSTR_AUTH_OK_NOT_OURS: not the answer to this connection's AUTH event
 * @NOSTR_AUTH_OK_ACCEPTED: OK true for our AUTH; holds resolve RETRY
 * @NOSTR_AUTH_OK_REJECTED: OK false for our AUTH; holds resolve REPORT
 * @NOSTR_AUTH_OK_SUPERSEDED: the late answer to an AUTH this connection sent
 *   before it was dropped (new challenge, identity change, fail()); it
 *   changes nothing, and the caller should not report it as another OK
 */
typedef enum {
    NOSTR_AUTH_OK_NOT_OURS = 0,
    NOSTR_AUTH_OK_ACCEPTED,
    NOSTR_AUTH_OK_REJECTED,
    NOSTR_AUTH_OK_SUPERSEDED
} NostrAuthOkMatch;

typedef enum {
    NOSTR_AUTH_HOLD_RETRY = 0,  /* re-issue the request once on this connection */
    NOSTR_AUTH_HOLD_REPORT      /* the AUTH did not succeed: report the refusal */
} NostrAuthHoldAction;

/**
 * NostrAuthResolution:
 * @action: what to do with the held request
 * @key: the caller's key given to nostr_auth_session_refused()
 * @reason: the held refusal; NULL when it was reported already
 *   (NOSTR_AUTH_REFUSAL_REPORT_RETRY_PENDING)
 * @detail: REPORT only: why the AUTH ended (the relay's OK message, a local
 *   failure); NULL for RETRY
 *
 * Owned by the caller after nostr_auth_session_pop_resolution(); release
 * with nostr_auth_resolution_clear().
 */
typedef struct {
    NostrAuthHoldAction action;
    char *key;
    char *reason;
    char *detail;
} NostrAuthResolution;

/* @relay_url: the URL the AUTH event names. NULL on allocation failure. */
NOSTR_API NostrAuthSession *nostr_auth_session_new(const char *relay_url,
                                                   NostrRelayAuthPolicy policy,
                                                   unsigned flags);
NOSTR_API void nostr_auth_session_free(NostrAuthSession *session);

/**
 * nostr_auth_session_set_identity:
 * @enabled: whether this connection authenticates at all; false: every
 *   refusal is reported and pending holds resolve REPORT
 * @identity_generation: the caller's identity/account generation
 * @expected_pubkey: (nullable): 64-hex pubkey put in the template and
 *   required of the signed event; NULL for a key chosen at signing time
 *
 * A change drops an attempt being signed or awaiting its OK (its late
 * completion or OK is ignored). Requests still held are then answered under
 * the new identity. Setting the same identity again changes nothing.
 *
 * Returns: the new attempt to sign, or 0
 */
NOSTR_API uint64_t nostr_auth_session_set_identity(NostrAuthSession *session, bool enabled,
                                                   uint64_t identity_generation,
                                                   const char *expected_pubkey);

/* A new connection: returns its generation. Forgets the challenge, the
 * attempt, the holds and unread resolutions (the disconnect supersedes them). */
NOSTR_API uint64_t nostr_auth_session_new_connection(NostrAuthSession *session);

/**
 * nostr_auth_session_challenge:
 *
 * ["AUTH",challenge] on @connection_generation (0: current). A different
 * challenge starts a new auth generation (an attempt for the old one is
 * dropped); the same one again changes nothing.
 *
 * Returns: the attempt to sign now (see nostr_auth_session_attempt_template()),
 *   or 0
 */
NOSTR_API uint64_t nostr_auth_session_challenge(NostrAuthSession *session,
                                                uint64_t connection_generation,
                                                const char *challenge);

/**
 * nostr_auth_session_refused:
 * @key: the refused request (subscription id, event id); never NULL
 * @reason: (nullable): the CLOSED or OK false message
 * @attempt_out: (out) (optional): the attempt to sign now, or 0
 */
NOSTR_API NostrAuthRefusal nostr_auth_session_refused(NostrAuthSession *session,
                                                      uint64_t connection_generation,
                                                      const char *key, const char *reason,
                                                      uint64_t *attempt_out);

/* The unsigned template of @attempt (compact JSON, free()), or NULL once the
 * attempt is no longer the one being signed. */
NOSTR_API char *nostr_auth_session_attempt_template(const NostrAuthSession *session,
                                                    uint64_t attempt);

/**
 * nostr_auth_session_signed:
 * @signed_event_json: (nullable): the signed template, or NULL if signing failed
 * @error_message: (nullable): why signing failed
 * @event_id_out: (out) (optional): the AUTH event id when it must be sent
 *
 * Finishes @attempt. A stale attempt changes nothing. Otherwise the event is
 * verified; on success the session is SENT and the caller must now write
 * ["AUTH",@signed_event_json] on the connection (a write failure is
 * nostr_auth_session_fail()); on failure it is FAILED and holds resolve
 * REPORT.
 *
 * Returns: true if the caller must send the AUTH
 */
NOSTR_API bool nostr_auth_session_signed(NostrAuthSession *session, uint64_t attempt,
                                         const char *signed_event_json,
                                         const char *error_message, char event_id_out[65]);

/* The relay's OK. Only an OK for the AUTH event in flight on this
 * connection matches. */
NOSTR_API NostrAuthOkMatch nostr_auth_session_ok(NostrAuthSession *session,
                                                 uint64_t connection_generation,
                                                 const char *event_id, bool ok,
                                                 const char *reason);

/**
 * nostr_auth_session_fail:
 * @why: (nullable): the local reason, reported as the resolutions' detail
 *
 * Gives up the AUTH this connection is waiting for: an attempt being signed
 * or sent ends FAILED (its challenge is not answered again), and every hold
 * resolves REPORT. For a failed AUTH write, a transport error, a change of
 * identity policy or a caller deadline.
 *
 * Returns: false if nothing was pending
 */
NOSTR_API bool nostr_auth_session_fail(NostrAuthSession *session, const char *why);

/* Takes the oldest resolution; false when there is none. */
NOSTR_API bool nostr_auth_session_pop_resolution(NostrAuthSession *session,
                                                 NostrAuthResolution *out);
NOSTR_API void nostr_auth_resolution_clear(NostrAuthResolution *resolution);

/* Queries (current connection). */
NOSTR_API NostrRelayAuthState nostr_auth_session_get_state(const NostrAuthSession *session);
NOSTR_API uint64_t nostr_auth_session_get_connection_generation(const NostrAuthSession *session);
NOSTR_API uint64_t nostr_auth_session_get_auth_generation(const NostrAuthSession *session);
/* The current challenge, or NULL. */
NOSTR_API const char *nostr_auth_session_get_challenge(const NostrAuthSession *session);
/* SIGNING or SENT. */
NOSTR_API bool nostr_auth_session_in_flight(const NostrAuthSession *session);
/* Some AUTH of this connection was accepted (stays true across a re-challenge). */
NOSTR_API bool nostr_auth_session_is_authenticated(const NostrAuthSession *session);
/* AUTH events of this connection the relay answered with OK false. */
NOSTR_API unsigned nostr_auth_session_get_rejections(const NostrAuthSession *session);
/* Whether @key is held (or awaits its retry); NULL @key: any. */
NOSTR_API bool nostr_auth_session_is_held(const NostrAuthSession *session, const char *key);

#ifdef __cplusplus
}
#endif

#endif /* NOSTR_AUTH_SESSION_H */
