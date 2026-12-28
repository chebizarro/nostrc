/*
 * libmarmot - MIP-03: Group Messages
 *
 * Creates and processes kind:445 group events. Group events contain
 * MLS messages (application messages, proposals, commits) encrypted with
 * ChaCha20-Poly1305 under MLS-Exporter("marmot", "group-event", 32) of their
 * epoch (MIP-03; see marmot_group_event_encrypt() below).
 *
 * Encryption flow (MIP-03):
 *   1. Wrap inner event (unsigned Nostr event) as an MLS PrivateMessage
 *   2. Encrypt it: base64(nonce || ChaCha20-Poly1305(key, nonce, msg, ""))
 *   3. Build kind:445 event with a fresh ephemeral pubkey
 *   4. h-tag carries nostr_group_id for routing
 *
 * Decryption flow:
 *   1. Parse kind:445 event, extract "h" tag → find group
 *   2. Decrypt with the key of the current or a recent epoch
 *   3. Extract inner event JSON from the MLS PrivateMessage
 *   4. Validate sender identity
 *
 * Raw inner JSON (no MLS framing) is accepted only when
 * MarmotConfig.allow_legacy_raw_messages is enabled.
 *
 * SPDX-License-Identifier: MIT
 */

#include "marmot-internal.h"
#include "commits.h"
#include "proposals.h"
#include "send_guard.h"
#include "mls/mls_group.h"
#include "mls/mls-internal.h"
#include <nostr-event.h>
#include <nostr-tag.h>
#include <sodium.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* ──────────────────────────────────────────────────────────────────────────
 * Constants
 * ──────────────────────────────────────────────────────────────────────── */

/* Maximum number of past epochs to search when decrypting out-of-order messages */
#define MAX_EPOCH_LOOKBACK 5

/* ──────────────────────────────────────────────────────────────────────────
 * Internal base64 helpers
 * ──────────────────────────────────────────────────────────────────────── */

static char *
msg_base64_encode(const uint8_t *data, size_t len)
{
    size_t b64_maxlen = sodium_base64_ENCODED_LEN(len, sodium_base64_VARIANT_ORIGINAL);
    char *out = malloc(b64_maxlen);
    if (!out) return NULL;
    sodium_bin2base64(out, b64_maxlen, data, len, sodium_base64_VARIANT_ORIGINAL);
    return out;
}

static uint8_t *
msg_base64_decode(const char *b64, size_t *out_len)
{
    if (!b64 || !out_len) return NULL;
    size_t b64_len = strlen(b64);
    size_t max_bin = (b64_len / 4) * 3 + 3;
    uint8_t *out = malloc(max_bin);
    if (!out) return NULL;

    size_t bin_len = 0;
    if (sodium_base642bin(out, max_bin, b64, b64_len,
                          NULL, &bin_len, NULL,
                          sodium_base64_VARIANT_ORIGINAL) != 0) {
        free(out);
        return NULL;
    }
    *out_len = bin_len;
    return out;
}

/* Whether a decrypted kind:445 holds a handshake MLSMessage (a Commit or a
 * Proposal) rather than an application message: any PublicMessage (RFC 9420
 * section 6.2 carries no application data), or a PrivateMessage whose
 * content_type -- in its clear header, section 6.3 -- is one. libmarmot
 * sends Commits as PublicMessages; MDK 0.8 as PrivateMessages (OpenMLS
 * MIXED_CIPHERTEXT, nostrc-7gx7). Routing only: nothing here is
 * authenticated. */
static bool
is_handshake(const uint8_t *msg, size_t len)
{
    if (len < 4 || msg[0] != 0x00 || msg[1] != 0x01 || msg[2] != 0x00) return false;
    if (msg[3] == MLS_WIRE_FORMAT_PUBLIC_MESSAGE) return true;
    if (msg[3] != MLS_WIRE_FORMAT_PRIVATE_MESSAGE) return false;
    MlsTlsReader r;
    mls_tls_reader_init(&r, msg + 4, len - 4);
    size_t gid_len = 0;
    uint64_t epoch = 0;
    uint8_t content_type = 0;
    if (mls_tls_read_vli(&r, &gid_len) != 0 || mls_tls_reader_remaining(&r) < gid_len)
        return false;
    r.pos += gid_len;
    if (mls_tls_read_u64(&r, &epoch) != 0 || mls_tls_read_u8(&r, &content_type) != 0)
        return false;
    return content_type == MLS_CONTENT_TYPE_COMMIT || content_type == MLS_CONTENT_TYPE_PROPOSAL;
}

/* ──────────────────────────────────────────────────────────────────────────
 * kind:445 content encryption (MIP-03, marmot-protocol/marmot #48)
 *
 *   key     = MLS-Exporter("marmot", "group-event", 32) of the event's epoch
 *   content = base64(nonce || ChaCha20-Poly1305(key, nonce, MLSMessage, aad ""))
 *
 * with a fresh random 12-byte nonce per event. `exporter_secret` is the
 * epoch's RFC 9420 exporter_secret (what storage keeps per epoch); the key is
 * derived from it here. libmarmot 0.10.0 and older NIP-44-encrypted with that
 * raw exporter_secret as a secp256k1 key, which no other implementation reads
 * (nostrc-7gx7); that format is neither written nor read any more.
 * ──────────────────────────────────────────────────────────────────────── */

#define GROUP_EVENT_NONCE_LEN 12u
#define GROUP_EVENT_MIN_LEN   (GROUP_EVENT_NONCE_LEN + crypto_aead_chacha20poly1305_ietf_ABYTES)

static int
group_event_key(const uint8_t exporter_secret[32], uint8_t key[32])
{
    static const char context[] = "group-event";
    return mls_exporter(exporter_secret, "marmot", (const uint8_t *)context,
                        sizeof context - 1, key, 32);
}

int
marmot_group_event_encrypt(const uint8_t exporter_secret[32],
                           const uint8_t *plaintext, size_t plaintext_len,
                           char **out_base64)
{
    if (!exporter_secret || !out_base64) return -1;
    *out_base64 = NULL;
    uint8_t key[32];
    if (group_event_key(exporter_secret, key) != 0) return -1;
    int rc = marmot_group_event_encrypt_with_key(key, plaintext, plaintext_len, out_base64);
    sodium_memzero(key, sizeof key);
    return rc;
}

int
marmot_group_event_encrypt_with_key(const uint8_t key[32],
                                    const uint8_t *plaintext, size_t plaintext_len,
                                    char **out_base64)
{
    if (!key || (!plaintext && plaintext_len) || !out_base64) return -1;
    *out_base64 = NULL;
    if (plaintext_len > SIZE_MAX - GROUP_EVENT_MIN_LEN) return -1;
    size_t combined_len = GROUP_EVENT_MIN_LEN + plaintext_len;
    uint8_t *combined = malloc(combined_len);
    if (!combined) return -1;
    randombytes_buf(combined, GROUP_EVENT_NONCE_LEN);
    unsigned long long ct_len = 0;
    int rc = crypto_aead_chacha20poly1305_ietf_encrypt(
        combined + GROUP_EVENT_NONCE_LEN, &ct_len, plaintext, plaintext_len,
        NULL, 0, NULL, combined, key);
    if (rc == 0)
        *out_base64 = msg_base64_encode(combined, GROUP_EVENT_NONCE_LEN + (size_t)ct_len);
    free(combined);
    return *out_base64 ? 0 : -1;
}

int
marmot_group_event_decrypt(const uint8_t exporter_secret[32],
                           const char *base64_payload,
                           uint8_t **out_plaintext, size_t *out_len)
{
    if (!exporter_secret) return -1;
    uint8_t key[32];
    if (group_event_key(exporter_secret, key) != 0) return -1;
    int rc = marmot_group_event_decrypt_with_key(key, base64_payload, out_plaintext, out_len);
    sodium_memzero(key, sizeof key);
    return rc;
}

int
marmot_group_event_decrypt_with_key(const uint8_t key[32], const char *base64_payload,
                                    uint8_t **out_plaintext, size_t *out_len)
{
    if (!key || !base64_payload || !out_plaintext || !out_len) return -1;
    *out_plaintext = NULL;
    *out_len = 0;
    size_t combined_len = 0;
    uint8_t *combined = msg_base64_decode(base64_payload, &combined_len);
    if (!combined) return -1;                       /* invalid base64: dropped */
    if (combined_len < GROUP_EVENT_MIN_LEN) {       /* no room for nonce and tag */
        free(combined);
        return -1;
    }
    size_t pt_max = combined_len - GROUP_EVENT_MIN_LEN;
    uint8_t *pt = malloc(pt_max ? pt_max : 1);
    unsigned long long pt_len = 0;
    int rc = pt ? crypto_aead_chacha20poly1305_ietf_decrypt(
                      pt, &pt_len, NULL, combined + GROUP_EVENT_NONCE_LEN,
                      combined_len - GROUP_EVENT_NONCE_LEN, NULL, 0, combined, key)
                : -1;
    free(combined);
    if (rc != 0) {   /* authentication failed: nothing of it is exposed */
        free(pt);
        return -1;
    }
    *out_plaintext = pt;
    *out_len = (size_t)pt_len;
    return 0;
}

/* ──────────────────────────────────────────────────────────────────────────
 * Internal: Load / save MLS group state from storage
 *
 * Mirrors the helpers in groups.c but kept local to avoid exposing them.
 * ──────────────────────────────────────────────────────────────────────── */

static int
msg_load_mls_group(Marmot *m, const MarmotGroupId *gid, MlsGroup *out)
{
    if (!m->storage || !m->storage->mls_load) return -1;

    uint8_t *state_data = NULL;
    size_t state_len = 0;
    MarmotError err = m->storage->mls_load(m->storage->ctx, "mls_group",
                                            gid->data, gid->len,
                                            &state_data, &state_len);
    if (err != MARMOT_OK || !state_data) return -1;

    int rc = mls_group_deserialize(state_data, state_len, out);
    sodium_memzero(state_data, state_len);   /* epoch secrets */
    free(state_data);
    if (rc == 0) marmot_mls_apply_config(m, out);
    return rc;
}

/* A stored MLS state record as it was before this operation replaced it.  A
 * received message's ratchet step must not outlive the message: if a later
 * write of the operation fails, the record is written back (with the
 * storage transaction hooks the rollback restores it anyway), so the message
 * can be processed again instead of being lost with its consumed key
 * (nostrc-ai04). */
typedef struct {
    const char *label;   /* NULL: nothing to restore */
    uint8_t    *blob;
    size_t      len;
} StateUndo;

static void
state_undo_clear(StateUndo *u)
{
    if (u->blob) {
        sodium_memzero(u->blob, u->len);
        free(u->blob);
    }
    memset(u, 0, sizeof(*u));
}

/* Keep `label`'s record of `gid` as it is now. */
static void
state_undo_capture(Marmot *m, const MarmotGroupId *gid, const char *label, StateUndo *u)
{
    state_undo_clear(u);
    uint8_t *blob = NULL;
    size_t len = 0;
    if (m->storage->mls_load(m->storage->ctx, label, gid->data, gid->len, &blob,
                             &len) == MARMOT_OK && blob) {
        u->label = label;
        u->blob = blob;
        u->len = len;
    } else if (blob) {
        sodium_memzero(blob, len);
        free(blob);
    }
}

/* The operation failed after replacing the record: put it back. */
static void
state_undo_apply(Marmot *m, const MarmotGroupId *gid, StateUndo *u)
{
    if (u->label)
        (void)m->storage->mls_store(m->storage->ctx, u->label, gid->data, gid->len,
                                    u->blob, u->len);
    state_undo_clear(u);
}

static int
msg_save_mls_group(Marmot *m, const MlsGroup *mls)
{
    if (!m->storage || !m->storage->mls_store) return -1;

    uint8_t *state_data = NULL;
    size_t state_len = 0;
    if (mls_group_serialize(mls, &state_data, &state_len) != 0)
        return -1;

    MarmotError err = m->storage->mls_store(m->storage->ctx, "mls_group",
                                             mls->group_id, mls->group_id_len,
                                             state_data, state_len);
    sodium_memzero(state_data, state_len);
    free(state_data);
    return (err == MARMOT_OK) ? 0 : -1;
}

/* ──────────────────────────────────────────────────────────────────────────
 * Internal: free stack-allocated NostrEvent fields
 * ──────────────────────────────────────────────────────────────────────── */

static void
free_stack_event(NostrEvent *ev)
{
    free(ev->id);
    free(ev->pubkey);
    free(ev->content);
    free(ev->sig);
    nostr_tags_free(ev->tags);
    memset(ev, 0, sizeof(*ev));
}

/* ──────────────────────────────────────────────────────────────────────────
 * Internal: parse kind:445 event and extract group routing info
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct {
    char    *content;             /* MIP-03 encrypted content (base64) */
    uint8_t  nostr_group_id[32]; /* from "h" tag */
    bool     has_group_id;
    int64_t  created_at;
    char    *event_id;           /* hex event ID (transferred) */
    char    *pubkey;             /* hex pubkey (ephemeral, transferred) */
} ParsedGroupEvent;

static void
parsed_group_event_clear(ParsedGroupEvent *ev)
{
    free(ev->content);
    free(ev->event_id);
    free(ev->pubkey);
    memset(ev, 0, sizeof(*ev));
}

/* How a kind:445 reached us, which decides how it is authenticated. */
typedef enum {
    /* From a relay (or any untrusted transport): the event id must be its
     * canonical NIP-01 hash and the Schnorr signature by its (ephemeral)
     * pubkey must verify (transports/nostr.md, nostrc-6r6s). */
    GROUP_EVENT_SIGNED,
    /* A rumor the caller took out of a NIP-59 gift wrap whose seal it
     * verified: unsigned by design.  A declared id must still be canonical;
     * a missing one is computed. */
    GROUP_EVENT_RUMOR
} GroupEventOrigin;

/* The canonical id of `event` checked as `origin` requires, into `id`
 * (65 bytes).  MARMOT_ERR_EVENT for a malformed or non-canonical id,
 * MARMOT_ERR_SIGNATURE for a missing or invalid signature. */
static MarmotError
authenticate_group_event(const NostrEvent *event, GroupEventOrigin origin,
                         char id[65])
{
    NostrEventValidationStatus st;
    if (origin == GROUP_EVENT_SIGNED)
        st = nostr_event_validate(event, id);
    else if (event->id)
        st = nostr_event_validate_id(event, id);   /* a declared id must be canonical */
    else
        st = nostr_event_compute_id(event, id);
    switch (st) {
    case NOSTR_EVENT_VALIDATION_OK:
        return MARMOT_OK;
    case NOSTR_EVENT_VALIDATION_MISSING_FIELD:
        /* validate() requires id, pubkey and sig; the others only what
         * the hash covers. */
        return origin == GROUP_EVENT_SIGNED ? MARMOT_ERR_SIGNATURE : MARMOT_ERR_EVENT;
    case NOSTR_EVENT_VALIDATION_BAD_SIGNATURE_FORMAT:
    case NOSTR_EVENT_VALIDATION_SIGNATURE_INVALID:
        return MARMOT_ERR_SIGNATURE;
    default:
        return MARMOT_ERR_EVENT;   /* bad or non-canonical id, bad pubkey, limits */
    }
}

static MarmotError
parse_group_event(const char *event_json, GroupEventOrigin origin,
                  ParsedGroupEvent *out)
{
    memset(out, 0, sizeof(*out));

    NostrEvent event;
    memset(&event, 0, sizeof(event));
    if (!nostr_event_deserialize_compact(&event, event_json, NULL))
        return MARMOT_ERR_DESERIALIZATION;

    /* Verify kind */
    if (event.kind != MARMOT_KIND_GROUP_MESSAGE) {
        free_stack_event(&event);
        return MARMOT_ERR_UNEXPECTED_EVENT;
    }

    /* Extract content */
    if (!event.content || strlen(event.content) == 0) {
        free_stack_event(&event);
        return MARMOT_ERR_DESERIALIZATION;
    }

    /* Extract "h" tag (nostr_group_id) */
    if (event.tags) {
        for (size_t i = 0; i < nostr_tags_size(event.tags); i++) {
            NostrTag *tag = nostr_tags_get(event.tags, i);
            if (nostr_tag_size(tag) >= 2 &&
                strcmp(nostr_tag_get_key(tag), "h") == 0) {
                const char *gid_hex = nostr_tag_get_value(tag);
                if (gid_hex && strlen(gid_hex) == 64) {
                    if (marmot_hex_decode(gid_hex, out->nostr_group_id, 32) == 0) {
                        out->has_group_id = true;
                    }
                    /* If decode fails, has_group_id remains false and will be caught below */
                }
                break;
            }
        }
    }
    if (!out->has_group_id) {
        free_stack_event(&event);
        memset(out, 0, sizeof(*out));
        return MARMOT_ERR_MISSING_GROUP_ID_TAG;
    }

    /* Authenticate before anything reads storage or tries a key, so a
     * rejected event changes nothing.  From here on the id is the canonical
     * one: it keys the processed markers. */
    {
        char canonical_id[65] = { 0 };
        MarmotError aerr = authenticate_group_event(&event, origin, canonical_id);
        char *id = aerr == MARMOT_OK ? strdup(canonical_id) : NULL;
        if (aerr == MARMOT_OK && !id) aerr = MARMOT_ERR_MEMORY;
        if (aerr != MARMOT_OK) {
            free_stack_event(&event);
            memset(out, 0, sizeof(*out));
            return aerr;
        }
        free(event.id);
        event.id = id;
    }

    /* Transfer ownership of fields we need */
    out->content = event.content;     event.content = NULL;
    out->event_id = event.id;         event.id = NULL;
    out->pubkey = event.pubkey;       event.pubkey = NULL;
    out->created_at = event.created_at;
    free_stack_event(&event);
    return MARMOT_OK;
}

/* ──────────────────────────────────────────────────────────────────────────
 * Internal: the inner event's author is the MLS sender (nostrc-we6g)
 *
 * Marmot binds the inner (rumor) event to the member that sent it: its
 * pubkey MUST be the account identity of the MLS sender leaf's credential
 * (foundation/application-messages.md; legacy MIP-03).  The PrivateMessage
 * signature authenticates the leaf; these checks tie the event to it.
 * ──────────────────────────────────────────────────────────────────────── */

/* Sender side: `inner_json` with pubkey = `identity`.  A missing pubkey is
 * filled in (*out_json, caller frees; a declared id is recomputed); a pubkey
 * of another account is MARMOT_ERR_AUTHOR_MISMATCH; a present, matching one
 * leaves *out_json NULL (use `inner_json` as is). */
static MarmotError
bind_inner_author(const char *inner_json, const uint8_t identity[32], char **out_json)
{
    *out_json = NULL;
    NostrEvent ev;
    memset(&ev, 0, sizeof(ev));
    if (!nostr_event_deserialize_compact(&ev, inner_json, NULL))
        return MARMOT_ERR_EVENT;
    MarmotError err = MARMOT_OK;
    if (ev.pubkey && *ev.pubkey) {
        uint8_t pk[32];
        if (strlen(ev.pubkey) != 64 || marmot_hex_decode(ev.pubkey, pk, 32) != 0 ||
            memcmp(pk, identity, 32) != 0)
            err = MARMOT_ERR_AUTHOR_MISMATCH;
    } else {
        char *pk_hex = marmot_hex_encode(identity, 32);
        if (!pk_hex) {
            err = MARMOT_ERR_MEMORY;
        } else {
            free(ev.pubkey);
            ev.pubkey = pk_hex;
            char id[65];
            if (ev.id) {
                if (nostr_event_compute_id(&ev, id) != NOSTR_EVENT_VALIDATION_OK) {
                    err = MARMOT_ERR_EVENT;
                } else {
                    free(ev.id);
                    ev.id = strdup(id);
                    if (!ev.id) err = MARMOT_ERR_MEMORY;
                }
            }
            if (err == MARMOT_OK) {
                *out_json = nostr_event_serialize_compact(&ev);
                if (!*out_json) err = MARMOT_ERR_EVENT_BUILD;
            }
        }
    }
    free_stack_event(&ev);
    return err;
}

/* Receiver side: `inner_json` must be an event whose pubkey is the MLS
 * sender's `identity` (else MARMOT_ERR_AUTHOR_MISMATCH, or MARMOT_ERR_EVENT
 * when it is no event); its canonical NIP-01 id goes to `inner_id`. */
/* nostrc-d13t: the processed-message key of a delivered inner event, per
 * group: SHA-256("marmot inner-event v1" || u32 len || mls_group_id ||
 * inner_id).  The same event sent to two groups is delivered in each.
 * Markers written before this were the bare inner id (global); they are
 * still honoured, so nothing delivered before an upgrade comes again. */
static int
inner_event_key(const MarmotGroupId *gid, const uint8_t inner_id[32], uint8_t out[32])
{
    static const char label[] = "marmot inner-event v1";
    if (!gid || !gid->data || gid->len > UINT32_MAX) return -1;
    uint8_t len_be[4] = { (uint8_t)(gid->len >> 24), (uint8_t)(gid->len >> 16),
                          (uint8_t)(gid->len >> 8), (uint8_t)gid->len };
    crypto_hash_sha256_state st;
    return (crypto_hash_sha256_init(&st) == 0 &&
            crypto_hash_sha256_update(&st, (const uint8_t *)label, sizeof(label) - 1) == 0 &&
            crypto_hash_sha256_update(&st, len_be, sizeof(len_be)) == 0 &&
            crypto_hash_sha256_update(&st, gid->data, gid->len) == 0 &&
            crypto_hash_sha256_update(&st, inner_id, 32) == 0 &&
            crypto_hash_sha256_final(&st, out) == 0)
               ? 0 : -1;
}

static MarmotError
check_inner_author(const char *inner_json, const uint8_t identity[32], uint8_t inner_id[32])
{
    NostrEvent ev;
    memset(&ev, 0, sizeof(ev));
    if (!nostr_event_deserialize_compact(&ev, inner_json, NULL))
        return MARMOT_ERR_EVENT;
    MarmotError err = MARMOT_ERR_AUTHOR_MISMATCH;
    uint8_t pk[32];
    char id[65];
    if (ev.pubkey && strlen(ev.pubkey) == 64 && marmot_hex_decode(ev.pubkey, pk, 32) == 0 &&
        memcmp(pk, identity, 32) == 0) {
        err = (nostr_event_compute_id(&ev, id) == NOSTR_EVENT_VALIDATION_OK &&
               marmot_hex_decode(id, inner_id, 32) == 0) ? MARMOT_OK : MARMOT_ERR_EVENT;
    }
    free_stack_event(&ev);
    return err;
}

/* ══════════════════════════════════════════════════════════════════════════
 * Public API: marmot_create_message
 * ══════════════════════════════════════════════════════════════════════════ */

static MarmotError
create_message_impl(Marmot *m,
                       const MarmotGroupId *mls_group_id,
                       const char *inner_event_json,
                       MarmotOutgoingMessage *result)
{
    if (!m || !mls_group_id || !inner_event_json || !result)
        return MARMOT_ERR_INVALID_ARG;
    if (!m->storage || !m->storage->find_group_by_mls_id ||
        !m->storage->get_exporter_secret || !m->storage->save_message ||
        !m->storage->save_group)
        return MARMOT_ERR_STORAGE;

    memset(result, 0, sizeof(*result));

    /* ── 1. Find the group ────────────────────────────────────────────── */
    MarmotGroup *group = NULL;
    MarmotError err = m->storage->find_group_by_mls_id(m->storage->ctx,
                                                         mls_group_id, &group);
    if (err != MARMOT_OK || !group)
        return MARMOT_ERR_GROUP_NOT_FOUND;

    if (group->state != MARMOT_GROUP_STATE_ACTIVE) {
        marmot_group_free(group);
        return MARMOT_ERR_USE_AFTER_EVICTION;
    }
    /* Leaving: nothing but our SelfRemove is sent (nostrc-2um6). */
    err = marmot_leaving_gate(m, mls_group_id);
    if (err != MARMOT_OK) {
        marmot_group_free(group);
        return err;
    }
    /* The record's epoch picks the exporter secret: repair it first if a
     * crash interrupted the last epoch transition. */
    err = marmot_group_reconcile(m, group);
    if (err != MARMOT_OK) {
        marmot_group_free(group);
        return err;
    }

    /* ── 2. Get exporter_secret for current epoch ─────────────────────── */
    uint8_t exporter_secret[32];
    err = m->storage->get_exporter_secret(m->storage->ctx,
                                           mls_group_id,
                                           group->epoch,
                                           exporter_secret);
    if (err != MARMOT_OK) {
        marmot_group_free(group);
        return MARMOT_ERR_GROUP_EXPORTER_SECRET;
    }

    /* ── 3. Encrypt inner event ─────────────────────────────────────────
     *
     * Per MIP-03, the inner event JSON is:
     *   1. Wrapped as MLS PrivateMessage via mls_group_encrypt()
     *   2. Then encrypted with the epoch's group-event key
     *
     * Missing MLS group state is an MLS error by default. Legacy raw JSON
     * is only available through the explicit config opt-in.
     */
    const uint8_t *plaintext = (const uint8_t *)inner_event_json;
    size_t plaintext_len = strlen(inner_event_json);

    /* Try MLS PrivateMessage framing first */
    MlsGroup mls_group;
    memset(&mls_group, 0, sizeof(mls_group));
    bool mls_loaded = (msg_load_mls_group(m, mls_group_id, &mls_group) == 0);

    const uint8_t *nip44_plaintext = plaintext;
    size_t nip44_plaintext_len = plaintext_len;
    uint8_t *mls_ciphertext = NULL;
    size_t mls_ciphertext_len = 0;

    /* The inner event is authored by our account: receivers drop it
     * otherwise (MIP-03, nostrc-we6g).  A missing pubkey is filled in. */
    char *bound_json = NULL;
    if (mls_loaded) {
        uint8_t me[32];
        MarmotError berr =
            marmot_mls_sender_identity(&mls_group, mls_group.own_leaf_index, me) == 0
                ? bind_inner_author(inner_event_json, me, &bound_json)
                : MARMOT_ERR_AUTHOR_MISMATCH;
        if (berr != MARMOT_OK) {
            mls_group_free(&mls_group);
            sodium_memzero(exporter_secret, sizeof(exporter_secret));
            marmot_group_free(group);
            return berr;
        }
        if (bound_json) {
            plaintext = (const uint8_t *)bound_json;
            plaintext_len = strlen(bound_json);
        }
        /* nostrc-ow0c: never below a generation already handed out. */
        MarmotError gerr = marmot_send_guard_apply(m, &mls_group);
        if (gerr != MARMOT_OK) {
            free(bound_json);
            mls_group_free(&mls_group);
            sodium_memzero(exporter_secret, sizeof(exporter_secret));
            marmot_group_free(group);
            return gerr;
        }
        if (mls_group_encrypt(&mls_group, plaintext, plaintext_len,
                              &mls_ciphertext, &mls_ciphertext_len) != 0) {
            free(bound_json);
            mls_group_free(&mls_group);
            sodium_memzero(exporter_secret, sizeof(exporter_secret));
            marmot_group_free(group);
            return MARMOT_ERR_MLS_CREATE_MESSAGE;
        }
        nip44_plaintext = mls_ciphertext;
        nip44_plaintext_len = mls_ciphertext_len;
    } else if (!m->config.allow_legacy_raw_messages) {
        sodium_memzero(exporter_secret, sizeof(exporter_secret));
        free(bound_json);
        marmot_group_free(group);
        return MARMOT_ERR_MLS;
    }

    char *nip44_ciphertext = NULL;
    if (marmot_group_event_encrypt(exporter_secret, nip44_plaintext,
                                   nip44_plaintext_len,
                                   &nip44_ciphertext) != 0) {
        free(mls_ciphertext);
        if (mls_loaded) mls_group_free(&mls_group);
        sodium_memzero(exporter_secret, sizeof(exporter_secret));
        free(bound_json);
        marmot_group_free(group);
        return MARMOT_ERR_NIP44;
    }
    free(mls_ciphertext);
    sodium_memzero(exporter_secret, sizeof(exporter_secret));

    /* Persist updated MLS state (generation counter advances on encrypt). */
    if (mls_loaded) {
        if (msg_save_mls_group(m, &mls_group) != 0 ||
            marmot_send_guard_record(m, &mls_group) != MARMOT_OK) {
            free(nip44_ciphertext);
            mls_group_free(&mls_group);
            free(bound_json);
            marmot_group_free(group);
            return MARMOT_ERR_STORAGE;
        }
        /* Our own message witnesses our branch as the others' do, once
         * they read it (convergence.md "App-payload witnesses"; MDK counts
         * its Created messages too).  At the tip it never changes the
         * selection, so nothing else can happen here. */
        uint8_t me[32];
        if (marmot_mls_sender_identity(&mls_group, mls_group.own_leaf_index, me) == 0) {
            MarmotMessageResult unused;
            memset(&unused, 0, sizeof(unused));
            uint8_t *replaced = NULL;
            size_t replaced_len = 0;
            MarmotError werr = marmot_commit_note_witness(m, group, mls_group.epoch,
                                                          mls_group.confirmed_transcript_hash,
                                                          me, mls_group.own_leaf_index, true,
                                                          &replaced, &replaced_len, &unused);
            marmot_message_result_free(&unused);
            if (replaced) sodium_memzero(replaced, replaced_len);
            free(replaced);
            if (werr != MARMOT_OK) {
                free(nip44_ciphertext);
                mls_group_free(&mls_group);
                free(bound_json);
                marmot_group_free(group);
                return werr;
            }
        }
        mls_group_free(&mls_group);
    }

    /* ── 4. Build kind:445 event ──────────────────────────────────────── */
    /* Dated after the group's previous event (nostrc-2lrz). */
    int64_t created_at = 0;
    MarmotError time_err = marmot_next_group_event_time(m, group->nostr_group_id, false,
                                                        &created_at);
    if (time_err != MARMOT_OK) {
        free(nip44_ciphertext);
        free(bound_json);
        marmot_group_free(group);
        return time_err;
    }
    /* Per MIP-03 a completely separate, fresh ephemeral key signs every
     * kind:445 (marmot_sign_ephemeral(), below); it is never the account
     * key and never reused. */
    NostrEvent *event = nostr_event_new();
    if (!event) {
        free(nip44_ciphertext);
        free(bound_json);
        marmot_group_free(group);
        return MARMOT_ERR_MEMORY;
    }

    nostr_event_set_kind(event, MARMOT_KIND_GROUP_MESSAGE);
    nostr_event_set_content(event, nip44_ciphertext);
    nostr_event_set_created_at(event, created_at);
    free(nip44_ciphertext);

    /* Tags: "h" = nostr_group_id hex */
    NostrTags *tags = nostr_tags_new(0);
    if (!tags) {
        nostr_event_free(event);
        free(bound_json);
        marmot_group_free(group);
        return MARMOT_ERR_MEMORY;
    }
    char *gid_hex = marmot_hex_encode(group->nostr_group_id, 32);
    if (gid_hex) {
        NostrTag *tag = nostr_tag_new("h", gid_hex, NULL);
        free(gid_hex);
        if (tag) {
            nostr_tags_append(tags, tag);
        }
    }
    nostr_event_set_tags(event, tags);

    if (marmot_sign_ephemeral(event) != 0) {
        nostr_event_free(event);
        free(bound_json);
        marmot_group_free(group);
        return MARMOT_ERR_EVENT_BUILD;
    }
    result->event_json = nostr_event_serialize_compact(event);
    nostr_event_free(event);

    if (!result->event_json) {
        free(bound_json);
        marmot_group_free(group);
        return MARMOT_ERR_EVENT_BUILD;
    }

    /* ── 5. Return an unsaved local message view ──────────────────────── */
    result->message = marmot_message_new();
    if (!result->message) {
        free(bound_json);
        marmot_group_free(group);
        marmot_outgoing_message_free(result);
        return MARMOT_ERR_MEMORY;
    }
    result->message->kind = MARMOT_KIND_GROUP_MESSAGE;
    result->message->created_at = created_at;
    result->message->processed_at = 0;
    result->message->mls_group_id = marmot_group_id_new(
        mls_group_id->data, mls_group_id->len);
    result->message->content = bound_json ? bound_json : strdup(inner_event_json);
    bound_json = NULL;
    result->message->event_json = strdup(result->event_json);
    result->message->epoch = group->epoch;
    result->message->state = MARMOT_MSG_STATE_CREATED;

    /* Do not persist here: the returned kind:445 event is intentionally
     * unsigned and has no stable Nostr event id until the caller fills the
     * ephemeral pubkey/signature. Use marmot_save_created_message() after
     * signing to persist the real outer event id/json. */
    marmot_group_free(group);
    return MARMOT_OK;
}

static MarmotError
save_created_message_impl(Marmot *m,
                             const MarmotGroupId *mls_group_id,
                             const char *signed_group_event_json,
                             const char *inner_event_json)
{
    if (!m || !mls_group_id || !signed_group_event_json || !inner_event_json)
        return MARMOT_ERR_INVALID_ARG;
    if (!m->storage || !m->storage->find_group_by_mls_id ||
        !m->storage->save_message || !m->storage->save_group)
        return MARMOT_ERR_STORAGE;

    ParsedGroupEvent parsed;
    MarmotError err = parse_group_event(signed_group_event_json, GROUP_EVENT_SIGNED,
                                        &parsed);
    if (err != MARMOT_OK)
        return err;
    if (!parsed.event_id || !parsed.pubkey ||
        strlen(parsed.event_id) != 64 || strlen(parsed.pubkey) != 64) {
        parsed_group_event_clear(&parsed);
        return MARMOT_ERR_VALIDATION;
    }

    MarmotGroup *group = NULL;
    err = m->storage->find_group_by_mls_id(m->storage->ctx, mls_group_id, &group);
    if (err != MARMOT_OK || !group) {
        parsed_group_event_clear(&parsed);
        return MARMOT_ERR_GROUP_NOT_FOUND;
    }

    MarmotMessage *msg = marmot_message_new();
    if (!msg) {
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        return MARMOT_ERR_MEMORY;
    }
    marmot_hex_decode(parsed.event_id, msg->id, 32);
    marmot_hex_decode(parsed.pubkey, msg->pubkey, 32);
    msg->kind = MARMOT_KIND_GROUP_MESSAGE;
    msg->mls_group_id = marmot_group_id_new(mls_group_id->data, mls_group_id->len);
    msg->created_at = parsed.created_at;
    msg->processed_at = marmot_now();
    msg->content = strdup(inner_event_json);
    msg->event_json = strdup(signed_group_event_json);
    memcpy(msg->wrapper_event_id, msg->id, 32); /* no kind:1059 wrapper at this API layer */
    msg->epoch = group->epoch;
    msg->state = MARMOT_MSG_STATE_CREATED;

    err = m->storage->save_message(m->storage->ctx, msg);
    if (err == MARMOT_OK) {
        group->last_message_at = parsed.created_at;
        group->last_message_processed_at = msg->processed_at;
        free(group->last_message_id);
        group->last_message_id = strdup(parsed.event_id);
        err = m->storage->save_group(m->storage->ctx, group);
    }

    marmot_message_free(msg);
    marmot_group_free(group);
    parsed_group_event_clear(&parsed);
    return err;
}

/* ══════════════════════════════════════════════════════════════════════════
 * Public API: marmot_process_message
 * ══════════════════════════════════════════════════════════════════════════ */

static MarmotError branch_app_message(Marmot *m, MarmotGroup *group, uint64_t epoch,
                                      const uint8_t tag[32], bool wants,
                                      const uint8_t *msg, size_t msg_len,
                                      MarmotMessageResult *result, bool *restart);

/* `depth`: 1 when re-reading a message whose branch it made canonical.
 * `flags`: MarmotProcessFlags. */
static MarmotError
process_group_event_at(Marmot *m, const char *group_event_json,
                       GroupEventOrigin origin, uint32_t flags, MarmotMessageResult *result,
                       int depth)
{
    if (!m || !group_event_json || !result || (flags & ~(uint32_t)MARMOT_PROCESS_RELAYS_UNSETTLED))
        return MARMOT_ERR_INVALID_ARG;
    if (!m->storage || !m->storage->find_group_by_nostr_id ||
        !m->storage->get_exporter_secret || !m->storage->save_message ||
        !m->storage->save_group)
        return MARMOT_ERR_STORAGE;

    memset(result, 0, sizeof(*result));

    /* ── 1. Parse and authenticate the kind:445 event ─────────────────── */
    ParsedGroupEvent parsed;
    MarmotError err = parse_group_event(group_event_json, origin, &parsed);
    if (err != MARMOT_OK)
        return err;

    /* ── 2. Find the group by nostr_group_id ──────────────────────────── */
    MarmotGroup *group = NULL;
    err = m->storage->find_group_by_nostr_id(m->storage->ctx,
                                             parsed.nostr_group_id,
                                             &group);
    /* An address the group had before a routing rotation still routes to
     * it: the earlier epochs' traffic is published there (nostrc-qp24.5.1.3,
     * nostr-routing-v1.md "Routing rotation"). */
    if ((err == MARMOT_OK && !group) || err == MARMOT_ERR_STORAGE_NOT_FOUND ||
        err == MARMOT_ERR_GROUP_NOT_FOUND) {
        marmot_group_free(group);
        group = NULL;
        err = marmot_commit_find_group_by_alias(m, parsed.nostr_group_id, &group);
    }
    if (err != MARMOT_OK || !group) {
        parsed_group_event_clear(&parsed);
        return MARMOT_ERR_GROUP_NOT_FOUND;
    }

    /* An inactive group is read no more -- except that one removed by a
     * Commit that may still lose its epoch judges that epoch's Commits
     * (nostrc-xrya, W22 review B1; see commits.c "Removal of our own leaf"). */
    bool contested_removal = false;
    if (group->state != MARMOT_GROUP_STATE_ACTIVE) {
        bool removed = false, final = true;
        contested_removal =
            marmot_get_group_removal(m, &group->mls_group_id, &removed, NULL, NULL,
                                     &final) == MARMOT_OK && removed && !final;
        if (!contested_removal) {
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            return MARMOT_ERR_USE_AFTER_EVICTION;
        }
    }
    /* Trial decryption starts at the record's epoch: repair it first if a
     * crash interrupted the last epoch transition (review N2). */
    err = marmot_group_reconcile(m, group);
    if (err != MARMOT_OK) {
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        return err;
    }

    /* ── 3. Idempotency: check if already processed ───────────────────── */
    if (parsed.event_id && m->storage->is_message_processed) {
        uint8_t event_id_bytes[32];
        if (marmot_hex_decode(parsed.event_id, event_id_bytes, 32) == 0) {
            bool processed = false;
            if (m->storage->is_message_processed(m->storage->ctx,
                                                  event_id_bytes,
                                                  &processed) == MARMOT_OK &&
                processed) {
                marmot_group_free(group);
                parsed_group_event_clear(&parsed);
                result->type = MARMOT_RESULT_OWN_MESSAGE;
                return MARMOT_OK;
            }
        }
    }
    if (parsed.event_id && m->storage->find_message_by_id) {
        uint8_t event_id_bytes[32];
        if (marmot_hex_decode(parsed.event_id, event_id_bytes, 32) == 0) {
            MarmotMessage *existing = NULL;
            if (m->storage->find_message_by_id(m->storage->ctx,
                                                event_id_bytes,
                                                &existing) == MARMOT_OK
                && existing) {
                marmot_message_free(existing);
                marmot_group_free(group);
                parsed_group_event_clear(&parsed);
                result->type = MARMOT_RESULT_OWN_MESSAGE;
                return MARMOT_OK;
            }
        }
    }

    /* ── 4. Try to decrypt with current epoch, then recent epochs ─────── */
    /*
     * Messages may arrive out of order relative to epoch advances.
     * Try the current epoch's exporter_secret first, then fall back to
     * recent previous epochs if decryption fails.
     */
    uint8_t exporter_secret[32];
    uint8_t *decrypted = NULL;
    size_t decrypted_len = 0;
    uint64_t used_epoch = group->epoch;
    bool decrypted_ok = false;

    /* Collect epochs to try: current, then lookback */
    uint64_t min_epoch = (group->epoch > MAX_EPOCH_LOOKBACK)
                       ? group->epoch - MAX_EPOCH_LOOKBACK : 0;

    for (uint64_t ep = group->epoch; ep >= min_epoch && ep <= group->epoch; ep--) {
        if (m->storage->get_exporter_secret(m->storage->ctx,
                                             &group->mls_group_id,
                                             ep,
                                             exporter_secret) != MARMOT_OK)
            continue;

        /* Attempt MIP-03 decryption with this epoch's secret */
        if (marmot_group_event_decrypt(exporter_secret, parsed.content,
                                       &decrypted, &decrypted_len) == 0) {
            used_epoch = ep;
            decrypted_ok = true;
            break;
        }
        /* Wrong epoch — try next */
    }
    sodium_memzero(exporter_secret, sizeof(exporter_secret));

    /* Not one of the canonical epochs': maybe a retained candidate
     * state's -- a competing branch's Commit or message (nostrc-w1m0;
     * inbound-processing.md "Transport-deferred input"). */
    bool branch = false;          /* peeled with a candidate state's secret */
    bool branch_wants = false;    /* that state's witnesses are below quorum */
    uint8_t branch_tag[32] = { 0 };
    if (!decrypted_ok && !contested_removal) {
        MarmotBranchSecret *bs = NULL;
        size_t nbs = 0;
        MarmotError berr = marmot_commit_branch_secrets(m, &group->mls_group_id, &bs, &nbs);
        if (berr != MARMOT_OK) {
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            return berr;
        }
        for (size_t i = 0; i < nbs && !decrypted_ok; i++) {
            if (marmot_group_event_decrypt(bs[i].exporter, parsed.content, &decrypted,
                                           &decrypted_len) != 0)
                continue;
            decrypted_ok = branch = true;
            used_epoch = bs[i].epoch;
            branch_wants = bs[i].wants_witness;
            memcpy(branch_tag, bs[i].tag, 32);
        }
        marmot_branch_secrets_free(bs, nbs);
    }

    if (!decrypted_ok) {
        /* Counted only once every group relay has answered: until then a
         * Commit that beats the removal may still come from one that has
         * not (nostrc-6njv; W22 review B3). */
        if (contested_removal && parsed.event_id &&
            !(flags & MARMOT_PROCESS_RELAYS_UNSETTLED) &&
            marmot_commit_removal_note_later(m, group, parsed.event_id, NULL) == MARMOT_OK)
            marmot_txn_keep(m);   /* counted, though the event is refused */
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        /* A removed member reads nothing of later epochs -- and each one it
         * cannot open says the group moved on without it (review B2). */
        return contested_removal ? MARMOT_ERR_USE_AFTER_EVICTION : MARMOT_ERR_NIP44;
    }

    /* ── 5. Commits (nostrc-9ata) ─────────────────────────────────────────
     *
     * A handshake message (Commit, Proposal) is an MLSMessage PublicMessage,
     * or a PrivateMessage whose content_type says so (MDK's; see
     * is_handshake()); application messages are PrivateMessages.  Commits
     * are applied through the validated MLS path; see
     * marmot_commit_process_inbound() for the epoch rules. */
    bool is_commit = is_handshake(decrypted, decrypted_len);
    if (contested_removal && !is_commit) {
        free(decrypted);
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        return MARMOT_ERR_USE_AFTER_EVICTION;
    }
    if (is_commit) {
        err = marmot_commit_process_inbound_ex(m, group, used_epoch,
                                               branch ? branch_tag : NULL,
                                               decrypted, decrypted_len,
                                               parsed.event_id, result);
        if (err == MARMOT_OK && result->type == MARMOT_RESULT_COMMIT)
            err = marmot_observe_group_event_time(m, group->nostr_group_id,
                                                  parsed.created_at);
        free(decrypted);
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        if (err != MARMOT_OK) marmot_message_result_free(result);
        return err;
    }
    if (branch) {
        /* An application message of a candidate state: a witness for its
         * branch, delivered only once that branch is canonical. */
        bool restart = false;
        err = branch_app_message(m, group, used_epoch, branch_tag, branch_wants, decrypted,
                                 decrypted_len, result, &restart);
        free(decrypted);
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        if (err != MARMOT_OK) {
            marmot_message_result_free(result);
            return err;
        }
        if (!restart) return MARMOT_OK;
        /* Its branch is canonical now: read it as any message of the
         * canonical branch (once: the canonical path never restarts). */
        if (depth > 0) {
            marmot_message_result_free(result);
            return MARMOT_ERR_INTERNAL;
        }
        MarmotMessageResult conv;   /* the branch change, kept across the re-read */
        memset(&conv, 0, sizeof(conv));
        conv.type = MARMOT_RESULT_UNPROCESSABLE;
        conv.convergence = result->convergence;
        memset(&result->convergence, 0, sizeof(result->convergence));
        err = process_group_event_at(m, group_event_json, origin, flags, result, depth + 1);
        if (err == MARMOT_OK && !result->convergence.branch_recovered) {
            result->convergence = conv.convergence;
            memset(&conv.convergence, 0, sizeof(conv.convergence));
        }
        marmot_message_result_free(&conv);
        return err;
    }

    /* ── 6. Unwrap MLS PrivateMessage ─────────────────────────────────── */
    /*
     * MIP-03 requires the decrypted content to be an MLS
     * PrivateMessage. Raw inner-event JSON is accepted only for explicitly
     * opted-in legacy deployments.
     */
    MlsGroup mls_group;
    memset(&mls_group, 0, sizeof(mls_group));
    bool mls_loaded = (msg_load_mls_group(m, &group->mls_group_id,
                                           &mls_group) == 0);

    uint8_t *inner_plaintext = NULL;
    size_t inner_plaintext_len = 0;
    bool used_mls = false;
    bool late = false;   /* decrypted with the retained previous-epoch state */
    StateUndo undo = { 0 };   /* the ratchet record this message replaced */
    StateUndo parent_undo = { 0 };   /* the retained parent, if a witness settled it */
    uint8_t state_tag[32] = { 0 };   /* the decrypting state's confirmed transcript hash */
    uint8_t sender_identity[32] = { 0 };   /* the MLS sender's account */
    uint32_t witness_leaf = UINT32_MAX;    /* ...and its leaf */
    bool have_identity = false;
    uint8_t inner_id[32] = { 0 };          /* canonical id of the inner event */
    uint8_t inner_key[32] = { 0 };         /* its processed key in this group */
    bool duplicate = false;

    /* Only attempt MLS decrypt when the stored MLS epoch matches the epoch
     * whose exporter_secret successfully decrypted the NIP-44 layer. If
     * they differ (epoch lookback was used), the MLS state for the message's
     * epoch is no longer in storage and MLS decrypt would fail. */
    if (mls_loaded && mls_group.epoch == used_epoch) {
        uint32_t sender_leaf = 0;
        int mls_rc = mls_group_decrypt(&mls_group, decrypted, decrypted_len,
                                        &inner_plaintext, &inner_plaintext_len,
                                        &sender_leaf);
        if (mls_rc == 0) {
            used_mls = true;
            witness_leaf = sender_leaf;
            memcpy(state_tag, mls_group.confirmed_transcript_hash, 32);
            have_identity = marmot_mls_sender_identity(&mls_group, sender_leaf,
                                                       sender_identity) == 0;
        } else if (mls_rc == MARMOT_ERR_OWN_MESSAGE) {
            /* MLS identified this as our own message echoed back from the
             * relay. The plaintext was already stored locally at send time
             * (in marmot_create_message), so the application can use that. */
            free(decrypted);
            mls_group_free(&mls_group);
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            result->type = MARMOT_RESULT_OWN_MESSAGE;
            return MARMOT_OK;
        }
    } else if (mls_loaded && used_epoch < mls_group.epoch) {
        /* A message sent in an earlier epoch that arrived after we applied
         * a later Commit: read it with that epoch's retained state
         * (nostrc-qp24.7; since W25 the last five epochs, the app-payload
         * window, nostrc-w1m0). */
        uint32_t sender_leaf = 0;
        MarmotError lerr = marmot_commit_decrypt_late(m, &group->mls_group_id, used_epoch,
                                                      decrypted, decrypted_len,
                                                      &inner_plaintext,
                                                      &inner_plaintext_len, &sender_leaf,
                                                      sender_identity, state_tag,
                                                      &undo.blob, &undo.len);
        if (lerr == MARMOT_OK) {
            used_mls = true;
            late = true;
            witness_leaf = sender_leaf;
            have_identity = true;
            undo.label = MARMOT_MLS_PARENT_LABEL;
        } else if (lerr == MARMOT_ERR_OWN_MESSAGE ||
                   (lerr != MARMOT_ERR_MLS && lerr != MARMOT_ERR_STORAGE_NOT_FOUND)) {
            /* Our own echo, or a storage failure (fail closed). */
            free(decrypted);
            mls_group_free(&mls_group);
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            if (lerr != MARMOT_ERR_OWN_MESSAGE) return lerr;
            result->type = MARMOT_RESULT_OWN_MESSAGE;
            return MARMOT_OK;
        }
    }

    if (!used_mls && !m->config.allow_legacy_raw_messages) {
        free(decrypted);
        if (mls_loaded) mls_group_free(&mls_group);
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        return MARMOT_ERR_MLS;
    }

    char *inner_json = NULL;
    if (used_mls) {
        inner_json = malloc(inner_plaintext_len + 1);
        if (!inner_json) {
            free(inner_plaintext);
            free(decrypted);
            mls_group_free(&mls_group);
            state_undo_apply(m, &group->mls_group_id, &undo);   /* a late step */
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            return MARMOT_ERR_MEMORY;
        }
        memcpy(inner_json, inner_plaintext, inner_plaintext_len);
        inner_json[inner_plaintext_len] = '\0';
        free(inner_plaintext);
        free(decrypted);

        /* The author is the sender (nostrc-we6g): the inner event's pubkey
         * must be the account the MLS sender leaf's credential binds (whose
         * signature the PrivateMessage carries).  Otherwise it is dropped,
         * and nothing -- not even the ratchet step -- is kept. */
        MarmotError aerr = have_identity
            ? check_inner_author(inner_json, sender_identity, inner_id)
            : MARMOT_ERR_AUTHOR_MISMATCH;
        /* The same inner event already delivered under another envelope
         * (a replay, or a sender's re-send) is a duplicate. */
        if (aerr == MARMOT_OK &&
            inner_event_key(&group->mls_group_id, inner_id, inner_key) != 0)
            aerr = MARMOT_ERR_INTERNAL;
        if (aerr == MARMOT_OK && m->storage->is_message_processed) {
            bool seen = false;
            if ((m->storage->is_message_processed(m->storage->ctx, inner_key, &seen) ==
                     MARMOT_OK && seen) ||
                (m->storage->is_message_processed(m->storage->ctx, inner_id, &seen) ==
                     MARMOT_OK && seen))
                duplicate = true;
        }
        if (aerr != MARMOT_OK) {
            free(inner_json);
            mls_group_free(&mls_group);
            state_undo_apply(m, &group->mls_group_id, &undo);   /* a late step */
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            return aerr;
        }
    } else {
        /* Explicit legacy mode: accept raw inner-event JSON directly from the
         * NIP-44 layer. Non-JSON payloads are not silently accepted. */
        if (decrypted_len == 0 ||
            (decrypted[0] != '{' && decrypted[0] != '[')) {
            free(decrypted);
            if (mls_loaded) mls_group_free(&mls_group);
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            return MARMOT_ERR_CRYPTO;
        }

        inner_json = malloc(decrypted_len + 1);
        if (!inner_json) {
            free(decrypted);
            if (mls_loaded) mls_group_free(&mls_group);
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            return MARMOT_ERR_MEMORY;
        }
        memcpy(inner_json, decrypted, decrypted_len);
        inner_json[decrypted_len] = '\0';
        free(decrypted);
    }

    /* Persist updated MLS state (generation counter advances on decrypt).
     * Fail closed: a message whose ratchet step is not stored is not
     * delivered (the transaction rolls everything back, and the event can be
     * processed again). */
    if (used_mls && !late)
        state_undo_capture(m, &group->mls_group_id, "mls_group", &undo);
    if (used_mls && !late && msg_save_mls_group(m, &mls_group) != 0) {
        state_undo_clear(&undo);
        mls_group_free(&mls_group);
        free(inner_json);
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        return MARMOT_ERR_STORAGE;
    }
    /* nostrc-w1m0: a witness of the branch the message's state is on
     * (convergence.md "App-payload witnesses"; commits.c). */
    if (used_mls && !duplicate) {
        MarmotError werr = marmot_commit_note_witness(m, group, used_epoch, state_tag,
                                                      sender_identity, witness_leaf, true,
                                                      &parent_undo.blob, &parent_undo.len,
                                                      result);
        if (werr != MARMOT_OK) {
            state_undo_apply(m, &group->mls_group_id, &undo);
            mls_group_free(&mls_group);
            free(inner_json);
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            return werr;
        }
        if (parent_undo.blob) parent_undo.label = MARMOT_MLS_PARENT_LABEL;
    }
    if (mls_loaded) {
        mls_group_free(&mls_group);
    }

    if (duplicate) {
        /* Its key is used up (stored above); mark this envelope too. */
        MarmotError derr = MARMOT_OK;
        uint8_t outer_id[32];
        if (parsed.event_id && m->storage->save_processed_message &&
            marmot_hex_decode(parsed.event_id, outer_id, 32) == 0)
            derr = m->storage->save_processed_message(m->storage->ctx, outer_id, outer_id,
                                                      marmot_now(), used_epoch,
                                                      &group->mls_group_id,
                                                      MARMOT_MSG_STATE_PROCESSED, NULL);
        if (derr != MARMOT_OK)
            state_undo_apply(m, &group->mls_group_id, &undo);
        else
            state_undo_clear(&undo);
        free(inner_json);
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        if (derr != MARMOT_OK) return derr;
        result->type = MARMOT_RESULT_OWN_MESSAGE;
        return MARMOT_OK;
    }

    /* ── 7. Populate result ───────────────────────────────────────────── */
    /*
     * MLS content_type distinguishes:
     *   1 = application message
     *   2 = proposal
     *   3 = commit
     *
     * Application messages are the common case here. Commits/proposals
     * use separate evolution events (marmot_create_group / marmot_add_members).
     */
    result->type = MARMOT_RESULT_APPLICATION_MESSAGE;
    result->app_msg.inner_event_json = inner_json;
    result->app_msg.epoch = used_epoch;   /* media v2 source epoch */

    /* Extract sender pubkey from the inner event */
    NostrEvent inner_event;
    memset(&inner_event, 0, sizeof(inner_event));
    if (nostr_event_deserialize_compact(&inner_event, inner_json, NULL)) {
        if (inner_event.pubkey) {
            result->app_msg.sender_pubkey_hex = strdup(inner_event.pubkey);
        }
        free_stack_event(&inner_event);
    }

    /* ── 8. Store the decrypted message ───────────────────────────────── */
    MarmotMessage *msg = marmot_message_new();
    if (msg) {
        /* Event ID from the outer kind:445 event */
        if (parsed.event_id) {
            marmot_hex_decode(parsed.event_id, msg->id, 32);
        }

        /* Sender pubkey from inner event */
        if (result->app_msg.sender_pubkey_hex) {
            marmot_hex_decode(result->app_msg.sender_pubkey_hex,
                              msg->pubkey, 32);
        }

        /* Try to extract inner event kind */
        msg->kind = 9; /* default: chat (kind:9) per MIP-03 */
        /* inner_event was already freed, re-parse just for kind is wasteful.
         * We already have the inner_json — parse minimally. */
        {
            NostrEvent tmp;
            memset(&tmp, 0, sizeof(tmp));
            if (nostr_event_deserialize_compact(&tmp, inner_json, NULL)) {
                msg->kind = (uint32_t)tmp.kind;
                free_stack_event(&tmp);
            }
        }

        msg->mls_group_id = marmot_group_id_new(
            group->mls_group_id.data, group->mls_group_id.len);
        msg->created_at = parsed.created_at;
        msg->processed_at = marmot_now();
        msg->content = strdup(inner_json);
        msg->event_json = strdup(group_event_json);
        if (parsed.event_id)
            memcpy(msg->wrapper_event_id, msg->id, 32); /* outer kind:445 id at this layer */
        msg->epoch = used_epoch;
        msg->state = MARMOT_MSG_STATE_PROCESSED;

        err = m->storage->save_message(m->storage->ctx, msg);
        if (err == MARMOT_OK && parsed.event_id && m->storage->save_processed_message) {
            err = m->storage->save_processed_message(m->storage->ctx,
                                                     msg->wrapper_event_id,
                                                     msg->id,
                                                     msg->processed_at,
                                                     used_epoch,
                                                     &msg->mls_group_id,
                                                     MARMOT_MSG_STATE_PROCESSED,
                                                     NULL);
        }
        /* ... and under its inner event's id in this group (duplicates,
         * since 0.9.0; per group since nostrc-d13t). */
        if (err == MARMOT_OK && used_mls && m->storage->save_processed_message)
            err = m->storage->save_processed_message(m->storage->ctx, inner_key, inner_key,
                                                     msg->processed_at, used_epoch,
                                                     &msg->mls_group_id,
                                                     MARMOT_MSG_STATE_PROCESSED, NULL);
        marmot_message_free(msg);
        if (err != MARMOT_OK) {
            state_undo_apply(m, &group->mls_group_id, &parent_undo);
            state_undo_apply(m, &group->mls_group_id, &undo);
            marmot_message_result_free(result);
            marmot_group_free(group);
            parsed_group_event_clear(&parsed);
            return err;
        }
    }

    /* ── 9. Update group's last message metadata ──────────────────────── */
    group->last_message_at = parsed.created_at;
    group->last_message_processed_at = marmot_now();
    if (parsed.event_id) {
        free(group->last_message_id);
        group->last_message_id = strdup(parsed.event_id);
    }
    err = m->storage->save_group(m->storage->ctx, group);
    if (err != MARMOT_OK) {
        state_undo_apply(m, &group->mls_group_id, &parent_undo);
        state_undo_apply(m, &group->mls_group_id, &undo);
        marmot_message_result_free(result);
        marmot_group_free(group);
        parsed_group_event_clear(&parsed);
        return err;
    }

    state_undo_clear(&parent_undo);
    state_undo_clear(&undo);
    marmot_group_free(group);
    parsed_group_event_clear(&parsed);
    return MARMOT_OK;
}

static MarmotError
process_group_event(Marmot *m, const char *group_event_json,
                    GroupEventOrigin origin, uint32_t flags, MarmotMessageResult *result)
{
    return process_group_event_at(m, group_event_json, origin, flags, result, 0);
}

/* An application message `msg` of the candidate state `tag` of `epoch`
 * (nostrc-w1m0; convergence.md "App-payload witnesses"): decrypted on that
 * state, rebuilt, and checked like any payload (the inner author is the MLS
 * sender), it is a witness for its branch -- which may make that branch
 * canonical (*restart: read it again, now on the canonical branch).
 * Otherwise it is not deliverable yet: MARMOT_ERR_NIP44, transport-deferred
 * (the application keeps it and offers it again when the decryption
 * context changes: a Commit applied or retained, MARMOT_ERR_COMMIT_RETAINED;
 * it is never marked processed), with the witness kept.  Offered again, a
 * message whose sender witnesses its state already costs a sender-data
 * decryption (marmot_commit_branch_decrypt()). */
static MarmotError
branch_app_message(Marmot *m, MarmotGroup *group, uint64_t epoch, const uint8_t tag[32],
                   bool wants, const uint8_t *msg, size_t msg_len,
                   MarmotMessageResult *result, bool *restart)
{
    *restart = false;
    if (!wants) return MARMOT_ERR_NIP44;   /* its state's quorum is met already */
    uint8_t *plain = NULL;
    size_t plain_len = 0;
    uint8_t sender[32];
    uint32_t sender_leaf = UINT32_MAX;
    MarmotError err = marmot_commit_branch_decrypt(m, group, epoch, tag, msg, msg_len, &plain,
                                                   &plain_len, sender, &sender_leaf);
    if (err == MARMOT_ERR_OWN_MESSAGE) {
        result->type = MARMOT_RESULT_OWN_MESSAGE;   /* ours, from a branch that lost */
        return MARMOT_OK;
    }
    if (err == MARMOT_ERR_MLS || err == MARMOT_ERR_STORAGE_NOT_FOUND ||
        err == MARMOT_ERR_AUTHOR_MISMATCH || err == MARMOT_ERR_NIP44)
        return MARMOT_ERR_NIP44;
    if (err != MARMOT_OK) return err;
    char *json = malloc(plain_len + 1);
    if (!json) {
        sodium_memzero(plain, plain_len);
        free(plain);
        return MARMOT_ERR_MEMORY;
    }
    memcpy(json, plain, plain_len);
    json[plain_len] = '\0';
    sodium_memzero(plain, plain_len);
    free(plain);
    uint8_t inner_id[32];
    err = check_inner_author(json, sender, inner_id);
    free(json);
    if (err != MARMOT_OK) return err;   /* decryption alone is no witness */
    uint8_t *replaced = NULL;
    size_t replaced_len = 0;
    err = marmot_commit_note_witness(m, group, epoch, tag, sender, sender_leaf, false,
                                     &replaced, &replaced_len, result);
    if (replaced) sodium_memzero(replaced, replaced_len);
    free(replaced);
    if (err != MARMOT_OK) return err;
    if (marmot_commit_state_canonical(m, &group->mls_group_id, epoch, tag)) {
        *restart = true;
        return MARMOT_OK;
    }
    marmot_txn_keep(m);   /* the witness stays; the message waits for its branch */
    return MARMOT_ERR_NIP44;
}

/* ──────────────────────────────────────────────────────────────────────────
 * Public API: one storage transaction per operation (nostrc-qp24.7)
 * ──────────────────────────────────────────────────────────────────────── */

/* A received event: its ratchet step, processed marker, message and group
 * record (or a whole epoch transition) land together or not at all. */
static MarmotError
process_group_event_txn(Marmot *m, const char *json, GroupEventOrigin origin, uint32_t flags,
                        MarmotMessageResult *result)
{
    MarmotError err = marmot_txn_begin(m);
    if (err != MARMOT_OK) return err;
    err = process_group_event(m, json, origin, flags, result);
    MarmotError end = marmot_txn_end(m, err);
    if (err == MARMOT_OK && end != MARMOT_OK) marmot_message_result_free(result);
    return end;
}

MarmotError
marmot_process_message(Marmot *m,
                        const char *group_event_json,
                        MarmotMessageResult *result)
{
    return process_group_event_txn(m, group_event_json, GROUP_EVENT_SIGNED, 0, result);
}

MarmotError
marmot_process_message_ex(Marmot *m,
                           const char *group_event_json,
                           uint32_t flags,
                           MarmotMessageResult *result)
{
    return process_group_event_txn(m, group_event_json, GROUP_EVENT_SIGNED, flags, result);
}

MarmotError
marmot_process_rumor_message(Marmot *m,
                              const char *rumor_json,
                              MarmotMessageResult *result)
{
    return process_group_event_txn(m, rumor_json, GROUP_EVENT_RUMOR, 0, result);
}

/* The sender's ratchet step is stored before the event is returned: a
 * rolled-back step would reuse a key. */
MarmotError
marmot_create_message(Marmot *m,
                       const MarmotGroupId *mls_group_id,
                       const char *inner_event_json,
                       MarmotOutgoingMessage *result)
{
    MarmotError err = marmot_txn_begin(m);
    if (err != MARMOT_OK) return err;
    err = create_message_impl(m, mls_group_id, inner_event_json, result);
    MarmotError end = marmot_txn_end(m, err);
    if (err == MARMOT_OK && end != MARMOT_OK) marmot_outgoing_message_free(result);
    return end;
}

MarmotError
marmot_save_created_message(Marmot *m,
                             const MarmotGroupId *mls_group_id,
                             const char *signed_group_event_json,
                             const char *inner_event_json)
{
    MarmotError err = marmot_txn_begin(m);
    if (err != MARMOT_OK) return err;
    return marmot_txn_end(m, save_created_message_impl(m, mls_group_id,
                                                       signed_group_event_json,
                                                       inner_event_json));
}
