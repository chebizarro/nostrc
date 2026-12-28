/*
 * libmarmot - C implementation of the Marmot protocol (MLS + Nostr)
 *
 * Core type definitions.
 * These mirror the MDK storage traits types for interoperability.
 *
 * SPDX-License-Identifier: MIT
 */

#ifndef MARMOT_TYPES_H
#define MARMOT_TYPES_H

#include "marmot-export.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ──────────────────────────────────────────────────────────────────────────
 * Nostr event kinds used by Marmot (MIP-00 through MIP-03)
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * Kind 30443: MLS KeyPackage (Marmot Nostr transport).
 *
 * Addressable (NIP-01 parameterized-replaceable): the `d` tag carries a
 * stable, random 32-byte publication-slot id (64 lowercase hex chars), so a
 * rotated KeyPackage replaces the previous one in the same
 * `(pubkey, 30443, d)` slot. The legacy kind 443 was removed by the Marmot
 * specification and is neither produced nor accepted by libmarmot.
 */
#define MARMOT_KIND_KEY_PACKAGE     30443

/** Kind 444: MLS Welcome (MIP-02) — gift-wrapped via NIP-59 */
#define MARMOT_KIND_WELCOME         444

/** Kind 445: MLS Group Message (MIP-03) — gift-wrapped via NIP-59 */
#define MARMOT_KIND_GROUP_MESSAGE   445

/* ──────────────────────────────────────────────────────────────────────────
 * MLS constants
 * ──────────────────────────────────────────────────────────────────────── */

/** Nostr Group Data Extension type (0xF2EE — "Be FREE") */
#define MARMOT_EXTENSION_TYPE       0xF2EE

/** The only required ciphersuite: MLS_128_DHKEMX25519_AES128GCM_SHA256_Ed25519 */
#define MARMOT_CIPHERSUITE          0x0001

/** Current extension format version */
#define MARMOT_EXTENSION_VERSION    2

/* ──────────────────────────────────────────────────────────────────────────
 * Opaque types (forward declarations)
 * ──────────────────────────────────────────────────────────────────────── */

/** Main Marmot library instance */
typedef struct Marmot Marmot;

/** MLS group state (internal) */
typedef struct MarmotMlsGroup MarmotMlsGroup;

/** MLS key package (internal) */
typedef struct MarmotMlsKeyPackage MarmotMlsKeyPackage;

/* ──────────────────────────────────────────────────────────────────────────
 * Group ID
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * MarmotGroupId:
 *
 * Variable-length MLS group ID. The MLS protocol assigns group IDs that
 * may vary in length. This struct holds a copy of the raw bytes.
 */
typedef struct {
    uint8_t *data;
    size_t   len;
} MarmotGroupId;

/** Create a MarmotGroupId from raw bytes (copies the data) */
MARMOT_API MarmotGroupId marmot_group_id_new(const uint8_t *data, size_t len);

/** Free a MarmotGroupId's internal data */
MARMOT_API void marmot_group_id_free(MarmotGroupId *gid);

/** Compare two MarmotGroupIds for equality */
MARMOT_API bool marmot_group_id_equal(const MarmotGroupId *a, const MarmotGroupId *b);

/** Get hex string representation (caller frees result) */
MARMOT_API char *marmot_group_id_to_hex(const MarmotGroupId *gid);

/* ──────────────────────────────────────────────────────────────────────────
 * Configuration
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * MarmotConfig:
 *
 * Configuration for Marmot behavior. All fields have secure defaults
 * matching the MDK reference implementation.
 */
typedef struct {
    /**
     * Maximum age for accepted events in seconds.
     * Events older than this are rejected to prevent replay attacks.
     * Default: 3888000 (45 days)
     */
    uint64_t max_event_age_secs;

    /**
     * Maximum future timestamp skew allowed in seconds.
     * Events too far in the future are rejected.
     * Default: 300 (5 minutes)
     */
    uint64_t max_future_skew_secs;

    /**
     * Number of past message decryption secrets to retain
     * for out-of-order delivery handling: per sender chain, the skipped
     * generations kept just below the newest one read.  Applied to every
     * group this instance reads (since 0.14.1, nostrc-dxb9), capped at 32
     * (the persisted cache): the default reads 32 behind.
     * Default: 100
     */
    uint32_t out_of_order_tolerance;

    /**
     * Maximum number of messages that can be skipped before
     * decryption fails (forward ratchet distance).  Applied to every group
     * this instance reads (since 0.14.1, nostrc-dxb9; before, always 1000).
     * Default: 1000
     */
    uint32_t max_forward_distance;

    /**
     * Number of epoch snapshots to retain for rollback support.
     * Default: 5
     */
    uint32_t epoch_snapshot_retention;

    /**
     * Time-to-live for snapshots in seconds.
     * Snapshots older than this are pruned on startup.
     * Default: 604800 (1 week)
     */
    uint64_t snapshot_ttl_seconds;

    /**
     * Permit legacy pre-MLS-framing messages that contain raw inner-event JSON
     * directly inside the NIP-44 layer. Disabled by default: MIP-03 messages
     * require MLS PrivateMessage framing, and missing/invalid MLS state is an
     * MLS error instead of an implicit compatibility downgrade.
     * Default: false
     */
    bool allow_legacy_raw_messages;

    /**
     * Accept other members' leaves that carry no account-identity proof
     * (marmot.member.account-identity-proof.v2) in LEGACY-profile groups
     * (MARMOT_GROUP_PROFILE_LEGACY: 0xF2EE group data, no
     * app_data_dictionary): members from MDK 0.8, Amethyst/Quartz and
     * libmarmot before 0.10.0. It applies to a Welcome's tree, to our own
     * Adds, and to inbound Commits (PublicMessage and PrivateMessage alike).
     *
     * Without the proof nothing but the KeyPackage event the inviter saw
     * binds the leaf to the account its credential names, so such a member
     * is MARMOT_MEMBER_IDENTITY_UNPROVEN (marmot_get_group_member_identities())
     * and callers should say so; marmot_key_package_event_matches_member()
     * checks a signed KeyPackage the account published.
     *
     * Never in other profiles: an adopted or unrecognised group requires a
     * valid proof on every leaf, whatever this says. A proof that is present
     * but does not verify is refused in every profile and mode (nostrc-7vyi).
     * Set false to require proofs in legacy groups too (the 0.10.0/0.11.0
     * default); marmot_set_allow_unproven_members() changes it later.
     * Default: true (since 0.12.0)
     */
    bool allow_unproven_members;

    /**
     * Create this instance's own KeyPackages and groups without an account
     * proof when it is not enrolled (marmot_set_account_proof()), as MDK 0.8
     * and libmarmot before 0.10.0 did. For tests that stand in for such
     * peers, and for migration tools; no application should set it: other
     * libmarmot members refuse such a leaf when they require proofs, and
     * every adopted-profile peer does. Before 0.12.0
     * allow_unproven_members did this too.
     * Default: false (since 0.12.0)
     */
    bool allow_unproven_self;

    /**
     * Keep a legacy group permissive at the Add that brings it its second
     * member. By default (false) that Add -- a group created alone, as
     * Groundhog creates them, getting its first invitees -- also requires
     * SelfRemove (0x000a) when our leaf and every invitee advertise it: MDK
     * 0.8's creation rule (LCD over the invitees), applied at the first Add
     * (nostrc-8ndz), so any member can commit a member's leave. True keeps
     * required_capabilities as they are, as MDK keeps a group it created
     * with no invitee, e.g. to admit later invitees without SelfRemove.
     * Default: false (since 0.12.0; the field is appended, rebuild callers)
     */
    bool keep_first_add_permissive;
} MarmotConfig;

/**
 * marmot_config_default:
 *
 * Initialize a MarmotConfig with secure defaults matching MDK.
 *
 * Returns: MarmotConfig with default values
 */
MARMOT_API MarmotConfig marmot_config_default(void);

/* ──────────────────────────────────────────────────────────────────────────
 * Group state
 * ──────────────────────────────────────────────────────────────────────── */

typedef enum {
    MARMOT_GROUP_STATE_ACTIVE   = 0,
    MARMOT_GROUP_STATE_INACTIVE = 1,
    MARMOT_GROUP_STATE_PENDING  = 2,
} MarmotGroupState;

MARMOT_API const char *marmot_group_state_to_string(MarmotGroupState state);
MARMOT_API MarmotGroupState marmot_group_state_from_string(const char *s);

/* ──────────────────────────────────────────────────────────────────────────
 * Group
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * MarmotGroup:
 *
 * Represents a Marmot group with metadata.
 * Mirrors MDK's Group struct for interoperability.
 */
typedef struct {
    /** MLS group ID (primary key, doesn't change) */
    MarmotGroupId mls_group_id;

    /** Nostr group ID used in published events (can change) */
    uint8_t nostr_group_id[32];

    /** Group name (UTF-8, caller-owned) */
    char *name;

    /** Group description (UTF-8, caller-owned) */
    char *description;

    /** Group image hash (32 bytes, or NULL if no image) */
    uint8_t *image_hash;    /* [32] or NULL */

    /** Image encryption key/seed (32 bytes, or NULL) */
    uint8_t *image_key;     /* [32] or NULL */

    /** Image nonce (12 bytes, or NULL) */
    uint8_t *image_nonce;   /* [12] or NULL */

    /** Admin public keys (array of 32-byte x-only pubkeys) */
    uint8_t (*admin_pubkeys)[32];
    size_t   admin_count;

    /** Last message event ID hex (or NULL) */
    char *last_message_id;

    /** Last message timestamp (0 if unset) */
    int64_t last_message_at;

    /** Last message processed timestamp (0 if unset) */
    int64_t last_message_processed_at;

    /** Current MLS epoch */
    uint64_t epoch;

    /** Group state */
    MarmotGroupState state;

    /** A legacy group's MIP-01 marmot_group_data version (nostrc-x215):
     *  1 means `image_key` is the group image's encryption key itself; 2 or
     *  later, a seed the image key is derived from.  0: not known (an
     *  adopted group, or a record stored before 0.14.1).  Since 0.14.1. */
    uint16_t group_data_version;
} MarmotGroup;

/** Allocate and zero-initialize a MarmotGroup */
MARMOT_API MarmotGroup *marmot_group_new(void);

/** Deep-free a MarmotGroup and all its owned data */
MARMOT_API void marmot_group_free(MarmotGroup *group);

/* ──────────────────────────────────────────────────────────────────────────
 * Message state
 * ──────────────────────────────────────────────────────────────────────── */

typedef enum {
    MARMOT_MSG_STATE_CREATED            = 0,
    MARMOT_MSG_STATE_PROCESSED          = 1,
    MARMOT_MSG_STATE_DELETED            = 2,
    MARMOT_MSG_STATE_EPOCH_INVALIDATED  = 3,
} MarmotMessageState;

/* ──────────────────────────────────────────────────────────────────────────
 * Message
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * MarmotMessage:
 *
 * A decrypted group message.
 * Mirrors MDK's Message struct for interoperability.
 */
typedef struct {
    /** Event ID (32 bytes) */
    uint8_t id[32];

    /** Author pubkey (32 bytes x-only) */
    uint8_t pubkey[32];

    /** Event kind */
    uint32_t kind;

    /** MLS group ID */
    MarmotGroupId mls_group_id;

    /** Sender-assigned timestamp */
    int64_t created_at;

    /** Local processing timestamp */
    int64_t processed_at;

    /** Decrypted content (UTF-8, caller-owned) */
    char *content;

    /** Event tags as JSON string (caller-owned, or NULL) */
    char *tags_json;

    /** Full unsigned event as JSON (caller-owned, or NULL) */
    char *event_json;

    /** Wrapper event ID (32 bytes — the kind:1059 gift wrap) */
    uint8_t wrapper_event_id[32];

    /** MLS epoch when processed (0 if unknown) */
    uint64_t epoch;

    /** Message state */
    MarmotMessageState state;
} MarmotMessage;

/** Allocate and zero-initialize a MarmotMessage */
MARMOT_API MarmotMessage *marmot_message_new(void);

/** Deep-free a MarmotMessage and all its owned data */
MARMOT_API void marmot_message_free(MarmotMessage *msg);

/* ──────────────────────────────────────────────────────────────────────────
 * Welcome state
 * ──────────────────────────────────────────────────────────────────────── */

typedef enum {
    MARMOT_WELCOME_STATE_PENDING  = 0,
    MARMOT_WELCOME_STATE_ACCEPTED = 1,
    MARMOT_WELCOME_STATE_DECLINED = 2,
    MARMOT_WELCOME_STATE_FAILED   = 3,
} MarmotWelcomeState;

/* ──────────────────────────────────────────────────────────────────────────
 * Welcome
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * MarmotWelcome:
 *
 * A received welcome (group invitation).
 * Mirrors MDK's Welcome struct for interoperability.
 */
typedef struct {
    /** Rumor event ID (32 bytes) */
    uint8_t id[32];

    /** Full unsigned event JSON (caller-owned) */
    char *event_json;

    /** MLS group ID */
    MarmotGroupId mls_group_id;

    /** Nostr group ID (32 bytes) */
    uint8_t nostr_group_id[32];

    /** Group name (caller-owned) */
    char *group_name;

    /** Group description (caller-owned) */
    char *group_description;

    /** Group image hash (32 bytes, or NULL) */
    uint8_t *group_image_hash;

    /** Admin public keys (array of 32-byte x-only pubkeys) */
    uint8_t (*group_admin_pubkeys)[32];
    size_t   group_admin_count;

    /** Group relay URLs (null-terminated array of strings, caller-owned) */
    char **group_relays;
    size_t  group_relay_count;

    /** Welcomer's pubkey (32 bytes x-only) */
    uint8_t welcomer[32];

    /** Number of members in the group at invite time */
    uint32_t member_count;

    /** Welcome state */
    MarmotWelcomeState state;

    /** Wrapper event ID (32 bytes — the kind:1059 gift wrap) */
    uint8_t wrapper_event_id[32];
} MarmotWelcome;

/** Allocate and zero-initialize a MarmotWelcome */
MARMOT_API MarmotWelcome *marmot_welcome_new(void);

/** Deep-free a MarmotWelcome and all its owned data */
MARMOT_API void marmot_welcome_free(MarmotWelcome *welcome);

/* ──────────────────────────────────────────────────────────────────────────
 * Group exporter secret
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct {
    MarmotGroupId mls_group_id;
    uint64_t epoch;
    uint8_t  secret[32];
} MarmotExporterSecret;

/* ──────────────────────────────────────────────────────────────────────────
 * Group relay
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct {
    char *relay_url;           /* caller-owned */
    MarmotGroupId mls_group_id;
} MarmotGroupRelay;

/* ──────────────────────────────────────────────────────────────────────────
 * Nostr Group Data Extension (0xF2EE)
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * MarmotGroupDataExtension:
 *
 * The Marmot Group Data Extension embedded in the MLS GroupContext.
 * Contains Nostr-specific group metadata.
 *
 * This is TLS-serialized (MIP-01) using length-prefixed encoding.
 */
typedef struct {
    /** Extension format version (current: 2) */
    uint16_t version;

    /** Nostr group ID (32 bytes, random) */
    uint8_t nostr_group_id[32];

    /** Group name (UTF-8, caller-owned) */
    char *name;

    /** Group description (UTF-8, caller-owned) */
    char *description;

    /** Admin public keys (array of 32-byte x-only pubkeys) */
    uint8_t (*admins)[32];
    size_t   admin_count;

    /** Relay URLs (null-terminated strings) */
    char **relays;
    size_t  relay_count;

    /** Optional: group image hash (32 bytes) */
    uint8_t *image_hash;    /* [32] or NULL */

    /** Optional: image key/seed (32 bytes) */
    uint8_t *image_key;     /* [32] or NULL */

    /** Optional: image nonce (12 bytes) */
    uint8_t *image_nonce;   /* [12] or NULL */

    /** Optional: image upload key/seed (32 bytes, v2 only) */
    uint8_t *image_upload_key; /* [32] or NULL */

    /** The fields a later version (> MARMOT_EXTENSION_VERSION) appends, kept
     *  verbatim and written back unchanged (MIP-01 forward compatibility), or
     *  NULL. Since 0.11.0. */
    uint8_t *extra;
    size_t   extra_len;
} MarmotGroupDataExtension;

/** Allocate and zero-initialize a MarmotGroupDataExtension */
MARMOT_API MarmotGroupDataExtension *marmot_group_data_extension_new(void);

/** Deep-free a MarmotGroupDataExtension */
MARMOT_API void marmot_group_data_extension_free(MarmotGroupDataExtension *ext);

/** Serialize extension to TLS wire format. Caller frees *out_data. */
MARMOT_API int marmot_group_data_extension_serialize(const MarmotGroupDataExtension *ext,
                                           uint8_t **out_data, size_t *out_len);

/** Deserialize a MIP-01 extension (version 1 or later) from TLS wire format.
 *  Since 0.12.0 libmarmot 0.10.0's own layout is not accepted here (it is
 *  read only from a group's stored state). Caller frees result. */
MARMOT_API MarmotGroupDataExtension *marmot_group_data_extension_deserialize(
    const uint8_t *data, size_t len);

/* ──────────────────────────────────────────────────────────────────────────
 * Pagination
 * ──────────────────────────────────────────────────────────────────────── */

typedef enum {
    MARMOT_SORT_CREATED_AT_FIRST   = 0,
    MARMOT_SORT_PROCESSED_AT_FIRST = 1,
} MarmotSortOrder;

typedef struct {
    size_t limit;
    size_t offset;
    MarmotSortOrder sort_order;
} MarmotPagination;

/** Default pagination (limit=1000, offset=0, sort=created_at) */
MARMOT_API MarmotPagination marmot_pagination_default(void);

/* ──────────────────────────────────────────────────────────────────────────
 * Message processing result
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct MarmotMemberIdentity MarmotMemberIdentity;

typedef enum {
    MARMOT_RESULT_APPLICATION_MESSAGE = 0,
    MARMOT_RESULT_COMMIT              = 1,
    MARMOT_RESULT_PROPOSAL            = 2,
    MARMOT_RESULT_UNPROCESSABLE       = 3,
    MARMOT_RESULT_OWN_MESSAGE         = 4,
} MarmotMessageResultType;

/**
 * MarmotMessageResult:
 *
 * Result of processing an incoming group message.
 */
typedef struct {
    MarmotMessageResultType type;

    /** Valid when type == MARMOT_RESULT_APPLICATION_MESSAGE */
    struct {
        /** Decrypted inner event JSON (caller-owned) */
        char *inner_event_json;
        /** Sender pubkey hex (caller-owned) */
        char *sender_pubkey_hex;
        /** MLS epoch the message was sent in: the source epoch of any
         *  encrypted-media-v2 attachment it carries (marmot_media_decrypt) */
        uint64_t epoch;
    } app_msg;

    /** Valid when type == MARMOT_RESULT_COMMIT */
    struct {
        /** Updated group info (caller-owned, may be NULL) */
        MarmotGroup *updated_group;
        /** Since 0.12.0 (nostrc-2um6): the members (hex, caller-owned) this
         *  Commit took out on their own request -- a SelfRemove, or a Remove
         *  a member sent for itself -- whether or not this member saw the
         *  proposal. */
        char **departed_pubkey_hexes;
        size_t departed_count;
        /** Since 0.12.0: the authenticated committer of an inbound Commit
         *  (hex, caller-owned; NULL when not known: our own Commit echoed
         *  back, one judged while we are removed), e.g. to tell whether an
         *  admin's Commit left a leave request of ours unconsumed
         *  (nostrc-2um6 re-review R1) or who added a member (nostrc-6ukh). */
        char *committer_pubkey_hex;
        /** The committer's leaf (UINT32_MAX when committer_pubkey_hex is
         * NULL). It is the one leaf a Commit renews in place: its UpdatePath
         * leaf, which may carry a new signature key, was signed in by the
         * leaf's previous key and keeps its account -- the same device,
         * renewed (chain of custody: whatever the old key was known to be,
         * the new one is). Every other leaf a Commit changes was added, and
         * is a new identity claim. Since 0.12.0. */
        uint32_t committer_leaf;
        /** Since 0.12.0 (nostrc-qp24.5.1.3): the Commit changed an adopted
         *  group's signed Nostr routing (0x8004): its nostr_group_id
         *  (updated_group carries the new one), its relays, or both.
         *  marmot_get_group_routing() gives the new relays and every
         *  address the group had; previous_nostr_group_id is the one this
         *  Commit left (equal to the new one when only the relays changed).
         *  Keep reading the old address for the earlier epochs' traffic. */
        bool routing_changed;
        uint8_t previous_nostr_group_id[32];
    } commit;

    /** Valid when type == MARMOT_RESULT_PROPOSAL (since 0.12.0,
     *  nostrc-2um6): a member's standalone Proposal, authenticated in the
     *  current epoch and kept for the Commit that references it. */
    struct {
        /** MLS proposal type (MARMOT_PROPOSAL_TYPE_*) */
        uint16_t proposal_type;
        /** The member that sent it, hex (caller-owned) */
        char *sender_pubkey_hex;
        /** The member it removes, hex (caller-owned); NULL for other types */
        char *target_pubkey_hex;
        /** The sender asks to leave: a SelfRemove, or a Remove of itself */
        bool leave;
    } proposal;

    /** Since 0.12.0 (nostrc-w1m0, Marmot convergence): valid with any
     *  type.  Processing this event made another branch of the group's
     *  history canonical (a competing branch now scores higher: deeper, or
     *  witnessed by more members' messages, or first by the Commit
     *  ordering).  Commits this member had applied were superseded: every
     *  group change they announced did not happen (the group as it is now
     *  is in commit.updated_group for a COMMIT result, else read it again),
     *  and the application messages delivered on the losing branch are
     *  withdrawn -- their stored copies are MARMOT_MSG_STATE_EPOCH_INVALIDATED.
     *  A losing branch stays retained and may still win later: then the
     *  messages it had delivered are restored (restored_message_ids). */
    struct {
        /** Another branch became canonical. */
        bool branch_recovered;
        /** The last epoch the two branches share. */
        uint64_t fork_epoch;
        /** SHA-256 (hex, caller-owned) of each superseded Commit's
         *  MLSMessage, oldest first. */
        char **superseded_commit_digests;
        size_t superseded_count;
        /** Outer kind:445 event ids (hex, caller-owned) of the stored
         *  messages withdrawn. */
        char **invalidated_message_ids;
        size_t invalidated_count;
        /** Since 0.14.1 (nostrc-su0v): outer kind:445 event ids (hex,
         *  caller-owned) of stored messages an earlier branch change
         *  withdrew whose branch is canonical again: they are delivered
         *  again -- their stored copies have their earlier state back
         *  (read them from storage; their processed markers stay, so the
         *  same events offered again are MARMOT_RESULT_OWN_MESSAGE). */
        char **restored_message_ids;
        size_t restored_count;
    } convergence;

    /** Since 0.14.1 (nostrc-8gbp): the roster immediately after this
     *  deferred Commit applied, before any following deferred Commit.
     *  Present only on COMMIT results returned by
     *  marmot_clear_pending_commit_with_results(). Members are owned by
     *  the result and freed by marmot_message_result(s)_free(). Empty is
     *  a valid roster; `present` distinguishes it from no snapshot. */
    struct {
        bool present;
        MarmotMemberIdentity *members;
        size_t count;
    } commit_roster;
} MarmotMessageResult;

/** MLS proposal types reported in MarmotMessageResult and
 *  MarmotPendingProposal (RFC 9420 section 17.4; Marmot registry). */
#define MARMOT_PROPOSAL_TYPE_ADD          0x0001
#define MARMOT_PROPOSAL_TYPE_UPDATE       0x0002
#define MARMOT_PROPOSAL_TYPE_REMOVE       0x0003
#define MARMOT_PROPOSAL_TYPE_GROUP_CONTEXT_EXTENSIONS 0x0007
#define MARMOT_PROPOSAL_TYPE_SELF_REMOVE  0x000A

/**
 * MarmotLeaveKind:
 * @MARMOT_LEAVE_SELF_REMOVE: a SelfRemove proposal (the group's
 *   required_capabilities list it); any remaining member commits it
 * @MARMOT_LEAVE_REMOVE_REQUEST: a Remove of our own leaf, sent as a
 *   PrivateMessage (MDK 0.8's leave where SelfRemove is not required); an
 *   admin commits it
 *
 * How marmot_self_remove() leaves a group (since 0.12.0).
 */
typedef enum {
    MARMOT_LEAVE_SELF_REMOVE    = 1,
    MARMOT_LEAVE_REMOVE_REQUEST = 2,
} MarmotLeaveKind;

/**
 * MarmotPendingProposal:
 *
 * A standalone Proposal of the group's current epoch that no Commit has
 * consumed yet (marmot_get_pending_proposals(), since 0.12.0).
 */
typedef struct {
    uint16_t type;          /**< MARMOT_PROPOSAL_TYPE_* */
    uint8_t  sender[32];    /**< the member that sent it */
    bool     has_target;    /**< a Remove or SelfRemove */
    uint8_t  target[32];    /**< the member it removes */
    bool     leave;         /**< the sender asks to leave */
    bool     own;           /**< ours (our own SelfRemove) */
    bool     committable;   /**< marmot_commit_pending_proposals() would commit it now */
    uint8_t  ref[32];       /**< its ProposalRef (RFC 9420 section 5.2), what a Commit cites */
} MarmotPendingProposal;

/** Free a MarmotMessageResult's owned data */
MARMOT_API void marmot_message_result_free(MarmotMessageResult *result);

/** Free each of `count` results and the array itself (NULL is a no-op).
 *  Since 0.14.1. */
MARMOT_API void marmot_message_results_free(MarmotMessageResult *results, size_t count);

/* ──────────────────────────────────────────────────────────────────────────
 * Group creation result
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * MarmotCreateGroupResult:
 *
 * Result of creating a new group. Contains the group metadata,
 * welcome rumors for each invited member, and the evolution event.
 */
typedef struct {
    /** The created group */
    MarmotGroup *group;

    /** Welcome rumor events (unsigned, one per invited member) */
    char **welcome_rumor_jsons;  /* JSON strings, caller-owned */
    size_t  welcome_count;

    /** Evolution event JSON (the kind:445 commit, caller-owned) */
    char *evolution_event_json;
} MarmotCreateGroupResult;

/** Free a MarmotCreateGroupResult's owned data */
MARMOT_API void marmot_create_group_result_free(MarmotCreateGroupResult *result);

/* ──────────────────────────────────────────────────────────────────────────
 * Group update types
 * ──────────────────────────────────────────────────────────────────────── */

typedef enum {
    MARMOT_UPDATE_ADD_MEMBERS     = 1,
    MARMOT_UPDATE_REMOVE_MEMBERS  = 2,
    MARMOT_UPDATE_RENAME          = 3,
    MARMOT_UPDATE_DESCRIPTION     = 4,
    MARMOT_UPDATE_ADD_ADMINS      = 5,
    MARMOT_UPDATE_REMOVE_ADMINS   = 6,
    MARMOT_UPDATE_ADD_RELAYS      = 7,
    MARMOT_UPDATE_REMOVE_RELAYS   = 8,
    MARMOT_UPDATE_SELF_UPDATE     = 9,
} MarmotUpdateType;

/* ──────────────────────────────────────────────────────────────────────────
 * Key package creation result
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct {
    /** Key package event JSON (kind:30443; signed by marmot_create_key_package,
     *  unsigned by marmot_create_key_package_unsigned; caller-owned) */
    char *event_json;

    /** Key package reference (hash, 32 bytes) */
    uint8_t key_package_ref[32];
} MarmotKeyPackageResult;

/** Free a MarmotKeyPackageResult's owned data */
MARMOT_API void marmot_key_package_result_free(MarmotKeyPackageResult *result);

/* ──────────────────────────────────────────────────────────────────────────
 * Key package info (stored metadata for published KeyPackages)
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct {
    /** KeyPackageRef (32 bytes, primary key) */
    uint8_t ref[32];

    /** Owner's Nostr pubkey (32 bytes, x-only) */
    uint8_t owner_pubkey[32];

    /** Relay URLs (caller-owned) */
    char **relay_urls;
    size_t relay_count;

    /** Creation timestamp */
    int64_t created_at;

    /** Whether this is the active (latest) key package for this pubkey and
     *  its profile: since 0.12.0 an account has one active KeyPackage per
     *  profile, each in its own slot (nostrc-lf62) */
    bool active;
} MarmotKeyPackageInfo;

/** Allocate and zero-initialize a MarmotKeyPackageInfo */
MARMOT_API MarmotKeyPackageInfo *marmot_key_package_info_new(void);

/** Deep-free a MarmotKeyPackageInfo and all its owned data */
MARMOT_API void marmot_key_package_info_free(MarmotKeyPackageInfo *info);

/* ──────────────────────────────────────────────────────────────────────────
 * Outgoing message result
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct {
    /** Group message event JSON (kind:445, unsigned, caller-owned) */
    char *event_json;

    /** Stored message record */
    MarmotMessage *message;
} MarmotOutgoingMessage;

/** Free a MarmotOutgoingMessage's owned data */
MARMOT_API void marmot_outgoing_message_free(MarmotOutgoingMessage *result);

/* ──────────────────────────────────────────────────────────────────────────
 * Group config for creation
 * ──────────────────────────────────────────────────────────────────────── */

typedef struct {
    char *name;
    char *description;
    uint8_t (*admin_pubkeys)[32];
    size_t   admin_count;
    char **relay_urls;
    size_t  relay_count;
} MarmotGroupConfig;

/* ──────────────────────────────────────────────────────────────────────────
 * MIP-04: Encrypted Media types
 * ──────────────────────────────────────────────────────────────────────── */

/**
 * MarmotImetaInfo:
 *
 * Deprecated: libmarmot's pre-0.12 media format, read-only (see
 * marmot_decrypt_media).  Encrypted-media-v2 is MarmotMediaReference.
 *
 * Metadata about an encrypted media file, stored in the Nostr event's
 * "imeta" tag (NIP-94). Used for decryption.
 */
typedef struct {
    char    *mime_type;      /**< MIME type (e.g., "image/png") */
    char    *filename;       /**< Original filename (optional) */
    char    *url;            /**< URL where encrypted file is hosted (optional) */
    size_t   original_size;  /**< Unencrypted file size in bytes */
    uint8_t  file_hash[32];  /**< SHA-256 of the plaintext file */
    uint8_t  nonce[12];      /**< ChaCha20-Poly1305 nonce used for encryption */
    uint64_t epoch;          /**< MLS epoch when the encryption key was derived */
} MarmotImetaInfo;

/**
 * MarmotEncryptedMedia:
 *
 * Result of marmot_encrypt_media(). Contains the encrypted data
 * and metadata needed for upload and sharing.
 */
typedef struct {
    uint8_t        *encrypted_data;  /**< Encrypted file bytes (caller frees) */
    size_t          encrypted_len;   /**< Length of encrypted_data */
    uint8_t         nonce[12];       /**< ChaCha20-Poly1305 nonce */
    uint8_t         file_hash[32];   /**< SHA-256 of original file */
    size_t          original_size;   /**< Original file size */
    MarmotImetaInfo imeta;           /**< Metadata for the Nostr event tag */
} MarmotEncryptedMedia;

/** Clear and free all data within an encrypted media result */
MARMOT_API void marmot_encrypted_media_clear(MarmotEncryptedMedia *result);

#ifdef __cplusplus
}
#endif

#endif /* MARMOT_TYPES_H */
