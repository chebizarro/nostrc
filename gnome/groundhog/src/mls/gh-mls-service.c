#include "gh-mls-service.h"
#include "gh-emoji.h"
#include <sqlite3.h>
#include <sodium.h>

#include "gh-agent-event.h"
#include "gh-agent-activity-marmot.h"
#include "gh-store-agent-activity.h"
#include "gh-auth-policy.h"
#include "gh-conversation-private.h"
#include "gh-identity.h"
#include "gh-message-status.h"
#include "gh-mls-commits.h"
#include "gh-mls-key-packages.h"
#include "gh-mls-imeta.h"
#include "gh-nip17-envelope.h"
#include "gh-relay-publish.h"
#include "gh-relay-scope.h"
#include "gh-store-marmot.h"
#include "gh-store-mls.h"
#include "gh-store-mls-identity.h"
#include "gh-store-reactions.h"
#include "gh-reaction.h"
#include "gh-reaction-store.h"
#include "gh-signer.h"

#include <marmot/marmot-group-components.h>

#include <nostr-event.h>
#include <nostr-filter.h>
#include <nostr-tag.h>
#include <nostr-utils.h>
#include <stdlib.h>
#include <string.h>

G_DEFINE_QUARK(gh-mls-service-error-quark, gh_mls_service_error)

/* Store cursors (gh-store.h `cursors`): each KeyPackage format's last
 * publish time (key "" for the MDK 0.8 format, as before nostrc-lf62;
 * "adopted" for the adopted one) and each group's read cursor ("mls/" + a
 * hash of the group id: the scope is bounded and names no group). */
#define KEY_PACKAGE_CURSOR "mls/key-package"
#define KEY_PACKAGE_RELAY_SET "gh/key-package-write-relays"
#define KEY_PACKAGE_CANDIDATE_RELAYS "gh/key-package-candidate-relays"
/* Invitations that could not be opened, one per line:
 * "<wrapper hex> <inviter hex> <created_at> <0|1 key missing>". */
#define REFUSED_WELCOMES "gh/refused-welcomes"
/* Set once the refusals libmarmot recorded before REFUSED_WELCOMES existed
 * were listed there (refused_import_earlier()). */
#define REFUSED_WELCOMES_IMPORTED "gh/refused-welcomes-imported"
#define MAX_KEY_PACKAGE_CANDIDATE_RELAYS 256
#define KEY_PACKAGE_RELAY_SETTLE_MS 100
#define KEY_PACKAGE_RELAY_MAX_WAIT_MS 1000
/* When a due KeyPackage replacement was first held back for pending
 * invitations (0: not held); see key_package_hold(). */
#define KEY_PACKAGE_HELD_CURSOR "mls/key-package-held"
/* A new joiner reads back this far (its Welcome may arrive late). */
#define JOIN_BACKFILL ((gint64)2 * 24 * 3600)
/* Retry of unanswered Commits, Welcomes and sends: jittered, doubling. */
#define RETRY_MIN_S 15
#define RETRY_MAX_S 600
#define MAX_GROUP_RELAYS 16
/* A slot's accepted KeyPackage event ids remembered for a withdrawal. */
#define MAX_KEY_PACKAGE_EVENT_IDS 16
/* Earlier routing addresses read at once (libmarmot keeps 16 aliases). */
#define MAX_GROUP_ADDRESSES 16
/* The settings key that brings back the proof requirement (nostrc-6ukh). */
#define VERIFIED_ONLY_KEY "only-join-verified-mls-groups"
/* Whether the account also publishes the MDK 0.8 KeyPackage (nostrc-lf62
 * review L1; privacy charter amendment 2026-10-01). */
#define LEGACY_KEY_PACKAGES_KEY "mls-legacy-key-packages"
/* KeyPackages of the account's own Adds kept per group as evidence. */
#define MAX_OWN_EVIDENCE 64

/* GhRelayPublishOutcome values the store keeps (gh-mls-commits.c too). */
enum { OUTCOME_ACCEPTED = GH_RELAY_PUBLISH_ACCEPTED, OUTCOME_REJECTED = GH_RELAY_PUBLISH_REJECTED };

typedef struct _Round Round;
typedef struct _Delivery Delivery;

/* An earlier routing address of an adopted group (nostrc-ms4d): an h tag the
 * group left, at the relays it was read at then. A routing change leaves
 * the traffic of the epochs before it there (late messages, competing
 * Commits; nostr-routing-v1.md "Routing rotation"), which libmarmot still
 * routes to the group (an alias). Read until the group is two epochs past
 * it -- libmarmot then reads nothing of those epochs any more -- or
 * GH_MLS_SERVICE_ROUTING_RETAIN_S after it was left. */
typedef struct {
  gchar id[65];              /* the h tag, lowercase hex */
  GStrv relays;              /* sorted */
  guint64 epoch;             /* the epoch the Commit that left it entered */
  gint64 retired_at;         /* when that Commit was applied (unix seconds) */
  gint64 since;              /* the REQ's since for it (0: none) */
} Address;

static void
address_free(gpointer data)
{
  Address *address = data;
  g_strfreev(address->relays);
  g_free(address);
}

struct _GhMlsGroup {
  GObject parent_instance;
  GhMlsService *service;     /* owner; a group dies with it */
  MarmotGroupId gid;
  gchar *gid_hex;
  gchar *room_id;
  gchar nostr_hex[65];
  gchar *name;
  gchar *description;
  guint64 epoch;
  gboolean conflict_pending;
  guint conflict_withdrawn;
  guint conflict_undone;
  gboolean active;
  GhMlsGroupEnd end;
  gchar *removed_by;         /* hex, or NULL */
  gboolean removal_final;    /* REMOVED and no competing Commit can undo it */
  GhMlsReadState read;
  gboolean is_admin;
  gboolean adopted;          /* the adopted Marmot profile, else MDK 0.8 (fixed) */
  gboolean pending_commit;
  guint unsent_welcomes;
  GStrv members;
  GStrv admins;
  GStrv relays;              /* the current routing's relays (an adopted group's signed
                              * 0x8004 list): published to, and read */
  GPtrArray *addresses;      /* Address: earlier routing still read (nostrc-ms4d) */
  GStrv read_relays;         /* every relay read: relays and the addresses', sorted */
  /* Reading: one scope per set of addresses a relay serves (nostrc-ms4d), so
   * a relay is asked only for the h tags it carries. */
  GPtrArray *scopes;         /* GhRelayScope (owned) */
  GHashTable *url_scope;     /* url -> its scope (borrowed) */
  guint retain_source;       /* GhClock: the next address to age out */
  GHashTable *settled;       /* url -> GINT_TO_POINTER(1 eose / 2 failed / 3 never
                              * subscribed / 4 eose, older events missing) */
  gint64 cursor_pending;   /* highest advance queued on the worker */
  gint64 cursor;             /* everything before it was processed */
  gint64 newest;             /* newest accepted created_at this session (bounded) */
  GCancellable *live_read;   /* current serialized receive, if any */
  GQueue live_updates;       /* relay updates ordered after that receive */
  gsize live_update_bytes;
  gboolean live_overflow;
  GQueue backfill;           /* Stored: backfill of every relay, applied oldest first */
  GHashTable *backfill_ids;   /* ids retained by this buffer, beyond the scope seen window */
  guint backfill_seq;
  GHashTable *backfilling;   /* url -> gint64*: relays delivering a backfill round that has
                              * not ended, and when each last delivered (monotonic) */
  guint quiet_source;        /* gives up relays silent too long (final review N1) */
  gsize backfill_bytes;      /* JSON bytes in backfill (review B4 bound) */
  gboolean history_incomplete; /* a relay's backfill ended incomplete (settled 4) */
  GQueue held;               /* Held: kind 445 of a later epoch, oldest first */
  GHashTable *held_ids;      /* their event ids (owned by the Held records) */
  gboolean decrypt_pending;  /* a shown Held is waiting (nostrc-oya4) */
  guint pending_source;      /* re-judges decrypt-pending when a Held ages out */
  GHashTable *junk_ids;      /* ids aged out unread: held again silently (bounded) */
  GQueue junk_order;         /* the same ids, oldest first (owned here) */
  gint64 pinned;             /* oldest created_at dropped unread this session; 0: none */
  gint64 floor;              /* when the account joined (or made) the group; 0: unknown */
  guint held_processing;       /* an asynchronous held pass still owns these records */
  gboolean retrying;         /* retry_held() runs: a nested Commit only asks again */
  gboolean retry_again;
  gboolean departures_known, upgrade_known, epoch_departures, epoch_upgrade;
  guint eligibility_pending; /* bit set per outstanding worker eligibility check */
  gboolean welcome_reading, leave_work_pending;
  guint64 order_revision; /* canonical state/secrets changed, including same-epoch reorg */
  guint backfill_draining; /* held and buffered apps share one generation-ordered pass */
  gint64 retained_retry_us;  /* the last retry for a retained Commit (monotonic) */
  guint retained_source;     /* a retry for retained Commits, coalesced (W25 review M1) */
  /* Changes: the Commit being published, and who waits for it. */
  Round *round;
  GPtrArray *waiters;        /* GTask */
  /* Leaving (nostrc-2um6): our SelfRemove, while a member has to commit it. */
  gboolean leaving;
  gchar *leave_json;         /* the SelfRemove event of the current epoch */
  GhRelayPublish *leave_publish; /* publishing it; NULL once a relay took it */
  gboolean leave_sent;       /* a group relay accepted leave_json */
  gboolean leave_via_admin;  /* the leave is a Remove request an admin commits (review M1) */
  GhMlsLeaveFailure leave_failure; /* why the last leave was dropped (review L3, R1) */
  /* Re-review R1: admin Commits that moved the group on without our Remove
   * request. MDK 0.8's admin auto-commit drops such a request and commits
   * an empty Commit, so re-requesting each epoch would never end. */
  guint leave_misses;
  gboolean leave_admin_commit;   /* the Commit just applied was an admin's */
  /* Others leaving: members who asked to (hex), and the delayed Commit. */
  GHashTable *leavers;
  guint departures_source;
  gboolean departures_after_held;
  /* nostrc-8ndz: our admin Commit requiring SelfRemove, delayed; tried once
   * per epoch (upgrade_epoch is the epoch tried, plus one; 0: none). */
  guint upgrade_source;
  guint64 upgrade_epoch;
  /* Review M1: an automatic Commit of ours (the upgrade, a departure) is out;
   * the admin's own changes made meanwhile wait behind it (QueuedChange). */
  gboolean staging;            /* a local change is queued on the store worker */
  gboolean auto_change;
  GQueue queued;
  /* Review L2: url -> failures in a row of a relay read only for an earlier
   * address (dropped at GH_MLS_SERVICE_EARLIER_RELAY_FAILURES). */
  GHashTable *earlier_failures;
  /* Member identities (nostrc-6ukh). */
  GHashTable *devices;       /* "account:signature key" (hex) -> Device */
  gboolean devices_loaded;   /* read once: a device new after that was just added */
  gboolean devices_changed;  /* deferred roster changes not yet signaled by group_refresh */
  gchar *last_committer;     /* hex: whose Commit the next refresh follows, or NULL */
  guint32 last_committer_leaf; /* its leaf, the one leaf it renews (UINT32_MAX: none) */
  guint unverified;          /* accounts CHECKING or UNVERIFIED */
  GPtrArray *own_evidence;   /* KeyPackage JSON of the account's own Adds */
  gboolean records_forgotten; /* ended for good: its member records are gone (N3) */
  gchar *refused_json;       /* an admin's Commit refused for good (nostrc-prrl), or NULL */
  gint64 refused_at;         /* its created_at: the cursor stays behind it (L2) */
  GhMlsRefusal refusal;
  GHashTable *refusal_witnesses; /* hex: members read at this epoch after it (R4) */
};

enum {
  GROUP_PROP_0,
  GROUP_PROP_GROUP_ID,
  GROUP_PROP_ROOM_ID,
  GROUP_PROP_NAME,
  GROUP_PROP_DESCRIPTION,
  GROUP_PROP_EPOCH,
  GROUP_PROP_ACTIVE,
  GROUP_PROP_END,
  GROUP_PROP_REMOVED_BY,
  GROUP_PROP_READ_STATE,
  GROUP_PROP_IS_ADMIN,
  GROUP_PROP_PENDING_COMMIT,
  GROUP_PROP_UNSENT_WELCOMES,
  GROUP_PROP_UNREADABLE,
  GROUP_PROP_DECRYPT_PENDING,
  GROUP_PROP_HISTORY_INCOMPLETE,
  GROUP_PROP_LEAVING,
  GROUP_PROP_LEAVE_FAILED,
  GROUP_PROP_UNVERIFIED_MEMBERS,
  GROUP_PROP_CHANGE_REFUSED,
  N_GROUP_PROPS
};
static GParamSpec *group_props[N_GROUP_PROPS];
enum {
  GROUP_SIGNAL_MEMBERS_CHANGED,
  GROUP_SIGNAL_MEMBER_LEFT,
  GROUP_SIGNAL_CONFLICT_RESOLVED,
  N_GROUP_SIGNALS
};
static guint group_signals[N_GROUP_SIGNALS];

G_DEFINE_FINAL_TYPE(GhMlsGroup, gh_mls_group, G_TYPE_OBJECT)

/* One KeyPackage format's publication (nostrc-lf62): its own `d` slot in
 * libmarmot, publish, relay ACK and cursor. */
typedef struct {
  GhMlsService *service;             /* owner (the slot is embedded in it) */
  GhMlsKeyPackageFormat format;
  GhMlsKeyPackageState state;
  gchar *id;                         /* the event last accepted by a relay */
  GPtrArray *event_ids;              /* every event of the slot accepted this run, oldest
                                      * first (bounded): a withdrawal's `e` tags (M4) */
  gboolean busy;                     /* made, being signed or published */
  gboolean rotate;                   /* a replacement was asked for */
  gboolean held;                     /* its due replacement waits for invitations */
  gboolean withdrawing;              /* publishing a deletion request for the slot (L1) */
  gchar *withdraw_json;              /* fixed NIP-09 request, including its date */
  GPtrArray *withdraw_remaining;    /* original destinations without an OK */
  GhRelayPublish *withdrawal;        /* that request's publish (borrowed: slot->publish) */
  GhRelayPublish *publish;
  guint8 ref[32];                    /* KeyPackageRef of the one in flight */
  gboolean in_flight;                /* ...until its first relay OK confirms it */
  gboolean keep_old_keys;            /* nostrc-cyxb: a forced companion publish does not
                                      * retire the held slot's keys (pending invitations
                                      * made with them still open when the Welcome arrives) */
  gboolean deferred_retire;          /* a confirmed forced companion still protects old keys */
  gboolean deferred_loaded;
  gboolean deferred_persisted;
  guint8 deferred_ref[32];
  gboolean repair;                   /* a companion was not accepted by every write relay */
  gboolean repair_loaded;
  gboolean migrating;               /* rewrap of the same MLS keys for a new relay set */
  gboolean all_acked;                /* every relay accepted this run's ordinary publish */
  gchar *pending_json;               /* signed ordinary publish awaiting its first OK */
  GStrv published_urls;             /* target of that ordinary publish */
} KeyPackageSlot;

struct _GhMlsService {
  GObject parent_instance;
  GhStore *store;                  /* borrowed */
  MarmotStorage *storage;          /* owned by marmot */
  Marmot *marmot;
  gboolean allow_unproven;         /* FALSE: the account requires proofs (VERIFIED_ONLY_KEY) */
  GhStoreMls *rooms;
  gchar *account;
  guint8 account_key[32];
  GhClock *clock;
  GhAccountController *accounts;
  GhAuthPolicy *policy;
  GhConversationStore *conversations;
  GhReactionStore *reactions;          /* nullable; W26 slice B */
  guint max_backfill_events;       /* per group (review B4) */
  gsize max_backfill_bytes;
  gint64 backfill_quiet_us;        /* a relay silent this long stops holding a flush */
  gint64 pending_shown_us;         /* a Held keeps decrypt-pending this long at most */
  GhAccountRelays *account_relays;
  GhInboxResolver *inboxes;
  GSettings *settings;
  GhDmInbox *inbox;
  GhMlsConsentFunc may_look_up;
  gpointer consent_data;
  GNetworkMonitor *network;
  guint publish_deadline;
  guint lookup_deadline;
  gint64 key_package_lifetime;
  gint64 key_package_max_hold;
  gboolean legacy_only;            /* MDK 0.8 KeyPackages only (config) */
  gboolean disposed;

  GPtrArray *groups;               /* GhMlsGroup, oldest first */

  guint64 generation;              /* 0: not running */
  guint64 resume_run;          /* nonzero while a Commit resume job is queued */
  guint64 run;                     /* bumped whenever a run stops */
  gboolean online;
  GCancellable *cancellable;       /* of the running generation */
  gulong accounts_handler;
  gulong network_handler;
  gulong relays_handler;

  /* Account proof (libmarmot >= 0.10.0) */
  GhMlsIdentityState identity;
  gboolean identity_busy;
  guint64 identity_generation;     /* the account generation the state belongs to */
  GCancellable *identity_cancellable; /* the signer request: per account generation */

  /* KeyPackages: one publication per format (nostrc-lf62) */
  GhMlsKeyPackageState key_package;  /* of every format the account publishes */
  KeyPackageSlot kp[GH_MLS_KEY_PACKAGE_N_FORMATS];
  gboolean key_package_held;         /* a due replacement waits for invitations */
  gboolean kp_reading;          /* readiness check on the SQL worker */
  gboolean key_package_recheck;      /* the formats changed during a round: look again */
  guint key_package_hold_timer;      /* GhClock source: look at the hold again */
  guint key_package_sweep_timer;     /* GhClock source: the next not_after */
  GStrv kp_write_relays;             /* last fully reconciled set, also stored in mls_kv */
  gboolean kp_write_relays_loaded;
  GStrv kp_candidate_relays;         /* durable superset of attempted publish targets */
  gboolean kp_candidates_loaded;
  guint kp_reconcile_timer;          /* coalesce successive signed 10002 changes */
  gint64 kp_reconcile_started_us;     /* first pending change; bounds the coalescing window */
  GStrv kp_observed_write_relays;     /* latest effective signed 10002 set, not 10050 */
  gboolean kp_observed_relay_list;
  GStrv kp_target_relays;            /* in-flight reconciliation target */
  gboolean kp_migrating;
  gboolean kp_launching;
  gboolean kp_migrated[GH_MLS_KEY_PACKAGE_N_FORMATS];
  GhRelayPublish *kp_cleanup;        /* NIP-09 to relays no longer in 10002 */
  GStrv kp_cleanup_urls;             /* ACK-checked batches, at most 16 URLs each */
  gchar *kp_cleanup_json;
  guint kp_cleanup_offset;

  /* Member identities (nostrc-6ukh, W24 review H1) */
  GHashTable *verifying;           /* account hex: a Verify the user asked for runs */
  GPtrArray *known_key_packages;   /* KeyPackage JSON already fetched (invitations, Verify) */

  /* Welcomes and sends in flight */
  GHashTable *deliveries;          /* key (welcome id hex or outbox id) -> Delivery */
  guint retry;
  guint retry_s;
  /* nostrc-8ndz: when the last background SelfRemove upgrade was scheduled
   * to fire (store clock, unix milliseconds): the next one is staggered
   * after it. */
  gint64 upgrade_slot;

  /* NIP-88 polls (nostrc-a36s): group_id_hex:poll_event_id → GhMlsPoll. */
  GHashTable *polls;
};

enum { PROP_0, PROP_KEY_PACKAGE_STATE, PROP_IDENTITY_STATE, PROP_KEY_PACKAGE_HELD, N_PROPS };
static GParamSpec *props[N_PROPS];
enum {
  SIGNAL_INVITE_RECEIVED,
  SIGNAL_GROUP_ADDED,
  SIGNAL_INVITE_REFUSED,
  SIGNAL_INVITES_CHANGED,
  N_SIGNALS
};
static guint signals[N_SIGNALS];

static void gh_mls_service_list_model_init(GListModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(GhMlsService, gh_mls_service, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL,
                                                    gh_mls_service_list_model_init))

GType
gh_mls_key_package_state_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_MLS_KEY_PACKAGE_NONE, "GH_MLS_KEY_PACKAGE_NONE", "none" },
      { GH_MLS_KEY_PACKAGE_NO_RELAYS, "GH_MLS_KEY_PACKAGE_NO_RELAYS", "no-relays" },
      { GH_MLS_KEY_PACKAGE_PUBLISHING, "GH_MLS_KEY_PACKAGE_PUBLISHING", "publishing" },
      { GH_MLS_KEY_PACKAGE_PUBLISHED, "GH_MLS_KEY_PACKAGE_PUBLISHED", "published" },
      { GH_MLS_KEY_PACKAGE_FAILED, "GH_MLS_KEY_PACKAGE_FAILED", "failed" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static(
      g_intern_static_string("GhMlsKeyPackageState"), values));
  }
  return type;
}

GType
gh_mls_identity_state_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_MLS_IDENTITY_NOT_REQUIRED, "GH_MLS_IDENTITY_NOT_REQUIRED", "not-required" },
      { GH_MLS_IDENTITY_NONE, "GH_MLS_IDENTITY_NONE", "none" },
      { GH_MLS_IDENTITY_WAITING, "GH_MLS_IDENTITY_WAITING", "waiting" },
      { GH_MLS_IDENTITY_ENROLLED, "GH_MLS_IDENTITY_ENROLLED", "enrolled" },
      { GH_MLS_IDENTITY_DECLINED, "GH_MLS_IDENTITY_DECLINED", "declined" },
      { GH_MLS_IDENTITY_EXPIRED, "GH_MLS_IDENTITY_EXPIRED", "expired" },
      { GH_MLS_IDENTITY_FAILED, "GH_MLS_IDENTITY_FAILED", "failed" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static(
      g_intern_static_string("GhMlsIdentityState"), values));
  }
  return type;
}

GType
gh_mls_member_identity_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_MLS_MEMBER_PROVEN, "GH_MLS_MEMBER_PROVEN", "proven" },
      { GH_MLS_MEMBER_VERIFIED, "GH_MLS_MEMBER_VERIFIED", "verified" },
      { GH_MLS_MEMBER_CHECKING, "GH_MLS_MEMBER_CHECKING", "checking" },
      { GH_MLS_MEMBER_UNVERIFIED, "GH_MLS_MEMBER_UNVERIFIED", "unverified" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static("GhMlsMemberIdentity", values));
  }
  return type;
}

GType
gh_mls_refusal_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_MLS_REFUSAL_NONE, "GH_MLS_REFUSAL_NONE", "none" },
      { GH_MLS_REFUSAL_BROKEN_PROOF, "GH_MLS_REFUSAL_BROKEN_PROOF", "broken-proof" },
      { GH_MLS_REFUSAL_UNPROVEN, "GH_MLS_REFUSAL_UNPROVEN", "unproven" },
      { GH_MLS_REFUSAL_UNFOLLOWABLE, "GH_MLS_REFUSAL_UNFOLLOWABLE", "unfollowable" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static("GhMlsRefusal", values));
  }
  return type;
}

gboolean
gh_mls_requires_proofs(GSettings *settings)
{
  if (!settings)
    return FALSE;
  g_autoptr(GSettingsSchema) schema = NULL;
  g_object_get(settings, "settings-schema", &schema, NULL);
  return schema && g_settings_schema_has_key(schema, VERIFIED_ONLY_KEY) &&
         g_settings_get_boolean(settings, VERIFIED_ONLY_KEY);
}

GType
gh_mls_group_end_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_MLS_GROUP_END_NONE, "GH_MLS_GROUP_END_NONE", "none" },
      { GH_MLS_GROUP_END_LEFT, "GH_MLS_GROUP_END_LEFT", "left" },
      { GH_MLS_GROUP_END_REMOVED, "GH_MLS_GROUP_END_REMOVED", "removed" },
      { GH_MLS_GROUP_END_UNKNOWN, "GH_MLS_GROUP_END_UNKNOWN", "unknown" },
      { GH_MLS_GROUP_END_LEFT_DEVICE, "GH_MLS_GROUP_END_LEFT_DEVICE", "left-device" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static("GhMlsGroupEnd", values));
  }
  return type;
}

GType
gh_mls_read_state_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_MLS_READ_IDLE, "GH_MLS_READ_IDLE", "idle" },
      { GH_MLS_READ_SYNCING, "GH_MLS_READ_SYNCING", "syncing" },
      { GH_MLS_READ_LIVE, "GH_MLS_READ_LIVE", "live" },
      { GH_MLS_READ_DISCONNECTED, "GH_MLS_READ_DISCONNECTED", "disconnected" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static(
      g_intern_static_string("GhMlsReadState"), values));
  }
  return type;
}

/* ---- Held events (a later epoch) -------------------------------------------------------- */

/* Metadata is a scheduling hint only. Admission/authentication still belongs to
 * process_event(). Failed peeks are retried only after new secrets arrive. */
typedef struct {
  MarmotMessageOrder key;
  guint64 revision;
  gboolean inspected, known;
} EventOrder;

static void
inspect_event_order(GhMlsGroup *group, const gchar *json, EventOrder *order)
{
  if (order->known || (order->inspected && order->revision == group->order_revision))
    return;
  order->inspected = TRUE;
  order->revision = group->order_revision;
  order->known = marmot_inspect_message_order(group->service->marmot, &group->gid,
                                             json, &order->key) == MARMOT_OK;
}

static gint
compare_event_order(const EventOrder *x, const EventOrder *y)
{
  if (x->known != y->known)
    return x->known ? -1 : 1; /* this epoch's applications before its closing Commit */
  if (!x->known)
    return 0;
  if (x->key.epoch != y->key.epoch)
    return x->key.epoch < y->key.epoch ? -1 : 1;
  gint tag = memcmp(x->key.state_tag, y->key.state_tag, 32);
  if (tag) return tag;
  if (x->key.sender_leaf != y->key.sender_leaf)
    return x->key.sender_leaf < y->key.sender_leaf ? -1 : 1;
  return x->key.generation < y->key.generation ? -1 :
         x->key.generation > y->key.generation;
}

/* A kind 445 that could not be decrypted yet. */
typedef struct {
  gchar *id;
  gchar *json;
  gint64 created_at;   /* bounded to now + skew */
  EventOrder order;
  guint64 epoch;       /* the group's epoch when it was held: it ages by tip advances */
  gboolean shown;      /* makes decrypt-pending (not the join second's stored answer) */
  gint64 held_us;      /* when it was first held (monotonic) */
  /* A Commit citing a proposal not received yet (nostrc-2um6 review H1):
   * offered again whenever a proposal arrives, and dropped after
   * GH_MLS_SERVICE_PROPOSAL_WAIT_TRIES retries or
   * GH_MLS_SERVICE_PROPOSAL_WAIT_S. */
  gboolean awaits_proposal;
  guint proposal_tries;
} Held;

static void
held_free(gpointer data)
{
  Held *held = data;
  g_free(held->id);
  g_free(held->json);
  g_free(held);
}

/* A kind 445 of a relay's stored answer (or an older page), waiting for that
 * relay's EOSE (nostrc-cpwf). */
typedef struct {
  gchar *json;
  gchar *id;
  gchar *url;
  gint64 created_at;
  EventOrder order;
  Held *retry;         /* a held event temporarily joined to the same ordered pass */
  guint seq;           /* arrival order */
  gboolean stored;     /* of a stored answer or a page, not live (GhRelayUpdate.backfill) */
} Stored;

static void
stored_free(gpointer data)
{
  Stored *stored = data;
  g_free(stored->json);
  g_free(stored->id);
  g_free(stored->url);
  if (stored->retry) held_free(stored->retry);
  g_free(stored);
}

/* One member device (an MLS leaf) and what is known about who it is
 * (nostrc-6ukh). */
typedef struct {
  gchar *account;                 /* hex */
  gchar *signature_key;           /* hex */
  MarmotMemberIdentity leaf;
  GhMlsMemberIdentity state;
  gchar *added_by;                /* hex, or NULL */
} Device;

static void
device_free(gpointer data)
{
  Device *device = data;
  g_free(device->account);
  g_free(device->signature_key);
  g_free(device->added_by);
  g_free(device);
}

/* ---- Small helpers ------------------------------------------------------------------ */

static gboolean
lower_hex64(const gchar *value)
{
  if (!value || strlen(value) != 64)
    return FALSE;
  for (const gchar *p = value; *p; p++)
    if (!g_ascii_isdigit(*p) && (*p < 'a' || *p > 'f'))
      return FALSE;
  return TRUE;
}

static gchar *
to_hex(const guint8 *bytes, gsize length)
{
  gchar *out = g_malloc(length * 2 + 1);
  for (gsize i = 0; i < length; i++)
    g_snprintf(out + 2 * i, 3, "%02x", bytes[i]);
  out[length * 2] = '\0';
  return out;
}

/* A MarmotGroupId from hex (its data owned: marmot_group_id_free()). */
static gboolean
gid_from_hex(const gchar *hex, MarmotGroupId *out)
{
  gsize length = hex ? strlen(hex) : 0;
  if (length < 2 || length % 2 || length > 2 * GH_MESSAGE_MAX_MLS_GROUP_ID)
    return FALSE;
  g_autofree guint8 *bytes = g_malloc(length / 2);
  if (!nostr_hex2bin(bytes, hex, length / 2))
    return FALSE;
  *out = marmot_group_id_new(bytes, length / 2);
  return out->data != NULL;
}

static gint
compare_strings(gconstpointer a, gconstpointer b)
{
  return strcmp(*(const gchar *const *)a, *(const gchar *const *)b);
}

static GStrv
sorted_strv(GPtrArray *items)
{
  g_ptr_array_sort(items, compare_strings);
  g_ptr_array_add(items, NULL);
  return (GStrv)g_ptr_array_free(items, FALSE);
}

static gboolean
strv_equal(const gchar *const *a, const gchar *const *b)
{
  if (!a || !b)
    return a == b;
  return g_strv_equal(a, b);
}

/* A libmarmot failure: the storage error behind it when there is one (so
 * GH_STORE_ERROR_FULL stays FULL), else the MarmotError. */
static gboolean
marmot_fail(GhMlsService *self, MarmotError err, const gchar *what, GError **error)
{
  GError *store_error = gh_store_marmot_take_error(self->storage);
  if (store_error) {
    g_propagate_prefixed_error(error, store_error, "%s: ", what);
    return FALSE;
  }
  GhMlsServiceError code = 0;
  switch (err) {
  case MARMOT_ERR_OWN_COMMIT_PENDING:
  /* The group's events cannot be dated within libmarmot's bound right now
   * (2lrz): transient, like a change still being sent. */
  case MARMOT_ERR_EVENT_RATE: code = GH_MLS_SERVICE_ERROR_BUSY; break;
  case MARMOT_ERR_ADMIN_ONLY:
  case MARMOT_ERR_COMMIT_FROM_NON_ADMIN: code = GH_MLS_SERVICE_ERROR_NOT_ADMIN; break;
  /* An invitee whose leaf lacks what the group requires (nostrc-zbmb). */
  case MARMOT_ERR_KEY_PACKAGE_CAPABILITIES: code = GH_MLS_SERVICE_ERROR_INVITEE_UNSUPPORTED; break;
#if GH_MLS_SERVICE_ACCOUNT_PROOF
  case MARMOT_ERR_KEY_PACKAGE_IDENTITY:
    /* A leaf libmarmot refuses in a KeyPackage, a Commit or a Welcome's tree
     * (nostrc-7vyi). Requiring proofs: an unproven one (MDK 0.8, libmarmot
     * <= 0.9.0). Otherwise only a proof that does not verify is refused
     * (nostrc-6ukh). */
    if (!self->allow_unproven)
      g_set_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NEEDS_UPDATE,
                  "%s: someone uses an app that can't prove their account, and only groups "
                  "where every identity is verified are joined", what);
    else
      g_set_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_FORGED_IDENTITY,
                  "%s: someone's account proof does not verify", what);
    return FALSE;
#endif
  default: break;
  }
  if (code)
    g_set_error(error, GH_MLS_SERVICE_ERROR, code, "%s: %s", what, marmot_error_string(err));
  else
    g_set_error(error, GH_MLS_COMMIT_ERROR, err, "%s: %s", what, marmot_error_string(err));
  return FALSE;
}

static void
drop_stale_error(GhMlsService *self)
{
  GError *stale = gh_store_marmot_take_error(self->storage);
  g_clear_error(&stale);
}

static gboolean
running(GhMlsService *self)
{
  return !self->disposed && self->generation != 0 && self->online;
}

static gboolean identity_ready(GhMlsService *self);

static gint64
now_s(GhMlsService *self)
{
  return gh_clock_get_unix(self->clock);
}

/* The group's cursor scope: "mls/" + 32 hex of SHA-256(domain || group id). */
static gchar *
cursor_scope_for(const MarmotGroupId *gid)
{
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  static const guchar domain[] = "groundhog/mls-cursor/v1";
  g_checksum_update(sum, domain, sizeof domain);
  g_checksum_update(sum, gid->data, (gssize)gid->len);
  return g_strdup_printf("mls/%.32s", g_checksum_get_string(sum));
}

static gchar *
cursor_scope(GhMlsGroup *group)
{
  return cursor_scope_for(&group->gid);
}

/* The cursor scope that keeps when a pending invitation's Welcome was
 * made (review M3): "mls/w/" + 32 hex of SHA-256(domain || wrapper id). */
static gchar *
welcome_time_scope(const guint8 wrapper[32])
{
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  static const guchar domain[] = "groundhog/mls-welcome-time/v1";
  g_checksum_update(sum, domain, sizeof domain);
  g_checksum_update(sum, wrapper, 32);
  return g_strdup_printf("mls/w/%.32s", g_checksum_get_string(sum));
}

/* Where the group's leave-miss counter is kept (F3): "mls/m/" + 32 hex
 * of SHA-256(domain || group id).  Persisted across restarts so a leave
 * bounded at GH_MLS_SERVICE_LEAVE_REQUESTS misses stays bounded per
 * leave, not per session. */
static gchar *
leave_misses_scope(GhMlsGroup *group)
{
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  static const guchar domain[] = "groundhog/mls-leave-misses/v1";
  g_checksum_update(sum, domain, sizeof domain);
  g_checksum_update(sum, group->gid.data, (gssize)group->gid.len);
  return g_strdup_printf("mls/m/%.32s", g_checksum_get_string(sum));
}

/* Where the group's join floor is kept: "mls/j/" + 32 hex of
 * SHA-256(domain || group id). */
static gchar *
floor_scope_for(const MarmotGroupId *gid)
{
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  static const guchar domain[] = "groundhog/mls-join-floor/v1";
  g_checksum_update(sum, domain, sizeof domain);
  g_checksum_update(sum, gid->data, (gssize)gid->len);
  return g_strdup_printf("mls/j/%.32s", g_checksum_get_string(sum));
}

static gchar *
floor_scope(GhMlsGroup *group)
{
  return floor_scope_for(&group->gid);
}

/* The per-group Tor isolation label (charter §4.3 acct/mls/<hash(group)>). */
static gchar *
isolation_label(GhMlsGroup *group)
{
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  static const guchar domain[] = "groundhog/mls-isolation/v1";
  g_checksum_update(sum, domain, sizeof domain);
  g_checksum_update(sum, group->gid.data, (gssize)group->gid.len);
  return g_strdup_printf("mls-%.16s", g_checksum_get_string(sum));
}

/* ---- GhMlsGroup --------------------------------------------------------------------- */

static void
remember_conflict(GhMlsGroup *self, guint withdrawn, guint undone)
{
  self->conflict_withdrawn = withdrawn;
  self->conflict_undone = undone;
  self->conflict_pending = TRUE;
}

gboolean
gh_mls_group_take_conflict(GhMlsGroup *self, guint *withdrawn, guint *undone)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  if (!self->conflict_pending)
    return FALSE;
  *withdrawn = self->conflict_withdrawn;
  *undone = self->conflict_undone;
  self->conflict_pending = FALSE;
  return TRUE;
}

const gchar *
gh_mls_group_get_group_id(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return self->gid_hex;
}

const gchar *
gh_mls_group_get_room_id(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return self->room_id;
}

const gchar *
gh_mls_group_get_name(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return self->name;
}

const gchar *
gh_mls_group_get_description(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return self->description;
}

guint64
gh_mls_group_get_epoch(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), 0);
  return self->epoch;
}

gboolean
gh_mls_group_get_active(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->active;
}

gboolean
gh_mls_group_get_leaving(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->leaving;
}

gboolean
gh_mls_group_get_leave_via_admin(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->leaving && self->leave_via_admin;
}

gboolean
gh_mls_group_get_leave_failed(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->leave_failure != GH_MLS_LEAVE_FAILURE_NONE;
}

GhMlsLeaveFailure
gh_mls_group_get_leave_failure(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), GH_MLS_LEAVE_FAILURE_NONE);
  return self->leave_failure;
}

GhMlsGroupEnd
gh_mls_group_get_end(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), GH_MLS_GROUP_END_NONE);
  return self->end;
}

const gchar *
gh_mls_group_get_removed_by(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return self->removed_by;
}

GhMlsReadState
gh_mls_group_get_read_state(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), GH_MLS_READ_IDLE);
  return self->read;
}

gboolean
gh_mls_group_get_is_admin(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->is_admin;
}

gboolean
gh_mls_group_get_adopted(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->adopted;
}

gboolean
gh_mls_group_get_pending_commit(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->pending_commit;
}

guint
gh_mls_group_get_unsent_welcomes(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), 0);
  return self->unsent_welcomes;
}

gint64
gh_mls_group_get_cursor(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), 0);
  return self->cursor;
}

guint
gh_mls_group_get_unreadable(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), 0);
  return g_queue_get_length(&self->held) + self->held_processing;
}

gboolean
gh_mls_group_get_decrypt_pending(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->decrypt_pending;
}

gint64
gh_mls_group_get_join_time(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), 0);
  return self->floor;
}

gboolean
gh_mls_group_get_history_incomplete(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->history_incomplete;
}

GStrv
gh_mls_group_dup_members(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return g_strdupv(self->members);
}

/* How weak an identity is: the account shows its weakest device. */
static gint
identity_weakness(GhMlsMemberIdentity state)
{
  switch (state) {
  case GH_MLS_MEMBER_PROVEN: return 0;
  case GH_MLS_MEMBER_VERIFIED: return 1;
  case GH_MLS_MEMBER_CHECKING: return 2;
  case GH_MLS_MEMBER_UNVERIFIED:
  default: return 3;
  }
}

static Device *
weakest_device(GhMlsGroup *self, const gchar *member)
{
  Device *weakest = NULL;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->devices);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Device *device = value;
    if (g_strcmp0(device->account, member) == 0 &&
        (!weakest || identity_weakness(device->state) > identity_weakness(weakest->state)))
      weakest = device;
  }
  return weakest;
}

GhMlsMemberIdentity
gh_mls_group_get_member_identity(GhMlsGroup *self, const gchar *member, gchar **out_added_by)
{
  if (out_added_by)
    *out_added_by = NULL;
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), GH_MLS_MEMBER_PROVEN);
  Device *device = member ? weakest_device(self, member) : NULL;
  if (!device) {
    /* A listed member whose devices could not be read is not shown as
     * fine (W24 review N2); someone not in the group has nothing to show. */
    gboolean listed = member && self->members &&
                      g_strv_contains((const gchar *const *)self->members, member);
    return listed ? GH_MLS_MEMBER_UNVERIFIED : GH_MLS_MEMBER_PROVEN;
  }
  if (out_added_by)
    *out_added_by = g_strdup(device->added_by);
  return device->state;
}

gboolean
gh_mls_group_member_verified_by_welcome(GhMlsGroup *self, const gchar *member)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  Device *weakest = member ? weakest_device(self, member) : NULL;
  if (!weakest || weakest->state != GH_MLS_MEMBER_VERIFIED)
    return FALSE;

  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->devices);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Device *device = value;
    if (g_strcmp0(device->account, member) == 0 &&
        device->state == GH_MLS_MEMBER_VERIFIED && device->leaf.welcome_signer)
      return TRUE;
  }
  return FALSE;
}

guint
gh_mls_group_get_unverified_members(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), 0);
  return self->unverified;
}

gboolean
gh_mls_group_get_change_refused(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), FALSE);
  return self->refused_json != NULL;
}

GhMlsRefusal
gh_mls_group_get_refusal(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), GH_MLS_REFUSAL_NONE);
  return self->refused_json ? self->refusal : GH_MLS_REFUSAL_NONE;
}

GStrv
gh_mls_group_dup_admins(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return g_strdupv(self->admins);
}

GStrv
gh_mls_group_dup_relays(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return g_strdupv(self->relays);
}

GStrv
gh_mls_group_dup_read_relays(GhMlsGroup *self)
{
  g_return_val_if_fail(GH_IS_MLS_GROUP(self), NULL);
  return g_strdupv(self->read_relays);
}

static void upgrade_schedule(GhMlsGroup *group);

static void
group_set_read(GhMlsGroup *group, GhMlsReadState read)
{
  if (group->read == read)
    return;
  group->read = read;
  g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_READ_STATE]);
  if (read == GH_MLS_READ_LIVE)
    upgrade_schedule(group);   /* caught up (nostrc-8ndz review L1) */
}

static void
gh_mls_group_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhMlsGroup *self = GH_MLS_GROUP(object);
  switch (id) {
  case GROUP_PROP_GROUP_ID: g_value_set_string(value, self->gid_hex); break;
  case GROUP_PROP_ROOM_ID: g_value_set_string(value, self->room_id); break;
  case GROUP_PROP_NAME: g_value_set_string(value, self->name); break;
  case GROUP_PROP_DESCRIPTION: g_value_set_string(value, self->description); break;
  case GROUP_PROP_EPOCH: g_value_set_uint64(value, self->epoch); break;
  case GROUP_PROP_ACTIVE: g_value_set_boolean(value, self->active); break;
  case GROUP_PROP_END: g_value_set_enum(value, self->end); break;
  case GROUP_PROP_REMOVED_BY: g_value_set_string(value, self->removed_by); break;
  case GROUP_PROP_READ_STATE: g_value_set_enum(value, self->read); break;
  case GROUP_PROP_IS_ADMIN: g_value_set_boolean(value, self->is_admin); break;
  case GROUP_PROP_PENDING_COMMIT: g_value_set_boolean(value, self->pending_commit); break;
  case GROUP_PROP_UNSENT_WELCOMES: g_value_set_uint(value, self->unsent_welcomes); break;
  case GROUP_PROP_UNREADABLE: g_value_set_uint(value, gh_mls_group_get_unreadable(self)); break;
  case GROUP_PROP_DECRYPT_PENDING: g_value_set_boolean(value, self->decrypt_pending); break;
  case GROUP_PROP_UNVERIFIED_MEMBERS: g_value_set_uint(value, self->unverified); break;
  case GROUP_PROP_CHANGE_REFUSED: g_value_set_boolean(value, self->refused_json != NULL); break;
  case GROUP_PROP_HISTORY_INCOMPLETE: g_value_set_boolean(value, self->history_incomplete); break;
  case GROUP_PROP_LEAVING: g_value_set_boolean(value, self->leaving); break;
  case GROUP_PROP_LEAVE_FAILED:
    g_value_set_boolean(value, self->leave_failure != GH_MLS_LEAVE_FAILURE_NONE);
    break;
  default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

static void
gh_mls_group_finalize(GObject *object)
{
  GhMlsGroup *self = GH_MLS_GROUP(object);
  g_warn_if_fail(self->scopes->len == 0 && self->retain_source == 0 && self->round == NULL &&
                 self->leave_publish == NULL && self->departures_source == 0 &&
                 self->upgrade_source == 0 && g_queue_is_empty(&self->queued));
  marmot_group_id_free(&self->gid);
  g_free(self->leave_json);
  g_hash_table_unref(self->leavers);
  g_hash_table_unref(self->earlier_failures);
  g_free(self->gid_hex);
  g_free(self->room_id);
  g_free(self->name);
  g_free(self->description);
  g_free(self->removed_by);
  g_strfreev(self->members);
  g_strfreev(self->admins);
  g_strfreev(self->relays);
  g_strfreev(self->read_relays);
  g_ptr_array_unref(self->addresses);
  g_ptr_array_unref(self->scopes);
  g_hash_table_unref(self->url_scope);
  g_hash_table_unref(self->settled);
  g_hash_table_unref(self->held_ids);
  g_queue_clear_full(&self->held, held_free);
  g_hash_table_unref(self->junk_ids);
  g_queue_clear_full(&self->junk_order, g_free);
  if (self->pending_source)
    g_source_remove(self->pending_source);
  if (self->retained_source)
    g_source_remove(self->retained_source);
  g_queue_clear_full(&self->backfill, stored_free);
  g_hash_table_unref(self->backfill_ids);
  if (self->quiet_source)
    g_source_remove(self->quiet_source);
  g_hash_table_unref(self->backfilling);
  g_ptr_array_unref(self->waiters);
  g_hash_table_unref(self->devices);
  g_ptr_array_unref(self->own_evidence);
  g_free(self->last_committer);
  g_free(self->refused_json);
  g_hash_table_unref(self->refusal_witnesses);
  G_OBJECT_CLASS(gh_mls_group_parent_class)->finalize(object);
}

static void
gh_mls_group_class_init(GhMlsGroupClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->get_property = gh_mls_group_get_property;
  object_class->finalize = gh_mls_group_finalize;
  const GParamFlags ro = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY;
  group_props[GROUP_PROP_GROUP_ID] = g_param_spec_string("group-id", NULL, NULL, NULL, ro);
  group_props[GROUP_PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL, ro);
  group_props[GROUP_PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL, ro);
  group_props[GROUP_PROP_DESCRIPTION] = g_param_spec_string("description", NULL, NULL, NULL, ro);
  group_props[GROUP_PROP_EPOCH] = g_param_spec_uint64("epoch", NULL, NULL, 0, G_MAXUINT64, 0, ro);
  group_props[GROUP_PROP_ACTIVE] = g_param_spec_boolean("active", NULL, NULL, FALSE, ro);
  group_props[GROUP_PROP_END] = g_param_spec_enum("end", NULL, NULL, GH_TYPE_MLS_GROUP_END,
                                                  GH_MLS_GROUP_END_NONE, ro);
  group_props[GROUP_PROP_REMOVED_BY] = g_param_spec_string("removed-by", NULL, NULL, NULL, ro);
  group_props[GROUP_PROP_READ_STATE] = g_param_spec_enum("read-state", NULL, NULL,
                                                         GH_TYPE_MLS_READ_STATE,
                                                         GH_MLS_READ_IDLE, ro);
  group_props[GROUP_PROP_IS_ADMIN] = g_param_spec_boolean("is-admin", NULL, NULL, FALSE, ro);
  group_props[GROUP_PROP_PENDING_COMMIT] = g_param_spec_boolean("pending-commit", NULL, NULL,
                                                                FALSE, ro);
  group_props[GROUP_PROP_UNSENT_WELCOMES] = g_param_spec_uint("unsent-welcomes", NULL, NULL, 0,
                                                              G_MAXUINT, 0, ro);
  group_props[GROUP_PROP_UNREADABLE] = g_param_spec_uint("unreadable", NULL, NULL, 0, G_MAXUINT, 0,
                                                         ro);
  group_props[GROUP_PROP_DECRYPT_PENDING] =
    g_param_spec_boolean("decrypt-pending", NULL, NULL, FALSE, ro);
  group_props[GROUP_PROP_HISTORY_INCOMPLETE] =
    g_param_spec_boolean("history-incomplete", NULL, NULL, FALSE, ro);
  group_props[GROUP_PROP_LEAVING] = g_param_spec_boolean("leaving", NULL, NULL, FALSE, ro);
  group_props[GROUP_PROP_LEAVE_FAILED] = g_param_spec_boolean("leave-failed", NULL, NULL, FALSE,
                                                              ro);
  group_props[GROUP_PROP_UNVERIFIED_MEMBERS] =
    g_param_spec_uint("unverified-members", NULL, NULL, 0, G_MAXUINT, 0, ro);
  group_props[GROUP_PROP_CHANGE_REFUSED] =
    g_param_spec_boolean("change-refused", NULL, NULL, FALSE, ro);
  g_object_class_install_properties(object_class, N_GROUP_PROPS, group_props);
  group_signals[GROUP_SIGNAL_MEMBERS_CHANGED] =
    g_signal_new("members-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
                 NULL, NULL, G_TYPE_NONE, 0);
  group_signals[GROUP_SIGNAL_MEMBER_LEFT] =
    g_signal_new("member-left", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                 NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  group_signals[GROUP_SIGNAL_CONFLICT_RESOLVED] =
    g_signal_new_class_handler("conflict-resolved", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_FIRST,
                               G_CALLBACK(remember_conflict), NULL, NULL, NULL,
                               G_TYPE_NONE, 2, G_TYPE_UINT, G_TYPE_UINT);
}

static void
gh_mls_group_init(GhMlsGroup *self)
{
  self->settled = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->waiters = g_ptr_array_new_with_free_func(g_object_unref);
  g_queue_init(&self->held);
  g_queue_init(&self->backfill);
  self->backfill_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->backfilling = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  self->held_ids = g_hash_table_new(g_str_hash, g_str_equal);
  self->junk_ids = g_hash_table_new(g_str_hash, g_str_equal);
  g_queue_init(&self->junk_order);
  self->members = g_new0(gchar *, 1);
  self->admins = g_new0(gchar *, 1);
  self->relays = g_new0(gchar *, 1);
  self->read_relays = g_new0(gchar *, 1);
  self->addresses = g_ptr_array_new_with_free_func(address_free);
  self->scopes = g_ptr_array_new_with_free_func((GDestroyNotify)gh_relay_scope_unref);
  self->url_scope = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->leavers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->earlier_failures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  g_queue_init(&self->queued);
  self->refusal_witnesses = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, device_free);
  self->own_evidence = g_ptr_array_new_with_free_func(g_free);
  self->last_committer_leaf = G_MAXUINT32;
}

void
gh_mls_invite_free(GhMlsInvite *invite)
{
  if (!invite)
    return;
  g_free(invite->wrapper_id);
  g_free(invite->inviter);
  g_free(invite->group_name);
  g_strfreev(invite->relays);
  g_free(invite);
}

void
gh_mls_refused_invite_free(GhMlsRefusedInvite *invite)
{
  if (!invite)
    return;
  g_free(invite->wrapper_id);
  g_free(invite->inviter);
  g_free(invite);
}

/* ---- Groups: state from libmarmot ------------------------------------------------------ */

static void group_subscribe(GhMlsGroup *group);
static void update_history_incomplete(GhMlsGroup *group);
static void group_unsubscribe(GhMlsGroup *group);
static void welcomes_pump(GhMlsGroup *group);

/* decrypt-pending (nostrc-oya4): an active group holds an event that is
 * really waiting for a Commit. A held event's type is sealed under an epoch
 * the account has not reached, so no count of them is a count of messages;
 * this says only that something can't be read yet. Not shown: an event
 * dated in the join's own second that came in a stored answer -- where the
 * joiner's own Add Commit, sealed in an epoch it never had, always lands
 * (W20 re-review N4) -- nothing of an ended group, and nothing held longer
 * than GH_MLS_SERVICE_PENDING_SHOWN_S: anyone can post undecryptable junk
 * with the group's h, which a quiet group would otherwise show for good
 * (W22 review N4); it stays held and is retried. */
static gboolean pending_expired(gpointer data);

static void
sync_decrypt_pending(GhMlsGroup *group)
{
  gint64 now = g_get_monotonic_time(), limit = group->service->pending_shown_us;
  gint64 next = G_MAXINT64;   /* when the next shown Held ages out */
  gboolean pending = FALSE;
  /* Nothing is "waiting" behind a Commit refused for good (nostrc-prrl). */
  for (GList *l = group->held.head; group->active && !group->refused_json && l; l = l->next) {
    Held *held = l->data;
    if (!held->shown || now - held->held_us >= limit)
      continue;
    pending = TRUE;
    next = MIN(next, held->held_us + limit);
  }
  if (group->pending_source) {
    g_source_remove(group->pending_source);
    group->pending_source = 0;
  }
  if (pending)
    group->pending_source = g_timeout_add(MAX((next - now) / 1000, 1) + 1, pending_expired,
                                          group);
  if (pending == group->decrypt_pending)
    return;
  group->decrypt_pending = pending;
  g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_DECRYPT_PENDING]);
}

static gboolean
pending_expired(gpointer data)
{
  GhMlsGroup *group = data;
  group->pending_source = 0;
  sync_decrypt_pending(group);
  return G_SOURCE_REMOVE;
}

/* An ended group (left or removed) holds nothing: none of it can ever be
 * read, so none of it is "unreadable yet" (nostrc-xrya). */
static void
drop_held(GhMlsGroup *group)
{
  group->pinned = 0;
  if (!g_queue_is_empty(&group->held)) {
    g_hash_table_remove_all(group->held_ids);
    g_queue_clear_full(&group->held, held_free);
    g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_UNREADABLE]);
  }
  sync_decrypt_pending(group);
}

/* A group is read while active, and while a removal of the account may
 * still lose its epoch (W22 review B1): libmarmot then judges that epoch's
 * Commits, and a winner re-activates the group. Nothing else of it is read
 * or held. */
static gboolean
listening(GhMlsGroup *group)
{
  return group->active || ((group->end == GH_MLS_GROUP_END_REMOVED ||
                            group->end == GH_MLS_GROUP_END_LEFT) && !group->removal_final);
}

/* An event that aged out unread (retry_held()) is remembered: fetched again
 * (a later REQ's overlap, a restart), it is held again -- it may still be
 * convergence input whose parent comes later (W25 slice N re-review N1;
 * transports/nostr.md: deferred input is never recorded as seen) -- but
 * silently: it does not raise decrypt-pending again (nostrc-oya4). */
static void
remember_junk(GhMlsGroup *group, const gchar *id)
{
  if (g_hash_table_contains(group->junk_ids, id))
    return;
  if (g_queue_get_length(&group->junk_order) >= GH_MLS_SERVICE_MAX_HELD) {
    gchar *oldest = g_queue_pop_head(&group->junk_order);
    g_hash_table_remove(group->junk_ids, oldest);
    g_free(oldest);
  }
  gchar *copy = g_strdup(id);
  g_queue_push_tail(&group->junk_order, copy);
  g_hash_table_add(group->junk_ids, copy);
}

static gboolean
account_matches_model(GhMlsService *self)
{
  return g_strcmp0(gh_conversation_store_get_account(self->conversations), self->account) == 0;
}

/* Whether group is a DM in White Noise's shape: two members and no name
 * (MDK 0.11 groups.rs set_direct_member_ids_from_roster; W26 slice A). */
static gboolean
group_is_dm(GhMlsGroup *group)
{
  return !group->name && group->members && g_strv_length(group->members) == 2;
}

/* The group's room in the model and its stored name. */
static void
group_project_room(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  if (account_matches_model(self)) {
    GhConversation *conv =
      gh_conversation_store_ensure_group(self->conversations, group->room_id, group->name);
    if (conv) {
      gboolean dm = group_is_dm(group);
      gh_conversation_set_is_direct(conv, dm);
      if (group->members)
        gh_conversation_set_mls_peers(conv, (const gchar *const *)group->members);
      /* A Marmot DM from a known contact is auto-accepted (not a request).
       * A DM from a stranger stays as a request (charter §7.9). Groups
       * we created ourselves get has_own_message when we send the first
       * message, so they are never requests. */
      if (dm && gh_conversation_get_is_request(conv)) {
        /* Check whether any peer is already an accepted contact (a peer
         * of another accepted DM). Walk the conversation store inline
         * to avoid a link dependency on groundhog-mls-ui. */
        const gchar *const *dm_peers = gh_conversation_get_peers(conv);
        gboolean from_contact = FALSE;
        guint n = g_list_model_get_n_items(G_LIST_MODEL(self->conversations));
        for (guint k = 0; !from_contact && dm_peers && dm_peers[0] && k < n; k++) {
          g_autoptr(GhConversation) other = g_list_model_get_item(G_LIST_MODEL(self->conversations), k);
          if (other == conv)
            continue;
          GhConversationBackend b = gh_conversation_get_backend(other);
          gboolean is_dm_source = b == GH_CONVERSATION_BACKEND_NIP17 ||
                                  (b == GH_CONVERSATION_BACKEND_MLS &&
                                   gh_conversation_get_is_direct(other));
          if (!is_dm_source || gh_conversation_get_is_request(other))
            continue;
          const gchar *const *other_peers = gh_conversation_get_peers(other);
          for (guint j = 0; other_peers && other_peers[j]; j++)
            if (g_ascii_strcasecmp(other_peers[j], dm_peers[0]) == 0)
              from_contact = TRUE;
        }
        if (from_contact)
          gh_conversation_accept(conv);
      }
    }
  }
}
static void
group_list_room(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  g_autoptr(GError) error = NULL;
  if (!gh_store_mls_save_room(self->store, group->gid_hex, group->name ? group->name : "", NULL,
                              &error))
    g_message("Groundhog could not store an encrypted group's room: %s", error->message);
  group_project_room(group);
}

/* ---- Member identities (nostrc-6ukh, W24 review H1/M1) ------------------------------------ */

static GStrv discovery_relays(GhMlsService *self);
static void verify_group(GhMlsGroup *group);

#define MAX_KNOWN_KEY_PACKAGES 256

static void
device_save_to(GhStore *store, const gchar *group_id, Device *device, GhStoreMlsMemberCheck check)
{
  GhStoreMlsMember record = {
    .check = check,
    .checked_at = check == GH_STORE_MLS_MEMBER_UNCHECKED ? 0 : MAX(gh_clock_get_unix(gh_store_get_clock(store)), 0),
    .added_by = device->added_by,
  };
  g_autoptr(GError) error = NULL;
  if (!gh_store_mls_member_save(store, group_id, device->account,
                                device->signature_key, &record, &error))
    g_message("Groundhog could not store what it knows about a group member: %s",
              error->message);
}

static void
device_save(GhMlsGroup *group, Device *device, GhStoreMlsMemberCheck check)
{
  device_save_to(group->service->store, group->gid_hex, device, check);
}

/* "unverified-members": accounts whose weakest device is not confirmed. */
static void
sync_unverified(GhMlsGroup *group)
{
  g_autoptr(GHashTable) weak = g_hash_table_new(g_str_hash, g_str_equal);
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, group->devices);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Device *device = value;
    if (device->state == GH_MLS_MEMBER_CHECKING || device->state == GH_MLS_MEMBER_UNVERIFIED)
      g_hash_table_add(weak, device->account);
  }
  guint n = g_hash_table_size(weak);
  if (n == group->unverified)
    return;
  group->unverified = n;
  g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_UNVERIFIED_MEMBERS]);
}

/* The device of `account` in leaf `leaf` before the Commit just applied. */
static Device *
device_at(GHashTable *devices, const gchar *account, guint32 leaf)
{
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, devices);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Device *device = value;
    if (device->leaf.leaf_index == leaf && g_strcmp0(device->account, account) == 0)
      return device;
  }
  return NULL;
}

/* A device new to us: PROVEN by libmarmot; else what the store says; else,
 * when `renewed_from` is the key this leaf had before its own Commit (its
 * UpdatePath, signed in by that key: libmarmot's committer_leaf), what was
 * known of that key (W24 review M1); else UNVERIFIED. A device that
 * appears after the group was first read, and is no renewal, was added by
 * the Commit just applied (group->last_committer). */
static Device *
device_new(GhStore *store, const gchar *group_id, const MarmotMemberIdentity *leaf,
           const gchar *account, const gchar *signature_key, const Device *renewed_from,
           const gchar *last_committer)
{
  Device *device = g_new0(Device, 1);
  device->account = g_strdup(account);
  device->signature_key = g_strdup(signature_key);
  device->leaf = *leaf;
  if (leaf->status == MARMOT_MEMBER_IDENTITY_PROVEN) {
    device->state = GH_MLS_MEMBER_PROVEN;
    return device;
  }
  GhStoreMlsMember record;
  gboolean found = FALSE;
  g_autoptr(GError) error = NULL;
  if (!gh_store_mls_member_load(store, group_id, account, signature_key, &record,
                                &found, &error))
    g_message("Groundhog could not read what it knows about a group member: %s",
              error->message);
  device->added_by = g_steal_pointer(&record.added_by);
  gboolean save = FALSE;
  GhStoreMlsMemberCheck check = found ? record.check : GH_STORE_MLS_MEMBER_UNCHECKED;
  if (leaf->status == MARMOT_MEMBER_IDENTITY_UNPROVEN && found &&
      record.check == GH_STORE_MLS_MEMBER_VERIFIED) {
    device->state = GH_MLS_MEMBER_VERIFIED;
  } else if (leaf->status == MARMOT_MEMBER_IDENTITY_UNPROVEN && leaf->welcome_signer) {
    /* Its account sent us the Welcome this device signed (the NIP-59
     * seal): the account vouched for it, as for a KeyPackage it published
     * -- typically an MDK group's creator who invited us (owkh). */
    device->state = GH_MLS_MEMBER_VERIFIED;
    check = GH_STORE_MLS_MEMBER_VERIFIED;
    save = TRUE;
  } else if (leaf->status == MARMOT_MEMBER_IDENTITY_UNPROVEN && renewed_from &&
             (renewed_from->state == GH_MLS_MEMBER_VERIFIED ||
              renewed_from->state == GH_MLS_MEMBER_PROVEN)) {
    device->state = GH_MLS_MEMBER_VERIFIED;   /* the verified key signed this one in */
    check = GH_STORE_MLS_MEMBER_VERIFIED;
    save = TRUE;
  } else {
    device->state = renewed_from && renewed_from->state == GH_MLS_MEMBER_CHECKING
                      ? GH_MLS_MEMBER_CHECKING : GH_MLS_MEMBER_UNVERIFIED;
  }
  if (!device->added_by && renewed_from && renewed_from->added_by) {
    device->added_by = g_strdup(renewed_from->added_by);   /* still whoever added it */
    save = TRUE;
  } else if (!device->added_by && !renewed_from && lower_hex64(last_committer)) {
    device->added_by = g_strdup(last_committer);
    save = TRUE;
  }
  if (save)
    device_save_to(store, group_id, device, check);
  gh_store_mls_member_clear(&record);
  return device;
}

/* Reads the group's devices from libmarmot; TRUE when what it shows changed.
 * Devices that left are forgotten in the store (W24 review N3). */
static gboolean
fold_device_roster(GhStore *store, const gchar *group_id, GHashTable **devices,
                   gboolean loaded, const gchar *committer, guint32 committer_leaf,
                   const MarmotMemberIdentity *leaves, size_t n)
{
  gboolean changed = FALSE;
  GHashTable *next = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, device_free);
  for (size_t i = 0; i < n; i++) {
    g_autofree gchar *account = to_hex(leaves[i].account_pubkey, 32);
    g_autofree gchar *signature_key = to_hex(leaves[i].signature_key, 32);
    gchar *key = g_strconcat(account, ":", signature_key, NULL);
    gpointer old_key = NULL, value = NULL;
    Device *device = NULL;
    if (g_hash_table_steal_extended(*devices, key, &old_key, &value)) {
      g_free(old_key);
      device = value;
      device->leaf = leaves[i];
      /* The same device proved itself (a self-update with the proof). */
      if (leaves[i].status == MARMOT_MEMBER_IDENTITY_PROVEN &&
          device->state != GH_MLS_MEMBER_PROVEN) {
        device->state = GH_MLS_MEMBER_PROVEN;
        changed = TRUE;
      }
    } else {
      /* Only the committer's own leaf is renewed in place; any other new
       * key is a device someone added (libmarmot, W24 review B1). */
      const Device *renewed_from =
        leaves[i].leaf_index == committer_leaf &&
            g_strcmp0(account, committer) == 0
          ? device_at(*devices, account, leaves[i].leaf_index) : NULL;
      device = device_new(store, group_id, &leaves[i], account, signature_key,
                          renewed_from, loaded ? committer : NULL);
      changed = TRUE;
    }
    g_hash_table_replace(next, key, device);
  }
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, *devices);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Device *gone = value;
    changed = TRUE;
    if (gone->state != GH_MLS_MEMBER_PROVEN)
      gh_store_mls_member_delete(store, group_id, gone->account,
                                 gone->signature_key, NULL);
  }
  g_hash_table_unref(*devices);
  *devices = next;
  return changed;
}

static gboolean
refresh_devices_from(GhMlsGroup *group, const MarmotMemberIdentity *leaves, size_t n)
{
  gboolean changed = fold_device_roster(group->service->store, group->gid_hex, &group->devices,
    group->devices_loaded, group->last_committer, group->last_committer_leaf, leaves, n);
  group->devices_loaded = TRUE;
  g_clear_pointer(&group->last_committer, g_free);
  group->last_committer_leaf = G_MAXUINT32;
  sync_unverified(group);
  return changed;
}

static gboolean
refresh_devices(GhMlsGroup *group)
{
  MarmotMemberIdentity *leaves = NULL;
  size_t n = 0;
  if (marmot_get_group_member_identities(group->service->marmot, &group->gid, &leaves, &n) != MARMOT_OK)
    return FALSE;
  gboolean changed = refresh_devices_from(group, leaves, n);
  free(leaves);
  return changed;
}

/* Whether one of `candidates` (KeyPackage event JSON) is the device's. */
static gboolean
device_matches(const Device *device, GPtrArray *candidates)
{
  for (guint i = 0; candidates && i < candidates->len; i++) {
    bool matches = false;
    if (marmot_key_package_event_matches_member(g_ptr_array_index(candidates, i),
                                                &device->leaf, &matches) == MARMOT_OK &&
        matches)
      return TRUE;
  }
  return FALSE;
}

/* A KeyPackage event fetched anyway (an invitation, a Verify): evidence
 * kept in memory for the run, bounded. */
static void
remember_key_package(GhMlsService *self, const gchar *json)
{
  if (!json)
    return;
  for (guint i = 0; i < self->known_key_packages->len; i++)
    if (g_str_equal(g_ptr_array_index(self->known_key_packages, i), json))
      return;
  if (self->known_key_packages->len >= MAX_KNOWN_KEY_PACKAGES)
    g_ptr_array_remove_index(self->known_key_packages, 0);
  g_ptr_array_add(self->known_key_packages, g_strdup(json));
}

/* Confirms the group's unconfirmed devices from evidence already in hand:
 * the KeyPackages the account added them with, and those it fetched anyway.
 * No network traffic (W24 review H1). */
static void
verify_group(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  if (!group->active)
    return;
  gboolean changed = FALSE;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, group->devices);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Device *device = value;
    if (device->state != GH_MLS_MEMBER_UNVERIFIED)
      continue;
    if (device_matches(device, group->own_evidence) ||
        device_matches(device, self->known_key_packages)) {
      device->state = GH_MLS_MEMBER_VERIFIED;
      device_save(group, device, GH_STORE_MLS_MEMBER_VERIFIED);
      changed = TRUE;
    }
  }
  if (changed) {
    sync_unverified(group);
    g_signal_emit(group, group_signals[GROUP_SIGNAL_MEMBERS_CHANGED], 0);
  }
}

/* The KeyPackages the account adds people with: the strongest evidence of
 * who those devices are (it saw the signed event itself). */
static void
remember_own_evidence(GhMlsGroup *group, GPtrArray *key_packages)
{
  for (guint i = 0; key_packages && i < key_packages->len; i++) {
    if (group->own_evidence->len >= MAX_OWN_EVIDENCE)
      g_ptr_array_remove_index(group->own_evidence, 0);
    g_ptr_array_add(group->own_evidence, g_strdup(g_ptr_array_index(key_packages, i)));
  }
}

static gint64
event_created_at(const gchar *json)
{
  gint64 at = 0;
  NostrEvent *event = json ? nostr_event_new() : NULL;
  if (event && nostr_event_deserialize_compact(event, json, NULL) == 1)
    at = nostr_event_get_created_at(event);
  if (event)
    nostr_event_free(event);
  return at;
}

/* An admin's Commit libmarmot refused for good (nostrc-prrl): the group
 * can't follow it, and nothing is "waiting". Kept in the store with why
 * (`refusal`; for a proof, whether proofs are required decides) until a
 * Commit moves the group on, and the read cursor stays behind it (W24
 * review L2). event_json NULL clears it. */
static GhMlsRefusal
refusal_reason(gboolean allow_unproven, GhMlsRefusal refusal)
{
  return refusal == GH_MLS_REFUSAL_UNFOLLOWABLE ? GH_MLS_REFUSAL_UNFOLLOWABLE
           : allow_unproven ? GH_MLS_REFUSAL_BROKEN_PROOF : GH_MLS_REFUSAL_UNPROVEN;
}

static guint
refusal_cause(GhMlsRefusal refusal)
{
  return refusal == GH_MLS_REFUSAL_UNFOLLOWABLE ? 2 : refusal == GH_MLS_REFUSAL_UNPROVEN ? 1 : 0;
}

static void
project_refused(GhMlsGroup *group, const gchar *event_json, GhMlsRefusal refusal)
{
  gboolean same = event_json && g_strcmp0(group->refused_json, event_json) == 0;
  if (!same) {
    g_hash_table_remove_all(group->refusal_witnesses);
    g_free(group->refused_json);
    group->refused_json = g_strdup(event_json);
    group->refused_at = event_created_at(event_json);
    group->refusal = event_json ? refusal : GH_MLS_REFUSAL_NONE;
    g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_CHANGE_REFUSED]);
  }
  sync_decrypt_pending(group);
}

static void
set_refused(GhMlsGroup *group, const gchar *event_json, GhMlsRefusal refusal)
{
  GhMlsService *self = group->service;
  refusal = refusal_reason(self->allow_unproven, refusal);
  if (g_strcmp0(group->refused_json, event_json) != 0) {
    g_autoptr(GError) error = NULL;
    if (!gh_store_mls_refused_save(self->store, group->gid_hex, event_json,
                                   refusal_cause(refusal), &error))
      g_message("Groundhog could not store a group's refused change: %s", error->message);
  }
  project_refused(group, event_json, refusal);
}

/* Whether every member but us has been read at the group's epoch after its
 * refused Commit (W24b slice H re-review R4): they all refused it. */
static gboolean
refused_by_everyone(GhMlsGroup *group)
{
  if (!group->members || g_hash_table_size(group->refusal_witnesses) == 0)
    return FALSE;
  for (guint i = 0; group->members[i]; i++)
    if (g_strcmp0(group->members[i], group->service->account) != 0 &&
        !g_hash_table_contains(group->refusal_witnesses, group->members[i]))
      return FALSE;
  return TRUE;
}

/* The refused change of a stored group, at start (W24 review L2). */
static void
load_refused(GhMlsGroup *group)
{
  g_autofree gchar *json = NULL;
  guint cause = 0;
  if (!gh_store_mls_refused_load(group->service->store, group->gid_hex, &json, &cause, NULL) ||
      !json)
    return;
  group->refused_json = g_steal_pointer(&json);
  group->refused_at = event_created_at(group->refused_json);
  group->refusal = cause == 2   ? GH_MLS_REFUSAL_UNFOLLOWABLE
                   : cause == 1 ? GH_MLS_REFUSAL_UNPROVEN
                                : GH_MLS_REFUSAL_BROKEN_PROOF;
}

/* A group ended for good keeps no record of its members (W24 review N3). */
static void
forget_group_records(GhMlsGroup *group)
{
  if (group->records_forgotten)
    return;
  g_autoptr(GError) error = NULL;
  if (gh_store_mls_member_forget_group(group->service->store, group->gid_hex, &error))
    group->records_forgotten = TRUE;
  else
    g_message("Groundhog could not forget an ended group's records: %s", error->message);
  if (group->refused_json) {
    g_clear_pointer(&group->refused_json, g_free);
    group->refusal = GH_MLS_REFUSAL_NONE;
    g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_CHANGE_REFUSED]);
  }
}

/* ---- Routing addresses (nostrc-ms4d) ----------------------------------------------------- */

/* "1", then one line per address: "<id> <epoch> <retired_at> <since> <url>...". */
static gchar *
addresses_serialize(GPtrArray *addresses)
{
  GString *out = g_string_new("1");
  for (guint i = 0; i < addresses->len; i++) {
    Address *a = g_ptr_array_index(addresses, i);
    g_string_append_printf(out, "\n%s %" G_GUINT64_FORMAT " %" G_GINT64_FORMAT " %" G_GINT64_FORMAT,
                           a->id, a->epoch, a->retired_at, a->since);
    for (guint k = 0; a->relays[k]; k++)
      g_string_append_printf(out, " %s", a->relays[k]);
  }
  return g_string_free(out, FALSE);
}

/* What addresses_serialize() wrote; anything malformed is skipped. */
static void
addresses_parse(GPtrArray *into, const gchar *record)
{
  g_auto(GStrv) lines = record ? g_strsplit(record, "\n", -1) : NULL;
  if (!lines || g_strcmp0(lines[0], "1") != 0)
    return;
  for (guint i = 1; lines[i] && into->len < MAX_GROUP_ADDRESSES; i++) {
    g_auto(GStrv) parts = g_strsplit(lines[i], " ", -1);
    guint n = g_strv_length(parts);
    if (n < 5 || n > 4 + MAX_GROUP_RELAYS || !lower_hex64(parts[0]))
      continue;
    gchar *end = NULL;
    guint64 epoch = g_ascii_strtoull(parts[1], &end, 10);
    if (*end)
      continue;
    gint64 retired_at = g_ascii_strtoll(parts[2], &end, 10);
    if (*end || retired_at <= 0)
      continue;
    gint64 since = g_ascii_strtoll(parts[3], &end, 10);
    if (*end || since < 0)
      continue;
    GPtrArray *urls = g_ptr_array_new();
    for (guint k = 4; k < n; k++)
      if (gh_relay_url_validate(parts[k], NULL) &&
          !g_ptr_array_find_with_equal_func(urls, parts[k], g_str_equal, NULL))
        g_ptr_array_add(urls, g_strdup(parts[k]));
    if (urls->len == 0) {
      g_ptr_array_unref(urls);
      continue;
    }
    Address *a = g_new0(Address, 1);
    g_strlcpy(a->id, parts[0], sizeof a->id);
    a->relays = sorted_strv(urls);
    a->epoch = epoch;
    a->retired_at = retired_at;
    a->since = since;
    g_ptr_array_add(into, a);
  }
}

static void
routing_save(GhMlsGroup *group)
{
  g_autofree gchar *record = group->addresses->len ? addresses_serialize(group->addresses) : NULL;
  g_autoptr(GError) error = NULL;
  if (!gh_store_mls_routing_save(group->service->store, group->gid_hex, record, &error))
    g_message("Groundhog could not keep an encrypted group's earlier addresses: %s",
              error->message);
}

static void
routing_load(GhMlsGroup *group)
{
  g_autofree gchar *record = NULL;
  g_autoptr(GError) error = NULL;
  if (!gh_store_mls_routing_load(group->service->store, group->gid_hex, &record, &error)) {
    g_message("Groundhog could not read an encrypted group's earlier addresses: %s",
              error->message);
    return;
  }
  g_ptr_array_set_size(group->addresses, 0);
  addresses_parse(group->addresses, record);
}

/* A Commit just changed the group's routing (MarmotMessageResult.commit.
 * routing_changed): what it left -- the address, or the relays the group no
 * longer lists at the same address -- is read a while longer. Called in the
 * Commit's store transaction, before the refresh moves group->relays on,
 * so the record lands with the Commit (a crash keeps both or neither). */
static gboolean
routing_retire_into(Marmot *engine, const MarmotGroupId *gid,
                    GStrv relays, GPtrArray *addresses, guint64 epoch,
                    gint64 cursor, gint64 floor, gint64 now, const MarmotMessageResult *result)
{
  uint8_t current[32];
  char **signed_urls = NULL;
  size_t n_signed = 0;
  if (marmot_get_group_routing(engine, gid, current, &signed_urls, &n_signed, NULL,
                               NULL) != MARMOT_OK) {
    g_message("Groundhog could not read an encrypted group's new routing; its earlier address "
              "is not read any more");
    return FALSE;
  }
  g_autofree gchar *left_id = to_hex(result->commit.previous_nostr_group_id, 32);
  g_autofree gchar *now_id = to_hex(current, 32);
  gboolean same = g_str_equal(left_id, now_id);
  GPtrArray *left = g_ptr_array_new();
  for (guint i = 0; relays[i]; i++) {
    gboolean kept = FALSE;
    for (size_t k = 0; same && k < n_signed && !kept; k++)
      kept = g_strcmp0(signed_urls[k], relays[i]) == 0;
    if (!kept)
      g_ptr_array_add(left, g_strdup(relays[i]));
  }
  for (size_t k = 0; k < n_signed; k++)
    free(signed_urls[k]);
  free(signed_urls);
  if (left->len == 0) {
    g_ptr_array_unref(left);
    return FALSE;
  }
  Address *a = NULL;
  for (guint i = 0; i < addresses->len && !a; i++) {
    Address *b = g_ptr_array_index(addresses, i);
    if (g_str_equal(b->id, left_id))
      a = b;
  }
  if (a) {
    for (guint k = 0; a->relays[k]; k++)
      if (left->len < MAX_GROUP_RELAYS &&
          !g_ptr_array_find_with_equal_func(left, a->relays[k], g_str_equal, NULL))
        g_ptr_array_add(left, g_strdup(a->relays[k]));
    g_strfreev(a->relays);
  } else {
    if (addresses->len >= MAX_GROUP_ADDRESSES)
      g_ptr_array_remove_index(addresses, 0);   /* the oldest */
    a = g_new0(Address, 1);
    g_strlcpy(a->id, left_id, sizeof a->id);
    g_ptr_array_add(addresses, a);
    /* Late events there may be dated before the cursor: from it, less the
     * overlap, as a re-subscription reads. */
    gint64 since = cursor > 0 ? cursor - GH_MLS_SERVICE_CURSOR_OVERLAP : 0;
    a->since = floor > 0 ? MAX(since, floor) : MAX(since, 0);
  }
  a->relays = sorted_strv(left);
  MarmotGroup *updated = result->commit.updated_group;
  a->epoch = updated ? updated->epoch : epoch + 1;
  a->retired_at = now;
  return TRUE;
}

static void
routing_retire(GhMlsGroup *group, const MarmotMessageResult *result)
{
  GhMlsService *self = group->service;
  if (routing_retire_into(self->marmot, &group->gid, group->relays, group->addresses,
                          group->epoch, group->cursor, group->floor, now_s(self), result))
    routing_save(group);
}

static gboolean
strv_has(const gchar *const *strv, const gchar *s)
{
  return strv && g_strv_contains(strv, s);
}

/* Drops the addresses no longer read: the group is past their epochs'
 * reach, they aged out, libmarmot no longer routes them, or (a rotation
 * back) they are the current routing again. Returns whether any changed. */
static gboolean
routing_prune_addresses(GPtrArray *addresses, const gchar *current_id, GStrv relays,
                        guint64 epoch, gint64 now, const uint8_t (*previous)[32], size_t n_previous)
{
  gboolean changed = FALSE;
  for (guint i = addresses->len; i-- > 0;) {
    Address *a = g_ptr_array_index(addresses, i);
    gboolean current = g_str_equal(a->id, current_id);
    gboolean drop = epoch > a->epoch ||
                    now - a->retired_at >= GH_MLS_SERVICE_ROUTING_RETAIN_S;
    if (!drop && !current) {
      gboolean routed = FALSE;
      for (size_t k = 0; k < n_previous && !routed; k++) {
        g_autofree gchar *hex = to_hex(previous[k], 32);
        routed = g_str_equal(hex, a->id);
      }
      drop = !routed;
    }
    if (!drop && current) {
      GPtrArray *rest = g_ptr_array_new_with_free_func(g_free);
      for (guint k = 0; a->relays[k]; k++)
        if (!strv_has((const gchar *const *)relays, a->relays[k]))
          g_ptr_array_add(rest, g_strdup(a->relays[k]));
      if (rest->len == 0) {
        drop = TRUE;
      } else if (rest->len != g_strv_length(a->relays)) {
        g_ptr_array_set_free_func(rest, NULL);
        g_strfreev(a->relays);
        a->relays = sorted_strv(g_steal_pointer(&rest));
        changed = TRUE;
      }
      if (rest)
        g_ptr_array_unref(rest);
    }
    if (drop) {
      g_ptr_array_remove_index(addresses, i);
      changed = TRUE;
    }
  }
  return changed;
}

static gboolean
routing_prune(GhMlsGroup *group, const uint8_t (*previous)[32], size_t n_previous)
{
  gboolean changed = routing_prune_addresses(group->addresses, group->nostr_hex, group->relays,
    group->epoch, now_s(group->service), previous, n_previous);
  if (changed)
    routing_save(group);
  return changed;
}

/* Every relay read: the current ones and the addresses'. */
static GStrv
read_relays_of(GhMlsGroup *group)
{
  GPtrArray *urls = g_ptr_array_new();
  for (guint i = 0; group->relays[i]; i++)
    g_ptr_array_add(urls, g_strdup(group->relays[i]));
  for (guint i = 0; i < group->addresses->len; i++) {
    Address *a = g_ptr_array_index(group->addresses, i);
    for (guint k = 0; a->relays[k]; k++)
      if (!g_ptr_array_find_with_equal_func(urls, a->relays[k], g_str_equal, NULL))
        g_ptr_array_add(urls, g_strdup(a->relays[k]));
  }
  return sorted_strv(urls);
}

static gboolean settle_ended_sends(GhStore *, const gchar *, GPtrArray **, GError **);
static void project_ended_sends(GhMlsGroup *, GPtrArray *);
static void outgoing_end(GhMlsGroup *group);

typedef struct {
  MarmotGroup *group;
  GStrv members, relays;
  GHashTable *devices;
  GPtrArray *addresses, *ended_sends;
  gchar *removed_by;
  GhMlsGroupEnd end;
  gboolean removal_final, leaving, leave_via_admin, pending;
  gboolean devices_changed, departures, upgrade;
  guint unsent;
} EpochSnapshot;

static void
epoch_snapshot_clear(EpochSnapshot *snapshot)
{
  marmot_group_free(snapshot->group);
  g_strfreev(snapshot->members);
  g_strfreev(snapshot->relays);
  g_clear_pointer(&snapshot->devices, g_hash_table_unref);
  g_clear_pointer(&snapshot->addresses, g_ptr_array_unref);
  g_clear_pointer(&snapshot->ended_sends, g_ptr_array_unref);
  g_free(snapshot->removed_by);
}

static const gchar *
display_group_name(const gchar *name)
{
  const gchar *trimmed = name;
  while (trimmed && g_ascii_isspace(*trimmed))
    trimmed++;
  return trimmed && *trimmed ? name : NULL;
}

#define ORIGIN_CREATED 1

static gchar *origin_scope(GhMlsGroup *group);
static gboolean device_matches(const Device *device, GPtrArray *candidates);

/* The caller's receive transaction owns both this read and the room title
 * write. Nothing in this snapshot refers to the worker connection. */
static gboolean
load_epoch_snapshot(GhStore *store, Marmot *engine, MarmotStorage *storage,
                    const MarmotGroupId *gid, const gchar *id, const gchar *origin_key,
                    gboolean devices_loaded, gboolean was_active,
                    const gchar *committer, guint32 committer_leaf, GPtrArray *evidence, EpochSnapshot *snapshot, GError **error)
{
  MarmotError rc = marmot_get_group(engine, gid, &snapshot->group);
  if (rc != MARMOT_OK || !snapshot->group)
    goto failure;
  MarmotGroup *info = snapshot->group;
  gboolean active = info->state == MARMOT_GROUP_STATE_ACTIVE;

  uint8_t (*keys)[32] = NULL;
  size_t count = 0;
  rc = marmot_get_group_members(engine, gid, &keys, &count);
  if (rc == MARMOT_OK) {
    GPtrArray *members = g_ptr_array_new();
    for (size_t i = 0; i < count; i++)
      g_ptr_array_add(members, to_hex(keys[i], 32));
    snapshot->members = sorted_strv(members);
  }
  free(keys);

  MarmotMemberIdentity *leaves = NULL;
  count = 0;
  if (marmot_get_group_member_identities(engine, gid, &leaves, &count) == MARMOT_OK) {
    snapshot->devices_changed = fold_device_roster(store, id, &snapshot->devices, devices_loaded,
                                                   committer, committer_leaf, leaves, count);
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, snapshot->devices);
    while (active && g_hash_table_iter_next(&iter, NULL, &value)) {
      Device *device = value;
      if (device->state == GH_MLS_MEMBER_UNVERIFIED && device_matches(device, evidence)) {
        device->state = GH_MLS_MEMBER_VERIFIED;
        device_save_to(store, id, device, GH_STORE_MLS_MEMBER_VERIFIED);
        snapshot->devices_changed = TRUE;
      }
    }
  }
  free(leaves);

  if (!active) {
    bool removed = false, final = false, left = false;
    uint8_t by[32];
    rc = marmot_get_group_removal(engine, gid, &removed, by, NULL, &final);
    if (rc == MARMOT_OK && removed)
      rc = marmot_get_group_left(engine, gid, &left);
    if (rc != MARMOT_OK)
      snapshot->end = GH_MLS_GROUP_END_UNKNOWN;
    else if (!removed)
      snapshot->end = GH_MLS_GROUP_END_LEFT_DEVICE;
    else {
      snapshot->end = left ? GH_MLS_GROUP_END_LEFT : GH_MLS_GROUP_END_REMOVED;
      snapshot->removal_final = final;
      if (!left)
        snapshot->removed_by = to_hex(by, 32);
    }
    if ((!removed || final) && !gh_store_mls_member_forget_group(store, id, error))
      return FALSE;
    if (was_active && !settle_ended_sends(store, id, &snapshot->ended_sends, error))
      return FALSE;
  }
  bool leaving = false;
  snapshot->leaving = active && marmot_is_leaving(engine, gid, &leaving) == MARMOT_OK && leaving;
  MarmotLeaveKind leave_kind = MARMOT_LEAVE_SELF_REMOVE;
  snapshot->leave_via_admin = snapshot->leaving &&
    marmot_can_self_remove(engine, gid, &leave_kind) == MARMOT_OK &&
    leave_kind == MARMOT_LEAVE_REMOVE_REQUEST;

  {
    g_autofree gchar *earlier = NULL;
    if (!gh_store_mls_routing_load(store, id, &earlier, error))
      return FALSE;
    snapshot->addresses = g_ptr_array_new_with_free_func(address_free);
    addresses_parse(snapshot->addresses, earlier);
    g_autoptr(GPtrArray) urls = g_ptr_array_new_with_free_func(g_free);
    uint8_t current[32], (*previous)[32] = NULL;
    size_t n_previous = 0, n_urls = 0;
    char **signed_urls = NULL;
    rc = marmot_get_group_routing(engine, gid, current, &signed_urls, &n_urls, &previous, &n_previous);
    g_autofree gpointer previous_owned = previous;
    if (rc == MARMOT_OK) {
      for (size_t i = 0; i < n_urls; i++) {
        if (signed_urls[i] && !g_ptr_array_find_with_equal_func(urls, signed_urls[i], g_str_equal, NULL))
          g_ptr_array_add(urls, g_strdup(signed_urls[i]));
        free(signed_urls[i]);
      }
      free(signed_urls);
    } else if (rc == MARMOT_ERR_UNSUPPORTED || rc == MARMOT_ERR_GROUP_NOT_FOUND) {
      MarmotGroupRelay *rows = NULL;
      size_t n_rows = 0;
      rc = marmot_get_group_relay_urls(engine, gid, &rows, &n_rows);
      if (rc != MARMOT_OK)
        goto failure;
      for (size_t i = 0; i < n_rows; i++) {
        if (rows[i].relay_url && !g_ptr_array_find_with_equal_func(urls, rows[i].relay_url, g_str_equal, NULL))
          g_ptr_array_add(urls, g_strdup(rows[i].relay_url));
        free(rows[i].relay_url);
        marmot_group_id_free(&rows[i].mls_group_id);
      }
      free(rows);
    } else {
      goto failure;
    }
    g_ptr_array_set_free_func(urls, NULL);
    snapshot->relays = sorted_strv(g_steal_pointer(&urls));
    g_autofree gchar *current_hex = to_hex(info->nostr_group_id, 32);
    if (routing_prune_addresses(snapshot->addresses, current_hex, snapshot->relays, info->epoch,
          gh_clock_get_unix(gh_store_get_clock(store)), (const uint8_t (*)[32])previous, n_previous)) {
      g_autofree gchar *record = snapshot->addresses->len ? addresses_serialize(snapshot->addresses) : NULL;
      if (!gh_store_mls_routing_save(store, id, record, error))
        return FALSE;
    }
  }
  char *pending = NULL;
  snapshot->pending = marmot_get_pending_commit(engine, gid, &pending, NULL) == MARMOT_OK && pending;
  free(pending);
  MarmotUnsentWelcome *unsent = NULL;
  size_t n = 0;
  if (marmot_get_unsent_welcomes(engine, gid, &unsent, &n) == MARMOT_OK) {
    snapshot->unsent = (guint)n;
    marmot_unsent_welcomes_free(unsent, n);
  }
  MarmotPendingProposal *proposals = NULL;
  n = 0;
  if (active && marmot_get_pending_proposals(engine, gid, &proposals, &n) == MARMOT_OK) {
    for (size_t i = 0; i < n; i++)
      snapshot->departures |= proposals[i].committable;
    marmot_pending_proposals_free(proposals);
  }
  bool required = false, upgradable = false;
  if (active && marmot_get_self_remove_requirement(engine, gid, &required, &upgradable) == MARMOT_OK &&
      upgradable) {
    gint64 origin = 0;
    if (!gh_store_get_cursor(store, origin_key, "", &origin, error))
      return FALSE;
    snapshot->upgrade = origin == ORIGIN_CREATED;
  }

  GError *cause = gh_store_marmot_take_error(storage);
  if (cause) {
    g_propagate_error(error, cause);
    return FALSE;
  }
  const gchar *name = display_group_name(info->name);
  return !active || gh_store_mls_save_room(store, id, name ? name : "", NULL, error);

failure:;
  GError *cause_reading = gh_store_marmot_take_error(storage);
  if (cause_reading)
    g_propagate_error(error, cause_reading);
  else
    g_set_error(error, GH_MLS_COMMIT_ERROR, rc, "Reading the encrypted group: %s",
                marmot_error_string(rc));
  return FALSE;
}

/* Reads everything the group shows from libmarmot and notifies what changed.
 * A changed routing (relays or nostr group id) re-subscribes. */
static void
group_apply_refresh(GhMlsGroup *group, EpochSnapshot *snapshot)
{
  GhMlsService *self = group->service;
  Marmot *m = self->marmot;
  MarmotGroup *g = snapshot ? snapshot->group : NULL;
  if (!snapshot && (marmot_get_group(m, &group->gid, &g) != MARMOT_OK || !g)) {
    drop_stale_error(self);
    return;
  }
  GObject *object = G_OBJECT(group);
  g_object_freeze_notify(object);
  gboolean routing_changed = FALSE, members_changed = FALSE, name_changed = FALSE;
  g_autofree gchar *nostr_hex = to_hex(g->nostr_group_id, 32);
  if (g_strcmp0(nostr_hex, group->nostr_hex) != 0) {
    g_strlcpy(group->nostr_hex, nostr_hex, sizeof group->nostr_hex);
    routing_changed = TRUE;
  }
  if (g_strcmp0(group->name, g->name) != 0) {
    g_free(group->name);
    /* Normalise empty and whitespace-only names to NULL, matching WN's
     * name.trim().is_empty() in groups.rs (N1, review w26-wn-dms). */
    group->name = g_strdup(display_group_name(g->name));
    name_changed = TRUE;
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_NAME]);
  }
  if (g_strcmp0(group->description, g->description) != 0) {
    g_free(group->description);
    group->description = g_strdup(g->description);
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_DESCRIPTION]);
  }
  if (group->epoch != g->epoch) {
    group->epoch = g->epoch;
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_EPOCH]);
  }
  gboolean active = g->state == MARMOT_GROUP_STATE_ACTIVE;
  GPtrArray *admins = g_ptr_array_new();
  gboolean admin = g->admin_count == 0; /* libmarmot: no admins, anyone */
  for (size_t i = 0; i < g->admin_count; i++) {
    gchar *hex = to_hex(g->admin_pubkeys[i], 32);
    admin |= g_str_equal(hex, self->account);
    g_ptr_array_add(admins, hex);
  }
  GStrv admin_list = sorted_strv(admins);
  if (!strv_equal((const gchar *const *)admin_list, (const gchar *const *)group->admins)) {
    g_strfreev(group->admins);
    group->admins = admin_list;
    members_changed = TRUE;
  } else {
    g_strfreev(admin_list);
  }
  if (group->is_admin != admin) {
    group->is_admin = admin;
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_IS_ADMIN]);
  }
  if (!snapshot)
    marmot_group_free(g);

  uint8_t (*keys)[32] = NULL;
  size_t n_keys = 0;
  /* nostrc-2um6: members who asked to leave and are gone now. */
  g_autoptr(GPtrArray) left = g_ptr_array_new_with_free_func(g_free);
  GStrv list = snapshot ? g_strdupv(snapshot->members) : NULL;
  if (!snapshot && marmot_get_group_members(m, &group->gid, &keys, &n_keys) == MARMOT_OK) {
    GPtrArray *members = g_ptr_array_new();
    for (size_t i = 0; i < n_keys; i++)
      g_ptr_array_add(members, to_hex(keys[i], 32));
    list = sorted_strv(members);
  }
  if (list) {
    if (!strv_equal((const gchar *const *)list, (const gchar *const *)group->members)) {
      g_strfreev(group->members);
      group->members = list;
      members_changed = TRUE;
      GHashTableIter it;
      gpointer key;
      g_hash_table_iter_init(&it, group->leavers);
      while (active && g_hash_table_iter_next(&it, &key, NULL)) {
        if (g_strv_contains((const gchar *const *)group->members, key))
          continue;
        g_ptr_array_add(left, g_strdup(key));
        g_hash_table_iter_remove(&it);
      }
    } else {
      g_strfreev(list);
    }
  }
  free(keys);
  members_changed |= group->devices_changed;
  group->devices_changed = FALSE;
  if (snapshot) {
    if (snapshot->devices) {
      g_hash_table_unref(group->devices);
      group->devices = g_hash_table_ref(snapshot->devices);
      group->devices_loaded = TRUE;
      g_clear_pointer(&group->last_committer, g_free);
      group->last_committer_leaf = G_MAXUINT32;
      sync_unverified(group);
      members_changed |= snapshot->devices_changed;
    }
  } else {
    members_changed |= refresh_devices(group);
  }

  /* nostrc-xrya: why the group is not active. libmarmot keeps who removed
   * the account, and whether a competing Commit could still undo it; a
   * record it cannot read says only that the group ended (review N3). */
  GhMlsGroupEnd end = GH_MLS_GROUP_END_NONE;
  g_autofree gchar *removed_by = NULL;
  gboolean removal_final = FALSE;
  if (snapshot) {
    end = snapshot->end;
    removed_by = g_strdup(snapshot->removed_by);
    removal_final = snapshot->removal_final;
  } else if (!active) {
    bool removed = false, final = false, left_group = false;
    uint8_t by[32];
    MarmotError rerr = marmot_get_group_removal(m, &group->gid, &removed, by, NULL, &final);
    if (rerr == MARMOT_OK && removed)
      rerr = marmot_get_group_left(m, &group->gid, &left_group);
    if (rerr != MARMOT_OK) {
      end = GH_MLS_GROUP_END_UNKNOWN;
    } else if (removed && left_group) {
      /* A member committed our SelfRemove (nostrc-2um6). */
      end = GH_MLS_GROUP_END_LEFT;
      removal_final = final;
    } else if (removed) {
      end = GH_MLS_GROUP_END_REMOVED;
      removed_by = to_hex(by, 32);
      removal_final = final;
    } else {
      end = GH_MLS_GROUP_END_LEFT_DEVICE;
    }
  }
  bool leave_waits = false;
  gboolean leaving = snapshot ? snapshot->leaving :
    active && marmot_is_leaving(m, &group->gid, &leave_waits) == MARMOT_OK && leave_waits;
  MarmotLeaveKind leave_kind = MARMOT_LEAVE_SELF_REMOVE;
  if (snapshot)
    group->leave_via_admin = snapshot->leave_via_admin;
  else if (leaving && marmot_can_self_remove(m, &group->gid, &leave_kind) == MARMOT_OK)
    group->leave_via_admin = leave_kind == MARMOT_LEAVE_REMOVE_REQUEST;
  if (group->leaving != leaving) {
    group->leaving = leaving;
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_LEAVING]);
  }
  gboolean reactivated = active && !group->active &&
                         (group->end == GH_MLS_GROUP_END_REMOVED ||
                          group->end == GH_MLS_GROUP_END_LEFT);
  group->removal_final = removal_final;
  gboolean ended_now = group->active && !active;
  if (group->active != active) {
    if (active)
      group->records_forgotten = FALSE; /* A new membership can end again. */
    group->active = active;
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_ACTIVE]);
  }
  if (group->end != end) {
    group->end = end;
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_END]);
  }
  if (ended_now && end != GH_MLS_GROUP_END_NONE) {
    if (snapshot)
      project_ended_sends(group, snapshot->ended_sends);
    else
      outgoing_end(group);
  }
  if (g_strcmp0(group->removed_by, removed_by) != 0) {
    g_free(group->removed_by);
    group->removed_by = g_steal_pointer(&removed_by);
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_REMOVED_BY]);
  }

  /* Routing (nostrc-ms4d): an adopted group's address and relays are its
   * signed 0x8004 state (libmarmot does not rewrite the relay table on a
   * Commit); a legacy group's are its record's and its relay table. */
  if (snapshot) {
    if (!strv_equal((const gchar *const *)snapshot->relays, (const gchar *const *)group->relays)) {
      g_strfreev(group->relays);
      group->relays = g_strdupv(snapshot->relays);
      routing_changed = TRUE;
    }
    g_autofree gchar *old = addresses_serialize(group->addresses);
    g_autofree gchar *next = addresses_serialize(snapshot->addresses);
    routing_changed |= g_strcmp0(old, next) != 0;
    g_ptr_array_unref(group->addresses);
    group->addresses = g_ptr_array_ref(snapshot->addresses);
  } else {
    GPtrArray *urls = g_ptr_array_new();
    uint8_t current_id[32];
    char **signed_urls = NULL;
    size_t n_signed = 0, n_previous = 0;
    uint8_t (*previous)[32] = NULL;
    MarmotError rerr = marmot_get_group_routing(m, &group->gid, current_id, &signed_urls,
                                                &n_signed, &previous, &n_previous);
    /* Known: an adopted group's routing, or a legacy group (UNSUPPORTED) or
     * one without MLS state, whose relays are the table's. Anything else (a
     * busy store) keeps what the group had: never the table's stale list,
     * and no earlier address dropped. */
    gboolean known = rerr == MARMOT_OK || rerr == MARMOT_ERR_UNSUPPORTED ||
                     rerr == MARMOT_ERR_GROUP_NOT_FOUND;
    if (rerr == MARMOT_OK) {
      for (size_t i = 0; i < n_signed; i++) {
        if (signed_urls[i] &&
            !g_ptr_array_find_with_equal_func(urls, signed_urls[i], g_str_equal, NULL))
          g_ptr_array_add(urls, g_strdup(signed_urls[i]));
        free(signed_urls[i]);
      }
      free(signed_urls);
    } else if (!known) {
      drop_stale_error(self);
      for (guint i = 0; group->relays[i]; i++)
        g_ptr_array_add(urls, g_strdup(group->relays[i]));
    } else {
      MarmotGroupRelay *relays = NULL;
      size_t n_relays = 0;
      if (marmot_get_group_relay_urls(m, &group->gid, &relays, &n_relays) == MARMOT_OK) {
        for (size_t i = 0; i < n_relays; i++) {
          if (relays[i].relay_url &&
              !g_ptr_array_find_with_equal_func(urls, relays[i].relay_url, g_str_equal, NULL))
            g_ptr_array_add(urls, g_strdup(relays[i].relay_url));
          free(relays[i].relay_url);
          marmot_group_id_free(&relays[i].mls_group_id);
        }
        free(relays);
      }
    }
    list = sorted_strv(urls);
    if (!strv_equal((const gchar *const *)list, (const gchar *const *)group->relays)) {
      g_strfreev(group->relays);
      group->relays = list;
      routing_changed = TRUE;
    } else {
      g_strfreev(list);
    }
    if (known)
      routing_changed |= routing_prune(group, (const uint8_t (*)[32])previous, n_previous);
    free(previous);
  }
  GStrv read = read_relays_of(group);
  if (!strv_equal((const gchar *const *)read, (const gchar *const *)group->read_relays)) {
    g_strfreev(group->read_relays);
    group->read_relays = read;
    routing_changed = TRUE;
  } else {
    g_strfreev(read);
  }

  char *pending_json = NULL;
  gboolean pending = snapshot ? snapshot->pending :
    marmot_get_pending_commit(m, &group->gid, &pending_json, NULL) == MARMOT_OK && pending_json;
  free(pending_json);
  if (group->pending_commit != pending) {
    group->pending_commit = pending;
    g_object_notify_by_pspec(object, group_props[GROUP_PROP_PENDING_COMMIT]);
  }
  MarmotUnsentWelcome *unsent = NULL;
  size_t n_unsent = 0;
  if (snapshot || marmot_get_unsent_welcomes(m, &group->gid, &unsent, &n_unsent) == MARMOT_OK) {
    if (snapshot)
      n_unsent = snapshot->unsent;
    else
      marmot_unsent_welcomes_free(unsent, n_unsent);
    if (group->unsent_welcomes != n_unsent) {
      group->unsent_welcomes = (guint)n_unsent;
      g_object_notify_by_pspec(object, group_props[GROUP_PROP_UNSENT_WELCOMES]);
    }
  }
  if (snapshot) {
    group->departures_known = group->upgrade_known = TRUE;
    group->epoch_departures = snapshot->departures;
    group->epoch_upgrade = snapshot->upgrade;
  } else {
    group->departures_known = group->upgrade_known = FALSE;
    drop_stale_error(self);
  }
  g_object_thaw_notify(object);
  if (members_changed)
    g_signal_emit(group, group_signals[GROUP_SIGNAL_MEMBERS_CHANGED], 0);
  for (guint i = 0; i < left->len; i++)
    g_signal_emit(group, group_signals[GROUP_SIGNAL_MEMBER_LEFT], 0,
                  (const gchar *)g_ptr_array_index(left, i));
  if (!snapshot)
    verify_group(group);
  if (group->active && (name_changed || (snapshot && members_changed))) {
    if (snapshot)
      group_project_room(group);
    else
      group_list_room(group);
  }
  if (!group->active) {
    drop_held(group);
    /* A removal that may still lose keeps listening for the winner. */
    if (!listening(group)) {
      group_unsubscribe(group);
      if (snapshot)
        group->records_forgotten = TRUE;
      else
        forget_group_records(group);
    }
  } else if (reactivated) {
    /* A winning Commit undid the removal (review B1): read again from the
     * cursor, which held while the group was ended. */
    group_subscribe(group);
  } else if (routing_changed && group->scopes->len > 0) {
    group_subscribe(group);
  }
}

static void
group_refresh(GhMlsGroup *group)
{
  group_apply_refresh(group, NULL);
}

static GhMlsGroup *
group_new(GhMlsService *self, const MarmotGroupId *gid)
{
  GhMlsGroup *group = g_object_new(GH_TYPE_MLS_GROUP, NULL);
  group->service = self;
  group->gid = marmot_group_id_new(gid->data, gid->len);
  group->gid_hex = to_hex(gid->data, gid->len);
  group->room_id = gh_message_mls_room_id(group->gid_hex);
  return group;
}

static GhMlsGroup *
find_group(GhMlsService *self, const MarmotGroupId *gid)
{
  for (guint i = 0; i < self->groups->len; i++) {
    GhMlsGroup *group = g_ptr_array_index(self->groups, i);
    if (marmot_group_id_equal(&group->gid, gid))
      return group;
  }
  return NULL;
}

static GhMlsGroup *
find_group_hex(GhMlsService *self, const gchar *hex)
{
  for (guint i = 0; hex && i < self->groups->len; i++) {
    GhMlsGroup *group = g_ptr_array_index(self->groups, i);
    if (g_str_equal(group->gid_hex, hex))
      return group;
  }
  return NULL;
}

/* The group object of gid, made and listed when new. */
static GhMlsGroup *
ensure_group(GhMlsService *self, const MarmotGroupId *gid)
{
  GhMlsGroup *group = find_group(self, gid);
  if (group)
    return group;
  group = group_new(self, gid);
  MarmotGroupProfile profile = MARMOT_GROUP_PROFILE_LEGACY;
  if (marmot_get_group_profile(self->marmot, gid, &profile) != MARMOT_OK)
    drop_stale_error(self);
  group->adopted = profile == MARMOT_GROUP_PROFILE_ADOPTED;
  load_refused(group);
  routing_load(group);
  group_refresh(group);
  g_ptr_array_add(self->groups, group);
  g_list_model_items_changed(G_LIST_MODEL(self), self->groups->len - 1, 0, 1);
  if (group->active)
    group_list_room(group);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *scope = cursor_scope(group);
  if (!gh_store_get_cursor(self->store, scope, "", &group->cursor, &error))
    g_message("Groundhog could not read an encrypted group's cursor: %s", error->message);
  g_autofree gchar *floor = floor_scope(group);
  gh_store_get_cursor(self->store, floor, "", &group->floor, NULL);
  /* F3: restore the leave-miss counter from storage so the leave bound
   * survives a restart. */
  if (group->leaving) {
    gint64 stored_misses = 0;
    g_autofree gchar *ms = leave_misses_scope(group);
    if (gh_store_get_cursor(self->store, ms, "", &stored_misses, NULL) && stored_misses > 0)
      group->leave_misses = (guint)stored_misses;
  }
  g_signal_emit(self, signals[SIGNAL_GROUP_ADDED], 0, group);
  return group;
}

/* ---- Reading kind 445 ---------------------------------------------------------------- */

typedef struct {
  GhRelayScope *scope;
  GhRelayUpdate update;
  gsize bytes;
  gboolean backfill_flushed;
} MlsQueuedUpdate;

static void
mls_queued_update_free(gpointer data)
{
  MlsQueuedUpdate *queued = data;
  gh_relay_scope_unref(queued->scope);
  g_free((gchar *)queued->update.url);
  g_free((gchar *)queued->update.event_json);
  g_free((gchar *)queued->update.event_id);
  g_free((gchar *)queued->update.detail);
  g_free(queued);
}

static void
group_unsubscribe(GhMlsGroup *group)
{
  if (group->live_read)
    g_cancellable_cancel(group->live_read);
  g_queue_clear_full(&group->live_updates, mls_queued_update_free);
  group->live_update_bytes = 0;
  group->live_overflow = FALSE;
  for (guint i = 0; i < group->scopes->len; i++)
    gh_relay_scope_cancel(g_ptr_array_index(group->scopes, i));
  g_ptr_array_set_size(group->scopes, 0);
  g_hash_table_remove_all(group->url_scope);
  g_hash_table_remove_all(group->earlier_failures);
  if (group->retain_source) {
    gh_clock_source_remove(group->service->clock, group->retain_source);
    group->retain_source = 0;
  }
  /* Not read yet, so nothing moved the cursor past them: the next
   * subscription fetches them again. */
  g_queue_clear_full(&group->backfill, stored_free);
  g_hash_table_remove_all(group->backfill_ids);
  group->backfill_bytes = 0;
  g_hash_table_remove_all(group->backfilling);
  if (group->quiet_source) {
    g_source_remove(group->quiet_source);
    group->quiet_source = 0;
  }
  g_hash_table_remove_all(group->settled);
  update_history_incomplete(group);
  group_set_read(group, GH_MLS_READ_IDLE);
}

/* Sets the read cursor to @cursor if that moves it forward, bounded
 * (review B1, M1, N6): never past now (a relay's or a member's clock is no
 * authority: a far-future cursor would put every later REQ's `since` past
 * everything, and any allowance ahead of now would eat into the overlap),
 * never past an event held unread or dropped unread this session (so a
 * re-subscribe fetches it again). */
typedef struct {
  GWeakRef service;
  GhMlsGroup *group;
  gchar *scope;
  gint64 cursor;
  guint64 generation;
} MlsCursor;

static void
mls_cursor_free(gpointer data)
{
  MlsCursor *save = data;
  g_weak_ref_clear(&save->service);
  g_object_unref(save->group);
  g_free(save->scope);
  g_free(save);
}

static gboolean
write_mls_cursor(GhStore *store, gpointer data, GError **error)
{
  MlsCursor *save = data;
  gint64 previous = 0;
  return gh_store_get_cursor(store, save->scope, "", &previous, error) &&
    (previous >= save->cursor || gh_store_set_cursor(store, save->scope, "", save->cursor, error));
}

static void
mls_cursor_done(gpointer data, const GError *error)
{
  MlsCursor *save = data;
  GhMlsGroup *group = save->group;
  if (group->cursor_pending == save->cursor)
    group->cursor_pending = 0;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&save->service);
  if (!error && self && !self->disposed && self->generation == save->generation)
    group->cursor = MAX(group->cursor, save->cursor);
  else if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_message("Groundhog could not save an encrypted group's cursor: %s", error->message);
}

static void
save_cursor(GhMlsGroup *group, gint64 cursor)
{
  gint64 now = now_s(group->service);
  cursor = MIN(cursor, now);
  for (GList *l = group->held.head; l; l = l->next) {
    gint64 at = ((Held *)l->data)->created_at;
    if (at > group->floor)   /* the join's own second is behind the cursor anyway */
      cursor = MIN(cursor, at);
  }
  if (group->pinned > 0)
    cursor = MIN(cursor, group->pinned);
  /* A refused Commit is fetched again after a restart (W24 review L2). */
  if (group->refused_json && group->refused_at > 0)
    cursor = MIN(cursor, group->refused_at);
  if (cursor <= MAX(group->cursor, group->cursor_pending))
    return;
  if (gh_store_has_worker(group->service->store)) {
    MlsCursor *save = g_new0(MlsCursor, 1);
    g_weak_ref_init(&save->service, group->service);
    save->group = g_object_ref(group);
    save->scope = cursor_scope(group);
    save->cursor = cursor;
    save->generation = group->service->generation;
    group->cursor_pending = cursor;
    gh_store_submit_metadata(group->service->store, write_mls_cursor, mls_cursor_done,
                             save, mls_cursor_free);
    return;
  }
  g_autoptr(GError) error = NULL;
  g_autofree gchar *scope = cursor_scope(group);
  if (gh_store_set_cursor(group->service->store, scope, "", cursor, &error))
    group->cursor = cursor;
  else
    g_message("Groundhog could not save an encrypted group's cursor: %s", error->message);
}

/* When the account joined (or made) the group: nothing before it can be of
 * a later epoch (review N4). Kept with the cursor. */
static void
set_floor(GhMlsGroup *group, gint64 floor)
{
  g_autofree gchar *scope = floor_scope(group);
  g_autoptr(GError) error = NULL;
  if (!gh_store_set_cursor(group->service->store, scope, "", MAX(floor, 1), &error))
    g_message("Groundhog could not save an encrypted group's join time: %s", error->message);
  group->floor = MAX(floor, 1);
}

typedef enum {
  EVENT_ACCEPTED,  /* a message admitted or a Commit applied: moves the cursor */
  EVENT_HELD,      /* not decryptable yet: a later epoch's, or not for us */
  EVENT_OTHER      /* rejected, a duplicate or our own echo: moves nothing */
} EventOutcome;

static EventOutcome process_event(GhMlsGroup *group, const gchar *event_json, const gchar *url,
                                  gboolean stored, Held *retry);

/* Keeps a kind 445 for a later epoch: once per event id; when the queue is
 * full the oldest one goes (never the new arrival silently), and the cursor
 * stays behind it so the next subscription fetches it again (review M1). */
static void
hold_event(GhMlsGroup *group, const gchar *id, const gchar *json, gint64 created_at,
           gboolean shown, gboolean awaits_proposal)
{
  if (!id || g_hash_table_contains(group->held_ids, id))
    return;
  if (g_queue_get_length(&group->held) >= GH_MLS_SERVICE_MAX_HELD) {
    Held *oldest = g_queue_pop_head(&group->held);
    g_hash_table_remove(group->held_ids, oldest->id);
    group->pinned = group->pinned ? MIN(group->pinned, oldest->created_at) : oldest->created_at;
    g_debug("Groundhog dropped the oldest unreadable group event (queue full)");
    held_free(oldest);
  }
  Held *held = g_new0(Held, 1);
  held->id = g_strdup(id);
  held->json = g_strdup(json);
  held->created_at = MIN(created_at, now_s(group->service));
  held->shown = shown;
  held->held_us = g_get_monotonic_time();
  held->awaits_proposal = awaits_proposal;
  held->epoch = group->epoch;
  g_queue_push_tail(&group->held, held);
  g_hash_table_add(group->held_ids, held->id);
  g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_UNREADABLE]);
  sync_decrypt_pending(group);
}

static gint
held_older_first(gconstpointer a, gconstpointer b)
{
  const Held *x = a, *y = b;
  if (x->created_at != y->created_at)
    return x->created_at < y->created_at ? -1 : 1;
  return compare_event_order(&x->order, &y->order);
}

/* Held events, again after a Commit moved the group on (review N1, N2).
 *
 * A fixpoint, never recursion: a held Commit that applies during a pass
 * (process_event() -> after_commit() -> here) only asks for another pass,
 * and passes repeat until one applies no Commit. Each pass takes the held
 * events oldest first, so an epoch's messages are tried before the Commit
 * that closes it; a whole newest-first backlog resolves in one call. Once a
 * Commit applied, a pass ends with that Commit's own second (the rest waits
 * for the next pass, oldest first again). Inside one second sender-data
 * metadata orders each sender's generations, refreshed after new secrets
 * arrive. Reading the epoch's later seconds first would move
 * the sender's ratchet past libmarmot's window of skipped keys (32) before
 * it is tried again (nostrc-kzun); the rest of that second is still tried,
 * as it may hold the closing epoch's messages.
 *
 * Junk: anyone can post a kind 445 with the group's public h. An event
 * still unreadable once the group's epoch advanced more than Marmot's
 * max_rewind_commits past the one it was held at (GH_MLS_SERVICE_JUNK_AFTER_
 * EPOCHS) is dropped and no longer holds the cursor back: no branch it
 * could belong to can still be selected, nor its Commit staged (W25 slice N
 * re-review N1: counting Commits instead dropped a competing branch's events
 * that came a few Commits before their parent). Dropped, it stays eligible:
 * fetched again, it is held again (remember_junk()). A Commit refused for
 * capacity (MARMOT_ERR_RESOURCE_REFUSED) is held the same way: it is
 * offered again with every retry until it is retained or stale. */
typedef struct {
  GList *pending;
  gint64 ends;
  gboolean touched;
} HeldPass;

static gboolean submit_held_read(GhMlsGroup *group, HeldPass *pass, Held *held);
static gboolean submit_order_read(GhMlsGroup *group, GList *stored, HeldPass *held);
static void departures_schedule(GhMlsGroup *group);

static void
held_pass_requeue(GhMlsGroup *group, Held *held)
{
  if (!group->active || g_hash_table_contains(group->held_ids, held->id)) {
    held_free(held);
    return;
  }
  g_queue_push_tail(&group->held, held);
  g_hash_table_add(group->held_ids, held->id);
}

static gboolean
held_pass_result(GhMlsGroup *group, HeldPass *pass, Held *held,
                 EventOutcome result, guint64 revision, gboolean retry_before)
{
  if (result == EVENT_HELD) {
    held_pass_requeue(group, held);
    return FALSE;
  }
  if (!retry_before && group->retry_again)
    pass->ends = held->created_at;
  held_free(held);
  if (revision != group->order_revision) {
    if (submit_order_read(group, NULL, pass))
      return TRUE;
    for (GList *l = gh_store_has_worker(group->service->store) ? NULL : pass->pending;
         l; l = l->next) {
      Held *next = l->data;
      inspect_event_order(group, next->json, &next->order);
    }
    pass->pending = g_list_sort(pass->pending, held_older_first);
  }
  return FALSE;
}

static void
finish_held_pass(GhMlsGroup *group, HeldPass *pass)
{
  gboolean touched = pass->touched;
  gint64 now_us = g_get_monotonic_time();
  for (GList *l = group->held.head; l;) {
    GList *next = l->next;
    Held *held = l->data;
    /* A Commit still waiting for its proposal (review H1): one more try
     * counted per pass, and given up after a bounded count or time. */
    gboolean gave_up = FALSE;
    if (held->awaits_proposal && touched) {
      held->proposal_tries++;
      gave_up = held->proposal_tries >= GH_MLS_SERVICE_PROPOSAL_WAIT_TRIES ||
                now_us - held->held_us >= (gint64)GH_MLS_SERVICE_PROPOSAL_WAIT_S * G_USEC_PER_SEC;
    }
    gboolean aged = group->epoch > held->epoch + GH_MLS_SERVICE_JUNK_AFTER_EPOCHS - 1;
    if (gave_up || aged) {
      remember_junk(group, held->id);
      g_hash_table_remove(group->held_ids, held->id);
      g_queue_delete_link(&group->held, l);
      held_free(held);
      touched = TRUE;
    }
    l = next;
  }
  group->retrying = FALSE;
  g_free(pass);
  if (touched)
    g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_UNREADABLE]);
  sync_decrypt_pending(group);
  if (group->departures_after_held) {
    group->departures_after_held = FALSE;
    departures_schedule(group);
  }
}

static void
continue_held_pass(GhMlsGroup *group, HeldPass *pass)
{
  do {
    while (pass->pending) {
      Held *held = pass->pending->data;
      pass->pending = g_list_delete_link(pass->pending, pass->pending);
      if (!group->active) {
        held_free(held);
      } else if (held->created_at > pass->ends) {
        held_pass_requeue(group, held);
      } else {
        if (submit_held_read(group, pass, held))
          return;
        if (gh_store_has_worker(group->service->store)) {
          held_pass_requeue(group, held);
          continue;
        }
        guint64 revision = group->order_revision;
        gboolean before = group->retry_again;
        EventOutcome outcome = process_event(group, held->json, NULL, FALSE, held);
        if (held_pass_result(group, pass, held, outcome, revision, before))
          return;
      }
    }
    if (!group->retry_again)
      break;
    group->retry_again = FALSE;
    if (g_queue_is_empty(&group->held) || !group->active)
      break;
    pass->touched = TRUE;
    pass->ends = G_MAXINT64;
    pass->pending = group->held.head;
    g_queue_init(&group->held);
    g_hash_table_remove_all(group->held_ids);
    if (submit_order_read(group, NULL, pass))
      return;
    for (GList *l = gh_store_has_worker(group->service->store) ? NULL : pass->pending;
         l; l = l->next) {
      Held *held = l->data;
      inspect_event_order(group, held->json, &held->order);
    }
    pass->pending = g_list_sort(pass->pending, held_older_first);
  } while (TRUE);
  finish_held_pass(group, pass);
}

static void
retry_held(GhMlsGroup *group)
{
  if (group->retrying || group->backfill_draining || group->live_read) {
    group->retry_again = TRUE;
    return;
  }
  group->retrying = TRUE;
  group->retry_again = TRUE; /* start the first (or an empty aging) pass */
  continue_held_pass(group, g_new0(HeldPass, 1));
}

static gboolean
retained_retry_due(gpointer data)
{
  GhMlsGroup *group = data;
  group->retained_source = 0;
  group->retained_retry_us = g_get_monotonic_time();
  retry_held(group);
  return G_SOURCE_REMOVE;
}

/* A Commit was retained as a losing candidate (MARMOT_ERR_COMMIT_RETAINED,
 * W25 review H2): the decryption context changed -- its state's exporter
 * secret may open held events of its branch -- so they are offered again
 * (inbound-processing.md: a transport-deferred object is retried whenever
 * the candidate-key set changes). Inside a retry pass that is the fixpoint's
 * next pass; for Commits arriving from relays the retries are coalesced to
 * one per GH_MLS_SERVICE_RETAINED_RETRY_MS (review M1: a flood of losing
 * Commits does not buy a pass over the whole queue each). */
static void
retry_held_retained(GhMlsGroup *group, gboolean fresh)
{
  if (!fresh || group->retrying) {
    retry_held(group);
    return;
  }
  if (group->retained_source)
    return;   /* one is due already */
  gint64 now = g_get_monotonic_time();
  gint64 wait_us = group->retained_retry_us + (gint64)GH_MLS_SERVICE_RETAINED_RETRY_MS * 1000 - now;
  if (group->retained_retry_us == 0 || wait_us <= 0) {
    group->retained_retry_us = now;
    retry_held(group);
    return;
  }
  group->retained_source = g_timeout_add((guint)(wait_us / 1000) + 1, retained_retry_due, group);
}

static void after_commit(GhMlsGroup *group);
static void after_commit_with_snapshot(GhMlsGroup *group, EpochSnapshot *snapshot);
static void queued_flush(GhMlsGroup *group);
static gchar *event_id_of(const gchar *json);

/* Whether @envelope_id is the account's own Commit that libmarmot holds
 * pending for a relay's OK. Its echo from a relay merges it, and libmarmot
 * then reports no committer (nostrc-juhs). Asked only while a Commit of ours
 * is out: the read loads the group's MLS state (W25 review L2), and
 * round_start() sets group->round before publishing, while group_refresh()
 * keeps pending_commit across an unanswered round and a restart. */
static gboolean
own_pending_commit(GhMlsGroup *group, const gchar *envelope_id)
{
  if (!envelope_id || !(group->round || group->pending_commit))
    return FALSE;
  char *pending_json = NULL;
  if (marmot_get_pending_commit(group->service->marmot, &group->gid, &pending_json, NULL) !=
      MARMOT_OK) {
    drop_stale_error(group->service);
    return FALSE;
  }
  g_autofree gchar *pending_id = pending_json ? event_id_of(pending_json) : NULL;
  free(pending_json);
  return pending_id && g_str_equal(pending_id, envelope_id);
}
static void upgrade_schedule(GhMlsGroup *group);
static void upgrade_cancel(GhMlsGroup *group);

/* Every relay of the subscription sent its EOSE, fully paged, and is still
 * connected (value 1), apart from URLs that could never be subscribed
 * (value 3). A relay that failed during the catch-up, or whose paging could
 * not fetch everything (value 4, nostrc-cpwf), may hold events the others
 * lack: the cursor must not pass them. */
static gboolean
all_relays_answered(GhMlsGroup *group)
{
  /* The current routing's relays only (review L2): an earlier address has
   * its own fixed `since`, and a dead relay the group dropped must not hold
   * the group's cursor back for the days it is still read. */
  if (!group->relays || !group->relays[0])
    return FALSE;
  for (guint i = 0; group->relays[i]; i++) {
    gint state = GPOINTER_TO_INT(g_hash_table_lookup(group->settled, group->relays[i]));
    if (state != 1 && state != 3)
      return FALSE;
  }
  return TRUE;
}

/* Every current relay has answered or failed (the group's read state). */
static gboolean
current_relays_settled(GhMlsGroup *group)
{
  if (!group->relays || !group->relays[0])
    return FALSE;
  for (guint i = 0; group->relays[i]; i++)
    if (!g_hash_table_contains(group->settled, group->relays[i]))
      return FALSE;
  return TRUE;
}

/* nostrc-xrza (W25 review M3): the messages a branch change withdrew, by
 * the inner event ids the conversation keys them by. libmarmot reports
 * their kind 445s; GhStoreMarmot keeps the inner event's id for each
 * (gh-store-marmot.h, "Messages keep no plaintext"). */
static GPtrArray *
convergence_message_ids(MarmotStorage *st, char *const *wrappers, size_t count, GError **error)
{
  g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
  for (size_t i = 0; st && st->find_message_by_id && i < count; i++) {
    const gchar *hex = wrappers[i];
    uint8_t id[32];
    if (!hex || strlen(hex) != 64)
      continue;
    gboolean ok = TRUE;
    for (guint b = 0; b < 32 && ok; b++) {
      gint hi = g_ascii_xdigit_value(hex[2 * b]), lo = g_ascii_xdigit_value(hex[2 * b + 1]);
      ok = hi >= 0 && lo >= 0;
      id[b] = (uint8_t)((hi << 4) | lo);
    }
    MarmotMessage *stored = NULL;
    if (!ok)
      continue;
    MarmotError err = st->find_message_by_id(st->ctx, id, &stored);
    if (err != MARMOT_OK) {
      GError *cause = gh_store_marmot_take_error(st);
      if (cause)
        g_propagate_prefixed_error(error, cause, "Reading group convergence message ids: ");
      else
        g_set_error(error, GH_MLS_COMMIT_ERROR, err, "Reading group convergence message ids: %s",
                    marmot_error_string(err));
      return NULL;
    }
    if (!stored)
      continue; /* no locally retained mapping */
    const gchar *inner = stored->content;
    gboolean is_id = inner && strlen(inner) == 64;
    for (guint b = 0; is_id && b < 64; b++)
      is_id = g_ascii_isdigit(inner[b]) || (inner[b] >= 'a' && inner[b] <= 'f');
    if (is_id)
      g_ptr_array_add(ids, g_strdup(inner));
    marmot_message_free(stored);
  }
  return g_steal_pointer(&ids);
}

static gboolean
write_message_convergence(GhStore *store, MarmotStorage *storage, const gchar *group,
                          const MarmotMessageResult *result, GPtrArray **withdrawn,
                          GPtrArray **restored, GError **error)
{
  *withdrawn = convergence_message_ids(storage, result->convergence.invalidated_message_ids,
                                      result->convergence.invalidated_count, error);
  if (!*withdrawn)
    return FALSE;
  *restored = convergence_message_ids(storage, result->convergence.restored_message_ids,
                                      result->convergence.restored_count, error);
  if (!*restored)
    return FALSE;
  for (guint i = 0; i < (*withdrawn)->len; i++)
    if (!gh_store_mls_withdraw_message(store, group, (*withdrawn)->pdata[i], error))
      return FALSE;
  for (guint i = 0; i < (*restored)->len; i++)
    if (!gh_store_mls_clear_withdrawn(store, group, (*restored)->pdata[i], error))
      return FALSE;
  return TRUE;
}

/* Ignore the epoch and last-message bookkeeping: an empty Commit advances
 * those too. Compare all user-visible group metadata and each occupied MLS
 * leaf, not just the accounts (an Add may bring a second device). If either
 * snapshot cannot be read, do not claim that the admin ignored our request. */
static void
checksum_field(GChecksum *sum, const void *data, gsize len)
{
  guint64 size = GUINT64_TO_LE((guint64)len);
  g_checksum_update(sum, (const guchar *)&size, sizeof size);
  if (len)
    g_checksum_update(sum, data, len);
}

static void
checksum_optional(GChecksum *sum, const void *data, gsize len)
{
  guint8 present = data != NULL;
  g_checksum_update(sum, &present, 1);
  if (present)
    checksum_field(sum, data, len);
}

static gchar *
commit_visible_state(Marmot *m, const MarmotGroupId *gid)
{
  MarmotGroup *state = NULL;
  MarmotMemberIdentity *leaves = NULL;
  size_t count = 0;
  if (marmot_get_group(m, gid, &state) != MARMOT_OK || !state)
    return NULL;
  if (marmot_get_group_member_identities(m, gid, &leaves, &count) != MARMOT_OK) {
    marmot_group_free(state);
    return NULL;
  }
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  checksum_optional(sum, state->name, state->name ? strlen(state->name) : 0);
  checksum_optional(sum, state->description,
                    state->description ? strlen(state->description) : 0);
  checksum_optional(sum, state->image_hash, 32);
  checksum_optional(sum, state->image_key, 32);
  checksum_field(sum, &state->group_data_version, sizeof state->group_data_version);
  checksum_optional(sum, state->image_nonce, 12);
  checksum_field(sum, state->nostr_group_id, 32);
  checksum_field(sum, &state->state, sizeof state->state);
  checksum_field(sum, &state->admin_count, sizeof state->admin_count);
  for (size_t i = 0; i < state->admin_count; i++)
    checksum_field(sum, state->admin_pubkeys[i], 32);
  checksum_field(sum, &count, sizeof count);
  for (size_t i = 0; i < count; i++) {
    checksum_field(sum, leaves[i].account_pubkey, 32);
    checksum_field(sum, leaves[i].signature_key, 32);
    checksum_field(sum, &leaves[i].leaf_index, sizeof leaves[i].leaf_index);
  }
  /* Adopted-profile metadata lives in GroupContext components, not all in
   * MarmotGroup. In particular, image, avatar and media-policy updates are
   * nonempty admin Commits even when the member list is unchanged. */
  MarmotGroupComponents components = { 0 };
  MarmotError cerr = marmot_get_group_components(m, gid, &components);
  guint8 adopted = cerr == MARMOT_OK;
  if (cerr != MARMOT_OK && cerr != MARMOT_ERR_UNSUPPORTED) {
    free(leaves);
    marmot_group_free(state);
    return NULL;
  }
  g_checksum_update(sum, &adopted, 1);
  if (adopted) {
    checksum_optional(sum, components.name,
                      components.name ? strlen(components.name) : 0);
    checksum_optional(sum, components.description,
                      components.description ? strlen(components.description) : 0);
    checksum_field(sum, &components.image.present, sizeof components.image.present);
    if (components.image.present) {
      checksum_field(sum, components.image.image_hash, 32);
      checksum_field(sum, components.image.image_key, 32);
      checksum_field(sum, components.image.image_nonce, 12);
      checksum_field(sum, components.image.image_upload_key, 32);
      checksum_optional(sum, components.image.media_type,
                        components.image.media_type ? strlen(components.image.media_type) : 0);
    }
    checksum_optional(sum, components.avatar_url.url,
                      components.avatar_url.url ? strlen(components.avatar_url.url) : 0);
    checksum_optional(sum, components.avatar_url.dim, components.avatar_url.dim_len);
    checksum_optional(sum, components.avatar_url.thumbhash,
                      components.avatar_url.thumbhash_len);
    checksum_field(sum, &components.has_media_policy, sizeof components.has_media_policy);
    if (components.has_media_policy) {
      MarmotGroupMediaPolicy *policy = &components.media_policy;
      checksum_field(sum, &policy->allowed_locator_kind_count,
                     sizeof policy->allowed_locator_kind_count);
      for (size_t i = 0; i < policy->allowed_locator_kind_count; i++)
        checksum_field(sum, policy->allowed_locator_kinds[i],
                       strlen(policy->allowed_locator_kinds[i]));
      checksum_field(sum, &policy->default_blob_endpoint_count,
                     sizeof policy->default_blob_endpoint_count);
      for (size_t i = 0; i < policy->default_blob_endpoint_count; i++) {
        MarmotMediaBlobEndpoint *endpoint = &policy->default_blob_endpoints[i];
        checksum_field(sum, endpoint->locator_kind, strlen(endpoint->locator_kind));
        checksum_field(sum, endpoint->base_url, strlen(endpoint->base_url));
      }
    }
    checksum_field(sum, &components.has_agent_text_stream,
                   sizeof components.has_agent_text_stream);
    if (components.has_agent_text_stream) {
      MarmotAgentTextStreamPolicy *policy = &components.agent_text_stream;
      checksum_field(sum, &policy->required_member_roles, sizeof policy->required_member_roles);
      checksum_field(sum, &policy->allowed_member_roles, sizeof policy->allowed_member_roles);
      checksum_field(sum, &policy->max_plaintext_frame_len, sizeof policy->max_plaintext_frame_len);
      checksum_field(sum, &policy->replay_ttl_secs, sizeof policy->replay_ttl_secs);
      checksum_field(sum, &policy->padding_bucket_bytes, sizeof policy->padding_bucket_bytes);
    }
    checksum_field(sum, &components.required_component_count,
                   sizeof components.required_component_count);
    for (size_t i = 0; i < components.required_component_count; i++)
      checksum_field(sum, &components.required_components[i], sizeof components.required_components[i]);
    marmot_group_components_clear(&components);
  }
  gchar *digest = g_strdup(g_checksum_get_string(sum));
  free(leaves);
  marmot_group_free(state);
  return digest;
}

static gboolean
strv_same(GStrv a, GStrv b)
{
  static const gchar *const none[] = { NULL };
  return g_strv_equal(a ? (const gchar *const *)a : none, b ? (const gchar *const *)b : none);
}

/* What the branch change undid of the group's state, from before it. */
static guint
undone_since(GhMlsGroup *group, const gchar *name, GStrv members, GStrv admins)
{
  guint undone = GH_MLS_UNDONE_NONE;
  if (g_strcmp0(name, group->name) != 0)
    undone |= GH_MLS_UNDONE_NAME;
  if (!strv_same(members, group->members))
    undone |= GH_MLS_UNDONE_MEMBERS;
  if (!strv_same(admins, group->admins))
    undone |= GH_MLS_UNDONE_ADMINS;
  return undone;
}

/* Poll definitions and votes change the in-memory projection only after
 * the receive transaction committed on the worker. The legacy receive
 * uses the same projection for events not yet handled by the worker. */
static void
project_received_poll(GhMlsGroup *group, GhMessage *message)
{
  GhMlsService *self = group->service;
  gint inner_kind = gh_message_get_kind(message);
  if (inner_kind == GH_MLS_POLL_KIND) {
    g_autoptr(GError) poll_err = NULL;
    GhMlsPoll *poll = gh_mls_poll_new_from_event(
      gh_message_get_rumor_id(message), gh_message_get_sender(message),
      gh_message_get_created_at(message), gh_message_get_rumor_json(message),
      &poll_err);
    if (poll) {
      gh_mls_poll_set_local_account(poll, self->account);
      g_autofree gchar *key = g_strdup_printf("%s:%s", group->gid_hex,
                                              gh_message_get_rumor_id(message));
      g_hash_table_replace(self->polls, g_steal_pointer(&key), poll);
    } else {
      g_message("Groundhog: malformed poll in group %s: %s", group->gid_hex,
                poll_err ? poll_err->message : "unknown");
    }
  } else if (inner_kind == GH_MLS_POLL_VOTE_KIND) {
    g_autoptr(GError) vote_err = NULL;
    g_autofree gchar *target_id = NULL;
    g_autofree gchar *vote_event_id = NULL;
    g_auto(GStrv) option_ids = NULL;
    if (gh_mls_poll_parse_vote(gh_message_get_rumor_json(message),
                               &target_id, &option_ids, &vote_event_id,
                               &vote_err)) {
      g_autofree gchar *key = g_strdup_printf("%s:%s", group->gid_hex, target_id);
      GhMlsPoll *poll = g_hash_table_lookup(self->polls, key);
      if (poll) {
        /* F3: reject votes whose created_at is outside the poll's
         * lifetime, as MDK's validate_poll_response does. */
        gint64 vote_ts = gh_message_get_created_at(message);
        if (gh_mls_poll_is_open(poll, vote_ts) &&
            vote_ts >= gh_mls_poll_get_created_at(poll))
          gh_mls_poll_apply_vote(poll, gh_message_get_sender(message),
                                 (const gchar **) option_ids, vote_ts,
                                 vote_event_id);
      }
    }
  }
}

static void
project_received_commit(GhMlsGroup *group, const MarmotMessageResult *result,
                        gboolean own_commit, gboolean retire_routing)
{
  GhMlsService *self = group->service;
  /* Who left on their own request, proposal seen or not (review L4):
   * "member-left" once the refresh finds them gone. */
  for (size_t i = 0; i < result->commit.departed_count; i++)
    if (g_strcmp0(result->commit.departed_pubkey_hexes[i], self->account) != 0)
      g_hash_table_add(group->leavers, g_strdup(result->commit.departed_pubkey_hexes[i]));
  /* Who added the devices the Commit brings (nostrc-6ukh). Our own,
   * merged on its relay echo before the relay's OK, is ours, as when that
   * OK merges it (round_report(); nostrc-juhs). */
  g_free(group->last_committer);
  if (!result->commit.committer_pubkey_hex && own_commit) {
    group->last_committer = g_strdup(self->account);
    group->last_committer_leaf = G_MAXUINT32;   /* our own leaf is proven */
  } else {
    group->last_committer = g_strdup(result->commit.committer_pubkey_hex);
    group->last_committer_leaf = result->commit.committer_pubkey_hex
                                   ? result->commit.committer_leaf : G_MAXUINT32;
  }
  /* nostrc-ms4d: what a routing change left is still read a while. */
  if (retire_routing && result->commit.routing_changed)
    routing_retire(group, result);
}

static GhReaction *
parse_group_reaction(NostrEvent *inner, const gchar *sender, const gchar *room)
{
  NostrTags *tags = nostr_event_get_tags(inner);
  const gchar *target = NULL;
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (tag && g_strcmp0(nostr_tag_get_key(tag), "e") == 0 &&
        nostr_tag_get_value(tag)) {
      target = nostr_tag_get_value(tag);
      break;
    }
  }
  gchar id[65] = { 0 };
  if (!target || !sender ||
      (inner->id ? nostr_event_validate_id(inner, id) : nostr_event_compute_id(inner, id)) !=
        NOSTR_EVENT_VALIDATION_OK)
    return NULL;
  const gchar *emoji = nostr_event_get_content(inner);
  return gh_reaction_new(target, id, sender, emoji && *emoji ? emoji : "+",
                         nostr_event_get_created_at(inner), room);
}

static void
project_withdrawal_flag(GhMlsGroup *group, GPtrArray *ids, gboolean flag)
{
  GhMlsService *self = group->service;
  if (ids && account_matches_model(self))
    for (guint i = 0; i < ids->len; i++) {
      GhMessage *shown = gh_conversation_store_lookup_message(self->conversations,
                                                              ids->pdata[i]);
      if (shown && gh_message_is_mls(shown) &&
          g_strcmp0(gh_message_get_group_id(shown), group->gid_hex) == 0)
        gh_message_set_withdrawn(shown, flag);
    }
}

static void
project_withdrawn(GhMlsGroup *group, GPtrArray *withdrawn)
{
  GhMlsService *self = group->service;
  project_withdrawal_flag(group, withdrawn, TRUE);
  /* F5: clear in-memory poll state for withdrawn messages so tallies stay
   * consistent within the session (on restart, rebuild_polls rescans and
   * the withdrawn messages are absent). */
  if (withdrawn)
    for (guint i = 0; i < withdrawn->len; i++) {
      const gchar *rumor_id = withdrawn->pdata[i];
      g_autofree gchar *poll_key = g_strdup_printf("%s:%s", group->gid_hex, rumor_id);
      /* A withdrawn poll: remove the whole projection. */
      if (g_hash_table_remove(self->polls, poll_key))
        continue;
      /* A withdrawn vote: find the poll it targeted and remove the voter
       * by the vote's inner event id.  The voter record stores the
       * vote_event_id set at apply time; scan each poll in this group
       * and remove the matching record.  O(polls × voters) but
       * withdrawals are rare (convergence events). */
      GHashTableIter poll_iter;
      g_hash_table_iter_init(&poll_iter, self->polls);
      const gchar *pk;
      GhMlsPoll *p;
      while (g_hash_table_iter_next(&poll_iter, (gpointer *) &pk, (gpointer *) &p)) {
        if (!g_str_has_prefix(pk, group->gid_hex))
          continue;
        if (gh_mls_poll_remove_voter_by_event_id(p, rumor_id))
          break;   /* a vote belongs to exactly one poll */
      }
    }
}

static EventOutcome
project_held_event(GhMlsGroup *group, const gchar *envelope_id, const gchar *event_json,
                   gint64 created_at, gboolean stored, Held *retry, gboolean awaits_proposal)
{
  /* Before the account joined, nothing can be of a later epoch: it is of
   * one the account never had (the Add Commit that admitted it, say), and
   * is not kept (review N4). One in the join's own second may be either
   * (the Add Commit, or a later epoch's in a fast group): it is kept, but
   * never holds the cursor back (save_cursor()). */
  if (group->floor > 0 && created_at < group->floor)
    return EVENT_OTHER;
  /* Aged out before: held again, silently (remember_junk()). */
  gboolean aged = envelope_id && g_hash_table_contains(group->junk_ids, envelope_id);
  if (!retry)
    hold_event(group, envelope_id, event_json, created_at,
               !aged && !(stored && group->floor > 0 && created_at <= group->floor),
               awaits_proposal);
  else if (awaits_proposal)
    retry->awaits_proposal = TRUE;
  return EVENT_HELD;
}

/* One kind-445 envelope from a group relay: libmarmot's relay path (id and
 * signature first) and, for a chat message, its admission, in one
 * transaction. @retry: the held record when this is a retry (it is not held
 * again here; the caller decides). */
static EventOutcome
process_event(GhMlsGroup *group, const gchar *event_json, const gchar *url, gboolean stored,
              Held *retry)
{
  GhMlsService *self = group->service;
  g_autoptr(GError) error = NULL;
  drop_stale_error(self);
  /* Receive owns the outer transaction, not a nested savepoint. */
  g_return_val_if_fail(gh_store_get_transaction_depth(self->store) == 0, EVENT_OTHER);
  if (!gh_store_begin(self->store, &error)) {
    g_message("Groundhog could not read an encrypted group message: %s", error->message);
    return EVENT_OTHER;
  }
  gint64 created_at = 0;
  NostrEvent *envelope = nostr_event_new();
  g_autofree gchar *envelope_id = NULL;
  if (envelope && nostr_event_deserialize_compact(envelope, event_json, NULL) == 1) {
    created_at = nostr_event_get_created_at(envelope);
    {
      char *raw_id = nostr_event_get_id(envelope); /* malloc'd; nostrc-kdxe */
      envelope_id = raw_id ? g_strdup(raw_id) : NULL;
      free(raw_id);
    }
  }
  if (envelope)
    nostr_event_free(envelope);
  gboolean own_commit = own_pending_commit(group, envelope_id);
  g_autofree gchar *before_commit =
    group->leaving && group->leave_via_admin ? commit_visible_state(self->marmot, &group->gid) : NULL;
  MarmotMessageResult result;
  memset(&result, 0, sizeof result);
  /* nostrc-6njv: until every group relay has answered, an event the account
   * cannot open says nothing final about a contested removal of its leaf:
   * the Commit that beats it may be held by a relay still to answer. */
  MarmotError err = marmot_process_message_ex(self->marmot, event_json,
                                              all_relays_answered(group)
                                                ? 0 : MARMOT_PROCESS_RELAYS_UNSETTLED,
                                              &result);
  gboolean commit = FALSE, held = FALSE, accepted = FALSE, check_final = FALSE, refused = FALSE;
  GhMlsRefusal refusal = GH_MLS_REFUSAL_BROKEN_PROOF;   /* or UNPROVEN: set_refused() */
  gboolean proposal = FALSE, awaits_proposal = FALSE;
  gboolean retained = FALSE;
  gboolean activity_changed = FALSE;
  gint64 activity_expiry = 0;
  /* Messages a member's NIP-09 request deleted here (groundhog/deletion). */
  g_autoptr(GPtrArray) deleted = g_ptr_array_new_with_free_func(g_free);

  if (err == MARMOT_OK && result.type == MARMOT_RESULT_APPLICATION_MESSAGE) {
    gboolean application_visible = TRUE;
    g_autoptr(GError) bad = NULL;
    g_autoptr(GhMessage) message =
      gh_message_new_from_mls(self->account, group->gid_hex, result.app_msg.inner_event_json,
                              &bad);
    /* libmarmot authenticated the author; the model checks it again. */
    if (message && g_strcmp0(gh_message_get_sender(message),
                             result.app_msg.sender_pubkey_hex) != 0)
      g_clear_object(&message);
    if (message) {
      g_autoptr(GhAgentActivityEvent) activity = NULL;
      GhMarmotActivityRoute route = gh_agent_activity_marmot_decode(message, result.app_msg.epoch, &activity);
      if (route == GH_MARMOT_ACTIVITY_LEDGER && account_matches_model(self)) {
        GhMessageDisposition policy;
        if (!gh_conversation_store_classify(self->conversations, message, &policy, &error) ||
            !gh_store_agent_activity_insert_mls(self->store, activity,
              policy == GH_MESSAGE_DROP ? GH_STORE_DISPOSITION_DROP :
              policy == GH_MESSAGE_HIDE_RETAIN ? GH_STORE_DISPOSITION_RETAIN_HIDDEN :
                                                GH_STORE_DISPOSITION_VISIBLE,
              &activity_changed, &error)) {
          g_message("Groundhog could not store encrypted group activity");
          gh_store_rollback(self->store);
          marmot_message_result_free(&result);
          return EVENT_OTHER;
        }
        if (activity_changed && activity->expires_at.present)
          activity_expiry = activity->expires_at.value;
      }
      /* Invalid activity never falls back to chat or loses the ratchet step.
       * Legacy 1200 retains its hidden storage behavior. */
      if (route == GH_MARMOT_ACTIVITY_LEDGER ||
          (route == GH_MARMOT_ACTIVITY_IGNORE && gh_message_get_kind(message) != GH_AGENT_STREAM_START_KIND) ||
          (route == GH_MARMOT_ACTIVITY_LEGACY &&
           !gh_agent_event_is_visible(gh_message_get_kind(message), gh_message_get_content(message))))
        g_clear_object(&message);
    }
    /* Kind 9 (including complete stream finals and incomplete stream-ish
     * tags) is an ordinary chat message. The 1200–1202 agent inner kinds
     * are stored by the same authenticated path; only kind 9 has files. */
    if (message && gh_message_get_kind(message) == GH_MESSAGE_MLS_KIND)
      gh_mls_imeta_describe(message, group->gid_hex, TRUE, result.app_msg.epoch);
    if (message && account_matches_model(self)) {
      if (url)
        gh_message_add_relay(message, url);
      GhConversationAddResult added =
        gh_conversation_store_admit(self->conversations, message, envelope_id, &error);
      application_visible = added != GH_CONVERSATION_ADD_HIDDEN;
      if (added == GH_CONVERSATION_ADD_FAILED || added == GH_CONVERSATION_ADD_REJECTED) {
        /* Not stored: nothing of it may be (its ratchet step included). */
        g_message("Groundhog could not store an encrypted group message: %s",
                  error ? error->message : "refused");
        gh_store_rollback(self->store);
        marmot_message_result_free(&result);
        return EVENT_OTHER;
      }
    }
    if (message && application_visible)
      project_received_poll(group, message);
    /* W26 slice B (nostrc-191r): kind-7 reaction or kind-5 deletion.
     * The inner event is an unsigned rumor: parse it to check its kind,
     * and route to the reaction store when present. */
    if (!message && result.app_msg.inner_event_json) {
      NostrEvent *inner = nostr_event_new();
      if (inner && nostr_event_deserialize_unsigned(inner, result.app_msg.inner_event_json,
                                                     NULL) == NOSTR_EVENT_VALIDATION_OK) {
        int inner_kind = nostr_event_get_kind(inner);
        if (inner_kind == 7 && self->reactions) {
          g_autoptr(GhReaction) reaction =
            parse_group_reaction(inner, result.app_msg.sender_pubkey_hex, group->room_id);
          if (reaction)
            gh_reaction_store_admit(self->reactions, reaction, NULL);
        } else if (inner_kind == 5 && result.app_msg.sender_pubkey_hex) {
          /* NIP-09 deletion: each e-tag names a reaction or a message.
           * W26 slice B review fix (F3): only its author may delete it,
           * and only in this group (groundhog/deletion); one not here yet
           * is kept for when it comes (nostrc-419wf). */
          NostrTags *tags = (NostrTags *)nostr_event_get_tags(inner);
          if (tags) {
            for (size_t ti = 0; ti < nostr_tags_size(tags); ti++) {
              NostrTag *tag = nostr_tags_get(tags, ti);
              if (tag && g_strcmp0(nostr_tag_get_key(tag), "e") == 0 &&
                  nostr_tag_get_value(tag)) {
                const gchar *rid = nostr_tag_get_value(tag);
                if (self->reactions)
                  gh_reaction_store_delete_event(self->reactions, rid,
                                                 result.app_msg.sender_pubkey_hex,
                                                 group->room_id, NULL);
                gboolean gone = FALSE;
                g_autoptr(GError) delete_error = NULL;
                if (!gh_store_delete_message(self->store, GH_STORE_BACKEND_MLS, group->gid_hex,
                                             rid, result.app_msg.sender_pubkey_hex, &gone,
                                             &delete_error))
                  g_message("Groundhog could not honour a group deletion request: %s",
                            delete_error->message);
                else if (gone)
                  g_ptr_array_add(deleted, g_strdup(rid));
              }
            }
          }
        }
      }
      if (inner)
        nostr_event_free(inner);
    }
    accepted = TRUE;
    /* W24b slice H re-review R4: a member's message of the epoch a refused
     * Commit would have ended, dated after that Commit, says the member did
     * not follow it either. */
    if (group->refused_json && result.app_msg.sender_pubkey_hex &&
        result.app_msg.epoch == group->epoch && created_at > group->refused_at &&
        g_strcmp0(result.app_msg.sender_pubkey_hex, self->account) != 0)
      g_hash_table_add(group->refusal_witnesses, g_strdup(result.app_msg.sender_pubkey_hex));
  } else if (err == MARMOT_OK && result.type == MARMOT_RESULT_COMMIT) {
    commit = accepted = TRUE;
    /* Only an admin's state-empty Commit can count as an ignored Remove.
     * An Add (including another device of an existing account), metadata,
     * admin or routing change shows useful work, not a leave miss. */
    if (group->leaving && group->leave_via_admin && before_commit &&
        result.commit.committer_pubkey_hex && result.commit.departed_count == 0 &&
        g_strv_contains((const gchar *const *)group->admins, result.commit.committer_pubkey_hex)) {
      g_autofree gchar *after_commit = commit_visible_state(self->marmot, &group->gid);
      if (after_commit && g_str_equal(before_commit, after_commit))
        group->leave_admin_commit = TRUE;
    }
    project_received_commit(group, &result, own_commit, TRUE);
  } else if (err == MARMOT_OK && result.type == MARMOT_RESULT_PROPOSAL) {
    /* nostrc-2um6: a member's standalone proposal, which libmarmot keeps for
     * the Commit that references it; a leave is committed after a delay. */
    proposal = accepted = TRUE;
    if (result.proposal.leave && result.proposal.sender_pubkey_hex)
      g_hash_table_add(group->leavers, g_strdup(result.proposal.sender_pubkey_hex));
  } else if (err == MARMOT_ERR_KEY_PACKAGE_IDENTITY && group->active) {
    /* An authenticated admin Commit libmarmot will never apply: it adds a
     * member whose proof is forged, or (the account requiring proofs) has
     * none (nostrc-prrl). It is not something to wait for. */
    refused = TRUE;
  } else if (err == MARMOT_ERR_COMMIT_REFUSED && group->active) {
    /* An adopted group's admin's Commit libmarmot refuses for good: one it
     * cannot follow as MDK does (a disband, say) or one breaking the
     * group's rules (W24b slice H review L2). A non-admin's junk keeps its
     * own error and marks nothing. */
    refused = TRUE;
    refusal = GH_MLS_REFUSAL_UNFOLLOWABLE;
  } else if (err == MARMOT_ERR_COMMIT_RETAINED) {
    /* nostrc-w1m0 (W25 review H2): a valid Commit retained as a losing
     * candidate. It is processed (the cursor may pass it) and the group is
     * unchanged, but its state's exporter secret may open held events. */
    accepted = retained = TRUE;
  } else if (err == MARMOT_ERR_RESOURCE_REFUSED) {
    /* W25 review H1: a losing Commit libmarmot has no room to retain now.
     * Not invalid: held and offered again with every retry, until it is
     * retained or stale (transports/nostr.md "resource_refused"). */
    held = group->active;
  } else if (err == MARMOT_ERR_NIP44) {
    /* A later epoch's (or not for us): wait for the Commit that opens it. */
    held = group->active;   /* an ended group holds nothing (review N5) */
  } else if (err == MARMOT_ERR_PROPOSAL_UNKNOWN) {
    /* nostrc-2um6 review H1: a Commit citing a proposal not received yet
     * (one second, relay order): kept, and offered again when a proposal
     * arrives; meanwhile no departure Commit of ours competes with it. */
    held = awaits_proposal = group->active;
  } else if (err == MARMOT_ERR_USE_AFTER_EVICTION && listening(group)) {
    /* Removed by a Commit that may still lose: nothing but that epoch's
     * Commits is read. libmarmot counts the later-epoch events it cannot
     * open and makes the removal final after a few (W22 review B2): then
     * the group stops listening. The cursor does not move while the group
     * is ended (nothing is accepted), and is not pinned either: once
     * final, nothing is fetched again. */
    check_final = TRUE;
  } else if (err != MARMOT_OK) {
    g_debug("Groundhog skipped an encrypted group event: %s", marmot_error_string(err));
  }
  /* nostrc-w1m0: libmarmot made another branch of the group canonical while
   * processing this event -- a competing Commit, or a message witnessing a
   * competing branch: the group changed as after a Commit. */
  g_autoptr(GPtrArray) withdrawn = NULL;
  g_autoptr(GPtrArray) restored = NULL;
  gboolean recovered = err == MARMOT_OK && result.convergence.branch_recovered;
  if (recovered) {
    commit = TRUE;
    if (!write_message_convergence(self->store, self->storage, group->gid_hex, &result,
                                   &withdrawn, &restored, &error)) {
      g_message("Groundhog could not store group message convergence: %s", error->message);
      gh_store_rollback(self->store);
      marmot_message_result_free(&result);
      return EVENT_OTHER;
    }
  }
  if (commit && !gh_mls_commit_store_departures(self->store, self->marmot, self->storage,
                                               group->gid_hex, &result, created_at, &error)) {
    g_message("Groundhog could not store an encrypted-group departure: %s", error->message);
    gh_store_rollback(self->store);
    marmot_message_result_free(&result);
    return EVENT_OTHER;
  }
  marmot_message_result_free(&result);
  /* libmarmot rolled a failed operation back itself; its deliberate
   * outcomes (a deferred competing Commit) are kept. */
  if (!gh_store_commit(self->store, &error)) {
    g_message("Groundhog could not store an encrypted group event: %s", error->message);
    return EVENT_OTHER;
  }
  if (activity_expiry)
    gh_store_note_committed_expiry(self->store, activity_expiry);
  if ((activity_changed || (withdrawn && withdrawn->len)) && account_matches_model(self)) {
    g_autofree gchar *room = gh_message_mls_room_id(group->gid_hex);
    gh_agent_activity_model_invalidate(gh_conversation_store_get_activity(self->conversations), room);
  }
  /* The deleted text leaves the WAL now, as after Delete for Me. */
  if (deleted->len > 0 && gh_store_get_transaction_depth(self->store) == 0)
    (void)gh_store_checkpoint(self->store, NULL);
  for (guint i = 0; i < deleted->len && account_matches_model(self); i++)
    gh_conversation_store_remove_message(self->conversations, deleted->pdata[i]);
  if (refused) {
    set_refused(group, event_json, refusal);
    return EVENT_OTHER;
  }
  /* Every other member refused it too: the group never moved past it, and
   * nothing is left to fetch again behind it (re-review R4). */
  if (group->refused_json && refused_by_everyone(group))
    set_refused(group, NULL, GH_MLS_REFUSAL_NONE);
  if (check_final) {
    bool removed = false, final = false;
    if (marmot_get_group_removal(self->marmot, &group->gid, &removed, NULL, NULL, &final) ==
          MARMOT_OK && removed && final)
      group_refresh(group);   /* final: the subscription closes */
    return EVENT_OTHER;
  }
  if (held)
    return project_held_event(group, envelope_id, event_json, created_at, stored, retry,
                              awaits_proposal);
  if (!accepted)
    return EVENT_OTHER;   /* rejected, duplicate, own echo: no clock of ours */
  /* Only what libmarmot accepted and the store kept moves the cursor, and
   * never past now (review B1, N6), and only while every group relay has
   * answered (a relay that failed may hold what the others lack). */
  gint64 bounded = MIN(created_at, now_s(self));
  group->newest = MAX(group->newest, bounded);
  if (group->read == GH_MLS_READ_LIVE && all_relays_answered(group))
    save_cursor(group, bounded);
  project_withdrawn(group, withdrawn);
  project_withdrawal_flag(group, restored, FALSE);
  if (commit) {
    g_autofree gchar *name_before = recovered ? g_strdup(group->name) : NULL;
    g_auto(GStrv) members_before = recovered ? g_strdupv(group->members) : NULL;
    g_auto(GStrv) admins_before = recovered ? g_strdupv(group->admins) : NULL;
    g_object_ref(group);
    after_commit(group);
    if (recovered)
      g_signal_emit(group, group_signals[GROUP_SIGNAL_CONFLICT_RESOLVED], 0,
                    withdrawn ? withdrawn->len : 0u,
                    undone_since(group, name_before, members_before, admins_before));
    g_object_unref(group);
  } else if (retained) {
    retry_held_retained(group, retry == NULL);
  } else if (proposal) {
    /* A held Commit may have waited for this proposal (review H1). */
    retry_held(group);
    departures_schedule(group);
  }
  return EVENT_ACCEPTED;
}

#ifdef GH_MLS_TEST_HOOKS
gboolean
gh_mls_service_test_receive_event(GhMlsGroup *group, const gchar *json)
{
  return process_event(group, json, NULL, FALSE, NULL) == EVENT_ACCEPTED;
}
#endif

static gint
stored_older_first(gconstpointer a, gconstpointer b)
{
  const Stored *x = a, *y = b;
  if (x->created_at != y->created_at)
    return x->created_at < y->created_at ? -1 : 1;
  gint order = compare_event_order(&x->order, &y->order);
  if (order) return order;
  /* No decryptable sender data yet: preserve the legacy fallback. */
  return x->seq > y->seq ? -1 : x->seq < y->seq;
}

static gint
stored_sender_order(gconstpointer a, gconstpointer b)
{
  const Stored *x = a, *y = b;
  return compare_event_order(&x->order, &y->order);
}

static GList *
sort_backfill(GList *events)
{
  events = g_list_sort(events, stored_older_first);
  /* Dates on a late relay's envelopes are not sender order. Reorder
   * inspectable application segments, but keep each unknown (possibly a
   * Commit) as a temporal barrier. In particular a post-refusal message
   * must not move before the refused Commit replay it can clear. */
  for (GList *l = events; l;) {
    if (!((Stored *)l->data)->order.known) {
      l = l->next;
      continue;
    }
    GList *end = l;
    while (end->next && ((Stored *)end->next->data)->order.known)
      end = end->next;
    GList *before = l->prev, *after = end->next;
    if (end != l) {
      l->prev = NULL;
      end->next = NULL;
      GList *sorted = g_list_sort(l, stored_sender_order);
      if (before)
        before->next = sorted;
      else
        events = sorted;
      sorted->prev = before;
      GList *tail = g_list_last(sorted);
      tail->next = after;
      if (after)
        after->prev = tail;
    }
    l = after;
  }
  return events;
}

/* A Commit can open an epoch split between held events already attempted and
 * backfill not attempted yet. Neither queue may run ahead of the other: move
 * held records (keeping their retry/proposal metadata) into the same sorted set. */
static GList *
join_held_backfill(GhMlsGroup *group, GList *mine)
{
  g_autoptr(GHashTable) ids = g_hash_table_new(g_str_hash, g_str_equal);
  for (GList *l = mine; l; l = l->next) {
    Stored *stored = l->data;
    if (stored->id) g_hash_table_insert(ids, stored->id, stored);
  }
  Held *held;
  while ((held = g_queue_pop_head(&group->held))) {
    g_hash_table_remove(group->held_ids, held->id);
    Stored *duplicate = g_hash_table_lookup(ids, held->id);
    if (duplicate) {
      /* A reconnect fetched an event already held. Keep its retry metadata,
       * not two records that could both re-enter the held queue. */
      if (duplicate->retry) held_free(held);
      else duplicate->retry = held;
      continue;
    }
    Stored *stored = g_new0(Stored, 1);
    stored->json = g_strdup(held->json);
    stored->id = g_strdup(held->id);
    stored->created_at = held->created_at;
    stored->order = held->order;
    stored->seq = group->backfill_seq++;
    stored->retry = held;
    mine = g_list_prepend(mine, stored);
    g_hash_table_insert(ids, stored->id, stored);
  }
  return mine;
}

/* Relays answer newest first, and libmarmot keeps only a few skipped
 * message keys per sender (MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS): a
 * backlog of more than that from one sender, applied newest first, would
 * leave the older messages undecryptable for good. Backfill is therefore
 * stored and applied oldest first, as the held queue is (nostrc-cpwf).
 *
 * Across relays (review B3): the scope deduplicates by id for all group
 * relays at once, so each event arrives under whichever relay sent it
 * first, and one relay's share of a backlog has arbitrary gaps. What is
 * stored is applied as one set, from every relay, and only once no relay is
 * still delivering a backfill round (group->backfilling): a relay may hold
 * older events the others lack, and applying the rest first would push the
 * ratchet past them. A relay that has sent nothing yet holds nothing up,
 * and one that went silent holds it only for the quiet period
 * (backfill_quiet()). */
static gboolean submit_backfill_read(GhMlsGroup *group, Stored *stored, GList *remaining);

static void drain_backfill(GhMlsGroup *group, GList *mine);

static void
order_backfill(GhMlsGroup *group, GList *events)
{
  if (submit_order_read(group, events, NULL))
    return;
  for (GList *l = gh_store_has_worker(group->service->store) ? NULL : events; l; l = l->next) {
    Stored *stored = l->data;
    inspect_event_order(group, stored->json, &stored->order);
  }
  drain_backfill(group, sort_backfill(events));
}

static void
backfill_return_held(GhMlsGroup *group, Stored *stored)
{
  if (!stored->retry || g_hash_table_contains(group->held_ids, stored->retry->id))
    return;
  Held *held = g_steal_pointer(&stored->retry);
  g_queue_push_tail(&group->held, held);
  g_hash_table_add(group->held_ids, held->id);
}

static void
backfill_apply_legacy(GhMlsGroup *group, Stored *stored)
{
  EventOutcome outcome = process_event(group, stored->json, stored->url, stored->stored,
                                       stored->retry);
  if (outcome == EVENT_HELD)
    backfill_return_held(group, stored);
}

static void
drain_backfill(GhMlsGroup *group, GList *mine)
{
  while (mine) {
    Stored *stored = mine->data;
    mine = g_list_delete_link(mine, mine);
    guint64 revision = group->order_revision;
    if (listening(group)) {
      if (submit_backfill_read(group, stored, mine))
        return;
      if (gh_store_has_worker(group->service->store))
        backfill_return_held(group, stored);
      else
        backfill_apply_legacy(group, stored);
    }
    stored_free(stored);
    if (revision != group->order_revision) {
      order_backfill(group, join_held_backfill(group, mine));
      return;
    }
  }
  group->backfill_draining--;
  if (!group->backfill_draining && group->retry_again)
    retry_held(group);
  g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_UNREADABLE]);
  sync_decrypt_pending(group);
}

static void
flush_backfill(GhMlsGroup *group)
{
  GList *mine = group->backfill.head;
  g_queue_init(&group->backfill);
  g_hash_table_remove_all(group->backfill_ids);
  group->backfill_bytes = 0;
  group->backfill_draining++;
  mine = join_held_backfill(group, mine);
  /* A Commit may change the subscription meanwhile. An asynchronous
   * continuation takes its own reference before returning. */
  g_autoptr(GhMlsGroup) keep = g_object_ref(group);
  order_backfill(group, mine);
}

/* history-incomplete: some relay of this subscription ended its backfill
 * incomplete (settled 4): paging failed, ran out, or the store was full. */
static void
update_history_incomplete(GhMlsGroup *group)
{
  gboolean incomplete = FALSE;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, group->settled);
  while (g_hash_table_iter_next(&iter, NULL, &value))
    incomplete |= GPOINTER_TO_INT(value) == 4;
  if (incomplete == group->history_incomplete)
    return;
  group->history_incomplete = incomplete;
  g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_HISTORY_INCOMPLETE]);
}

/* The store is full (review B4): a relay ignoring limit, a page that never
 * ends, or live traffic during a long backfill. Every relay still delivering
 * a backfill round stops paging and counts as answered-incomplete (the
 * cursor holds, history-incomplete), and what is stored is applied oldest
 * first; later events of those connections are applied as they come. What
 * is stored is the newest part of the backlog (relays answer newest first),
 * so a sender's older messages may then lie outside libmarmot's window and
 * stay unreadable although they are fetched again. The bound is what one
 * honest paging round can deliver: reaching it means a relay ignoring its
 * limits, or a backlog beyond the page budget. */
static void
give_up_backfill(GhMlsGroup *group)
{
  GHashTableIter iter;
  gpointer url;
  g_hash_table_iter_init(&iter, group->backfilling);
  while (g_hash_table_iter_next(&iter, &url, NULL)) {
    GhRelayScope *scope = g_hash_table_lookup(group->url_scope, url);
    if (scope)
      gh_relay_scope_end_backfill(scope, url);
    g_hash_table_insert(group->settled, g_strdup(url), GINT_TO_POINTER(4));
  }
  g_hash_table_remove_all(group->backfilling);
  update_history_incomplete(group);
  if (current_relays_settled(group))
    group_set_read(group, GH_MLS_READ_LIVE);
  flush_backfill(group);
}

static void
backfill_full(GhMlsGroup *group)
{
  g_message("Groundhog stopped reading an encrypted group's history after %u events: it keeps "
            "no more at once; the group's read cursor stays where it was",
            g_queue_get_length(&group->backfill));
  give_up_backfill(group);
}

/* Final review N1: a relay that delivered some of a backfill round and then
 * went silent (a page or the live REQ never answered: a relay dropping REQs
 * over a limit without CLOSED, a hung query, on purpose) would hold every
 * stored and live event of the group for good, since the scope has no
 * timeouts. Once every relay still holding the flush has been silent for
 * the quiet period -- so any relay still delivering is waited for, and a
 * silent one is given up only when the others have finished -- they are
 * given up as backfill_full() does: end_backfill, answered-incomplete
 * (cursor held, history-incomplete), the store applied. Nothing is closed:
 * their subscriptions stay open and later events are applied live. Only the
 * local wait for ordering is bounded. */
static gboolean
backfill_quiet(gpointer data)
{
  GhMlsGroup *group = data;
  group->quiet_source = 0;
  if (g_hash_table_size(group->backfilling) == 0)
    return G_SOURCE_REMOVE;
  gint64 now = g_get_monotonic_time(), last = G_MININT64;
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, group->backfilling);
  while (g_hash_table_iter_next(&iter, NULL, &value))
    last = MAX(last, *(gint64 *)value);
  gint64 quiet = group->service->backfill_quiet_us;
  if (now - last < quiet) {    /* someone is still delivering: wait for them */
    group->quiet_source = g_timeout_add(MAX((quiet - (now - last)) / 1000, 1), backfill_quiet,
                                        group);
    return G_SOURCE_REMOVE;
  }
  g_message("Groundhog stopped waiting for a group relay that went silent during the group's "
            "history; the group's read cursor stays where it was");
  g_object_ref(group);
  give_up_backfill(group);
  g_object_unref(group);
  return G_SOURCE_REMOVE;
}

/* @url delivered a backfill event now: it holds the flush, for a while. */
static void
touch_backfilling(GhMlsGroup *group, const gchar *url)
{
  gint64 *last = g_hash_table_lookup(group->backfilling, url);
  if (!last) {
    last = g_new(gint64, 1);
    g_hash_table_insert(group->backfilling, g_strdup(url), last);
  }
  *last = g_get_monotonic_time();
  if (!group->quiet_source)
    group->quiet_source = g_timeout_add(MAX(group->service->backfill_quiet_us / 1000, 1),
                                        backfill_quiet, group);
}

static void
keep_backfill(GhMlsGroup *group, const GhRelayUpdate *update)
{
  if (update->event_id && g_hash_table_contains(group->backfill_ids, update->event_id))
    return;
  if (update->event_id)
    g_hash_table_add(group->backfill_ids, g_strdup(update->event_id));
  Stored *stored = g_new0(Stored, 1);
  stored->json = g_strdup(update->event_json);
  stored->id = g_strdup(update->event_id);
  stored->url = g_strdup(update->url);
  stored->created_at = G_MAXINT64;
  stored->seq = group->backfill_seq++;
  stored->stored = update->stored;   /* a stored answer, not live traffic (review N4) */
  NostrEvent *event = nostr_event_new();
  if (event && nostr_event_deserialize_compact(event, update->event_json, NULL) == 1)
    stored->created_at = nostr_event_get_created_at(event);
  if (event)
    nostr_event_free(event);
  g_queue_push_tail(&group->backfill, stored);
  group->backfill_bytes += strlen(stored->json) + 1;
  GhMlsService *self = group->service;
  if (g_queue_get_length(&group->backfill) >= self->max_backfill_events ||
      group->backfill_bytes >= self->max_backfill_bytes)
    backfill_full(group);
}

static gboolean
resubscribe_idle(gpointer data)
{
  GhMlsGroup *group = data;
  if (group->scopes->len > 0)
    group_subscribe(group);
  g_object_unref(group);
  return G_SOURCE_REMOVE;
}

/* Review L2: a relay read only for an earlier address failed. One that
 * fails GH_MLS_SERVICE_EARLIER_RELAY_FAILURES times in a row -- an admin
 * usually drops a relay because it is dead -- is read no more; its late
 * events are lost with it. Re-subscribed from an idle: we are inside its
 * scope's callback. */
static void
earlier_relay_failed(GhMlsGroup *group, const gchar *url)
{
  guint n = GPOINTER_TO_UINT(g_hash_table_lookup(group->earlier_failures, url)) + 1;
  g_hash_table_insert(group->earlier_failures, g_strdup(url), GUINT_TO_POINTER(n));
  if (n < GH_MLS_SERVICE_EARLIER_RELAY_FAILURES)
    return;
  g_hash_table_remove(group->earlier_failures, url);
  gboolean changed = FALSE;
  for (guint i = group->addresses->len; i-- > 0;) {
    Address *a = g_ptr_array_index(group->addresses, i);
    if (!strv_has((const gchar *const *)a->relays, url))
      continue;
    GPtrArray *rest = g_ptr_array_new();
    for (guint k = 0; a->relays[k]; k++)
      if (!g_str_equal(a->relays[k], url))
        g_ptr_array_add(rest, g_strdup(a->relays[k]));
    g_strfreev(a->relays);
    a->relays = sorted_strv(rest);
    if (!a->relays[0])
      g_ptr_array_remove_index(group->addresses, i);
    changed = TRUE;
  }
  if (!changed)
    return;
  g_message("Groundhog stopped reading a relay an encrypted group left: it kept failing");
  routing_save(group);
  g_strfreev(group->read_relays);
  group->read_relays = read_relays_of(group);
  g_idle_add(resubscribe_idle, g_object_ref(group));
}

static void on_group_update(GhRelayScope *, const GhRelayUpdate *, gpointer);
static void apply_group_update(GhRelayScope *, const GhRelayUpdate *, GhMlsGroup *, gboolean);
static gboolean upgrade_permissive(void);

typedef struct {
  GWeakRef service;
  GhMlsGroup *group;          /* owner context only */
  GhRelayScope *scope;       /* owner context only */
  GhConversationAdmission *admission;
  gchar *id, *json, *url;
  MarmotConfig config;
  guint64 generation, epoch;
  gboolean recheck_started, check_visible;
  gboolean relays_settled, checking_durability, durable, stored;
  gint64 created_at;
  gboolean persisted;
  gboolean own_commit;
  gboolean committed_epoch;
  gboolean proposal;
  gboolean deferred, waits_for_proposal;
  gboolean retained;
  gboolean active;
  gboolean leaving_via_admin, ignored_leave;
  gboolean removal_checked, removal_final;
  GhMlsRefusal refusal;
  gchar *proposal_leaver;
  EpochSnapshot snapshot;
  gchar *origin_key;
  GPtrArray *device_evidence;
  gboolean devices_loaded, proposal_ready;
  MarmotMessageResult commit;
  guint64 result_epoch;
  GPtrArray *withdrawn, *restored;
  GPtrArray *addresses;
  GStrv relays;
  gint64 cursor, floor, refused_at;
  gchar *witness;
  gboolean activity_changed;
  gint64 activity_expiry;
  GhReactionStore *reactions; /* owner context only; captures the original projection */
  gchar *room_id;
  GhReaction *reaction;
  GStrv deletion_targets;
  GPtrArray *deleted_messages;
  gchar *deletion_sender;
  Stored *backfill;
  GList *remaining;
  Held *held;
  HeldPass *held_pass;
  gboolean retry_before;
  guint64 order_revision;
} MlsLiveRead;

static void
mls_live_read_clear(gpointer data)
{
  MlsLiveRead *read = data;
  g_weak_ref_clear(&read->service);
  g_object_unref(read->group);
  gh_relay_scope_unref(read->scope);
  gh_conversation_admission_free(read->admission);
  g_free(read->id);
  g_free(read->json);
  g_free(read->url);
  if (read->backfill)
    stored_free(read->backfill);
  g_list_free_full(read->remaining, stored_free);
  if (read->held)
    held_free(read->held);
  if (read->held_pass) {
    g_list_free_full(read->held_pass->pending, held_free);
    g_free(read->held_pass);
  }
  if (read->committed_epoch)
    marmot_message_result_free(&read->commit);
  g_clear_object(&read->reactions);
  g_clear_object(&read->reaction);
  g_clear_pointer(&read->deleted_messages, g_ptr_array_unref);
  g_strfreev(read->deletion_targets);
  g_free(read->deletion_sender);
  g_free(read->proposal_leaver);
  g_free(read->witness);
  g_clear_pointer(&read->withdrawn, g_ptr_array_unref);
  g_clear_pointer(&read->restored, g_ptr_array_unref);
  g_clear_pointer(&read->addresses, g_ptr_array_unref);
  g_strfreev(read->relays);
  g_free(read->room_id);
  g_free(read->origin_key);
  g_clear_pointer(&read->device_evidence, g_ptr_array_unref);
  epoch_snapshot_clear(&read->snapshot);
}

static void
mls_live_read_unref(gpointer data)
{
  g_atomic_rc_box_release_full(data, mls_live_read_clear);
}

static gboolean
write_current_application(GhStore *store, MlsLiveRead *read, guint64 epoch, GError **error)
{
  GhConversationAdmission *a = read->admission;
  g_autoptr(GhAgentActivityEvent) activity = NULL;
  GhMarmotActivityRoute route = gh_agent_activity_marmot_decode(a->message, epoch, &activity);
  gint kind = gh_message_get_kind(a->message);
  if (route == GH_MARMOT_ACTIVITY_LEDGER) {
    if (!gh_conversation_admission_classify(a, error) ||
        !gh_store_agent_activity_insert_mls(store, activity,
          a->disposition == GH_MESSAGE_DROP ? GH_STORE_DISPOSITION_DROP :
          a->disposition == GH_MESSAGE_HIDE_RETAIN ? GH_STORE_DISPOSITION_RETAIN_HIDDEN :
                                                    GH_STORE_DISPOSITION_VISIBLE,
          &read->activity_changed, error))
      return FALSE;
    if (read->activity_changed && activity->expires_at.present)
      read->activity_expiry = activity->expires_at.value;
    g_clear_object(&a->message);
  } else if ((route == GH_MARMOT_ACTIVITY_IGNORE && kind != GH_AGENT_STREAM_START_KIND) ||
             (route == GH_MARMOT_ACTIVITY_LEGACY &&
              !gh_agent_event_is_visible(kind, gh_message_get_content(a->message)))) {
    g_clear_object(&a->message);
  } else {
    if (kind == GH_MESSAGE_MLS_KIND)
      gh_mls_imeta_describe(a->message, read->id, TRUE, epoch);
    if (read->url)
      gh_message_add_relay(a->message, read->url);
    if (!gh_conversation_admission_classify(a, error) ||
        !gh_store_mls_admit_message(store, a->message, a->wrap_id, a->disposition, &a->commit, error))
      return FALSE;
  }
  return !g_cancellable_set_error_if_cancelled(a->cancellable, error);
}

/* Control rumors aren't GhMessages. A valid kind 5 or 7 still advances
 * the ratchet even if it has no actionable tags. Storage failure rolls
 * back both the edit and the envelope receipt, allowing relay replay. */
static gboolean
write_application_edit(GhStore *store, MlsLiveRead *read, const gchar *json,
                       const gchar *sender, GError **error)
{
  if (!json || !sender)
    return TRUE;
  NostrEvent *inner = nostr_event_new();
  if (!inner)
    return TRUE;
  gboolean ok = TRUE;
  if (nostr_event_deserialize_unsigned(inner, json, NULL) != NOSTR_EVENT_VALIDATION_OK)
    goto out;
  gint kind = nostr_event_get_kind(inner);
  if (kind != 5 && kind != 7)
    goto out;
  read->persisted = TRUE;
  if (kind == 7 && read->reactions) {
    g_autoptr(GhReaction) reaction = parse_group_reaction(inner, sender, read->room_id);
    gboolean publish = FALSE;
    if (reaction)
      ok = gh_store_reactions_write_wrap(store, reaction, NULL, &publish, error);
    if (ok && publish)
      read->reaction = g_steal_pointer(&reaction);
  } else if (kind == 5) {
    g_autoptr(GStrvBuilder) targets = g_strv_builder_new();
    read->deleted_messages = g_ptr_array_new_with_free_func(g_free);
    read->deletion_sender = g_strdup(sender);
    NostrTags *tags = nostr_event_get_tags(inner);
    for (size_t i = 0; ok && tags && i < nostr_tags_size(tags); i++) {
      NostrTag *tag = nostr_tags_get(tags, i);
      const gchar *id = tag && g_strcmp0(nostr_tag_get_key(tag), "e") == 0
        ? nostr_tag_get_value(tag) : NULL;
      /* Invalid event references must not prevent later valid traffic. */
      if (!id || strlen(id) != 64 || strspn(id, "0123456789abcdef") != 64)
        continue;
      gboolean gone = FALSE;
      ok = (!read->reactions ||
            gh_store_reactions_persist_deletion(store, id, sender, read->room_id, error)) &&
        gh_store_delete_message(store, GH_STORE_BACKEND_MLS, read->id, id, sender, &gone, error);
      if (ok)
        g_strv_builder_add(targets, id);
      if (gone)
        g_ptr_array_add(read->deleted_messages, g_strdup(id));
    }
    read->deletion_targets = g_strv_builder_end(targets);
  }
  ok = ok && !g_cancellable_set_error_if_cancelled(read->admission->cancellable, error);
out:
  nostr_event_free(inner);
  return ok;
}

static gboolean
write_receive_transition(GhStore *store, Marmot *engine, MarmotStorage *storage,
                         const MarmotGroupId *gid, MlsLiveRead *read,
                         const MarmotMessageResult *result, GError **error)
{
  if (result->convergence.branch_recovered &&
      !write_message_convergence(store, storage, read->id, result, &read->withdrawn,
                                 &read->restored, error))
    return FALSE;
  if (result->type == MARMOT_RESULT_COMMIT && result->commit.routing_changed) {
    g_autofree gchar *previous = NULL;
    if (!gh_store_mls_routing_load(store, read->id, &previous, error))
      return FALSE;
    g_autoptr(GPtrArray) addresses = g_ptr_array_new_with_free_func(address_free);
    addresses_parse(addresses, previous);
    if (routing_retire_into(engine, gid, read->relays, addresses, read->epoch, read->cursor,
                            read->floor, gh_clock_get_unix(gh_store_get_clock(store)), result)) {
      g_autofree gchar *record = addresses_serialize(addresses);
      if (!gh_store_mls_routing_save(store, read->id, record, error))
        return FALSE;
      read->addresses = g_steal_pointer(&addresses);
    } else {
      GError *cause = gh_store_marmot_take_error(storage);
      if (cause) {
        g_propagate_error(error, cause);
        return FALSE;
      }
    }
  }
  return gh_mls_commit_store_departures(store, engine, storage, read->id, result,
                                       read->created_at, error);
}

static Marmot *
worker_marmot_new(GhStore *store, const MarmotConfig *config, MarmotStorage **out_storage,
                  GError **error)
{
  MarmotStorage *storage = gh_store_marmot_new(store, error);
  if (!storage)
    return NULL;
  MarmotError (*prune)(void *, uint64_t, size_t *) = storage->prune_expired_snapshots;
  storage->prune_expired_snapshots = NULL;
  Marmot *engine = marmot_new_with_config(storage, config);
  storage->prune_expired_snapshots = prune;
  if (!engine) {
    marmot_storage_free(storage);
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not open MLS worker storage");
    return NULL;
  }
  *out_storage = storage;  /* borrowed from the transient engine */
  return engine;
}

static gboolean
write_live_mls_message(GhStore *store, gpointer data, GError **error)
{
  MlsLiveRead *read = data;
  GhConversationAdmission *a = read->admission;
  if (g_cancellable_set_error_if_cancelled(a->cancellable, error))
    return FALSE;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &read->config, &storage, error);
  if (!engine)
    return FALSE;
  MarmotGroupId gid = { 0 };
  gboolean ok = TRUE;
  gboolean valid_gid = gid_from_hex(read->id, &gid);
  if (valid_gid) {
    if (!gh_store_begin(store, error)) {
      ok = FALSE;
    } else {
      char *pending = NULL;
      MarmotError status = marmot_get_pending_commit(engine, &gid, &pending, NULL);
      if (status == MARMOT_OK && pending) {
        g_autofree gchar *id = event_id_of(pending);
        read->own_commit = id && g_strcmp0(id, a->wrap_id) == 0;
      }
      free(pending);
      if (status != MARMOT_OK) {
        GError *cause = gh_store_marmot_take_error(storage);
        if (cause)
          g_propagate_error(error, cause);
        else
          g_set_error(error, GH_MLS_COMMIT_ERROR, status, "Reading a pending MLS Commit: %s",
                      marmot_error_string(status));
        gh_store_rollback(store);
        ok = FALSE;
        goto done;
      }
      g_autofree gchar *before = read->leaving_via_admin ? commit_visible_state(engine, &gid) : NULL;
      MarmotMessageResult result = { 0 };
      MarmotError rc = marmot_process_message_ex(engine, read->json,
        read->relays_settled ? 0 : MARMOT_PROCESS_RELAYS_UNSETTLED, &result);
      g_autoptr(GError) cause = rc == MARMOT_OK ? NULL : gh_store_marmot_take_error(storage);
      if (rc == MARMOT_OK && result.type == MARMOT_RESULT_APPLICATION_MESSAGE) {
        /* Even a valid application with no displayable GhMessage consumed
         * a ratchet key. Commit it without falling back to the owner store. */
        read->persisted = TRUE;
        if (read->refused_at && result.app_msg.epoch == read->epoch &&
            read->created_at > read->refused_at &&
            g_strcmp0(result.app_msg.sender_pubkey_hex, gh_store_get_account_pubkey(store)) != 0)
          read->witness = g_strdup(result.app_msg.sender_pubkey_hex);
        a->message = gh_message_new_from_mls(gh_store_get_account_pubkey(store), read->id,
                                             result.app_msg.inner_event_json, NULL);
        if (a->message &&
            g_strcmp0(gh_message_get_sender(a->message), result.app_msg.sender_pubkey_hex) != 0)
          g_clear_object(&a->message);
        if (a->message) {
          ok = write_current_application(store, read, result.app_msg.epoch, error);
        } else {
          ok = write_application_edit(store, read, result.app_msg.inner_event_json,
                                      result.app_msg.sender_pubkey_hex, error);
        }
      } else if (rc == MARMOT_OK && result.type == MARMOT_RESULT_PROPOSAL &&
                 !result.convergence.branch_recovered) {
        read->proposal = read->persisted = TRUE;
        if (result.proposal.leave)
          read->proposal_leaver = g_strdup(result.proposal.sender_pubkey_hex);
        /* A proposal's processed receipt is best-effort in libmarmot;
         * don't publish if its storage reported a write failure. */
        MarmotPendingProposal *proposals = NULL;
        size_t n = 0;
        if (marmot_get_pending_proposals(engine, &gid, &proposals, &n) == MARMOT_OK) {
          for (size_t i = 0; i < n; i++)
            read->proposal_ready |= proposals[i].committable;
          marmot_pending_proposals_free(proposals);
        }
        cause = gh_store_marmot_take_error(storage);
        ok = !cause && !g_cancellable_set_error_if_cancelled(a->cancellable, error);
      }
      if (ok && rc == MARMOT_OK && (result.type == MARMOT_RESULT_COMMIT ||
                                   result.convergence.branch_recovered)) {
        if (before && result.type == MARMOT_RESULT_COMMIT && result.commit.departed_count == 0) {
          g_autofree gchar *after = commit_visible_state(engine, &gid);
          read->ignored_leave = after && g_str_equal(before, after);
        }
        MarmotGroup *updated = NULL;
        MarmotError status = marmot_get_group(engine, &gid, &updated);
        if (status != MARMOT_OK || !updated) {
          g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_FAILED,
                              "Could not read the received MLS group transition");
          ok = FALSE;
        } else {
          read->result_epoch = updated->epoch;
          read->committed_epoch = read->persisted = TRUE;
          ok = write_receive_transition(store, engine, storage, &gid, read, &result, error) &&
               (!read->refused_at || gh_store_mls_refused_save(store, read->id, NULL, 0, error)) &&
               !g_cancellable_set_error_if_cancelled(a->cancellable, error);
          read->commit = result;
          result = (MarmotMessageResult){0};
        }
        marmot_group_free(updated);
      }
      if (!cause && read->active &&
          (rc == MARMOT_ERR_KEY_PACKAGE_IDENTITY || rc == MARMOT_ERR_COMMIT_REFUSED)) {
        read->refusal = refusal_reason(read->config.allow_unproven_members,
          rc == MARMOT_ERR_COMMIT_REFUSED ? GH_MLS_REFUSAL_UNFOLLOWABLE :
                                           GH_MLS_REFUSAL_BROKEN_PROOF);
        read->persisted = TRUE;
        ok = gh_store_mls_refused_save(store, read->id, read->json, refusal_cause(read->refusal),
                                       error) &&
             !g_cancellable_set_error_if_cancelled(a->cancellable, error);
      } else if (!cause && rc == MARMOT_ERR_COMMIT_RETAINED) {
        read->retained = read->persisted = TRUE;
        ok = !g_cancellable_set_error_if_cancelled(a->cancellable, error);
      } else if (!cause && rc == MARMOT_ERR_USE_AFTER_EVICTION) {
        bool removed = false, final = false;
        MarmotError removal = marmot_get_group_removal(engine, &gid, &removed, NULL, NULL, &final);
        if (removal == MARMOT_OK) {
          read->removal_checked = read->persisted = TRUE;
          read->removal_final = removed && final;
          ok = !g_cancellable_set_error_if_cancelled(a->cancellable, error);
        }
      }
      if (!cause && (rc == MARMOT_ERR_NIP44 || rc == MARMOT_ERR_RESOURCE_REFUSED ||
                     rc == MARMOT_ERR_PROPOSAL_UNKNOWN)) {
        /* Keep libmarmot's deliberate outcomes, but don't advance the
         * cursor over an event waiting for keys, capacity or a proposal. */
        read->persisted = read->deferred = TRUE;
        read->waits_for_proposal = rc == MARMOT_ERR_PROPOSAL_UNKNOWN;
        ok = !g_cancellable_set_error_if_cancelled(a->cancellable, error);
      }
      marmot_message_result_free(&result);
      /* A duplicate or own echo may still have repaired epoch metadata
       * during the receive. Keep it without touching the message cursor. */
      if (!cause && ok && (read->committed_epoch || read->removal_final)) {
        const gchar *committer = NULL;
        guint32 leaf = G_MAXUINT32;
        if (read->committed_epoch && read->commit.type == MARMOT_RESULT_COMMIT) {
          committer = read->commit.commit.committer_pubkey_hex;
          if (committer)
            leaf = read->commit.commit.committer_leaf;
          else if (read->own_commit)
            committer = gh_store_get_account_pubkey(store);
        }
        ok = load_epoch_snapshot(store, engine, storage, &gid, read->id, read->origin_key,
          read->devices_loaded, read->active, committer, leaf, read->device_evidence,
          &read->snapshot, error);
      }
      if (!cause && ok && !g_cancellable_set_error_if_cancelled(a->cancellable, error))
        ok = gh_store_commit(store, error);
      else {
        gh_store_rollback(store);
        ok = FALSE;
      }
      if (cause) {
        g_propagate_error(error, g_steal_pointer(&cause));
        ok = FALSE;
      }
    }
  }
done:
  marmot_group_id_free(&gid);
  marmot_free(engine);
  return ok;
}

static void
record_worker_receive(MlsLiveRead *read, GhMlsService *self)
{
  GhMlsGroup *group = read->group;
  if (self->disposed || self->generation != read->generation || group->live_overflow ||
      !g_ptr_array_find(group->scopes, read->scope, NULL))
    return;
  gint64 bounded = MIN(read->created_at, now_s(self));
  group->newest = MAX(group->newest, bounded);
  if (!read->backfill && !read->held && group->read == GH_MLS_READ_LIVE &&
      all_relays_answered(group))
    save_cursor(group, bounded);
}

static void
live_mls_published(GhMessage *message, const gchar *wrap, GhConversationAddResult added,
                   const GError *error, gpointer data)
{
  (void)wrap;
  MlsLiveRead *read = data;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&read->service);
  if (error || added == GH_CONVERSATION_ADD_FAILED || added == GH_CONVERSATION_ADD_REJECTED ||
      !self || self->disposed || self->generation != read->generation ||
      !account_matches_model(self))
    return;
  if (added != GH_CONVERSATION_ADD_HIDDEN)
    project_received_poll(read->group, message);
  record_worker_receive(read, self);
}

static void
project_worker_epoch(MlsLiveRead *read)
{
  GhMlsGroup *group = read->group;
  /* A same-epoch recovery may have changed order_revision before the
   * worker obtained the writer lock. Only skip a transition if the
   * owner already projected this epoch or advanced further. */
  if (group->order_revision != read->order_revision &&
      group->epoch >= read->result_epoch)
    return;
  gboolean recovered = read->commit.convergence.branch_recovered;
  g_autofree gchar *name = recovered ? g_strdup(group->name) : NULL;
  g_auto(GStrv) members = recovered ? g_strdupv(group->members) : NULL;
  g_auto(GStrv) admins = recovered ? g_strdupv(group->admins) : NULL;
  if (read->commit.type == MARMOT_RESULT_COMMIT) {
    if (group->leaving && group->leave_via_admin && read->ignored_leave &&
        read->commit.commit.committer_pubkey_hex &&
        g_strv_contains((const gchar *const *)group->admins, read->commit.commit.committer_pubkey_hex))
      group->leave_admin_commit = TRUE;
    project_received_commit(group, &read->commit, read->own_commit, FALSE);
  }
  if (read->refused_at && group->refused_at == read->refused_at)
    project_refused(group, NULL, GH_MLS_REFUSAL_NONE);
  project_withdrawn(group, read->withdrawn);
  project_withdrawal_flag(group, read->restored, FALSE);
  if (read->withdrawn && read->withdrawn->len && account_matches_model(group->service))
    gh_agent_activity_model_invalidate(gh_conversation_store_get_activity(group->service->conversations),
                                       group->room_id);
  after_commit_with_snapshot(group, &read->snapshot);
  if (recovered)
    g_signal_emit(group, group_signals[GROUP_SIGNAL_CONFLICT_RESOLVED], 0,
                  read->withdrawn ? read->withdrawn->len : 0u,
                  undone_since(group, name, members, admins));
}

/* A policy revision can fence completion after commit. Recheck the
 * receipt on the worker before replay; the original attempt may also have
 * rolled back, in which case no epoch or proposal should be projected. */
static gboolean
read_mls_receive_durability(GhStore *store, gpointer data, GError **error)
{
  MlsLiveRead *read = data;
  guint8 wrapper[32];
  if (!read->admission->wrap_id || strlen(read->admission->wrap_id) != 64 ||
      !nostr_hex2bin(wrapper, read->admission->wrap_id, sizeof wrapper))
    return TRUE;
  MarmotStorage *storage = gh_store_marmot_new(store, error);
  if (!storage)
    return FALSE;
  bool processed = false;
  read->durable = storage->is_message_processed(storage->ctx, wrapper, &processed) == MARMOT_OK &&
    processed;
  if (read->durable && read->committed_epoch) {
    MarmotGroupId gid = {0};
    MarmotGroup *group = NULL;
    read->durable = gid_from_hex(read->id, &gid) &&
      storage->find_group_by_mls_id(storage->ctx, &gid, &group) == MARMOT_OK &&
      group && group->epoch == read->result_epoch;
    marmot_group_free(group);
    marmot_group_id_free(&gid);
  }
  GError *cause = gh_store_marmot_take_error(storage);
  marmot_storage_free(storage);
  if (cause) {
    g_propagate_error(error, cause);
    return FALSE;
  }
  return TRUE;
}

static void
project_worker_proposal(MlsLiveRead *read, GhMlsService *self)
{
  GhMlsGroup *group = read->group;
  if (!group->active || group->leaving || group->order_revision != read->order_revision)
    return;
  if (read->proposal_leaver)
    g_hash_table_add(group->leavers, g_strdup(read->proposal_leaver));
  group->departures_known = TRUE;
  group->epoch_departures = read->proposal_ready;
  record_worker_receive(read, self);
  retry_held(group);
  departures_schedule(group);
}

typedef struct {
  GWeakRef service;
  GhMlsGroup *group;
  guint64 generation;
  gchar *id, *json;
  gboolean cleared;
} RefusalClear;

static gboolean
write_refusal_clear(GhStore *store, gpointer data, GError **error)
{
  RefusalClear *clear = data;
  g_autofree gchar *present = NULL;
  guint cause = 0;
  if (!gh_store_mls_refused_load(store, clear->id, &present, &cause, error))
    return FALSE;
  if (g_strcmp0(present, clear->json) != 0)
    return TRUE;
  clear->cleared = gh_store_mls_refused_save(store, clear->id, NULL, 0, error);
  return clear->cleared;
}

static void
refusal_clear_done(gpointer data, const GError *error)
{
  RefusalClear *clear = data;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&clear->service);
  if (!self || self->disposed || self->generation != clear->generation || !account_matches_model(self))
    return;
  if (error) {
    g_message("Groundhog could not clear a group's refused change: %s", error->message);
  } else if (clear->cleared && g_strcmp0(clear->group->refused_json, clear->json) == 0) {
    project_refused(clear->group, NULL, GH_MLS_REFUSAL_NONE);
  }
}

static void
refusal_clear_free(gpointer data)
{
  RefusalClear *clear = data;
  g_weak_ref_clear(&clear->service);
  g_object_unref(clear->group);
  g_free(clear->id);
  g_free(clear->json);
  g_free(clear);
}

static void
queue_refusal_clear(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  RefusalClear *clear = g_new0(RefusalClear, 1);
  g_weak_ref_init(&clear->service, self);
  clear->group = g_object_ref(group);
  clear->generation = self->generation;
  clear->id = g_strdup(group->gid_hex);
  clear->json = g_strdup(group->refused_json);
  gh_store_submit_metadata(self->store, write_refusal_clear, refusal_clear_done, clear,
                           refusal_clear_free);
}

static gboolean
check_mls_admission(GhStore *store, gpointer data, GError **error)
{
  MlsLiveRead *read = data;
  GhConversationAdmission *a = read->admission;
  if (!read->recheck_started) {
    read->recheck_started = TRUE;
    read->check_visible = read->persisted && a->message && !a->commit.hidden;
  }
  return !read->check_visible ||
    gh_store_revalidate_admission(store, GH_STORE_BACKEND_MLS, read->id,
      gh_message_get_rumor_id(a->message), a->commit.seq, &a->commit.hidden,
      &a->commit.unread, error);
}

static void
resume_mls_updates(GhMlsGroup *group, GhMlsService *self)
{
  if (self && !self->disposed && group->scopes->len && !group->live_overflow && group->retry_again)
    retry_held(group);
  while (self && !self->disposed && !group->live_read && !g_queue_is_empty(&group->live_updates)) {
    MlsQueuedUpdate *queued = g_queue_pop_head(&group->live_updates);
    group->live_update_bytes -= queued->bytes;
    apply_group_update(queued->scope, &queued->update, group, queued->backfill_flushed);
    mls_queued_update_free(queued);
  }
}

static void live_mls_read_done(gpointer, const GError *);

static void
mls_receive_durability_done(gpointer data, const GError *error)
{
  g_autoptr(GError) cancelled = NULL;
  if (!error)
    cancelled = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "MLS admission was fenced");
  live_mls_read_done(data, error ? error : cancelled);
}

static void
live_mls_read_done(gpointer data, const GError *error)
{
  MlsLiveRead *read = data;
  GhMlsGroup *group = read->group;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&read->service);
  gboolean current = self && !self->disposed && self->generation == read->generation &&
    account_matches_model(self);
  gboolean same_subscription = current && g_ptr_array_find(group->scopes, read->scope, NULL);
  gboolean replay = FALSE;
  EventOutcome held_outcome = EVENT_ACCEPTED;
  if (current && !error && read->persisted &&
      (read->committed_epoch || read->removal_checked || group->active)) {
    GhConversationAdmission *a = read->admission;
    if (read->witness && group->refused_json && group->refused_at == read->refused_at &&
        group->order_revision == read->order_revision) {
      g_hash_table_add(group->refusal_witnesses, g_strdup(read->witness));
      if (!read->committed_epoch && refused_by_everyone(group))
        queue_refusal_clear(group);
    }
    if (read->committed_epoch) {
      record_worker_receive(read, self);
      project_worker_epoch(read);
    }
    if (read->committed_epoch && read->commit.type != MARMOT_RESULT_APPLICATION_MESSAGE) {
      /* The group transition is the only projection. */
    } else if (read->removal_checked) {
      if (read->removal_final && group->order_revision == read->order_revision)
        group_apply_refresh(group, &read->snapshot);
    } else if (read->refusal != GH_MLS_REFUSAL_NONE) {
      if (group->order_revision == read->order_revision)
        project_refused(group, read->json, read->refusal);
    } else if (read->retained) {
      record_worker_receive(read, self);
      retry_held_retained(group, !read->held && !(read->backfill && read->backfill->retry));
    } else if (read->deferred) {
      Held *retry = read->backfill ? read->backfill->retry : read->held;
      if (same_subscription && !group->live_overflow) {
        held_outcome = project_held_event(group, a->wrap_id, read->json, read->created_at,
          read->stored, retry, read->waits_for_proposal);
        if (read->backfill && held_outcome == EVENT_HELD)
          backfill_return_held(group, read->backfill);
      } else if (retry) {
        /* A replacement subscription may not include the relay that
         * supplied this retry. Do not lose the original held record. */
        if (read->backfill)
          backfill_return_held(group, read->backfill);
        else
          held_pass_requeue(group, g_steal_pointer(&read->held));
      }
    } else if (read->proposal) {
      project_worker_proposal(read, self);
    } else if (a->message) {
      gh_conversation_admission_done(a, NULL);
    } else {
      if (read->reactions && read->reactions == self->reactions) {
        if (read->reaction)
          gh_reaction_store_publish_committed(self->reactions, read->reaction);
        for (guint i = 0; read->deletion_targets && read->deletion_targets[i] &&
             !self->disposed && read->reactions == self->reactions &&
             account_matches_model(self); i++)
          gh_reaction_store_publish_deletion(self->reactions, read->deletion_targets[i],
                                             read->deletion_sender, read->room_id);
      }
      for (guint i = 0; read->deleted_messages && i < read->deleted_messages->len &&
           !self->disposed && account_matches_model(self); i++)
        gh_conversation_store_remove_room_message(self->conversations, read->room_id,
                                                  read->deleted_messages->pdata[i]);
      if (read->activity_expiry)
        gh_store_note_committed_expiry(self->store, read->activity_expiry);
      if (read->activity_changed && !self->disposed && account_matches_model(self))
        gh_agent_activity_model_invalidate(gh_conversation_store_get_activity(self->conversations),
                                           group->room_id);
      record_worker_receive(read, self);
    }
  } else if (same_subscription && error) {
    replay = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    if (replay && (read->committed_epoch || read->proposal) && !read->checking_durability) {
      read->checking_durability = TRUE;
      gh_store_submit_read(self->store, read_mls_receive_durability, mls_receive_durability_done,
                           g_atomic_rc_box_acquire(read), mls_live_read_unref);
      return;
    }
    if (replay && read->durable) {
      if (read->committed_epoch)
        project_worker_epoch(read);
      if (read->proposal)
        project_worker_proposal(read, self);
    }
    if (!replay)
      g_message("Groundhog could not store an encrypted group message: %s", error->message);
    group->live_overflow = TRUE; /* don't advance the ratchet past this failed receive */
  }
  g_clear_object(&group->live_read);
  if (read->backfill) {
    if (same_subscription && !error && !group->live_overflow && listening(group)) {
      GList *remaining = g_steal_pointer(&read->remaining);
      if (read->order_revision != group->order_revision)
        order_backfill(group, join_held_backfill(group, remaining));
      else
        drain_backfill(group, remaining);
      if (group->live_read)
        return;
    } else {
      /* Relay history is replayable from the old cursor. Previously held
       * events may not be on any current relay; keep their retry metadata. */
      if (current && group->active) {
        if (!read->persisted || error)
          backfill_return_held(group, read->backfill);
        for (GList *l = read->remaining; l; l = l->next)
          backfill_return_held(group, l->data);
      }
      group->backfill_draining--;
    }
  }
  if (read->held_pass) {
    group->held_processing = 0;
    HeldPass *pass = g_steal_pointer(&read->held_pass);
    if (same_subscription && !error && !group->live_overflow) {
      if (held_pass_result(group, pass, g_steal_pointer(&read->held), held_outcome,
                           read->order_revision, read->retry_before))
        return;
      continue_held_pass(group, pass);
      if (group->live_read)
        return;
      if (!self->disposed && group->active && group->read == GH_MLS_READ_LIVE &&
          all_relays_answered(group))
        save_cursor(group, group->newest);
    } else {
      /* These records may have arrived on a relay we no longer read. */
      if (current && group->active && (!read->persisted || error))
        held_pass_requeue(group, g_steal_pointer(&read->held));
      for (GList *l = pass->pending; l; l = l->next) {
        if (current && group->active)
          held_pass_requeue(group, l->data);
        else
          held_free(l->data);
      }
      g_list_free(pass->pending);
      g_free(pass);
      group->retrying = FALSE;
    }
  }
  if (self && !self->disposed && group->live_overflow) {
    if (replay)
      group_subscribe(group); /* a policy revision invalidated this live transaction */
    else {
      group_unsubscribe(group);
      group_set_read(group, GH_MLS_READ_DISCONNECTED);
    }
  }
  if (!error)
    resume_mls_updates(group, self);
}

static gboolean
can_submit_mls_read(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  return !group->live_read && gh_store_has_worker(self->store) &&
    account_matches_model(self) && listening(group);
}

/* Order inspection reads Marmot's current epoch and retained secrets. Keep
 * the batch private until the worker finishes, then resume the same receive
 * queue; a relay EOSE cannot overtake it. */
typedef struct {
  GWeakRef service;
  GhMlsGroup *group;
  GCancellable *cancel;
  guint64 generation, revision;
  GList *stored;
  HeldPass *pass;
  gchar *id;
  MarmotConfig config;
} MlsOrderRead;

static void
mls_order_read_free(gpointer data)
{
  MlsOrderRead *job = data;
  g_weak_ref_clear(&job->service);
  g_object_unref(job->group);
  g_object_unref(job->cancel);
  g_list_free_full(job->stored, stored_free);
  if (job->pass) {
    g_list_free_full(job->pass->pending, held_free);
    g_free(job->pass);
  }
  g_free(job->id);
  g_free(job);
}

static gboolean
read_mls_order(GhStore *store, gpointer data, GError **error)
{
  MlsOrderRead *job = data;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &job->config, &storage, error);
  if (!engine)
    return FALSE;
  MarmotGroupId gid = { 0 };
  if (gid_from_hex(job->id, &gid)) {
    for (GList *l = job->pass ? job->pass->pending : job->stored;
         l && !g_cancellable_is_cancelled(job->cancel); l = l->next) {
      Held *held = job->pass ? l->data : NULL;
      Stored *stored = job->pass ? NULL : l->data;
      EventOrder *order = held ? &held->order : &stored->order;
      if (order->known || (order->inspected && order->revision == job->revision))
        continue;
      order->inspected = TRUE;
      order->revision = job->revision;
      order->known = marmot_inspect_message_order(engine, &gid,
        held ? held->json : stored->json, &order->key) == MARMOT_OK;
    }
  }
  GError *cause = gh_store_marmot_take_error(storage);
  marmot_group_id_free(&gid);
  marmot_free(engine);
  if (cause) {
    g_propagate_error(error, cause);
    return FALSE;
  }
  return !g_cancellable_set_error_if_cancelled(job->cancel, error);
}

static void
mls_order_read_done(gpointer data, const GError *error)
{
  MlsOrderRead *job = data;
  GhMlsGroup *group = job->group;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&job->service);
  gboolean current = self && !self->disposed && self->generation == job->generation &&
    account_matches_model(self);
  g_clear_object(&group->live_read);
  if (job->pass)
    group->held_processing = 0;
  if (current && !error && !group->live_overflow && listening(group)) {
    /* Discard peeks from a state superseded while the worker was running. */
    if (job->revision != group->order_revision) {
      for (GList *l = job->pass ? job->pass->pending : job->stored; l; l = l->next) {
        EventOrder *order = job->pass ? &((Held *)l->data)->order : &((Stored *)l->data)->order;
        if (order->revision == job->revision)
          *order = (EventOrder){ 0 };
      }
    }
    if (job->pass) {
      HeldPass *pass = g_steal_pointer(&job->pass);
      if (job->revision == group->order_revision || !submit_order_read(group, NULL, pass)) {
        pass->pending = g_list_sort(pass->pending, held_older_first);
        continue_held_pass(group, pass);
      }
    } else if (job->revision == group->order_revision) {
      drain_backfill(group, sort_backfill(g_steal_pointer(&job->stored)));
    } else {
      order_backfill(group, g_steal_pointer(&job->stored));
    }
  } else {
    if (current && group->active) {
      if (job->pass) {
        for (GList *l = job->pass->pending; l; l = l->next)
          held_pass_requeue(group, l->data);
        g_clear_pointer(&job->pass->pending, g_list_free);
      } else {
        for (GList *l = job->stored; l; l = l->next)
          backfill_return_held(group, l->data);
      }
    }
    if (job->pass)
      group->retrying = FALSE;
    else
      group->backfill_draining--;
    if (current && error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
      g_message("Groundhog could not order encrypted group history: %s", error->message);
      group_unsubscribe(group);
      group_set_read(group, GH_MLS_READ_DISCONNECTED);
      return;
    }
  }
  if (!group->live_read)
    resume_mls_updates(group, self);
}

static gboolean
submit_order_read(GhMlsGroup *group, GList *stored, HeldPass *held)
{
  if (!can_submit_mls_read(group))
    return FALSE;
  gboolean needs_inspection = FALSE;
  for (GList *l = held ? held->pending : stored; l; l = l->next) {
    const EventOrder *order = held ? &((Held *)l->data)->order : &((Stored *)l->data)->order;
    if (!order->known && (!order->inspected || order->revision != group->order_revision)) {
      needs_inspection = TRUE;
      break;
    }
  }
  if (!needs_inspection)
    return FALSE;
  GhMlsService *self = group->service;
  MlsOrderRead *job = g_new0(MlsOrderRead, 1);
  g_weak_ref_init(&job->service, self);
  job->group = g_object_ref(group);
  job->generation = self->generation;
  job->revision = group->order_revision;
  job->stored = stored;
  job->pass = held;
  if (held)
    group->held_processing = g_list_length(held->pending);
  job->id = g_strdup(group->gid_hex);
  job->config = marmot_config_default();
  job->config.allow_unproven_members = self->allow_unproven;
  job->config.keep_first_add_permissive = upgrade_permissive();
  group->live_read = g_cancellable_new();
  job->cancel = g_object_ref(group->live_read);
  gh_store_submit_read(self->store, read_mls_order, mls_order_read_done, job, mls_order_read_free);
  return TRUE;
}

static void
submit_mls_read(GhMlsGroup *group, GhRelayScope *scope, const gchar *json,
                const gchar *event_id, const gchar *url, gint64 created_at, gboolean stored,
                Stored *backfill, GList *remaining, HeldPass *held_pass, Held *held)
{
  GhMlsService *self = group->service;
  MlsLiveRead *read = g_atomic_rc_box_new0(MlsLiveRead);
  read->created_at = created_at;
  read->stored = stored;
  g_weak_ref_init(&read->service, self);
  read->group = g_object_ref(group);
  read->scope = gh_relay_scope_ref(scope);
  read->id = g_strdup(group->gid_hex);
  read->room_id = g_strdup(group->room_id);
  read->origin_key = origin_scope(group);
  read->devices_loaded = group->devices_loaded;
  read->snapshot.devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, device_free);
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init(&iter, group->devices);
  while (g_hash_table_iter_next(&iter, &key, &value)) {
    Device *copy = g_memdup2(value, sizeof *copy);
    copy->account = g_strdup(copy->account);
    copy->signature_key = g_strdup(copy->signature_key);
    copy->added_by = g_strdup(copy->added_by);
    g_hash_table_insert(read->snapshot.devices, g_strdup(key), copy);
  }
  read->device_evidence = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; i < group->own_evidence->len; i++)
    g_ptr_array_add(read->device_evidence, g_strdup(group->own_evidence->pdata[i]));
  for (guint i = 0; i < self->known_key_packages->len; i++)
    g_ptr_array_add(read->device_evidence, g_strdup(self->known_key_packages->pdata[i]));
  if (self->reactions)
    read->reactions = g_object_ref(self->reactions);
  read->json = g_strdup(json);
  read->url = g_strdup(url);
  read->generation = self->generation;
  read->epoch = group->epoch;
  read->relays_settled = all_relays_answered(group);
  read->active = group->active;
  read->leaving_via_admin = group->leaving && group->leave_via_admin;
  read->refused_at = group->refused_at;
  read->relays = g_strdupv(group->relays);
  read->cursor = group->cursor;
  read->floor = group->floor;
  read->backfill = backfill;
  read->remaining = remaining;
  read->held_pass = held_pass;
  read->held = held;
  read->retry_before = group->retry_again;
  read->order_revision = group->order_revision;
  read->config = marmot_config_default();
  read->config.allow_unproven_members = self->allow_unproven;
  read->config.keep_first_add_permissive = upgrade_permissive();
  read->admission = gh_conversation_admission_capture(self->conversations, TRUE);
  read->admission->wrap_id = g_strdup(event_id);
  read->admission->done = live_mls_published;
  read->admission->data = read;
  group->live_read = g_cancellable_new();
  read->admission->cancellable = g_object_ref(group->live_read);
  gh_store_submit_checked(self->store, write_live_mls_message, check_mls_admission,
                          live_mls_read_done, read, mls_live_read_unref);
}

static gboolean
submit_live_mls_read(GhMlsGroup *group, GhRelayScope *scope, const GhRelayUpdate *update)
{
  if (!can_submit_mls_read(group) || !update->event_id)
    return FALSE;
  NostrEvent *envelope = nostr_event_new();
  if (!envelope || nostr_event_deserialize_compact(envelope, update->event_json, NULL) != 1) {
    nostr_event_free(envelope);
    return FALSE;
  }
  gint64 created_at = nostr_event_get_created_at(envelope);
  nostr_event_free(envelope);
  submit_mls_read(group, scope, update->event_json, update->event_id, update->url,
                  created_at, update->stored, NULL, NULL, NULL, NULL);
  return TRUE;
}

static gboolean
submit_backfill_read(GhMlsGroup *group, Stored *stored, GList *remaining)
{
  if (!can_submit_mls_read(group) || !group->scopes->len || !stored->id)
    return FALSE;
  GhRelayScope *scope = g_ptr_array_index(group->scopes, 0);
  submit_mls_read(group, scope, stored->json, stored->id, stored->url,
                  stored->created_at, stored->stored, stored, remaining, NULL, NULL);
  return TRUE;
}

static gboolean
submit_held_read(GhMlsGroup *group, HeldPass *pass, Held *held)
{
  if (!can_submit_mls_read(group) || !group->scopes->len || !held->id)
    return FALSE;
  group->held_processing = 1 + g_list_length(pass->pending);
  submit_mls_read(group, g_ptr_array_index(group->scopes, 0), held->json, held->id,
                  NULL, held->created_at, FALSE, NULL, NULL, pass, held);
  return TRUE;
}

static void
on_group_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  apply_group_update(scope, update, data, FALSE);
}

static void
apply_group_update(GhRelayScope *scope, const GhRelayUpdate *update, GhMlsGroup *group,
                   gboolean backfill_flushed)
{
  if (!g_ptr_array_find(group->scopes, scope, NULL) || group->live_overflow)
    return;
  if (group->live_read) {
    gsize bytes = sizeof(MlsQueuedUpdate) + (update->event_json ? strlen(update->event_json) : 0) +
      (update->url ? strlen(update->url) : 0) + (update->event_id ? strlen(update->event_id) : 0) +
      (update->detail ? strlen(update->detail) : 0);
    gsize limit = group->service->max_backfill_bytes;
    if (bytes > limit || group->live_update_bytes > limit - bytes) {
      group->live_overflow = TRUE;
      return;
    }
    MlsQueuedUpdate *queued = g_new(MlsQueuedUpdate, 1);
    *queued = (MlsQueuedUpdate){ gh_relay_scope_ref(scope), *update, bytes, backfill_flushed };
    queued->update.event_json = g_strdup(update->event_json);
    queued->update.event_id = g_strdup(update->event_id);
    queued->update.url = g_strdup(update->url);
    queued->update.detail = g_strdup(update->detail);
    group->live_update_bytes += bytes;
    g_queue_push_tail(&group->live_updates, queued);
    return;
  }
  switch (update->notice) {
  case GH_RELAY_NOTICE_EVENT:
    /* A live event waits too while a backfill is pending: applied first it
     * would move the sender's ratchet past the stored older ones. */
    /* Only stored-answer progress holds the flush for @url: live traffic of a
     * relay whose older page stalled must not restart its quiet period, or a
     * busy group would show nothing until that relay went quiet (nostrc-iihf,
     * w21-mls-prereqs closing review M1). It still waits in the store. */
    if (update->backfill && update->stored)
      touch_backfilling(group, update->url);
    if (g_hash_table_size(group->backfilling) > 0 || !g_queue_is_empty(&group->backfill))
      keep_backfill(group, update);
    else if (gh_store_has_worker(group->service->store))
      submit_live_mls_read(group, scope, update);
    else
      process_event(group, update->event_json, update->url, update->stored, NULL);
    break;
  case GH_RELAY_NOTICE_EOSE: {
    g_hash_table_remove(group->backfilling, update->url);
    if (!backfill_flushed && g_hash_table_size(group->backfilling) == 0) {
      flush_backfill(group);
      if (group->live_read) {
        apply_group_update(scope, update, group, TRUE);
        break;
      }
    }
    if (!g_ptr_array_find(group->scopes, scope, NULL))
      break;   /* a Commit in it re-subscribed the group */
    /* The scope reports it once the backfill has been paged (nostrc-cpwf). */
    if (update->incomplete)
      g_message("Groundhog could not fetch every older encrypted group event from a relay; "
                "the group's read cursor stays where it was");
    g_hash_table_insert(group->settled, g_strdup(update->url),
                        GINT_TO_POINTER(update->incomplete ? 4 : 1));
    g_hash_table_remove(group->earlier_failures, update->url);
    update_history_incomplete(group);
    if (current_relays_settled(group)) {
      group_set_read(group, GH_MLS_READ_LIVE);
      if (all_relays_answered(group))
        save_cursor(group, group->newest);
    }
    break;
  }
  case GH_RELAY_NOTICE_CLOSED:
  case GH_RELAY_NOTICE_DISCONNECTED:
  case GH_RELAY_NOTICE_ERROR: {
    /* What the relay sent before failing is still worth reading (it moves
     * no cursor: the relay has not answered). */
    g_hash_table_remove(group->backfilling, update->url);
    if (!backfill_flushed && g_hash_table_size(group->backfilling) == 0) {
      flush_backfill(group);
      if (group->live_read) {
        apply_group_update(scope, update, group, TRUE);
        break;
      }
    }
    if (!g_ptr_array_find(group->scopes, scope, NULL))
      break;
    g_hash_table_insert(group->settled, g_strdup(update->url), GINT_TO_POINTER(2));
    update_history_incomplete(group);
    if (!strv_has((const gchar *const *)group->relays, update->url))
      earlier_relay_failed(group, update->url);
    gboolean any_live = FALSE;
    for (guint i = 0; group->relays[i]; i++) {
      gint state = GPOINTER_TO_INT(g_hash_table_lookup(group->settled, group->relays[i]));
      any_live |= state == 1 || state == 4;
    }
    if (!any_live && current_relays_settled(group))
      group_set_read(group, GH_MLS_READ_DISCONNECTED);
    break;
  }
  default:
    break;
  }
}

static void group_refresh(GhMlsGroup *group);

static gboolean retain_fired(gpointer data);

/* A wake-up when the next earlier address ages out (it is read no more). */
static void
retain_schedule(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  if (group->retain_source || group->scopes->len == 0)
    return;
  gint64 next = G_MAXINT64;
  for (guint i = 0; i < group->addresses->len; i++) {
    Address *a = g_ptr_array_index(group->addresses, i);
    next = MIN(next, a->retired_at + GH_MLS_SERVICE_ROUTING_RETAIN_S);
  }
  if (next == G_MAXINT64)
    return;
  gint64 wait_s = MAX(next - now_s(self), 0) + 1;
  group->retain_source = gh_clock_timeout_add(self->clock, (guint64)wait_s * 1000, retain_fired,
                                              group, NULL);
}

static gboolean
retain_fired(gpointer data)
{
  GhMlsGroup *group = data;
  group->retain_source = 0;
  group_refresh(group);   /* drops what aged out, and re-subscribes */
  retain_schedule(group);  /* none aged out yet (or no re-subscription) */
  return G_SOURCE_REMOVE;
}

/* What @url is asked for: h tag -> since (0: none), the current routing's
 * and the earlier addresses' it served (nostrc-ms4d). */
static GHashTable *
url_wants(GhMlsGroup *group, const gchar *url)
{
  GHashTable *wants = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  if (strv_has((const gchar *const *)group->relays, url)) {
    gint64 since = group->cursor > 0 ? MAX(group->cursor - GH_MLS_SERVICE_CURSOR_OVERLAP, 1) : 0;
    g_hash_table_insert(wants, g_strdup(group->nostr_hex), (gpointer)(gintptr)since);
  }
  for (guint i = 0; i < group->addresses->len; i++) {
    Address *a = g_ptr_array_index(group->addresses, i);
    if (!strv_has((const gchar *const *)a->relays, url))
      continue;
    gpointer old = NULL;
    if (g_hash_table_lookup_extended(wants, a->id, NULL, &old)) {
      gint64 was = (gint64)(gintptr)old;
      /* The earlier of the two; none at all is earliest. */
      gint64 since = was == 0 || a->since == 0 ? 0 : MIN(was, a->since);
      g_hash_table_insert(wants, g_strdup(a->id), (gpointer)(gintptr)since);
    } else {
      g_hash_table_insert(wants, g_strdup(a->id), (gpointer)(gintptr)a->since);
    }
  }
  return wants;
}

/* "<h>:<since>,..." sorted: relays with the same key share a scope. */
static gchar *
wants_key(GHashTable *wants)
{
  g_autoptr(GPtrArray) parts = g_ptr_array_new_with_free_func(g_free);
  GHashTableIter iter;
  gpointer key, value;
  g_hash_table_iter_init(&iter, wants);
  while (g_hash_table_iter_next(&iter, &key, &value))
    g_ptr_array_add(parts, g_strdup_printf("%s:%" G_GINT64_FORMAT, (const gchar *)key,
                                           (gint64)(gintptr)value));
  g_ptr_array_sort(parts, compare_strings);
  g_ptr_array_add(parts, NULL);
  return g_strjoinv(",", (gchar **)parts->pdata);
}

/* Live REQs {kinds:[445], #h:[an address of the group], since, limit} on
 * exactly the group relays (§4.3 MLS routing: ephemeral AUTH only), each
 * relay's backfill paged past its result cap (nostrc-cpwf). A relay is
 * asked only for the addresses it carried (nostrc-ms4d): the current one on
 * the current relays, an earlier one on the relays it was read at then.
 * Relays asked for the same set share a scope (each relay is in exactly
 * one, so `settled` and `backfilling` stay per relay); a relay the group
 * no longer lists never learns the address the group moved to (rotating
 * after a removal hides it from whoever runs the old relays). An earlier
 * address is read from the cursor it had when it was left, less the
 * overlap: its late events can be dated before the group's cursor now. */
static void
group_subscribe(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  group_unsubscribe(group);
  if (!running(self) || !listening(group) || !group->read_relays[0] || !group->nostr_hex[0])
    return;
  /* key -> GPtrArray of URLs (borrowed), in read_relays order; key -> wants. */
  g_autoptr(GHashTable) classes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                        (GDestroyNotify)g_ptr_array_unref);
  g_autoptr(GHashTable) class_wants = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                            (GDestroyNotify)g_hash_table_unref);
  g_autoptr(GPtrArray) order = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; group->read_relays[i]; i++) {
    GHashTable *wants = url_wants(group, group->read_relays[i]);
    gchar *key = wants_key(wants);
    GPtrArray *urls = g_hash_table_lookup(classes, key);
    if (!urls) {
      urls = g_ptr_array_new();
      g_hash_table_insert(classes, g_strdup(key), urls);
      g_hash_table_insert(class_wants, g_strdup(key), wants);
      g_ptr_array_add(order, key);
    } else {
      g_hash_table_unref(wants);
      g_free(key);
    }
    g_ptr_array_add(urls, group->read_relays[i]);
  }
  g_autofree gchar *isolation = isolation_label(group);
  guint added = 0;
  for (guint c = 0; c < order->len; c++) {
    const gchar *key = g_ptr_array_index(order, c);
    GPtrArray *urls = g_hash_table_lookup(classes, key);
    GHashTable *wants = g_hash_table_lookup(class_wants, key);
    if (g_hash_table_size(wants) == 0) {
      /* Never: every relay read carries an address. A REQ without filters
       * is not sent, and the relay does not hold the group back. */
      for (guint i = 0; i < urls->len; i++)
        g_hash_table_insert(group->settled, g_strdup(g_ptr_array_index(urls, i)),
                            GINT_TO_POINTER(3));
      continue;
    }
    NostrFilters *filters = nostr_filters_new();
    int kinds[] = { MARMOT_KIND_GROUP_MESSAGE };
    gboolean current = FALSE;
    GHashTableIter iter;
    gpointer h, value;
    g_hash_table_iter_init(&iter, wants);
    while (g_hash_table_iter_next(&iter, &h, &value)) {
      current |= g_str_equal(h, group->nostr_hex);
      NostrFilter *filter = nostr_filter_new();
      nostr_filter_set_kinds(filter, kinds, 1);
      nostr_filter_tags_append(filter, "h", (const gchar *)h, NULL);
      gint64 since = (gint64)(gintptr)value;
      if (since > 0)
        nostr_filter_set_since_i64(filter, since);
      nostr_filters_add(filters, filter);
      nostr_filter_free(filter);
    }
    GhRelayScope *scope = gh_relay_scope_new(self->generation, filters, on_group_update, group);
    gh_relay_scope_set_backfill_paging(scope, GH_MLS_SERVICE_PAGE_LIMIT,
                                       GH_MLS_SERVICE_MAX_PAGES);
    /* The current routing's scope keeps the group's Tor circuits; one only
     * for earlier addresses gets its own. */
    g_autofree gchar *label = current ? g_strdup(isolation)
                                      : g_strdup_printf("%s-%u", isolation, c);
    gh_relay_scope_set_isolation(scope, label);
    guint in_scope = 0;
    for (guint i = 0; i < urls->len; i++) {
      const gchar *url = g_ptr_array_index(urls, i);
      g_autoptr(GError) error = NULL;
      /* A scope takes 16 URLs; an address set's relays are one routing
       * state's (at most 16), so this holds -- but a relay never asked must
       * not keep the group from going live. */
      if (in_scope >= MAX_GROUP_RELAYS || !gh_relay_scope_add_url(scope, url, &error)) {
        g_debug("Groundhog skips a group relay: %s", error ? error->message : "too many");
        g_hash_table_insert(group->settled, g_strdup(url), GINT_TO_POINTER(3));
        continue;
      }
      if (!gh_auth_policy_apply_scope(self->policy, scope, GH_AUTH_PURPOSE_MLS_ROUTING, url,
                                      &error))
        g_debug("Groundhog will not sign in to a group relay: %s", error->message);
      g_hash_table_insert(group->url_scope, g_strdup(url), scope);
      in_scope++;
    }
    if (!in_scope) {
      gh_relay_scope_unref(scope);
      continue;
    }
    g_ptr_array_add(group->scopes, scope);
    added += in_scope;
  }
  if (!added) {
    group_set_read(group, GH_MLS_READ_DISCONNECTED);
    return;
  }
  group_set_read(group, GH_MLS_READ_SYNCING);
  for (guint i = 0; i < group->scopes->len; i++)
    gh_relay_scope_start(g_ptr_array_index(group->scopes, i));
  retain_schedule(group);
}

/* ---- Retry ------------------------------------------------------------------------------ */

static void resume_all(GhMlsService *self);

static gboolean
retry_fired(gpointer data)
{
  GhMlsService *self = data;
  self->retry = 0;
  resume_all(self);
  return G_SOURCE_REMOVE;
}

/* A Commit, Welcome or send that no relay answered is republished later:
 * jittered (x U(0.5, 1.5)), doubling from RETRY_MIN_S to RETRY_MAX_S. */
static void
schedule_retry(GhMlsService *self)
{
  if (self->retry || !running(self))
    return;
  guint base = self->retry_s ? self->retry_s : RETRY_MIN_S;
  gint64 ms = gh_clock_random_range(self->clock, (gint64)base * 500, (gint64)base * 1500);
  self->retry = gh_clock_timeout_add(self->clock, (guint64)MAX(ms, 1000), retry_fired, self,
                                     NULL);
  self->retry_s = MIN(base * 2, RETRY_MAX_S);
}

static void
retry_succeeded(GhMlsService *self)
{
  self->retry_s = 0;
}

/* ---- Commits: publish, then merge (gh-mls-commits.h) ---------------------------------- */

/* Each operation owns its cancellation fan-in. Cancelling one caller must
 * stop its lookups, never the service's other operations. */
typedef struct {
  GCancellable *combined;
  GCancellable *caller;
  GCancellable *activity;
  gulong caller_handler;
  gulong activity_handler;
} LookupCancellation;

static void
cancel_lookup(GCancellable *source, gpointer data)
{
  (void)source;
  g_cancellable_cancel(data);
}

static void
lookup_cancellation_init(LookupCancellation *cancel, GCancellable *caller,
                           GCancellable *activity)
{
  cancel->combined = g_cancellable_new();
  if (caller) {
    cancel->caller = g_object_ref(caller);
    cancel->caller_handler = g_cancellable_connect(caller, G_CALLBACK(cancel_lookup),
      g_object_ref(cancel->combined), g_object_unref);
  }
  if (activity) {
    cancel->activity = g_object_ref(activity);
    cancel->activity_handler = g_cancellable_connect(activity, G_CALLBACK(cancel_lookup),
      g_object_ref(cancel->combined), g_object_unref);
  }
}

static void
lookup_cancellation_clear(LookupCancellation *cancel)
{
  if (cancel->caller_handler)
    g_cancellable_disconnect(cancel->caller, cancel->caller_handler);
  if (cancel->activity_handler)
    g_cancellable_disconnect(cancel->activity, cancel->activity_handler);
  g_clear_object(&cancel->caller);
  g_clear_object(&cancel->activity);
  g_clear_object(&cancel->combined);
}

typedef enum { OP_CREATE, OP_ADD, OP_REMOVE, OP_METADATA, OP_DEPARTURES, OP_STEP_DOWN } OpKind;

typedef struct {
  OpKind kind;
  GhMlsGroup *group;          /* ref; NULL until a created group exists */
  gchar *name;
  gchar *description;
  GStrv relays;               /* create */
  GStrv people;               /* invitees (create, add) or members (remove) */
  GPtrArray *key_packages;    /* the invitees' kind-30443 JSON in the group's format */
  GPtrArray *adopted_packages; /* per invitee: their adopted KeyPackage, or NULL */
  GPtrArray *legacy_packages;  /* per invitee: their MDK 0.8 KeyPackage, or NULL */
  GArray *keys;               /* 32-byte accounts: members (remove) or admins (metadata) */
  gboolean adopted;           /* create, add: the group's profile is the adopted one */
  gint expected;              /* create: the format the user was shown (-1: any) */
  MarmotGroupBlossomImage image; /* picture: the new 0x8002 state (present FALSE: clear) */
  gboolean clear_avatar_url;  /* picture: clear 0x8007 instead */
  guint64 step_down_revision; /* do not overwrite a changed admin roster */
  guint rate_retries;         /* stagings libmarmot refused with MARMOT_ERR_EVENT_RATE */
  guint lookups;              /* in flight */
  GError *error;              /* the first lookup failure */
  LookupCancellation cancel;
  guint64 generation;        /* account identity */
  guint64 run;               /* network activity serial */
} Op;

static void
op_free(gpointer data)
{
  Op *op = data;
  lookup_cancellation_clear(&op->cancel);
  g_clear_object(&op->group);
  g_free(op->name);
  g_free(op->description);
  g_strfreev(op->relays);
  g_strfreev(op->people);
  g_ptr_array_unref(op->key_packages);
  if (op->adopted_packages)
    g_ptr_array_unref(op->adopted_packages);
  if (op->legacy_packages)
    g_ptr_array_unref(op->legacy_packages);
  if (op->keys)
    g_array_unref(op->keys);
  marmot_group_blossom_image_clear(&op->image);   /* wipes the image and upload keys */
  g_clear_error(&op->error);
  g_free(op);
}

static gboolean
op_return_if_stopped(GTask *task)
{
  GhMlsService *self = g_task_get_source_object(task);
  Op *op = g_task_get_task_data(task);
  if (g_task_return_error_if_cancelled(task))
    return TRUE;
  if (self->disposed || self->generation != op->generation) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The account changed before the operation completed");
    return TRUE;
  }
  if (!self->online || self->run != op->run) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                            "The network connection changed before the operation completed");
    return TRUE;
  }
  return FALSE;
}

struct _Round {
  gatomicrefcount refs;
  GhMlsGroup *group;
  GhMlsCommitPublish *publish;
  GhRelayPublish *relay;
  GhMlsCommitState state;
  MarmotMessageResult *applied;
  size_t n_applied;
  gboolean reported;
  gboolean transport_done;
  guint answers_pending;
  GCancellable *cancel;
};

static void
round_unref(Round *round)
{
  if (!g_atomic_ref_count_dec(&round->refs))
    return;
  g_clear_pointer(&round->relay, gh_relay_publish_unref);
  g_object_unref(round->cancel);
  marmot_message_results_free(round->applied, round->n_applied);
  gh_mls_commit_publish_free(round->publish);
  g_free(round);
}

static void
round_free(Round *round)
{
  g_cancellable_cancel(round->cancel);
  if (round->relay)
    gh_relay_publish_cancel(round->relay);
  round_unref(round);
}

static gboolean
round_free_idle(gpointer data)
{
  round_free(data);
  return G_SOURCE_REMOVE;
}

static void
complete_waiters(GhMlsGroup *group, const GError *error)
{
  g_autoptr(GPtrArray) waiters = g_steal_pointer(&group->waiters);
  group->waiters = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = 0; i < waiters->len; i++) {
    GTask *task = g_ptr_array_index(waiters, i);
    Op *op = g_task_get_task_data(task);
    if (error)
      g_task_return_error(task, g_error_copy(error));
    else if (op->kind == OP_CREATE)
      g_task_return_pointer(task, g_object_ref(group), g_object_unref);
    else
      g_task_return_boolean(task, TRUE);
  }
}

static void leave_continue(GhMlsGroup *group);

static void
after_commit_with_snapshot(GhMlsGroup *group, EpochSnapshot *snapshot)
{
  group->order_revision++;
  /* The group moved on: a refused Commit lost its epoch (nostrc-prrl). */
  if (!snapshot && group->refused_json)
    set_refused(group, NULL, GH_MLS_REFUSAL_NONE);
  group_apply_refresh(group, snapshot);
  if (account_matches_model(group->service)) {
    GhConversation *room = gh_conversation_store_lookup(group->service->conversations,
                                                        group->room_id);
    if (room)
      gh_conversation_departures_changed(room);
  }
  retry_held(group);
  if (!snapshot || snapshot->unsent)
    welcomes_pump(group);
  /* nostrc-2um6: a new epoch makes a leave proposal stale (ours is made
   * again); others' leaves may be committable now. */
  leave_continue(group);
  departures_schedule(group);
  upgrade_schedule(group);
}

static void
after_commit(GhMlsGroup *group)
{
  after_commit_with_snapshot(group, NULL);
}

/* The Commit reached a final state for the account's change. */
static void
round_report(Round *round)
{
  GhMlsGroup *group = round->group;
  round->reported = TRUE;
  g_autoptr(GError) error = NULL;
  if (round->state == GH_MLS_COMMIT_SUPERSEDED)
    error = g_error_new_literal(GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_SUPERSEDED,
                                "Another member changed the group first");
  else if (round->state == GH_MLS_COMMIT_CLEARED)
    error = g_error_new_literal(GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_REFUSED,
                                "The group relays refused the change");
  if (round->state == GH_MLS_COMMIT_MERGED) {
    retry_succeeded(group->service);
    g_free(group->last_committer);
    group->last_committer = g_strdup(group->service->account);
    group->last_committer_leaf = G_MAXUINT32;   /* our own leaf is proven */
  }
  /* Advance the device projection through each applied roster. Reading
   * only libmarmot's final roster would credit all new devices to the last
   * committer, including those another member added at an earlier epoch. */
  if (round->state == GH_MLS_COMMIT_CLEARED) {
    for (size_t i = 0; i < round->n_applied; i++) {
      const MarmotMessageResult *applied = &round->applied[i];
      if (applied->type != MARMOT_RESULT_COMMIT)
        continue;
      for (size_t k = 0; k < applied->commit.departed_count; k++)
        if (g_strcmp0(applied->commit.departed_pubkey_hexes[k], group->service->account) != 0)
          g_hash_table_add(group->leavers, g_strdup(applied->commit.departed_pubkey_hexes[k]));
      g_free(group->last_committer);
      group->last_committer = g_strdup(applied->commit.committer_pubkey_hex);
      group->last_committer_leaf = applied->commit.committer_leaf;
      if (applied->commit_roster.present)
        group->devices_changed |= refresh_devices_from(
          group, applied->commit_roster.members, applied->commit_roster.count);
      if (applied->commit.routing_changed)
        routing_retire(group, applied);
    }
  }
  after_commit(group);
  complete_waiters(group, error);
}

#ifdef GH_MLS_TEST_HOOKS
void
gh_mls_service_test_report_cleared(GhMlsGroup *group, MarmotMessageResult *applied,
                                   size_t count)
{
  Round round = { .group = group, .state = GH_MLS_COMMIT_CLEARED,
                  .applied = applied, .n_applied = count };
  round_report(&round);
}
#endif

static void
round_finish(Round *round)
{
  GhMlsGroup *group = round->group;
  if (group->round != round || !round->transport_done || round->answers_pending)
    return;
  group->round = NULL;
  if (!round->reported) {
    group_refresh(group);
    schedule_retry(group->service);
  } else if (!group->pending_commit) {
    group->auto_change = FALSE;
    queued_flush(group);
  }
  g_idle_add(round_free_idle, round);
}

static void
round_accept_result(Round *round, GhMlsCommitState state, MarmotMessageResult *applied,
                    size_t n_applied)
{
  marmot_message_results_free(round->applied, round->n_applied);
  round->applied = applied;
  round->n_applied = n_applied;
  round->state = state;
  if (state != GH_MLS_COMMIT_PENDING && !round->reported)
    round_report(round);
}

typedef struct {
  GWeakRef service;
  Round *round;
  GhMlsGroup *group;
  guint64 generation;
  gchar *url, *detail;
  gboolean accepted;
  MarmotConfig config;
  GhMlsCommitState state;
  MarmotMessageResult *applied;
  size_t n_applied;
} RoundAnswer;

static void
round_answer_free(gpointer data)
{
  RoundAnswer *answer = data;
  g_weak_ref_clear(&answer->service);
  round_unref(answer->round);
  g_object_unref(answer->group);
  g_free(answer->url);
  g_free(answer->detail);
  marmot_message_results_free(answer->applied, answer->n_applied);
  g_free(answer);
}

static gboolean
write_round_answer(GhStore *store, gpointer data, GError **error)
{
  RoundAnswer *answer = data;
  Round *round = answer->round;
  if (g_cancellable_set_error_if_cancelled(round->cancel, error))
    return FALSE;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &answer->config, &storage, error);
  if (!engine)
    return FALSE;
  gboolean ok = gh_mls_commit_record_answer_with_results(store, engine, storage, round->publish,
    answer->url, answer->accepted, answer->detail, &answer->state, &answer->applied,
    &answer->n_applied, error) && !g_cancellable_set_error_if_cancelled(round->cancel, error);
  marmot_free(engine);
  return ok;
}

static void
round_answer_done(gpointer data, const GError *error)
{
  RoundAnswer *answer = data;
  Round *round = answer->round;
  round->answers_pending--;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&answer->service);
  if (!self || self->disposed || self->generation != answer->generation ||
      answer->group->round != round)
    return;
  if (error) {
    g_message("Groundhog could not record a group relay's answer: %s", error->message);
  } else {
    size_t count = answer->n_applied;
    answer->n_applied = 0;
    round_accept_result(round, answer->state, g_steal_pointer(&answer->applied), count);
  }
  round_finish(round);
}

static void
round_update(GhRelayPublish *publish, const GhRelayPublishResult *result, gpointer data)
{
  Round *round = data;
  (void)publish;
  GhMlsService *self = round->group->service;
  gboolean accepted = result->outcome == GH_RELAY_PUBLISH_ACCEPTED;
  gboolean refused = result->outcome == GH_RELAY_PUBLISH_REJECTED ||
                     result->outcome == GH_RELAY_PUBLISH_AUTH_REQUIRED;
  if (!accepted && !refused)
    return; /* no answer: the relay may still have it; the Commit stays pending */
  if (gh_store_has_worker(self->store)) {
    RoundAnswer *answer = g_new0(RoundAnswer, 1);
    g_weak_ref_init(&answer->service, self);
    g_atomic_ref_count_inc(&round->refs);
    answer->round = round;
    answer->group = g_object_ref(round->group);
    answer->generation = self->generation;
    answer->url = g_strdup(result->url);
    answer->detail = g_strdup(result->message);
    answer->accepted = accepted;
    answer->config = marmot_config_default();
    answer->config.allow_unproven_members = self->allow_unproven;
    answer->config.keep_first_add_permissive = upgrade_permissive();
    round->answers_pending++;
    gh_store_submit_metadata(self->store, write_round_answer, round_answer_done,
                             answer, round_answer_free);
    return;
  }
  g_autoptr(GError) error = NULL;
  GhMlsCommitState state = GH_MLS_COMMIT_PENDING;
  MarmotMessageResult *applied = NULL;
  size_t n_applied = 0;
  if (!gh_mls_commit_record_answer_with_results(self->store, self->marmot, self->storage,
        round->publish, result->url, accepted, result->message, &state, &applied,
        &n_applied, &error)) {
    g_message("Groundhog could not record a group relay's answer: %s", error->message);
    return;
  }
  round_accept_result(round, state, applied, n_applied);
}

static void
round_done(GhRelayPublish *publish, const GhRelayPublishSummary *summary, gpointer data)
{
  Round *round = data;
  (void)publish;
  (void)summary;
  round->transport_done = TRUE;
  round_finish(round);
}

#ifdef GH_MLS_TEST_HOOKS
static guint test_round_failure;
void gh_mls_service_test_fail_round_once(guint boundary) { test_round_failure = boundary; }
#endif

/* Publishes the staged Commit to its relays; takes publish. */
static void
round_start(GhMlsGroup *group, GhMlsCommitPublish *publish)
{
  GhMlsService *self = group->service;
  if (group->round) {
    gh_mls_commit_publish_free(publish);
    return;
  }
  if (!running(self) || !publish->relay_urls || !publish->relay_urls[0]) {
    g_autoptr(GError) error = g_error_new_literal(GH_MLS_SERVICE_ERROR,
      GH_MLS_SERVICE_ERROR_NO_RELAYS, "The group change has no available relays");
    gh_mls_commit_publish_free(publish);
    complete_waiters(group, error);
    schedule_retry(self);
    return;
  }
  guint failure = 0;
#ifdef GH_MLS_TEST_HOOKS
  failure = test_round_failure;
  test_round_failure = 0;
#endif
  Round *round = g_new0(Round, 1);
  g_atomic_ref_count_init(&round->refs);
  round->cancel = g_cancellable_new();
  round->group = group;
  round->publish = publish;
  g_autoptr(GError) error = NULL;
  round->relay = gh_relay_publish_new(self->generation, failure == 1 ? "{}" : publish->event_json, round_update,
                                      round_done, round, &error);
  if (!round->relay) {
    g_warning("Groundhog cannot publish a group change: %s", error->message);
    round_free(round);
    complete_waiters(group, error);
    schedule_retry(self);
    return;
  }
  if (self->publish_deadline)
    gh_relay_publish_set_deadline(round->relay, self->publish_deadline);
  guint added = 0;
  for (guint i = 0; publish->relay_urls[i]; i++) {
    g_autoptr(GError) url_error = NULL;
    /* Fault injection changes only this attempt, never the durable Commit. */
    if (failure == 3) { added++; continue; }
    if (!gh_relay_publish_add_url(round->relay,
                                  failure == 2 ? "invalid://relay" : publish->relay_urls[i], &url_error))
      continue;
    /* §4.3: MLS routing relays never learn the account. */
    gh_auth_policy_apply_publish(self->policy, round->relay, GH_AUTH_PURPOSE_MLS_ROUTING,
                                 publish->relay_urls[i], NULL);
    added++;
  }
  if (!added) {
    g_set_error_literal(&error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                        "The group change has no usable relay URLs");
    round_free(round);
    complete_waiters(group, error);
    schedule_retry(self);
    return;
  }
  group->round = round;
  if (!gh_relay_publish_start(round->relay, &error)) {
    group->round = NULL;
    g_warning("Groundhog cannot publish a group change: %s", error->message);
    round_free(round);
    complete_waiters(group, error);
    schedule_retry(self);
  }
}

static MarmotError
produce_add(Marmot *marmot, const MarmotGroupId *gid, gpointer data, char **out)
{
  GPtrArray *kps = data;
  char **welcomes = NULL;
  size_t n = 0;
  MarmotError err = marmot_add_members(marmot, gid, (const char **)kps->pdata, kps->len,
                                       &welcomes, &n, out);
  /* The same Welcomes reach the outbox on merge: send that copy only. */
  for (size_t i = 0; i < n; i++)
    free(welcomes[i]);
  free(welcomes);
  return err;
}

static MarmotError
produce_remove(Marmot *marmot, const MarmotGroupId *gid, gpointer data, char **out)
{
  Op *op = data;
  return marmot_remove_members(marmot, gid, (const uint8_t (*)[32])op->keys->data,
                               op->keys->len, out);
}

/* The Op's name, description, admins or relays (whichever it sets). */
static MarmotError
produce_metadata(Marmot *marmot, const MarmotGroupId *gid, gpointer data, char **out)
{
  Op *op = data;
  MarmotGroupConfig config = {
    .name = op->name,
    .description = op->description,
    .admin_pubkeys = op->keys ? (uint8_t (*)[32])op->keys->data : NULL,
    .admin_count = op->keys ? op->keys->len : 0,
    .relay_urls = op->relays,
    .relay_count = op->relays ? g_strv_length(op->relays) : 0,
  };
  return marmot_update_group_metadata(marmot, gid, &config, out);
}

/* The group picture (W25, nostrc-m6tp): one AppDataUpdate of 0x8002, the
 * canonical empty state to clear. */
static MarmotError
produce_image(Marmot *marmot, const MarmotGroupId *gid, gpointer data, char **out)
{
  Op *op = data;
  if (op->clear_avatar_url)
    return marmot_update_group_avatar_url(marmot, gid, NULL, out);
  return marmot_update_group_blossom_image(marmot, gid, op->image.present ? &op->image : NULL,
                                           out);
}

/* libmarmot refuses a Commit it cannot date within a minute of our clock
 * (MARMOT_ERR_EVENT_RATE, nostrc-2lrz): right after another member's Commit
 * dated that far ahead, or Commits back to back. It fits a second later, so
 * the change is staged again after RATE_RETRY_MS, up to RATE_RETRIES times,
 * before the caller sees GH_MLS_SERVICE_ERROR_BUSY (review W24 N5). The
 * producer's data lives in the task's Op. */
#define RATE_RETRY_MS 1000
#define RATE_RETRIES 5

#ifdef GH_MLS_TEST_HOOKS
static guint test_rate_retries;
static guint test_refuse_rate;
static guint test_departure_failures;
static guint test_leave_attempts;

guint
gh_mls_service_test_leave_attempts(void)
{
  return test_leave_attempts;
}
static gboolean test_permissive_groups;
static guint test_upgrade_min_ms, test_upgrade_max_ms, test_upgrade_stagger_ms;

void
gh_mls_service_test_set_permissive_groups(gboolean permissive)
{
  test_permissive_groups = permissive;
}

void
gh_mls_service_test_set_upgrade_window(guint min_ms, guint max_ms, guint stagger_ms)
{
  test_upgrade_min_ms = min_ms;
  test_upgrade_max_ms = max_ms;
  test_upgrade_stagger_ms = stagger_ms;
}

guint
gh_mls_service_test_rate_retries(void)
{
  return test_rate_retries;
}

void
gh_mls_service_test_refuse_rate(guint n)
{
  test_refuse_rate = n;
}

guint
gh_mls_service_test_departure_failures(void)
{
  return test_departure_failures;
}
#endif

static gboolean check_change(GhMlsService *self, GhMlsGroup *group, GError **error);
static gboolean check_departures(GhMlsService *self, GhMlsGroup *group, GError **error);
static gboolean check_running(GhMlsService *self, GError **error);
static void stage_change(GTask *task, GhMlsGroup *group, GhMlsCommitProducer producer,
                         gpointer data);

typedef struct {
  GTask *task;                /* owned */
  GhMlsCommitProducer producer;
  gpointer data;              /* the task's */
} RateRetry;

static gboolean
rate_retry_fired(gpointer data)
{
  RateRetry *retry = data;
  GTask *task = retry->task;
  GhMlsService *self = g_task_get_source_object(task);
  Op *op = g_task_get_task_data(task);
  GError *error = NULL;
  if (g_task_return_error_if_cancelled(task)) {
    g_object_unref(task);
  } else if (op->kind == OP_DEPARTURES ? !check_departures(self, op->group, &error)
                                       : !check_change(self, op->group, &error)) {
    /* A member's leave is any member's to commit, not an admin's only
     * (nostrc-2um6): re-checked as departures_fired() checks it. */
    g_task_return_error(task, error);
    g_object_unref(task);
  } else {
    stage_change(task, op->group, retry->producer, retry->data);
  }
  g_free(retry);
  return G_SOURCE_REMOVE;
}

typedef struct {
  GTask *task;                /* owned */
  GhMlsCommitProducer producer;
  gpointer data;              /* the task's */
} QueuedChange;

/* The next change queued behind an automatic Commit, now that it is through
 * (staged now; the rest wait for that one). */
static void
queued_flush(GhMlsGroup *group)
{
  QueuedChange *queued = g_queue_pop_head(&group->queued);
  if (!queued)
    return;
  GError *error = NULL;
  if (g_task_return_error_if_cancelled(queued->task)) {
    g_object_unref(queued->task);
  } else if (!check_change(group->service, group, &error)) {
    g_task_return_error(queued->task, error);
    g_object_unref(queued->task);
  } else {
    stage_change(queued->task, group, queued->producer, queued->data);
  }
  g_free(queued);
  if (!group->staging && !group->round && !group->pending_commit)
    queued_flush(group);   /* that one failed at once: the next */
}

static void
queued_cancel(GhMlsGroup *group, const GError *error)
{
  QueuedChange *queued;
  while ((queued = g_queue_pop_head(&group->queued))) {
    g_task_return_error(queued->task, g_error_copy(error));
    g_object_unref(queued->task);
    g_free(queued);
  }
  group->auto_change = FALSE;
}

static void
finish_staged_change(GTask *task, GhMlsGroup *group, GhMlsCommitProducer producer, gpointer data,
                     GhMlsCommitPublish *publish, const GError *error)
{
  GhMlsService *self = group->service;
  if (!publish) {
    Op *op = g_task_get_task_data(task);
    if (error->domain == GH_MLS_COMMIT_ERROR && error->code == MARMOT_ERR_EVENT_RATE &&
        op->rate_retries < RATE_RETRIES) {
      op->rate_retries++;
#ifdef GH_MLS_TEST_HOOKS
      test_rate_retries++;
#endif
      drop_stale_error(self);
      RateRetry *retry = g_new0(RateRetry, 1);
      retry->task = task;                 /* our reference */
      retry->producer = producer;
      retry->data = data;
      gh_clock_timeout_add(self->clock, RATE_RETRY_MS, rate_retry_fired, retry, NULL);
      return;
    }
    if (error->domain == GH_MLS_COMMIT_ERROR) {
      GError *mapped = NULL;
      marmot_fail(self, (MarmotError)error->code, "The change could not be made", &mapped);
      g_task_return_error(task, mapped);
    } else {
      g_task_return_error(task, g_error_copy(error));
    }
    g_object_unref(task);
    return;
  }
  g_object_set_data(G_OBJECT(task), "gh-mls-change-staged", GINT_TO_POINTER(TRUE));
  g_ptr_array_add(group->waiters, task);   /* takes the reference */
  group_refresh(group);
  round_start(group, publish);
}


typedef struct {
  GTask *task;
  GhMlsCommitProducer producer;
  gpointer producer_data; /* in task data, immutable until this job finishes */
  GhMlsCommitPublish *publish;
  GCancellable *activity;
  MarmotConfig config;
  MarmotGroupId gid;
  GStrv expected_admins;
  gboolean step_down;
} CommitStage;

static gboolean
write_commit_stage(GhStore *store, gpointer data, GError **error)
{
  CommitStage *stage = data;
  GCancellable *caller = g_task_get_cancellable(stage->task);
  if (g_cancellable_set_error_if_cancelled(stage->activity, error) ||
      g_cancellable_set_error_if_cancelled(caller, error))
    return FALSE;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &stage->config, &storage, error);
  if (!engine)
    return FALSE;
  if (stage->step_down) {
    /* Recheck the roster in this transaction, not merely before enqueue:
     * a received or recovered Commit can precede this stage in the queue. */
    MarmotGroup *group = NULL;
    gboolean matches = marmot_get_group(engine, &stage->gid, &group) == MARMOT_OK && group &&
      group->admin_count == g_strv_length(stage->expected_admins);
    for (size_t i = 0; matches && i < group->admin_count; i++) {
      g_autofree gchar *key = to_hex(group->admin_pubkeys[i], 32);
      matches = g_strv_contains((const gchar *const *)stage->expected_admins, key);
    }
    marmot_group_free(group);
    if (!matches) {
      g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_SUPERSEDED,
                          "Another member changed the group first");
      marmot_free(engine);
      return FALSE;
    }
  }
  stage->publish = gh_mls_commit_stage(store, engine, storage, &stage->gid,
    gh_store_get_account_pubkey(store), stage->producer, stage->producer_data, error);
  marmot_free(engine);
  return stage->publish && !g_cancellable_set_error_if_cancelled(stage->activity, error) &&
         !g_cancellable_set_error_if_cancelled(caller, error);
}

static void
commit_stage_done(gpointer data, const GError *error)
{
  CommitStage *stage = data;
  GTask *task = g_steal_pointer(&stage->task);
  Op *op = g_task_get_task_data(task);
  g_autoptr(GhMlsGroup) group = g_object_ref(op->group);
  g_autoptr(GhMlsService) self = g_object_ref(group->service);
  group->staging = FALSE;
  if (op_return_if_stopped(task)) {
    if (!error && stage->publish && running(self))
      schedule_retry(self); /* durable, but this caller can no longer publish it */
    g_object_unref(task);
  } else {
    finish_staged_change(task, group, stage->producer, stage->producer_data,
                         error ? NULL : g_steal_pointer(&stage->publish), error);
  }
  if (!self->disposed && !group->round && !group->pending_commit && !group->staging)
    queued_flush(group);
}

static void
commit_stage_free(gpointer data)
{
  CommitStage *stage = data;
  g_clear_object(&stage->task);
  g_clear_object(&stage->activity);
  g_strfreev(stage->expected_admins);
  marmot_group_id_free(&stage->gid);
  gh_mls_commit_publish_free(stage->publish);
  g_free(stage);
}

/* Stages the change (T-mls) and publishes it; task completes with it. */
static void
stage_change(GTask *task, GhMlsGroup *group, GhMlsCommitProducer producer, gpointer data)
{
  GhMlsService *self = group->service;
  g_autoptr(GError) error = NULL;
  if (op_return_if_stopped(task)) {
    g_object_unref(task);
    return;
  }
  Op *op = g_task_get_task_data(task);
  if (op->kind == OP_STEP_DOWN && group->order_revision != op->step_down_revision) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_SUPERSEDED,
                            "Another member changed the group first");
    g_object_unref(task);
    return;
  }
  if (group->staging || group->round || group->pending_commit) {
    /* Review M1: behind a Commit Groundhog made on its own (the SelfRemove
     * upgrade, a member's leave) the admin's change waits and is made once
     * that one is through, instead of failing for a change they never made. */
    if (group->auto_change) {
      QueuedChange *queued = g_new0(QueuedChange, 1);
      queued->task = task;
      queued->producer = producer;
      queued->data = data;
      g_queue_push_tail(&group->queued, queued);
      return;
    }
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_BUSY,
                            "Another change of this group is still being sent");
    g_object_unref(task);
    return;
  }
  GhMlsCommitPublish *publish = NULL;
#ifdef GH_MLS_TEST_HOOKS
  if (test_refuse_rate > 0) {   /* as libmarmot refuses it; nothing is staged */
    test_refuse_rate--;
    g_set_error(&error, GH_MLS_COMMIT_ERROR, MARMOT_ERR_EVENT_RATE, "%s: %s",
                "Could not stage the change", marmot_error_string(MARMOT_ERR_EVENT_RATE));
  } else
#endif
  if (gh_store_has_worker(self->store)) {
    CommitStage *stage = g_new0(CommitStage, 1);
    stage->task = task;
    stage->producer = producer;
    stage->producer_data = data;
    stage->gid = marmot_group_id_new(group->gid.data, group->gid.len);
    stage->activity = self->cancellable ? g_object_ref(self->cancellable) : NULL;
    stage->config = marmot_config_default();
    stage->config.allow_unproven_members = self->allow_unproven;
    stage->config.keep_first_add_permissive = upgrade_permissive();
    stage->step_down = op->kind == OP_STEP_DOWN;
    if (stage->step_down)
      stage->expected_admins = g_strdupv(group->admins);
    group->staging = TRUE;
    gh_store_submit_metadata(self->store, write_commit_stage, commit_stage_done, stage,
                             commit_stage_free);
    return;
  } else {
    publish = gh_mls_commit_stage(self->store, self->marmot, self->storage, &group->gid,
                                  self->account, producer, data, &error);
  }
  finish_staged_change(task, group, producer, data, publish, error);
}

/* ---- Leaving and others' leaves (nostrc-2um6) ------------------------------------------ */

static gboolean held_awaits_proposal(GhMlsGroup *group);
static gboolean departures_blocked(GhMlsGroup *group);
static GTask *op_task(GhMlsService *self, OpKind kind, GhMlsGroup *group,
                      GCancellable *cancellable, GAsyncReadyCallback callback,
                      gpointer user_data, gpointer tag);

static MarmotError
produce_departures(Marmot *marmot, const MarmotGroupId *gid, gpointer data, char **out)
{
  (void)data;
  return marmot_commit_pending_proposals(marmot, gid, out);
}

/* Whether libmarmot would commit a member's leave now; also learns who asked
 * to leave (after a restart, from the kept proposals). */
static gboolean
departures_committable(GhMlsGroup *group)
{
  MarmotPendingProposal *p = NULL;
  size_t n = 0;
  gboolean any = FALSE;
  if (marmot_get_pending_proposals(group->service->marmot, &group->gid, &p, &n) != MARMOT_OK)
    return FALSE;
  for (size_t i = 0; i < n; i++) {
    if (p[i].leave && !p[i].own)
      g_hash_table_add(group->leavers, to_hex(p[i].sender, 32));
    any |= p[i].committable;
  }
  marmot_pending_proposals_free(p);
  return any;
}

static void
departures_cancel(GhMlsGroup *group)
{
  if (group->departures_source) {
    gh_clock_source_remove(group->service->clock, group->departures_source);
    group->departures_source = 0;
  }
}

static void
departures_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)data;
  g_autoptr(GError) error = NULL;
  /* Superseded (another member committed it first), refused or busy: the
   * next Commit, or the leaver's fresh proposal, schedules it again. */
  if (!gh_mls_service_change_finish(GH_MLS_SERVICE(source), result, &error)) {
#ifdef GH_MLS_TEST_HOOKS
    test_departure_failures++;
#endif
    g_debug("Groundhog did not commit a member's leave: %s", error->message);
  }
}

typedef enum {
  DEPARTURES_SCHEDULE_READ, DEPARTURES_FIRE_READ, UPGRADE_SCHEDULE_READ, UPGRADE_FIRE_READ,
} EligibilityAction;

typedef struct {
  GWeakRef service;
  GhMlsGroup *group;         /* owner context only */
  gchar *id, *origin_key;
  guint64 generation, run, epoch, revision;
  MarmotConfig config;
  EligibilityAction action;
  gboolean ready;
  GPtrArray *leavers;
} EligibilityRead;

static void submit_eligibility(GhMlsGroup *group, EligibilityAction action);

static gboolean
departures_ready_to_act(GhMlsGroup *group)
{
  if (!running(group->service) || !group->active || group->leaving)
    return FALSE;
  if (group->retrying || group->retry_again) {
    group->departures_after_held = TRUE;
    return FALSE;
  }
  return !departures_blocked(group);
}

static void
stage_eligible_departure(GhMlsGroup *group)
{
  if (!departures_ready_to_act(group))
    return;
  GhMlsService *self = group->service;
  GTask *task = op_task(self, OP_DEPARTURES, group, NULL, departures_done, NULL,
                        gh_mls_service_change_finish);
  group->auto_change = TRUE;   /* the admin's own changes queue behind it (M1) */
  stage_change(task, group, produce_departures, NULL);
  if (!group->staging && !group->round && !group->pending_commit)
    group->auto_change = FALSE;   /* not staged */
}

static gboolean
departures_fired(gpointer data)
{
  GhMlsGroup *group = data;
  group->departures_source = 0;
  /* Another member's Commit may have consumed it by now. */
  if (departures_ready_to_act(group)) {
    if (gh_store_has_worker(group->service->store))
      submit_eligibility(group, DEPARTURES_FIRE_READ);
    else if (departures_committable(group))
      stage_eligible_departure(group);
  }
  return G_SOURCE_REMOVE;
}

/* Whether a member's leave may still be committed by us: the group change
 * check for departures, which any member may commit (unlike check_change(),
 * no admin is needed). */
static gboolean
check_departures(GhMlsService *self, GhMlsGroup *group, GError **error)
{
  if (!check_running(self, error))
    return FALSE;
  if (!GH_IS_MLS_GROUP(group) || group->service != self || !group->active || group->leaving) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "Not an active group of this account");
    return FALSE;
  }
  if (departures_blocked(group)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
                        "Another change is in flight");
    return FALSE;
  }
  if (!departures_committable(group)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        "No member's leave is left to commit");
    return FALSE;
  }
  return TRUE;
}

/* A member asked to leave: commit it after a random delay (member-departure.md:
 * any remaining member may; the jitter keeps members online together from
 * racing, and never enters ordering). */
/* A held Commit waits for a proposal (review H1): it may consume the leave
 * we would commit, so ours waits too. */
static gboolean
held_awaits_proposal(GhMlsGroup *group)
{
  for (GList *l = group->held.head; l; l = l->next)
    if (((Held *)l->data)->awaits_proposal)
      return TRUE;
  return FALSE;
}

/* Whether departure-commit is blocked: a round, a pending Commit, or a
 * held Commit awaiting its proposal would race with or consume the leave. */
static gboolean
departures_blocked(GhMlsGroup *group)
{
  /* A receive completion may have deferred the pass; some held proposals
   * are detached from the visible queue until that pass settles. */
  return group->staging || group->round || group->pending_commit || group->retrying ||
    group->retry_again || held_awaits_proposal(group);
}

/* The jitter window grows with the group (review L5): with N members
 * online, about 1 + (N-1)*latency/window of them fire before the first
 * Commit is seen. */
static gint64
departures_window_ms(GhMlsGroup *group)
{
  guint n = group->members ? g_strv_length(group->members) : 1;
  gint64 max = GH_MLS_SERVICE_DEPARTURE_JITTER_MIN_MS +
               (gint64)n * GH_MLS_SERVICE_DEPARTURE_JITTER_PER_MEMBER_MS;
  return MIN(max, GH_MLS_SERVICE_DEPARTURE_JITTER_MAX_MS);
}

static void
departures_schedule(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  if (group->departures_source || !running(self) || !group->active || group->leaving)
    return;
  if (group->retrying || group->retry_again) {
    group->departures_after_held = TRUE;
    return;
  }
  if (departures_blocked(group))
    return;
  if (gh_store_has_worker(self->store) && !group->departures_known) {
    submit_eligibility(group, DEPARTURES_SCHEDULE_READ);
    return;
  }
  if (!(group->departures_known ? group->epoch_departures : departures_committable(group)))
    return;
  gint64 ms = gh_clock_random_range(self->clock, GH_MLS_SERVICE_DEPARTURE_JITTER_MIN_MS,
                                    departures_window_ms(group));
  group->departures_source = gh_clock_timeout_add(self->clock, (guint64)ms, departures_fired,
                                                  group, NULL);
}

/* ---- Requiring SelfRemove (nostrc-8ndz) ------------------------------------------------- *
 *
 * Groundhog makes every group alone and then Adds. libmarmot's Add that
 * brings such a group its second member also requires SelfRemove when our
 * leaf and every invitee advertise it -- MDK's creation rule (LCD over the
 * invitees), in that same Commit (MarmotConfig.keep_first_add_permissive
 * stays false) -- so any member, not only an admin, commits a member's
 * leave, and a later invitee whose app lacks it is refused with honest copy
 * (nostrc-zbmb). Nothing else is committed for new groups.
 *
 * A group this device created (its mls/o/ record says so) without the
 * requirement -- made permissive, e.g. its first invitee lacked SelfRemove
 * -- gets it once in the background, when every
 * member supports it, through libmarmot marmot_require_self_remove() (a
 * GroupContextExtensions Commit, MDK 0.11's upgrade_group_capabilities()):
 * only once the group has caught up (read live, every current relay
 * answered), after a long random delay, and staggered across groups so a
 * first launch never commits in many groups at once (review L1). Groups
 * others made are left as their creator chose (MDK keeps a group created
 * with no invitee permissive on purpose). The admin's own changes made
 * while it is out wait behind it (review M1). */

#define ORIGIN_JOINED 2

/* Where the group's origin is kept: "mls/o/" + 32 hex of SHA-256(domain ||
 * group id); 1 created on this device, 2 joined by a Welcome. */
static gchar *
origin_scope_for(const MarmotGroupId *gid)
{
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  static const guchar domain[] = "groundhog/mls-origin/v1";
  g_checksum_update(sum, domain, sizeof domain);
  g_checksum_update(sum, gid->data, (gssize)gid->len);
  return g_strdup_printf("mls/o/%.32s", g_checksum_get_string(sum));
}

static gchar *
origin_scope(GhMlsGroup *group)
{
  return origin_scope_for(&group->gid);
}

static void
set_origin(GhMlsGroup *group, gint64 origin)
{
  g_autofree gchar *scope = origin_scope(group);
  g_autoptr(GError) error = NULL;
  if (!gh_store_set_cursor(group->service->store, scope, "", origin, &error))
    g_message("Groundhog could not record where an encrypted group came from: %s",
              error->message);
}

/* Whether this device created the group: only by its record (set on create
 * and on join). A group without one -- from before the record, so only on
 * development installs -- counts as joined: nothing about its tree says for
 * sure that this device made it (W25 slice M re-review R1), and a group
 * someone else made is left as its creator chose. */
static gboolean
created_here(GhMlsGroup *group)
{
  g_autofree gchar *scope = origin_scope(group);
  gint64 origin = 0;
  return gh_store_get_cursor(group->service->store, scope, "", &origin, NULL) &&
         origin == ORIGIN_CREATED;
}

static gboolean
upgrade_permissive(void)
{
#ifdef GH_MLS_TEST_HOOKS
  return test_permissive_groups;
#else
  return FALSE;
#endif
}

static MarmotError
produce_require_self_remove(Marmot *marmot, const MarmotGroupId *gid, gpointer data, char **out)
{
  (void)data;
  return marmot_require_self_remove(marmot, gid, out);
}

static gboolean
upgrade_candidate(GhMlsGroup *group)
{
  return !upgrade_permissive() && running(group->service) && group->active && group->is_admin &&
    !group->leaving && group->upgrade_epoch != group->epoch + 1 && group->members &&
    g_strv_length(group->members) >= 2;
}

/* Workerless compatibility path. */
static gboolean
upgrade_wanted(GhMlsGroup *group)
{
  bool required = false, upgradable = false;
  return marmot_get_self_remove_requirement(group->service->marmot, &group->gid,
                                             &required, &upgradable) == MARMOT_OK &&
    upgradable && created_here(group);
}

static gboolean
caught_up(GhMlsGroup *group)
{
  return group->read == GH_MLS_READ_LIVE && all_relays_answered(group) &&
         g_hash_table_size(group->backfilling) == 0 && g_queue_is_empty(&group->backfill);
}

static void
upgrade_cancel(GhMlsGroup *group)
{
  if (group->upgrade_source) {
    gh_clock_source_remove(group->service->clock, group->upgrade_source);
    group->upgrade_source = 0;
  }
}

static void
upgrade_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)data;
  g_autoptr(GError) error = NULL;
  /* Superseded, refused or busy: a later epoch tries again. */
  if (!gh_mls_service_change_finish(GH_MLS_SERVICE(source), result, &error))
    g_debug("Groundhog did not require SelfRemove in a group: %s", error->message);
}

static void
stage_eligible_upgrade(GhMlsGroup *group)
{
  if (!upgrade_candidate(group) || !caught_up(group) || group->round || group->pending_commit)
    return;
  group->upgrade_epoch = group->epoch + 1;
  GhMlsService *self = group->service;
  GTask *task = op_task(self, OP_METADATA, group, NULL, upgrade_done, NULL,
                        gh_mls_service_change_finish);
  group->auto_change = TRUE;
  stage_change(task, group, produce_require_self_remove, NULL);
  if (!group->staging && !group->round && !group->pending_commit)
    group->auto_change = FALSE;
}

static gboolean
upgrade_fired(gpointer data)
{
  GhMlsGroup *group = data;
  group->upgrade_source = 0;
  /* Not caught up (any more): going live schedules it again; an ongoing
   * Commit's outcome does too. */
  if (upgrade_candidate(group) && caught_up(group) && !group->round && !group->pending_commit) {
    if (gh_store_has_worker(group->service->store))
      submit_eligibility(group, UPGRADE_FIRE_READ);
    else if (upgrade_wanted(group))
      stage_eligible_upgrade(group);
  }
  return G_SOURCE_REMOVE;
}

static void
upgrade_window(guint64 *min_ms, guint64 *max_ms, guint64 *stagger_ms)
{
  *min_ms = (guint64)GH_MLS_SERVICE_UPGRADE_DELAY_MIN_S * 1000;
  *max_ms = (guint64)GH_MLS_SERVICE_UPGRADE_DELAY_MAX_S * 1000;
  *stagger_ms = (guint64)GH_MLS_SERVICE_UPGRADE_STAGGER_S * 1000;
#ifdef GH_MLS_TEST_HOOKS
  if (test_upgrade_max_ms) {
    *min_ms = test_upgrade_min_ms;
    *max_ms = test_upgrade_max_ms;
    *stagger_ms = test_upgrade_stagger_ms;
  }
#endif
}

static void
upgrade_schedule(GhMlsGroup *group)
{
  if (group->upgrade_source || !caught_up(group) || !upgrade_candidate(group))
    return;
  GhMlsService *self = group->service;
  if (gh_store_has_worker(self->store) && !group->upgrade_known) {
    submit_eligibility(group, UPGRADE_SCHEDULE_READ);
    return;
  }
  if (!(group->upgrade_known ? group->epoch_upgrade : upgrade_wanted(group)))
    return;
  guint64 min_ms, max_ms, stagger_ms;
  upgrade_window(&min_ms, &max_ms, &stagger_ms);
  gint64 now_ms = now_s(self) * 1000;
  gint64 at_ms = now_ms + gh_clock_random_range(self->clock, (gint64)min_ms, (gint64)max_ms);
  /* Staggered: never within `stagger` of another group's. */
  if (self->upgrade_slot > 0)
    at_ms = MAX(at_ms, self->upgrade_slot + (gint64)stagger_ms);
  self->upgrade_slot = at_ms;
  group->upgrade_source = gh_clock_timeout_add(self->clock, (guint64)(at_ms - now_ms),
                                               upgrade_fired, group, NULL);
}

static void
eligibility_free(gpointer data)
{
  EligibilityRead *read = data;
  g_weak_ref_clear(&read->service);
  g_object_unref(read->group);
  g_free(read->id);
  g_free(read->origin_key);
  g_clear_pointer(&read->leavers, g_ptr_array_unref);
  g_free(read);
}

static gboolean
is_upgrade_read(EligibilityAction action)
{
  return action == UPGRADE_SCHEDULE_READ || action == UPGRADE_FIRE_READ;
}

static gboolean
read_eligibility(GhStore *store, gpointer data, GError **error)
{
  EligibilityRead *read = data;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &read->config, &storage, error);
  if (!engine)
    return FALSE;
  MarmotGroupId gid = {0};
  gboolean ok = TRUE;
  if (gid_from_hex(read->id, &gid)) {
    if (is_upgrade_read(read->action)) {
      bool required = false, upgradable = false;
      if (marmot_get_self_remove_requirement(engine, &gid, &required, &upgradable) == MARMOT_OK &&
          upgradable) {
        gint64 origin = 0;
        ok = gh_store_get_cursor(store, read->origin_key, "", &origin, error);
        read->ready = ok && origin == ORIGIN_CREATED;
      }
    } else {
      MarmotPendingProposal *proposals = NULL;
      size_t n = 0;
      if (marmot_get_pending_proposals(engine, &gid, &proposals, &n) == MARMOT_OK) {
        read->leavers = g_ptr_array_new_with_free_func(g_free);
        for (size_t i = 0; i < n; i++) {
          if (proposals[i].leave && !proposals[i].own)
            g_ptr_array_add(read->leavers, to_hex(proposals[i].sender, 32));
          read->ready |= proposals[i].committable;
        }
        marmot_pending_proposals_free(proposals);
      }
    }
  }
  GError *cause = gh_store_marmot_take_error(storage);
  if (cause) {
    if (ok)
      g_propagate_error(error, cause);
    else
      g_error_free(cause);
    ok = FALSE;
  }
  marmot_group_id_free(&gid);
  marmot_free(engine);
  return ok;
}

static void
eligibility_read(gpointer data, const GError *error)
{
  EligibilityRead *read = data;
  GhMlsGroup *group = read->group;
  group->eligibility_pending &= ~(1u << read->action);
  g_autoptr(GhMlsService) self = g_weak_ref_get(&read->service);
  if (!self || self->disposed || group->service != self || self->generation != read->generation ||
      !running(self) || !account_matches_model(self) || !group->active)
    return;
  gboolean upgrade = is_upgrade_read(read->action);
  if (self->run != read->run || group->epoch != read->epoch || group->order_revision != read->revision) {
    if (upgrade)
      upgrade_schedule(group);
    else
      departures_schedule(group);
    return;
  }
  if (error) {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_debug("Groundhog could not read group change eligibility: %s", error->message);
    return;
  }
  if (upgrade) {
    group->upgrade_known = TRUE;
    group->epoch_upgrade = read->ready;
    if (read->action == UPGRADE_SCHEDULE_READ)
      upgrade_schedule(group);
    else if (read->ready)
      stage_eligible_upgrade(group);
  } else {
    group->departures_known = TRUE;
    group->epoch_departures = read->ready;
    for (guint i = 0; read->leavers && i < read->leavers->len; i++)
      g_hash_table_add(group->leavers, g_strdup(read->leavers->pdata[i]));
    if (read->action == DEPARTURES_SCHEDULE_READ)
      departures_schedule(group);
    else if (read->ready)
      stage_eligible_departure(group);
  }
}

static void
submit_eligibility(GhMlsGroup *group, EligibilityAction action)
{
  if (group->eligibility_pending & (1u << action))
    return;
  GhMlsService *self = group->service;
  EligibilityRead *read = g_new0(EligibilityRead, 1);
  g_weak_ref_init(&read->service, self);
  read->group = g_object_ref(group);
  read->id = g_strdup(group->gid_hex);
  read->origin_key = is_upgrade_read(action) ? origin_scope(group) : NULL;
  read->generation = self->generation;
  read->run = self->run;
  read->epoch = group->epoch;
  read->revision = group->order_revision;
  read->action = action;
  read->config = marmot_config_default();
  read->config.allow_unproven_members = self->allow_unproven;
  read->config.keep_first_add_permissive = upgrade_permissive();
  group->eligibility_pending |= 1u << action;
  gh_store_submit_read(self->store, read_eligibility, eligibility_read, read, eligibility_free);
}

static void
leave_cancel(GhMlsGroup *group)
{
  if (group->leave_publish) {
    gh_relay_publish_cancel(group->leave_publish);
    g_clear_pointer(&group->leave_publish, gh_relay_publish_unref);
  }
}

static gboolean
leave_publish_free_idle(gpointer data)
{
  gh_relay_publish_unref(data);
  return G_SOURCE_REMOVE;
}

static void
leave_update(GhRelayPublish *publish, const GhRelayPublishResult *result, gpointer data)
{
  GhMlsGroup *group = data;
  if (publish == group->leave_publish && result->outcome == GH_RELAY_PUBLISH_ACCEPTED)
    group->leave_sent = TRUE;
}

static void
leave_done(GhRelayPublish *publish, const GhRelayPublishSummary *summary, gpointer data)
{
  GhMlsGroup *group = data;
  (void)summary;
  if (publish != group->leave_publish)
    return;
  group->leave_publish = NULL;
  g_idle_add(leave_publish_free_idle, publish);
  if (!group->leave_sent)
    schedule_retry(group->service);   /* resume_all() publishes it again */
}

/* Publishes our SelfRemove event `json` to the group relays until one takes
 * it (MIP-03: like any kind 445, ephemeral AUTH only). */
static void
leave_start(GhMlsGroup *group, const gchar *json)
{
  GhMlsService *self = group->service;
  if (g_strcmp0(group->leave_json, json) != 0) {
    leave_cancel(group);
    g_free(group->leave_json);
    group->leave_json = g_strdup(json);
    group->leave_sent = FALSE;
  }
  if (group->leave_sent || group->leave_publish || !running(self) || !group->relays ||
      !group->relays[0])
    return;
#ifdef GH_MLS_TEST_HOOKS
  test_leave_attempts++;
#endif
  g_autoptr(GError) error = NULL;
  GhRelayPublish *relay = gh_relay_publish_new(self->generation, json, leave_update, leave_done,
                                               group, &error);
  if (!relay) {
    g_warning("Groundhog cannot publish its leave: %s", error->message);
    return;
  }
  if (self->publish_deadline)
    gh_relay_publish_set_deadline(relay, self->publish_deadline);
  guint added = 0;
  for (guint i = 0; group->relays[i]; i++) {
    g_autoptr(GError) url_error = NULL;
    if (!gh_relay_publish_add_url(relay, group->relays[i], &url_error))
      continue;
    gh_auth_policy_apply_publish(self->policy, relay, GH_AUTH_PURPOSE_MLS_ROUTING,
                                 group->relays[i], NULL);
    added++;
  }
  if (!added) {
    gh_relay_publish_unref(relay);
    return;
  }
  group->leave_publish = relay;
  if (!gh_relay_publish_start(relay, &error)) {
    group->leave_publish = NULL;
    gh_relay_publish_unref(relay);
    g_warning("Groundhog cannot publish its leave: %s", error->message);
  }
}

/* While leaving: (re)publish the SelfRemove of the current epoch. libmarmot
 * returns the same bytes within an epoch and a fresh proposal for a new one
 * (member-departure.md); its leave request is durable, so this also resumes
 * a leave after a restart. */
/* Drop the leave and say why; sending works again (review L3). */
static void
leave_give_up(GhMlsGroup *group, GhMlsLeaveFailure why)
{
  GhMlsService *self = group->service;
  leave_cancel(group);
  if (marmot_cancel_leave(self->marmot, &group->gid) != MARMOT_OK)
    return;   /* still Leaving; the next pass tries again */
  group->leave_failure = why;
  group->leave_misses = 0;
  group->leave_admin_commit = FALSE;
  /* F3: clear the persisted miss counter. */
  g_autofree gchar *ms = leave_misses_scope(group);
  g_autoptr(GError) cursor_error = NULL;
  if (!gh_store_set_cursor(self->store, ms, "", 0, &cursor_error))
    g_message("Groundhog could not clear the encrypted-group leave counter: %s",
              cursor_error->message);
  g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_LEAVE_FAILED]);
  group_refresh(group);
}

typedef struct {
  GWeakRef service;
  GhMlsGroup *group;          /* owner context only */
  gchar *id, *counter, *json;
  guint64 generation, run, epoch, revision;
  MarmotConfig config;
  gboolean count_miss, applied;
  guint misses;
  GhMlsLeaveFailure failure;
  MarmotError verdict;
} LeaveRetry;

static void
leave_retry_free(gpointer data)
{
  LeaveRetry *retry = data;
  g_weak_ref_clear(&retry->service);
  g_object_unref(retry->group);
  g_free(retry->id);
  g_free(retry->counter);
  free(retry->json);
  g_free(retry);
}

static gboolean
leave_cannot_continue(MarmotError error)
{
  return error == MARMOT_ERR_ADMIN_CANNOT_LEAVE || error == MARMOT_ERR_UNSUPPORTED ||
    error == MARMOT_ERR_USE_AFTER_EVICTION || error == MARMOT_ERR_OWN_LEAF_NOT_FOUND ||
    error == MARMOT_ERR_GROUP_NOT_FOUND || error == MARMOT_ERR_DESERIALIZATION;
}

static gboolean
write_leave_retry(GhStore *store, gpointer data, GError **error)
{
  LeaveRetry *retry = data;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &retry->config, &storage, error);
  if (!engine)
    return FALSE;
  gboolean ok = TRUE;
  MarmotGroupId gid = {0};
  MarmotGroup *info = NULL;
  if (!gid_from_hex(retry->id, &gid))
    goto done;
  MarmotError rc = marmot_get_group(engine, &gid, &info);
  if (rc == MARMOT_ERR_GROUP_NOT_FOUND)
    goto done;
  if (rc != MARMOT_OK) {
    g_set_error(error, GH_MLS_COMMIT_ERROR, rc, "Reading the group for its leave: %s",
                marmot_error_string(rc));
    ok = FALSE;
    goto done;
  }
  if (!info || info->epoch != retry->epoch || info->state != MARMOT_GROUP_STATE_ACTIVE)
    goto done;

  if (retry->count_miss && retry->misses >= GH_MLS_SERVICE_LEAVE_REQUESTS) {
    retry->failure = GH_MLS_LEAVE_FAILURE_NOT_PROCESSED;
  } else {
    /* The counter and the new epoch's Leave are durable before publishing. */
    if (retry->count_miss && !gh_store_set_cursor(store, retry->counter, "", retry->misses, error)) {
      ok = FALSE;
      goto done;
    }
    retry->verdict = marmot_self_remove(engine, &gid, &retry->json);
    if (leave_cannot_continue(retry->verdict))
      retry->failure = GH_MLS_LEAVE_FAILURE_CANNOT_CONTINUE;
  }
  if (retry->failure != GH_MLS_LEAVE_FAILURE_NONE) {
    rc = marmot_cancel_leave(engine, &gid);
    if (rc != MARMOT_OK) {
      g_set_error(error, GH_MLS_COMMIT_ERROR, rc, "Cancelling the group's leave: %s",
                  marmot_error_string(rc));
      ok = FALSE;
      goto done;
    }
    ok = gh_store_set_cursor(store, retry->counter, "", 0, error);
  }
  retry->applied = ok;
done:;
  GError *cause = gh_store_marmot_take_error(storage);
  if (cause) {
    if (ok)
      g_propagate_error(error, cause);
    else
      g_error_free(cause);
    ok = FALSE;
  }
  marmot_group_free(info);
  marmot_group_id_free(&gid);
  marmot_free(engine);
  return ok;
}

static void
leave_retry_written(gpointer data, const GError *error)
{
  LeaveRetry *retry = data;
  GhMlsGroup *group = retry->group;
  group->leave_work_pending = FALSE;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&retry->service);
  if (!self || self->disposed || group->service != self ||
      self->generation != retry->generation || !account_matches_model(self) || !group->active || !group->leaving)
    return;
  if (!error && retry->applied && retry->count_miss)
    group->leave_misses = MAX(group->leave_misses, retry->misses);
  if (group->order_revision != retry->revision || group->epoch != retry->epoch) {
    leave_continue(group);
    return;
  }
  if (error || !retry->applied) {
    if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_message("Groundhog could not continue its encrypted-group leave: %s", error->message);
    schedule_retry(self);
    return;
  }
  if (retry->failure != GH_MLS_LEAVE_FAILURE_NONE) {
    leave_cancel(group);
    group->leave_misses = 0;
    group->leave_admin_commit = FALSE;
    group->leave_failure = retry->failure;
    group->leaving = FALSE;
    g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_LEAVING]);
    g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_LEAVE_FAILED]);
    return;
  }
  if (retry->count_miss)
    group->leave_admin_commit = FALSE;
  if (!running(self) || self->run != retry->run) {
    leave_continue(group);
    return;
  }
  if (retry->verdict == MARMOT_OK && retry->json)
    leave_start(group, retry->json);
  else
    schedule_retry(self);
}

static void
submit_leave_retry(GhMlsGroup *group)
{
  if (group->leave_work_pending)
    return;
  GhMlsService *self = group->service;
  LeaveRetry *retry = g_new0(LeaveRetry, 1);
  g_weak_ref_init(&retry->service, self);
  retry->group = g_object_ref(group);
  retry->id = g_strdup(group->gid_hex);
  retry->counter = leave_misses_scope(group);
  retry->generation = self->generation;
  retry->run = self->run;
  retry->epoch = group->epoch;
  retry->revision = group->order_revision;
  retry->count_miss = group->leave_admin_commit && group->leave_via_admin;
  retry->misses = group->leave_misses + retry->count_miss;
  retry->config = marmot_config_default();
  retry->config.allow_unproven_members = self->allow_unproven;
  retry->config.keep_first_add_permissive = upgrade_permissive();
  group->leave_work_pending = TRUE;
  gh_store_submit_metadata(self->store, write_leave_retry, leave_retry_written, retry, leave_retry_free);
}

static void
leave_continue(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  if (!running(self) || !group->active || !group->leaving)
    return;
  if (gh_store_has_worker(self->store)) {
    submit_leave_retry(group);
    return;
  }
  /* Re-review R1: an admin's Commit moved the group on and kept us -- our
   * Remove request was not acted on (MDK 0.8's admin auto-commit drops it
   * and commits nothing). Request once more; after a second such Commit,
   * stop: the admin's app does not process it. */
  if (group->leave_admin_commit && group->leave_via_admin) {
    guint next_miss = group->leave_misses + 1;
    if (next_miss >= GH_MLS_SERVICE_LEAVE_REQUESTS) {
      group->leave_admin_commit = FALSE;
      g_message("Groundhog stopped asking the admins to remove the account: no admin acted on it");
      leave_give_up(group, GH_MLS_LEAVE_FAILURE_NOT_PROCESSED);
      return;
    }
    /* Persist before counting the miss or making another Remove request.
     * On an I/O failure the pending Commit is retried, not silently treated
     * as a durable miss. The cursor statement auto-commits. */
    g_autofree gchar *ms = leave_misses_scope(group);
    g_autoptr(GError) cursor_error = NULL;
    if (!gh_store_set_cursor(self->store, ms, "", (gint64)next_miss, &cursor_error)) {
      g_message("Groundhog could not save the encrypted-group leave counter: %s",
                cursor_error->message);
      schedule_retry(self);
      return;
    }
    group->leave_misses = next_miss;
    group->leave_admin_commit = FALSE;
  }
  char *json = NULL;
  MarmotError err = marmot_self_remove(self->marmot, &group->gid, &json);
  if (err == MARMOT_OK && json) {
    leave_start(group, json);
  } else if (leave_cannot_continue(err)) {
    /* Definitive (review L3, N4, F4): this leave cannot go on.  The last
     * three are persistent in practice (our leaf was blanked, the group
     * was dropped, or the leave record is corrupted).  Say so and stop
     * blocking sends, rather than retrying forever. */
    g_message("Groundhog stopped leaving an encrypted group: %s", marmot_error_string(err));
    leave_give_up(group, GH_MLS_LEAVE_FAILURE_CANNOT_CONTINUE);
  } else {
    /* Transient (storage, a pending change of ours): keep the leave and
     * try again on the next pass (review N4). */
    g_debug("Groundhog will retry its leave: %s", marmot_error_string(err));
    schedule_retry(self);
  }
  free(json);
}

static gboolean
check_running(GhMlsService *self, GError **error)
{
  if (running(self))
    return TRUE;
  g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_INACTIVE,
                      "Encrypted groups work only for the active account, online");
  return FALSE;
}

/* PD-8/PT-8: the default consent is an accepted, non-request NIP-17 room
 * with the person. */
static gboolean
may_look_up(GhMlsService *self, const gchar *pubkey)
{
  if (self->may_look_up)
    return self->may_look_up(pubkey, self->consent_data);
  if (!account_matches_model(self))
    return FALSE;
  GListModel *model = G_LIST_MODEL(self->conversations);
  guint n = g_list_model_get_n_items(model);
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhConversation) room = g_list_model_get_item(model, i);
    if (gh_conversation_get_backend(room) == GH_CONVERSATION_BACKEND_NIP17 &&
        !gh_conversation_get_is_request(room) &&
        g_strv_contains(gh_conversation_get_peers(room), pubkey))
      return TRUE;
  }
  return FALSE;
}

static GStrv
discovery_relays(GhMlsService *self)
{
  g_autoptr(GStrvBuilder) out = g_strv_builder_new();
  g_auto(GStrv) urls = self->settings ? g_settings_get_strv(self->settings, "discovery-relays")
                                      : NULL;
  for (guint i = 0; urls && urls[i]; i++)
    if (gh_relay_url_validate(urls[i], NULL))
      g_strv_builder_add(out, urls[i]);
  return g_strv_builder_end(out);
}

static void create_group_now(GTask *task);

static void
invitees_ready(GTask *task)
{
  Op *op = g_task_get_task_data(task);
  if (op_return_if_stopped(task)) {
    g_object_unref(task);
    return;
  }
  if (op->error) {
    g_task_return_error(task, g_steal_pointer(&op->error));
    g_object_unref(task);
    return;
  }
  GhMlsService *self = g_task_get_source_object(task);
  if (!running(self)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The account changed before the invitation was sent");
    g_object_unref(task);
    return;
  }
  /* The group's format (nostrc-lf62): a new group is adopted when every
   * invitee has an adopted KeyPackage, and falls back to the MDK 0.8 one only
   * when someone has no adopted one; an existing group keeps its own. The
   * two cannot be mixed: an MLS group has one profile, and an adopted-only
   * and a legacy-only invitee have no format in common. */
  guint n = op->people ? g_strv_length(op->people) : 0;
  guint adopted_count = 0, legacy_count = 0;
  for (guint i = 0; i < n; i++) {
    adopted_count += g_ptr_array_index(op->adopted_packages, i) != NULL;
    legacy_count += g_ptr_array_index(op->legacy_packages, i) != NULL;
  }
  if (op->kind == OP_CREATE && op->expected >= 0) {
    /* The format New Group showed (review M2): the lookups at creation must
     * agree. A KeyPackage gone missing since the check (a relay withholding
     * it, a lookup timing out) never turns the group into an older-format
     * one unseen; the user reviews the choice instead. */
    op->adopted = op->expected == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED;
    if ((op->adopted ? adopted_count : legacy_count) != n) {
      g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_FORMAT_CHANGED,
                              "An invitee's KeyPackages changed since they were checked");
      g_object_unref(task);
      return;
    }
  } else if (op->kind == OP_CREATE) {
    op->adopted = adopted_count == n;
    if (!op->adopted && legacy_count != n) {
      g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_MIXED_PROFILE,
                              "Some invitees use only the newer group format and others only "
                              "the older one");
      g_object_unref(task);
      return;
    }
  } else {
    op->adopted = op->group->adopted;
    if ((op->adopted ? adopted_count : legacy_count) != n) {
      g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_PROFILE_MISMATCH,
                              "An invitee has no KeyPackage in this group's format");
      g_object_unref(task);
      return;
    }
  }
  GPtrArray *chosen = op->adopted ? op->adopted_packages : op->legacy_packages;
  for (guint i = 0; i < n; i++)
    g_ptr_array_add(op->key_packages, g_strdup(g_ptr_array_index(chosen, i)));
#if GH_MLS_SERVICE_ACCOUNT_PROOF
  /* While the account requires proofs (VERIFIED_ONLY_KEY), an invitee whose
   * app cannot prove their account (MDK 0.8, libmarmot <= 0.9.0) is refused
   * before anything is made: libmarmot refuses the Add too, but only after a
   * creation stored the account's group of one, which then stayed listed
   * although the UI says nothing was changed (nostrc-7gx7). By default such
   * an invitee is added (nostrc-6ukh); a proof that does not verify is
   * refused either way. libmarmot still judges the whole tree of an Add.
   * Only MDK 0.8 KeyPackages can lack the proof: the adopted profile's
   * validation requires and verifies it. */
  if (!op->adopted) {
    for (guint i = 0; i < op->key_packages->len; i++) {
      bool proven = false;
      MarmotError err =
        marmot_key_package_event_has_account_proof(op->key_packages->pdata[i], &proven);
      if (err != MARMOT_OK || (!proven && !self->allow_unproven)) {
        GError *error = NULL;
        marmot_fail(self, err == MARMOT_OK ? MARMOT_ERR_KEY_PACKAGE_IDENTITY : err,
                    "Nobody was invited", &error);
        g_task_return_error(task, error);
        g_object_unref(task);
        return;
      }
    }
  }
#endif
  if (op->kind == OP_CREATE) {
    create_group_now(task);
    return;
  }
  remember_own_evidence(op->group, op->key_packages);
  stage_change(task, op->group, produce_add, op->key_packages);
}

typedef struct {
  GTask *task; /* borrowed; the operation waits for every lookup */
  guint index;
} InviteeLookup;

static void
lookup_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  InviteeLookup *lookup = data;
  GTask *task = lookup->task;
  Op *op = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMlsKeyPackage) kp = gh_mls_key_package_lookup_finish(result, &error);
  GhMlsService *self = g_task_get_source_object(task);
  if (kp && !g_cancellable_is_cancelled(op->cancel.combined) &&
      op->run == self->run && op->generation == self->generation) {
    /* Both formats, whichever the group uses: current evidence only. */
    if (kp->adopted) {
      g_ptr_array_index(op->adopted_packages, lookup->index) = g_strdup(kp->event_json);
      remember_key_package(self, kp->event_json);
    }
    if (kp->legacy_event_json) {
      g_ptr_array_index(op->legacy_packages, lookup->index) = g_strdup(kp->legacy_event_json);
      remember_key_package(self, kp->legacy_event_json);
    }
  } else if (!op->error) {
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
      op->error = g_error_new(GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_KEY_PACKAGE,
                              "%s", error->message);
    else if (error)
      op->error = g_steal_pointer(&error);
  }
  g_free(lookup);
  if (--op->lookups == 0)
    invitees_ready(task);
}

/* Consent first (nothing is looked up for anyone when one invitee is not
 * accepted), then one KeyPackage lookup per invitee. */
static void
look_up_invitees(GTask *task)
{
  GhMlsService *self = g_task_get_source_object(task);
  Op *op = g_task_get_task_data(task);
  guint n = op->people ? g_strv_length(op->people) : 0;
  if (n == 0 || n > GH_MLS_SERVICE_MAX_INVITEES) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invite 1 to %d people at a time", GH_MLS_SERVICE_MAX_INVITEES);
    g_object_unref(task);
    return;
  }
  for (guint i = 0; i < n; i++) {
    if (!lower_hex64(op->people[i]) || g_str_equal(op->people[i], self->account)) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                              "An invitee is not another person's hex public key");
      g_object_unref(task);
      return;
    }
    if (!may_look_up(self, op->people[i])) {
      g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_CONSENT,
                              "Only accepted contacts can be invited");
      g_object_unref(task);
      return;
    }
  }
  g_auto(GStrv) sources = discovery_relays(self);
  /* Never on the group's relays (nostrc-0bdg): they would learn whom the
   * group is about to add. The new group's relays, or every relay the group
   * is read at -- an earlier address's too (nostrc-ms4d review L3). */
  const gchar *const *group_relays = op->relays ? (const gchar *const *)op->relays
                                   : op->group  ? (const gchar *const *)op->group->read_relays
                                                : NULL;
  op->adopted_packages = g_ptr_array_new_with_free_func(g_free);
  op->legacy_packages = g_ptr_array_new_with_free_func(g_free);
  g_ptr_array_set_size(op->adopted_packages, n);
  g_ptr_array_set_size(op->legacy_packages, n);
  op->lookups = n;
  for (guint i = 0; i < n; i++) {
    InviteeLookup *lookup = g_new0(InviteeLookup, 1);
    lookup->task = task;
    lookup->index = i;
    gh_mls_key_package_lookup_async(self->accounts, (const gchar *const *)sources, group_relays,
                                    op->people[i], self->lookup_deadline, op->cancel.combined,
                                    lookup_done, lookup);
  }
}

static GStrv
lowercase_unique(const gchar *const *items)
{
  g_autoptr(GPtrArray) out = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; items && items[i]; i++) {
    gchar *lower = g_ascii_strdown(items[i], -1);
    if (g_ptr_array_find_with_equal_func(out, lower, g_str_equal, NULL))
      g_free(lower);
    else
      g_ptr_array_add(out, lower);
  }
  g_ptr_array_add(out, NULL);
  return (GStrv)g_ptr_array_steal(out, NULL);
}

static GTask *
op_task(GhMlsService *self, OpKind kind, GhMlsGroup *group, GCancellable *cancellable,
        GAsyncReadyCallback callback, gpointer user_data, gpointer tag)
{
  GTask *task = g_task_new(self, cancellable, callback, user_data);
  g_task_set_source_tag(task, tag);
  Op *op = g_new0(Op, 1);
  op->kind = kind;
  op->expected = -1;
  op->group = group ? g_object_ref(group) : NULL;
  op->key_packages = g_ptr_array_new_with_free_func(g_free);
  op->generation = self->generation;
  op->run = self->run;
  lookup_cancellation_init(&op->cancel, cancellable, self->cancellable);
  g_task_set_task_data(task, op, op_free);
  return task;
}

static void
create_group_now(GTask *task)
{
  GhMlsService *self = g_task_get_source_object(task);
  Op *op = g_task_get_task_data(task);
  if (op_return_if_stopped(task)) {
    g_object_unref(task);
    return;
  }
  guint n_relays = g_strv_length(op->relays);
  uint8_t admins[1][32];
  memcpy(admins[0], self->account_key, 32);
  MarmotGroupConfig config = {
    .name = op->name,
    .description = op->description,
    .admin_pubkeys = admins,
    .admin_count = 1,
    .relay_urls = op->relays,
    .relay_count = n_relays,
  };
  MarmotCreateGroupResult created;
  memset(&created, 0, sizeof created);
  g_autoptr(GError) error = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, &error)) {
    g_task_return_error(task, g_steal_pointer(&error));
    g_object_unref(task);
    return;
  }
  /* The account alone first (applied at once: nobody else sees it); the
   * invitees join through one published Add Commit. */
  MarmotError err = op->adopted
    ? marmot_create_group_for_profile(self->marmot, MARMOT_GROUP_PROFILE_ADOPTED,
                                      self->account_key, NULL, NULL, NULL, NULL, 0, &config,
                                      &created)
    : marmot_create_group(self->marmot, self->account_key, NULL, 0, &config, &created);
  if (err == MARMOT_OK)
    err = marmot_merge_pending_commit(self->marmot, &created.group->mls_group_id);
  /* nostrc-46k7: bake the creator's Blossom servers into the new adopted
   * group as its 0x800b media policy, so members know where to fetch and
   * upload the group picture and attachments.  The user consented to these
   * servers (Preferences → Attachments); we never inject a built-in default
   * (privacy charter D6).  The commit is merged locally before anyone sees
   * the group -- the Add (below) is the first published event. */
  if (err == MARMOT_OK && op->adopted && self->settings) {
    g_auto(GStrv) servers = gh_store_social_dup_servers(self->store, NULL);
    guint n_servers = servers ? g_strv_length(servers) : 0;
    if (n_servers > 0) {
      g_autofree MarmotMediaBlobEndpoint *eps = g_new0(MarmotMediaBlobEndpoint, n_servers);
      for (guint i = 0; i < n_servers; i++) {
        eps[i].locator_kind = (char *)MARMOT_MEDIA_LOCATOR_BLOSSOM_V1;
        eps[i].base_url = servers[i];
      }
      char *kinds[] = { (char *)MARMOT_MEDIA_LOCATOR_BLOSSOM_V1, NULL };
      MarmotGroupMediaPolicy policy = { kinds, 1, eps, n_servers };
      g_autofree char *policy_json = NULL;
      err = marmot_update_group_media_policy(self->marmot,
                                             &created.group->mls_group_id,
                                             &policy, &policy_json);
      if (err == MARMOT_OK)
        err = marmot_merge_pending_commit(self->marmot, &created.group->mls_group_id);
    }
  }
  g_autofree gchar *gid_hex = err == MARMOT_OK
    ? to_hex(created.group->mls_group_id.data, created.group->mls_group_id.len) : NULL;
  if (err != MARMOT_OK ||
      !gh_store_mls_save_room(self->store, gid_hex, op->name ? op->name : "", NULL, &error) ||
      !gh_store_commit(self->store, &error)) {
    if (err != MARMOT_OK)
      marmot_fail(self, err, "The group could not be created", &error);
    gh_store_rollback(self->store);
    marmot_create_group_result_free(&created);
    g_task_return_error(task, g_steal_pointer(&error));
    g_object_unref(task);
    return;
  }
  GhMlsGroup *group = ensure_group(self, &created.group->mls_group_id);
  marmot_create_group_result_free(&created);
  op->group = g_object_ref(group);
  set_floor(group, now_s(self));
  set_origin(group, ORIGIN_CREATED);   /* nostrc-8ndz */
  save_cursor(group, now_s(self));
  group_subscribe(group);
  remember_own_evidence(group, op->key_packages);
  stage_change(task, group, produce_add, op->key_packages);
}

static gboolean
relays_valid(const gchar *const *relays, GError **error)
{
  guint n = relays ? g_strv_length((gchar **)relays) : 0;
  if (n == 0 || n > MAX_GROUP_RELAYS) {
    g_set_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                "A group needs 1 to %d relays", MAX_GROUP_RELAYS);
    return FALSE;
  }
  for (guint i = 0; i < n; i++)
    if (!gh_relay_url_validate(relays[i], error))
      return FALSE;
  return TRUE;
}

static void
create_group(GhMlsService *self, const gchar *name, const gchar *description,
             const gchar *const *relays, const gchar *const *invitees, gint expected,
             GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
  GTask *task = op_task(self, OP_CREATE, NULL, cancellable, callback, user_data,
                        gh_mls_service_create_group_async);
  Op *op = g_task_get_task_data(task);
  op->expected = expected;
  GError *error = NULL;
  if (!check_running(self, &error) || !relays_valid(relays, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  if (!identity_ready(self)) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NOT_ENROLLED,
                            "Encrypted groups on this device wait for your signer to approve "
                            "them");
    g_object_unref(task);
    return;
  }
  /* A DM (Marmot DM, WN's shape) has no name (empty string → stored as
   * NULL, checked by group_is_dm()); a group must have one. NULL name is
   * always rejected; empty is allowed (the caller decides). */
  if (!name || (*name && !g_utf8_validate(name, -1, NULL)) ||
      (description && !g_utf8_validate(description, -1, NULL))) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "A group needs a name");
    g_object_unref(task);
    return;
  }
  op->name = g_strdup(name);
  op->description = g_strdup(description);
  op->relays = g_strdupv((gchar **)relays);
  op->people = lowercase_unique(invitees);
  look_up_invitees(task);
}

void
gh_mls_service_create_group_async(GhMlsService *self, const gchar *name,
                                  const gchar *description, const gchar *const *relays,
                                  const gchar *const *invitees, GCancellable *cancellable,
                                  GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  create_group(self, name, description, relays, invitees, -1, cancellable, callback, user_data);
}

void
gh_mls_service_create_group_in_format_async(GhMlsService *self, const gchar *name,
                                            const gchar *description,
                                            const gchar *const *relays,
                                            const gchar *const *invitees,
                                            GhMlsKeyPackageFormat format,
                                            GCancellable *cancellable,
                                            GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  g_return_if_fail(format < GH_MLS_KEY_PACKAGE_N_FORMATS);
  create_group(self, name, description, relays, invitees, (gint)format, cancellable, callback,
               user_data);
}


GhMlsGroup *
gh_mls_service_create_group_finish(GhMlsService *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

static gboolean
check_change(GhMlsService *self, GhMlsGroup *group, GError **error)
{
  if (!check_running(self, error))
    return FALSE;
  if (!GH_IS_MLS_GROUP(group) || group->service != self || !group->active) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "Not an active group of this account");
    return FALSE;
  }
  if (!group->is_admin) {
    g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NOT_ADMIN,
                        "Only a group admin can change the group");
    return FALSE;
  }
  return TRUE;
}

void
gh_mls_service_add_members_async(GhMlsService *self, GhMlsGroup *group,
                                 const gchar *const *invitees, GCancellable *cancellable,
                                 GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_ADD, group, cancellable, callback, user_data,
                        gh_mls_service_change_finish);
  Op *op = g_task_get_task_data(task);
  GError *error = NULL;
  if (!check_change(self, group, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  op->people = lowercase_unique(invitees);
  for (guint i = 0; op->people[i]; i++)
    if (g_strv_contains((const gchar *const *)group->members, op->people[i])) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_EXISTS,
                              "Someone invited is already a member");
      g_object_unref(task);
      return;
    }
  look_up_invitees(task);
}

void
gh_mls_service_remove_members_async(GhMlsService *self, GhMlsGroup *group,
                                    const gchar *const *members, GCancellable *cancellable,
                                    GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_REMOVE, group, cancellable, callback, user_data,
                        gh_mls_service_change_finish);
  Op *op = g_task_get_task_data(task);
  GError *error = NULL;
  if (!check_change(self, group, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  op->people = lowercase_unique(members);
  guint n = g_strv_length(op->people);
  g_autoptr(GArray) keys = g_array_sized_new(FALSE, TRUE, 32, n);
  for (guint i = 0; i < n; i++) {
    guint8 key[32];
    if (!lower_hex64(op->people[i]) || g_str_equal(op->people[i], self->account) ||
        !g_strv_contains((const gchar *const *)group->members, op->people[i]) ||
        !nostr_hex2bin(key, op->people[i], sizeof key)) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                              "Only other current members can be removed");
      g_object_unref(task);
      return;
    }
    g_array_append_vals(keys, key, 1);
  }
  if (n == 0) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Nobody to remove");
    g_object_unref(task);
    return;
  }
  op->keys = g_steal_pointer(&keys);
  stage_change(task, group, produce_remove, op);
}

void
gh_mls_service_update_metadata_async(GhMlsService *self, GhMlsGroup *group, const gchar *name,
                                     const gchar *description, GCancellable *cancellable,
                                     GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_METADATA, group, cancellable, callback, user_data,
                        gh_mls_service_change_finish);
  GError *error = NULL;
  if (!check_change(self, group, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  if ((!name && !description) || (name && (!*name || !g_utf8_validate(name, -1, NULL))) ||
      (description && !g_utf8_validate(description, -1, NULL))) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Nothing valid to change");
    g_object_unref(task);
    return;
  }
  Op *op = g_task_get_task_data(task);
  op->name = g_strdup(name);
  op->description = g_strdup(description);
  stage_change(task, group, produce_metadata, op);
}

void
gh_mls_service_set_admins_async(GhMlsService *self, GhMlsGroup *group,
                                const gchar *const *admins, GCancellable *cancellable,
                                GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_METADATA, group, cancellable, callback, user_data,
                        gh_mls_service_change_finish);
  Op *op = g_task_get_task_data(task);
  GError *error = NULL;
  if (!check_change(self, group, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  op->people = lowercase_unique(admins);
  guint n = g_strv_length(op->people);
  g_autofree guint8 *key_bytes = g_malloc0(MAX(n, 1) * 32);
  uint8_t (*keys)[32] = (uint8_t (*)[32])key_bytes;
  for (guint i = 0; i < n; i++) {
    if (!lower_hex64(op->people[i]) ||
        !g_strv_contains((const gchar *const *)group->members, op->people[i]) ||
        !nostr_hex2bin(keys[i], op->people[i], 32)) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                              "Admins must be current members");
      g_object_unref(task);
      return;
    }
  }
  if (n == 0 || n > 1000) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "A group has 1 to 1000 admins");
    g_object_unref(task);
    return;
  }
  op->keys = g_array_sized_new(FALSE, FALSE, 32, n);
  g_array_append_vals(op->keys, key_bytes, n);
  stage_change(task, group, produce_metadata, op);
}

void
gh_mls_service_set_relays_async(GhMlsService *self, GhMlsGroup *group,
                                const gchar *const *relays, GCancellable *cancellable,
                                GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_METADATA, group, cancellable, callback, user_data,
                        gh_mls_service_change_finish);
  Op *op = g_task_get_task_data(task);
  GError *error = NULL;
  if (!check_change(self, group, &error) || !relays_valid(relays, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  op->relays = g_strdupv((gchar **)relays);
  stage_change(task, group, produce_metadata, op);
}

GPtrArray *
gh_mls_service_dup_message_targets(GhMlsService *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  const gchar *gid = gh_message_get_group_id(message);
  const gchar *rumor = gh_message_get_rumor_id(message);
  gint64 conversation_id = 0, outbox_id = 0;
  if (!running(self) || !gid || !rumor ||
      !gh_store_find_conversation(self->store, GH_STORE_BACKEND_MLS, gid, &conversation_id, NULL) ||
      !gh_store_outbox_find_by_rumor(self->store, conversation_id, rumor, &outbox_id, NULL))
    return NULL;
  g_autoptr(GhStoreOutboxEntry) entry = gh_store_outbox_load(self->store, outbox_id, NULL);
  for (guint i = 0; entry && i < entry->events->len; i++) {
    GhStoreOutboxEvent *event = g_ptr_array_index(entry->events, i);
    if (event->role == GH_STORE_OUTBOX_ROLE_MLS_MESSAGE)
      return g_ptr_array_ref(event->targets);
  }
  return NULL;
}

gboolean
gh_mls_service_get_adopted(GhMlsService *self, GhMlsGroup *group)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!running(self) || !GH_IS_MLS_GROUP(group) || group->service != self)
    return FALSE;
  MarmotGroupProfile profile = MARMOT_GROUP_PROFILE_LEGACY;
  return marmot_get_group_profile(self->marmot, &group->gid, &profile) == MARMOT_OK &&
         profile == MARMOT_GROUP_PROFILE_ADOPTED;
}

gboolean
gh_mls_service_get_components(GhMlsService *self, GhMlsGroup *group,
                              MarmotGroupComponents *out, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  g_return_val_if_fail(out != NULL, FALSE);
  memset(out, 0, sizeof *out);
  if (!check_running(self, error))
    return FALSE;
  if (!GH_IS_MLS_GROUP(group) || group->service != self) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "Not a group of this account");
    return FALSE;
  }
  drop_stale_error(self);
  MarmotError err = marmot_get_group_components(self->marmot, &group->gid, out);
  if (err == MARMOT_ERR_UNSUPPORTED) {
    g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_UNSUPPORTED,
                        "Groundhog reads no app components of this older kind of group");
    return FALSE;
  }
  return err == MARMOT_OK || marmot_fail(self, err, "The group's settings can't be read", error);
}

void
gh_mls_service_set_image_async(GhMlsService *self, GhMlsGroup *group,
                               const MarmotGroupBlossomImage *image, GCancellable *cancellable,
                               GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_METADATA, group, cancellable, callback, user_data,
                        gh_mls_service_change_finish);
  Op *op = g_task_get_task_data(task);
  GError *error = NULL;
  if (!check_change(self, group, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  /* A legacy (0xF2EE) group: libmarmot writes no MIP-01 image fields (its
   * group may still have a picture others set; nostrc-g5zw). */
  if (!gh_mls_service_get_adopted(self, group)) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_UNSUPPORTED,
                            "Groundhog can't change the picture of this older kind of group");
    g_object_unref(task);
    return;
  }
  if (image && image->present) {
    op->image = *image;
    /* libmarmot's clear free()s it (W25 review N9). */
    op->image.media_type = image->media_type ? strdup(image->media_type) : NULL;
    if (!op->image.media_type) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                              "A picture needs its type");
      g_object_unref(task);
      return;
    }
  }
  stage_change(task, group, produce_image, op);
}

static MarmotError
produce_media_policy(Marmot *marmot, const MarmotGroupId *gid, gpointer data, char **out)
{
  Op *op = data;
  char *kinds[] = { (char *)MARMOT_MEDIA_LOCATOR_BLOSSOM_V1, NULL };
  guint n = g_strv_length(op->relays);
  g_autofree MarmotMediaBlobEndpoint *endpoints = g_new0(MarmotMediaBlobEndpoint, MAX(n, 1));
  for (guint i = 0; i < n; i++) {
    endpoints[i].locator_kind = (char *)MARMOT_MEDIA_LOCATOR_BLOSSOM_V1;
    endpoints[i].base_url = op->relays[i];
  }
  MarmotGroupMediaPolicy policy = { kinds, 1, endpoints, n };
  return marmot_update_group_media_policy(marmot, gid, &policy, out);
}

void
gh_mls_service_set_media_policy_async(GhMlsService *self, GhMlsGroup *group,
                                           const gchar *const *endpoints,
                                           GCancellable *cancellable,
                                           GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_METADATA, group, cancellable, callback, user_data,
                        gh_mls_service_change_finish);
  Op *op = g_task_get_task_data(task);
  GError *error = NULL;
  if (!check_change(self, group, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  op->relays = g_strdupv((gchar **)endpoints);
  stage_change(task, group, produce_media_policy, op);
}

void
gh_mls_service_clear_avatar_url_async(GhMlsService *self, GhMlsGroup *group,
                                      GCancellable *cancellable, GAsyncReadyCallback callback,
                                      gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_METADATA, group, cancellable, callback, user_data,
                        gh_mls_service_change_finish);
  Op *op = g_task_get_task_data(task);
  GError *error = NULL;
  if (!check_change(self, group, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  if (!gh_mls_service_get_adopted(self, group)) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_UNSUPPORTED,
                            "Groundhog can't change the picture of this older kind of group");
    g_object_unref(task);
    return;
  }
  op->clear_avatar_url = TRUE;
  stage_change(task, group, produce_image, op);
}

gboolean
gh_mls_service_change_finish(GhMlsService *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
  return g_task_propagate_boolean(G_TASK(result), error);
}

gboolean
gh_mls_service_change_was_staged(GAsyncResult *result)
{
  g_return_val_if_fail(G_IS_TASK(result), FALSE);
  return g_object_get_data(G_OBJECT(result), "gh-mls-change-staged") != NULL;
}

/* ---- Deliveries: sends and Welcome wraps ----------------------------------------------- */

struct _Delivery {
  GhMlsService *service;
  gchar *key;                /* in self->deliveries */
  gboolean welcome;
  GhMlsGroup *group;         /* ref */
  guint8 welcome_id[32];
  gchar *recipient;          /* a Welcome's invitee */
  gint64 outbox_id;
  gint64 outbox_event_id;
  GhMessage *message;        /* a send's listed message, when there is one */
  GhRelayPublish *relay;
  gboolean accepted;
  gboolean terminal_only;    /* every answer so far was a final refusal */
  guint welcome_attempts;    /* the attempt count when the sealed wrap was loaded */
};

static void
delivery_free(gpointer data)
{
  Delivery *delivery = data;
  if (delivery->relay) {
    gh_relay_publish_cancel(delivery->relay);
    gh_relay_publish_unref(delivery->relay);
  }
  g_clear_object(&delivery->group);
  g_clear_object(&delivery->message);
  g_free(delivery->recipient);
  g_free(delivery->key);
  g_free(delivery);
}

static gboolean
delivery_free_idle(gpointer data)
{
  delivery_free(data);
  return G_SOURCE_REMOVE;
}

/* From the delivery's own publish callback: out of the table now (a new
 * delivery may take its key), freed once the callback returned. */
static void
delivery_drop(Delivery *delivery)
{
  GhMlsService *self = delivery->service;
  gpointer key = NULL, value = NULL;
  if (g_hash_table_lookup_extended(self->deliveries, delivery->key, &key, &value) &&
      value == delivery) {
    g_hash_table_steal(self->deliveries, delivery->key);
    g_free(key);
  }
  g_idle_add(delivery_free_idle, delivery);
}

static void
set_status(Delivery *delivery, GhMessageStatus status)
{
  if (delivery->message)
    gh_message_set_status(delivery->message, status);
}

/* One transition; count: this ends a publish round (one attempt). */
static void
outbox_set(GhMlsService *self, gint64 outbox_id, GhStoreOutboxState state, const gchar *reason,
           gboolean count)
{
  GhStoreOutboxUpdate update = { .state = state, .last_error = reason, .count_attempt = count };
  g_autoptr(GError) error = NULL;
  if (!gh_store_outbox_update(self->store, outbox_id, &update, &error))
    g_debug("Groundhog could not update an encrypted-group outbox entry: %s", error->message);
}

/* The invitee's inbox relay accepted the Welcome: marked sent in libmarmot
 * and settled in the outbox, together. */
static void
welcome_delivered(Delivery *delivery)
{
  GhMlsService *self = delivery->service;
  g_autoptr(GError) error = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, &error)) {
    g_message("Groundhog could not record a sent invitation: %s", error->message);
    return;
  }
  MarmotError err = marmot_mark_welcomes_sent(self->marmot, &delivery->group->gid,
                                              (const uint8_t (*)[32])delivery->welcome_id, 1);
  GhStoreOutboxUpdate update = { .state = GH_STORE_OUTBOX_SETTLED, .count_attempt = TRUE };
  if (err != MARMOT_OK || !gh_store_outbox_update(self->store, delivery->outbox_id, &update,
                                                  &error) ||
      !gh_store_commit(self->store, &error)) {
    if (err != MARMOT_OK)
      marmot_fail(self, err, "Marking an invitation sent", &error);
    gh_store_rollback(self->store);
    g_message("Groundhog could not record a sent invitation: %s", error->message);
    return;
  }
  group_refresh(delivery->group);
}

static void
delivery_update(GhRelayPublish *publish, const GhRelayPublishResult *result, gpointer data)
{
  Delivery *delivery = data;
  (void)publish;
  GhMlsService *self = delivery->service;
  GhStoreTargetOutcome outcome = {
    .relay_url = result->url,
    .outcome = result->outcome,
    .ok_prefix = result->prefix == GH_RELAY_OK_PREFIX_NONE ? -1 : (gint)result->prefix,
    .ok_message = result->message,
    .count_attempt = result->outcome != GH_RELAY_PUBLISH_CANCELLED,
  };
  g_autoptr(GError) error = NULL;
  if (!gh_store_record_outcome(self->store, delivery->outbox_event_id, &outcome, &error))
    g_debug("Groundhog could not record a relay outcome: %s", error->message);
  if (result->outcome != GH_RELAY_PUBLISH_ACCEPTED) {
    if (result->outcome != GH_RELAY_PUBLISH_REJECTED &&
        result->outcome != GH_RELAY_PUBLISH_AUTH_REQUIRED)
      delivery->terminal_only = FALSE;
    return;
  }
  if (delivery->accepted)
    return;
  delivery->accepted = TRUE;
  if (delivery->welcome) {
    welcome_delivered(delivery);
  } else {
    /* One group relay has it: every member can fetch it there. */
    set_status(delivery, GH_MESSAGE_STATUS_SENT);
    outbox_set(self, delivery->outbox_id, GH_STORE_OUTBOX_PUBLISHING, NULL, FALSE);
  }
  retry_succeeded(self);
}

static void
delivery_done(GhRelayPublish *publish, const GhRelayPublishSummary *summary, gpointer data)
{
  Delivery *delivery = data;
  (void)publish;
  (void)summary;
  GhMlsService *self = delivery->service;
  if (delivery->accepted) {
    if (!delivery->welcome)
      outbox_set(self, delivery->outbox_id, GH_STORE_OUTBOX_SETTLED, NULL, TRUE);
  } else if (delivery->terminal_only && !delivery->welcome) {
    set_status(delivery, GH_MESSAGE_STATUS_NOT_SENT);
    outbox_set(self, delivery->outbox_id, GH_STORE_OUTBOX_NEEDS_ATTENTION, "mls-refused", TRUE);
  } else {
    set_status(delivery, GH_MESSAGE_STATUS_RETRYING);
    outbox_set(self, delivery->outbox_id, GH_STORE_OUTBOX_WAITING_RETRY, NULL, TRUE);
    schedule_retry(self);
  }
  delivery_drop(delivery);
}

typedef struct {
  gint64 id;
  guint attempts;
} WelcomeStarted;

static gboolean
write_welcome_started(GhStore *store, gpointer data, GError **error)
{
  WelcomeStarted *started = data;
  g_autoptr(GError) lookup_error = NULL;
  g_autoptr(GhStoreOutboxEntry) entry = gh_store_outbox_load(store, started->id, &lookup_error);
  if (!entry) {
    if (g_error_matches(lookup_error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND))
      return TRUE;
    g_propagate_error(error, g_steal_pointer(&lookup_error));
    return FALSE;
  }
  /* An immediate relay answer can finish the round before this queued
   * metadata write runs. Never reopen that round. */
  if (entry->attempts != started->attempts || entry->state == GH_STORE_OUTBOX_SETTLED ||
      entry->state == GH_STORE_OUTBOX_CANCELLED)
    return TRUE;
  GhStoreOutboxUpdate update = { .state = GH_STORE_OUTBOX_PUBLISHING };
  return gh_store_outbox_update(store, started->id, &update, error);
}

static void
welcome_started_written(gpointer data, const GError *error)
{
  (void)data;
  if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_debug("Groundhog could not record the Welcome publish start: %s", error->message);
}

/* Publishes a stored event to urls (purpose: the AUTH identity). FALSE when
 * nothing could start (the delivery is then dropped). */
static gboolean
delivery_publish(Delivery *delivery, const gchar *event_json, const gchar *const *urls,
                 GhAuthPurpose purpose)
{
  GhMlsService *self = delivery->service;
  g_autoptr(GError) error = NULL;
  delivery->terminal_only = TRUE;
  delivery->relay = gh_relay_publish_new(self->generation, event_json, delivery_update,
                                         delivery_done, delivery, &error);
  if (!delivery->relay) {
    g_warning("Groundhog cannot publish an encrypted-group event: %s", error->message);
    return FALSE;
  }
  if (self->publish_deadline)
    gh_relay_publish_set_deadline(delivery->relay, self->publish_deadline);
  guint added = 0;
  for (guint i = 0; urls && urls[i]; i++) {
    if (!gh_relay_publish_add_url(delivery->relay, urls[i], NULL))
      continue;
    gh_auth_policy_apply_publish(self->policy, delivery->relay, purpose, urls[i], NULL);
    added++;
  }
  if (!added || !gh_relay_publish_start(delivery->relay, &error)) {
    gh_relay_publish_unref(g_steal_pointer(&delivery->relay));
    return FALSE;
  }
  set_status(delivery, GH_MESSAGE_STATUS_SENDING);
  if (delivery->welcome && gh_store_has_worker(self->store)) {
    WelcomeStarted *started = g_new(WelcomeStarted, 1);
    *started = (WelcomeStarted){ delivery->outbox_id, delivery->welcome_attempts };
    gh_store_submit_metadata(self->store, write_welcome_started, welcome_started_written, started, g_free);
  } else {
    outbox_set(self, delivery->outbox_id, GH_STORE_OUTBOX_PUBLISHING, NULL, FALSE);
  }
  return TRUE;
}

static Delivery *
delivery_new(GhMlsService *self, const gchar *key, GhMlsGroup *group, gboolean welcome)
{
  Delivery *delivery = g_new0(Delivery, 1);
  delivery->service = self;
  delivery->key = g_strdup(key);
  delivery->group = g_object_ref(group);
  delivery->welcome = welcome;
  g_hash_table_replace(self->deliveries, g_strdup(key), delivery);
  return delivery;
}

static void
delivery_abandon(Delivery *delivery)
{
  g_hash_table_remove(delivery->service->deliveries, delivery->key);
}

/* The targets of a stored event that did not accept it yet. */
static GStrv
unaccepted_targets(GhStoreOutboxEvent *event)
{
  g_autoptr(GStrvBuilder) out = g_strv_builder_new();
  for (guint i = 0; i < event->targets->len; i++) {
    GhStoreOutboxTarget *target = g_ptr_array_index(event->targets, i);
    if (target->outcome != OUTCOME_ACCEPTED && target->outcome != OUTCOME_REJECTED)
      g_strv_builder_add(out, target->relay_url);
  }
  return g_strv_builder_end(out);
}

static gchar *
outbox_key(gint64 outbox_id)
{
  return g_strdup_printf("send/%" G_GINT64_FORMAT, outbox_id);
}

/* ---- Sending ------------------------------------------------------------------------------ */

/* The canonical unsigned kind-9 inner event of a chat message, tagged
 * ["h", <the group's nostr group id>] (review M2: Marmot leaves inner tags
 * to the application; this one makes the same text sent to two groups in
 * the same second two events, which libmarmot, the store and the model all
 * tell apart by id). */
static gchar *
inner_event_new(GhMlsService *self, GhMlsGroup *group, const gchar *text,
                GPtrArray *imeta_tags, gchar **out_id)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, GH_MESSAGE_MLS_KIND);
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_created_at(event, now_s(self));
  nostr_event_set_content(event, text);
  NostrTags *tags = nostr_tags_new(1, nostr_tag_new("h", group->nostr_hex, NULL));
  g_auto(GStrv) mentions = gh_message_extract_mentions(text);
  for (guint i = 0; mentions && mentions[i]; i++)
    nostr_tags_append(tags, nostr_tag_new("p", mentions[i], NULL));
  /* One ordered imeta per file, as MDK's kind-9 media messages. */
  for (guint i = 0; imeta_tags && i < imeta_tags->len; i++) {
    const gchar *const *fields = g_ptr_array_index(imeta_tags, i);
    NostrTag *tag = nostr_tag_new(fields[0], NULL);
    for (guint j = 1; fields[j]; j++)
      nostr_tag_append(tag, fields[j]);
    nostr_tags_append(tags, tag);
  }
  nostr_event_set_tags(event, tags);
  gchar id[65] = { 0 };
  gchar *json = NULL;
  if (nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK) {
    free(event->id);
    event->id = strdup(id);
    char *serialized = nostr_event_serialize_compact(event);
    json = g_strdup(serialized);
    free(serialized);
    *out_id = g_strdup(id);
  }
  nostr_event_free(event);
  return json;
}

static gchar *
event_id_of(const gchar *json)
{
  NostrEvent *event = nostr_event_new();
  gchar id[65] = { 0 };
  gboolean ok = event && nostr_event_deserialize_compact(event, json, NULL) == 1 &&
                nostr_event_validate(event, id) == NOSTR_EVENT_VALIDATION_OK;
  if (event)
    nostr_event_free(event);
  return ok ? g_strdup(id) : NULL;
}

/* A committed send: listed with its status, then published. */
static void
send_listed(GhMlsService *self, GhMlsGroup *group, GhMessage *message, gint64 outbox_id,
            GhStoreOutboxEntry *entry, const gchar *event_json)
{
  gh_message_set_status(message, GH_MESSAGE_STATUS_SENDING);
  if (account_matches_model(self)) {
    g_autoptr(GError) listed = NULL;
    if (gh_conversation_store_add_message(self->conversations, message, &listed) ==
        GH_CONVERSATION_ADD_FAILED)
      g_message("Groundhog could not list a sent group message: %s", listed->message);
  }
  g_autofree gchar *key = outbox_key(outbox_id);
  Delivery *delivery = delivery_new(self, key, group, FALSE);
  delivery->outbox_id = outbox_id;
  delivery->outbox_event_id = entry && entry->events->len
    ? ((GhStoreOutboxEvent *)g_ptr_array_index(entry->events, 0))->id : 0;
  delivery->message = g_object_ref(message);
  if (!delivery->outbox_event_id ||
      !delivery_publish(delivery, event_json, (const gchar *const *)group->relays,
                        GH_AUTH_PURPOSE_MLS_ROUTING)) {
    set_status(delivery, GH_MESSAGE_STATUS_RETRYING);
    delivery_abandon(delivery);
    schedule_retry(self);
  }
}

/* Every imeta tag a well-formed list of fields: "imeta" first, then 1 to
 * 64 non-empty UTF-8 fields (libmarmot built them; this guards the API). */
static gboolean
imeta_tags_valid(GPtrArray *tags)
{
  if (!tags)
    return TRUE;
  if (tags->len > GH_MLS_IMETA_MAX_ATTACHMENTS)
    return FALSE;
  for (guint i = 0; i < tags->len; i++) {
    const gchar *const *fields = g_ptr_array_index(tags, i);
    guint n = fields ? g_strv_length((gchar **)fields) : 0;
    if (n < 2 || n > 64 || g_strcmp0(fields[0], "imeta") != 0)
      return FALSE;
    for (guint k = 1; k < n; k++)
      if (!*fields[k] || !g_utf8_validate(fields[k], -1, NULL))
        return FALSE;
  }
  return TRUE;
}

static GhMessage *
send_inner(GhMlsService *self, GhMlsGroup *group, const gchar *text, GPtrArray *imeta_tags,
           guint64 source_epoch, GPtrArray *emoji_tags, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  if (!check_running(self, error))
    return NULL;
  gboolean files = imeta_tags && imeta_tags->len > 0;
  /* Leaving (nostrc-2um6): nothing but the leave is sent any more. */
  if (!GH_IS_MLS_GROUP(group) || group->service != self || !group->active ||
      group->leaving || !text || (!*text && !files) || !g_utf8_validate(text, -1, NULL) ||
      !imeta_tags_valid(imeta_tags)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "A message needs text or files and an active group it is not leaving");
    return NULL;
  }
  if (!group->relays[0]) {
    g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                        "The group has no relays");
    return NULL;
  }
  g_autofree gchar *inner_id = NULL;
  g_autofree gchar *inner = inner_event_new(self, group, text, imeta_tags, &inner_id);
  if (inner && emoji_tags && emoji_tags->len) {
    g_clear_pointer(&inner_id, g_free);
    gchar *tagged = gh_emoji_tag_event(inner, emoji_tags, &inner_id, error);
    g_free(inner);
    inner = tagged;
  }
  g_autoptr(GhMessage) message = inner ? gh_message_new_from_mls(self->account, group->gid_hex,
                                                                 inner, error) : NULL;
  if (!message)
    return NULL;
  /* The sender's own cards, and the cache identities bound to the row. */
  if (files)
    gh_mls_imeta_describe(message, group->gid_hex, TRUE, source_epoch);
  g_auto(GStrv) media_ids = files ? gh_mls_imeta_dup_file_ids(message) : NULL;
  if (files && gh_message_get_rejected_attachments(message) > 0) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "A file reference is not valid encrypted media");
    return NULL;
  }
  g_autofree gchar *op_id = gh_store_new_op_id();
  gint64 conversation_id = 0, outbox_id = 0, message_id = 0;
  MarmotOutgoingMessage out;
  memset(&out, 0, sizeof out);
  g_autofree gchar *envelope_id = NULL;
  g_autoptr(GhStoreOutboxEntry) entry = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, error))
    return NULL;
  GhStoreOutgoing outgoing = {
    .op_id = op_id,
    .backend_msg_id = inner_id,
    .sender_pubkey = self->account,
    .kind = GH_MESSAGE_MLS_KIND,
    .created_at = gh_message_get_created_at(message),
    .body = text,
    .rumor_json = inner,
    .has_mls_epoch = files,
    .mls_epoch = files ? source_epoch : 0,
    .media_ids = (const gchar *const *)media_ids,
  };
  GhStoreSealedEvent sealed = {
    .role = GH_STORE_OUTBOX_ROLE_MLS_MESSAGE,
    .relay_urls = (const gchar *const *)group->relays,
  };
  MarmotError err = MARMOT_OK;
  if (!gh_store_mls_save_room(self->store, group->gid_hex, NULL, &conversation_id, error))
    goto fail;
  outgoing.conversation_id = conversation_id;
  if (!gh_store_enqueue(self->store, &outgoing, &outbox_id, &message_id, error))
    goto fail;
  /* Media is bound to the epoch it was sealed in (MIP-04 v2): the check and
   * the ratchet step below are one transaction in one main-loop turn, so a
   * Commit that arrived during the upload is caught here and nothing stale
   * is stored or sent (gh-mls-media.h step 4; review L3). */
  if (files) {
    err = marmot_media_check_epoch(self->marmot, &group->gid, source_epoch);
    if (err == MARMOT_ERR_MEDIA_EPOCH_CHANGED) {
      g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_EPOCH_CHANGED,
                          "The group changed while the files were uploading");
      goto fail;
    }
    if (err != MARMOT_OK) {
      marmot_fail(self, err, "The files could not be sent", error);
      goto fail;
    }
  }
  /* The sender ratchet step, in this transaction (libmarmot 0.8.0). */
  err = marmot_create_message(self->marmot, &group->gid, inner, &out);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "The message could not be encrypted", error);
    goto fail;
  }
  /* Kept with its epoch in libmarmot's store, as a received message is, so
   * a branch change that withdraws it reports it (nostrc-xrza). */
  err = marmot_save_created_message(self->marmot, &group->gid, out.event_json,
                                    out.message && out.message->content ? out.message->content
                                                                        : inner);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "The message could not be stored", error);
    goto fail;
  }
  envelope_id = event_id_of(out.event_json);
  sealed.event_id = envelope_id;
  sealed.event_json = out.event_json;
  if (!envelope_id || !gh_store_seal(self->store, outbox_id, &sealed, 1, error))
    goto fail;
  /* Durable before anything is published: never roll back a step that is
   * out (gh-store-marmot.h "Durability when nested"). */
  if (!gh_store_commit(self->store, error)) {
    marmot_outgoing_message_free(&out);
    return NULL;
  }
  entry = gh_store_outbox_load(self->store, outbox_id, NULL);
  send_listed(self, group, message, outbox_id, entry, out.event_json);
  marmot_outgoing_message_free(&out);
  return g_steal_pointer(&message);

fail:
  gh_store_rollback(self->store);
  marmot_outgoing_message_free(&out);
  return NULL;
}

GhMessage *
gh_mls_service_send(GhMlsService *self, GhMlsGroup *group, const gchar *text,
                    GError **error)
{
  return send_inner(self, group, text, NULL, 0, NULL, error);
}

GhMessage *
gh_mls_service_send_with_tags(GhMlsService *self, GhMlsGroup *group, const gchar *text,
                              GPtrArray *tags, GError **error)
{
  return send_inner(self, group, text, NULL, 0, tags, error);
}

GhMessage *
gh_mls_service_send_with_imeta(GhMlsService *self, GhMlsGroup *group, const gchar *caption,
                               GPtrArray *imeta_tags, guint64 source_epoch, GError **error)
{
  if (!imeta_tags || imeta_tags->len == 0) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "No files to send");
    return NULL;
  }
  return send_inner(self, group, caption ? caption : "", imeta_tags, source_epoch, NULL, error);
}

/* W26 slice B (nostrc-191r): build a kind-7 reaction inner event, compute
 * its id and return the canonical JSON. */
static gchar *
inner_event_new_reaction(GhMlsService *self, GhMlsGroup *group,
                         const gchar *target_id, const gchar *target_pubkey,
                         const gchar *target_kind, const gchar *emoji,
                         gchar **out_id)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 7);
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_created_at(event, now_s(self));
  nostr_event_set_content(event, emoji);
  NostrTags *tags = nostr_tags_new(4,
    nostr_tag_new("h", group->nostr_hex, NULL),
    nostr_tag_new("e", target_id, NULL),
    nostr_tag_new("p", target_pubkey, NULL),
    nostr_tag_new("k", target_kind, NULL));
  nostr_event_set_tags(event, tags);
  gchar id[65] = { 0 };
  gchar *json = NULL;
  if (nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK) {
    free(event->id);
    event->id = strdup(id);
    char *serialized = nostr_event_serialize_compact(event);
    json = g_strdup(serialized);
    free(serialized);
    *out_id = g_strdup(id);
  }
  nostr_event_free(event);
  return json;
}

/* W26 slice B: kind-5 deletion inner event with e-tag. */
static gchar *
inner_event_new_deletion(GhMlsService *self, GhMlsGroup *group,
                         const gchar *event_id, gchar **out_id)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 5);
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_created_at(event, now_s(self));
  nostr_event_set_content(event, "");
  NostrTags *tags = nostr_tags_new(2,
    nostr_tag_new("h", group->nostr_hex, NULL),
    nostr_tag_new("e", event_id, NULL));
  nostr_event_set_tags(event, tags);
  gchar id[65] = { 0 };
  gchar *json = NULL;
  if (nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK) {
    free(event->id);
    event->id = strdup(id);
    char *serialized = nostr_event_serialize_compact(event);
    json = g_strdup(serialized);
    free(serialized);
    *out_id = g_strdup(id);
  }
  nostr_event_free(event);
  return json;
}

/* A reaction or a deletion request (an inner kind 7 or 5; nostrc-knbkr): no
 * listed message, but the same durable path as a chat message -- the outgoing
 * row (a non-chat kind: never listed, previewed or counted), the ratchet step
 * and the sealed kind 445 in one transaction, then published; a failed or
 * unanswered round is republished byte for byte with backoff, after a restart
 * too (resume_all()), and never once the group is left (send_resume()). */
static gboolean
send_request(GhMlsService *self, GhMlsGroup *group, gint kind, const gchar *inner,
             const gchar *inner_id, const gchar *body, GError **error)
{
  g_autofree gchar *op_id = gh_store_new_op_id();
  gint64 conversation_id = 0, outbox_id = 0, message_id = 0;
  MarmotOutgoingMessage out;
  memset(&out, 0, sizeof out);
  g_autofree gchar *envelope_id = NULL;
  g_autofree gchar *key = NULL;
  g_autoptr(GhStoreOutboxEntry) entry = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, error))
    return FALSE;
  GhStoreOutgoing outgoing = {
    .op_id = op_id,
    .backend_msg_id = inner_id,
    .sender_pubkey = self->account,
    .kind = kind,
    .created_at = now_s(self),
    .body = body,
    .rumor_json = inner,
  };
  GhStoreSealedEvent sealed = {
    .role = GH_STORE_OUTBOX_ROLE_MLS_MESSAGE,
    .relay_urls = (const gchar *const *)group->relays,
  };
  MarmotError err = MARMOT_OK;
  if (!gh_store_mls_save_room(self->store, group->gid_hex, NULL, &conversation_id, error))
    goto fail;
  outgoing.conversation_id = conversation_id;
  if (!gh_store_enqueue(self->store, &outgoing, &outbox_id, &message_id, error))
    goto fail;
  err = marmot_create_message(self->marmot, &group->gid, inner, &out);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "The request could not be encrypted", error);
    goto fail;
  }
  err = marmot_save_created_message(self->marmot, &group->gid, out.event_json, inner);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "The request could not be stored", error);
    goto fail;
  }
  envelope_id = event_id_of(out.event_json);
  sealed.event_id = envelope_id;
  sealed.event_json = out.event_json;
  if (!envelope_id || !gh_store_seal(self->store, outbox_id, &sealed, 1, error))
    goto fail;
  /* Durable before anything is published. */
  if (!gh_store_commit(self->store, error)) {
    marmot_outgoing_message_free(&out);
    return FALSE;
  }
  entry = gh_store_outbox_load(self->store, outbox_id, NULL);
  key = outbox_key(outbox_id);
  Delivery *delivery = delivery_new(self, key, group, FALSE);
  delivery->outbox_id = outbox_id;
  delivery->outbox_event_id = entry && entry->events->len
    ? ((GhStoreOutboxEvent *)g_ptr_array_index(entry->events, 0))->id : 0;
  if (!delivery->outbox_event_id ||
      !delivery_publish(delivery, out.event_json, (const gchar *const *)group->relays,
                        GH_AUTH_PURPOSE_MLS_ROUTING)) {
    delivery_abandon(delivery);
    schedule_retry(self);
  }
  marmot_outgoing_message_free(&out);
  return TRUE;

fail:
  gh_store_rollback(self->store);
  marmot_outgoing_message_free(&out);
  return FALSE;
}

void
gh_mls_service_set_reaction_store(GhMlsService *self, GhReactionStore *store)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  g_set_object(&self->reactions, store);
}

gboolean
gh_mls_service_send_reaction_with_tags(GhMlsService *self, GhMlsGroup *group,
                             const gchar *target_event_id,
                             const gchar *target_pubkey,
                             const gchar *target_kind_str,
                             const gchar *emoji, GPtrArray *tags, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!check_running(self, error))
    return FALSE;
  if (!GH_IS_MLS_GROUP(group) || group->service != self || !group->active ||
      group->leaving || !emoji || !*emoji || !g_utf8_validate(emoji, -1, NULL) ||
      !target_event_id || !target_pubkey || !target_kind_str) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "A reaction needs an emoji and an active group");
    return FALSE;
  }
  if (!group->relays[0]) {
    g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                        "The group has no relays");
    return FALSE;
  }
  g_autofree gchar *inner_id = NULL;
  g_autofree gchar *inner = inner_event_new_reaction(self, group, target_event_id,
                                                      target_pubkey, target_kind_str,
                                                      emoji, &inner_id);
  if (!inner) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Could not build reaction inner event");
    return FALSE;
  }
  if (tags && tags->len) {
    g_clear_pointer(&inner_id, g_free);
    gchar *tagged = gh_emoji_tag_event(inner, tags, &inner_id, error);
    g_free(inner);
    inner = tagged;
    if (!inner) return FALSE;
  }
  if (!send_request(self, group, 7, inner, inner_id, emoji, error))
    return FALSE;
  /* Local echo: the reaction store admits it for immediate display. */
  if (self->reactions) {
    g_autoptr(GhReaction) reaction =
      gh_reaction_new(target_event_id, inner_id,
                      self->account, emoji, now_s(self),
                      group->room_id);
    if (reaction)
      gh_reaction_store_admit(self->reactions, reaction, NULL);
  }
  return TRUE;
}

gboolean
gh_mls_service_send_reaction(GhMlsService *self, GhMlsGroup *group,
    const gchar *target, const gchar *pubkey, const gchar *kind, const gchar *emoji,
    GError **error)
{
  return gh_mls_service_send_reaction_with_tags(self, group, target, pubkey, kind,
                                               emoji, NULL, error);
}

gboolean
gh_mls_service_send_deletion(GhMlsService *self, GhMlsGroup *group,
                             const gchar *event_id, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!check_running(self, error))
    return FALSE;
  if (!GH_IS_MLS_GROUP(group) || group->service != self || !group->active ||
      group->leaving || !event_id) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "A deletion needs an event id and an active group");
    return FALSE;
  }
  if (!group->relays[0]) {
    g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                        "The group has no relays");
    return FALSE;
  }
  g_autofree gchar *inner_id = NULL;
  g_autofree gchar *inner = inner_event_new_deletion(self, group, event_id, &inner_id);
  if (!inner) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Could not build deletion inner event");
    return FALSE;
  }
  return send_request(self, group, 5, inner, inner_id, "", error);
}

gboolean
gh_mls_service_delete_message(GhMlsService *self, GhMlsGroup *group, const gchar *message_id,
                              gboolean for_everyone, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  g_return_val_if_fail(GH_IS_MLS_GROUP(group) && message_id != NULL, FALSE);
  if (for_everyone && !gh_mls_service_send_deletion(self, group, message_id, error))
    return FALSE;
  gboolean deleted = FALSE;
  if (!gh_store_delete_message(self->store, GH_STORE_BACKEND_MLS, group->gid_hex, message_id,
                               NULL, &deleted, error))
    return FALSE;
  if (account_matches_model(self))
    gh_conversation_store_remove_message(self->conversations, message_id);
  return TRUE;
}

/* The id and kind of a stored unsigned event (a rumor or inner event). */
static gchar *
unsigned_id_of(const gchar *json, gint *out_kind)
{
  NostrEvent *event = json ? nostr_event_new() : NULL;
  gchar id[65] = { 0 };
  gboolean ok = event &&
                nostr_event_deserialize_unsigned(event, json, NULL) == NOSTR_EVENT_VALIDATION_OK &&
                (event->id ? nostr_event_validate_id(event, id)
                           : nostr_event_compute_id(event, id)) == NOSTR_EVENT_VALIDATION_OK;
  if (ok && out_kind)
    *out_kind = nostr_event_get_kind(event);
  if (event)
    nostr_event_free(event);
  return ok ? g_strdup(id) : NULL;
}

/* An ended group's unfinished application sends stop permanently. Requests
 * are cancelled (nostrc-knbkr); unsent chat stays in history as Not sent
 * (nostrc-49tse). An envelope already accepted by a relay remains Sent. */
static GhMlsGroup *group_of_envelope(GhMlsService *self, const gchar *event_json);

static void
send_end(GhMlsService *self, GhStoreOutboxEntry *entry, const gchar *inner_id,
         gboolean request)
{
  g_autofree gchar *key = outbox_key(entry->id);
  g_hash_table_remove(self->deliveries, key);
  gboolean accepted = FALSE;
  GhStoreOutboxEvent *event = g_ptr_array_index(entry->events, 0);
  for (guint i = 0; i < event->targets->len; i++) {
    GhStoreOutboxTarget *target = g_ptr_array_index(event->targets, i);
    accepted |= target->outcome == OUTCOME_ACCEPTED;
  }
  outbox_set(self, entry->id, request ? GH_STORE_OUTBOX_CANCELLED
                                    : accepted ? GH_STORE_OUTBOX_SETTLED
                                               : GH_STORE_OUTBOX_NEEDS_ATTENTION,
             "mls-group-ended", FALSE);
  if (!request && account_matches_model(self)) {
    GhMessage *message = gh_conversation_store_lookup_message(self->conversations, inner_id);
    if (message)
      gh_message_set_status(message, accepted ? GH_MESSAGE_STATUS_SENT
                                              : GH_MESSAGE_STATUS_NOT_SENT);
  }
}

typedef struct {
  gint64 outbox_id;
  gchar *inner_id;
  gboolean request, accepted;
} EndedSend;

static void
ended_send_free(gpointer data)
{
  EndedSend *send = data;
  g_free(send->inner_id);
  g_free(send);
}

static gboolean
settle_ended_sends(GhStore *store, const gchar *group_id, GPtrArray **out, GError **error)
{
  gint64 conversation_id = 0;
  g_autoptr(GError) lookup_error = NULL;
  if (!gh_store_find_conversation(store, GH_STORE_BACKEND_MLS, group_id, &conversation_id, &lookup_error)) {
    if (g_error_matches(lookup_error, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND))
      return TRUE;
    g_propagate_error(error, g_steal_pointer(&lookup_error));
    return FALSE;
  }
  g_autoptr(GArray) ids = gh_store_outbox_list_unfinished(store, GH_STORE_BACKEND_MLS, error);
  if (!ids)
    return FALSE;
  g_autoptr(GPtrArray) ended = g_ptr_array_new_with_free_func(ended_send_free);
  for (guint i = 0; i < ids->len; i++) {
    gint64 id = g_array_index(ids, gint64, i);
    g_autoptr(GhStoreOutboxEntry) entry = gh_store_outbox_load(store, id, error);
    if (!entry)
      return FALSE;
    if (entry->conversation_id != conversation_id || entry->events->len != 1)
      continue;
    GhStoreOutboxEvent *event = entry->events->pdata[0];
    if (event->role != GH_STORE_OUTBOX_ROLE_MLS_MESSAGE)
      continue;
    gint kind = 0;
    g_autofree gchar *inner_id = unsigned_id_of(entry->rumor_json, &kind);
    if (!inner_id)
      continue;
    gboolean accepted = FALSE, request = kind == 5 || kind == 7;
    for (guint j = 0; j < event->targets->len; j++) {
      GhStoreOutboxTarget *target = event->targets->pdata[j];
      accepted |= target->outcome == OUTCOME_ACCEPTED;
    }
    GhStoreOutboxUpdate update = {
      .state = request ? GH_STORE_OUTBOX_CANCELLED : accepted ? GH_STORE_OUTBOX_SETTLED
                                                             : GH_STORE_OUTBOX_NEEDS_ATTENTION,
      .last_error = "mls-group-ended",
    };
    if (!gh_store_outbox_update(store, id, &update, error))
      return FALSE;
    EndedSend *send = g_new0(EndedSend, 1);
    *send = (EndedSend){ id, g_steal_pointer(&inner_id), request, accepted };
    g_ptr_array_add(ended, send);
  }
  *out = g_steal_pointer(&ended);
  return TRUE;
}

static void
project_ended_sends(GhMlsGroup *group, GPtrArray *ended)
{
  GhMlsService *self = group->service;
  for (guint i = 0; ended && i < ended->len; i++) {
    EndedSend *send = ended->pdata[i];
    g_autofree gchar *key = outbox_key(send->outbox_id);
    g_hash_table_remove(self->deliveries, key);
    if (!send->request && account_matches_model(self)) {
      GhMessage *message = gh_conversation_store_lookup_message(self->conversations, send->inner_id);
      if (message)
        gh_message_set_status(message, send->accepted ? GH_MESSAGE_STATUS_SENT
                                                      : GH_MESSAGE_STATUS_NOT_SENT);
    }
  }
}

static void
outgoing_end(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  if (!self->store)
    return;
  g_autoptr(GError) error = NULL;
  g_autoptr(GArray) ids = gh_store_outbox_list_unfinished(self->store, GH_STORE_BACKEND_MLS,
                                                          &error);
  if (!ids) {
    g_debug("Groundhog could not list an ended group's sends: %s", error->message);
    return;
  }
  for (guint i = 0; i < ids->len; i++) {
    gint64 id = g_array_index(ids, gint64, i);
    g_autoptr(GhStoreOutboxEntry) entry = gh_store_outbox_load(self->store, id, NULL);
    gint kind = 0;
    g_autofree gchar *inner_id = entry ? unsigned_id_of(entry->rumor_json, &kind) : NULL;
    if (!inner_id || entry->events->len != 1)
      continue;
    GhStoreOutboxEvent *event = g_ptr_array_index(entry->events, 0);
    if (event->role != GH_STORE_OUTBOX_ROLE_MLS_MESSAGE ||
        group_of_envelope(self, event->event_json) != group)
      continue;
    send_end(self, entry, inner_id, kind == 5 || kind == 7);
  }
}

/* After a restart or a failed round: the stored kind 445, byte for byte.
 * Nothing goes to a group being left (nostrc-2um6). Once it ends, requests
 * are cancelled and unsent chat is marked Not sent; neither goes out even
 * if the account is added again (nostrc-knbkr, nostrc-49tse). */
static void
send_resume(GhMlsService *self, GhStoreOutboxEntry *entry, GhMlsGroup *group, gboolean request)
{
  g_autofree gchar *key = outbox_key(entry->id);
  if (group && !group->active && group->end != GH_MLS_GROUP_END_NONE) {
    g_autofree gchar *inner_id = unsigned_id_of(entry->rumor_json, NULL);
    send_end(self, entry, inner_id, request);
    return;
  }
  if (g_strcmp0(entry->last_error, "mls-group-ended") == 0)
    return;   /* Never revive a send from a previous membership. */
  if (!group || !group->active || group->leaving ||
      g_hash_table_contains(self->deliveries, key) || entry->events->len != 1)
    return;
  GhStoreOutboxEvent *event = g_ptr_array_index(entry->events, 0);
  if (event->role != GH_STORE_OUTBOX_ROLE_MLS_MESSAGE || !event->event_json)
    return;
  g_auto(GStrv) urls = unaccepted_targets(event);
  if (!urls[0])
    return;
  Delivery *delivery = delivery_new(self, key, group, FALSE);
  delivery->outbox_id = entry->id;
  delivery->outbox_event_id = event->id;
  if (account_matches_model(self)) {
    g_autofree gchar *inner_id = unsigned_id_of(entry->rumor_json, NULL);
    GhMessage *listed = inner_id ? gh_conversation_store_lookup_message(self->conversations,
                                                                        inner_id) : NULL;
    if (listed)
      delivery->message = g_object_ref(listed);
  }
  if (!delivery_publish(delivery, event->event_json, (const gchar *const *)urls,
                        GH_AUTH_PURPOSE_MLS_ROUTING))
    delivery_abandon(delivery);
}

/* ---- Welcomes out (MIP-02) ------------------------------------------------------------- */

/* libmarmot's kind-444 rumor with the account as its author (the seal binds
 * the rumor's author, NIP-59) and its canonical id. */
static gchar *
welcome_rumor(const gchar *account, const gchar *marmot_rumor, gchar **out_id)
{
  NostrEvent *event = nostr_event_new();
  gchar *json = NULL;
  gchar id[65] = { 0 };
  if (event && nostr_event_deserialize_compact(event, marmot_rumor, NULL) == 1 &&
      nostr_event_get_kind(event) == GH_NIP17_WELCOME_KIND && !event->sig) {
    nostr_event_set_pubkey(event, account);
    free(event->id);
    event->id = NULL;
    if (nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK) {
      event->id = strdup(id);
      char *serialized = nostr_event_serialize_compact(event);
      json = g_strdup(serialized);
      free(serialized);
      *out_id = g_strdup(id);
    }
  }
  if (event)
    nostr_event_free(event);
  return json;
}

/* The outbox op_id of a Welcome (stable: a repeat is idempotent). */
static gchar *
welcome_op_id(const guint8 id[32])
{
  g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
  static const guchar domain[] = "groundhog/mls-welcome/v1";
  g_checksum_update(sum, domain, sizeof domain);
  g_checksum_update(sum, id, 32);
  return g_strndup(g_checksum_get_string(sum), 32);
}

typedef struct {
  Delivery *delivery;        /* in self->deliveries while this runs */
  gchar *key;                /* its key */
  GWeakRef service;
  guint64 run;
  gchar *rumor_json;
  gchar *rumor_id;
  GStrv inbox;
} WelcomeJob;

static void
welcome_job_free(WelcomeJob *job)
{
  g_weak_ref_clear(&job->service);
  g_free(job->key);
  g_free(job->rumor_json);
  g_free(job->rumor_id);
  g_strfreev(job->inbox);
  g_free(job);
}

/* The job's service while its generation still runs; NULL otherwise (the
 * delivery then died with the generation). */
static GhMlsService *
welcome_job_service(WelcomeJob *job)
{
  GhMlsService *self = g_weak_ref_get(&job->service);
  if (self && (!running(self) || self->run != job->run ||
               g_hash_table_lookup(self->deliveries, job->key) != job->delivery))
    g_clear_object(&self);
  return self;
}

typedef struct {
  WelcomeJob *job;
  GCancellable *cancel;
  gchar *group_id, *recipient, *op_id;
  GhNip17Envelope *envelope;
  GhStoreOutboxEntry *entry;
  gint64 outbox_id;
} WelcomeSealWrite;

static void
welcome_seal_write_free(gpointer data)
{
  WelcomeSealWrite *write = data;
  welcome_job_free(write->job);
  g_clear_object(&write->cancel);
  g_free(write->group_id);
  g_free(write->recipient);
  g_free(write->op_id);
  gh_nip17_envelope_free(write->envelope);
  gh_store_outbox_entry_free(write->entry);
  g_free(write);
}

static gboolean
write_sealed_welcome(GhStore *store, gpointer data, GError **error)
{
  WelcomeSealWrite *write = data;
  WelcomeJob *job = write->job;
  if (g_cancellable_set_error_if_cancelled(write->cancel, error))
    return FALSE;
  const gchar *wrap = write->envelope->recipient_wrap_json;
  g_autofree gchar *wrap_id = wrap ? event_id_of(wrap) : NULL;
  if (!wrap_id) {
    g_set_error_literal(error, GH_STORE_ERROR, GH_STORE_ERROR_INVALID, "Invalid sealed invitation");
    return FALSE;
  }
  if (!gh_store_begin(store, error))
    return FALSE;
  gint64 message_id = 0;
  GhStoreOutgoing outgoing = {
    .op_id = write->op_id,
    .backend_msg_id = job->rumor_id,
    .sender_pubkey = gh_store_get_account_pubkey(store),
    .kind = GH_NIP17_WELCOME_KIND,
    .created_at = gh_clock_get_unix(gh_store_get_clock(store)),
    .rumor_json = job->rumor_json,
  };
  GhStoreSealedEvent sealed = {
    .role = GH_STORE_OUTBOX_ROLE_WELCOME_WRAP,
    .target_pubkey = write->recipient,
    .event_id = wrap_id,
    .event_json = wrap,
    .relay_urls = (const gchar *const *)job->inbox,
  };
  if (!gh_store_mls_save_room(store, write->group_id, NULL, &outgoing.conversation_id, error) ||
      !gh_store_enqueue(store, &outgoing, &write->outbox_id, &message_id, error) ||
      !gh_store_seal(store, write->outbox_id, &sealed, 1, error)) {
    gh_store_rollback(store);
    return FALSE;
  }
  write->entry = gh_store_outbox_load(store, write->outbox_id, error);
  if (!write->entry) {
    gh_store_rollback(store);
    return FALSE;
  }
  return gh_store_commit(store, error);
}

static void
sealed_welcome_done(gpointer data, const GError *error)
{
  WelcomeSealWrite *write = data;
  WelcomeJob *job = write->job;
  g_autoptr(GhMlsService) self = welcome_job_service(job);
  if (!self)
    return;
  Delivery *delivery = job->delivery;
  if (error || !write->entry || write->entry->events->len != 1) {
    g_message("Groundhog could not store an invitation: %s", error ? error->message : "not sealed");
    delivery_abandon(delivery);
    return;
  }
  GhStoreOutboxEvent *event = g_ptr_array_index(write->entry->events, 0);
  delivery->outbox_id = write->outbox_id;
  delivery->outbox_event_id = event->id;
  /* §4.3: a recipient's inbox never learns the sender (ephemeral AUTH). */
  if (!delivery_publish(delivery, event->event_json, (const gchar *const *)job->inbox,
                        GH_AUTH_PURPOSE_RECIPIENT_WRAP))
    delivery_abandon(delivery);
}

static void
welcome_sealed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  WelcomeJob *job = data;
  g_autoptr(GError) error = NULL;
  GhNip17Envelope *envelope = gh_nip17_envelope_build_finish(result, &error);
  g_autoptr(GhMlsService) self = welcome_job_service(job);
  if (!self) {
    gh_nip17_envelope_free(envelope);
    welcome_job_free(job);
    return;
  }
  Delivery *delivery = job->delivery;
  if (!envelope) {
    g_message("Groundhog could not seal an invitation: %s", error->message);
    delivery_abandon(delivery);
    welcome_job_free(job);
    schedule_retry(self);
    return;
  }
  WelcomeSealWrite *write = g_new0(WelcomeSealWrite, 1);
  write->job = job;
  write->cancel = self->cancellable ? g_object_ref(self->cancellable) : NULL;
  write->group_id = g_strdup(delivery->group->gid_hex);
  write->recipient = g_strdup(delivery->recipient);
  write->op_id = welcome_op_id(delivery->welcome_id);
  write->envelope = envelope;
  if (gh_store_has_worker(self->store)) {
    gh_store_submit_metadata(self->store, write_sealed_welcome, sealed_welcome_done, write,
                             welcome_seal_write_free);
  } else {
    write_sealed_welcome(self->store, write, &error);
    sealed_welcome_done(write, error);
    welcome_seal_write_free(write);
  }
}

static void
welcome_resolved(GObject *source, GAsyncResult *result, gpointer data)
{
  WelcomeJob *job = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhInboxResult) inbox = gh_inbox_resolver_resolve_finish(GH_INBOX_RESOLVER(source),
                                                                   result, &error);
  g_autoptr(GhMlsService) self = welcome_job_service(job);
  if (!self) {
    welcome_job_free(job);
    return;
  }
  if (!inbox || inbox->status != GH_INBOX_FOUND || !inbox->relays || !inbox->relays[0]) {
    /* Charter §4.3: only the invitee's 10050, never a fallback. It stays
     * unsent; an unreachable lookup is asked again later. */
    g_message("Groundhog cannot deliver an invitation yet: %s",
              error ? error->message
                    : "the invitee has no inbox relays (kind 10050)");
    if (!inbox || inbox->status == GH_INBOX_UNREACHABLE)
      schedule_retry(self);
    delivery_abandon(job->delivery);
    welcome_job_free(job);
    return;
  }
  job->inbox = g_strdupv(inbox->relays);
  gh_nip17_envelope_seal_welcome_async(self->accounts, job->rumor_json,
                                       job->delivery->recipient, self->cancellable,
                                       welcome_sealed, job);
}

typedef struct {
  guint8 id[32], recipient[32];
  gchar *rumor, *rumor_id;
  GhStoreOutboxEntry *entry;
} PendingWelcome;

static void
pending_welcome_free(gpointer data)
{
  PendingWelcome *welcome = data;
  g_free(welcome->rumor);
  g_free(welcome->rumor_id);
  gh_store_outbox_entry_free(welcome->entry);
  g_free(welcome);
}

static GPtrArray *
read_pending_welcomes(GhStore *store, Marmot *engine, MarmotStorage *storage,
                      const MarmotGroupId *gid, const gchar *group_id, GError **error)
{
  MarmotUnsentWelcome *welcomes = NULL;
  size_t n = 0;
  MarmotError rc = marmot_get_unsent_welcomes(engine, gid, &welcomes, &n);
  if (rc != MARMOT_OK) {
    GError *cause = gh_store_marmot_take_error(storage);
    if (cause)
      g_propagate_error(error, cause);
    else
      g_set_error(error, GH_MLS_COMMIT_ERROR, rc, "Reading pending Welcomes: %s", marmot_error_string(rc));
    return NULL;
  }
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(pending_welcome_free);
  g_autoptr(GError) local = NULL;
  gint64 conversation_id = 0;
  if (n && !gh_store_find_conversation(store, GH_STORE_BACKEND_MLS, group_id, &conversation_id, &local)) {
    if (!g_error_matches(local, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND))
      goto fail;
    g_clear_error(&local);
  }
  for (size_t i = 0; i < n; i++) {
    MarmotUnsentWelcome *raw = &welcomes[i];
    PendingWelcome *welcome = g_new0(PendingWelcome, 1);
    g_ptr_array_add(rows, welcome);
    memcpy(welcome->id, raw->id, sizeof welcome->id);
    memcpy(welcome->recipient, raw->recipient, sizeof welcome->recipient);
    welcome->rumor = welcome_rumor(gh_store_get_account_pubkey(store), raw->rumor_json, &welcome->rumor_id);
    if (!welcome->rumor || !conversation_id)
      continue;
    gint64 outbox_id = 0;
    if (gh_store_outbox_find_by_rumor(store, conversation_id, welcome->rumor_id, &outbox_id, &local)) {
      welcome->entry = gh_store_outbox_load(store, outbox_id, &local);
      if (!welcome->entry)
        goto fail;
    } else if (g_error_matches(local, GH_STORE_ERROR, GH_STORE_ERROR_NOT_FOUND)) {
      g_clear_error(&local);
    } else {
      goto fail;
    }
  }
  marmot_unsent_welcomes_free(welcomes, n);
  return g_steal_pointer(&rows);
fail:
  marmot_unsent_welcomes_free(welcomes, n);
  g_propagate_error(error, g_steal_pointer(&local));
  return NULL;
}

static void
welcome_start(GhMlsGroup *group, const PendingWelcome *welcome)
{
  GhMlsService *self = group->service;
  g_autofree gchar *key = to_hex(welcome->id, 32);
  if (!welcome->rumor || g_hash_table_contains(self->deliveries, key))
    return;
  Delivery *delivery = delivery_new(self, key, group, TRUE);
  memcpy(delivery->welcome_id, welcome->id, 32);
  delivery->recipient = to_hex(welcome->recipient, 32);
  GhStoreOutboxEntry *entry = welcome->entry;
  if (entry && entry->events->len == 1) {
    GhStoreOutboxEvent *event = g_ptr_array_index(entry->events, 0);
    delivery->outbox_id = entry->id;
    delivery->welcome_attempts = entry->attempts;
    delivery->outbox_event_id = event->id;
    g_auto(GStrv) urls = unaccepted_targets(event);
    if (entry->state == GH_STORE_OUTBOX_SETTLED || !urls[0] || !event->event_json) {
      delivery_abandon(delivery);   /* delivered, or nowhere left to try */
      return;
    }
    if (!delivery_publish(delivery, event->event_json, (const gchar *const *)urls,
                          GH_AUTH_PURPOSE_RECIPIENT_WRAP))
      delivery_abandon(delivery);
    return;
  }
  if (!self->inboxes) {
    delivery_abandon(delivery);
    return;
  }
  WelcomeJob *job = g_new0(WelcomeJob, 1);
  job->delivery = delivery;
  job->key = g_strdup(delivery->key);
  g_weak_ref_init(&job->service, self);
  job->run = self->run;
  job->rumor_json = g_strdup(welcome->rumor);
  job->rumor_id = g_strdup(welcome->rumor_id);
  gh_inbox_resolver_resolve_async(self->inboxes, delivery->recipient, self->cancellable,
                                  welcome_resolved, job);
}

typedef struct {
  GWeakRef service;
  GhMlsGroup *group;          /* owner context only */
  gchar *id;
  guint64 generation, run, revision;
  MarmotConfig config;
  GPtrArray *welcomes;
} WelcomeRead;

static void
welcome_read_free(gpointer data)
{
  WelcomeRead *read = data;
  g_weak_ref_clear(&read->service);
  g_object_unref(read->group);
  g_free(read->id);
  g_clear_pointer(&read->welcomes, g_ptr_array_unref);
  g_free(read);
}

static gboolean
read_welcomes_worker(GhStore *store, gpointer data, GError **error)
{
  WelcomeRead *read = data;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &read->config, &storage, error);
  if (!engine)
    return FALSE;
  MarmotGroupId gid = {0};
  if (gid_from_hex(read->id, &gid))
    read->welcomes = read_pending_welcomes(store, engine, storage, &gid, read->id, error);
  marmot_group_id_free(&gid);
  marmot_free(engine);
  return read->welcomes != NULL;
}

static void
welcomes_read(gpointer data, const GError *error)
{
  WelcomeRead *read = data;
  GhMlsGroup *group = read->group;
  group->welcome_reading = FALSE;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&read->service);
  if (!self || self->disposed || group->service != self || !running(self) ||
      self->generation != read->generation || !account_matches_model(self) || !group->active)
    return;
  if (self->run != read->run || group->order_revision != read->revision) {
    welcomes_pump(group);
    return;
  }
  if (error) {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
      g_message("Groundhog could not read pending invitations: %s", error->message);
      schedule_retry(self);
    }
    return;
  }
  for (guint i = 0; i < read->welcomes->len && running(self) && self->run == read->run && group->active; i++)
    welcome_start(group, read->welcomes->pdata[i]);
}

/* Every Welcome of a merged Add not yet delivered (libmarmot's outbox). */
static void
welcomes_pump(GhMlsGroup *group)
{
  GhMlsService *self = group->service;
  if (!running(self) || !group->active || group->welcome_reading)
    return;
  if (gh_store_has_worker(self->store)) {
    WelcomeRead *read = g_new0(WelcomeRead, 1);
    g_weak_ref_init(&read->service, self);
    read->group = g_object_ref(group);
    read->id = g_strdup(group->gid_hex);
    read->generation = self->generation;
    read->run = self->run;
    read->revision = group->order_revision;
    read->config = marmot_config_default();
    read->config.allow_unproven_members = self->allow_unproven;
    read->config.keep_first_add_permissive = upgrade_permissive();
    group->welcome_reading = TRUE;
    gh_store_submit_read(self->store, read_welcomes_worker, welcomes_read, read, welcome_read_free);
    return;
  }
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) welcomes =
    read_pending_welcomes(self->store, self->marmot, self->storage, &group->gid, group->gid_hex, &error);
  for (guint i = 0; welcomes && i < welcomes->len; i++)
    welcome_start(group, welcomes->pdata[i]);
}

/* ---- Welcomes in: the inbox sink and invitations -------------------------------------- */

/* The stored refused invitations; NULL on a storage failure. */
static GPtrArray *
refused_load(MarmotStorage *storage, const guint8 account_key[32], GError **error)
{
  GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)gh_mls_refused_invite_free);
  guint8 *stored = NULL;
  size_t len = 0;
  MarmotError err = storage->mls_load(storage->ctx, REFUSED_WELCOMES, account_key, 32, &stored, &len);
  if (err == MARMOT_ERR_STORAGE_NOT_FOUND)
    return out;
  if (err != MARMOT_OK) {
    free(stored);
    g_ptr_array_unref(out);
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Could not read the invitations that could not be opened (%d)", err);
    return NULL;
  }
  g_autofree gchar *text = g_strndup((const gchar *)stored, len);
  free(stored);
  g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
  for (guint i = 0; lines[i]; i++) {
    g_auto(GStrv) f = g_strsplit(lines[i], " ", 4);
    /* "-": the inviter is unknown (a refusal recorded before this list). */
    if (g_strv_length(f) != 4 || !lower_hex64(f[0]) ||
        (!lower_hex64(f[1]) && !g_str_equal(f[1], "-")))
      continue;
    GhMlsRefusedInvite *invite = g_new0(GhMlsRefusedInvite, 1);
    invite->wrapper_id = g_strdup(f[0]);
    invite->inviter = g_str_equal(f[1], "-") ? NULL : g_strdup(f[1]);
    invite->created_at = g_ascii_strtoll(f[2], NULL, 10);
    invite->key_missing = g_str_equal(f[3], "1");
    g_ptr_array_add(out, invite);
  }
  return out;
}

static gboolean
refused_save(MarmotStorage *storage, const guint8 account_key[32], GPtrArray *invites)
{
  while (invites->len > GH_MLS_REFUSED_INVITES_MAX)
    g_ptr_array_remove_index(invites, 0);   /* the oldest go first */
  if (invites->len == 0) {
    MarmotError err = storage->mls_delete(storage->ctx, REFUSED_WELCOMES, account_key, 32);
    return err == MARMOT_OK || err == MARMOT_ERR_STORAGE_NOT_FOUND;
  }
  g_autoptr(GString) text = g_string_new(NULL);
  for (guint i = 0; i < invites->len; i++) {
    GhMlsRefusedInvite *invite = g_ptr_array_index(invites, i);
    g_string_append_printf(text, "%s%s %s %" G_GINT64_FORMAT " %d", i ? "\n" : "",
                           invite->wrapper_id, invite->inviter ? invite->inviter : "-",
                           invite->created_at,
                           invite->key_missing ? 1 : 0);
  }
  return storage->mls_store(storage->ctx, REFUSED_WELCOMES, account_key, 32,
                            (const guint8 *)text->str, text->len) == MARMOT_OK;
}

/* Inside the Welcome's transaction: the refusal is said, not just logged. */
static gboolean
refused_record(MarmotStorage *storage, const guint8 account_key[32],
               const GhNip17Message *welcome, MarmotError err)
{
  if (!welcome->sender_pubkey || !lower_hex64(welcome->sender_pubkey))
    return TRUE;
  g_autoptr(GPtrArray) invites = refused_load(storage, account_key, NULL);
  if (!invites)
    return FALSE;
  for (guint i = 0; i < invites->len; i++)
    if (g_str_equal(((GhMlsRefusedInvite *)g_ptr_array_index(invites, i))->wrapper_id,
                    welcome->wrap_id))
      return TRUE;
  GhMlsRefusedInvite *invite = g_new0(GhMlsRefusedInvite, 1);
  invite->wrapper_id = g_strdup(welcome->wrap_id);
  invite->inviter = g_strdup(welcome->sender_pubkey);
  invite->created_at = welcome->created_at;
  invite->key_missing = err == MARMOT_ERR_KEY_NOT_FOUND;
  g_ptr_array_add(invites, invite);
  return refused_save(storage, account_key, invites);
}

/* Before REFUSED_WELCOMES existed (2a689c901) a refused Welcome left only
 * libmarmot's failed processed-welcome record, and its wrap was seen: it is
 * never delivered again, so nothing said it had come. Lists those once, with
 * the inviter unknown (libmarmot keeps no sender for a refusal); a dismissal
 * afterwards sticks. */
static gboolean
refused_import_earlier(GhMlsService *self, GError **error)
{
  guint8 *marker = NULL;
  size_t marker_len = 0;
  MarmotError err = self->storage->mls_load(self->storage->ctx, REFUSED_WELCOMES_IMPORTED,
                                           self->account_key, 32, &marker, &marker_len);
  free(marker);
  if (err == MARMOT_OK)
    return TRUE;
  if (err != MARMOT_ERR_STORAGE_NOT_FOUND) {
    drop_stale_error(self);
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                "Could not read whether earlier refusals were listed (%d)", err);
    return FALSE;
  }
  g_autoptr(GPtrArray) earlier = gh_store_marmot_list_refused_welcomes(self->storage, error);
  if (!earlier)
    return FALSE;
  if (!gh_store_begin(self->store, error))
    return FALSE;
  g_autoptr(GPtrArray) invites = refused_load(self->storage, self->account_key, error);
  if (!invites) {
    gh_store_rollback(self->store);
    return FALSE;
  }
  for (guint i = 0; i < earlier->len; i++) {
    GhStoreMarmotRefusedWelcome *welcome = g_ptr_array_index(earlier, i);
    g_autofree gchar *wrapper_id = to_hex(welcome->wrapper_id, 32);
    gboolean listed = FALSE;
    for (guint j = 0; j < invites->len && !listed; j++)
      listed = g_str_equal(((GhMlsRefusedInvite *)g_ptr_array_index(invites, j))->wrapper_id,
                           wrapper_id);
    if (listed)
      continue;
    GhMlsRefusedInvite *invite = g_new0(GhMlsRefusedInvite, 1);
    invite->wrapper_id = g_steal_pointer(&wrapper_id);
    invite->created_at = welcome->processed_at;
    invite->key_missing = welcome->reason && strstr(welcome->reason, "key not found");
    g_ptr_array_add(invites, invite);
  }
  if (!refused_save(self->storage, self->account_key, invites) ||
      self->storage->mls_store(self->storage->ctx, REFUSED_WELCOMES_IMPORTED,
                               self->account_key, 32, (const guint8 *)"1", 1) != MARMOT_OK) {
    drop_stale_error(self);
    gh_store_rollback(self->store);
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Could not list the earlier invitations that could not be opened");
    return FALSE;
  }
  return gh_store_commit(self->store, error);
}

GPtrArray *
gh_mls_service_list_refused_invites(GhMlsService *self, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  return refused_load(self->storage, self->account_key, error);
}

gboolean
gh_mls_service_dismiss_refused_invite(GhMlsService *self, const gchar *wrapper_id,
                                      GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  /* A worker may append a newly refused Welcome. Do not replace the blob
   * with a snapshot taken outside the writer transaction. */
  if (!gh_store_begin(self->store, error))
    return FALSE;
  g_autoptr(GPtrArray) invites = refused_load(self->storage, self->account_key, error);
  if (!invites) {
    gh_store_rollback(self->store);
    return FALSE;
  }
  for (guint i = 0; i < invites->len; i++) {
    GhMlsRefusedInvite *invite = g_ptr_array_index(invites, i);
    if (g_strcmp0(invite->wrapper_id, wrapper_id) != 0)
      continue;
    g_ptr_array_remove_index(invites, i);
    if (!refused_save(self->storage, self->account_key, invites)) {
      gh_store_rollback(self->store);
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                          "Could not forget the invitation");
      return FALSE;
    }
    if (!gh_store_commit(self->store, error))
      return FALSE;
    g_signal_emit(self, signals[SIGNAL_INVITES_CHANGED], 0);
    return TRUE;
  }
  gh_store_rollback(self->store);
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No such invitation");
  return FALSE;
}

static gboolean
welcome_is_dm(const MarmotWelcome *welcome)
{
  return (!welcome->group_name || !*welcome->group_name) && welcome->member_count == 2;
}

typedef struct {
  GStrv members, relays;
  GPtrArray *addresses;
  GHashTable *devices;
  gchar *refused;
  guint refusal_cause, unsent;
  gboolean adopted;
} WelcomeHydration;

static void
welcome_hydration_clear(WelcomeHydration *hydration)
{
  g_strfreev(hydration->members);
  g_strfreev(hydration->relays);
  g_clear_pointer(&hydration->addresses, g_ptr_array_unref);
  g_clear_pointer(&hydration->devices, g_hash_table_unref);
  g_free(hydration->refused);
}

static gboolean
load_welcome_hydration(GhStore *store, Marmot *engine, MarmotStorage *storage,
                       const MarmotGroup *joined, const gchar *group_id, GPtrArray *evidence,
                       WelcomeHydration *hydration, GError **error)
{
  const MarmotGroupId *gid = &joined->mls_group_id;
  MarmotGroupProfile profile = MARMOT_GROUP_PROFILE_LEGACY;
  MarmotError rc = marmot_get_group_profile(engine, gid, &profile);
  if (rc != MARMOT_OK)
    goto failure;
  hydration->adopted = profile == MARMOT_GROUP_PROFILE_ADOPTED;
  {
    g_autofree gchar *earlier = NULL;
    if (!gh_store_mls_routing_load(store, group_id, &earlier, error) ||
        !gh_store_mls_refused_load(store, group_id, &hydration->refused,
                                   &hydration->refusal_cause, error))
      return FALSE;
    hydration->addresses = g_ptr_array_new_with_free_func(address_free);
    addresses_parse(hydration->addresses, earlier);
  }
  {
    g_autoptr(GPtrArray) urls = g_ptr_array_new_with_free_func(g_free);
    g_autofree gpointer previous_owned = NULL;
    uint8_t (*previous)[32] = NULL;
    size_t previous_count = 0;
    if (hydration->adopted) {
      uint8_t current[32];
      char **signed_urls = NULL;
      size_t count = 0;
      rc = marmot_get_group_routing(engine, gid, current, &signed_urls, &count,
                                      &previous, &previous_count);
      previous_owned = previous;
      if (rc != MARMOT_OK)
        goto failure;
      for (size_t k = 0; k < count; k++) {
        if (signed_urls[k] && !g_ptr_array_find_with_equal_func(urls, signed_urls[k], g_str_equal, NULL))
          g_ptr_array_add(urls, g_strdup(signed_urls[k]));
        free(signed_urls[k]);
      }
      free(signed_urls);
    } else {
      MarmotGroupRelay *relays = NULL;
      size_t count = 0;
      rc = marmot_get_group_relay_urls(engine, gid, &relays, &count);
      if (rc != MARMOT_OK)
        goto failure;
      for (size_t k = 0; k < count; k++) {
        if (relays[k].relay_url &&
            !g_ptr_array_find_with_equal_func(urls, relays[k].relay_url, g_str_equal, NULL))
          g_ptr_array_add(urls, g_strdup(relays[k].relay_url));
        free(relays[k].relay_url);
        marmot_group_id_free(&relays[k].mls_group_id);
      }
      free(relays);
    }
    g_ptr_array_set_free_func(urls, NULL);
    hydration->relays = sorted_strv(g_steal_pointer(&urls));
    g_autofree gchar *current_id = to_hex(joined->nostr_group_id, 32);
    if (routing_prune_addresses(hydration->addresses, current_id, hydration->relays,
                                 joined->epoch, gh_clock_get_unix(gh_store_get_clock(store)),
                                 (const uint8_t (*)[32])previous, previous_count)) {
      g_autofree gchar *record = hydration->addresses->len ?
        addresses_serialize(hydration->addresses) : NULL;
      if (!gh_store_mls_routing_save(store, group_id, record, error))
        return FALSE;
    }
  }
  {
    MarmotMemberIdentity *leaves = NULL;
    size_t count = 0;
    rc = marmot_get_group_member_identities(engine, gid, &leaves, &count);
    if (rc != MARMOT_OK)
      goto failure;
    hydration->devices = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, device_free);
    GPtrArray *members = g_ptr_array_new();
    for (size_t k = 0; k < count; k++) {
      g_autofree gchar *account = to_hex(leaves[k].account_pubkey, 32);
      g_autofree gchar *signature = to_hex(leaves[k].signature_key, 32);
      Device *device = device_new(store, group_id, &leaves[k], account, signature, NULL, NULL);
      if (device->state == GH_MLS_MEMBER_UNVERIFIED && device_matches(device, evidence)) {
        device->state = GH_MLS_MEMBER_VERIFIED;
        device_save_to(store, group_id, device, GH_STORE_MLS_MEMBER_VERIFIED);
      }
      g_hash_table_replace(hydration->devices, g_strconcat(account, ":", signature, NULL), device);
      if (!g_ptr_array_find_with_equal_func(members, account, g_str_equal, NULL))
        g_ptr_array_add(members, g_strdup(account));
    }
    free(leaves);
    hydration->members = sorted_strv(members);
  }
  {
    MarmotUnsentWelcome *unsent = NULL;
    size_t count = 0;
    rc = marmot_get_unsent_welcomes(engine, gid, &unsent, &count);
    if (rc != MARMOT_OK)
      goto failure;
    hydration->unsent = (guint)count;
    marmot_unsent_welcomes_free(unsent, count);
  }
  return TRUE;

failure:;
  GError *cause = gh_store_marmot_take_error(storage);
  if (cause)
    g_propagate_prefixed_error(error, cause, "Reading the joined group: ");
  else
    g_set_error(error, GH_MLS_COMMIT_ERROR, rc, "Reading the joined group: %s", marmot_error_string(rc));
  return FALSE;
}

typedef struct {
  guint8 wrapper[32];
  gboolean hidden, dm;
  MarmotError verdict;
  MarmotGroup *joined;
  gint64 join_cursor, join_floor;
  WelcomeHydration hydration;
  gboolean rotate_adopted, accept_verdict;
  guint produced_formats;
  GError *join_error;
} WelcomeResult;

/* Publish the join snapshot without consulting the owner's store connection.
 * This is separate from ensure_group(), which hydrates other startup groups. */
static GhMlsGroup *
project_welcome_group(GhMlsService *self, WelcomeResult *result)
{
  MarmotGroup *joined = result->joined;
  WelcomeHydration *snapshot = &result->hydration;
  GhMlsGroup *group = find_group(self, &joined->mls_group_id);
  gboolean fresh = !group;
  if (fresh)
    group = group_new(self, &joined->mls_group_id);
  g_autoptr(GhMlsGroup) hold = g_object_ref(group);
  GObject *object = G_OBJECT(group);
  g_object_freeze_notify(object);
  g_autofree gchar *nostr_hex = to_hex(joined->nostr_group_id, 32);
  g_strlcpy(group->nostr_hex, nostr_hex, sizeof group->nostr_hex);
  const gchar *trimmed = joined->name;
  while (trimmed && g_ascii_isspace(*trimmed))
    trimmed++;
  g_free(group->name);
  group->name = g_strdup(trimmed && *trimmed ? joined->name : NULL);
  g_free(group->description);
  group->description = g_strdup(joined->description);
  group->active = joined->state == MARMOT_GROUP_STATE_ACTIVE;
  group->epoch = joined->epoch;
  group->adopted = snapshot->adopted;
  group->end = GH_MLS_GROUP_END_NONE;
  group->removal_final = FALSE;
  group->records_forgotten = FALSE;
  group->leaving = FALSE;
  group->pending_commit = FALSE;
  group->leave_failure = GH_MLS_LEAVE_FAILURE_NONE;
  group->unsent_welcomes = snapshot->unsent;
  group->is_admin = joined->admin_count == 0;
  g_clear_pointer(&group->removed_by, g_free);
  GPtrArray *admins = g_ptr_array_new();
  for (size_t k = 0; k < joined->admin_count; k++) {
    gchar *admin = to_hex(joined->admin_pubkeys[k], 32);
    group->is_admin |= g_str_equal(admin, self->account);
    g_ptr_array_add(admins, admin);
  }
  g_strfreev(group->admins);
  group->admins = sorted_strv(admins);
  g_strfreev(group->members);
  group->members = g_steal_pointer(&snapshot->members);
  g_strfreev(group->relays);
  group->relays = g_steal_pointer(&snapshot->relays);
  g_ptr_array_unref(group->addresses);
  group->addresses = g_steal_pointer(&snapshot->addresses);
  g_strfreev(group->read_relays);
  group->read_relays = read_relays_of(group);
  g_hash_table_unref(group->devices);
  group->devices = g_steal_pointer(&snapshot->devices);
  group->devices_loaded = TRUE;
  group->cursor = MAX(group->cursor, result->join_cursor);
  if (!group->floor)
    group->floor = result->join_floor;
  project_refused(group, snapshot->refused,
    snapshot->refusal_cause == 2 ? GH_MLS_REFUSAL_UNFOLLOWABLE :
    snapshot->refusal_cause == 1 ? GH_MLS_REFUSAL_UNPROVEN : GH_MLS_REFUSAL_BROKEN_PROOF);
  sync_unverified(group);
  if (fresh)
    g_ptr_array_add(self->groups, group);
  else {
    static const guint hydrated_props[] = { GROUP_PROP_NAME, GROUP_PROP_DESCRIPTION, GROUP_PROP_EPOCH,
      GROUP_PROP_ACTIVE, GROUP_PROP_END, GROUP_PROP_REMOVED_BY, GROUP_PROP_IS_ADMIN,
      GROUP_PROP_PENDING_COMMIT, GROUP_PROP_UNSENT_WELCOMES, GROUP_PROP_LEAVING, GROUP_PROP_LEAVE_FAILED };
    for (guint k = 0; k < G_N_ELEMENTS(hydrated_props); k++)
      g_object_notify_by_pspec(object, group_props[hydrated_props[k]]);
  }
  g_object_thaw_notify(object);
  if (fresh)
    g_list_model_items_changed(G_LIST_MODEL(self), self->groups->len - 1, 0, 1);
  if (!self->disposed && account_matches_model(self)) {
    group_project_room(group);
    if (fresh)
      g_signal_emit(self, signals[SIGNAL_GROUP_ADDED], 0, group);
    else
      g_signal_emit(group, group_signals[GROUP_SIGNAL_MEMBERS_CHANGED], 0);
  }
  return g_steal_pointer(&hold);
}

static GPtrArray *
snapshot_welcome_evidence(GhMlsService *self)
{
  GPtrArray *evidence = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; i < self->known_key_packages->len; i++)
    g_ptr_array_add(evidence, g_strdup(g_ptr_array_index(self->known_key_packages, i)));
  return evidence;
}

static const gchar *key_package_cursor_key(GhMlsKeyPackageFormat format);
static gboolean key_package_produced(GhMlsService *self, GhMlsKeyPackageFormat format);

static guint
welcome_produced_formats(GhMlsService *self)
{
  guint formats = 0;
  for (guint i = 0; i < GH_MLS_KEY_PACKAGE_N_FORMATS; i++)
    if (key_package_produced(self, i))
      formats |= 1u << i;
  return formats;
}

static gboolean
prepare_welcome(GhMlsService *self, const GhNip17Message *welcome, WelcomeResult *result,
                GError **error)
{
  if (!running(self) || g_strcmp0(welcome->account_pubkey, self->account) != 0) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "The invitation belongs to an inactive or different account");
    return FALSE;
  }
  if (!lower_hex64(welcome->wrap_id) || !nostr_hex2bin(result->wrapper, welcome->wrap_id, 32)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Bad wrap id");
    return FALSE;
  }
  GhMessagePolicy *policy = gh_conversation_store_get_policy(self->conversations);
  if (policy && !gh_message_policy_is_loaded(policy)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                        "Account hide policy is not loaded");
    return FALSE;
  }
  result->hidden = policy && gh_message_policy_hides_author(policy, welcome->sender_pubkey);
  return TRUE;
}

static gboolean
persist_welcome(GhStore *store, MarmotStorage *storage, Marmot *marmot,
                const GhNip17Message *welcome, WelcomeResult *result, GError **error)
{
  const gint64 now = gh_clock_get_unix(gh_store_get_clock(store));
  if (result->hidden) {
    guint8 rumor[32];
    if (!lower_hex64(welcome->rumor_id) || !nostr_hex2bin(rumor, welcome->rumor_id, sizeof rumor)) {
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Bad invitation rumor id");
      return FALSE;
    }
    return gh_store_marmot_decline_hidden_welcome(storage, result->wrapper, rumor, now, error) &&
      gh_store_seen_add(store, GH_STORE_SEEN_WRAP, welcome->wrap_id, error) &&
      gh_store_seen_add(store, GH_STORE_SEEN_RUMOR, welcome->rumor_id, error);
  }
  MarmotWelcome *stored = NULL;
  result->verdict = marmot_process_welcome(marmot, result->wrapper, welcome->rumor_json, &stored);
  result->dm = stored && welcome_is_dm(stored);
  marmot_welcome_free(stored);
  /* A Welcome libmarmot refuses is a verdict too: it is recorded (as failed)
   * and its wrap is seen, so no signer is asked about it again. A storage
   * failure is not: nothing is recorded, a later session retries. */
  GError *store_error = gh_store_marmot_take_error(storage);
  if (store_error) {
    g_propagate_error(error, store_error);
    return FALSE;
  }
  /* When the Welcome was made (its seal-authenticated rumor's created_at,
   * bounded): the joined group is read from then (review M3). */
  guint8 account_key[32];
  if (!nostr_hex2bin(account_key, gh_store_get_account_pubkey(store), sizeof account_key)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Bad invitation account");
    return FALSE;
  }
  if (result->verdict != MARMOT_OK && !refused_record(storage, account_key, welcome, result->verdict)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Could not record an invitation that could not be opened");
    return FALSE;
  }
  g_autofree gchar *time_scope = welcome_time_scope(result->wrapper);
  gint64 made = CLAMP(welcome->created_at, 1, now);
  return (result->verdict != MARMOT_OK || gh_store_set_cursor(store, time_scope, "", made, error)) &&
    gh_store_seen_add(store, GH_STORE_SEEN_WRAP, welcome->wrap_id, error);
}

static gboolean
welcome_sink(gpointer data, const GhNip17Message *welcome, const gchar *relay_url, GError **error)
{
  GhMlsService *self = data;
  (void)relay_url;
  WelcomeResult result = { 0 };
  if (!prepare_welcome(self, welcome, &result, error))
    return FALSE;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, error))
    return FALSE;
  if (!persist_welcome(self->store, self->storage, self->marmot, welcome, &result, error)) {
    gh_store_rollback(self->store);
    return FALSE;
  }
  if (!gh_store_commit(self->store, error))
    return FALSE;
  if (result.hidden)
    return TRUE;
  if (result.verdict == MARMOT_OK) {
    if (result.dm) {
      /* Open the local room now: group_list_room() files it under Requests
       * unless the peer is already a contact. Joining locally isn't accepting
       * the message request or sending a message to the peer. */
      g_autoptr(GError) join_error = NULL;
      if (gh_mls_service_accept_invite(self, welcome->wrap_id, &join_error))
        return TRUE;
      g_message("Groundhog could not open a Marmot message request: %s", join_error->message);
    }
    g_signal_emit(self, signals[SIGNAL_INVITE_RECEIVED], 0, welcome->wrap_id);
  } else {
    g_message("Groundhog could not open an encrypted-group invitation: %s",
              marmot_error_string(result.verdict));
    g_signal_emit(self, signals[SIGNAL_INVITE_REFUSED], 0, welcome->wrap_id);
  }
  return TRUE;
}

/* Auto-joining a private DM is a second verdict: keep the invitation if
 * this savepoint fails, just as if the owner tried to accept after receive. */
static void
persist_welcome_dm(GhStore *store, MarmotStorage *storage, Marmot *engine,
                   GPtrArray *evidence, WelcomeResult *result)
{
  g_autoptr(GError) error = NULL;
  if (!gh_store_begin(store, &error)) {
    result->join_error = g_steal_pointer(&error);
    return;
  }
  MarmotGroup *joined = NULL;
  MarmotError verdict = marmot_accept_welcome_by_wrapper_id(engine, result->wrapper, &joined);
  if (verdict != MARMOT_OK || !joined) {
    marmot_group_free(joined);
    g_autoptr(GError) store_error = gh_store_marmot_take_error(storage);
    result->accept_verdict = !store_error;
    if (store_error) {
      gh_store_rollback(store);
      result->join_error = g_steal_pointer(&store_error);
    } else if (!gh_store_commit(store, &error)) {
      result->join_error = g_steal_pointer(&error);
    } else if (verdict == MARMOT_ERR_PROTOCOL_GROUP_MISMATCH) {
      result->join_error = g_error_new(GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_ADDRESS_TAKEN,
        "The invitation could not be accepted: %s", marmot_error_string(verdict));
    } else {
      MarmotError why = verdict != MARMOT_OK ? verdict : MARMOT_ERR_WELCOME_NOT_FOUND;
      result->join_error = g_error_new(GH_MLS_COMMIT_ERROR, why,
        "The invitation could not be accepted: %s", marmot_error_string(why));
    }
    return;
  }
  const MarmotGroupId *gid = &joined->mls_group_id;
  g_autofree gchar *gid_hex = to_hex(gid->data, gid->len);
  g_autofree gchar *welcome_scope = welcome_time_scope(result->wrapper);
  g_autofree gchar *cursor = cursor_scope_for(gid);
  g_autofree gchar *floor = floor_scope_for(gid);
  g_autofree gchar *origin = origin_scope_for(gid);
  gint64 made = 0, old_cursor = 0, old_floor = 0;
  gboolean ready = gh_store_mls_save_room(store, gid_hex, joined->name ? joined->name : "", NULL, &error) &&
    gh_store_get_cursor(store, welcome_scope, "", &made, &error) &&
    gh_store_get_cursor(store, cursor, "", &old_cursor, &error) &&
    gh_store_get_cursor(store, floor, "", &old_floor, &error);
  if (made <= 0)
    made = MAX(1, gh_clock_get_unix(gh_store_get_clock(store)) - JOIN_BACKFILL);
  ready = ready && gh_store_set_cursor(store, welcome_scope, "", 0, &error) &&
    (old_cursor || gh_store_set_cursor(store, cursor, "", made, &error)) &&
    (old_floor || gh_store_set_cursor(store, floor, "", made, &error)) &&
    gh_store_set_cursor(store, origin, "", ORIGIN_JOINED, &error) &&
    load_welcome_hydration(store, engine, storage, joined, gid_hex, evidence, &result->hydration, &error);
  if (ready) {
    MarmotKeyPackageProfile used = result->hydration.adopted
      ? MARMOT_KEY_PACKAGE_PROFILE_ADOPTED : MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8;
    guint8 account[32];
    if (nostr_hex2bin(account, gh_store_get_account_pubkey(store), sizeof account))
      (void)marmot_key_package_last_used_profile(engine, account, &used);
    result->rotate_adopted = used == MARMOT_KEY_PACKAGE_PROFILE_ADOPTED;
    GhMlsKeyPackageFormat format = result->rotate_adopted ? GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED
                                                          : GH_MLS_KEY_PACKAGE_FORMAT_LEGACY;
    if (result->produced_formats & (1u << format))
      ready = gh_store_set_cursor(store, KEY_PACKAGE_CURSOR, key_package_cursor_key(format), 0, &error);
  }
  if (!ready)
    gh_store_rollback(store);
  else
    ready = gh_store_commit(store, &error);
  if (!ready) {
    marmot_group_free(joined);
    result->join_error = g_steal_pointer(&error);
    return;
  }
  result->joined = joined;
  result->join_cursor = old_cursor ? old_cursor : made;
  result->join_floor = old_floor ? old_floor : made;
}

typedef struct {
  GWeakRef service;
  GCancellable *cancellable;
  guint64 generation;
  GhNip17Message message;
  MarmotConfig config;
  WelcomeResult result;
  GPtrArray *evidence;
  gboolean (*can_publish)(gpointer);
  GhDmInboxWriteDone done;
  gpointer data;
} WelcomeAdmission;

static gboolean
write_welcome(GhStore *store, gpointer data, GError **error)
{
  WelcomeAdmission *admission = data;
  if (g_cancellable_set_error_if_cancelled(admission->cancellable, error))
    return FALSE;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &admission->config, &storage, error);
  if (!engine)
    return FALSE;
  gboolean ok = persist_welcome(store, storage, engine, &admission->message, &admission->result, error);
  if (ok && admission->result.verdict == MARMOT_OK && admission->result.dm)
    persist_welcome_dm(store, storage, engine, admission->evidence, &admission->result);
  marmot_free(engine);
  return ok;
}

static void key_package_rotate(GhMlsService *self, gint format);
static void key_package_maybe_publish(GhMlsService *self);

static void
welcome_rotation_committed(GhMlsService *self, WelcomeResult *result)
{
  GhMlsKeyPackageFormat format = result->rotate_adopted ? GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED
                                                        : GH_MLS_KEY_PACKAGE_FORMAT_LEGACY;
  if ((result->produced_formats & (1u << format)) && key_package_produced(self, format))
    self->kp[format].rotate = TRUE;
  key_package_maybe_publish(self);
}

static void
welcome_write_done(gpointer data, const GError *error)
{
  WelcomeAdmission *admission = data;
  WelcomeResult *result = &admission->result;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&admission->service);
  if (!error && self && !self->disposed && self->generation == admission->generation &&
      admission->can_publish(admission->data) && !result->hidden) {
    const gchar *id = admission->message.wrap_id;
    if (result->joined) {
      g_autoptr(GhMlsGroup) group = project_welcome_group(self, result);
      gboolean publish = admission->can_publish(admission->data) && !self->disposed;
      if (publish) {
        group_subscribe(group);
        welcome_rotation_committed(self, result);
      }
      if (publish && admission->can_publish(admission->data) && !self->disposed)
        g_signal_emit(self, signals[SIGNAL_INVITES_CHANGED], 0);
    } else if (result->verdict == MARMOT_OK) {
      if (result->join_error)
        g_message("Groundhog could not open a Marmot message request: %s", result->join_error->message);
      if (result->accept_verdict) {
        key_package_maybe_publish(self);
        g_signal_emit(self, signals[SIGNAL_INVITES_CHANGED], 0);
      }
      g_signal_emit(self, signals[SIGNAL_INVITE_RECEIVED], 0, id);
    } else {
      g_message("Groundhog could not open an encrypted-group invitation: %s",
                marmot_error_string(result->verdict));
      g_signal_emit(self, signals[SIGNAL_INVITE_REFUSED], 0, id);
    }
  }
  admission->done(error, admission->data);
}

static void
welcome_admission_free(gpointer data)
{
  WelcomeAdmission *admission = data;
  g_weak_ref_clear(&admission->service);
  g_clear_object(&admission->cancellable);
  g_free(admission->message.wrap_id);
  g_free(admission->message.rumor_id);
  g_free(admission->message.sender_pubkey);
  if (admission->message.rumor_json) {
    sodium_memzero(admission->message.rumor_json, strlen(admission->message.rumor_json));
    g_free(admission->message.rumor_json);
  }
  marmot_group_free(admission->result.joined);
  welcome_hydration_clear(&admission->result.hydration);
  g_ptr_array_unref(admission->evidence);
  g_clear_error(&admission->result.join_error);
  g_free(admission);
}

static gboolean
welcome_submit(gpointer data, const GhNip17Message *welcome, gboolean (*can_publish)(gpointer),
               GhDmInboxWriteDone done, gpointer done_data)
{
  GhMlsService *self = data;
  if (!gh_store_has_worker(self->store))
    return FALSE;
  g_autoptr(GError) error = NULL;
  WelcomeResult result = { 0 };
  if (!prepare_welcome(self, welcome, &result, &error)) {
    done(error, done_data);
    return TRUE;
  }
  WelcomeAdmission *admission = g_new0(WelcomeAdmission, 1);
  g_weak_ref_init(&admission->service, self);
  admission->cancellable = self->cancellable ? g_object_ref(self->cancellable) : NULL;
  admission->generation = self->generation;
  admission->message = (GhNip17Message){ .wrap_id = g_strdup(welcome->wrap_id),
    .rumor_id = g_strdup(welcome->rumor_id), .rumor_json = g_strdup(welcome->rumor_json),
    .sender_pubkey = g_strdup(welcome->sender_pubkey), .created_at = welcome->created_at };
  admission->config = marmot_config_default();
  admission->config.allow_unproven_members = self->allow_unproven;
  admission->config.keep_first_add_permissive = upgrade_permissive();
  admission->result = result;
  admission->result.produced_formats = welcome_produced_formats(self);
  admission->evidence = snapshot_welcome_evidence(self);
  admission->can_publish = can_publish;
  admission->done = done;
  admission->data = done_data;
  gh_store_submit(self->store, write_welcome, welcome_write_done, admission, welcome_admission_free);
  return TRUE;
}

#ifdef GH_MLS_TEST_HOOKS
gboolean
gh_mls_service_test_receive_welcome(GhMlsService *self, const GhNip17Message *welcome,
                                     GError **error)
{
  return welcome_sink(self, welcome, NULL, error);
}
#endif

static GhMlsInvite *
invite_of(const MarmotWelcome *welcome)
{
  GhMlsInvite *invite = g_new0(GhMlsInvite, 1);
  invite->wrapper_id = to_hex(welcome->wrapper_event_id, 32);
  invite->inviter = to_hex(welcome->welcomer, 32);
  invite->group_name = g_strdup(welcome->group_name);
  invite->member_count = welcome->member_count;
  g_autoptr(GStrvBuilder) relays = g_strv_builder_new();
  for (size_t i = 0; i < welcome->group_relay_count; i++)
    if (welcome->group_relays[i])
      g_strv_builder_add(relays, welcome->group_relays[i]);
  invite->relays = g_strv_builder_end(relays);
  /* The DM shape: no name and exactly two members (the inviter and this
   * account). White Noise creates DMs as 2-member groups with an empty name. */
  invite->is_dm = welcome_is_dm(welcome);
  return invite;
}

GPtrArray *
gh_mls_service_list_invites(GhMlsService *self, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  MarmotWelcome **welcomes = NULL;
  size_t n = 0;
  MarmotPagination page = marmot_pagination_default();
  page.limit = 1000;
  drop_stale_error(self);
  MarmotError err = marmot_get_pending_welcomes(self->marmot, &page, &welcomes, &n);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "Reading the invitations", error);
    return NULL;
  }
  GPtrArray *out = g_ptr_array_new_with_free_func((GDestroyNotify)gh_mls_invite_free);
  for (size_t i = 0; i < n; i++) {
    if (welcomes[i]->state == MARMOT_WELCOME_STATE_PENDING)
      g_ptr_array_add(out, invite_of(welcomes[i]));
    marmot_welcome_free(welcomes[i]);
  }
  free(welcomes);
  return out;
}

static MarmotWelcome *
pending_welcome(GhMlsService *self, const gchar *wrapper_id, GError **error)
{
  MarmotWelcome **welcomes = NULL;
  size_t n = 0;
  MarmotPagination page = marmot_pagination_default();
  page.limit = 1000;
  MarmotError err = marmot_get_pending_welcomes(self->marmot, &page, &welcomes, &n);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "Reading the invitations", error);
    return NULL;
  }
  MarmotWelcome *found = NULL;
  for (size_t i = 0; i < n; i++) {
    g_autofree gchar *hex = to_hex(welcomes[i]->wrapper_event_id, 32);
    if (!found && welcomes[i]->state == MARMOT_WELCOME_STATE_PENDING &&
        g_strcmp0(hex, wrapper_id) == 0)
      found = welcomes[i];
    else
      marmot_welcome_free(welcomes[i]);
  }
  free(welcomes);
  if (!found)
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No such invitation");
  return found;
}

typedef enum { INVITES_NONE, INVITES_PENDING, INVITES_UNKNOWN } InvitesPending;

/* Whether a received invitation is still pending (neither accepted nor
 * declined nor refused). A listing that fails is UNKNOWN: callers treat it
 * as pending (review L1), never as "none". */
#ifdef GH_MLS_TEST_HOOKS
static gboolean test_fail_invitation_listing;

void
gh_mls_service_test_fail_invitation_listing(gboolean fail)
{
  test_fail_invitation_listing = fail;
}
#endif

static InvitesPending
invitations_pending(Marmot *engine, MarmotStorage *storage, gboolean fail_listing)
{
  MarmotWelcome **welcomes = NULL;
  size_t n = 0;
  MarmotPagination page = marmot_pagination_default();
  page.limit = 1000;
  g_autoptr(GError) stale = gh_store_marmot_take_error(storage);
  MarmotError listed = marmot_get_pending_welcomes(engine, &page, &welcomes, &n);
  if (fail_listing && listed == MARMOT_OK) {
    for (size_t i = 0; i < n; i++)
      marmot_welcome_free(welcomes[i]);
    free(welcomes);
    welcomes = NULL;
    n = 0;
    listed = MARMOT_ERR_STORAGE;   /* as a storage that cannot be read */
  }
  if (listed != MARMOT_OK) {
    g_clear_error(&stale);
    stale = gh_store_marmot_take_error(storage);
    return INVITES_UNKNOWN;
  }
  gboolean pending = FALSE;
  for (size_t i = 0; i < n; i++) {
    pending |= welcomes[i]->state == MARMOT_WELCOME_STATE_PENDING;
    marmot_welcome_free(welcomes[i]);
  }
  free(welcomes);
  return pending ? INVITES_PENDING : INVITES_NONE;
}

GhMlsGroup *
gh_mls_service_accept_invite(GhMlsService *self, const gchar *wrapper_id, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  if (!check_running(self, error))
    return NULL;
  guint8 wrapper[32];
  if (!lower_hex64(wrapper_id) || !nostr_hex2bin(wrapper, wrapper_id, 32)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Bad invitation id");
    return NULL;
  }
  drop_stale_error(self);
  MarmotGroup *joined = NULL;
  if (!gh_store_begin(self->store, error))
    return NULL;
  MarmotError err = marmot_accept_welcome_by_wrapper_id(self->marmot, wrapper, &joined);
  if (err != MARMOT_OK || !joined) {
    marmot_group_free(joined);
    /* A Welcome whose group address another group of ours has or had
     * (nostrc-scki): libmarmot refused it for good. Only here does this
     * error mean that (review N2). */
    if (err == MARMOT_ERR_PROTOCOL_GROUP_MISMATCH) {
      drop_stale_error(self);
      g_set_error(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_ADDRESS_TAKEN,
                  "The invitation could not be accepted: %s", marmot_error_string(err));
    } else {
      marmot_fail(self, err != MARMOT_OK ? err : MARMOT_ERR_WELCOME_NOT_FOUND,
                  "The invitation could not be accepted", error);
    }
    /* libmarmot keeps its deliberate outcomes (a retired duplicate). */
    if (!gh_store_commit(self->store, NULL))
      gh_store_rollback(self->store);
    /* The invitation may have left the pending state: a replacement held
     * for it is looked at again (review M1). A failed Welcome never asks
     * for a rotation itself. */
    key_package_maybe_publish(self);
    g_signal_emit(self, signals[SIGNAL_INVITES_CHANGED], 0);
    return NULL;
  }
  g_autofree gchar *gid_hex = to_hex(joined->mls_group_id.data, joined->mls_group_id.len);
  if (!gh_store_mls_save_room(self->store, gid_hex, joined->name ? joined->name : "", NULL,
                              error) ||
      !gh_store_commit(self->store, error)) {
    gh_store_rollback(self->store);
    marmot_group_free(joined);
    return NULL;
  }
  GhMlsGroup *group = ensure_group(self, &joined->mls_group_id);
  marmot_group_free(joined);
  group_refresh(group);
  if (group->active)
    group_list_room(group);
  /* Read from when the Welcome was made, however late it is accepted
   * (review M3); without that record, a little back from now. The record
   * goes: the invitation is used. */
  g_autofree gchar *time_scope = welcome_time_scope(wrapper);
  gint64 made = 0;
  if (!gh_store_get_cursor(self->store, time_scope, "", &made, NULL) || made <= 0)
    made = now_s(self) - JOIN_BACKFILL;
  gh_store_set_cursor(self->store, time_scope, "", 0, NULL);
  if (group->cursor == 0)
    save_cursor(group, MAX(made, 1));
  if (group->floor == 0)
    set_floor(group, made);
  set_origin(group, ORIGIN_JOINED);   /* never "created here" (nostrc-8ndz) */
  group_subscribe(group);
  /* MIP-00: the KeyPackage the Welcome used is spent; publish a new one of
   * its format (held while other invitations are pending:
   * key_package_hold_verdict()). libmarmot recorded which one it opened the
   * Welcome with (review N1); unknown (it predates the record), the group's
   * profile says. */
  MarmotKeyPackageProfile used = group->adopted ? MARMOT_KEY_PACKAGE_PROFILE_ADOPTED
                                                : MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8;
  drop_stale_error(self);
  if (marmot_key_package_last_used_profile(self->marmot, self->account_key, &used) != MARMOT_OK)
    drop_stale_error(self);
  key_package_rotate(self, used == MARMOT_KEY_PACKAGE_PROFILE_ADOPTED
                             ? GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED
                             : GH_MLS_KEY_PACKAGE_FORMAT_LEGACY);
  g_signal_emit(self, signals[SIGNAL_INVITES_CHANGED], 0);
  return group;
}

typedef struct {
  GTask *task;
  guint64 generation;
  MarmotConfig config;
  WelcomeResult result;
  GPtrArray *evidence;
} AcceptInvite;

static gboolean
write_accept_invite(GhStore *store, gpointer data, GError **error)
{
  AcceptInvite *accept = data;
  if (g_cancellable_set_error_if_cancelled(g_task_get_cancellable(accept->task), error))
    return FALSE;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &accept->config, &storage, error);
  if (!engine)
    return FALSE;
  persist_welcome_dm(store, storage, engine, accept->evidence, &accept->result);
  marmot_free(engine);
  /* A deliberate refusal can have a durable verdict even though the
   * operation reports failure to its caller. Finish the outer transaction. */
  return TRUE;
}

static void
accept_invite_free(gpointer data)
{
  AcceptInvite *accept = data;
  marmot_group_free(accept->result.joined);
  welcome_hydration_clear(&accept->result.hydration);
  g_ptr_array_unref(accept->evidence);
  g_clear_error(&accept->result.join_error);
  g_object_unref(accept->task);
  g_free(accept);
}

static void
accept_invite_done(gpointer data, const GError *error)
{
  AcceptInvite *accept = data;
  GhMlsService *self = g_task_get_source_object(accept->task);
  WelcomeResult *result = &accept->result;
  if (self->disposed || self->generation != accept->generation || !account_matches_model(self)) {
    g_task_return_new_error(accept->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The account changed before the invitation completed");
    return;
  }
  if (error) {
    g_task_return_error(accept->task, g_error_copy(error));
    return;
  }
  if (!result->joined) {
    if (result->accept_verdict) {
      key_package_maybe_publish(self);
      g_signal_emit(self, signals[SIGNAL_INVITES_CHANGED], 0);
    }
    if (result->join_error)
      g_task_return_error(accept->task, g_steal_pointer(&result->join_error));
    else
      g_task_return_new_error(accept->task, G_IO_ERROR, G_IO_ERROR_FAILED,
                              "Could not save the joined group");
    return;
  }
  g_autoptr(GhMlsGroup) group = project_welcome_group(self, result);
  if (self->disposed || self->generation != accept->generation || !account_matches_model(self)) {
    g_task_return_new_error(accept->task, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                            "The account changed before the invitation completed");
    return;
  }
  group_subscribe(group);
  welcome_rotation_committed(self, result);
  g_signal_emit(self, signals[SIGNAL_INVITES_CHANGED], 0);
  g_task_return_pointer(accept->task, g_steal_pointer(&group), g_object_unref);
}

void
gh_mls_service_accept_invite_async(GhMlsService *self, const gchar *wrapper_id,
                                   GCancellable *cancellable, GAsyncReadyCallback callback,
                                   gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  g_autoptr(GTask) task = g_task_new(self, cancellable, callback, user_data);
  g_task_set_source_tag(task, gh_mls_service_accept_invite_async);
  g_autoptr(GError) error = NULL;
  if (g_task_return_error_if_cancelled(task))
    return;
  if (!check_running(self, &error)) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  guint8 wrapper[32];
  if (!lower_hex64(wrapper_id) || !nostr_hex2bin(wrapper, wrapper_id, sizeof wrapper)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Bad invitation id");
    return;
  }
  if (!gh_store_has_worker(self->store)) {
    GhMlsGroup *group = gh_mls_service_accept_invite(self, wrapper_id, &error);
    if (group)
      g_task_return_pointer(task, g_object_ref(group), g_object_unref);
    else
      g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  AcceptInvite *accept = g_new0(AcceptInvite, 1);
  accept->task = g_steal_pointer(&task);
  accept->generation = self->generation;
  accept->result.produced_formats = welcome_produced_formats(self);
  accept->evidence = snapshot_welcome_evidence(self);
  memcpy(accept->result.wrapper, wrapper, sizeof wrapper);
  accept->config = marmot_config_default();
  accept->config.allow_unproven_members = self->allow_unproven;
  accept->config.keep_first_add_permissive = upgrade_permissive();
  gh_store_submit_metadata(self->store, write_accept_invite, accept_invite_done, accept,
                           accept_invite_free);
}

GhMlsGroup *
gh_mls_service_accept_invite_finish(GhMlsService *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  g_return_val_if_fail(g_async_result_is_tagged(result, gh_mls_service_accept_invite_async), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

gboolean
gh_mls_service_decline_invite(GhMlsService *self, const gchar *wrapper_id, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  drop_stale_error(self);
  MarmotWelcome *welcome = pending_welcome(self, wrapper_id, error);
  if (!welcome)
    return FALSE;
  MarmotError err = marmot_decline_welcome(self->marmot, welcome);
  marmot_welcome_free(welcome);
  if (err != MARMOT_OK)
    return marmot_fail(self, err, "The invitation could not be declined", error);
  /* A replacement held for pending invitations, looked at again. */
  key_package_maybe_publish(self);
  g_signal_emit(self, signals[SIGNAL_INVITES_CHANGED], 0);
  return TRUE;
}

/* ---- Verify (W24 review H1) ----------------------------------------------------------- */

typedef struct {
  GhMlsGroup *group;   /* a reference */
  gchar *account;
  guint64 run;
  guint64 generation;
  LookupCancellation cancel;
} VerifyOp;

static void
verify_op_free(gpointer data)
{
  VerifyOp *op = data;
  lookup_cancellation_clear(&op->cancel);
  g_clear_object(&op->group);
  g_free(op->account);
  g_free(op);
}

/* The account's devices in every group whose state is `from` become `to`. */
static void
verify_mark(GhMlsService *self, const gchar *account, GhMlsMemberIdentity from,
            GhMlsMemberIdentity to)
{
  for (guint i = 0; i < self->groups->len; i++) {
    GhMlsGroup *group = g_ptr_array_index(self->groups, i);
    gboolean changed = FALSE;
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, group->devices);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
      Device *device = value;
      if (device->state == from && g_strcmp0(device->account, account) == 0) {
        device->state = to;
        changed = TRUE;
      }
    }
    if (changed) {
      sync_unverified(group);
      g_signal_emit(group, group_signals[GROUP_SIGNAL_MEMBERS_CHANGED], 0);
    }
  }
}

static void
verify_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  GTask *task = data;
  GhMlsService *self = g_task_get_source_object(task);
  VerifyOp *op = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) found = gh_mls_key_package_evidence_lookup_finish(result, &error);
  if (self->disposed || op->run != self->run) {
    gboolean changed = self->disposed || op->generation != self->generation;
    g_task_return_new_error(task, G_IO_ERROR,
      changed ? G_IO_ERROR_CANCELLED : G_IO_ERROR_NOT_CONNECTED,
      "%s", changed ? "The account changed before the check finished"
                    : "The network connection changed before the check finished");
    g_object_unref(task);
    return;
  }
  g_hash_table_remove(self->verifying, op->account);
  if (g_task_return_error_if_cancelled(task)) {
    verify_mark(self, op->account, GH_MLS_MEMBER_CHECKING, GH_MLS_MEMBER_UNVERIFIED);
    g_object_unref(task);
    return;
  }
  for (guint i = 0; found && i < found->len; i++)
    remember_key_package(self, g_ptr_array_index(found, i));
  /* Every device of the account the answer confirms, in every group; the
   * asked group's others are recorded as checked (relays answered). */
  for (guint i = 0; i < self->groups->len; i++) {
    GhMlsGroup *group = g_ptr_array_index(self->groups, i);
    gboolean changed = FALSE;
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, group->devices);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
      Device *device = value;
      if ((device->state != GH_MLS_MEMBER_CHECKING &&
           device->state != GH_MLS_MEMBER_UNVERIFIED) ||
          g_strcmp0(device->account, op->account) != 0)
        continue;
      if (device_matches(device, found)) {
        device->state = GH_MLS_MEMBER_VERIFIED;
        device_save(group, device, GH_STORE_MLS_MEMBER_VERIFIED);
      } else {
        device->state = GH_MLS_MEMBER_UNVERIFIED;
        if (found && group == op->group)
          device_save(group, device, GH_STORE_MLS_MEMBER_NOT_FOUND);
      }
      changed = TRUE;
    }
    if (changed) {
      sync_unverified(group);
      g_signal_emit(group, group_signals[GROUP_SIGNAL_MEMBERS_CHANGED], 0);
    }
  }
  if (!found) {
    g_task_return_error(task, g_steal_pointer(&error));
  } else {
    g_task_return_int(task, gh_mls_group_get_member_identity(op->group, op->account, NULL));
  }
  g_object_unref(task);
}

void
gh_mls_service_verify_member_async(GhMlsService *self, GhMlsGroup *group, const gchar *member,
                                   GCancellable *cancellable, GAsyncReadyCallback callback,
                                   gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = g_task_new(self, cancellable, callback, user_data);
  g_task_set_source_tag(task, gh_mls_service_verify_member_async);
  GError *error = NULL;
  g_autofree gchar *account = member ? g_ascii_strdown(member, -1) : NULL;
  if (!check_running(self, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  Device *device = GH_IS_MLS_GROUP(group) && group->service == self && lower_hex64(account)
                     ? weakest_device(group, account) : NULL;
  if (!device || device->state == GH_MLS_MEMBER_PROVEN) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Not a member of this group whose identity needs checking");
    g_object_unref(task);
    return;
  }
  if (g_hash_table_contains(self->verifying, account)) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_BUSY,
                            "This person is being checked already");
    g_object_unref(task);
    return;
  }
  /* The discovery relays, then the person's own write relays: never the
   * group's relays, the one place a lookup could be tied to the group --
   * not even when a discovery or write relay is one of them (W24 review
   * A1; the lookup drops them in both phases). */
  g_auto(GStrv) all = discovery_relays(self);
  if (!all[0]) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "No discovery relay to look KeyPackages up on");
    g_object_unref(task);
    return;
  }
  g_autoptr(GHashTable) group_relays = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                             NULL);
  /* Earlier routing's relays are group relays too (nostrc-ms4d). */
  for (guint i = 0; group->read_relays && group->read_relays[i]; i++)
    g_hash_table_add(group_relays, gh_mls_relay_key(group->read_relays[i]));
  g_autoptr(GStrvBuilder) usable = g_strv_builder_new();
  for (guint i = 0; all[i]; i++) {
    g_autofree gchar *key = gh_mls_relay_key(all[i]);
    if (!g_hash_table_contains(group_relays, key))
      g_strv_builder_add(usable, all[i]);
  }
  g_auto(GStrv) relays = g_strv_builder_end(usable);
  if (!relays[0]) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "Every relay to ask is one of this group's relays");
    g_object_unref(task);
    return;
  }
  VerifyOp *op = g_new0(VerifyOp, 1);
  op->group = g_object_ref(group);
  op->account = g_strdup(account);
  op->run = self->run;
  op->generation = self->generation;
  lookup_cancellation_init(&op->cancel, cancellable, self->cancellable);
  g_task_set_task_data(task, op, verify_op_free);
  g_hash_table_add(self->verifying, g_strdup(account));
  verify_mark(self, account, GH_MLS_MEMBER_UNVERIFIED, GH_MLS_MEMBER_CHECKING);
  gh_mls_key_package_evidence_lookup_async(self->accounts, (const gchar *const *)relays,
                                           (const gchar *const *)group->read_relays, account,
                                           self->lookup_deadline, op->cancel.combined,
                                           verify_done, task);
}

GhMlsMemberIdentity
gh_mls_service_verify_member_finish(GhMlsService *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), GH_MLS_MEMBER_UNVERIFIED);
  GError *local = NULL;
  gssize identity = g_task_propagate_int(G_TASK(result), &local);
  if (local) {
    g_propagate_error(error, local);
    return GH_MLS_MEMBER_UNVERIFIED;
  }
  return (GhMlsMemberIdentity)identity;
}

gboolean
gh_mls_service_leave(GhMlsService *self, GhMlsGroup *group, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!GH_IS_MLS_GROUP(group) || group->service != self || !group->active) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "Not an active group of this account");
    return FALSE;
  }
  drop_stale_error(self);
  /* For everyone where the group supports it (nostrc-2um6): our SelfRemove,
   * durable in libmarmot, published now or once online; the group is
   * "leaving" until a member commits it. Leaving again gives up waiting. */
  group->leave_misses = 0;
  group->leave_admin_commit = FALSE;
  /* F3: clear the persisted miss counter on a fresh leave. */
  { g_autofree gchar *ms = leave_misses_scope(group);
    gh_store_set_cursor(self->store, ms, "", 0, NULL); }
  /* F2: after NOT_PROCESSED (the admin never acted on our Remove request),
   * a second press should leave on this device — don't re-request. */
  gboolean device_only = group->leave_failure == GH_MLS_LEAVE_FAILURE_NOT_PROCESSED;
  if (group->leave_failure != GH_MLS_LEAVE_FAILURE_NONE) {
    group->leave_failure = GH_MLS_LEAVE_FAILURE_NONE;
    g_object_notify_by_pspec(G_OBJECT(group), group_props[GROUP_PROP_LEAVE_FAILED]);
  }
  if (!group->leaving && !device_only) {
    MarmotError check = marmot_can_self_remove(self->marmot, &group->gid, NULL);
    if (check == MARMOT_ERR_OWN_COMMIT_PENDING) {
      g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_BUSY,
                          "Another change of this group is still being sent");
      return FALSE;
    }
    if (check == MARMOT_OK) {
      char *json = NULL;
      MarmotError err = marmot_self_remove(self->marmot, &group->gid, &json);
      if (err != MARMOT_OK)
        return marmot_fail(self, err, "The group could not be left", error);
      departures_cancel(group);
      upgrade_cancel(group);
      group_refresh(group);
      leave_start(group, json);
      free(json);
      return TRUE;
    }
  }
  /* On this device only: an admin, a member whose app cannot process a
   * leave, or giving up waiting. */
  leave_cancel(group);
  departures_cancel(group);
  upgrade_cancel(group);
  MarmotError err = marmot_leave_group(self->marmot, &group->gid);
  if (err != MARMOT_OK)
    return marmot_fail(self, err, "The group could not be left", error);
  group_unsubscribe(group);
  group_refresh(group);
  return TRUE;
}

static void
step_down_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  GhMlsService *self = GH_MLS_SERVICE(source);
  Op *op = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  if (!gh_mls_service_change_finish(self, result, &error)) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  if (self->disposed || self->generation != op->generation) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "The account changed");
    return;
  }

  /* Never fall back to leaving locally after the admin change. The group
   * may have changed again before this callback runs. */
  GhMlsLeave kind = gh_mls_service_leave_kind(self, op->group);
  if (self->online && self->run == op->run &&
      (kind == GH_MLS_LEAVE_EVERYONE || kind == GH_MLS_LEAVE_ADMINS) &&
      gh_mls_service_leave(self, op->group, &error)) {
    g_task_return_boolean(task, TRUE);
    return;
  }
  g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_LEAVE_AFTER_STEP_DOWN,
                          "Could not request leave after changing admins: %s",
                          error ? error->message : "the group leave is no longer available");
}

void
gh_mls_service_step_down_and_leave_async(GhMlsService *self, GhMlsGroup *group,
                                         const gchar *successor, GAsyncReadyCallback callback,
                                         gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = op_task(self, OP_STEP_DOWN, group, NULL, callback, user_data,
                       gh_mls_service_change_finish);
  GError *error = NULL;
  if (!check_change(self, group, &error)) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  if (gh_mls_service_leave_kind(self, group) != GH_MLS_LEAVE_DEVICE_ADMIN) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Not an admin leave");
    g_object_unref(task);
    return;
  }
  MarmotGroup *current = NULL;
  MarmotError read = marmot_get_group(self->marmot, &group->gid, &current);
  if (read != MARMOT_OK) {
    marmot_fail(self, read, "Could not read the group admins", &error);
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  g_autoptr(GArray) keys = g_array_new(FALSE, FALSE, 32);
  guint8 key[32];
  for (size_t i = 0; i < current->admin_count; i++)
    if (memcmp(current->admin_pubkeys[i], self->account_key, sizeof key) != 0)
      g_array_append_vals(keys, current->admin_pubkeys[i], 1);
  marmot_group_free(current);
  if (keys->len == 0) {
    if (!successor || g_str_equal(successor, self->account) ||
        !g_strv_contains((const gchar *const *)group->members, successor) ||
        !nostr_hex2bin(key, successor, sizeof key)) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                              "Choose a current member as the next admin");
      g_object_unref(task);
      return;
    }
    g_array_append_vals(keys, key, 1);
  } else if (successor) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_SUPERSEDED,
                            "The group already has another admin");
    g_object_unref(task);
    return;
  }
  GTask *commit = op_task(self, OP_STEP_DOWN, group, NULL, step_down_done, task,
                         gh_mls_service_change_finish);
  Op *op = g_task_get_task_data(commit);
  op->step_down_revision = group->order_revision;
  op->keys = g_steal_pointer(&keys);
  stage_change(commit, group, produce_metadata, op);
}

GhMlsLeave
gh_mls_service_leave_kind(GhMlsService *self, GhMlsGroup *group)
{
  if (!GH_IS_MLS_SERVICE(self) || !GH_IS_MLS_GROUP(group) || group->service != self ||
      !group->active)
    return GH_MLS_LEAVE_DEVICE;
  if (group->leaving)
    return GH_MLS_LEAVE_DEVICE_WAITING;
  /* F2: if the admin-based leave failed (NOT_PROCESSED), a second press
   * should leave on this device instead of re-requesting via the admin. */
  if (group->leave_failure == GH_MLS_LEAVE_FAILURE_NOT_PROCESSED)
    return GH_MLS_LEAVE_DEVICE;
  MarmotLeaveKind kind = MARMOT_LEAVE_SELF_REMOVE;
  switch (marmot_can_self_remove(self->marmot, &group->gid, &kind)) {
  case MARMOT_OK:
  case MARMOT_ERR_OWN_COMMIT_PENDING:   /* the same, once our change is out */
    return kind == MARMOT_LEAVE_REMOVE_REQUEST ? GH_MLS_LEAVE_ADMINS : GH_MLS_LEAVE_EVERYONE;
  case MARMOT_ERR_ADMIN_CANNOT_LEAVE:
    return GH_MLS_LEAVE_DEVICE_ADMIN;
  case MARMOT_ERR_UNSUPPORTED:
    return GH_MLS_LEAVE_DEVICE_UNSUPPORTED;
  default:
    return GH_MLS_LEAVE_DEVICE;
  }
}

/* ---- Account proof (libmarmot >= 0.10.0; review B2) --------------------------------------- */

static void key_package_maybe_publish(GhMlsService *self);

static void
identity_set_state(GhMlsService *self, GhMlsIdentityState state)
{
  if (self->identity == state)
    return;
  self->identity = state;
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_IDENTITY_STATE]);
}

/* KeyPackages and new groups need the proof (libmarmot refuses them). */
static gboolean
identity_ready(GhMlsService *self)
{
  return self->identity == GH_MLS_IDENTITY_NOT_REQUIRED ||
         self->identity == GH_MLS_IDENTITY_ENROLLED;
}

#if GH_MLS_SERVICE_ACCOUNT_PROOF
typedef struct {
  GWeakRef service;
  guint64 generation;
  gchar *template_json;
} IdentityJob;

static void
identity_job_free(IdentityJob *job)
{
  g_weak_ref_clear(&job->service);
  g_free(job->template_json);
  g_free(job);
}

/* The signer must return exactly the template, signed by the account. */
static gboolean
proof_matches(const gchar *template_json, const gchar *signed_json, const gchar *account)
{
  NostrEvent *want = nostr_event_new(), *got = nostr_event_new();
  gboolean ok = want && got &&
                nostr_event_deserialize_compact(want, template_json, NULL) == 1 &&
                nostr_event_deserialize_compact(got, signed_json, NULL) == 1 &&
                nostr_event_validate(got, NULL) == NOSTR_EVENT_VALIDATION_OK &&
                nostr_event_get_kind(got) == nostr_event_get_kind(want) &&
                g_strcmp0(nostr_event_get_pubkey(got), account) == 0 &&
                g_strcmp0(nostr_event_get_content(got), nostr_event_get_content(want)) == 0;
  if (want)
    nostr_event_free(want);
  if (got)
    nostr_event_free(got);
  return ok;
}

static void
identity_signed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  IdentityJob *job = data;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *signed_json = gh_account_controller_sign_finish(result, &error);
  g_autoptr(GhMlsService) self = g_weak_ref_get(&job->service);
  /* The request belongs to the account generation, not to a connection: a
   * network flap neither cancels it nor asks again (review N7). */
  if (!self || self->identity_generation != job->generation) {
    identity_job_free(job);
    return;
  }
  self->identity_busy = FALSE;
  if (!signed_json) {
    /* A refusal is not asked again until the next generation or an explicit
     * retry. Temporary unavailability leaves enrollment pending so a remote
     * signer can connect after the account becomes active. */
    g_message("Groundhog's encrypted groups wait for the signer: %s", error->message);
    GhMlsIdentityState state = GH_MLS_IDENTITY_FAILED;
    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
        g_error_matches(error, GH_SIGNER_ERROR, GH_SIGNER_ERROR_CANCELLED) ||
        g_error_matches(error, GH_SIGNER_ERROR, GH_SIGNER_ERROR_UNAVAILABLE))
      state = GH_MLS_IDENTITY_NONE;
    else if (g_error_matches(error, GH_SIGNER_ERROR, GH_SIGNER_ERROR_TIMED_OUT))
      state = GH_MLS_IDENTITY_EXPIRED;
    else if (g_error_matches(error, GH_SIGNER_ERROR, GH_SIGNER_ERROR_DENIED))
      state = GH_MLS_IDENTITY_DECLINED;
    identity_set_state(self, state);
    identity_job_free(job);
    return;
  }
  /* libmarmot checks it again; the template is local-only and never
   * published. */
  if (!proof_matches(job->template_json, signed_json, self->account) ||
      marmot_set_account_proof(self->marmot, self->account_key, signed_json) != MARMOT_OK) {
    drop_stale_error(self);
    g_message("Groundhog's signer returned something other than the account proof");
    identity_set_state(self, GH_MLS_IDENTITY_FAILED);
    identity_job_free(job);
    return;
  }
  identity_set_state(self, GH_MLS_IDENTITY_ENROLLED);
  identity_job_free(job);
  key_package_maybe_publish(self);
}
#endif

/* Asks the signer for this start's account proof when it is missing. */
static void
identity_enroll(GhMlsService *self)
{
#if GH_MLS_SERVICE_ACCOUNT_PROOF
  if (!running(self) || self->identity_busy || self->identity != GH_MLS_IDENTITY_NONE)
    return;
  if (gh_account_controller_get_active_backend(self->accounts) == GH_SIGNER_BACKEND_NIP46 &&
      (gh_account_controller_get_remote_state(self->accounts) != GH_REMOTE_SIGNER_READY ||
       !gh_account_controller_is_remote_storage_ready(self->accounts)))
    return;
  if (marmot_has_account_proof(self->marmot, self->account_key)) {
    identity_set_state(self, GH_MLS_IDENTITY_ENROLLED);
    return;
  }
  char *template_json = NULL;
  if (marmot_account_proof_template(self->marmot, self->account_key, &template_json) !=
        MARMOT_OK || !template_json) {
    free(template_json);
    drop_stale_error(self);
    identity_set_state(self, GH_MLS_IDENTITY_FAILED);
    return;
  }
  IdentityJob *job = g_new0(IdentityJob, 1);
  g_weak_ref_init(&job->service, self);
  job->generation = self->identity_generation;
  job->template_json = g_strdup(template_json);
  free(template_json);
  self->identity_busy = TRUE;
  identity_set_state(self, GH_MLS_IDENTITY_WAITING);
  gh_account_controller_sign_with_cancellable_async(self->accounts, job->template_json,
                                                    self->identity_cancellable,
                                                    identity_signed, job);
#else
  (void)self;
#endif
}

GhMlsIdentityState
gh_mls_service_get_identity_state(GhMlsService *self)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), GH_MLS_IDENTITY_NONE);
  return self->identity;
}

void
gh_mls_service_set_backfill_quiet(GhMlsService *self, guint quiet_ms)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  self->backfill_quiet_us = quiet_ms ? (gint64)quiet_ms * 1000
                                     : (gint64)GH_MLS_SERVICE_BACKFILL_QUIET_S * G_USEC_PER_SEC;
}

void
gh_mls_service_set_pending_shown(GhMlsService *self, guint shown_ms)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  self->pending_shown_us = shown_ms ? (gint64)shown_ms * 1000
                                    : (gint64)GH_MLS_SERVICE_PENDING_SHOWN_S * G_USEC_PER_SEC;
  for (guint i = 0; i < self->groups->len; i++)
    sync_decrypt_pending(g_ptr_array_index(self->groups, i));
}

void
gh_mls_service_set_backfill_limit(GhMlsService *self, guint max_events, gsize max_bytes)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  self->max_backfill_events = max_events ? max_events : GH_MLS_SERVICE_MAX_BACKFILL_EVENTS;
  self->max_backfill_bytes = max_bytes ? max_bytes : GH_MLS_SERVICE_MAX_BACKFILL_BYTES;
}

gboolean
gh_mls_service_retry_identity(GhMlsService *self, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!check_running(self, error))
    return FALSE;
  if (self->identity == GH_MLS_IDENTITY_DECLINED || self->identity == GH_MLS_IDENTITY_FAILED || self->identity == GH_MLS_IDENTITY_EXPIRED)
    identity_set_state(self, GH_MLS_IDENTITY_NONE);
  identity_enroll(self);
  if (self->key_package == GH_MLS_KEY_PACKAGE_NONE)
    key_package_maybe_publish(self);
  return TRUE;
}

/* The account generation changed (a switch, or the account activated
 * again): a pending request dies with the old one, and a decline is asked
 * again once, for the new one. */
static void
identity_new_generation(GhMlsService *self, guint64 generation)
{
  if (self->identity_generation == generation)
    return;
  if (self->identity_cancellable) {
    g_cancellable_cancel(self->identity_cancellable);
    g_clear_object(&self->identity_cancellable);
  }
  self->identity_generation = generation;
  self->identity_busy = FALSE;
  if (generation)
    self->identity_cancellable = g_cancellable_new();
  if (self->identity == GH_MLS_IDENTITY_WAITING || self->identity == GH_MLS_IDENTITY_DECLINED ||
      self->identity == GH_MLS_IDENTITY_FAILED || self->identity == GH_MLS_IDENTITY_EXPIRED)
    identity_set_state(self, GH_MLS_IDENTITY_NONE);
}

/* ---- KeyPackage (MIP-00) --------------------------------------------------------------- */

/* The formats the account publishes (nostrc-lf62): the adopted one (MDK 0.11,
 * current White Noise) when the producer is built in, and the MDK 0.8 one
 * (older White Noise, Amethyst's MIP-era Quartz), so that legacy peers can
 * still invite the account. Both are kind 30443 on the same write relays,
 * each in its own `d` slot with its own ACK-tied lifecycle; an inviter picks
 * the one its group's profile needs. The price: two KeyPackage events, and
 * a relay or observer can link the two slots to one account (they share
 * the author, relays and timing) and learn that it runs a client speaking
 * both formats. */
/* Whether the user lets people on older Marmot apps invite them (the
 * "mls-legacy-key-packages" setting; on unless switched off). */
static gboolean
legacy_wanted(GhMlsService *self)
{
  if (!self->settings)
    return TRUE;
  g_autoptr(GSettingsSchema) schema = NULL;
  g_object_get(self->settings, "settings-schema", &schema, NULL);
  return !schema || !g_settings_schema_has_key(schema, LEGACY_KEY_PACKAGES_KEY) ||
         g_settings_get_boolean(self->settings, LEGACY_KEY_PACKAGES_KEY);
}

static gboolean
key_package_produced(GhMlsService *self, GhMlsKeyPackageFormat format)
{
  gboolean adopted = GH_MLS_ADOPTED_KEY_PACKAGES && !self->legacy_only;
  if (format == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED)
    return adopted;
  /* Without the adopted one, the MDK 0.8 one is the only way in: kept. */
  return !adopted || legacy_wanted(self);
}

static const gchar *
key_package_cursor_key(GhMlsKeyPackageFormat format)
{
  return format == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED ? "adopted" : "";
}

static MarmotKeyPackageProfile
key_package_profile(GhMlsKeyPackageFormat format)
{
  return format == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED ? MARMOT_KEY_PACKAGE_PROFILE_ADOPTED
                                                     : MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8;
}

/* The account's state is its formats' together: PUBLISHED once every one
 * is, PUBLISHING or FAILED as soon as one is. */
static void
key_package_update_state(GhMlsService *self)
{
  GhMlsKeyPackageState state = GH_MLS_KEY_PACKAGE_PUBLISHED;
  gboolean publishing = FALSE, failed = FALSE, no_relays = FALSE, none = FALSE;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!key_package_produced(self, f))
      continue;
    switch (self->kp[f].state) {
    case GH_MLS_KEY_PACKAGE_PUBLISHING: publishing = TRUE; break;
    case GH_MLS_KEY_PACKAGE_FAILED: failed = TRUE; break;
    case GH_MLS_KEY_PACKAGE_NO_RELAYS: no_relays = TRUE; break;
    case GH_MLS_KEY_PACKAGE_PUBLISHED: break;
    default: none = TRUE; break;
    }
  }
  if (publishing)
    state = GH_MLS_KEY_PACKAGE_PUBLISHING;
  else if (failed)
    state = GH_MLS_KEY_PACKAGE_FAILED;
  else if (no_relays)
    state = GH_MLS_KEY_PACKAGE_NO_RELAYS;
  else if (none)
    state = GH_MLS_KEY_PACKAGE_NONE;
  if (self->key_package == state)
    return;
  self->key_package = state;
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_KEY_PACKAGE_STATE]);
}

static void
key_package_slot_set_state(KeyPackageSlot *slot, GhMlsKeyPackageState state)
{
  slot->state = state;
  key_package_update_state(slot->service);
}

/* Every format's state (the service stops, or has no relays). */
static void
key_package_set_state(GhMlsService *self, GhMlsKeyPackageState state)
{
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    self->kp[f].state = state;
  key_package_update_state(self);
}

static gboolean
key_package_any_busy(GhMlsService *self)
{
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    if (self->kp[f].busy)
      return TRUE;
  return FALSE;
}

/* Where the account's KeyPackages go (§4.3 own list publish; Marmot
 * transports/nostr.md "KeyPackage publication", nostrc-0bdg): its kind-10002
 * write-capable set only -- `r` entries marked "write" or unmarked, never
 * read-only ones, never the kind-10050 inbox relays -- the one set inviters
 * look them up on. Sorted, unique, at most 16. Both formats alike. */
static GStrv
key_package_relays(GhMlsService *self)
{
  g_autoptr(GPtrArray) urls = g_ptr_array_new_with_free_func(g_free);
  if (self->account_relays &&
      gh_account_relays_get_generation(self->account_relays) == self->generation) {
    const gchar *const *write = gh_account_relays_get_write_relays(self->account_relays);
    for (guint i = 0; write && write[i] && urls->len < MAX_GROUP_RELAYS; i++)
      if (gh_relay_url_validate(write[i], NULL) &&
          !g_ptr_array_find_with_equal_func(urls, write[i], g_str_equal, NULL))
        g_ptr_array_add(urls, g_strdup(write[i]));
  }
  g_ptr_array_sort(urls, compare_strings);
  g_ptr_array_add(urls, NULL);
  return (GStrv)g_ptr_array_steal(urls, NULL);
}

/* The baseline is separate from kind 10002: a new 10002 may already be
 * visible when the old KeyPackages are still on its former write relays.
 * For stores made before this record existed, the legacy KeyPackage info
 * retains the relay URLs with which it was made. */
static gboolean
key_package_load_write_relays(GhMlsService *self)
{
  if (self->kp_write_relays_loaded)
    return TRUE;
  guint8 *stored = NULL;
  size_t len = 0;
  MarmotError err = self->storage->mls_load(self->storage->ctx, KEY_PACKAGE_RELAY_SET,
                                           self->account_key, 32, &stored, &len);
  if (err == MARMOT_OK) {
    if ((len && !stored) || len > 16 * 4096) {
      free(stored);
      g_message("Groundhog's saved KeyPackage write relays are invalid");
      return FALSE;
    }
    if (len == 0) {
      free(stored);
      self->kp_write_relays = g_new0(gchar *, 1);
      self->kp_write_relays_loaded = TRUE;
      return TRUE;
    }
    g_autofree gchar *joined = g_strndup((const gchar *)stored, len);
    free(stored);
    GStrv urls = g_strsplit(joined, "\n", -1);
    guint count = g_strv_length(urls);
    gboolean valid = count > 0 && count <= MAX_GROUP_RELAYS;
    for (guint i = 0; valid && i < count; i++)
      valid = gh_relay_url_validate(urls[i], NULL) &&
              (i == 0 || g_strcmp0(urls[i - 1], urls[i]) < 0);
    if (!valid) {
      g_strfreev(urls);
      g_message("Groundhog's saved KeyPackage write relays are invalid");
      return FALSE;
    }
    self->kp_write_relays = urls;
  } else if (err == MARMOT_ERR_STORAGE_NOT_FOUND &&
             self->storage->find_key_packages_by_pubkey) {
    MarmotKeyPackageInfo **infos = NULL;
    size_t n = 0;
    err = self->storage->find_key_packages_by_pubkey(self->storage->ctx, self->account_key,
                                                      &infos, &n);
    MarmotKeyPackageInfo *newest = NULL;
    for (size_t i = 0; err == MARMOT_OK && i < n; i++)
      if (infos[i]->active && infos[i]->relay_count &&
          (!newest || infos[i]->created_at > newest->created_at))
        newest = infos[i];
    if (newest) {
      g_autoptr(GPtrArray) urls = g_ptr_array_new_with_free_func(g_free);
      for (size_t i = 0; i < newest->relay_count && urls->len < MAX_GROUP_RELAYS; i++)
        if (gh_relay_url_validate(newest->relay_urls[i], NULL) &&
            !g_ptr_array_find_with_equal_func(urls, newest->relay_urls[i], g_str_equal, NULL))
          g_ptr_array_add(urls, g_strdup(newest->relay_urls[i]));
      g_ptr_array_sort(urls, compare_strings);
      if (urls->len) {
        g_ptr_array_add(urls, NULL);
        self->kp_write_relays = (GStrv)g_ptr_array_steal(urls, NULL);
      }
    }
    for (size_t i = 0; i < n; i++) marmot_key_package_info_free(infos[i]);
    free(infos);
  }
  if (err != MARMOT_OK && err != MARMOT_ERR_STORAGE_NOT_FOUND) {
    g_message("Groundhog could not read its KeyPackage write relays (%d)", err);
    return FALSE;
  }
  self->kp_write_relays_loaded = TRUE;
  return TRUE;
}

/* Persist before sending any kind 30443: a relay may keep an event even if
 * its OK is lost, or the account may change 10002 before the OK arrives. */
static gboolean
key_package_load_candidates(GhMlsService *self)
{
  if (self->kp_candidates_loaded)
    return TRUE;
  guint8 *stored = NULL;
  size_t len = 0;
  MarmotError err = self->storage->mls_load(self->storage->ctx, KEY_PACKAGE_CANDIDATE_RELAYS,
                                           self->account_key, 32, &stored, &len);
  if (err == MARMOT_ERR_STORAGE_NOT_FOUND) {
    self->kp_candidate_relays = g_new0(gchar *, 1);
  } else if (err == MARMOT_OK && stored && len > 0 &&
             len <= MAX_KEY_PACKAGE_CANDIDATE_RELAYS * 4096 &&
             !memchr(stored, 0, len)) {
    g_autofree gchar *joined = g_strndup((const gchar *)stored, len);
    GStrv urls = g_strsplit(joined, "\n", -1);
    guint count = g_strv_length(urls);
    gboolean valid = count > 0 && count <= MAX_KEY_PACKAGE_CANDIDATE_RELAYS;
    for (guint i = 0; valid && i < count; i++)
      valid = gh_relay_url_validate(urls[i], NULL) &&
              (i == 0 || g_strcmp0(urls[i - 1], urls[i]) < 0);
    if (valid)
      self->kp_candidate_relays = urls;
    else
      g_strfreev(urls);
  }
  free(stored);
  if (!self->kp_candidate_relays) {
    g_message("Groundhog could not read its candidate KeyPackage relays (%d)", err);
    return FALSE;
  }
  self->kp_candidates_loaded = TRUE;
  return TRUE;
}

static gboolean
key_package_add_candidates(GhMlsService *self, const gchar *const *urls)
{
  g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; self->kp_candidate_relays[i]; i++)
    g_ptr_array_add(all, g_strdup(self->kp_candidate_relays[i]));
  gboolean added = FALSE;
  for (guint i = 0; urls[i]; i++)
    if (!g_ptr_array_find_with_equal_func(all, urls[i], g_str_equal, NULL)) {
      g_ptr_array_add(all, g_strdup(urls[i]));
      added = TRUE;
    }
  if (!added)
    return TRUE;
  if (all->len > MAX_KEY_PACKAGE_CANDIDATE_RELAYS) {
    g_message("Groundhog has too many candidate KeyPackage relays to reconcile safely");
    return FALSE;
  }
  g_ptr_array_sort(all, compare_strings);
  g_ptr_array_add(all, NULL);
  GStrv next = (GStrv)g_ptr_array_steal(all, NULL);
  g_autofree gchar *joined = g_strjoinv("\n", next);
  MarmotError err = self->storage->mls_store(self->storage->ctx, KEY_PACKAGE_CANDIDATE_RELAYS,
                                            self->account_key, 32,
                                            (const guint8 *)joined, strlen(joined));
  if (err != MARMOT_OK) {
    g_message("Groundhog could not record candidate KeyPackage relays (%d)", err);
    g_strfreev(next);
    return FALSE;
  }
  g_strfreev(self->kp_candidate_relays);
  self->kp_candidate_relays = next;
  return TRUE;
}

static gboolean
key_package_save_write_relays(GhMlsService *self, const gchar *const *urls)
{
  g_autofree gchar *joined = g_strjoinv("\n", (gchar **)urls);
  g_autoptr(GError) error = NULL;
  if (!gh_store_begin(self->store, &error)) {
    g_message("Groundhog could not begin KeyPackage relay reconciliation: %s", error->message);
    return FALSE;
  }
  MarmotError err = self->storage->mls_store(self->storage->ctx, KEY_PACKAGE_RELAY_SET,
                                            self->account_key, 32,
                                            (const guint8 *)joined, strlen(joined));
  if (err == MARMOT_OK && self->kp_candidate_relays && self->kp_candidate_relays[0])
    err = self->storage->mls_delete(self->storage->ctx, KEY_PACKAGE_CANDIDATE_RELAYS,
                                    self->account_key, 32);
  if (err != MARMOT_OK || !gh_store_commit(self->store, &error)) {
    gh_store_rollback(self->store);
    g_message("Groundhog could not record its KeyPackage write relays (%d)", err);
    return FALSE;
  }
  g_strfreev(self->kp_write_relays);
  self->kp_write_relays = g_strdupv((gchar **)urls);
  g_strfreev(self->kp_candidate_relays);
  self->kp_candidate_relays = g_new0(gchar *, 1);
  self->kp_write_relays_loaded = TRUE;
  return TRUE;
}

/* The KeyPackage producers. The adopted profile (kind 30443 of the adopted
 * Marmot spec: MLSMessage framing, app_components, no encoding or relays
 * tag) is built in with libmarmot's producer (CMake option
 * MARMOT_ADOPTED_KEY_PACKAGE_PRODUCER: GH_MLS_ADOPTED_KEY_PACKAGES, on by
 * default since nostrc-lf62); the MDK
 * 0.8 one always. Both use the enrolled account proof (the signer is
 * asynchronous). */
#if GH_MLS_ADOPTED_KEY_PACKAGES && defined(GH_MLS_TEST_HOOKS)
static GhMlsTestAdoptedProducer test_adopted_producer;

void
gh_mls_service_test_set_adopted_producer(GhMlsTestAdoptedProducer producer)
{
  test_adopted_producer = producer;
}
#endif

typedef MarmotError (*KeyPackageProducer)(Marmot *, const guint8 account[32],
                                          MarmotKeyPackageResult *);

static KeyPackageProducer
key_package_test_producer(void)
{
#if GH_MLS_ADOPTED_KEY_PACKAGES && defined(GH_MLS_TEST_HOOKS)
  return test_adopted_producer;
#else
  return NULL;
#endif
}

static MarmotError
key_package_make(Marmot *engine, const guint8 account[32], GhMlsKeyPackageFormat format,
                 const gchar *const *urls, KeyPackageProducer producer,
                 MarmotKeyPackageResult *made)
{
#if GH_MLS_ADOPTED_KEY_PACKAGES
  if (format == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED) {
    if (producer)
      return producer(engine, account, made);
    return marmot_create_key_package_for_profile(engine, MARMOT_KEY_PACKAGE_PROFILE_ADOPTED,
                                                  account, NULL, NULL, NULL, NULL, 0, made);
  }
#else
  (void)format;
  (void)producer;
#endif
  return marmot_create_key_package_unsigned(engine, account, (const char **)urls,
                                            g_strv_length((gchar **)urls), made);
}

#ifdef GH_MLS_TEST_HOOKS
gboolean
gh_mls_service_test_has_init_key(GhMlsService *self, const gchar *ref_hex)
{
  guint8 ref[32];
  bool present = false;
  g_assert_true(lower_hex64(ref_hex) && nostr_hex2bin(ref, ref_hex, sizeof ref));
  g_assert_cmpint(marmot_key_package_has_private_key(self->marmot, ref, &present), ==,
                  MARMOT_OK);
  return present;
}
#endif

static void key_package_sweep(GhMlsService *self);
static void key_package_withdrawn(KeyPackageSlot *slot);

static gboolean
key_package_sweep_fired(gpointer data)
{
  GhMlsService *self = data;
  self->key_package_sweep_timer = 0;
  key_package_sweep(self);
  key_package_maybe_publish(self);
  return G_SOURCE_REMOVE;
}

/* The sweep runs again at the earliest not_after left, whether or not a
 * publish check comes (review L3: e.g. an account without write relays). */
static void
key_package_schedule_expiry(GhMlsService *self, int64_t not_after)
{
  if (self->key_package_sweep_timer) {
    gh_clock_source_remove(self->clock, self->key_package_sweep_timer);
    self->key_package_sweep_timer = 0;
  }
  if (self->disposed || self->generation == 0)
    return;
  if (not_after <= 0)
    return;
  gint64 wait_s = MAX((gint64)not_after - now_s(self), 0) + 1;
  self->key_package_sweep_timer =
    gh_clock_timeout_add(self->clock, (guint64)wait_s * 1000, key_package_sweep_fired, self,
                         NULL);
}

static void
key_package_sweep_schedule(GhMlsService *self)
{
  int64_t not_after = 0;
  if (!self->disposed && self->generation) {
    drop_stale_error(self);
    if (marmot_key_package_next_expiry(self->marmot, self->account_key, &not_after) != MARMOT_OK) {
      drop_stale_error(self);
      not_after = 0;
    }
  }
  key_package_schedule_expiry(self, not_after);
}

/* Lifetime bound (foundation/key-packages.md): an expired KeyPackage's
 * private material goes, whatever its state. Runs at every start, every
 * publish check and at the earliest not_after (key_package_sweep_schedule). */
static void
key_package_sweep(GhMlsService *self)
{
  if (self->disposed || self->generation == 0)
    return;
  g_autoptr(GError) error = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, &error)) {
    g_message("Groundhog could not check its KeyPackages' lifetime: %s", error->message);
    return;
  }
  size_t deleted = 0;
  MarmotError err = marmot_key_package_sweep_expired(self->marmot, self->account_key, 0,
                                                     &deleted);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "Retiring expired KeyPackages", &error);
    gh_store_rollback(self->store);
    g_message("Groundhog could not retire its expired KeyPackages: %s", error->message);
    return;
  }
  if (!gh_store_commit(self->store, &error)) {
    gh_store_rollback(self->store);
    g_message("Groundhog could not retire its expired KeyPackages: %s", error->message);
  } else if (deleted > 0) {
    g_debug("Groundhog retired %" G_GSIZE_FORMAT " expired KeyPackage(s)", deleted);
  }
  key_package_sweep_schedule(self);
}

static gboolean
key_package_hold_fired(gpointer data)
{
  GhMlsService *self = data;
  self->key_package_hold_timer = 0;
  key_package_maybe_publish(self);
  return G_SOURCE_REMOVE;
}

static void
key_package_set_held(GhMlsService *self, gboolean held)
{
  if (self->key_package_held == held)
    return;
  self->key_package_held = held;
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_KEY_PACKAGE_HELD]);
}

static void
key_package_hold_stop(GhMlsService *self, gboolean forget)
{
  if (self->key_package_hold_timer) {
    gh_clock_source_remove(self->clock, self->key_package_hold_timer);
    self->key_package_hold_timer = 0;
  }
  key_package_set_held(self, FALSE);
  gint64 since = 0;
  if (forget && self->store &&
      gh_store_get_cursor(self->store, KEY_PACKAGE_HELD_CURSOR, "", &since, NULL) && since > 0)
    gh_store_set_cursor(self->store, KEY_PACKAGE_HELD_CURSOR, "", 0, NULL);
}

/* A due replacement (lifetime, the user's rotate, or a join) of a KeyPackage
 * that pending invitations were most likely made with (nostrc-0bdg, review
 * H1/M1). Its first relay OK makes libmarmot delete the old private key of
 * its format (foundation/key-packages.md: no later than the confirmed
 * replacement; "Local retention policy MUST NOT extend" that), and a
 * pending invitation could no longer be accepted. So the replacement is not
 * *published* while an invitation is pending -- the old KeyPackage stays
 * published and usable (last-resort) -- for at most
 * GhMlsServiceConfig.key_package_max_hold (GH_MLS_KEY_PACKAGE_MAX_HOLD) from
 * when the first was held (one start for every format), and never later
 * than GH_MLS_KEY_PACKAGE_EXPIRY_MARGIN before its format's current
 * KeyPackages' Lifetime ends. A format with no KeyPackage left (its first,
 * e.g. the adopted one after an upgrade) has nothing to protect and is not
 * held. Recorded in the store (a restart keeps the start); looked at again
 * on every accept, decline and failed accept, at every start and on a timer
 * (at most GH_MLS_KEY_PACKAGE_HOLD_RECHECK_S). An invitation list that
 * cannot be read counts as pending. */
typedef enum { HOLD_NO, HOLD_YES, HOLD_ENDED } HoldVerdict;

static HoldVerdict
key_package_hold_verdict(GhMlsService *self, GhMlsKeyPackageFormat format, gboolean pending,
                         const int64_t *prepared_expiry, gint64 *deadline)
{
  if (!pending)
    return HOLD_NO;
  int64_t expires = prepared_expiry ? *prepared_expiry : 0;
  if (!prepared_expiry) {
    drop_stale_error(self);
    if (marmot_key_package_next_expiry_for_profile(self->marmot, self->account_key,
                                                   key_package_profile(format), &expires) != MARMOT_OK) {
      drop_stale_error(self);
      expires = -1; /* unknown: hold, bounded by the cap alone */
    }
  }
  if (expires == 0)   /* nothing of this format published to protect */
    return HOLD_NO;
  gint64 now = now_s(self), since = 0;
  if (!gh_store_get_cursor(self->store, KEY_PACKAGE_HELD_CURSOR, "", &since, NULL) ||
      since <= 0 || since > now) {
    since = now;
    gh_store_set_cursor(self->store, KEY_PACKAGE_HELD_CURSOR, "", since, NULL);
  }
  *deadline = since + self->key_package_max_hold;
  if (expires > 0)
    *deadline = MIN(*deadline, (gint64)expires - GH_MLS_KEY_PACKAGE_EXPIRY_MARGIN);
  return now >= *deadline ? HOLD_ENDED : HOLD_YES;
}

/* Whether any format's replacement is held; the timer looks again by the
 * earliest deadline. */
static void
key_package_hold_apply(GhMlsService *self, gboolean ended, gint64 wake)
{
  gboolean held = FALSE;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    held |= self->kp[f].held;
  if (ended)
    g_message("Groundhog publishes a KeyPackage replacement although an invitation is still "
              "pending: it waited as long as it may");
  if (!held && !self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].keep_old_keys &&
      !self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].deferred_retire) {
    /* An ended hold keeps its start until a replacement is accepted. */
    key_package_hold_stop(self, !ended);
    return;
  }
  key_package_set_held(self, held);
  if (!self->key_package_hold_timer && wake != G_MAXINT64) {
    gint64 wait_s = MIN(wake - now_s(self), (gint64)GH_MLS_KEY_PACKAGE_HOLD_RECHECK_S);
    self->key_package_hold_timer =
      gh_clock_timeout_add(self->clock, (guint64)MAX(wait_s, 1) * 1000, key_package_hold_fired,
                           self, NULL);
  }
}

/* Persist the exact acknowledged ref across restarts. Cursors reject negative
 * values, so encode it as eight unsigned 32-bit words. */
static gboolean
key_package_deferred_store(GhMlsService *self, const guint8 ref[32], gboolean active,
                           GError **error)
{
  for (guint i = 0; active && i < 8; i++) {
    gint64 word = 0;
    for (guint j = 0; j < 4; j++)
      word = (word << 8) | ref[i * 4 + j];
    g_autofree gchar *key = g_strdup_printf("ref-%u", i);
    if (!gh_store_set_cursor(self->store, "mls/key-package-deferred", key, word, error))
      return FALSE;
  }
  return gh_store_set_cursor(self->store, "mls/key-package-deferred", "active",
                             active ? 1 : 0, error);
}

static void
key_package_deferred_load(GhMlsService *self)
{
  KeyPackageSlot *slot = &self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY];
  if (slot->deferred_loaded)
    return;
  slot->deferred_loaded = TRUE;
  gint64 active = 0;
  if (!gh_store_get_cursor(self->store, "mls/key-package-deferred", "active", &active, NULL) ||
      active != 1)
    return;
  for (guint i = 0; i < 8; i++) {
    gint64 word = 0;
    g_autofree gchar *key = g_strdup_printf("ref-%u", i);
    if (!gh_store_get_cursor(self->store, "mls/key-package-deferred", key, &word, NULL))
      return;
    for (guint j = 0; j < 4; j++)
      slot->deferred_ref[i * 4 + j] = (guint8)(word >> (24 - 8 * j));
  }
  slot->deferred_retire = TRUE;
  slot->deferred_persisted = TRUE;
}

static void
key_package_repair_set(GhMlsService *self, gboolean needed)
{
  KeyPackageSlot *slot = &self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY];
  slot->repair = needed;
  g_autoptr(GError) error = NULL;
  if (!gh_store_set_cursor(self->store, "mls/key-package-repair", "legacy",
                           needed ? 1 : 0, &error))
    g_message("Groundhog could not record KeyPackage relay repair: %s", error->message);
}

static void
key_package_repair_load(GhMlsService *self)
{
  KeyPackageSlot *slot = &self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY];
  if (slot->repair_loaded)
    return;
  slot->repair_loaded = TRUE;
  gint64 needed = 0;
  if (gh_store_get_cursor(self->store, "mls/key-package-repair", "legacy", &needed, NULL))
    slot->repair = needed != 0;
}

static gboolean
key_package_deferred_persist(GhMlsService *self)
{
  KeyPackageSlot *slot = &self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY];
  if (!slot->deferred_retire || slot->deferred_persisted)
    return TRUE;
  g_autoptr(GError) error = NULL;
  if (!gh_store_begin(self->store, &error))
    goto failed;
  if (!key_package_deferred_store(self, slot->deferred_ref, TRUE, &error) ||
      !gh_store_commit(self->store, &error)) {
    gh_store_rollback(self->store);
    goto failed;
  }
  slot->deferred_persisted = TRUE;
  return TRUE;
failed:
  g_message("Groundhog could not record deferred KeyPackage retirement: %s", error->message);
  schedule_retry(self);
  return FALSE;
}

static void
key_package_deferred_retire(GhMlsService *self)
{
  KeyPackageSlot *slot = &self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY];
  if (!slot->deferred_retire)
    return;
  g_autoptr(GError) error = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, &error))
    goto failed;
  MarmotError err = marmot_key_package_confirm_published(self->marmot, self->account_key,
                                                          slot->deferred_ref);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "Deferred KeyPackage retirement", &error);
    gh_store_rollback(self->store);
    goto failed;
  }
  if (!key_package_deferred_store(self, NULL, FALSE, &error) ||
      !gh_store_commit(self->store, &error)) {
    gh_store_rollback(self->store);
    goto failed;
  }
  slot->deferred_retire = FALSE;
  slot->deferred_persisted = FALSE;
  return;
failed:
  g_message("Groundhog could not perform deferred KeyPackage retirement: %s", error->message);
  schedule_retry(self);
}

/* The relay's OK for the KeyPackage in flight: the replacement is
 * confirmed, and libmarmot deletes the private material of every older
 * KeyPackage of its format's slot -- never before (ACK-tied replacement),
 * never the other format's. */
static void
key_package_confirm(KeyPackageSlot *slot)
{
  GhMlsService *self = slot->service;
  if (!slot->in_flight)
    return;
  slot->in_flight = FALSE;
  gboolean keep = slot->keep_old_keys;
  slot->keep_old_keys = FALSE;
  if (keep) {
    memcpy(slot->deferred_ref, slot->ref, sizeof slot->ref);
    slot->deferred_retire = TRUE;
    slot->deferred_persisted = FALSE;
  }
  g_autoptr(GError) error = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, &error)) {
    g_message("Groundhog could not retire its old KeyPackage: %s", error->message);
    schedule_retry(self);
    return;
  }
  /* nostrc-cyxb: a legacy KeyPackage forced out alongside an adopted one keeps
   * the previous keys (the pending invitation's Welcome still needs them).
   * Review finding 4: track that retirement was deferred; it runs when the
   * invitation hold ends (key_package_deferred_retire). */
  if (keep) {
    if (!key_package_deferred_store(self, slot->deferred_ref, TRUE, &error) ||
        !gh_store_commit(self->store, &error)) {
      gh_store_rollback(self->store);
      g_message("Groundhog could not record deferred KeyPackage retirement: %s", error->message);
      schedule_retry(self);
    } else {
      slot->deferred_persisted = TRUE;
    }
  } else {
    MarmotError err = marmot_key_package_confirm_published(self->marmot, self->account_key,
                                                           slot->ref);
    if (err != MARMOT_OK) {
      marmot_fail(self, err, "Retiring the old KeyPackage", &error);
      gh_store_rollback(self->store);
      g_message("Groundhog could not retire its old KeyPackage: %s", error->message);
      return;
    }
    if (slot->deferred_retire &&
        !key_package_deferred_store(self, NULL, FALSE, &error)) {
      gh_store_rollback(self->store);
      g_message("Groundhog could not clear deferred KeyPackage retirement: %s", error->message);
      return;
    }
    if (!gh_store_commit(self->store, &error)) {
      gh_store_rollback(self->store);
      g_message("Groundhog could not retire its old KeyPackage: %s", error->message);
      return;
    }
    slot->deferred_retire = FALSE;
    slot->deferred_persisted = FALSE;
  }
}

/* The `i` tag (KeyPackageRef) of a kind-30443 event, when it is exactly
 * @ref. */
static gboolean
key_package_event_has_ref(NostrEvent *event, const guint8 ref[32])
{
  g_autofree gchar *want = to_hex(ref, 32);
  NostrTags *tags = nostr_event_get_tags(event);
  guint found = 0;
  gboolean same = FALSE;
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (!tag || g_strcmp0(nostr_tag_get(tag, 0), "i") != 0)
      continue;
    found++;
    same = nostr_tag_size(tag) == 2 && g_strcmp0(nostr_tag_get(tag, 1), want) == 0;
  }
  return found == 1 && same;
}

typedef struct {
  GWeakRef service;
  guint64 run;
  GhMlsKeyPackageFormat format;
  GStrv urls;
  guint8 ref[32];      /* the KeyPackageRef being published */
  gboolean migration;
} KeyPackageJob;

static void key_package_migration_published(GhMlsService *self);

static void
key_package_job_free(KeyPackageJob *job)
{
  g_weak_ref_clear(&job->service);
  g_strfreev(job->urls);
  g_free(job);
}

static void
key_package_update(GhRelayPublish *publish, const GhRelayPublishResult *result, gpointer data)
{
  KeyPackageSlot *slot = data;
  GhMlsService *self = slot->service;
  if (result->outcome != GH_RELAY_PUBLISH_ACCEPTED)
    return;
  /* Every OK removes a retry destination; the first retires the keys. */
  if (publish == slot->withdrawal) {
    guint index;
    if (g_ptr_array_find_with_equal_func(slot->withdraw_remaining, result->url,
                                         g_str_equal, &index))
      g_ptr_array_remove_index(slot->withdraw_remaining, index);
    if (slot->withdrawing)
      key_package_withdrawn(slot);
    return;
  }
  if (slot->migrating)
    return; /* Re-signed envelope, same MLS keys: no lifecycle confirmation. */
  if (slot->state == GH_MLS_KEY_PACKAGE_PUBLISHED)
    return;
  /* The first relay OK (transports/nostr.md "Publish targets and
   * acknowledgements"): the replacement is confirmed. */
  key_package_confirm(slot);
  g_clear_pointer(&slot->pending_json, g_free);
  slot->held = FALSE;
  gboolean other_held = FALSE;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    other_held |= self->kp[f].held;
  if (!other_held && !self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].keep_old_keys &&
      !self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].deferred_retire)
    key_package_hold_stop(self, TRUE);
  key_package_sweep_schedule(self);
  g_autoptr(GError) error = NULL;
  /* A rotation asked for while this one was in flight (a Welcome joined
   * meanwhile) still stands: the publication time is not recorded, so the
   * next check publishes again (key_package_done() runs it). */
  if (!slot->rotate &&
      !gh_store_set_cursor(self->store, KEY_PACKAGE_CURSOR, key_package_cursor_key(slot->format),
                           now_s(self), &error))
    g_message("Groundhog could not record the KeyPackage publication: %s", error->message);
  g_free(slot->id);
  slot->id = g_strdup(gh_relay_publish_get_event_id(publish));
  if (slot->id) {
    if (slot->event_ids->len >= MAX_KEY_PACKAGE_EVENT_IDS)
      g_ptr_array_remove_index(slot->event_ids, 0);
    g_ptr_array_add(slot->event_ids, g_strdup(slot->id));
  }
  key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_PUBLISHED);
}

static gboolean
key_package_publish_free_idle(gpointer data)
{
  gh_relay_publish_unref(data);
  return G_SOURCE_REMOVE;
}

static void
key_package_done(GhRelayPublish *publish, const GhRelayPublishSummary *summary, gpointer data)
{
  KeyPackageSlot *slot = data;
  GhMlsService *self = slot->service;
  if (slot->publish == publish)
    slot->publish = NULL;
  slot->busy = FALSE;
  slot->in_flight = FALSE;
  if (slot->withdrawal == publish) {
    slot->withdrawal = NULL;
    gboolean retire_pending = slot->withdrawing;
    slot->withdrawing = FALSE;
    g_idle_add(key_package_publish_free_idle, publish);
    if (slot->withdraw_remaining->len && !key_package_produced(self, slot->format)) {
      schedule_retry(self);
    } else {
      g_clear_pointer(&slot->withdraw_json, g_free);
      g_clear_pointer(&slot->withdraw_remaining, g_ptr_array_unref);
      if (retire_pending)
        schedule_retry(self);
      else
        key_package_maybe_publish(self);
    }
    return;
  }
  if (slot->migrating) {
    slot->migrating = FALSE;
    gboolean all = summary->total > 0 && summary->accepted == summary->total;
    self->kp_migrated[slot->format] = all;
    if (all) {
      const gchar *id = gh_relay_publish_get_event_id(publish);
      g_free(slot->id);
      slot->id = g_strdup(id);
      if (id) {
        if (slot->event_ids->len >= MAX_KEY_PACKAGE_EVENT_IDS)
          g_ptr_array_remove_index(slot->event_ids, 0);
        g_ptr_array_add(slot->event_ids, g_strdup(id));
      }
      key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_PUBLISHED);
    } else {
      key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_FAILED);
    }
    g_idle_add(key_package_publish_free_idle, publish);
    key_package_migration_published(self);
    return;
  }
  if (!summary->any_accepted) {
    slot->keep_old_keys = FALSE;
    key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_FAILED);
    schedule_retry(self);
  }
  slot->all_acked = summary->total > 0 &&
                    summary->accepted == summary->total;
  if (slot->format == GH_MLS_KEY_PACKAGE_FORMAT_LEGACY &&
      key_package_produced(self, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED)) {
    if (summary->accepted < summary->total) {
      key_package_repair_set(self, TRUE);
      if (summary->any_accepted)
        slot->rotate = TRUE;
      g_autoptr(GError) error = NULL;
      if (!gh_store_set_cursor(self->store, KEY_PACKAGE_CURSOR,
                               key_package_cursor_key(slot->format), 0, &error))
        g_message("Groundhog could not record a KeyPackage relay repair: %s", error->message);
      schedule_retry(self);
    } else {
      key_package_repair_set(self, FALSE);
    }
  }
  g_idle_add(key_package_publish_free_idle, publish);
  if (!self->kp_write_relays && !key_package_any_busy(self)) {
    const gchar *const *published_urls = NULL;
    gboolean all = TRUE;
    for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
      if (!key_package_produced(self, f)) continue;
      KeyPackageSlot *other = &self->kp[f];
      if (!other->all_acked || !other->published_urls ||
          (published_urls && !g_strv_equal(published_urls,
                                           (const gchar *const *)other->published_urls)))
        all = FALSE;
      published_urls = (const gchar *const *)other->published_urls;
    }
    if (all && published_urls)
      key_package_save_write_relays(self, published_urls);
  }
  /* A rotation asked for, or the MDK 0.8 format switched on or off, while
   * this round was in flight. */
  gboolean rotate = self->key_package_recheck;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    rotate |= self->kp[f].rotate;
  /* A due rotation can publish directly to a changed 10002 set. It makes
   * the new slots reachable, but the old relays still need ACK-gated cleanup. */
  g_auto(GStrv) current_urls = key_package_relays(self);
  gboolean relay_set_pending = self->kp_write_relays &&
    !g_strv_equal((const gchar *const *)self->kp_write_relays,
                  (const gchar *const *)current_urls);
  for (guint i = 0; self->kp_candidate_relays && self->kp_candidate_relays[i]; i++)
    relay_set_pending |= !g_strv_contains((const gchar *const *)current_urls,
                                           self->kp_candidate_relays[i]);
  if (summary->any_accepted && (rotate || relay_set_pending) &&
      !key_package_any_busy(self) && !self->retry)
    key_package_maybe_publish(self);
}

static void
key_package_send(KeyPackageSlot *slot, const gchar *const *urls,
                 const gchar *signed_json, gboolean migration, const GError *sign_error)
{
  GhMlsService *self = slot->service;
  g_autoptr(GError) error = sign_error ? g_error_copy(sign_error) : NULL;
  GhRelayPublish *publish = signed_json ? gh_relay_publish_new(self->generation, signed_json,
                                                      key_package_update, key_package_done,
                                                      slot, &error)
                               : NULL;
  guint added = 0;
  for (guint i = 0; publish && urls[i]; i++) {
    if (!gh_relay_publish_add_url(publish, urls[i], NULL))
      continue;
    /* §4.3 own list publish: the account signs in only on challenge. */
    gh_auth_policy_apply_publish(self->policy, publish, GH_AUTH_PURPOSE_OWN_LIST_PUBLISH,
                                 urls[i], NULL);
    added++;
  }
  if (publish && self->publish_deadline)
    gh_relay_publish_set_deadline(publish, self->publish_deadline);
  if (publish && added) {
    slot->publish = publish;
    slot->in_flight = TRUE;
    slot->migrating = migration;
    if (gh_relay_publish_start(publish, &error))
      return;
  }
  g_message("Groundhog could not publish its KeyPackage: %s",
            error ? error->message : "the signer or relay targets were unavailable");
  slot->publish = NULL;
  slot->in_flight = FALSE;
  if (publish)
    gh_relay_publish_unref(publish);
  slot->busy = FALSE;
  slot->migrating = FALSE;
  slot->keep_old_keys = FALSE;
  if (!migration && slot->format == GH_MLS_KEY_PACKAGE_FORMAT_LEGACY &&
      key_package_produced(self, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED)) {
    key_package_repair_set(self, TRUE);
    if (!slot->pending_json)
      slot->rotate = TRUE;
    gh_store_set_cursor(self->store, KEY_PACKAGE_CURSOR, key_package_cursor_key(slot->format),
                        0, NULL);
  }
  key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_FAILED);
  schedule_retry(self);
  if (migration)
    key_package_migration_published(self);
}

static void
key_package_signed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  KeyPackageJob *job = data;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *signed_json = gh_account_controller_sign_finish(result, &error);
  g_autoptr(GhMlsService) self = g_weak_ref_get(&job->service);
  if (!self || self->run != job->run || !running(self)) {
    key_package_job_free(job);
    return;
  }
  KeyPackageSlot *slot = &self->kp[job->format];
  if (job->migration) {
    g_auto(GStrv) current = key_package_relays(self);
    if (self->kp_reconcile_timer ||
        !g_strv_equal((const gchar *const *)current, (const gchar *const *)job->urls)) {
      slot->busy = FALSE;
      slot->migrating = FALSE;
      key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_PUBLISHED);
      key_package_migration_published(self);
      key_package_job_free(job);
      return;
    }
  }
  /* The signer must have signed exactly a KeyPackage of this account, the
   * one just made (its KeyPackageRef is what a relay OK confirms). */
  NostrEvent *event = signed_json ? nostr_event_new() : NULL;
  gboolean ok = event && nostr_event_deserialize_compact(event, signed_json, NULL) == 1 &&
                nostr_event_validate(event, NULL) == NOSTR_EVENT_VALIDATION_OK &&
                nostr_event_get_kind(event) == MARMOT_KIND_KEY_PACKAGE &&
                g_strcmp0(nostr_event_get_pubkey(event), self->account) == 0 &&
                key_package_event_has_ref(event, job->ref);
  if (event)
    nostr_event_free(event);
  memcpy(slot->ref, job->ref, sizeof slot->ref);
  if (ok && !job->migration)
    slot->pending_json = g_strdup(signed_json);
  key_package_send(slot, (const gchar *const *)job->urls, ok ? signed_json : NULL,
                   job->migration, error);
  key_package_job_free(job);
}

/* A cached signature still describes the same live key and relay tags.
 * An explicit newer rotation, an expired key or changed relay tags needs
 * a new envelope instead. */
static gboolean
key_package_can_retry(KeyPackageSlot *slot, const gchar *const *urls)
{
  bool present = false;
  return slot->pending_json && !slot->rotate && slot->published_urls &&
    g_strv_equal((const gchar *const *)slot->published_urls, urls) &&
    marmot_key_package_has_private_key(slot->service->marmot, slot->ref, &present) == MARMOT_OK &&
    present;
}

static void
key_package_sign_made(GhMlsService *self, GhMlsKeyPackageFormat format,
                       const gchar *const *urls, const MarmotKeyPackageResult *made)
{
  KeyPackageSlot *slot = &self->kp[format];
  slot->busy = TRUE;
  g_strfreev(slot->published_urls);
  slot->published_urls = g_strdupv((gchar **)urls);
  slot->all_acked = FALSE;
  key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_PUBLISHING);
  KeyPackageJob *job = g_new0(KeyPackageJob, 1);
  g_weak_ref_init(&job->service, self);
  job->run = self->run;
  job->format = format;
  job->urls = g_strdupv((gchar **)urls);
  memcpy(job->ref, made->key_package_ref, sizeof job->ref);
  gh_account_controller_sign_with_cancellable_async(self->accounts, made->event_json,
                                                    self->cancellable, key_package_signed,
                                                    job);
}

typedef struct {
  GWeakRef service;
  guint64 run;
  GCancellable *cancel;
  GhMlsKeyPackageFormat format;
  MarmotConfig config;
  MarmotIdentity *identity;
  KeyPackageProducer producer;
  GStrv urls;
  guint8 account[32];
  MarmotKeyPackageResult made;
} KeyPackageMake;

static gboolean
write_key_package(GhStore *store, gpointer data, GError **error)
{
  KeyPackageMake *job = data;
  if (g_cancellable_set_error_if_cancelled(job->cancel, error))
    return FALSE;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &job->config, &storage, error);
  if (!engine)
    return FALSE;
  MarmotError rc = marmot_identity_apply(engine, job->identity);
  if (rc == MARMOT_OK)
    rc = key_package_make(engine, job->account, job->format, (const gchar *const *)job->urls,
                          job->producer, &job->made);
  if (rc != MARMOT_OK) {
    GError *cause = gh_store_marmot_take_error(storage);
    if (cause)
      g_propagate_prefixed_error(error, cause, "Making a KeyPackage: ");
    else
      g_set_error(error, GH_MLS_COMMIT_ERROR, rc, "Making a KeyPackage: %s", marmot_error_string(rc));
  }
  marmot_free(engine);
  return rc == MARMOT_OK && !g_cancellable_set_error_if_cancelled(job->cancel, error);
}

static void
key_package_made(gpointer data, const GError *error)
{
  KeyPackageMake *job = data;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&job->service);
  if (!self || !running(self) || self->run != job->run)
    return;
  KeyPackageSlot *slot = &self->kp[job->format];
  if (error) {
    g_message("Groundhog could not make a KeyPackage: %s", error->message);
    slot->busy = FALSE;
    slot->rotate = TRUE;
    slot->keep_old_keys = FALSE;
    if (job->format == GH_MLS_KEY_PACKAGE_FORMAT_LEGACY &&
        key_package_produced(self, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED))
      key_package_repair_set(self, TRUE);
    key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_FAILED);
    schedule_retry(self);
    return;
  }
  /* A signer call cannot precede the worker's durable commit. */
  key_package_sign_made(self, job->format, (const gchar *const *)job->urls, &job->made);
}

static void
key_package_make_free(gpointer data)
{
  KeyPackageMake *job = data;
  g_weak_ref_clear(&job->service);
  g_clear_object(&job->cancel);
  g_strfreev(job->urls);
  marmot_identity_free(job->identity);
  marmot_key_package_result_free(&job->made);
  g_free(job);
}

/* Makes the format's KeyPackage (its private init key stored, encrypted,
 * before anything is signed) and has it signed and published. */
static void
key_package_publish(GhMlsService *self, GhMlsKeyPackageFormat format, const gchar *const *urls)
{
  KeyPackageSlot *slot = &self->kp[format];
  if (key_package_can_retry(slot, urls)) {
    slot->busy = TRUE;
    key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_PUBLISHING);
    key_package_send(slot, urls, slot->pending_json, FALSE, NULL);
    return;
  }
  g_clear_pointer(&slot->pending_json, g_free);
  if (gh_store_has_worker(self->store)) {
    MarmotIdentity *identity = marmot_identity_snapshot(self->marmot);
    if (!identity) {
      slot->rotate = TRUE;
      key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_FAILED);
      schedule_retry(self);
      return;
    }
    KeyPackageMake *job = g_new0(KeyPackageMake, 1);
    g_weak_ref_init(&job->service, self);
    job->run = self->run;
    job->cancel = self->cancellable ? g_object_ref(self->cancellable) : NULL;
    job->format = format;
    job->config = marmot_config_default();
    job->identity = identity;
    job->producer = key_package_test_producer();
    job->urls = g_strdupv((GStrv)urls);
    memcpy(job->account, self->account_key, sizeof job->account);
    slot->busy = TRUE;
    slot->rotate = FALSE;
    gh_store_submit_metadata(self->store, write_key_package, key_package_made, job,
                             key_package_make_free);
    key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_PUBLISHING);
    return;
  }
  MarmotKeyPackageResult made;
  memset(&made, 0, sizeof made);
  g_autoptr(GError) error = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, &error)) {
    slot->keep_old_keys = FALSE;
    slot->rotate = TRUE;
    if (format == GH_MLS_KEY_PACKAGE_FORMAT_LEGACY &&
        key_package_produced(self, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED))
      key_package_repair_set(self, TRUE);
    schedule_retry(self);
    return;
  }
  MarmotError err = key_package_make(self->marmot, self->account_key, format, urls,
                                      key_package_test_producer(), &made);
  if (err != MARMOT_OK || !gh_store_commit(self->store, &error)) {
    if (err != MARMOT_OK) {
      marmot_fail(self, err, "Making a KeyPackage", &error);
      gh_store_rollback(self->store);
    }
    g_message("Groundhog could not make a KeyPackage: %s", error->message);
    marmot_key_package_result_free(&made);
    slot->keep_old_keys = FALSE;
    key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_FAILED);
    schedule_retry(self);
    return;
  }
  slot->rotate = FALSE;
  key_package_sign_made(self, format, urls, &made);
  marmot_key_package_result_free(&made);
}

static void
key_package_republish(GhMlsService *self, GhMlsKeyPackageFormat format,
                      const gchar *const *urls)
{
  KeyPackageSlot *slot = &self->kp[format];
  MarmotKeyPackageResult made = { 0 };
  MarmotError err = marmot_republish_key_package_unsigned(self->marmot,
                                                            key_package_profile(format),
                                                            self->account_key,
                                                            (const char **)urls,
                                                            g_strv_length((gchar **)urls),
                                                            &made);
  if (err != MARMOT_OK) {
    g_autoptr(GError) error = NULL;
    marmot_fail(self, err, "Reusing a KeyPackage on new write relays", &error);
    g_message("Groundhog could not migrate its KeyPackage: %s", error->message);
    /* If the local KeyPackage expired while the list was being edited,
     * ordinary rotation is the only safe recovery. */
    if (err == MARMOT_ERR_STORAGE_NOT_FOUND || err == MARMOT_ERR_VALIDATION)
      slot->rotate = TRUE;
    key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_FAILED);
    key_package_migration_published(self);
    return;
  }
  slot->busy = TRUE;
  slot->migrating = TRUE;
  key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_PUBLISHING);
  KeyPackageJob *job = g_new0(KeyPackageJob, 1);
  g_weak_ref_init(&job->service, self);
  job->run = self->run;
  job->format = format;
  job->migration = TRUE;
  job->urls = g_strdupv((gchar **)urls);
  memcpy(job->ref, made.key_package_ref, sizeof job->ref);
  gh_account_controller_sign_with_cancellable_async(self->accounts, made.event_json,
                                                    self->cancellable, key_package_signed,
                                                    job);
  marmot_key_package_result_free(&made);
}

static void
key_package_migration_reset(GhMlsService *self)
{
  self->kp_migrating = FALSE;
  self->kp_launching = FALSE;
  g_clear_pointer(&self->kp_target_relays, g_strfreev);
  g_clear_pointer(&self->kp_cleanup_urls, g_strfreev);
  g_clear_pointer(&self->kp_cleanup_json, g_free);
  self->kp_cleanup_offset = 0;
  memset(self->kp_migrated, 0, sizeof self->kp_migrated);
}

static void key_package_cleanup_update(GhRelayPublish *publish,
                                       const GhRelayPublishResult *result, gpointer data);
static void key_package_cleanup_done(GhRelayPublish *publish,
                                     const GhRelayPublishSummary *summary, gpointer data);

/* GhRelayPublish caps one operation at 16 URLs. Never skip a URL and then
 * mistake the smaller operation's all-ACK summary for complete cleanup. */
static gboolean
key_package_cleanup_start_next(GhMlsService *self)
{
  g_autoptr(GError) error = NULL;
  GhRelayPublish *publish = gh_relay_publish_new(self->generation, self->kp_cleanup_json,
                                                 key_package_cleanup_update,
                                                 key_package_cleanup_done, self, &error);
  guint added = 0;
  for (guint i = self->kp_cleanup_offset;
       publish && self->kp_cleanup_urls[i] && added < 16; i++) {
    if (!gh_relay_publish_add_url(publish, self->kp_cleanup_urls[i], &error))
      break;
    gh_auth_policy_apply_publish(self->policy, publish, GH_AUTH_PURPOSE_OWN_LIST_PUBLISH,
                                 self->kp_cleanup_urls[i], NULL);
    added++;
  }
  if (publish && self->publish_deadline)
    gh_relay_publish_set_deadline(publish, self->publish_deadline);
  if (publish && added && !error)
    self->kp_cleanup = publish;
  if (!publish || !added || error || !gh_relay_publish_start(publish, &error)) {
    g_message("Groundhog could not remove KeyPackages from old write relays: %s",
              error ? error->message : "the deletion could not be published");
    self->kp_cleanup = NULL;
    if (publish) gh_relay_publish_unref(publish);
    return FALSE;
  }
  return TRUE;
}

static void
key_package_cleanup_done(GhRelayPublish *publish, const GhRelayPublishSummary *summary,
                         gpointer data)
{
  GhMlsService *self = data;
  if (self->kp_cleanup == publish)
    self->kp_cleanup = NULL;
  g_idle_add(key_package_publish_free_idle, publish);
  gboolean all = summary->total > 0 && summary->accepted == summary->total;
  if (all) {
    self->kp_cleanup_offset += summary->total;
    if (self->kp_cleanup_urls[self->kp_cleanup_offset]) {
      if (!key_package_cleanup_start_next(self)) {
        key_package_migration_reset(self);
        schedule_retry(self);
      }
      return;
    }
    all = key_package_save_write_relays(self, (const gchar *const *)self->kp_target_relays);
  }
  key_package_migration_reset(self);
  if (!all)
    schedule_retry(self);
  else
    key_package_maybe_publish(self); /* a newer 10002 may have arrived */
}

static void
key_package_cleanup_update(GhRelayPublish *publish, const GhRelayPublishResult *result,
                           gpointer data)
{
  (void)publish;
  (void)result;
  (void)data;
}

static void
key_package_cleanup_signed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  KeyPackageJob *job = data;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *signed_json = gh_account_controller_sign_finish(result, &error);
  g_autoptr(GhMlsService) self = g_weak_ref_get(&job->service);
  if (!self || self->run != job->run || !running(self)) {
    key_package_job_free(job);
    return;
  }
  g_auto(GStrv) current = key_package_relays(self);
  if (self->kp_reconcile_timer ||
      !g_strv_equal((const gchar *const *)current,
                    (const gchar *const *)self->kp_target_relays)) {
    key_package_migration_reset(self);
    key_package_maybe_publish(self);
    key_package_job_free(job);
    return;
  }
  NostrEvent *event = signed_json ? nostr_event_new() : NULL;
  gboolean ok = event && nostr_event_deserialize_compact(event, signed_json, NULL) == 1 &&
                nostr_event_validate(event, NULL) == NOSTR_EVENT_VALIDATION_OK &&
                nostr_event_get_kind(event) == 5 &&
                g_strcmp0(nostr_event_get_pubkey(event), self->account) == 0;
  if (event) nostr_event_free(event);
  if (ok) {
    self->kp_cleanup_json = g_steal_pointer(&signed_json);
    self->kp_cleanup_urls = g_steal_pointer(&job->urls);
  }
  if (!ok || !key_package_cleanup_start_next(self)) {
    if (!ok)
      g_message("Groundhog could not sign its old-relay KeyPackage deletion: %s",
                error ? error->message : "the signer returned something else");
    key_package_migration_reset(self);
    schedule_retry(self);
  }
  key_package_job_free(job);
}

/* Both unchanged KeyPackages reached every new write relay. Only now ask
 * relays that left the set to remove the old addressable slots. */
static void
key_package_migration_published(GhMlsService *self)
{
  if (!self->kp_migrating || self->kp_launching || self->kp_cleanup ||
      key_package_any_busy(self))
    return;
  g_auto(GStrv) current = key_package_relays(self);
  if (!g_strv_equal((const gchar *const *)current,
                    (const gchar *const *)self->kp_target_relays)) {
    key_package_migration_reset(self);
    key_package_maybe_publish(self);
    return;
  }
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    if (key_package_produced(self, f) && !self->kp_migrated[f]) {
      key_package_migration_reset(self);
      schedule_retry(self);
      return;
    }
  g_autoptr(GPtrArray) old = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; self->kp_write_relays && self->kp_write_relays[i]; i++)
    if (!g_strv_contains((const gchar *const *)self->kp_target_relays,
                         self->kp_write_relays[i]))
      g_ptr_array_add(old, g_strdup(self->kp_write_relays[i]));
  for (guint i = 0; self->kp_candidate_relays && self->kp_candidate_relays[i]; i++)
    if (!g_strv_contains((const gchar *const *)self->kp_target_relays,
                         self->kp_candidate_relays[i]) &&
        !g_ptr_array_find_with_equal_func(old, self->kp_candidate_relays[i], g_str_equal, NULL))
      g_ptr_array_add(old, g_strdup(self->kp_candidate_relays[i]));
  if (old->len == 0) {
    gboolean saved = key_package_save_write_relays(self,
                                                    (const gchar *const *)self->kp_target_relays);
    key_package_migration_reset(self);
    if (!saved) schedule_retry(self);
    else key_package_maybe_publish(self);
    return;
  }
  g_ptr_array_add(old, NULL);
  g_autoptr(GError) error = NULL;
  int64_t created_at = 0;
  if (!gh_store_begin(self->store, &error)) goto failed;
  MarmotError err = marmot_key_package_reserve_created_at(self->marmot, self->account_key,
                                                           now_s(self), &created_at);
  if (err != MARMOT_OK || !gh_store_commit(self->store, &error)) {
    if (err != MARMOT_OK)
      marmot_fail(self, err, "Dating the old-relay KeyPackage deletion", &error);
    gh_store_rollback(self->store);
    goto failed;
  }
  NostrEvent *event = nostr_event_new();
  NostrTags *tags = nostr_tags_new(0);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!key_package_produced(self, f)) continue;
    char d[65];
    err = marmot_key_package_slot(self->marmot, self->account_key, key_package_profile(f), d);
    if (err != MARMOT_OK) {
      marmot_fail(self, err, "Reading the KeyPackage slot for relay migration", &error);
      nostr_tags_free(tags);
      nostr_event_free(event);
      goto failed;
    }
    g_autofree gchar *address = g_strdup_printf("30443:%s:%s", self->account, d);
    nostr_tags_append(tags, nostr_tag_new("a", address, NULL));
  }
  nostr_tags_append(tags, nostr_tag_new("k", "30443", NULL));
  nostr_event_set_kind(event, 5);
  nostr_event_set_created_at(event, created_at);
  nostr_event_set_content(event, "");
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_tags(event, tags);
  char *raw = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  if (!raw) goto failed;
  KeyPackageJob *job = g_new0(KeyPackageJob, 1);
  g_weak_ref_init(&job->service, self);
  job->run = self->run;
  job->urls = (GStrv)g_ptr_array_steal(old, NULL);
  gh_account_controller_sign_with_cancellable_async(self->accounts, raw, self->cancellable,
                                                    key_package_cleanup_signed, job);
  free(raw);
  return;
failed:
  g_message("Groundhog could not remove KeyPackages from old write relays: %s",
            error ? error->message : "the deletion could not be made");
  key_package_migration_reset(self);
  schedule_retry(self);
}

/* The withdrawal's first relay OK (review L1): the relays were asked to
 * delete the MDK 0.8 KeyPackage, so its keys go now -- never before, as for
 * a replacement: until then a Welcome to it still opens. Its cursor goes to
 * 0, so switching the format back on publishes a new one at once. */
static void
key_package_withdrawn(KeyPackageSlot *slot)
{
  GhMlsService *self = slot->service;
  g_autoptr(GError) error = NULL;
  size_t retired = 0;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, &error)) {
    g_message("Groundhog could not retire its older-format KeyPackage: %s", error->message);
    return;
  }
  MarmotError err = marmot_key_package_retire_profile(self->marmot, self->account_key,
                                                      MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8,
                                                      &retired);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "Retiring the older-format KeyPackage", &error);
    gh_store_rollback(self->store);
    g_message("Groundhog could not retire its older-format KeyPackage: %s", error->message);
    return;
  }
  if (!gh_store_set_cursor(self->store, KEY_PACKAGE_CURSOR,
                           key_package_cursor_key(GH_MLS_KEY_PACKAGE_FORMAT_LEGACY), 0, &error) ||
      !gh_store_commit(self->store, &error)) {
    gh_store_rollback(self->store);
    g_message("Groundhog could not retire its older-format KeyPackage: %s", error->message);
    return;
  }
  slot->withdrawing = FALSE;
  g_debug("Groundhog withdrew its older-format KeyPackage (%" G_GSIZE_FORMAT " key(s))",
          retired);
  g_clear_pointer(&slot->id, g_free);
  g_ptr_array_set_size(slot->event_ids, 0);
  slot->rotate = FALSE;
  slot->held = FALSE;
  gboolean other_held = FALSE;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    other_held |= self->kp[f].held;
  if (!other_held)
    key_package_hold_stop(self, TRUE);
  key_package_slot_set_state(slot, GH_MLS_KEY_PACKAGE_NONE);
  key_package_sweep_schedule(self);
}

/* Retry only unresolved destinations with the original signed request.
 * Re-dating it could delete a newer KeyPackage after re-enabling the slot. */
static void
key_package_withdraw_send(KeyPackageSlot *slot, gboolean retire_on_ack)
{
  GhMlsService *self = slot->service;
  g_autoptr(GError) error = NULL;
  GhRelayPublish *publish = gh_relay_publish_new(self->generation, slot->withdraw_json,
                                                 key_package_update, key_package_done,
                                                 slot, &error);
  guint added = 0;
  for (guint i = 0; publish && i < slot->withdraw_remaining->len; i++) {
    const gchar *url = g_ptr_array_index(slot->withdraw_remaining, i);
    if (!gh_relay_publish_add_url(publish, url, &error))
      break;
    gh_auth_policy_apply_publish(self->policy, publish, GH_AUTH_PURPOSE_OWN_LIST_PUBLISH,
                                 url, NULL);
    added++;
  }
  if (publish && self->publish_deadline)
    gh_relay_publish_set_deadline(publish, self->publish_deadline);
  slot->busy = TRUE;
  slot->withdrawing = retire_on_ack;
  slot->publish = slot->withdrawal = publish;
  if (publish && added && !error && gh_relay_publish_start(publish, &error))
    return;
  g_message("Groundhog could not withdraw its older-format KeyPackage: %s",
            error ? error->message : "no write relays to retry");
  slot->publish = slot->withdrawal = NULL;
  if (publish)
    gh_relay_publish_unref(publish);
  slot->busy = FALSE;
  slot->withdrawing = FALSE;
  schedule_retry(self);
}

/* The deletion request (NIP-09: `a` = the slot's address, `k` = 30443)
 * signed: checked, then published where the KeyPackages go. */
static void
key_package_withdraw_signed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  KeyPackageJob *job = data;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *signed_json = gh_account_controller_sign_finish(result, &error);
  g_autoptr(GhMlsService) self = g_weak_ref_get(&job->service);
  if (!self || self->run != job->run || !running(self)) {
    key_package_job_free(job);
    return;
  }
  KeyPackageSlot *slot = &self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY];
  NostrEvent *event = signed_json ? nostr_event_new() : NULL;
  gboolean ok = event && nostr_event_deserialize_compact(event, signed_json, NULL) == 1 &&
                nostr_event_validate(event, NULL) == NOSTR_EVENT_VALIDATION_OK &&
                nostr_event_get_kind(event) == 5 &&
                g_strcmp0(nostr_event_get_pubkey(event), self->account) == 0;
  if (event)
    nostr_event_free(event);
  if (ok) {
    slot->withdraw_json = g_steal_pointer(&signed_json);
    slot->withdraw_remaining = g_ptr_array_new_with_free_func(g_free);
    for (guint i = 0; job->urls[i]; i++)
      g_ptr_array_add(slot->withdraw_remaining, g_strdup(job->urls[i]));
    key_package_withdraw_send(slot, TRUE);
  } else {
    slot->busy = FALSE;
    slot->withdrawing = FALSE;
    g_message("Groundhog could not sign its older-format KeyPackage withdrawal: %s",
              error ? error->message : "the signer returned something else");
    schedule_retry(self);
  }
  key_package_job_free(job);
}

/* Asks the account's write relays to delete its MDK 0.8 KeyPackage (the
 * user switched that format off); its keys are retired on the first OK. */
#ifdef GH_MLS_TEST_HOOKS
static gboolean test_fail_key_package_slot;
static guint test_key_package_slot_failures;

void
gh_mls_service_test_fail_key_package_slot(gboolean fail)
{
  test_fail_key_package_slot = fail;
  test_key_package_slot_failures = 0;
}

guint
gh_mls_service_test_key_package_slot_failures(void)
{
  return test_key_package_slot_failures;
}
#endif

static void
key_package_withdraw(GhMlsService *self, const gchar *const *urls)
{
  KeyPackageSlot *slot = &self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY];
  char d[65];
  drop_stale_error(self);
  MarmotError err = marmot_key_package_slot(self->marmot, self->account_key,
                                            MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8, d);
#ifdef GH_MLS_TEST_HOOKS
  if (test_fail_key_package_slot && err == MARMOT_OK) {
    err = MARMOT_ERR_STORAGE;
    test_key_package_slot_failures++;
  }
#endif
  if (err == MARMOT_ERR_STORAGE_NOT_FOUND) {
    /* Definitely never published: nothing to ask the relays; retire. */
    key_package_withdrawn(slot);
    return;
  }
  if (err != MARMOT_OK) {
    /* Unknown (review L3): the keys stay until the request can be made. */
    g_autoptr(GError) error = NULL;
    marmot_fail(self, err, "Reading the older-format KeyPackage's slot", &error);
    g_message("Groundhog could not withdraw its older-format KeyPackage: %s", error->message);
    schedule_retry(self);
    return;
  }
  /* Dated after every KeyPackage libmarmot made (it may date them ahead of
   * the clock): a relay deletes an address's versions only up to the
   * request's created_at (review M4). Recorded, so a later KeyPackage of
   * the slot is newer than the request. */
  int64_t created_at = 0;
  g_autoptr(GError) error = NULL;
  if (!gh_store_begin(self->store, &error)) {
    g_message("Groundhog could not withdraw its older-format KeyPackage: %s", error->message);
    schedule_retry(self);
    return;
  }
  err = marmot_key_package_reserve_created_at(self->marmot, self->account_key, now_s(self),
                                              &created_at);
  if (err != MARMOT_OK || !gh_store_commit(self->store, &error)) {
    if (err != MARMOT_OK)
      marmot_fail(self, err, "Dating the older-format KeyPackage's withdrawal", &error);
    gh_store_rollback(self->store);
    g_message("Groundhog could not withdraw its older-format KeyPackage: %s", error->message);
    schedule_retry(self);
    return;
  }
  g_autofree gchar *address = g_strdup_printf("%d:%s:%s", MARMOT_KIND_KEY_PACKAGE, self->account,
                                              d);
  g_autofree gchar *kind = g_strdup_printf("%d", MARMOT_KIND_KEY_PACKAGE);
  NostrEvent *event = nostr_event_new();
  NostrTags *tags = nostr_tags_new(0);
  /* Every event of the slot known to be published, by id too: an `e`
   * deletion is not bounded by created_at. */
  for (guint i = 0; i < slot->event_ids->len; i++)
    nostr_tags_append(tags, nostr_tag_new("e", g_ptr_array_index(slot->event_ids, i), NULL));
  nostr_tags_append(tags, nostr_tag_new("a", address, NULL));
  nostr_tags_append(tags, nostr_tag_new("k", kind, NULL));
  nostr_event_set_kind(event, 5);
  nostr_event_set_created_at(event, created_at);
  nostr_event_set_content(event, "");
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_tags(event, tags);
  char *raw = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  if (!raw) {
    g_message("Groundhog could not withdraw its older-format KeyPackage");
    return;
  }
  slot->busy = TRUE;
  slot->withdrawing = TRUE;
  KeyPackageJob *job = g_new0(KeyPackageJob, 1);
  g_weak_ref_init(&job->service, self);
  job->run = self->run;
  job->format = GH_MLS_KEY_PACKAGE_FORMAT_LEGACY;
  job->urls = g_strdupv((gchar **)urls);
  gh_account_controller_sign_with_cancellable_async(self->accounts, raw, self->cancellable,
                                                    key_package_withdraw_signed, job);
  free(raw);
}

typedef struct {
  GWeakRef service;
  GCancellable *cancel;
  guint64 run;
  MarmotConfig config;
  guint formats;
  guint8 account[32];
  gboolean fail_listing;
  gboolean pending;
  gint64 last[GH_MLS_KEY_PACKAGE_N_FORMATS];
  int64_t expires[GH_MLS_KEY_PACKAGE_N_FORMATS], next_expiry;
} KeyPackageReadiness;

static void key_package_publish_ready(GhMlsService *self, const KeyPackageReadiness *ready);

static gboolean
write_key_package_readiness(GhStore *store, gpointer data, GError **error)
{
  KeyPackageReadiness *ready = data;
  if (g_cancellable_set_error_if_cancelled(ready->cancel, error))
    return FALSE;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &ready->config, &storage, error);
  if (!engine)
    return FALSE;
  size_t deleted = 0;
  MarmotError rc = marmot_key_package_sweep_expired(engine, ready->account, 0, &deleted);
  if (rc != MARMOT_OK) {
    GError *cause = gh_store_marmot_take_error(storage);
    if (cause)
      g_propagate_prefixed_error(error, cause, "Retiring expired KeyPackages: ");
    else
      g_set_error(error, GH_MLS_COMMIT_ERROR, rc, "Retiring expired KeyPackages: %s",
                  marmot_error_string(rc));
    marmot_free(engine);
    return FALSE;
  }
  gboolean ok = TRUE;
  for (guint f = 0; ok && f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (ready->formats & (1u << f))
      ok = gh_store_get_cursor(store, KEY_PACKAGE_CURSOR, key_package_cursor_key(f), &ready->last[f],
                                error);
    if (marmot_key_package_next_expiry_for_profile(engine, ready->account, key_package_profile(f),
                                                  &ready->expires[f]) != MARMOT_OK) {
      g_autoptr(GError) cause = gh_store_marmot_take_error(storage);
      ready->expires[f] = -1; /* unknown: retain the invitation hold */
    }
  }
  if (marmot_key_package_next_expiry(engine, ready->account, &ready->next_expiry) != MARMOT_OK)
    ready->next_expiry = 0;
  ready->pending = invitations_pending(engine, storage, ready->fail_listing) != INVITES_NONE;
  marmot_free(engine);
  return ok && !g_cancellable_set_error_if_cancelled(ready->cancel, error);
}

static void
key_package_readiness_done(gpointer data, const GError *error)
{
  KeyPackageReadiness *ready = data;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&ready->service);
  if (!self || !running(self) || self->run != ready->run)
    return;
  self->kp_reading = FALSE;
  if (error) {
    g_message("Groundhog could not prepare KeyPackage maintenance: %s", error->message);
    schedule_retry(self);
    return;
  }
  if (self->key_package_recheck || ready->formats != welcome_produced_formats(self)) {
    key_package_maybe_publish(self);
    return;
  }
  key_package_schedule_expiry(self, ready->next_expiry);
  key_package_publish_ready(self, ready);
}

static void
key_package_readiness_free(gpointer data)
{
  KeyPackageReadiness *ready = data;
  g_weak_ref_clear(&ready->service);
  g_clear_object(&ready->cancel);
  g_free(ready);
}

/* Publishes a format's new KeyPackage when none was published within the
 * lifetime, or the last one was spent. One round at a time: while either
 * format is being made or published, the next check waits for it. The
 * adopted one is made first and the MDK 0.8 one right after, which is then
 * the newer (libmarmot's created_at strictly increases per account): an
 * adopted replacement brings an MDK 0.8 one along, so a legacy reader that
 * takes the account's newest kind 30443 whatever its slot (the MDK 0.8
 * harness driver does) still finds one it can parse, while adopted readers
 * look per slot (MDK 0.11 marmot-app, libmarmot). */
static void
key_package_maybe_publish(GhMlsService *self)
{
  if (!running(self) || !identity_ready(self))
    return;
  if (self->kp_reconcile_timer)
    return;
  if (self->kp_migrating) {
    self->key_package_recheck = TRUE;
    return;
  }
  if (key_package_any_busy(self)) {
    self->key_package_recheck = TRUE;
    return;
  }
  self->key_package_recheck = FALSE;
  if (gh_store_has_worker(self->store)) {
    if (self->kp_reading) {
      self->key_package_recheck = TRUE;
      return;
    }
    KeyPackageReadiness *ready = g_new0(KeyPackageReadiness, 1);
    g_weak_ref_init(&ready->service, self);
    ready->cancel = self->cancellable ? g_object_ref(self->cancellable) : NULL;
    ready->run = self->run;
    ready->config = marmot_config_default();
    ready->config.allow_unproven_members = self->allow_unproven;
    ready->config.keep_first_add_permissive = upgrade_permissive();
    ready->formats = welcome_produced_formats(self);
    memcpy(ready->account, self->account_key, sizeof ready->account);
#ifdef GH_MLS_TEST_HOOKS
    ready->fail_listing = test_fail_invitation_listing;
#endif
    self->kp_reading = TRUE;
    gh_store_submit_metadata(self->store, write_key_package_readiness, key_package_readiness_done,
                             ready, key_package_readiness_free);
    return;
  }
  key_package_publish_ready(self, NULL);
}

static void
key_package_publish_ready(GhMlsService *self, const KeyPackageReadiness *ready)
{
  if (!running(self) || self->kp_migrating || key_package_any_busy(self)) {
    self->key_package_recheck = TRUE;
    return;
  }
  key_package_deferred_load(self);
  key_package_repair_load(self);
  if (!key_package_deferred_persist(self))
    return;
  if (!ready)
    key_package_sweep(self);
  g_auto(GStrv) urls = key_package_relays(self);
  if (!urls[0] && (!self->account_relays ||
                   !gh_account_relays_has_relay_list(self->account_relays))) {
    key_package_set_state(self, GH_MLS_KEY_PACKAGE_NO_RELAYS);
    return;
  }
  if (!key_package_load_write_relays(self) || !key_package_load_candidates(self)) {
    schedule_retry(self);
    return;
  }
  gboolean due[GH_MLS_KEY_PACKAGE_N_FORMATS] = { FALSE };
  gboolean any_due = FALSE;
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!key_package_produced(self, f)) {
      g_clear_pointer(&self->kp[f].pending_json, g_free);
      continue;
    }
    gint64 last = ready ? ready->last[f] : 0;
    g_autoptr(GError) error = NULL;
    if (!ready && !gh_store_get_cursor(self->store, KEY_PACKAGE_CURSOR, key_package_cursor_key(f), &last,
                             &error)) {
      g_message("Groundhog could not read the KeyPackage state: %s", error->message);
      return;
    }
    due[f] = self->kp[f].pending_json || self->kp[f].rotate ||
             last <= 0 || now_s(self) - last >= self->key_package_lifetime;
    any_due |= due[f];
  }
  /* The MDK 0.8 format switched off (L1) while its keys are still kept: its
   * KeyPackage is withdrawn (a deletion request), then they are retired. */
  gboolean withdraw = FALSE;
  KeyPackageSlot *legacy_slot = &self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY];
  if (key_package_produced(self, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY)) {
    g_clear_pointer(&legacy_slot->withdraw_json, g_free);
    g_clear_pointer(&legacy_slot->withdraw_remaining, g_ptr_array_unref);
  } else {
    int64_t legacy_expires = ready ? ready->expires[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY] : 0;
    if (!ready) {
      drop_stale_error(self);
      if (marmot_key_package_next_expiry_for_profile(self->marmot, self->account_key,
                                                     MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8,
                                                     &legacy_expires) != MARMOT_OK)
        drop_stale_error(self);
    }
    withdraw = legacy_expires > 0;
    any_due |= withdraw;
  }
  gboolean changed = self->kp_write_relays &&
    !g_strv_equal((const gchar *const *)self->kp_write_relays,
                  (const gchar *const *)urls);
  gboolean stale_candidates = FALSE;
  for (guint i = 0; self->kp_candidate_relays[i]; i++)
    stale_candidates |= !g_strv_contains((const gchar *const *)urls,
                                          self->kp_candidate_relays[i]);
  gboolean publish_target = urls[0] && (changed || !self->kp_write_relays);
  if ((!any_due || !urls[0]) && (changed || stale_candidates || publish_target)) {
    if (publish_target && !key_package_add_candidates(self, (const gchar *const *)urls)) {
      schedule_retry(self);
      return;
    }
    self->kp_migrating = TRUE;
    self->kp_launching = TRUE;
    self->kp_target_relays = g_strdupv(urls);
    memset(self->kp_migrated, 0, sizeof self->kp_migrated);
    for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
      if (!key_package_produced(self, f)) continue;
      if (publish_target)
        key_package_republish(self, f, (const gchar *const *)urls);
      else
        self->kp_migrated[f] = TRUE; /* baseline already ACKed, or no target */
    }
    self->kp_launching = FALSE;
    key_package_migration_published(self);
    return;
  }
  if (!urls[0]) {
    key_package_set_state(self, GH_MLS_KEY_PACKAGE_NO_RELAYS);
    return;
  }
  gboolean fail_listing = FALSE;
#ifdef GH_MLS_TEST_HOOKS
  fail_listing = test_fail_invitation_listing;
#endif
  gboolean pending = ready ? ready->pending :
    invitations_pending(self->marmot, self->storage, fail_listing) != INVITES_NONE;
  gboolean deferred_held = FALSE;
  gint64 deferred_deadline = G_MAXINT64;
  if (self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].deferred_retire) {
    HoldVerdict verdict = key_package_hold_verdict(self, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY,
                                                   pending, ready ? &ready->expires[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY] : NULL,
                                                   &deferred_deadline);
    if (verdict == HOLD_YES)
      deferred_held = TRUE;
    else
      key_package_deferred_retire(self);
  }
  if (!any_due) {
    for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
      self->kp[f].held = FALSE;
    key_package_hold_apply(self, FALSE, deferred_deadline);
    key_package_set_state(self, GH_MLS_KEY_PACKAGE_PUBLISHED);
    if (legacy_slot->withdraw_json && !self->retry)
      key_package_withdraw_send(legacy_slot, FALSE);
    return;
  }
  /* Due. Pending invitations hold a replacement back (review H1); the
   * current KeyPackage stays published meanwhile. */
  gboolean go[GH_MLS_KEY_PACKAGE_N_FORMATS] = { FALSE };
  gboolean ended = FALSE;
  gint64 wake = G_MAXINT64;
  static const GhMlsKeyPackageFormat order[] = { GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED,
                                                 GH_MLS_KEY_PACKAGE_FORMAT_LEGACY };
  for (guint i = 0; i < G_N_ELEMENTS(order); i++) {
    GhMlsKeyPackageFormat f = order[i];
    KeyPackageSlot *slot = &self->kp[f];
    gboolean legacy = f == GH_MLS_KEY_PACKAGE_FORMAT_LEGACY;
    gboolean want = due[f] || (legacy && withdraw);
    slot->held = FALSE;
    if (!want || (!key_package_produced(self, f) && !(legacy && withdraw)))
      continue;
    gint64 deadline = 0;
    switch (key_package_hold_verdict(self, f, pending, ready ? &ready->expires[f] : NULL, &deadline)) {
    case HOLD_YES:
      slot->held = TRUE;
      wake = MIN(wake, deadline);
      break;
    case HOLD_ENDED:
      ended = TRUE;
      go[f] = TRUE;
      break;
    case HOLD_NO:
      go[f] = TRUE;
      break;
    }
    /* An adopted replacement brings an MDK 0.8 one along (it stays the
     * newest kind 30443), and stays owed until it goes out (review M1): held
     * or failed, it is still due at the hold's end, the retry or a restart. */
    if (f == GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED && go[f] &&
        key_package_produced(self, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY) &&
        !due[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY]) {
      due[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY] = TRUE;
      self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].rotate = TRUE;
      g_autoptr(GError) error = NULL;
      if (!gh_store_set_cursor(self->store, KEY_PACKAGE_CURSOR,
                               key_package_cursor_key(GH_MLS_KEY_PACKAGE_FORMAT_LEGACY), 0, &error))
        g_message("Groundhog could not record a due KeyPackage: %s", error->message);
    }
  }
  if (self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].repair &&
      due[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY] &&
      !go[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY]) {
    self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].held = FALSE;
    self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].keep_old_keys = pending;
    go[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY] = TRUE;
  }
  if (deferred_held)
    wake = MIN(wake, deferred_deadline);
  /* nostrc-cyxb: MDK 0.8 and 0.9 are slot-blind — they take the newest
   * kind 30443 event regardless of d-tag. If only the adopted one goes out
   * (the legacy slot is held for a pending invitation), the adopted event
   * becomes the newest and slot-blind readers fail on parse_key_package.
   * Override the hold: publish a fresh legacy KeyPackage alongside the
   * adopted one.  The held one's private keys remain in libmarmot's store
   * (marmot_key_package_retire_profile is never called here) so the
   * pending invitation still opens when its Welcome arrives. */
  if (go[GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED] &&
      key_package_produced(self, GH_MLS_KEY_PACKAGE_FORMAT_LEGACY) &&
      !go[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY]) {
    /* Keep the old private key and original deadline, but the replacement
     * itself is not held back. */
    self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].held = FALSE;
    self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].keep_old_keys = TRUE;
    go[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY] = TRUE;
  }
  if (go[GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED] && go[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY] &&
      !withdraw && !key_package_can_retry(&self->kp[GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED],
                                           (const gchar *const *)urls))
    g_clear_pointer(&self->kp[GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].pending_json, g_free);
  key_package_hold_apply(self, ended, wake);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++)
    if (key_package_produced(self, f) && !go[f])
      key_package_slot_set_state(&self->kp[f], GH_MLS_KEY_PACKAGE_PUBLISHED);
  for (guint i = 0; i < G_N_ELEMENTS(order); i++) {
    if (i == 0 && !key_package_add_candidates(self, (const gchar *const *)urls)) {
      schedule_retry(self);
      return;
    }
    if (!go[order[i]])
      continue;
    if (order[i] == GH_MLS_KEY_PACKAGE_FORMAT_LEGACY && withdraw) {
      if (legacy_slot->withdraw_json) {
        if (!self->retry)
          key_package_withdraw_send(legacy_slot, TRUE);
      } else {
        key_package_withdraw(self, (const gchar *const *)urls);
      }
    } else
      key_package_publish(self, order[i], (const gchar *const *)urls);
  }
  key_package_sweep_schedule(self);
}

/* MIP-00: a Welcome consumed a published KeyPackage of `format` (or the
 * user asked, for every format: -1): publish a new one, now or at the next
 * start. Only a successful join rotates (foundation/key-packages.md
 * "Failure behavior"). */
static void
key_package_rotate(GhMlsService *self, gint format)
{
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    if (!key_package_produced(self, f) || (format >= 0 && (guint)format != f))
      continue;
    self->kp[f].rotate = TRUE;
    g_autoptr(GError) error = NULL;
    if (!gh_store_set_cursor(self->store, KEY_PACKAGE_CURSOR, key_package_cursor_key(f), 0,
                             &error))
      g_message("Groundhog could not record a spent KeyPackage: %s", error->message);
  }
  key_package_maybe_publish(self);
}

GhMlsKeyPackageState
gh_mls_service_get_key_package_state(GhMlsService *self)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), GH_MLS_KEY_PACKAGE_NONE);
  return self->key_package;
}

const gchar *
gh_mls_service_get_key_package_id(GhMlsService *self)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  return self->kp[key_package_produced(self, GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED)
                    ? GH_MLS_KEY_PACKAGE_FORMAT_ADOPTED
                    : GH_MLS_KEY_PACKAGE_FORMAT_LEGACY].id;
}

const gchar *
gh_mls_service_get_key_package_id_for_format(GhMlsService *self, GhMlsKeyPackageFormat format)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  g_return_val_if_fail(format < GH_MLS_KEY_PACKAGE_N_FORMATS, NULL);
  return self->kp[format].id;
}

gboolean
gh_mls_service_get_key_package_held(GhMlsService *self)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  return self->key_package_held;
}

gboolean
gh_mls_service_rotate_key_package(GhMlsService *self, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!check_running(self, error))
    return FALSE;
  key_package_rotate(self, -1);
  return TRUE;
}

/* ---- Old invitation keys (nostrc-ab9kn) ------------------------------------------------ */

void
gh_mls_own_key_package_free(GhMlsOwnKeyPackage *key_package)
{
  if (!key_package)
    return;
  g_free(key_package->event_id);
  g_free(key_package->slot);
  g_free(key_package);
}

static gint
own_key_package_order(gconstpointer a, gconstpointer b)
{
  const GhMlsOwnKeyPackage *x = *(GhMlsOwnKeyPackage *const *)a;
  const GhMlsOwnKeyPackage *y = *(GhMlsOwnKeyPackage *const *)b;
  if (x->current != y->current)
    return x->current ? -1 : 1;
  if (x->created_at != y->created_at)
    return x->created_at > y->created_at ? -1 : 1;
  return g_strcmp0(x->event_id, y->event_id);
}

/* The publication slots (`d`) libmarmot keeps for this store's KeyPackages:
 * at most one per profile, NULL-terminated. */
static GStrv
own_key_package_slots(GhMlsService *self)
{
  GPtrArray *slots = g_ptr_array_new();
  const MarmotKeyPackageProfile profiles[] = {
#if GH_MLS_ADOPTED_KEY_PACKAGES
    MARMOT_KEY_PACKAGE_PROFILE_ADOPTED,
#endif
    MARMOT_KEY_PACKAGE_PROFILE_MDK_0_8,
  };
  for (guint i = 0; i < G_N_ELEMENTS(profiles); i++) {
    char d[65];
    drop_stale_error(self);
    if (marmot_key_package_slot(self->marmot, self->account_key, profiles[i], d) == MARMOT_OK)
      g_ptr_array_add(slots, g_strdup(d));
  }
  drop_stale_error(self);
  g_ptr_array_add(slots, NULL);
  return (GStrv)g_ptr_array_free(slots, FALSE);
}

static void
own_key_packages_listed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  GTask *task = data;
  GhMlsService *self = g_task_get_source_object(task);
  GError *error = NULL;
  g_autoptr(GPtrArray) found = gh_mls_key_package_evidence_lookup_finish(result, &error);
  if (!found) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  if (!running(self) || !self->account) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_INACTIVE,
                            "Encrypted groups work only for the active account, online");
    g_object_unref(task);
    return;
  }
  g_auto(GStrv) slots = own_key_package_slots(self);
  GPtrArray *listed = g_ptr_array_new_with_free_func((GDestroyNotify)gh_mls_own_key_package_free);
  for (guint i = 0; i < found->len; i++) {
    NostrEvent *event = nostr_event_new();
    if (nostr_event_deserialize_compact(event, g_ptr_array_index(found, i), NULL) != 1 ||
        g_strcmp0(nostr_event_get_pubkey(event), self->account) != 0) {
      nostr_event_free(event);
      continue;
    }
    char *id = nostr_event_get_id(event);   /* malloc'd */
    GhMlsOwnKeyPackage *kp = g_new0(GhMlsOwnKeyPackage, 1);
    kp->event_id = g_strdup(id);
    free(id);
    kp->kind = nostr_event_get_kind(event);
    kp->created_at = nostr_event_get_created_at(event);
    NostrTags *tags = nostr_event_get_tags(event);
    for (size_t t = 0; kp->kind == MARMOT_KIND_KEY_PACKAGE && tags && t < nostr_tags_size(tags);
         t++) {
      NostrTag *tag = nostr_tags_get(tags, t);
      if (tag && nostr_tag_size(tag) >= 2 && g_strcmp0(nostr_tag_get(tag, 0), "d") == 0) {
        kp->slot = g_strdup(nostr_tag_get(tag, 1));
        break;
      }
    }
    nostr_event_free(event);
    if (!kp->event_id) {
      gh_mls_own_key_package_free(kp);
      continue;
    }
    g_ptr_array_add(listed, kp);
  }
  /* This device's: the newest of each of its slots (NIP-01: then the lower
   * id), as a relay keeps it. */
  for (guint s = 0; slots[s]; s++) {
    GhMlsOwnKeyPackage *newest = NULL;
    for (guint i = 0; i < listed->len; i++) {
      GhMlsOwnKeyPackage *kp = g_ptr_array_index(listed, i);
      if (kp->kind != MARMOT_KIND_KEY_PACKAGE || g_strcmp0(kp->slot, slots[s]) != 0)
        continue;
      if (!newest || kp->created_at > newest->created_at ||
          (kp->created_at == newest->created_at && g_strcmp0(kp->event_id, newest->event_id) < 0))
        newest = kp;
    }
    if (newest)
      newest->current = TRUE;
  }
  g_ptr_array_sort(listed, own_key_package_order);
  g_task_return_pointer(task, listed, (GDestroyNotify)g_ptr_array_unref);
  g_object_unref(task);
}

void
gh_mls_service_list_own_key_packages_async(GhMlsService *self, GCancellable *cancellable,
                                           GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  GTask *task = g_task_new(self, cancellable, callback, user_data);
  g_task_set_source_tag(task, gh_mls_service_list_own_key_packages_async);
  GError *error = NULL;
  if (!check_running(self, &error) || !self->account) {
    if (!error)
      g_set_error_literal(&error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_INACTIVE,
                          "Encrypted groups work only for the active account, online");
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  g_auto(GStrv) relays = key_package_relays(self);
  if (!relays[0]) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                            "The account has no write relay to look its KeyPackages up on");
    g_object_unref(task);
    return;
  }
  /* Where the KeyPackages go is where they are looked up (phase 1); phase 2
   * adds any other write relay of the newest 10002 found there. */
  gh_mls_key_package_evidence_lookup_async(self->accounts, (const gchar *const *)relays, NULL,
                                           self->account, 0, cancellable,
                                           own_key_packages_listed, task);
}

GPtrArray *
gh_mls_service_list_own_key_packages_finish(GhMlsService *self, GAsyncResult *result,
                                            GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct {
  GStrv urls;
  guint named;
} RemoveKeys;

static void
remove_keys_free(gpointer data)
{
  RemoveKeys *op = data;
  g_strfreev(op->urls);
  g_free(op);
}

static void
remove_keys_update(GhRelayPublish *publish, const GhRelayPublishResult *result, gpointer data)
{
  (void)publish;
  (void)result;
  (void)data;
}

static void
remove_keys_done(GhRelayPublish *publish, const GhRelayPublishSummary *summary, gpointer data)
{
  GTask *task = data;
  RemoveKeys *op = g_task_get_task_data(task);
  g_idle_add(key_package_publish_free_idle, publish);
  if (summary->any_accepted)
    g_task_return_int(task, op->named);
  else
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_REFUSED,
                            "No relay accepted the deletion request");
  g_object_unref(task);
}

static void
remove_keys_signed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  GTask *task = data;
  GhMlsService *self = g_task_get_source_object(task);
  RemoveKeys *op = g_task_get_task_data(task);
  GError *error = NULL;
  g_autofree gchar *signed_json = gh_account_controller_sign_finish(result, &error);
  if (!signed_json) {
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  NostrEvent *event = nostr_event_new();
  gboolean ok = nostr_event_deserialize_compact(event, signed_json, NULL) == 1 &&
                nostr_event_validate(event, NULL) == NOSTR_EVENT_VALIDATION_OK &&
                nostr_event_get_kind(event) == 5 &&
                g_strcmp0(nostr_event_get_pubkey(event), self->account) == 0;
  nostr_event_free(event);
  if (!ok || !running(self)) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR,
                            ok ? GH_MLS_SERVICE_ERROR_INACTIVE : GH_MLS_SERVICE_ERROR_REFUSED,
                            ok ? "Encrypted groups work only for the active account, online"
                               : "The signer returned something other than the request");
    g_object_unref(task);
    return;
  }
  GhRelayPublish *publish = gh_relay_publish_new(self->generation, signed_json,
                                                 remove_keys_update, remove_keys_done, task,
                                                 &error);
  guint added = 0;
  for (guint i = 0; publish && op->urls[i]; i++) {
    if (!gh_relay_publish_add_url(publish, op->urls[i], NULL))
      continue;
    gh_auth_policy_apply_publish(self->policy, publish, GH_AUTH_PURPOSE_OWN_LIST_PUBLISH,
                                 op->urls[i], NULL);
    added++;
  }
  if (publish && self->publish_deadline)
    gh_relay_publish_set_deadline(publish, self->publish_deadline);
  if (!publish || !added || !gh_relay_publish_start(publish, &error)) {
    if (publish)
      gh_relay_publish_unref(publish);
    if (!error)
      g_set_error_literal(&error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                          "No write relay to send the deletion request to");
    g_task_return_error(task, error);
    g_object_unref(task);
  }
}

void
gh_mls_service_remove_other_key_packages_async(GhMlsService *self, GPtrArray *listed,
                                               GCancellable *cancellable,
                                               GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  g_return_if_fail(listed != NULL);
  GTask *task = g_task_new(self, cancellable, callback, user_data);
  g_task_set_source_tag(task, gh_mls_service_remove_other_key_packages_async);
  GError *error = NULL;
  if (!check_running(self, &error) || !self->account) {
    if (!error)
      g_set_error_literal(&error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_INACTIVE,
                          "Encrypted groups work only for the active account, online");
    g_task_return_error(task, error);
    g_object_unref(task);
    return;
  }
  if (self->key_package != GH_MLS_KEY_PACKAGE_PUBLISHED) {
    g_task_return_new_error(task, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_KEY_PACKAGE,
                            "This device's own KeyPackage is not published yet");
    g_object_unref(task);
    return;
  }
  g_auto(GStrv) slots = own_key_package_slots(self);
  NostrTags *tags = nostr_tags_new(0);
  g_autoptr(GHashTable) addresses = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  gboolean kind_new = FALSE, kind_old = FALSE;
  guint named = 0;
  for (guint i = 0; i < listed->len; i++) {
    GhMlsOwnKeyPackage *kp = g_ptr_array_index(listed, i);
    if (kp->current || !kp->event_id ||
        (kp->kind != MARMOT_KIND_KEY_PACKAGE && kp->kind != GH_MLS_KIND_LEGACY_KEY_PACKAGE))
      continue;
    nostr_tags_append(tags, nostr_tag_new("e", kp->event_id, NULL));
    named++;
    if (kp->kind == MARMOT_KIND_KEY_PACKAGE) {
      kind_new = TRUE;
      /* Another store's or app's slot, by address too (its later versions
       * up to now); never this device's: its current one lives there. */
      if (kp->slot && !g_strv_contains((const gchar *const *)slots, kp->slot)) {
        gchar *address = g_strdup_printf("%d:%s:%s", MARMOT_KIND_KEY_PACKAGE, self->account,
                                         kp->slot);
        if (g_hash_table_add(addresses, address))
          nostr_tags_append(tags, nostr_tag_new("a", address, NULL));
      }
    } else {
      kind_old = TRUE;
    }
  }
  if (named == 0) {
    nostr_tags_free(tags);
    g_task_return_int(task, 0);
    g_object_unref(task);
    return;
  }
  g_autofree gchar *k_new = g_strdup_printf("%d", MARMOT_KIND_KEY_PACKAGE);
  g_autofree gchar *k_old = g_strdup_printf("%d", GH_MLS_KIND_LEGACY_KEY_PACKAGE);
  if (kind_new)
    nostr_tags_append(tags, nostr_tag_new("k", k_new, NULL));
  if (kind_old)
    nostr_tags_append(tags, nostr_tag_new("k", k_old, NULL));
  RemoveKeys *op = g_new0(RemoveKeys, 1);
  op->urls = key_package_relays(self);
  op->named = named;
  g_task_set_task_data(task, op, remove_keys_free);
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 5);
  nostr_event_set_created_at(event, now_s(self));
  nostr_event_set_content(event, "");
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_tags(event, tags);
  char *raw = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  gh_account_controller_sign_with_cancellable_async(self->accounts, raw, cancellable,
                                                    remove_keys_signed, task);
  free(raw);
}

gboolean
gh_mls_service_remove_other_key_packages_finish(GhMlsService *self, GAsyncResult *result,
                                                guint *removed, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
  GError *local = NULL;
  gssize n = g_task_propagate_int(G_TASK(result), &local);
  if (local) {
    g_propagate_error(error, local);
    return FALSE;
  }
  if (removed)
    *removed = (guint)n;
  return TRUE;
}

/* ---- Resume --------------------------------------------------------------------------- */

/* The group a stored kind 445 routes to (its h tag), or NULL. */
static GhMlsGroup *
group_of_envelope(GhMlsService *self, const gchar *event_json)
{
  NostrEvent *event = event_json ? nostr_event_new() : NULL;
  const gchar *h = NULL;
  g_autofree gchar *routing = NULL;
  if (event && nostr_event_deserialize_compact(event, event_json, NULL) == 1) {
    NostrTags *tags = nostr_event_get_tags(event);
    for (size_t i = 0; tags && i < nostr_tags_size(tags) && !h; i++) {
      NostrTag *tag = nostr_tags_get(tags, i);
      if (tag && nostr_tag_size(tag) >= 2 && g_strcmp0(nostr_tag_get(tag, 0), "h") == 0)
        h = nostr_tag_get(tag, 1);
    }
    routing = g_strdup(h);
  }
  if (event)
    nostr_event_free(event);
  for (guint i = 0; routing && i < self->groups->len; i++) {
    GhMlsGroup *group = g_ptr_array_index(self->groups, i);
    if (g_str_equal(group->nostr_hex, routing))
      return group;
  }
  return NULL;
}

/* Publish only after the current-account resume transaction commits. */
static void
project_resumed_commits(GhMlsService *self, GPtrArray *commits)
{
  while (commits && commits->len) {
    GhMlsCommitPublish *publish = g_ptr_array_steal_index(commits, 0);
    MarmotGroupId gid = { 0 };
    GhMlsGroup *group = gid_from_hex(publish->group_id_hex, &gid) ? ensure_group(self, &gid)
                                                                  : NULL;
    marmot_group_id_free(&gid);
    if (group)
      round_start(group, publish);
    else
      gh_mls_commit_publish_free(publish);
  }
}

static void
resume_other_work(GhMlsService *self)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GArray) ids = gh_store_outbox_list_unfinished(self->store, GH_STORE_BACKEND_MLS,
                                                          &error);
  for (guint i = 0; ids && i < ids->len; i++) {
    g_autoptr(GhStoreOutboxEntry) entry =
      gh_store_outbox_load(self->store, g_array_index(ids, gint64, i), NULL);
    gint kind = 0;
    g_autofree gchar *id = entry ? unsigned_id_of(entry->rumor_json, &kind) : NULL;
    gboolean request = kind == 5 || kind == 7;
    if (!id || entry->events->len != 1)
      continue;
    GhStoreOutboxEvent *event = g_ptr_array_index(entry->events, 0);
    /* Resume every sealed application message, including polls and votes
     * (nostrc-jitfg). Commits and Welcome wraps have their own pumps. */
    if (event->role == GH_STORE_OUTBOX_ROLE_MLS_MESSAGE)
      send_resume(self, entry, group_of_envelope(self, event->event_json), request);
  }
  for (guint i = 0; i < self->groups->len; i++) {
    GhMlsGroup *group = g_ptr_array_index(self->groups, i);
    group_refresh(group);
    welcomes_pump(group);
    leave_continue(group);
    departures_schedule(group);
    upgrade_schedule(group);
  }
  key_package_sweep(self);
  key_package_maybe_publish(self);
}

typedef struct {
  GWeakRef service;
  GCancellable *cancel;
  guint64 generation, run;
  MarmotConfig config;
  GPtrArray *commits;
} CommitResume;

static gboolean
write_commit_resume(GhStore *store, gpointer data, GError **error)
{
  CommitResume *resume = data;
  if (g_cancellable_set_error_if_cancelled(resume->cancel, error))
    return FALSE;
  MarmotStorage *storage = NULL;
  Marmot *engine = worker_marmot_new(store, &resume->config, &storage, error);
  if (!engine)
    return FALSE;
  resume->commits = gh_mls_commit_resume(store, engine, storage, gh_store_get_account_pubkey(store),
                                         error);
  marmot_free(engine);
  return resume->commits && !g_cancellable_set_error_if_cancelled(resume->cancel, error);
}

static void
commit_resume_free(gpointer data)
{
  CommitResume *resume = data;
  g_weak_ref_clear(&resume->service);
  g_clear_object(&resume->cancel);
  g_clear_pointer(&resume->commits, g_ptr_array_unref);
  g_free(resume);
}

static void
commit_resume_done(gpointer data, const GError *error)
{
  CommitResume *resume = data;
  g_autoptr(GhMlsService) self = g_weak_ref_get(&resume->service);
  if (!self)
    return;
  if (self->resume_run == resume->run)
    self->resume_run = 0;
  if (!running(self) || self->generation != resume->generation || self->run != resume->run)
    return;
  if (error)
    g_message("Groundhog could not resume its group changes: %s", error->message);
  else
    project_resumed_commits(self, resume->commits);
  if (running(self) && self->generation == resume->generation && self->run == resume->run)
    resume_other_work(self);
}

/* After a start, reconnect or retry, republish stored bytes. */
static void
resume_all(GhMlsService *self)
{
  if (!running(self))
    return;
  if (gh_store_has_worker(self->store)) {
    if (self->resume_run == self->run)
      return;
    CommitResume *resume = g_new0(CommitResume, 1);
    g_weak_ref_init(&resume->service, self);
    resume->cancel = self->cancellable ? g_object_ref(self->cancellable) : NULL;
    resume->generation = self->generation;
    self->resume_run = resume->run = self->run;
    resume->config = marmot_config_default();
    resume->config.allow_unproven_members = self->allow_unproven;
    resume->config.keep_first_add_permissive = upgrade_permissive();
    gh_store_submit_metadata(self->store, write_commit_resume, commit_resume_done, resume,
                             commit_resume_free);
    return;
  }
  g_autoptr(GError) error = NULL;
  drop_stale_error(self);
  g_autoptr(GPtrArray) commits = gh_mls_commit_resume(self->store, self->marmot, self->storage,
                                                      self->account, &error);
  if (!commits)
    g_message("Groundhog could not resume its group changes: %s", error->message);
  else
    project_resumed_commits(self, commits);
  resume_other_work(self);
}

/* ---- Generation ----------------------------------------------------------------------- */

static void
stop_activity(GhMlsService *self, gboolean account_changed)
{
  self->run++;
  self->kp_reading = FALSE;
  if (self->kp_reconcile_timer) {
    g_source_remove(self->kp_reconcile_timer);
    self->kp_reconcile_timer = 0;
  }
  self->kp_reconcile_started_us = 0;
  g_clear_pointer(&self->kp_observed_write_relays, g_strfreev);
  self->kp_observed_relay_list = FALSE;
  if (self->cancellable) {
    g_cancellable_cancel(self->cancellable);
    g_clear_object(&self->cancellable);
  }
  if (self->retry) {
    gh_clock_source_remove(self->clock, self->retry);
    self->retry = 0;
  }
  self->retry_s = 0;
  if (self->kp_cleanup) {
    gh_relay_publish_cancel(self->kp_cleanup);
    g_clear_pointer(&self->kp_cleanup, gh_relay_publish_unref);
  }
  key_package_migration_reset(self);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    KeyPackageSlot *slot = &self->kp[f];
    if (slot->publish) {
      gh_relay_publish_cancel(slot->publish);
      g_clear_pointer(&slot->publish, gh_relay_publish_unref);
    }
    slot->busy = FALSE;
    slot->in_flight = FALSE;
    slot->held = FALSE;
    slot->withdrawing = FALSE;
    slot->migrating = FALSE;
    slot->all_acked = FALSE;
    g_clear_pointer(&slot->pending_json, g_free);
    g_clear_pointer(&slot->published_urls, g_strfreev);
    slot->withdrawal = NULL;
    g_clear_pointer(&slot->withdraw_json, g_free);
    g_clear_pointer(&slot->withdraw_remaining, g_ptr_array_unref);
  }
  key_package_hold_stop(self, FALSE);
  if (self->key_package_sweep_timer) {
    gh_clock_source_remove(self->clock, self->key_package_sweep_timer);
    self->key_package_sweep_timer = 0;
  }
  g_hash_table_remove_all(self->deliveries);
  /* Verifies in flight were cancelled: nothing is "checking" any more. */
  {
    GHashTableIter iter;
    gpointer account;
    g_hash_table_iter_init(&iter, self->verifying);
    while (g_hash_table_iter_next(&iter, &account, NULL))
      verify_mark(self, account, GH_MLS_MEMBER_CHECKING, GH_MLS_MEMBER_UNVERIFIED);
    g_hash_table_remove_all(self->verifying);
  }
  g_autoptr(GError) cancelled = g_error_new_literal(G_IO_ERROR,
    account_changed ? G_IO_ERROR_CANCELLED : G_IO_ERROR_NOT_CONNECTED,
    account_changed ? "The account changed; the change stays pending and is sent again later"
                    : "The network is offline; the change stays pending and is sent again later");
  for (guint i = 0; i < self->groups->len; i++) {
    GhMlsGroup *group = g_ptr_array_index(self->groups, i);
    group_unsubscribe(group);
    if (group->round) {
      Round *round = g_steal_pointer(&group->round);
      round_free(round);
    }
    leave_cancel(group);
    departures_cancel(group);
    upgrade_cancel(group);
    /* Held events stay (review M1): a network flap must not lose them. */
    complete_waiters(group, cancelled);
    queued_cancel(group, cancelled);
  }
}

static void
update_activity(GhMlsService *self)
{
  guint64 generation = 0;
  if (!self->disposed && self->accounts &&
      gh_account_controller_get_state(self->accounts) == GH_ACCOUNT_STATE_ACTIVE) {
    const gchar *npub = gh_account_controller_get_active_npub(self->accounts);
    g_autofree gchar *active = npub ? gh_identity_pubkey_hex(npub) : NULL;
    if (g_strcmp0(active, self->account) == 0)
      generation = gh_account_controller_get_generation(self->accounts);
  }
  gboolean online = self->network && g_network_monitor_get_network_available(self->network);
  if (generation == self->generation && online == self->online)
    return;
  /* Nothing of the old generation (or connection) may complete in the new. */
  gboolean account_changed = generation != self->generation;
  stop_activity(self, account_changed);
  if (account_changed)
    identity_new_generation(self, generation);
  self->generation = generation;
  self->online = online;
  self->kp_observed_write_relays = key_package_relays(self);
  self->kp_observed_relay_list = self->account_relays &&
    gh_account_relays_get_generation(self->account_relays) == generation &&
    gh_account_relays_has_relay_list(self->account_relays);
  if (!running(self)) {
    key_package_set_state(self, GH_MLS_KEY_PACKAGE_NONE);
    return;
  }
  self->cancellable = g_cancellable_new();
  identity_enroll(self);
  for (guint i = 0; i < self->groups->len; i++)
    group_subscribe(g_ptr_array_index(self->groups, i));
  resume_all(self);
}

static void
on_accounts_changed(GhAccountController *accounts, gpointer data)
{
  (void)accounts;
  GhMlsService *self = data;
  update_activity(self);
  /* Readiness/storage can change without an account generation change. */
  identity_enroll(self);
}

static void
on_network_changed(GNetworkMonitor *monitor, gboolean available, gpointer data)
{
  (void)monitor;
  (void)available;
  update_activity(data);
}

static void
on_relays_changed(GhAccountRelays *relays, gpointer data);

static gboolean
key_package_reconcile_fired(gpointer data)
{
  GhMlsService *self = data;
  self->kp_reconcile_timer = 0;
  self->kp_reconcile_started_us = 0;
  key_package_maybe_publish(self);
  return G_SOURCE_REMOVE;
}

static void
on_relays_changed(GhAccountRelays *relays, gpointer data)
{
  GhMlsService *self = data;
  if (!self->generation || gh_account_relays_get_generation(relays) != self->generation)
    return;
  g_auto(GStrv) write = key_package_relays(self);
  gboolean has_list = gh_account_relays_has_relay_list(relays);
  if (self->kp_observed_relay_list == has_list &&
      self->kp_observed_write_relays &&
      g_strv_equal((const gchar *const *)self->kp_observed_write_relays,
                   (const gchar *const *)write))
    return;
  g_strfreev(self->kp_observed_write_relays);
  self->kp_observed_write_relays = g_steal_pointer(&write);
  self->kp_observed_relay_list = has_list;

  gint64 now = g_get_monotonic_time();
  if (!self->kp_reconcile_started_us)
    self->kp_reconcile_started_us = now;
  gint64 remaining_us = self->kp_reconcile_started_us +
    (gint64)KEY_PACKAGE_RELAY_MAX_WAIT_MS * 1000 - now;
  /* Once the hard deadline has passed, never remove the timer that is due. */
  if (remaining_us <= 0 && self->kp_reconcile_timer)
    return;
  if (self->kp_reconcile_timer)
    g_source_remove(self->kp_reconcile_timer);
  guint delay_ms = remaining_us <= 0 ? 1 :
    (guint)MIN((gint64)KEY_PACKAGE_RELAY_SETTLE_MS, (remaining_us + 999) / 1000);
  self->kp_reconcile_timer = g_timeout_add(delay_ms,
                                           key_package_reconcile_fired, self);
}

/* ---- Object --------------------------------------------------------------------------- */

/* "Let people using older Marmot apps invite me" (review L1): on, the MDK
 * 0.8 KeyPackage is published again; off, it is withdrawn and its keys
 * retired once a relay accepted the request. */
static void
on_legacy_key_packages_changed(GhMlsService *self, gchar *key, GSettings *settings)
{
  (void)key;
  (void)settings;
  key_package_update_state(self);
  self->key_package_recheck = TRUE;   /* a round in flight looks again when it ends */
  key_package_maybe_publish(self);
}

static void
on_verified_only_changed(GSettings *settings, gchar *key, gpointer data)
{
  (void)key;
  GhMlsService *self = data;
  gboolean allow = !gh_mls_requires_proofs(settings);
  if (self->allow_unproven != allow)
    gh_store_invalidate_work(self->store);
  self->allow_unproven = allow;
  marmot_set_allow_unproven_members(self->marmot, self->allow_unproven);
  if (!self->allow_unproven)
    return;
  /* A Commit refused only because proofs were required applies now. */
  for (guint i = 0; i < self->groups->len; i++) {
    GhMlsGroup *group = g_ptr_array_index(self->groups, i);
    if (!group->refused_json || !group->active ||
        group->refusal == GH_MLS_REFUSAL_UNFOLLOWABLE)
      continue;
    g_autofree gchar *json = g_strdup(group->refused_json);
    process_event(group, json, NULL, FALSE, NULL);
  }
}

static void
hide_policy_changed(GhConversationStore *model, GhMlsService *self)
{
  (void)model;
  g_hash_table_remove_all(self->polls);
}

static void
poll_history_restored(GhStoreMls *rooms, GPtrArray *polls, GhMlsService *self)
{
  (void)rooms;
  g_hash_table_remove_all(self->polls);
  for (guint i = 0; i < polls->len; i++) {
    GhMessage *message = polls->pdata[i];
    g_autofree gchar *gid = NULL;
    if (gh_message_mls_room_split(gh_message_get_room_id(message), &gid))
      gh_mls_service_rebuild_poll_from_stored(self, gid, message);
  }
}

GhMlsService *
gh_mls_service_new(const GhMlsServiceConfig *config, GError **error)
{
  g_return_val_if_fail(config != NULL && config->store != NULL, NULL);
  g_return_val_if_fail(GH_IS_ACCOUNT_CONTROLLER(config->accounts), NULL);
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(config->conversations), NULL);
  g_return_val_if_fail(!config->account_relays || GH_IS_ACCOUNT_RELAYS(config->account_relays),
                       NULL);
  g_return_val_if_fail(!config->inboxes || GH_IS_INBOX_RESOLVER(config->inboxes), NULL);
  g_return_val_if_fail(!config->settings || G_IS_SETTINGS(config->settings), NULL);
  g_return_val_if_fail(!config->inbox || GH_IS_DM_INBOX(config->inbox), NULL);
  const gchar *account = gh_store_get_account_pubkey(config->store);
  if (!lower_hex64(account)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "No store account");
    return NULL;
  }
  MarmotStorage *storage = gh_store_marmot_new(config->store, error);
  if (!storage)
    return NULL;   /* an ephemeral store: MLS needs durable state (KC-4) */
  /* libmarmot's default admits members without the proof in legacy-profile
   * groups only (nostrc-6ukh); the account may require proofs instead. */
  MarmotConfig marmot_config = marmot_config_default();
  marmot_config.allow_unproven_members = !gh_mls_requires_proofs(config->settings);
  /* nostrc-8ndz: the first Add requires SelfRemove when everyone supports it
   * (libmarmot's default); a test may make permissive groups instead. */
  marmot_config.keep_first_add_permissive = upgrade_permissive();
  Marmot *marmot = marmot_new_with_config(storage, &marmot_config);
  if (!marmot) {
    marmot_storage_free(storage);
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "libmarmot did not start");
    return NULL;
  }
  g_autoptr(GhMlsService) self = g_object_new(GH_TYPE_MLS_SERVICE, NULL);
  self->store = config->store;
  self->storage = storage;
  self->marmot = marmot;
  self->allow_unproven = marmot_config.allow_unproven_members;
  self->account = g_strdup(account);
  nostr_hex2bin(self->account_key, account, sizeof self->account_key);
  self->clock = gh_clock_ref(gh_store_get_clock(config->store));
  self->accounts = g_object_ref(config->accounts);
  self->policy = g_object_ref(gh_auth_policy_get_for_accounts(config->accounts));
  self->max_backfill_events = GH_MLS_SERVICE_MAX_BACKFILL_EVENTS;
  self->max_backfill_bytes = GH_MLS_SERVICE_MAX_BACKFILL_BYTES;
  self->backfill_quiet_us = (gint64)GH_MLS_SERVICE_BACKFILL_QUIET_S * G_USEC_PER_SEC;
  self->pending_shown_us = (gint64)GH_MLS_SERVICE_PENDING_SHOWN_S * G_USEC_PER_SEC;
  self->conversations = g_object_ref(config->conversations);
  g_signal_connect_object(self->conversations, "policy-changed", G_CALLBACK(hide_policy_changed), self, 0);
  self->reactions = config->reactions ? g_object_ref(config->reactions) : NULL;
  self->account_relays = config->account_relays ? g_object_ref(config->account_relays) : NULL;
  self->inboxes = config->inboxes ? g_object_ref(config->inboxes) : NULL;
  self->settings = config->settings ? g_object_ref(config->settings) : NULL;
  if (self->settings) {
    g_signal_connect_object(self->settings, "changed::" VERIFIED_ONLY_KEY,
                            G_CALLBACK(on_verified_only_changed), self, 0);
    g_signal_connect_object(self->settings, "changed::" LEGACY_KEY_PACKAGES_KEY,
                            G_CALLBACK(on_legacy_key_packages_changed), self,
                            G_CONNECT_SWAPPED);
  }
  self->may_look_up = config->may_look_up;
  self->consent_data = config->consent_data;
  self->network = g_object_ref(config->network ? config->network
                                               : g_network_monitor_get_default());
  self->publish_deadline = config->publish_deadline;
  self->lookup_deadline = config->lookup_deadline;
  self->key_package_max_hold = config->key_package_max_hold > 0 ? config->key_package_max_hold
                                                                : GH_MLS_KEY_PACKAGE_MAX_HOLD;
  self->legacy_only = config->legacy_key_packages_only;
  self->key_package_lifetime = config->key_package_lifetime > 0 ? config->key_package_lifetime
                                                                : GH_MLS_KEY_PACKAGE_LIFETIME;

  /* Stored rooms first, then every group libmarmot holds. */
  self->rooms = gh_store_mls_new(config->store);
  g_signal_connect_object(self->rooms, "poll-history-restored", G_CALLBACK(poll_history_restored), self, 0);
  if (!gh_store_mls_attach(self->rooms, config->conversations, 0, error))
    return NULL;
  MarmotGroup **groups = NULL;
  size_t n = 0;
  MarmotError err = marmot_get_all_groups(marmot, &groups, &n);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "Listing the encrypted groups", error);
    return NULL;
  }
  for (size_t i = 0; i < n; i++) {
    ensure_group(self, &groups[i]->mls_group_id);
    marmot_group_free(groups[i]);
  }
  free(groups);
  /* Not fatal: the groups work without the list of earlier refusals. */
  g_autoptr(GError) import_error = NULL;
  if (!refused_import_earlier(self, &import_error))
    g_message("Groundhog could not list its earlier unopenable invitations: %s",
              import_error->message);

  if (config->inbox) {
    self->inbox = g_object_ref(config->inbox);
    gh_dm_inbox_set_welcome_sink(self->inbox, welcome_sink, self);
    gh_dm_inbox_set_welcome_submit(self->inbox, welcome_submit);
  }
  self->accounts_handler = g_signal_connect(self->accounts, "changed",
                                            G_CALLBACK(on_accounts_changed), self);
  self->network_handler = g_signal_connect(self->network, "network-changed",
                                           G_CALLBACK(on_network_changed), self);
  if (self->account_relays)
    self->relays_handler = g_signal_connect(self->account_relays, "changed",
                                            G_CALLBACK(on_relays_changed), self);
  update_activity(self);
  return g_steal_pointer(&self);
}

const gchar *
gh_mls_service_get_account(GhMlsService *self)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  return self->account;
}

Marmot *
gh_mls_service_get_marmot(GhMlsService *self)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  return self->marmot;
}

GhMlsGroup *
gh_mls_service_lookup(GhMlsService *self, const gchar *group_id_or_room_id)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  g_autofree gchar *hex = NULL;
  if (!gh_message_mls_room_split(group_id_or_room_id, &hex))
    hex = g_strdup(group_id_or_room_id);
  return find_group_hex(self, hex);
}

/* ---- NIP-88 polls (nostrc-a36s) ----------------------------------------- */

GhMlsPoll *
gh_mls_service_lookup_poll(GhMlsService *self, const gchar *group_id_hex,
                           const gchar *poll_event_id)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  if (!group_id_hex || !poll_event_id) return NULL;
  g_autofree gchar *key = g_strdup_printf("%s:%s", group_id_hex, poll_event_id);
  return g_hash_table_lookup(self->polls, key);
}

GhMessage *
gh_mls_service_create_poll(GhMlsService *self, GhMlsGroup *group,
                           const gchar *question,
                           const gchar **option_labels, guint n_options,
                           GhMlsPollType poll_type, gint64 ends_at,
                           GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  if (!check_running(self, error))
    return NULL;
  if (!GH_IS_MLS_GROUP(group) || group->service != self || !group->active ||
      group->leaving) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "A poll needs an active group it is not leaving");
    return NULL;
  }
  if (!group->relays[0]) {
    g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                        "The group has no relays");
    return NULL;
  }

  gint64 now = now_s(self);
  g_autofree gchar *inner = gh_mls_poll_build_event(
    self->account, group->nostr_hex, now, question, option_labels, n_options,
    poll_type, ends_at, error);
  if (!inner)
    return NULL;

  g_autofree gchar *inner_id = NULL;
  {
    NostrEvent *ev = nostr_event_new();
    gchar id_buf[65] = { 0 };
    if (ev && nostr_event_deserialize_unsigned(ev, inner, NULL) == NOSTR_EVENT_VALIDATION_OK &&
        nostr_event_compute_id(ev, id_buf) == NOSTR_EVENT_VALIDATION_OK)
      inner_id = g_strdup(id_buf);
    if (ev) nostr_event_free(ev);
  }
  if (!inner_id) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Could not compute poll event id");
    return NULL;
  }

  g_autoptr(GhMessage) message = gh_message_new_from_mls(self->account, group->gid_hex,
                                                          inner, error);
  if (!message) return NULL;

  /* Store+send via the same outbox path as text messages. */
  g_autofree gchar *op_id = gh_store_new_op_id();
  gint64 conversation_id = 0, outbox_id = 0, message_id = 0;
  MarmotOutgoingMessage out;
  memset(&out, 0, sizeof out);
  g_autofree gchar *envelope_id = NULL;
  g_autoptr(GhStoreOutboxEntry) entry = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, error))
    return NULL;
  GhStoreOutgoing outgoing = {
    .op_id = op_id,
    .backend_msg_id = inner_id,
    .sender_pubkey = self->account,
    .kind = GH_MLS_POLL_KIND,
    .created_at = gh_message_get_created_at(message),
    .body = question,
    .rumor_json = inner,
  };
  GhStoreSealedEvent sealed = {
    .role = GH_STORE_OUTBOX_ROLE_MLS_MESSAGE,
    .relay_urls = (const gchar *const *) group->relays,
  };
  MarmotError err = MARMOT_OK;
  if (!gh_store_mls_save_room(self->store, group->gid_hex, NULL, &conversation_id, error))
    goto poll_fail;
  outgoing.conversation_id = conversation_id;
  if (!gh_store_enqueue(self->store, &outgoing, &outbox_id, &message_id, error))
    goto poll_fail;
  err = marmot_create_message(self->marmot, &group->gid, inner, &out);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "The poll could not be encrypted", error);
    goto poll_fail;
  }
  err = marmot_save_created_message(self->marmot, &group->gid, out.event_json,
                                    out.message && out.message->content ? out.message->content : inner);
  if (err != MARMOT_OK) {
    marmot_fail(self, err, "The poll could not be stored", error);
    goto poll_fail;
  }
  envelope_id = event_id_of(out.event_json);
  sealed.event_id = envelope_id;
  sealed.event_json = out.event_json;
  if (!envelope_id || !gh_store_seal(self->store, outbox_id, &sealed, 1, error))
    goto poll_fail;
  if (!gh_store_commit(self->store, error)) {
    marmot_outgoing_message_free(&out);
    return NULL;
  }
  entry = gh_store_outbox_load(self->store, outbox_id, NULL);
  send_listed(self, group, message, outbox_id, entry, out.event_json);
  marmot_outgoing_message_free(&out);

  /* Track the poll locally. */
  {
    GhMlsPoll *poll = gh_mls_poll_new_from_event(inner_id, self->account,
                                                  gh_message_get_created_at(message),
                                                  inner, NULL);
    if (poll) {
      gh_mls_poll_set_local_account(poll, self->account);
      gchar *pk = g_strdup_printf("%s:%s", group->gid_hex, inner_id);
      g_hash_table_replace(self->polls, pk, poll);
    }
  }

  return g_steal_pointer(&message);

poll_fail:
  gh_store_rollback(self->store);
  marmot_outgoing_message_free(&out);
  return NULL;
}

GhMessage *
gh_mls_service_cast_vote(GhMlsService *self, GhMlsGroup *group,
                         const gchar *poll_event_id,
                         const gchar **option_ids, guint n_options,
                         GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), NULL);
  if (!check_running(self, error))
    return NULL;
  if (!GH_IS_MLS_GROUP(group) || group->service != self || !group->active ||
      group->leaving) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "A vote needs an active group it is not leaving");
    return NULL;
  }
  if (!group->relays[0]) {
    g_set_error_literal(error, GH_MLS_SERVICE_ERROR, GH_MLS_SERVICE_ERROR_NO_RELAYS,
                        "The group has no relays");
    return NULL;
  }

  /* Validate the poll exists. */
  g_autofree gchar *poll_key = g_strdup_printf("%s:%s", group->gid_hex, poll_event_id);
  GhMlsPoll *poll = g_hash_table_lookup(self->polls, poll_key);
  if (!poll) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
                        "Poll not found");
    return NULL;
  }

  gint64 now = now_s(self);
  if (!gh_mls_poll_is_open(poll, now)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "Poll is closed");
    return NULL;
  }

  g_autofree gchar *inner = gh_mls_poll_build_vote_event(
    self->account, group->nostr_hex, now, poll_event_id,
    option_ids, n_options, error);
  if (!inner)
    return NULL;

  g_autofree gchar *inner_id = NULL;
  {
    NostrEvent *ev = nostr_event_new();
    gchar id_buf[65] = { 0 };
    if (ev && nostr_event_deserialize_unsigned(ev, inner, NULL) == NOSTR_EVENT_VALIDATION_OK &&
        nostr_event_compute_id(ev, id_buf) == NOSTR_EVENT_VALIDATION_OK)
      inner_id = g_strdup(id_buf);
    if (ev) nostr_event_free(ev);
  }
  if (!inner_id) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED,
                        "Could not compute vote event id");
    return NULL;
  }

  g_autoptr(GhMessage) message = gh_message_new_from_mls(self->account, group->gid_hex,
                                                          inner, error);
  if (!message) return NULL;

  g_autofree gchar *op_id = gh_store_new_op_id();
  gint64 conversation_id = 0, outbox_id = 0, message_id = 0;
  MarmotOutgoingMessage out;
  memset(&out, 0, sizeof out);
  g_autofree gchar *envelope_id = NULL;
  g_autoptr(GhStoreOutboxEntry) entry = NULL;
  drop_stale_error(self);
  if (!gh_store_begin(self->store, error))
    return NULL;
  GhStoreOutgoing outgoing = {
    .op_id = op_id,
    .backend_msg_id = inner_id,
    .sender_pubkey = self->account,
    .kind = GH_MLS_POLL_VOTE_KIND,
    .created_at = gh_message_get_created_at(message),
    .body = "",
    .rumor_json = inner,
  };
  GhStoreSealedEvent sealed = {
    .role = GH_STORE_OUTBOX_ROLE_MLS_MESSAGE,
    .relay_urls = (const gchar *const *) group->relays,
  };
  MarmotError merr = MARMOT_OK;
  if (!gh_store_mls_save_room(self->store, group->gid_hex, NULL, &conversation_id, error))
    goto vote_fail;
  outgoing.conversation_id = conversation_id;
  if (!gh_store_enqueue(self->store, &outgoing, &outbox_id, &message_id, error))
    goto vote_fail;
  merr = marmot_create_message(self->marmot, &group->gid, inner, &out);
  if (merr != MARMOT_OK) {
    marmot_fail(self, merr, "The vote could not be encrypted", error);
    goto vote_fail;
  }
  merr = marmot_save_created_message(self->marmot, &group->gid, out.event_json,
                                     out.message && out.message->content ? out.message->content : inner);
  if (merr != MARMOT_OK) {
    marmot_fail(self, merr, "The vote could not be stored", error);
    goto vote_fail;
  }
  envelope_id = event_id_of(out.event_json);
  sealed.event_id = envelope_id;
  sealed.event_json = out.event_json;
  if (!envelope_id || !gh_store_seal(self->store, outbox_id, &sealed, 1, error))
    goto vote_fail;
  if (!gh_store_commit(self->store, error)) {
    marmot_outgoing_message_free(&out);
    return NULL;
  }
  entry = gh_store_outbox_load(self->store, outbox_id, NULL);
  send_listed(self, group, message, outbox_id, entry, out.event_json);
  marmot_outgoing_message_free(&out);

  /* Apply the vote to the local poll with the inner event id so that
   * convergence withdrawal can find and remove this voter record. */
  {
    /* option_ids is a counted array (callers need not NULL-terminate it);
     * gh_mls_poll_apply_vote() walks a NULL-terminated vector. */
    g_autofree const gchar **terminated = g_new0(const gchar *, n_options + 1);
    for (guint i = 0; i < n_options; i++)
      terminated[i] = option_ids[i];
    gh_mls_poll_apply_vote(poll, self->account, terminated, now, inner_id);
  }

  return g_steal_pointer(&message);

vote_fail:
  gh_store_rollback(self->store);
  marmot_outgoing_message_free(&out);
  return NULL;
}

void
gh_mls_service_rebuild_poll_from_stored(GhMlsService *self,
                                        const gchar *group_id_hex,
                                        GhMessage *message)
{
  g_return_if_fail(GH_IS_MLS_SERVICE(self));
  g_return_if_fail(group_id_hex != NULL);
  g_return_if_fail(GH_IS_MESSAGE(message));

  GhMessagePolicy *policy = gh_conversation_store_get_policy(self->conversations);
  GhMessageDisposition disposition;
  if (policy && (!gh_message_policy_classify(policy, message, &disposition, NULL) ||
                 disposition != GH_MESSAGE_INCLUDE))
    return;
  gint kind = gh_message_get_kind(message);
  const gchar *raw = gh_message_get_rumor_json(message);
  if (!raw) return;

  if (kind == GH_MLS_POLL_KIND) {
    const gchar *rumor_id = gh_message_get_rumor_id(message);
    if (!rumor_id) return;
    g_autofree gchar *key = g_strdup_printf("%s:%s", group_id_hex, rumor_id);
    /* Skip if already tracked. */
    if (g_hash_table_contains(self->polls, key)) return;
    g_autoptr(GError) err = NULL;
    GhMlsPoll *poll = gh_mls_poll_new_from_event(
      rumor_id, gh_message_get_sender(message),
      gh_message_get_created_at(message), raw, &err);
    if (poll) {
      gh_mls_poll_set_local_account(poll, self->account);
      g_hash_table_replace(self->polls, g_steal_pointer(&key), poll);
    }
  } else if (kind == GH_MLS_POLL_VOTE_KIND) {
    g_autoptr(GError) err = NULL;
    g_autofree gchar *target_id = NULL;
    g_auto(GStrv) option_ids = NULL;
    if (gh_mls_poll_parse_vote(raw, &target_id, &option_ids, NULL, &err)) {
      g_autofree gchar *key = g_strdup_printf("%s:%s", group_id_hex, target_id);
      GhMlsPoll *poll = g_hash_table_lookup(self->polls, key);
      if (poll) {
        /* F3: reject votes outside the poll's lifetime (as MDK does). */
        gint64 vote_ts = gh_message_get_created_at(message);
        if (gh_mls_poll_is_open(poll, vote_ts) &&
            vote_ts >= gh_mls_poll_get_created_at(poll))
          gh_mls_poll_apply_vote(poll, gh_message_get_sender(message),
                                 (const gchar **) option_ids, vote_ts,
                                 gh_message_get_rumor_id(message));
      }
    }
  }
}

static GType
list_get_item_type(GListModel *model)
{
  (void)model;
  return GH_TYPE_MLS_GROUP;
}

static guint
list_get_n_items(GListModel *model)
{
  return GH_MLS_SERVICE(model)->groups->len;
}

static gpointer
list_get_item(GListModel *model, guint position)
{
  GhMlsService *self = GH_MLS_SERVICE(model);
  return position < self->groups->len ? g_object_ref(g_ptr_array_index(self->groups, position))
                                      : NULL;
}

static void
gh_mls_service_list_model_init(GListModelInterface *iface)
{
  iface->get_item_type = list_get_item_type;
  iface->get_n_items = list_get_n_items;
  iface->get_item = list_get_item;
}

static void
gh_mls_service_dispose(GObject *object)
{
  GhMlsService *self = GH_MLS_SERVICE(object);
  if (!self->disposed) {
    self->disposed = TRUE;
    if (self->inbox)
      gh_dm_inbox_set_welcome_sink(self->inbox, NULL, NULL);
    if (self->accounts_handler)
      g_clear_signal_handler(&self->accounts_handler, self->accounts);
    if (self->network_handler)
      g_clear_signal_handler(&self->network_handler, self->network);
    if (self->relays_handler)
      g_clear_signal_handler(&self->relays_handler, self->account_relays);
    stop_activity(self, TRUE);
    identity_new_generation(self, 0);
    self->generation = 0;
    if (self->rooms)
      gh_store_mls_close(self->rooms);
  }
  G_OBJECT_CLASS(gh_mls_service_parent_class)->dispose(object);
}

static void
gh_mls_service_finalize(GObject *object)
{
  GhMlsService *self = GH_MLS_SERVICE(object);
  for (guint i = 0; i < self->groups->len; i++)
    ((GhMlsGroup *)g_ptr_array_index(self->groups, i))->service = NULL;
  g_ptr_array_unref(self->groups);
  g_hash_table_unref(self->deliveries);
  g_hash_table_unref(self->verifying);
  g_clear_pointer(&self->polls, g_hash_table_unref);
  g_ptr_array_unref(self->known_key_packages);
  if (self->marmot)
    marmot_free(self->marmot);   /* and its storage */
  g_clear_object(&self->rooms);
  g_clear_object(&self->inbox);
  g_clear_object(&self->identity_cancellable);
  g_clear_object(&self->accounts);
  g_clear_object(&self->policy);
  g_clear_object(&self->conversations);
  g_clear_object(&self->reactions);
  g_clear_object(&self->account_relays);
  g_clear_object(&self->inboxes);
  g_clear_object(&self->settings);
  g_clear_object(&self->network);
  if (self->clock)
    gh_clock_unref(self->clock);
  g_free(self->account);
  g_strfreev(self->kp_write_relays);
  g_strfreev(self->kp_candidate_relays);
  g_strfreev(self->kp_observed_write_relays);
  g_strfreev(self->kp_target_relays);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    g_free(self->kp[f].id);
    g_strfreev(self->kp[f].published_urls);
    g_ptr_array_unref(self->kp[f].event_ids);
  }
  G_OBJECT_CLASS(gh_mls_service_parent_class)->finalize(object);
}

static void
gh_mls_service_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhMlsService *self = GH_MLS_SERVICE(object);
  switch (id) {
  case PROP_KEY_PACKAGE_STATE: g_value_set_enum(value, self->key_package); break;
  case PROP_KEY_PACKAGE_HELD: g_value_set_boolean(value, self->key_package_held); break;
  case PROP_IDENTITY_STATE: g_value_set_enum(value, self->identity); break;
  default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

static void
gh_mls_service_class_init(GhMlsServiceClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->dispose = gh_mls_service_dispose;
  object_class->finalize = gh_mls_service_finalize;
  object_class->get_property = gh_mls_service_get_property;
  props[PROP_KEY_PACKAGE_STATE] =
    g_param_spec_enum("key-package-state", NULL, NULL, GH_TYPE_MLS_KEY_PACKAGE_STATE,
                      GH_MLS_KEY_PACKAGE_NONE,
                      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
  /* gh_mls_service_get_key_package_held() (nostrc-0bdg re-review A5). */
  props[PROP_KEY_PACKAGE_HELD] =
    g_param_spec_boolean("key-package-held", NULL, NULL, FALSE,
                         G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
  props[PROP_IDENTITY_STATE] =
    g_param_spec_enum("identity-state", NULL, NULL, GH_TYPE_MLS_IDENTITY_STATE,
                      GH_MLS_IDENTITY_NONE,
                      G_PARAM_READABLE | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);
  g_object_class_install_properties(object_class, N_PROPS, props);
  signals[SIGNAL_INVITE_RECEIVED] =
    g_signal_new("invite-received", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                 NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  signals[SIGNAL_INVITE_REFUSED] =
    g_signal_new("invite-refused", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                 NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  signals[SIGNAL_INVITES_CHANGED] =
    g_signal_new("invites-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                 NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_GROUP_ADDED] =
    g_signal_new("group-added", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL,
                 NULL, G_TYPE_NONE, 1, GH_TYPE_MLS_GROUP);
}

static void
gh_mls_service_init(GhMlsService *self)
{
  self->identity = GH_MLS_SERVICE_ACCOUNT_PROOF ? GH_MLS_IDENTITY_NONE
                                                : GH_MLS_IDENTITY_NOT_REQUIRED;
  self->groups = g_ptr_array_new_with_free_func(g_object_unref);
  self->deliveries = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, delivery_free);
  self->verifying = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->known_key_packages = g_ptr_array_new_with_free_func(g_free);
  self->polls = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  for (guint f = 0; f < GH_MLS_KEY_PACKAGE_N_FORMATS; f++) {
    self->kp[f].service = self;
    self->kp[f].format = (GhMlsKeyPackageFormat)f;
    self->kp[f].event_ids = g_ptr_array_new_with_free_func(g_free);
  }
}

gboolean
gh_mls_service_try_page_worker(GhMlsService *self, GhConversation *conversation,
                               GhStoreMlsPageDirection direction, guint limit,
                               GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  return self->rooms && gh_store_mls_try_page_worker(self->rooms, conversation, direction,
                                                     limit, cancel, callback, data);
}

gboolean
gh_mls_service_load_older(GhMlsService *self, GhConversation *conversation,
                          guint limit, guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!self->rooms) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                        "No encrypted-group storage is open");
    return FALSE;
  }
  return gh_store_mls_load_older(self->rooms, conversation, limit, out_loaded, error);
}

gboolean
gh_mls_service_load_newer(GhMlsService *self, GhConversation *conversation,
                          guint limit, guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!self->rooms) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                        "No encrypted-group storage is open");
    return FALSE;
  }
  return gh_store_mls_load_newer(self->rooms, conversation, limit, out_loaded, error);
}

gboolean
gh_mls_service_reset_latest(GhMlsService *self, GhConversation *conversation,
                            GError **error)
{
  g_return_val_if_fail(GH_IS_MLS_SERVICE(self), FALSE);
  if (!self->rooms) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
                        "No encrypted-group storage is open");
    return FALSE;
  }
  return gh_store_mls_reset_latest(self->rooms, conversation, error);
}
