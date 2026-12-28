#include "gh-nip29-service.h"
#include "gh-emoji.h"
#include "gh-relay-deny-policy.h"
#include "gh-diagnostics.h"

#include "gh-auth-policy.h"
#include "gh-buzz-workspace-private.h"
#include "gh-conversation-private.h"
#include "gh-identity.h"
#include "gh-nip11.h"
#include "gh-nip29-template.h"
#include "gh-store-nip29.h"
#include "gh-reaction.h"
#include "gh-reaction-store.h"
#include "gh-store-reactions.h"

#include <glib/gi18n.h>
#include <json-glib/json-glib.h>
#include <nostr-event.h>
#include <nostr-kinds.h>
#include <nostr-tag.h>
#include <string.h>

#define SNAPSHOTS        4       /* kinds 39000-39003 */
#define RECORD_VERSION   1
#define KEY_RETRY_S      600     /* a failed NIP-11 fetch is tried again after this */
#define MAX_SNAPSHOT     (2 * 1024 * 1024)  /* a larger snapshot is used, not kept */

typedef enum {
  HISTORY_INCOMPLETE,
  HISTORY_COMPLETE,
  HISTORY_PARTIAL
} HistoryState;

/* ---- Enums ----------------------------------------------------------------- */

GType
gh_nip29_join_state_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_NIP29_JOIN_NONE, "GH_NIP29_JOIN_NONE", "none" },
      { GH_NIP29_JOIN_REQUESTING, "GH_NIP29_JOIN_REQUESTING", "requesting" },
      { GH_NIP29_JOIN_PENDING, "GH_NIP29_JOIN_PENDING", "pending" },
      { GH_NIP29_JOIN_MEMBER, "GH_NIP29_JOIN_MEMBER", "member" },
      { GH_NIP29_JOIN_DENIED, "GH_NIP29_JOIN_DENIED", "denied" },
      { GH_NIP29_JOIN_CLOSED, "GH_NIP29_JOIN_CLOSED", "closed" },
      { GH_NIP29_JOIN_NOT_SENT, "GH_NIP29_JOIN_NOT_SENT", "not-sent" },
      { GH_NIP29_JOIN_LEAVING, "GH_NIP29_JOIN_LEAVING", "leaving" },
      { GH_NIP29_JOIN_LEFT, "GH_NIP29_JOIN_LEFT", "left" },
      { GH_NIP29_JOIN_REMOVED, "GH_NIP29_JOIN_REMOVED", "removed" },
      { GH_NIP29_JOIN_CREATING, "GH_NIP29_JOIN_CREATING", "creating" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static(g_intern_static_string("GhNip29JoinState"),
                                                    values));
  }
  return type;
}

GType
gh_nip29_read_state_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_NIP29_READ_IDLE, "GH_NIP29_READ_IDLE", "idle" },
      { GH_NIP29_READ_SYNCING, "GH_NIP29_READ_SYNCING", "syncing" },
      { GH_NIP29_READ_LIVE, "GH_NIP29_READ_LIVE", "live" },
      { GH_NIP29_READ_AUTH_REQUIRED, "GH_NIP29_READ_AUTH_REQUIRED", "auth-required" },
      { GH_NIP29_READ_REFUSED, "GH_NIP29_READ_REFUSED", "refused" },
      { GH_NIP29_READ_DISCONNECTED, "GH_NIP29_READ_DISCONNECTED", "disconnected" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static(g_intern_static_string("GhNip29ReadState"),
                                                    values));
  }
  return type;
}

GType
gh_nip29_relay_key_state_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_NIP29_RELAY_KEY_UNKNOWN, "GH_NIP29_RELAY_KEY_UNKNOWN", "unknown" },
      { GH_NIP29_RELAY_KEY_PINNED, "GH_NIP29_RELAY_KEY_PINNED", "pinned" },
      { GH_NIP29_RELAY_KEY_UNAVAILABLE, "GH_NIP29_RELAY_KEY_UNAVAILABLE", "unavailable" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static(
      g_intern_static_string("GhNip29RelayKeyState"), values));
  }
  return type;
}

/* ---- Types ----------------------------------------------------------------- */

#include "gh-store-buzz.h"
#include "gh-buzz-wire.h"
#include "gh-buzz-edit.h"
#include "gh-buzz-forum.h"
#include "gh-buzz-workflow.h"
#include "gh-buzz-http.h"
#include "gh-conversation-private.h"
#include "gh-buzz-admin.h"

G_DEFINE_AUTOPTR_CLEANUP_FUNC(NostrEvent, nostr_event_free)

typedef struct _Relay Relay;

typedef struct {
  guint refs;
  Relay *relay;                /* NULL when this REQ retires */
  GCancellable *cancellable;   /* reject writes not begun when it retires */
  GQueue queued, forum_retries;
  gsize bytes;
  gint64 retry_received;
  gboolean pending, delivering, overflowed, reached_eose;
} LiveDelivery;

typedef struct {
  GhRelayUpdate update;
  gsize bytes;
} QueuedUpdate;

static LiveDelivery *live_delivery_ref(LiveDelivery *delivery);
static void live_delivery_unref(LiveDelivery *delivery);
static void drain_live_delivery(LiveDelivery *delivery);

typedef struct {
  gchar channel[37], id[65];
  gint64 received;
  gboolean history;
  gchar json[];
} ForumPending;

struct _GhNip29Room {
  GObject parent_instance;
  GhNip29Service *service;     /* borrowed; NULL once the service is disposed */
  GhNip29GroupKey *key;
  gchar *room_id;
  GHashTable *buzz_dm_names; /* Workspace-local, epoch-scoped names */
  gint64 conversation_id;
  gchar *relay_pubkey;         /* pinned relay key; "" while unknown */
  GhNip29Group *group;         /* relay-verified state; NULL while the key is unknown */
  gchar *snapshots[SNAPSHOTS]; /* the admitted events' JSON, kept for restart */
  gchar *held[SNAPSHOTS];      /* newest received while the key was unknown */
  gint64 held_at[SNAPSHOTS];
  GhNip29Timeline *timeline;
  gint64 cursor;               /* newest message created_at stored with nothing missing
                                * before it (bounded by now): the next REQ's since */
  gint64 sync_cursor;          /* newest stored by this REQ's backfill; committed at EOSE */
  gint64 reaction_cursor;      /* independent kind-5/7 backfill checkpoint */
  gint64 reaction_sync_cursor;
  gint64 history_oldest;       /* durable inclusive until of the next historical REQ */
  gint64 history_scan_oldest;  /* provisional while looking for missing forum ancestors */
  GPtrArray *history_dependencies;
  HistoryState history_state;
  GCancellable *history_commit;
  GhRelayScope *history_scope; /* one per-group, one-page historical REQ */
  GTask *thread_read; /* one explicit thread fetch per room */
  GPtrArray *history_events;   /* signed JSON buffered until EOSE */
  guint history_pages;         /* this Earlier Messages request's budget */
  guint history_idle;
  gint64 history_requested_until;
  gint64 history_page_oldest;
  gint64 history_page_newest;
  guint history_page_count;
  gboolean reaction_sync_failed;
  gboolean sync_failed;        /* an admission of this REQ failed, or its backfill came
                                * back incomplete: the cursor stays */
  gboolean catchup_partial;    /* a gap at or after the pinned live cursor */
  gboolean backfilled;         /* the group's first EOSE ever came */
  guint live_controls_pending; /* worker transactions authorized by this room */
  guint64 admission_generation; /* invalidate publication across room-access changes */
  gint64 joined_at;            /* local time of the last join request: older is history */
  gint64 left_at;              /* local time of the last leave request */
  GhNip29JoinState join;
  gint64 evidence_at;          /* relay time of the latest 9000/9001/39002 applied */
  gboolean join_with_code;
  gboolean awaiting_state;     /* refused before its REQ's answer ended: that REQ still
                                * brings the group state (a closed group?), so the
                                * room reads its 39000-39003 until the EOSE */
  gint64 join_op;              /* outbox ids; 0 = none */
  gint64 leave_op;
  gint64 create_op;            /* the create-group request (G20b); 0 = none */
  gchar *create_meta;          /* its metadata, sent (9002) once the relay created it */
  gboolean adoption_waiting;
  GCancellable *hydration;
  GCancellable *intent;
  GhNip29JoinState intent_state;
  gboolean removing;           /* storage removal queued; do not recreate the snapshot */
  guint discard_idle;          /* a group the relay did not create leaves (G20b) */
  gchar *detail;
  GhNip29ReadState read;
  GhNip29RelayKeyState key_state;
  gchar *name;
  gboolean closed;
  gboolean private_;
  gboolean restricted;
  GhNip29MemberList members;
  guint save_idle, saves_pending;
  GCancellable *save_cancel;
  gboolean listed, buzz_managed, buzz_access, buzz_read_only, buzz_archived, buzz_guest, buzz_dm;
  gboolean buzz_edit_incomplete;
  GCancellable *buzz_edit_lookup;
  gboolean buzz_workflow, buzz_forum, buzz_stream;
  GHashTable *buzz_roles; /* verified 39002 pubkey -> role; NULL value means unknown */
  gchar buzz_join_id[65];
  Relay *batch;
};

struct _Relay {
  GhNip29Service *service;
  gchar *url;
  GhRelayScope *scope;         /* the live REQ, while subscribed */
  LiveDelivery *delivery;
  gchar *key;                  /* the NIP-11 key fetched or pinned; NULL unknown */
  GhNip29RelayKeyState key_state;
  GCancellable *key_fetch;
  gboolean key_refetched;      /* this session re-fetched after a foreign signature */
  gboolean managed;
  GWeakRef admin_workspace;
  guint64 epoch, generation;
  guint page_limit;
  Relay *parent;
  guint batch_idle;
  gboolean batch_pending, batch_syncing;
  GPtrArray *batches, *batch_rooms; /* batch_rooms borrows the service rooms */
  GQueue forum_pending; /* signed, scoped evidence awaiting its target */
  gboolean forum_draining;
  guint key_retry;             /* GhClock timeout */
};

struct _GhNip29Service {
  GObject parent_instance;
  GhStore *store;
  GhClock *clock;
  gchar *account;
  GhAccountController *accounts;
  GhAuthPolicy *policy;
  GhConversationStore *conversations;
  GhReactionStore *reactions;          /* nullable; W26 slice B */
  GhStoreNip29 *rooms_store;
  GhNip29Outbox *outbox;
  gulong op_handler;
  GNetworkMonitor *network;
  GhRelayTransport scope_transport;
  GhRelayAuthTransport scope_auth;
  gboolean custom_scope;
  gboolean has_scope_auth;
  gpointer scope_data;
  GhNetHttp *http;             /* the NIP-11 fetches (gh-nip11.h) */
  guint64 generation;          /* the account generation it runs in; 0: paused */
  gboolean online;
  gulong accounts_handler;
  gulong network_handler;
  gulong policy_handler;
  GPtrArray *visible;          /* borrowed subset of rooms */
  GPtrArray *rooms;            /* GhNip29Room, oldest first: the GListModel */
  GHashTable *by_key;          /* GhNip29GroupKey (the room's) -> room */
  GHashTable *by_room_id;      /* room id -> room */
  GHashTable *relays;          /* url -> Relay */
  GHashTable *role_policies;   /* url -> GhNip29RolePolicy, set by the caller */
  GHashTable *learned_policies; /* url -> GhNip29RolePolicy, from NIP-11 software */
};

enum {
  ROOM_PROP_0,
  ROOM_PROP_RELAY_URL,
  ROOM_PROP_GROUP_ID,
  ROOM_PROP_ROOM_ID,
  ROOM_PROP_NAME,
  ROOM_PROP_JOIN_STATE,
  ROOM_PROP_READ_STATE,
  ROOM_PROP_RELAY_KEY_STATE,
  ROOM_PROP_MEMBERS_STATE,
  ROOM_PROP_IS_CLOSED,
  ROOM_PROP_IS_PRIVATE,
  ROOM_PROP_IS_RESTRICTED,
  ROOM_PROP_DETAIL,
  ROOM_PROP_BUZZ_ACCESS,
  ROOM_PROP_BUZZ_READ_ONLY,
  ROOM_N_PROPS
};
static GParamSpec *room_props[ROOM_N_PROPS];

enum { ROOM_SIGNAL_GROUP_CHANGED, ROOM_SIGNAL_BUZZ_PROJECTION, ROOM_SIGNAL_HISTORY_PAGE, ROOM_N_SIGNALS };
static guint room_signals[ROOM_N_SIGNALS];
static guint managed_auth_refused, managed_membership_changed, managed_live_message;
static guint managed_room_prepared;

static void gh_nip29_service_list_model_init(GListModelInterface *iface);

G_DEFINE_FINAL_TYPE(GhNip29Room, gh_nip29_room, G_TYPE_OBJECT)
G_DEFINE_FINAL_TYPE_WITH_CODE(GhNip29Service, gh_nip29_service, G_TYPE_OBJECT,
  G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, gh_nip29_service_list_model_init))

static void relay_resubscribe(Relay *relay);
static void relay_close(Relay *relay);
static void batch_schedule(Relay *batch);
static void relay_ensure_key(Relay *relay, gboolean force);
static void room_save(GhNip29Room *room);
static void room_show(GhNip29Service *, GhNip29Room *, gboolean);
static GhNip29Op *room_enqueue(GhNip29Room *room, const gchar *unsigned_json, GError **error);
static void queue_room_intent(GhNip29Room *, GhNip29JoinState, const gchar *wire,
                              gint64 at, gboolean invite, gboolean new_room, gint admin_kind, GTask *);
static void room_recover_edit(GhNip29Room *, const gchar *id);
static gboolean room_show_projection(GhNip29Room *, GhMessage *, gboolean visibility_changed);
static void room_context(GhNip29Room *room, GhNip29TemplateContext *context);

static Relay *managed_relay(GhNip29Service *, const gchar *url, guint64 generation, guint64 epoch);

/* ---- Small helpers ------------------------------------------------------------ */

static gint64
now_unix(GhNip29Service *self)
{
  return gh_clock_get_unix(self->clock);
}

static gboolean
running(GhNip29Service *self)
{
  return self->generation != 0 && self->online;
}

/* Whether the account is (or is about to be) in the group: it reads it. */
static gboolean
join_subscribed(GhNip29JoinState join)
{
  switch (join) {
  case GH_NIP29_JOIN_REQUESTING:
  case GH_NIP29_JOIN_PENDING:
  case GH_NIP29_JOIN_MEMBER:
  case GH_NIP29_JOIN_LEAVING:
  case GH_NIP29_JOIN_CREATING: /* its state arrives once the relay created it */
    return TRUE;
  default:
    return FALSE;
  }
}

/* Whether the relay's REQ carries the room: all of a group the account is
 * (about to be) in; only the state of one whose refusal waits for it. */
static gboolean
room_reads(GhNip29Room *room)
{
  if (room->removing || room->hydration || (room->buzz_managed && !room->buzz_access))
    return FALSE;
  return join_subscribed(room->join) || room->awaiting_state;
}

static const gchar *
room_relay(GhNip29Room *room)
{
  return gh_nip29_group_key_get_relay_url(room->key);
}

static const gchar *
room_group_id(GhNip29Room *room)
{
  return gh_nip29_group_key_get_group_id(room->key);
}

static const NostrTag *
first_tag(NostrEvent *event, const gchar *name)
{
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (tag && nostr_tag_size(tag) >= 2 && g_strcmp0(nostr_tag_get(tag, 0), name) == 0)
      return tag;
  }
  return NULL;
}

static const gchar *
first_tag_value(NostrEvent *event, const gchar *name)
{
  const NostrTag *tag = first_tag(event, name);
  return tag ? nostr_tag_get(tag, 1) : NULL;
}

/* ---- Room properties ------------------------------------------------------------ */

static void
room_notify(GhNip29Room *room, guint prop)
{
  g_object_notify_by_pspec(G_OBJECT(room), room_props[prop]);
}

static void
room_set_detail(GhNip29Room *room, const gchar *detail)
{
  if (g_strcmp0(room->detail, detail) == 0)
    return;
  g_free(room->detail);
  room->detail = g_strdup(detail);
  room_notify(room, ROOM_PROP_DETAIL);
}

static void history_close(GhNip29Room *room);
static void thread_cancel(GhNip29Room *room);
static void history_refresh_availability(GhNip29Room *room);

/* A group the account is in (again) is read in full: its REQ is rebuilt.
 * One it no longer is in stops being read, unless its refusal still awaits
 * the group state; then the REQ it is in stays (its answer is on the way)
 * until on_scope_update() drops the room at that REQ's EOSE. */
static void
room_set_join(GhNip29Room *room, GhNip29JoinState join, gint64 at, const gchar *detail)
{
  if (room->removing)
    return;
  gboolean was_subscribed = join_subscribed(room->join);
  gboolean was_reading = room_reads(room);
  if (at > room->evidence_at)
    room->evidence_at = at;
  room_set_detail(room, detail);
  if (room->join != join) {
    if (was_subscribed != join_subscribed(join)) {
      if (room->live_controls_pending)
        gh_store_invalidate_work(room->service->store);
      room->admission_generation++;
    }
    room->join = join;
    room_notify(room, ROOM_PROP_JOIN_STATE);
  }
  if (join_subscribed(join))
    room->awaiting_state = FALSE;
  else {
    history_close(room);
    thread_cancel(room);
  }
  room_save(room);
  history_refresh_availability(room);
  GhNip29Service *self = room->service;
  if (self && (was_reading != room_reads(room) || (!was_subscribed && join_subscribed(join)))) {
    Relay *relay = room->batch ? room->batch : g_hash_table_lookup(self->relays, room_relay(room));
    if (relay && relay->parent)
      batch_schedule(relay);
    else if (relay)
      relay_resubscribe(relay);
  }
}

static void
room_set_read(GhNip29Room *room, GhNip29ReadState read, const gchar *detail)
{
  if (detail)
    room_set_detail(room, detail);
  if (room->read == read)
    return;
  room->read = read;
  room_notify(room, ROOM_PROP_READ_STATE);
}

static void
room_set_key_state(GhNip29Room *room, GhNip29RelayKeyState state)
{
  if (room->key_state == state)
    return;
  room->key_state = state;
  room_notify(room, ROOM_PROP_RELAY_KEY_STATE);
}

/* Name, flags and member-list state from the admitted snapshots; the
 * conversation takes the relay-signed name. */
static void
room_sync_metadata(GhNip29Room *room)
{
  g_autoptr(GhNip29Metadata) metadata = room->group ? gh_nip29_group_dup_metadata(room->group)
                                                    : NULL;
  const gchar *name = metadata && metadata->name && *metadata->name ? metadata->name : NULL;
  g_autofree gchar *dm_title = NULL;
  if (room->buzz_dm && room->group) {
    g_auto(GStrv) members = NULL;
    gh_nip29_group_dup_members(room->group, &members);
    g_autoptr(GString) title = g_string_new(NULL);
    for (guint i = 0; members && members[i]; i++) {
      if (g_str_equal(members[i], room->service->account))
        continue;
      if (title->len)
        g_string_append(title, ", ");
      const gchar *profile = room->buzz_dm_names
        ? g_hash_table_lookup(room->buzz_dm_names, members[i]) : NULL;
      if (profile && *profile)
        g_string_append(title, profile);
      else
        g_string_append_printf(title, "%.8s…", members[i]);
      if (title->len >= 96)
        break;
    }
    dm_title = title->len ? g_string_free(g_steal_pointer(&title), FALSE) : g_strdup(_("Direct Message"));
    name = dm_title;
  }
  g_object_freeze_notify(G_OBJECT(room));
  if (g_strcmp0(room->name, name) != 0) {
    g_free(room->name);
    room->name = g_strdup(name);
    room_notify(room, ROOM_PROP_NAME);
  }
  gboolean closed = metadata && metadata->is_closed;
  gboolean private_ = metadata && metadata->is_private;
  gboolean restricted = metadata && metadata->is_restricted;
  if (room->closed != closed) {
    room->closed = closed;
    room_notify(room, ROOM_PROP_IS_CLOSED);
  }
  if (room->private_ != private_) {
    room->private_ = private_;
    room_notify(room, ROOM_PROP_IS_PRIVATE);
  }
  if (room->restricted != restricted) {
    room->restricted = restricted;
    room_notify(room, ROOM_PROP_IS_RESTRICTED);
  }
  GhNip29MemberList members = room->group ? gh_nip29_group_dup_members(room->group, NULL)
                                          : GH_NIP29_MEMBERS_UNAVAILABLE;
  if (room->members != members) {
    room->members = members;
    room_notify(room, ROOM_PROP_MEMBERS_STATE);
  }
  g_object_thaw_notify(G_OBJECT(room));
  /* A refusal that came before the metadata: a closed group needs a code. */
  if (room->join == GH_NIP29_JOIN_DENIED && closed && !room->join_with_code)
    room_set_join(room, GH_NIP29_JOIN_CLOSED, 0, room->detail);
  else if (room->join == GH_NIP29_JOIN_CLOSED && metadata && !closed)
    room_set_join(room, GH_NIP29_JOIN_DENIED, 0, room->detail);
  GhNip29Service *self = room->service;
  if (self && self->conversations && name) {
    GhConversation *conversation = gh_conversation_store_lookup(self->conversations,
                                                                room->room_id);
    if (conversation)
      gh_conversation_set_name(conversation, name);
  }
}

GStrv
gh_nip29_room_dup_buzz_dm_peers(GhNip29Room *room)
{
  if (!room->buzz_dm || !room->group || !room->service ||
      !gh_nip29_room_get_buzz_access(room))
    return NULL;
  g_auto(GStrv) members = NULL;
  gh_nip29_group_dup_members(room->group, &members);
  g_autoptr(GPtrArray) peers = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; members && members[i]; ++i)
    if (!g_str_equal(members[i], room->service->account))
      g_ptr_array_add(peers, g_strdup(members[i]));
  g_ptr_array_add(peers, NULL);
  return (GStrv)g_ptr_array_steal(peers, NULL);
}

void
gh_nip29_room_set_buzz_dm_names(GhNip29Room *room, GHashTable *names)
{
  if (!room->service || !room->buzz_dm)
    return;
  if (names != room->buzz_dm_names) {
    g_clear_pointer(&room->buzz_dm_names, g_hash_table_unref);
    room->buzz_dm_names = names ? g_hash_table_ref(names) : NULL;
  }
  room_sync_metadata(room);
}

/* ---- Persistence ------------------------------------------------------------------ */

static gchar *
room_record(GhNip29Room *room)
{
  g_autoptr(JsonBuilder) builder = json_builder_new();
  json_builder_begin_object(builder);
  json_builder_set_member_name(builder, "v");
  json_builder_add_int_value(builder, RECORD_VERSION);
  json_builder_set_member_name(builder, "join");
  GEnumClass *joins = g_type_class_ref(GH_TYPE_NIP29_JOIN_STATE);
  json_builder_add_string_value(builder, g_enum_get_value(joins, room->join)->value_nick);
  g_type_class_unref(joins);
  json_builder_set_member_name(builder, "evidence_at");
  json_builder_add_int_value(builder, room->evidence_at);
  json_builder_set_member_name(builder, "left_at");
  json_builder_add_int_value(builder, room->left_at);
  json_builder_set_member_name(builder, "join_code");
  json_builder_add_boolean_value(builder, room->join_with_code);
  json_builder_set_member_name(builder, "join_op");
  json_builder_add_int_value(builder, room->join_op);
  json_builder_set_member_name(builder, "leave_op");
  json_builder_add_int_value(builder, room->leave_op);
  if (room->create_op) {
    json_builder_set_member_name(builder, "create_op");
    json_builder_add_int_value(builder, room->create_op);
  }
  if (room->create_meta) {
    json_builder_set_member_name(builder, "create_meta");
    json_builder_add_string_value(builder, room->create_meta);
  }
  if (room->detail) {
    json_builder_set_member_name(builder, "detail");
    json_builder_add_string_value(builder, room->detail);
  }
  json_builder_set_member_name(builder, "cursor");
  json_builder_add_int_value(builder, room->cursor);
  json_builder_set_member_name(builder, "reaction_cursor");
  json_builder_add_int_value(builder, room->reaction_cursor);
  json_builder_set_member_name(builder, "oldest_until");
  json_builder_add_int_value(builder, room->history_oldest);
  json_builder_set_member_name(builder, "history_state");
  json_builder_add_string_value(builder, room->history_state == HISTORY_COMPLETE ? "complete"
                                       : room->history_state == HISTORY_PARTIAL ? "partial"
                                                                                : "incomplete");
  json_builder_set_member_name(builder, "catchup_partial");
  json_builder_add_boolean_value(builder, room->catchup_partial);
  json_builder_set_member_name(builder, "backfilled");
  json_builder_add_boolean_value(builder, room->backfilled);
  json_builder_set_member_name(builder, "joined_at");
  json_builder_add_int_value(builder, room->joined_at);
  json_builder_set_member_name(builder, "snapshots");
  json_builder_begin_array(builder);
  for (guint i = 0; i < SNAPSHOTS; i++) {
    if (room->snapshots[i] && strlen(room->snapshots[i]) <= MAX_SNAPSHOT)
      json_builder_add_string_value(builder, room->snapshots[i]);
  }
  json_builder_end_array(builder);
  json_builder_set_member_name(builder, "timeline");
  json_builder_begin_array(builder);
  for (guint i = 0; i < gh_nip29_timeline_get_length(room->timeline); i++) {
    const GhNip29TimelineEntry *entry = gh_nip29_timeline_get_entry(room->timeline, i);
    json_builder_begin_array(builder);
    json_builder_add_string_value(builder, entry->event_id);
    json_builder_add_string_value(builder, entry->pubkey);
    json_builder_add_int_value(builder, entry->created_at);
    json_builder_end_array(builder);
  }
  json_builder_end_array(builder);
  json_builder_end_object(builder);
  g_autoptr(JsonNode) root = json_builder_get_root(builder);
  return json_to_string(root, FALSE);
}

typedef struct {
  GhNip29Room *room;    /* accessed only on the owner context */
  GCancellable *cancel;
  gchar *relay, *group, *relay_pubkey, *record, *title;
  gint64 conversation_id;
} RoomSave;

static gboolean
write_room_save(GhStore *store, gpointer data, GError **error)
{
  RoomSave *save = data;
  return !g_cancellable_set_error_if_cancelled(save->cancel, error) &&
    gh_store_nip29_save_room_snapshot(store, save->relay, save->group, save->relay_pubkey,
                                     save->record, save->title, &save->conversation_id, error);
}

static void
room_save_done(gpointer data, const GError *error)
{
  RoomSave *save = data;
  GhNip29Room *room = save->room;
  room->saves_pending--;
  if (!room->service || g_cancellable_is_cancelled(save->cancel))
    return;
  if (error) {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_warning("Groundhog could not save a group: %s", error->message);
  } else {
    room->conversation_id = save->conversation_id;
  }
}

static void
room_save_free(gpointer data)
{
  RoomSave *save = data;
  g_object_unref(save->room);
  g_object_unref(save->cancel);
  g_free(save->relay);
  g_free(save->group);
  g_free(save->relay_pubkey);
  g_free(save->record);
  g_free(save->title);
  g_free(save);
}

static void
room_save_sync(GhNip29Room *room)
{
  g_autofree gchar *record = room_record(room);
  g_autoptr(GError) error = NULL;
  gint64 conversation_id = 0;
  if (!gh_store_nip29_save_room_snapshot(room->service->store, room_relay(room), room_group_id(room),
                                         room->relay_pubkey, record, room->name, &conversation_id,
                                         &error))
    g_warning("Groundhog could not save a group: %s", error->message);
  else
    room->conversation_id = conversation_id;
}

static gboolean
room_save_now(gpointer data)
{
  GhNip29Room *room = data;
  room->save_idle = 0;
  GhNip29Service *self = room->service;
  if (!self || !self->store)
    return G_SOURCE_REMOVE;
  if (!gh_store_has_worker(self->store)) {
    room_save_sync(room);
    return G_SOURCE_REMOVE;
  }
  if (!room->save_cancel)
    room->save_cancel = g_cancellable_new();
  RoomSave *save = g_new0(RoomSave, 1);
  save->room = g_object_ref(room);
  save->cancel = g_object_ref(room->save_cancel);
  save->relay = g_strdup(room_relay(room));
  save->group = g_strdup(room_group_id(room));
  save->relay_pubkey = g_strdup(room->relay_pubkey);
  save->record = room_record(room);
  save->title = g_strdup(room->name);
  room->saves_pending++;
  gh_store_submit_metadata(self->store, write_room_save, room_save_done, save, room_save_free);
  return G_SOURCE_REMOVE;
}

/* Coalesces the writes of a burst (a backfill) into one, after it. */
static void
room_save(GhNip29Room *room)
{
  if (room->save_idle || !room->service || room->removing || room->intent)
    return;
  room->save_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, room_save_now, g_object_ref(room),
                                    g_object_unref);
}

static void
room_save_cancel(GhNip29Room *room)
{
  if (room->save_idle) {
    g_source_remove(room->save_idle);
    room->save_idle = 0;
  }
  if (room->save_cancel) {
    g_cancellable_cancel(room->save_cancel);
    g_clear_object(&room->save_cancel);
  }
}

static void
room_save_flush(GhNip29Room *room)
{
  if (!room->save_idle && !room->saves_pending)
    return;
  /* Retirement and the first outbox operation need a durable final record
   * before closing or using the room. Cancel queued snapshots first: a
   * worker that already leased the writer precedes this final transaction. */
  room_save_cancel(room);
  if (room->service && room->service->store)
    room_save_sync(room);
}

static void
history_refresh_availability(GhNip29Room *room)
{
  if (!room->service)
    return;
  GhConversation *conversation =
    gh_conversation_store_lookup(room->service->conversations, room->room_id);
  if (conversation)
  {
    gh_conversation_set_remote_older(conversation,
      join_subscribed(room->join) && room->history_state == HISTORY_INCOMPLETE &&
      !gh_nip29_room_history_pending(room));
    gh_conversation_set_history_partial(conversation,
      join_subscribed(room->join) &&
      (room->catchup_partial || room->history_state == HISTORY_PARTIAL));
  }
}

static void
history_close(GhNip29Room *room)
{
  if (room->history_idle)
    g_clear_handle_id(&room->history_idle, g_source_remove);
  if (room->history_scope) {
    gh_relay_scope_cancel(room->history_scope);
    g_clear_pointer(&room->history_scope, gh_relay_scope_unref);
  }
  g_clear_pointer(&room->history_events, g_ptr_array_unref);
  g_clear_pointer(&room->history_dependencies, g_ptr_array_unref);
  room->history_scan_oldest = 0;
  if (room->history_commit) {
    g_cancellable_cancel(room->history_commit);
    g_clear_object(&room->history_commit);
  }
}

/* ---- Snapshots -------------------------------------------------------------------- */

static void room_membership_from_members(GhNip29Room *room, gint64 at);

/* Replaces the relay key: a new key is a new group state (qp24.12.2). */
static void
room_set_relay_key(GhNip29Room *room, const gchar *key)
{
  if (!key || g_strcmp0(room->relay_pubkey, key) == 0) {
    if (room->group)
      room_set_key_state(room, GH_NIP29_RELAY_KEY_PINNED);
    return;
  }
  g_autoptr(GError) error = NULL;
  GhNip29Group *group = gh_nip29_group_new(room->key, key, &error);
  if (!group) {
    g_warning("Groundhog ignored a malformed relay key: %s", error->message);
    return;
  }
  g_clear_pointer(&room->group, gh_nip29_group_free);
  room->group = group;
  g_free(room->relay_pubkey);
  room->relay_pubkey = g_strdup(key);
  g_clear_pointer(&room->buzz_roles, g_hash_table_unref);
  for (guint i = 0; i < SNAPSHOTS; i++)
    g_clear_pointer(&room->snapshots[i], g_free);
  room_set_key_state(room, GH_NIP29_RELAY_KEY_PINNED);
  room_sync_metadata(room);
  room_save(room);
  g_signal_emit(room, room_signals[ROOM_SIGNAL_GROUP_CHANGED], 0);
}

typedef enum { ADMIT_NO_KEY, ADMIT_DONE, ADMIT_FOREIGN } AdmitOutcome;

/* One relay-signed 39000-39003 for room (already validated as signed JSON). */
static void
managed_permissions(GhNip29Room *room, NostrEvent *event)
{
  if (!room->buzz_managed)
    return;
  if (nostr_event_get_kind(event) == NOSTR_KIND_SIMPLE_GROUP_METADATA) {
    GhBuzzChannel channel = {0};
    if (gh_buzz_wire_channel(event, &channel)) {
      room->buzz_archived = channel.archived;
      room->buzz_workflow = g_str_equal(channel.type, "workflow");
      room->buzz_forum = g_str_equal(channel.type, "forum");
      room->buzz_stream = g_str_equal(channel.type, "stream");
    } else {
      room->buzz_workflow = FALSE;
      room->buzz_forum = room->buzz_stream = FALSE;
    }
  } else if (nostr_event_get_kind(event) == NOSTR_KIND_SIMPLE_GROUP_MEMBERS) {
    NostrTags *tags = nostr_event_get_tags(event);
    g_clear_pointer(&room->buzz_roles, g_hash_table_unref);
    room->buzz_roles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    room->buzz_guest = FALSE;
    for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
      NostrTag *tag = nostr_tags_get(tags, i);
      gsize n = nostr_tag_size(tag);
      const gchar *pubkey = n >= 2 ? nostr_tag_get_value(tag) : NULL;
      if (!pubkey || !gh_nip29_is_hex64(pubkey) || g_strcmp0(nostr_tag_get_key(tag), "p"))
        continue;
      const gchar *role = n >= 4 ? nostr_tag_get(tag, 3) : NULL;
      const gchar *const known[] = { "owner", "admin", "member", "guest", "bot" };
      const gchar *canonical = NULL;
      for (guint j = 0; j < G_N_ELEMENTS(known); j++)
        if (g_strcmp0(role, known[j]) == 0)
          canonical = known[j];
      g_autofree gchar *key = g_ascii_strdown(pubkey, -1);
      if (g_strcmp0(key, room->service->account) == 0 && n >= 3)
        room->buzz_guest |= g_strcmp0(nostr_tag_get(tag, n >= 4 ? 3 : 2), "guest") == 0;
      if (g_hash_table_contains(room->buzz_roles, key) &&
          g_strcmp0(g_hash_table_lookup(room->buzz_roles, key), canonical))
        canonical = NULL; /* conflicting evidence never elevates */
      g_hash_table_replace(room->buzz_roles, g_steal_pointer(&key), (gpointer)canonical);
    }
  }
  gboolean read_only = room->buzz_archived || room->buzz_guest;
  if (read_only != room->buzz_read_only) {
    room->buzz_read_only = read_only;
    room_notify(room, ROOM_PROP_BUZZ_READ_ONLY);
  }
}

static AdmitOutcome
room_admit_snapshot(GhNip29Room *room, NostrEvent *event, const gchar *json)
{
  gint slot = nostr_event_get_kind(event) - NOSTR_KIND_SIMPLE_GROUP_METADATA;
  if (slot < 0 || slot >= SNAPSHOTS)
    return ADMIT_DONE;
  gint64 created_at = nostr_event_get_created_at(event);
  if (!room->group) {
    /* Held back until the relay's key says who may sign group state. */
    if (!room->held[slot] || created_at >= room->held_at[slot]) {
      g_free(room->held[slot]);
      room->held[slot] = g_strdup(json);
      room->held_at[slot] = created_at;
    }
    return ADMIT_NO_KEY;
  }
  GhNip29Admission admission = gh_nip29_group_admit_at(room->group, event,
                                                       now_unix(room->service));
  switch (admission) {
  case GH_NIP29_ADMISSION_ACCEPTED:
    managed_permissions(room, event);
    g_free(room->snapshots[slot]);
    room->snapshots[slot] = g_strdup(json);
    room_sync_metadata(room);
    if (!room->batch && slot == NOSTR_KIND_SIMPLE_GROUP_MEMBERS - NOSTR_KIND_SIMPLE_GROUP_METADATA)
      room_membership_from_members(room, created_at);
    room_save(room);
    if (room->buzz_access && room->service->outbox &&
        (nostr_event_get_kind(event) == NOSTR_KIND_SIMPLE_GROUP_METADATA ||
         nostr_event_get_kind(event) == NOSTR_KIND_SIMPLE_GROUP_MEMBERS))
      gh_nip29_outbox_access_changed(room->service->outbox, room_relay(room));
    g_signal_emit(room, room_signals[ROOM_SIGNAL_GROUP_CHANGED], 0);
    return ADMIT_DONE;
  case GH_NIP29_ADMISSION_WRONG_AUTHOR:
    /* Perhaps the relay's key rotated: held until the key is fetched again. */
    g_free(room->held[slot]);
    room->held[slot] = g_strdup(json);
    room->held_at[slot] = created_at;
    return ADMIT_FOREIGN;
  default:
    g_debug("Groundhog ignored a group snapshot: %s", gh_nip29_admission_to_string(admission));
    return ADMIT_DONE;
  }
}

static void
room_admit_held(GhNip29Room *room)
{
  for (guint i = 0; i < SNAPSHOTS && room->group; i++) {
    g_autofree gchar *json = g_steal_pointer(&room->held[i]);
    room->held_at[i] = 0;
    if (!json)
      continue;
    NostrEvent *event = nostr_event_new();
    if (nostr_event_deserialize_signed(event, json, NULL) == NOSTR_EVENT_VALIDATION_OK &&
        room_admit_snapshot(room, event, json) == ADMIT_FOREIGN) {
      /* Signed by another key than the one just fetched: dropped. */
      g_clear_pointer(&room->held[i], g_free);
    }
    nostr_event_free(event);
  }
}

/* ---- Membership evidence ------------------------------------------------------------- */

/* Relay-dated evidence (9000, 9001, a 39002 listing the account) counts when
 * it is newer than the evidence already applied ("the latest of either"
 * decides) and not older than the account's current request, measured on
 * the local clock with the same skew allowance as snapshots: a relay clock
 * that runs somewhat behind still admits the account, while the 9000 of an
 * earlier membership does not. */
static gboolean
evidence_current(GhNip29Room *room, gint64 at)
{
  gint64 since = MAX(room->joined_at, room->left_at) - GH_NIP29_MAX_FUTURE_SKEW_SECONDS;
  return at > room->evidence_at && at >= since;
}

/* A 39002 that lists the account admits it; one that does not list it says
 * nothing (it may be partial). */
static void
room_membership_from_members(GhNip29Room *room, gint64 at)
{
  GhNip29Service *self = room->service;
  if (!self || gh_nip29_group_lookup_member(room->group, self->account) !=
                 GH_NIP29_MEMBERSHIP_LISTED)
    return;
  switch (room->join) {
  case GH_NIP29_JOIN_REQUESTING:
  case GH_NIP29_JOIN_PENDING:
  case GH_NIP29_JOIN_NOT_SENT:
  case GH_NIP29_JOIN_DENIED:
  case GH_NIP29_JOIN_CLOSED:
    if (evidence_current(room, at))
      room_set_join(room, GH_NIP29_JOIN_MEMBER, at, NULL);
    break;
  default:
    break;
  }
}

/* Whether author may speak for the group: its relay key, or an admin listed
 * in the relay-signed 39001. */
static gboolean
room_trusts(GhNip29Room *room, const gchar *author)
{
  if (!room->group)
    return FALSE;
  if (g_strcmp0(author, room->relay_pubkey) == 0)
    return TRUE;
  g_auto(GStrv) roles = gh_nip29_group_dup_admin_roles(room->group, author);
  return roles != NULL;
}

/* A 9000/9001 naming the account, signed by the relay or a listed admin. */
static void
room_membership_event(GhNip29Room *room, NostrEvent *event)
{
  GhNip29Service *self = room->service;
  if (!room_trusts(room, nostr_event_get_pubkey(event)) ||
      g_strcmp0(first_tag_value(event, "p"), self->account) != 0)
    return;
  gint64 at = nostr_event_get_created_at(event);
  if (!evidence_current(room, at))
    return; /* older than what the state already rests on */
  if (nostr_event_get_kind(event) == NOSTR_KIND_SIMPLE_GROUP_ADD_USER) {
    if (room->join != GH_NIP29_JOIN_LEAVING)
      room_set_join(room, GH_NIP29_JOIN_MEMBER, at, NULL);
  } else if (room->join == GH_NIP29_JOIN_LEAVING || room->join == GH_NIP29_JOIN_LEFT) {
    room_set_join(room, GH_NIP29_JOIN_LEFT, at, NULL);
  } else if (join_subscribed(room->join)) {
    room_set_join(room, GH_NIP29_JOIN_REMOVED, at, nostr_event_get_content(event));
  }
}

/* An event of the group was deleted (a 9005 the relay accepted): it leaves
 * the timeline ring (the relay would refuse a `previous` citing it), the
 * room and the stored history. */
static void
room_forget_event(GhNip29Room *room, const gchar *event_id)
{
  GhNip29Service *self = room->service;
  if (!gh_nip29_is_hex64(event_id))
    return;
  if (gh_nip29_timeline_remove(room->timeline, event_id))
    room_save(room);
  gh_conversation_store_remove_message(self->conversations, event_id);
  g_autoptr(GError) error = NULL;
  if (self->store && !gh_store_nip29_delete_message(self->store, room->room_id, event_id, &error))
    g_warning("Groundhog could not delete a removed group message: %s", error->message);
}

static void
room_deletion_event(GhNip29Room *room, NostrEvent *event)
{
  if (!room_trusts(room, nostr_event_get_pubkey(event)))
    return;
  NostrTags *tags = nostr_event_get_tags(event);
  for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
    NostrTag *tag = nostr_tags_get(tags, i);
    if (nostr_tag_size(tag) >= 2 && g_strcmp0(nostr_tag_get(tag, 0), "e") == 0)
      room_forget_event(room, nostr_tag_get(tag, 1));
  }
}

/* ---- Relay subscriptions ---------------------------------------------------------------- */

static void
relay_free(gpointer data)
{
  Relay *relay = data;
  relay_close(relay);
  if (relay->key_fetch) {
    g_cancellable_cancel(relay->key_fetch);
    g_clear_object(&relay->key_fetch);
  }
  if (relay->key_retry && relay->service)
    gh_clock_source_remove(relay->service->clock, relay->key_retry);
  g_clear_handle_id(&relay->batch_idle, g_source_remove);
  g_clear_pointer(&relay->batches, g_ptr_array_unref);
  g_clear_pointer(&relay->batch_rooms, g_ptr_array_unref);
  g_queue_clear_full(&relay->forum_pending, g_free);
  g_free(relay->url);
  g_free(relay->key);
  if (!relay->parent)
    g_weak_ref_clear(&relay->admin_workspace);
  g_free(relay);
}

static Relay *
relay_get(GhNip29Service *self, const gchar *url)
{
  Relay *relay = g_hash_table_lookup(self->relays, url);
  if (relay)
    return relay;
  relay = g_new0(Relay, 1);
  g_weak_ref_init(&relay->admin_workspace, NULL);
  relay->service = self;
  relay->url = g_strdup(url);
  relay->key_state = GH_NIP29_RELAY_KEY_UNKNOWN;
  g_hash_table_insert(self->relays, relay->url, relay);
  return relay;
}

/* The relay's rooms that read it now (room_reads()). */
static GPtrArray *
relay_rooms(Relay *relay)
{
  GPtrArray *rooms = g_ptr_array_new();
  GhNip29Service *self = relay->service;
  GPtrArray *source = relay->batch_rooms ? relay->batch_rooms : self->rooms;
  if (relay->managed && !relay->batch_rooms)
    return rooms;
  for (guint i = 0; i < source->len; i++) {
    GhNip29Room *room = g_ptr_array_index(source, i);
    if (room_reads(room) && g_str_equal(room_relay(room), relay->url))
      g_ptr_array_add(rooms, room);
  }
  return rooms;
}

/* The room an event of group_id is for: one that reads its state, or with
 * everything, one that is (about to be) in the group. */
static GhNip29Room *
relay_room(Relay *relay, const gchar *group_id, gboolean state_only)
{
  if (!group_id)
    return NULL;
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(relay->url, group_id, NULL);
  GhNip29Room *room = key ? g_hash_table_lookup(relay->service->by_key, key) : NULL;
  if (!room || room->hydration || (relay->managed && (!room->buzz_access || room->batch != relay)))
    return NULL;
  return (state_only ? room_reads(room) : join_subscribed(room->join)) ? room : NULL;
}

static NostrFilters *
relay_filters(Relay *relay, GPtrArray *rooms)
{
  GhNip29Service *self = relay->service;
  NostrFilters *filters = nostr_filters_new();
  g_autoptr(GPtrArray) ids = g_ptr_array_new();
  for (guint i = 0; i < rooms->len; i++)
    g_ptr_array_add(ids, (gpointer)room_group_id(g_ptr_array_index(rooms, i)));
  g_ptr_array_add(ids, NULL);
  const gchar *const *groups = (const gchar *const *)ids->pdata;

  /* The relay-signed group state of every group, also of one whose refusal
   * awaits it (room_reads()); the rest only for the groups the account is
   * (about to be) in. */
  NostrFilter *meta = nostr_filter_new();
  int meta_kinds[] = { NOSTR_KIND_SIMPLE_GROUP_METADATA, NOSTR_KIND_SIMPLE_GROUP_ADMINS,
                       NOSTR_KIND_SIMPLE_GROUP_MEMBERS, NOSTR_KIND_SIMPLE_GROUP_ROLES };
  nostr_filter_set_kinds(meta, meta_kinds, relay->managed ? 3 : G_N_ELEMENTS(meta_kinds));
  /* libnostr keeps a "#d": [a, b] filter as one ["d", value] entry each. */
  for (guint i = 0; groups[i]; i++)
    nostr_filter_tags_append(meta, "d", groups[i], NULL);
  nostr_filters_add(filters, meta);
  nostr_filter_free(meta);
  g_autoptr(GPtrArray) joined = g_ptr_array_new();
  for (guint i = 0; i < rooms->len; i++)
    if (join_subscribed(((GhNip29Room *)g_ptr_array_index(rooms, i))->join))
      g_ptr_array_add(joined, g_ptr_array_index(rooms, i));
  if (joined->len == 0)
    return filters;
  rooms = joined;

  /* Each group's messages, from its own cursor. */
  int buzz_message_kinds[] = { NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE, GH_BUZZ_KIND_RICH,
                              GH_BUZZ_KIND_FORUM_POST, GH_BUZZ_KIND_FORUM_COMMENT };
  int message_kinds[] = { NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE,
                          NOSTR_KIND_SIMPLE_GROUP_THREADED_REPLY,
                          NOSTR_KIND_SIMPLE_GROUP_THREAD, NOSTR_KIND_SIMPLE_GROUP_REPLY };
  for (guint i = 0; i < rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(rooms, i);
    NostrFilter *messages = nostr_filter_new();
    if (relay->managed)
      nostr_filter_set_kinds(messages, buzz_message_kinds,
                            room->buzz_forum ? G_N_ELEMENTS(buzz_message_kinds) : room->buzz_stream ? 3 : 2);
    else
      nostr_filter_set_kinds(messages, message_kinds, G_N_ELEMENTS(message_kinds));
    nostr_filter_tags_append(messages, "h", room_group_id(room), NULL);
    if (room->cursor > 0)
      nostr_filter_set_since_i64(messages, MAX(room->cursor - GH_NIP29_SERVICE_CURSOR_OVERLAP, 1));
    /* A first read must be paged too. A filter-owned limit exempts it from
     * GhRelayScope's until/limit paging, leaving only the newest messages. */
    nostr_filters_add(filters, messages);
    nostr_filter_free(messages);

    {
      /* Reactions and author deletions cannot use the chat cursor: a group
       * may have old reactions that predate its latest message. Deletions
       * also delete messages (groundhog/deletion), reactions or not. */
      int reaction_kinds[] = { NOSTR_KIND_DELETION, NOSTR_KIND_REACTION };
      int buzz_aux_kinds[] = { NOSTR_KIND_DELETION, NOSTR_KIND_REACTION,
                              GH_BUZZ_KIND_EDIT, GH_BUZZ_KIND_SYSTEM, GH_BUZZ_KIND_FORUM_VOTE };
      NostrFilter *reactions = nostr_filter_new();
      if (relay->managed)
        nostr_filter_set_kinds(reactions, buzz_aux_kinds,
                              G_N_ELEMENTS(buzz_aux_kinds) - !room->buzz_forum);
      else
        nostr_filter_set_kinds(reactions, reaction_kinds,
                               relay->service->reactions ? G_N_ELEMENTS(reaction_kinds) : 1);
      nostr_filter_tags_append(reactions, "h", room_group_id(room), NULL);
      if (room->reaction_cursor > 0)
        nostr_filter_set_since_i64(reactions,
          MAX(room->reaction_cursor - GH_NIP29_SERVICE_CURSOR_OVERLAP, 1));
      nostr_filters_add(filters, reactions);
      nostr_filter_free(reactions);
    }
  }

  /* Deletions (9005), so deleted events leave the rooms and the timeline:
   * from the oldest cursor, or the newest ones the first time. */
  NostrFilter *deletions = nostr_filter_new();
  int deletion_kind[] = { NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT };
  nostr_filter_set_kinds(deletions, deletion_kind, 1);
  gint64 oldest = G_MAXINT64;
  for (guint i = 0; i < rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(rooms, i);
    nostr_filter_tags_append(deletions, "h", room_group_id(room), NULL);
    oldest = MIN(oldest, room->cursor);
  }
  if (oldest > 0 && oldest != G_MAXINT64)
    nostr_filter_set_since_i64(deletions, MAX(oldest - GH_NIP29_SERVICE_CURSOR_OVERLAP, 1));
  else
    nostr_filter_set_limit(deletions, GH_NIP29_SERVICE_INITIAL_HISTORY);
  nostr_filters_add(filters, deletions);
  nostr_filter_free(deletions);

  /* The moderation events that say whether the account is in. */
  NostrFilter *mine = nostr_filter_new();
  int mine_kinds[] = { NOSTR_KIND_SIMPLE_GROUP_ADD_USER, NOSTR_KIND_SIMPLE_GROUP_REMOVE_USER };
  nostr_filter_set_kinds(mine, mine_kinds, G_N_ELEMENTS(mine_kinds));
  for (guint i = 0; i < rooms->len; i++)
    nostr_filter_tags_append(mine, "h", room_group_id(g_ptr_array_index(rooms, i)), NULL);
  nostr_filter_tags_append(mine, "p", self->account, NULL);
  if (!relay->managed)
    nostr_filters_add(filters, mine);
  nostr_filter_free(mine);
  return filters;
}

static void on_scope_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data);

static void
relay_close(Relay *relay)
{
  relay->batch_syncing = FALSE;
  if (relay->delivery) {
    relay->delivery->relay = NULL;
    g_cancellable_cancel(relay->delivery->cancellable);
    g_clear_pointer(&relay->delivery, live_delivery_unref);
  }
  GhRelayScope *scope = g_steal_pointer(&relay->scope);
  if (scope) {
    gh_relay_scope_cancel(scope);
    gh_relay_scope_unref(scope);
  }
}

/* One live REQ for the relay's subscribed groups, on a fresh connection;
 * none when it has none or the service does not run. */
static void
relay_resubscribe(Relay *relay)
{
  GhNip29Service *self = relay->service;
  relay_close(relay);
  if (relay->managed && !relay->batch_rooms) {
    for (guint i = 0; relay->batches && i < relay->batches->len; i++)
      batch_schedule(g_ptr_array_index(relay->batches, i));
    return;
  }
  /* A group the account is no longer in is not read any more. */
  for (guint i = 0; i < self->rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(self->rooms, i);
    if (!join_subscribed(room->join) && g_str_equal(room_relay(room), relay->url))
      room_set_read(room, GH_NIP29_READ_IDLE, NULL);
  }
  g_autoptr(GPtrArray) rooms = relay_rooms(relay);
  if (rooms->len == 0 || !running(self) ||
      (relay->managed && relay->generation != self->generation)) {
    for (guint i = 0; i < rooms->len; i++)
      room_set_read(g_ptr_array_index(rooms, i), GH_NIP29_READ_IDLE, NULL);
    return;
  }
  relay_ensure_key(relay, FALSE);
  NostrFilters *filters = relay_filters(relay, rooms);
  GhRelayScope *scope = self->custom_scope
    ? gh_relay_scope_new_with_transport(self->generation, filters, &self->scope_transport,
                                        self->scope_data, on_scope_update, relay)
    : gh_relay_scope_new(self->generation, filters, on_scope_update, relay);
  g_autofree gchar *isolation = gh_relay_group_isolation(self->account, relay->url);
  gh_relay_scope_set_isolation(scope, isolation);
  if (self->custom_scope && self->has_scope_auth)
    gh_relay_scope_set_auth_transport(scope, &self->scope_auth);
  /* Past the relay's result cap (nostrc-cpwf, nostrc-x055). */
  gh_relay_scope_set_backfill_paging(scope, relay->managed ? relay->page_limit : GH_NIP29_SERVICE_PAGE_LIMIT,
                                     GH_NIP29_SERVICE_MAX_PAGES);
  g_autoptr(GError) error = NULL;
  if (!gh_relay_scope_add_url(scope, relay->url, &error)) {
    g_warning("Groundhog cannot read a group relay: %s", error->message);
    gh_relay_scope_unref(scope);
    for (guint i = 0; i < rooms->len; i++)
      room_set_read(g_ptr_array_index(rooms, i), GH_NIP29_READ_REFUSED, error->message);
    return;
  }
  /* §4.3/§4.4: a group relay may ask the account to sign in (on challenge). */
  if (relay->managed) {
    gh_relay_scope_require_authenticated_events(scope);
    gh_relay_scope_set_url_address_user_selected(scope, relay->url, TRUE, NULL);
  }
  if (!gh_auth_policy_apply_scope(self->policy, scope,
                                  relay->managed ? gh_buzz_workspace_auth_purpose() : GH_AUTH_PURPOSE_GROUP,
                                  relay->url,
                                  &error)) {
    g_debug("Groundhog will not sign in to a group relay: %s", error->message);
    g_clear_error(&error);
  }
  relay->scope = scope;
  for (guint i = 0; i < rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(rooms, i);
    if (!join_subscribed(room->join))
      continue; /* only its state is asked: nothing is read (IDLE) */
    /* A new REQ, from the committed cursor: nothing of it is stored yet. */
    room->sync_cursor = 0;
    room->sync_failed = FALSE;
    room->reaction_sync_cursor = 0;
    room->reaction_sync_failed = FALSE;
    room_set_read(room, GH_NIP29_READ_SYNCING, NULL);
  }
  relay->batch_syncing = relay->managed;
  gh_relay_scope_start(scope);
}

static gboolean
start_batches(gpointer data)
{
  Relay *relay = data;
  relay->batch_idle = 0;
  if (!relay->epoch || relay->generation != relay->service->generation ||
      !running(relay->service))
    return G_SOURCE_REMOVE;
  guint syncing = 0;
  for (guint i = 0; i < relay->batches->len; i++)
    syncing += ((Relay *)g_ptr_array_index(relay->batches, i))->batch_syncing;
  for (guint i = 0; i < relay->batches->len && syncing < 2; i++) {
    Relay *batch = g_ptr_array_index(relay->batches, i);
    if (batch->batch_pending) {
      batch->batch_pending = FALSE;
      relay_resubscribe(batch);
      syncing += batch->batch_syncing;
    }
  }
  return G_SOURCE_REMOVE;
}

static void
batch_schedule(Relay *batch)
{
  Relay *relay = batch->parent;
  relay_close(batch);
  batch->batch_pending = TRUE;
  if (!relay->batch_idle && relay->epoch)
    relay->batch_idle = g_idle_add(start_batches, relay);
}

/* ---- Relay keys ----------------------------------------------------------------------- */

static gboolean
key_retry_fired(gpointer data)
{
  Relay *relay = data;
  relay->key_retry = 0;
  relay_ensure_key(relay, FALSE);
  return G_SOURCE_REMOVE;
}

typedef struct {
  GhNip29Service *service;
  gchar *url;
  GCancellable *cancellable;
} KeyCall;

static void
on_relay_key(GObject *source, GAsyncResult *result, gpointer data)
{
  KeyCall *call = data;
  (void)source;
  g_autoptr(GError) error = NULL;
  GhNip29Service *self = call->service;
  g_autoptr(GhNip11Document) document = gh_nip11_fetch_relay_key_document_finish(result, &error);
  const gchar *key = document ? gh_nip11_document_get_self(document) : NULL;
  Relay *relay = g_cancellable_is_cancelled(call->cancellable)
                   ? NULL : g_hash_table_lookup(self->relays, call->url);
  if (relay && relay->key_fetch == call->cancellable) {
    g_clear_object(&relay->key_fetch);
    g_autofree gchar *lower = key ? g_ascii_strdown(key, -1) : NULL;
    g_autoptr(GPtrArray) rooms = g_ptr_array_new();
    for (guint i = 0; i < self->rooms->len; i++) {
      GhNip29Room *room = g_ptr_array_index(self->rooms, i);
      if (g_str_equal(room_relay(room), relay->url))
        g_ptr_array_add(rooms, g_object_ref(room));
    }
    if (lower && gh_nip29_is_hex64(lower)) {
      /* Role capabilities from the same relay-served document, in place
       * before the held group state (and the admins) reach the rooms. */
      GhNip29RolePolicy *learned =
        gh_nip29_role_policy_new_for_software(gh_nip11_document_get_software(document));
      if (learned)
        g_hash_table_replace(self->learned_policies, g_strdup(relay->url), learned);
      else
        g_hash_table_remove(self->learned_policies, relay->url);
      g_free(relay->key);
      relay->key = g_steal_pointer(&lower);
      relay->key_state = GH_NIP29_RELAY_KEY_PINNED;
      for (guint i = 0; i < rooms->len; i++) {
        GhNip29Room *room = g_ptr_array_index(rooms, i);
        room_set_relay_key(room, relay->key);
        room_admit_held(room);
      }
    } else {
      g_message("Groundhog cannot verify a group relay's state: %s",
                error ? error->message : "no key");
      relay->key_state = GH_NIP29_RELAY_KEY_UNAVAILABLE;
      for (guint i = 0; i < rooms->len; i++) {
        GhNip29Room *room = g_ptr_array_index(rooms, i);
        if (!room->group)
          room_set_key_state(room, GH_NIP29_RELAY_KEY_UNAVAILABLE);
      }
      /* A ws:// relay's document is never fetched (no plaintext): asking
       * again cannot help. */
      if (!relay->key_retry && !g_error_matches(error, GH_NIP11_ERROR, GH_NIP11_ERROR_PLAINTEXT))
        relay->key_retry = gh_clock_timeout_add(self->clock, KEY_RETRY_S * 1000, key_retry_fired,
                                                relay, NULL);
    }
    g_ptr_array_set_free_func(rooms, g_object_unref);
  }
  g_object_unref(call->cancellable);
  g_object_unref(call->service);
  g_free(call->url);
  g_free(call);
}

/* Fetches the relay's NIP-11 key when a room lacks one (or, forced, once per
 * session after a snapshot signed by another key). */
static void
relay_ensure_key(Relay *relay, gboolean force)
{
  if (relay->managed)
    return;
  GhNip29Service *self = relay->service;
  if (relay->key_fetch || !running(self))
    return;
  gboolean needed = force;
  for (guint i = 0; i < self->rooms->len && !needed; i++) {
    GhNip29Room *room = g_ptr_array_index(self->rooms, i);
    needed = room_reads(room) && !room->group && g_str_equal(room_relay(room), relay->url);
  }
  if (!needed)
    return;
  if (relay->key && !force) {
    /* Pinned by another room of this relay (this session or before). */
    for (guint i = 0; i < self->rooms->len; i++) {
      GhNip29Room *room = g_ptr_array_index(self->rooms, i);
      if (g_str_equal(room_relay(room), relay->url) && !room->group) {
        room_set_relay_key(room, relay->key);
        room_admit_held(room);
      }
    }
    return;
  }
  if (relay->key_retry) {
    gh_clock_source_remove(self->clock, relay->key_retry);
    relay->key_retry = 0;
  }
  if (!gh_relay_deny_policy_check(self->generation, relay->url, FALSE, NULL)) { relay->key_state = GH_NIP29_RELAY_KEY_UNAVAILABLE; g_message("Groundhog NIP-11: %s", GH_RELAY_DENY_MESSAGE); return; }
  KeyCall *call = g_new0(KeyCall, 1);
  call->service = g_object_ref(self);
  call->url = g_strdup(relay->url);
  call->cancellable = g_cancellable_new();
  relay->key_fetch = g_object_ref(call->cancellable);
  gh_nip11_fetch_relay_key_async(self->http, relay->url, call->cancellable, on_relay_key, call);
}

/* ---- Relay events ---------------------------------------------------------------------- */

/* The sync cursor after a message was dealt with for good (stored, a
 * duplicate, hidden, or unusable). The cursor is the since of the next REQ,
 * so it may only pass what is durably stored with nothing missing before
 * it: a backfill event only raises this REQ's pending cursor, committed at
 * EOSE (on_scope_update); a live one (after EOSE) moves it at once. Once an
 * admission of this REQ failed it moves no more, and the next REQ asks again
 * from where it was (W15 review non-blocking #1). */
static void
room_advance_cursor(GhNip29Room *room, gint64 created_at, gboolean backfill)
{
  GhNip29Service *self = room->service;
  gint64 bounded = MIN(created_at, now_unix(self) + GH_NIP29_MAX_FUTURE_SKEW_SECONDS);
  if (room->sync_failed)
    return;
  if (backfill) {
    room->sync_cursor = MAX(room->sync_cursor, bounded);
  } else if (bounded > room->cursor) {
    room->cursor = bounded;
    room_save(room);
  }
}

static void
room_advance_reaction_cursor(GhNip29Room *room, gint64 created_at, gboolean backfill)
{
  gint64 bounded = MIN(created_at, now_unix(room->service) + GH_NIP29_MAX_FUTURE_SKEW_SECONDS);
  if (room->reaction_sync_failed)
    return;
  if (backfill)
    room->reaction_sync_cursor = MAX(room->reaction_sync_cursor, bounded);
  else if (bounded > room->reaction_cursor) {
    room->reaction_cursor = bounded;
    room_save(room);
  }
}

static const gchar *
workflow_pin_for_room(const gchar *room_id, gpointer data)
{
  GhNip29Service *self = data;
  GhNip29Room *room = g_hash_table_lookup(self->by_room_id, room_id);
  return room && room->buzz_managed && room->buzz_access && room->buzz_workflow
    ? room->relay_pubkey : NULL;
}

static GhMessage *
decode_room_message(const gchar *account, const gchar *relay, const gchar *room_id,
                    const gchar *pin, gboolean managed, gboolean forum, gboolean stream,
                    gint64 now, const gchar *json, const gchar *verified_id, GError **error)
{
  GhMessage *message;
  if (verified_id)
    message = gh_message_new_from_verified_group_event(account, relay,
      json, verified_id, managed, pin, error);
  else if (managed)
    message = gh_message_new_from_managed_buzz_event(account, relay,
      json, pin, error);
  else
    message = gh_message_new_from_nip29_event(account, relay, json, error);
  if (!managed)
    return message;
  gint kind = message ? gh_message_get_kind(message) : 0;
  gboolean forum_message = kind == GH_BUZZ_KIND_FORUM_POST || kind == GH_BUZZ_KIND_FORUM_COMMENT;
  if (message && (g_strcmp0(gh_message_get_room_id(message), room_id) != 0 ||
      (forum_message && (gh_message_get_created_at(message) >
         now + GH_NIP29_MAX_FUTURE_SKEW_SECONDS ||
       (!forum && (kind == GH_BUZZ_KIND_FORUM_COMMENT || !stream)))))) {
    g_clear_object(&message);
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Group message has the wrong scope");
  }
  return message;
}

static GhMessage *
room_new_message_with_id(GhNip29Room *room, const gchar *json, const gchar *verified_id,
                         GError **error)
{
  const gchar *pin = room->buzz_managed
    ? workflow_pin_for_room(room->room_id, room->service) : NULL;
  return decode_room_message(room->service->account, room_relay(room), room->room_id, pin,
    room->buzz_managed, room->buzz_forum, room->buzz_stream, now_unix(room->service),
    json, verified_id, error);
}

static GhMessage *
room_new_message(GhNip29Room *room, const gchar *json, GError **error)
{
  return room_new_message_with_id(room, json, NULL, error);
}

GhMessage *
gh_nip29_room_decode_search_event(GhNip29Room *room, const gchar *json)
{
  if (!room->service || !room->buzz_managed || !room->buzz_access)
    return NULL;
  g_autoptr(GhMessage) hit = room_new_message(room, json, NULL);
  if (!hit || !gh_message_is_signed(hit) ||
      g_strcmp0(gh_message_get_room_id(hit), room->room_id) != 0)
    return NULL;
  return g_steal_pointer(&hit);
}

typedef struct {
  guint64 generation, admission;
  gint64 id, now;
  gboolean forum, stream;
  gchar *account, *relay, *channel, *key, *pin;
  GPtrArray *wires, *projected;
  GTask *task;
} SearchProjection;

static void
search_projection_free(gpointer data)
{
  SearchProjection *read = data;
  g_object_unref(read->task);
  g_ptr_array_unref(read->wires);
  g_clear_pointer(&read->projected, g_ptr_array_unref);
  g_free(read->account);
  g_free(read->relay);
  g_free(read->channel);
  g_free(read->key);
  g_free(read->pin);
  g_free(read);
}

static gboolean
read_search_projection(GhStore *store, gpointer data, GError **error)
{
  SearchProjection *read = data;
  GCancellable *cancel = g_task_get_cancellable(read->task);
  read->projected = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = 0; i < read->wires->len; i++) {
    if (g_cancellable_set_error_if_cancelled(cancel, error))
      return FALSE;
    g_autoptr(GhMessage) hit = decode_room_message(read->account, read->relay, read->key,
      read->pin, TRUE, read->forum, read->stream, read->now, read->wires->pdata[i], NULL, NULL);
    if (!hit || !gh_message_is_signed(hit))
      continue;
    const gchar *id = gh_message_get_rumor_id(hit);
    gboolean deleted = FALSE;
    if (!gh_store_buzz_has_tombstone(store, read->id, id, &deleted, error) ||
        (!deleted && !gh_buzz_edit_pending_deletion(store, read->id, read->channel,
                              id, gh_message_get_sender(hit), &deleted, error)))
      return FALSE;
    if (deleted)
      continue;
    g_autoptr(GError) lookup_error = NULL;
    g_autoptr(GhStoreNip29BuzzMessage) row =
      gh_store_nip29_get_buzz_message(store, read->id, id, &lookup_error);
    if (lookup_error) {
      g_propagate_error(error, g_steal_pointer(&lookup_error));
      return FALSE;
    }
    if (row && row->hidden)
      continue;
    if (row && !row->body)
      gh_message_set_buzz_edit_unavailable(hit, TRUE);
    else if (!gh_buzz_edit_restore(store, read->id, hit, error))
      return FALSE;
    g_ptr_array_add(read->projected, g_steal_pointer(&hit));
  }
  return TRUE;
}

static void
search_projection_done(gpointer data, const GError *error)
{
  SearchProjection *read = data;
  GhNip29Room *room = g_task_get_source_object(read->task);
  if (g_task_return_error_if_cancelled(read->task))
    return;
  if (!room->service || !room->buzz_access || room->service->generation != read->generation ||
      room->admission_generation != read->admission) {
    g_task_return_new_error(read->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Group access changed");
  } else if (error) {
    g_task_return_error(read->task, g_error_copy(error));
  } else {
    /* The policy may have changed while storage was being read. This
     * classifier uses the current in-memory policy, without SQLite. */
    for (guint i = read->projected->len; i > 0; i--) {
      GhMessageDisposition disposition;
      if (!gh_conversation_store_classify(room->service->conversations, read->projected->pdata[i - 1],
                                          &disposition, NULL) ||
          disposition != GH_MESSAGE_INCLUDE)
        g_ptr_array_remove_index(read->projected, i - 1);
    }
    g_task_return_pointer(read->task, g_steal_pointer(&read->projected),
                          (GDestroyNotify)g_ptr_array_unref);
  }
}

void
gh_nip29_room_project_search_hits_async(GhNip29Room *room, GPtrArray *hits, GCancellable *cancel,
                                        GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(room, cancel, callback, data);
  g_task_set_source_tag(task, gh_nip29_room_project_search_hits_async);
  GhNip29Service *self = room->service;
  if (!self || !room->buzz_managed || !room->buzz_access) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Group access changed");
    return;
  }
  SearchProjection *read = g_new0(SearchProjection, 1);
  read->task = g_steal_pointer(&task);
  read->generation = self->generation;
  read->admission = room->admission_generation;
  read->id = room->conversation_id;
  read->now = now_unix(self);
  read->forum = room->buzz_forum;
  read->stream = room->buzz_stream;
  read->account = g_strdup(self->account);
  read->relay = g_strdup(room_relay(room));
  read->channel = g_strdup(room_group_id(room));
  read->key = g_strdup(room->room_id);
  read->pin = g_strdup(workflow_pin_for_room(room->room_id, self));
  read->wires = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; i < hits->len; i++)
    g_ptr_array_add(read->wires, g_strdup(gh_message_get_rumor_json(hits->pdata[i])));
  if (gh_store_has_worker(self->store)) {
    gh_store_submit_read(self->store, read_search_projection, search_projection_done,
                         read, search_projection_free);
  } else {
    g_autoptr(GError) error = NULL;
    if (!read_search_projection(self->store, read, &error) && !error)
      g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not read search results");
    search_projection_done(read, error);
    search_projection_free(read);
  }
}

GPtrArray *
gh_nip29_room_project_search_hits_finish(GhNip29Room *room, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, room) &&
    g_async_result_is_tagged(result, gh_nip29_room_project_search_hits_async), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

static GhBuzzForumScope
forum_scope(GhNip29Room *room)
{
  return (GhBuzzForumScope){ room->service->store, room->conversation_id, room_group_id(room),
    room_relay(room), room->service->account, now_unix(room->service) };
}

static GhBuzzForumBinding
forum_target(GhNip29Room *room, const gchar *id, GhMessage **message, GError **error)
{
  GhBuzzForumScope scope = forum_scope(room);
  return gh_buzz_forum_target(&scope, id, message, error);
}

static GhBuzzForumBinding
forum_comment_binding(GhNip29Room *room, GhMessage *comment, GError **error)
{
  if (gh_message_get_kind(comment) != GH_BUZZ_KIND_FORUM_COMMENT)
    return FORUM_BOUND;
  if (!room->buzz_forum)
    return FORUM_INVALID;
  GhBuzzForumScope scope = forum_scope(room);
  return gh_buzz_forum_comment_binding(&scope, comment, error);
}

static Relay *
forum_relay(GhNip29Room *room)
{
  return g_hash_table_lookup(room->service->relays, room_relay(room));
}

static void
forum_hold(GhNip29Room *room, const gchar *id, const gchar *json, gboolean history,
           gint64 received)
{
  Relay *relay = forum_relay(room);
  if (!relay || strlen(json) > 128 * 1024)
    return;
  for (GList *link = relay->forum_pending.head; link; link = link->next) {
    ForumPending *pending = link->data;
    if (g_str_equal(pending->id, id) && g_str_equal(pending->channel, room_group_id(room)))
      return;
  }
  if (relay->forum_pending.length >= 512)
    g_free(g_queue_pop_head(&relay->forum_pending));
  ForumPending *pending = g_malloc(sizeof *pending + strlen(json) + 1);
  g_strlcpy(pending->id, id, sizeof pending->id);
  g_strlcpy(pending->channel, room_group_id(room), sizeof pending->channel);
  pending->received = received ? received : now_unix(room->service);
  pending->history = history;
  memcpy(pending->json, json, strlen(json) + 1);
  g_queue_push_tail(&relay->forum_pending, pending);
}

static void forum_drain(GhNip29Room *room);
static void forum_drain_delivery(GhNip29Room *room, LiveDelivery *delivery);

typedef struct {
  GhNip29Room *room;
  LiveDelivery *delivery;
  gint64 joined_at, left_at;
  guint64 managed_epoch, generation;
  gint64 retry_received;
  gboolean backfill;
} RoomAdmission;

static guint64
room_managed_epoch(GhNip29Room *room)
{
  Relay *relay = forum_relay(room);
  return relay ? relay->epoch : 0;
}

static gboolean
room_admission_current(gpointer data)
{
  RoomAdmission *admission = data;
  GhNip29Room *room = admission->room;
  GhNip29Service *self = room->service;
  /* A replacement REQ need not revoke this room. A commit which won the race
   * with REQ cancellation may still publish into the same room binding;
   * otherwise a replay is a durable duplicate with no model entry. */
  return self && g_hash_table_lookup(self->by_room_id, room->room_id) == room &&
    room->admission_generation == admission->generation &&
    join_subscribed(room->join) && room->joined_at == admission->joined_at &&
    room->left_at == admission->left_at && (!room->buzz_managed ||
      (room->buzz_access && room_managed_epoch(room) == admission->managed_epoch));
}

static void
room_admission_free(gpointer data)
{
  RoomAdmission *admission = data;
  live_delivery_unref(admission->delivery);
  g_object_unref(admission->room);
  g_free(admission);
}

static void room_finish_admission(GhMessage *, const gchar *, GhConversationAddResult,
                                   const GError *, gpointer, gboolean, gboolean);

typedef struct {
  RoomAdmission *binding;
  GhMessage *message;
  gchar *id;
  gint64 row;
  gboolean deleted;
} HiddenAdmission;

static void
hidden_admission_free(gpointer data)
{
  HiddenAdmission *job = data;
  room_admission_free(job->binding);
  g_object_unref(job->message);
  g_free(job->id);
  g_free(job);
}

static gboolean
read_hidden_admission(GhStore *store, gpointer data, GError **error)
{
  HiddenAdmission *job = data;
  return gh_store_buzz_has_tombstone(store, job->row, job->id, &job->deleted, error);
}

static void
hidden_admission_done(gpointer data, const GError *error)
{
  HiddenAdmission *job = data;
  RoomAdmission *a = job->binding;
  LiveDelivery *delivery = a->delivery;
  gboolean delivering = delivery->delivering;
  delivery->delivering = TRUE;
  delivery->pending = FALSE;
  if (delivery->relay && room_admission_current(a)) {
    if (error)
      a->room->sync_failed = TRUE;
    else
      room_finish_admission(job->message, job->id, GH_CONVERSATION_ADD_HIDDEN, NULL, a,
                            TRUE, job->deleted);
  }
  delivery->delivering = delivering;
  drain_live_delivery(delivery);
}

static void
submit_hidden_admission(RoomAdmission *admission, GhMessage *message, const gchar *id)
{
  GhNip29Room *room = admission->room;
  HiddenAdmission *job = g_new0(HiddenAdmission, 1);
  job->binding = g_memdup2(admission, sizeof *admission);
  job->binding->room = g_object_ref(room);
  job->binding->delivery = live_delivery_ref(admission->delivery);
  job->message = g_object_ref(message);
  job->id = g_strdup(id);
  job->row = room->conversation_id;
  admission->delivery->pending = TRUE;
  gh_store_submit_read(room->service->store, read_hidden_admission, hidden_admission_done,
                       job, hidden_admission_free);
}

static void
room_live_admission_done(GhMessage *message, const gchar *id, GhConversationAddResult result,
                         const GError *error, gpointer data)
{
  RoomAdmission *admission = data;
  LiveDelivery *delivery = admission->delivery;
  gboolean delivering = delivery->delivering;
  delivery->delivering = TRUE;
  delivery->pending = FALSE;
  if (delivery->relay && room_admission_current(admission)) {
    GhNip29Room *room = admission->room;
    if (g_error_matches(error, GH_BUZZ_FORUM_ERROR, FORUM_MISSING)) {
      forum_hold(room, id, gh_message_get_rumor_json(message), admission->backfill,
                 admission->retry_received);
      room->sync_failed = TRUE;
    } else if (!g_error_matches(error, GH_BUZZ_FORUM_ERROR, FORUM_INVALID)) {
      if (result == GH_CONVERSATION_ADD_HIDDEN && room->buzz_managed &&
          gh_store_has_worker(room->service->store))
        submit_hidden_admission(admission, message, id);
      else
        room_finish_admission(message, id, result, error, admission, FALSE, FALSE);
    }
  }
  delivery->delivering = delivering;
  drain_live_delivery(delivery);
}

static void
room_admit_message(GhNip29Room *room, NostrEvent *event, const gchar *json,
                   const gchar *verified_id, gboolean backfill, LiveDelivery *delivery)
{
  GhNip29Service *self = room->service;
  if (delivery && !delivery->relay)
    return;
  gint64 created_at = nostr_event_get_created_at(event);
  gchar id[65] = { 0 };
  if (nostr_event_compute_id(event, id) != NOSTR_EVENT_VALIDATION_OK)
    return;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) message = room_new_message_with_id(room, json, verified_id, &error);
  if (!message) {
    /* Never storable: asking for it again would not help. */
    g_debug("Groundhog ignored a group message: %s", error->message);
    if (!room->buzz_managed) {
      if (gh_nip29_timeline_add(room->timeline, id, nostr_event_get_pubkey(event), created_at))
        room_save(room);
      room_advance_cursor(room, created_at, backfill);
    }
    return;
  }
  if (room->buzz_forum && backfill)
    gh_message_mark_buzz_history(message);
  gh_message_add_relay(message, room_relay(room));
  /* The event is its own carrier: a delivered event, deduplicated on its id. */
  if (delivery && delivery->relay) {
    RoomAdmission *admission = g_new0(RoomAdmission, 1);
    *admission = (RoomAdmission){ g_object_ref(room), live_delivery_ref(delivery),
      room->joined_at, room->left_at, room_managed_epoch(room), room->admission_generation,
      delivery->retry_received, backfill };
    delivery->pending = TRUE;
    gh_relay_scope_pause_backfill(delivery->relay->scope, TRUE);
    gh_conversation_store_admit_inbound(self->conversations, message, id, delivery->cancellable,
      room_admission_current, room_live_admission_done, admission, room_admission_free);
    return;
  }
  GhBuzzForumBinding binding = forum_comment_binding(room, message, &error);
  if (binding != FORUM_BOUND) {
    if (binding == FORUM_MISSING)
      forum_hold(room, id, json, backfill, 0);
    if (binding != FORUM_INVALID)
      room->sync_failed = TRUE;
    return;
  }
  GhConversationAddResult added = gh_conversation_store_admit(self->conversations, message, id,
                                                              &error);
  RoomAdmission admission = { .room = room, .backfill = backfill };
  room_finish_admission(message, id, added, error, &admission, FALSE, FALSE);
}

static void
room_finish_admission(GhMessage *message, const gchar *id, GhConversationAddResult added,
                      const GError *admit_error, gpointer data, gboolean tombstone_checked,
                      gboolean deleted)
{
  RoomAdmission *admission = data;
  GhNip29Room *room = admission->room;
  g_autoptr(GhNip29Service) self = g_object_ref(room->service);
  gboolean backfill = admission->backfill;
  gint64 created_at = gh_message_get_created_at(message);
  g_autoptr(GError) error = NULL;
  if (added == GH_CONVERSATION_ADD_FAILED || added == GH_CONVERSATION_ADD_REJECTED) {
    if (!g_error_matches(admit_error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_warning("Groundhog could not store a group message: %s",
                admit_error ? admit_error->message : "admission was refused");
    room->sync_failed = TRUE;
    return;
  }
  if (room->buzz_managed) {
    if (added == GH_CONVERSATION_ADD_HIDDEN) {
      if (!tombstone_checked &&
          !gh_store_buzz_has_tombstone(self->store, room->conversation_id, id, &deleted, &error)) {
        room->sync_failed = TRUE;
        return;
      }
      if (deleted) {
        if (gh_nip29_timeline_remove(room->timeline, id))
          room_save(room);
        return;
      }
    }
    if (added == GH_CONVERSATION_ADD_DUPLICATE && (gh_message_get_buzz_edit_id(message) ||
        gh_message_get_buzz_edit_unavailable(message)))
      room_show_projection(room, message, FALSE);
    if ((added == GH_CONVERSATION_ADD_NEW && room->buzz_edit_incomplete) ||
        gh_message_get_buzz_edit_unavailable(message))
      room_recover_edit(room, id);
  }
  if (gh_nip29_timeline_add(room->timeline, id, gh_message_get_sender(message), created_at))
    room_save(room);
  room_advance_cursor(room, created_at, backfill);
  /* The history a join brings in is not "unread": everything dated before
   * the join request is read while nothing newer is listed. (Not at EOSE:
   * the relay layer may report EOSE before the backfill it ends.) */
  GhConversation *conversation = added == GH_CONVERSATION_ADD_NEW
    ? gh_conversation_store_lookup(self->conversations, room->room_id) : NULL;
  guint n = conversation ? g_list_model_get_n_items(G_LIST_MODEL(conversation)) : 0;
  if (room->buzz_managed && !backfill && added == GH_CONVERSATION_ADD_NEW)
    g_signal_emit(self, managed_live_message, 0, room_relay(room), room_group_id(room),
                  gh_message_get_kind(message));
  if (n > 0 && created_at <= room->joined_at) {
    g_autoptr(GhMessage) newest = g_list_model_get_item(G_LIST_MODEL(conversation), n - 1);
    if (gh_message_get_created_at(newest) <= room->joined_at)
      gh_conversation_mark_read(conversation);
  }
  if (room->buzz_forum && (gh_message_get_kind(message) == GH_BUZZ_KIND_FORUM_POST ||
                           gh_message_get_kind(message) == GH_BUZZ_KIND_FORUM_COMMENT))
    forum_drain_delivery(room, admission->delivery);
}

static gboolean
forum_vote_proof(GhNip29Room *room, NostrEvent *event, gchar target[65], gchar id[65], gint *direction)
{
  gint64 at = nostr_event_get_created_at(event);
  return room->buzz_forum && room->buzz_access && at > 0 &&
    at <= now_unix(room->service) + GH_NIP29_MAX_FUTURE_SKEW_SECONDS &&
    gh_buzz_wire_vote(event, target, direction) &&
    g_strcmp0(first_tag_value(event, "h"), room_group_id(room)) == 0 &&
    nostr_event_validate(event, id) == NOSTR_EVENT_VALIDATION_OK;
}

static GhBuzzForumBinding
forum_admit_vote(GhNip29Room *room, NostrEvent *event, GError **error)
{
  gchar target[65], id[65];
  gint direction;
  gint64 at = nostr_event_get_created_at(event);
  if (!forum_vote_proof(room, event, target, id, &direction))
    return FORUM_INVALID;
  GhBuzzForumBinding binding = forum_target(room, target, NULL, error);
  if (binding != FORUM_BOUND)
    return binding;
  GhStoreBuzzVote vote = { .target_id = target, .voter_pubkey = nostr_event_get_pubkey(event),
    .vote_id = id, .direction = direction, .created_at = at };
  if (!gh_store_buzz_put_vote(room->service->store, room->conversation_id, &vote, error))
    return FORUM_STORE_ERROR;
  g_signal_emit_by_name(room, "buzz-vote-changed", target);
  return FORUM_BOUND;
}

typedef struct {
  RoomAdmission *binding;
  GhStoreBuzzVote vote;
  GhBuzzForumBinding result;
  gint64 conversation_id, now;
  gchar *channel, *relay, *account, *json;
  gchar id[65], target[65], voter[65];
} ForumVoteWork;

static void
forum_vote_free(gpointer data)
{
  ForumVoteWork *work = data;
  room_admission_free(work->binding);
  g_free(work->channel);
  g_free(work->relay);
  g_free(work->account);
  g_free(work->json);
  g_free(work);
}

static gboolean
write_forum_vote(GhStore *store, gpointer data, GError **error)
{
  ForumVoteWork *work = data;
  if (g_cancellable_set_error_if_cancelled(work->binding->delivery->cancellable, error))
    return FALSE;
  GhBuzzForumScope scope = { store, work->conversation_id, work->channel, work->relay,
    work->account, work->now };
  work->result = gh_buzz_forum_target(&scope, work->target, NULL, error);
  if (work->result == FORUM_BOUND)
    return gh_store_buzz_put_vote(store, work->conversation_id, &work->vote, error);
  return work->result != FORUM_STORE_ERROR;
}

static void
forum_vote_done(gpointer data, const GError *error)
{
  ForumVoteWork *work = data;
  RoomAdmission *binding = work->binding;
  LiveDelivery *delivery = binding->delivery;
  GhNip29Room *room = binding->room;
  gboolean delivering = delivery->delivering;
  delivery->delivering = TRUE;
  delivery->pending = FALSE;
  if (delivery->relay && room_admission_current(binding)) {
    if (!error && work->result == FORUM_BOUND) {
      if (!binding->retry_received)
        room_advance_reaction_cursor(room, work->vote.created_at, binding->backfill);
      g_signal_emit_by_name(room, "buzz-vote-changed", work->target);
    } else if (error || work->result == FORUM_MISSING) {
      if (!error)
        forum_hold(room, work->id, work->json, binding->backfill, binding->retry_received);
      room->reaction_sync_failed = TRUE;
    }
  }
  delivery->delivering = delivering;
  drain_live_delivery(delivery);
}

static void
forum_submit_vote(GhNip29Room *room, NostrEvent *event, const gchar *json,
                  gboolean backfill, LiveDelivery *delivery)
{
  gchar target[65], id[65];
  gint direction;
  if (!forum_vote_proof(room, event, target, id, &direction))
    return;
  ForumVoteWork *work = g_new0(ForumVoteWork, 1);
  work->binding = g_new(RoomAdmission, 1);
  *work->binding = (RoomAdmission){ g_object_ref(room), live_delivery_ref(delivery),
    room->joined_at, room->left_at, room_managed_epoch(room), room->admission_generation,
    delivery->retry_received, backfill };
  work->conversation_id = room->conversation_id;
  work->now = now_unix(room->service);
  work->channel = g_strdup(room_group_id(room));
  work->relay = g_strdup(room_relay(room));
  work->account = g_strdup(room->service->account);
  work->json = g_strdup(json);
  g_strlcpy(work->id, id, sizeof work->id);
  g_strlcpy(work->target, target, sizeof work->target);
  g_strlcpy(work->voter, nostr_event_get_pubkey(event), sizeof work->voter);
  work->vote = (GhStoreBuzzVote){ .target_id = work->target, .voter_pubkey = work->voter,
    .vote_id = work->id, .direction = direction, .created_at = nostr_event_get_created_at(event) };
  delivery->pending = TRUE;
  gh_relay_scope_pause_backfill(delivery->relay->scope, TRUE);
  gh_store_submit(room->service->store, write_forum_vote, forum_vote_done, work, forum_vote_free);
}

static void
forum_drain_delivery(GhNip29Room *room, LiveDelivery *delivery)
{
  if (!room->service || (delivery && (!delivery->relay || delivery->overflowed)))
    return;
  Relay *relay = forum_relay(room);
  if (!relay || relay->forum_draining)
    return;
  if (delivery) {
    /* Transfer the held evidence, don't copy or re-date it. Retries go
     * before the next relay notice, but each missing dependency stops
     * until another durable post or comment becomes available. */
    for (GList *link = relay->forum_pending.head, *next; link; link = next) {
      next = link->next;
      ForumPending *pending = link->data;
      if (delivery->forum_retries.length < 512 &&
          g_str_equal(pending->channel, room_group_id(room))) {
        g_queue_unlink(&relay->forum_pending, link);
        g_queue_push_tail_link(&delivery->forum_retries, link);
      }
    }
    drain_live_delivery(delivery);
    return;
  }
  relay->forum_draining = TRUE;
  gboolean progressed;
  do {
    progressed = FALSE;
    for (guint i = relay->forum_pending.length; i > 0; i--) {
      g_autofree ForumPending *pending = g_queue_pop_head(&relay->forum_pending);
      if (!pending)
        break;
      if (now_unix(room->service) - pending->received >= 24 * 60 * 60)
        continue;
      if (!g_str_equal(pending->channel, room_group_id(room))) {
        g_queue_push_tail(&relay->forum_pending, g_steal_pointer(&pending));
        continue;
      }
      g_autoptr(NostrEvent) event = nostr_event_new();
      if (nostr_event_deserialize_signed(event, pending->json, NULL) != NOSTR_EVENT_VALIDATION_OK)
        continue;
      g_autoptr(GError) error = NULL;
      GhBuzzForumBinding binding;
      if (nostr_event_get_kind(event) == GH_BUZZ_KIND_FORUM_VOTE) {
        binding = forum_admit_vote(room, event, &error);
      } else {
        g_autoptr(GhMessage) comment = room_new_message(room, pending->json, NULL);
        binding = comment ? forum_comment_binding(room, comment, &error) : FORUM_INVALID;
        if (binding == FORUM_BOUND) {
          room_admit_message(room, event, pending->json, NULL, pending->history, NULL);
          progressed = TRUE;
        }
      }
      if (binding == FORUM_MISSING || binding == FORUM_STORE_ERROR)
        g_queue_push_tail(&relay->forum_pending, g_steal_pointer(&pending));
    }
  } while (progressed && room->buzz_access);
  relay->forum_draining = FALSE;
}

static void
forum_drain(GhNip29Room *room)
{
  if (room->service && gh_store_has_worker(room->service->store)) {
    Relay *relay = room->batch ? room->batch : forum_relay(room);
    if (relay && relay->delivery)
      forum_drain_delivery(room, relay->delivery);
    return;
  }
  forum_drain_delivery(room, NULL);
}

static gboolean
store_buzz_projection(GhStore *store, gint64 room_id, GhMessage *message,
                      GhMessageDisposition disposition, gboolean *visibility_changed,
                      GError **error)
{
  const gchar *id = gh_message_get_rumor_id(message);
  g_autoptr(GhStoreNip29BuzzMessage) row = gh_store_nip29_get_buzz_message(store, room_id, id, error);
  if (!row)
    return FALSE;
  *visibility_changed = row->hidden != (disposition != GH_MESSAGE_INCLUDE);
  return gh_store_buzz_project_message(store, room_id, id, gh_message_get_content(message),
    disposition == GH_MESSAGE_DROP, disposition == GH_MESSAGE_HIDE_RETAIN, error) &&
    (!*visibility_changed || gh_store_nip29_recount(store, room_id, error));
}

static gboolean
room_store_projection(GhNip29Room *room, GhMessage *message, gboolean *visibility_changed,
                      GError **error)
{
  GhNip29Service *self = room->service;
  GhMessageDisposition disposition;
  return gh_conversation_store_classify(self->conversations, message, &disposition, error) &&
    store_buzz_projection(self->store, room->conversation_id, message, disposition,
                          visibility_changed, error);
}

typedef struct {
  GhNip29Room *room;
  guint64 admission;
} EditRefresh;

static void
edit_refresh_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autofree EditRefresh *refresh = data;
  g_autoptr(GhNip29Room) room = refresh->room;
  g_autoptr(GError) error = NULL;
  if (g_task_propagate_boolean(G_TASK(result), &error)) {
    if (room->service == GH_NIP29_SERVICE(source) && room->buzz_access &&
        room->admission_generation == refresh->admission)
      g_signal_emit(room, room_signals[ROOM_SIGNAL_BUZZ_PROJECTION], 0);
  } else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) &&
             !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED)) {
    g_message("Groundhog could not refresh edited message visibility: %s", error->message);
  }
}

/* Returns TRUE when the refresh completion owns the projection signal. */
static gboolean
room_show_projection(GhNip29Room *room, GhMessage *message, gboolean visibility_changed)
{
  GhNip29Service *self = room->service;
  GhConversation *conversation = gh_conversation_store_lookup(self->conversations, room->room_id);
  if (!conversation)
    return FALSE;
  if (visibility_changed) {
    if (gh_store_has_worker(self->store)) {
      g_autoptr(GhNip29Service) hold_service = g_object_ref(self);
      g_autoptr(GhConversation) hold_room = g_object_ref(conversation);
      EditRefresh *refresh = g_new0(EditRefresh, 1);
      *refresh = (EditRefresh){ g_object_ref(room), room->admission_generation };
      /* A hidden replacement must not leave the old row exposed while
       * the worker reads the new window. */
      gh_conversation_store_remove_room_message(self->conversations, room->room_id,
                                                gh_message_get_rumor_id(message));
      if (room->service == self && room->admission_generation == refresh->admission &&
          gh_nip29_service_try_page_worker(self, hold_room, GH_STORE_NIP29_PAGE_LATEST,
                                           NULL, edit_refresh_ready, refresh))
        return TRUE;
      g_object_unref(refresh->room);
      g_free(refresh);
      return FALSE; /* a retired worker cannot fall through to GTK SQL */
    }
    g_autoptr(GError) error = NULL;
    if (!gh_store_nip29_reset_latest(self->rooms_store, conversation, &error)) {
      gh_conversation_store_remove_room_message(self->conversations, room->room_id,
                                               gh_message_get_rumor_id(message));
      g_message("Groundhog could not refresh edited message visibility: %s", error->message);
    }
    return FALSE;
  }
  GhMessage *listed = gh_conversation_lookup_message(conversation, gh_message_get_rumor_id(message));
  g_autoptr(GhMessage) loaded = listed ? g_object_ref(listed) : NULL;
  gboolean unavailable = gh_message_get_buzz_edit_unavailable(message);
  if (loaded && (gh_message_get_buzz_edit_unavailable(loaded) != unavailable ||
      g_strcmp0(gh_message_get_buzz_edit_id(loaded), gh_message_get_buzz_edit_id(message)))) {
    g_object_freeze_notify(G_OBJECT(loaded));
    gh_message_set_buzz_edit_unavailable(loaded, unavailable);
    gh_message_set_buzz_edit(loaded, gh_message_get_buzz_edit_id(message),
      gh_message_get_buzz_edit_json(message), gh_message_get_content(message));
    gh_conversation_buzz_body_changed(conversation, loaded);
    g_object_thaw_notify(G_OBJECT(loaded));
  }
  return FALSE;
}

static gboolean
room_receive_edit(GhNip29Room *room, const NostrEvent *event, const gchar *wire,
                  gboolean strong, gboolean *accepted, GError **error)
{
  GhNip29Service *self = room->service;
  g_autoptr(GhMessage) original = NULL;
  gboolean evicted = FALSE, changed = FALSE;
  if (!gh_store_begin(self->store, error))
    return FALSE;
  if (!gh_buzz_edit_receive(self->store, room->conversation_id, room_group_id(room), self->account,
       room_relay(room), workflow_pin_for_room(room->room_id, self), event, wire, strong, &original, accepted, &evicted, error) ||
      (original && !gh_message_get_buzz_edit_unavailable(original) &&
       !room_store_projection(room, original, &changed, error))) {
    gh_store_rollback(self->store);
    return FALSE;
  }
  if (!gh_store_commit(self->store, error))
    return FALSE;
  if (evicted)
    for (guint i = 0; i < self->rooms->len; i++) {
      GhNip29Room *candidate = g_ptr_array_index(self->rooms, i);
      if (g_str_equal(room_relay(candidate), room_relay(room)))
        candidate->buzz_edit_incomplete = TRUE;
    }
  if (original && !gh_message_get_buzz_edit_unavailable(original)) {
    if (!room_show_projection(room, original, changed))
      g_signal_emit(room, room_signals[ROOM_SIGNAL_BUZZ_PROJECTION], 0);
  } else if (original && !strong) {
    room_recover_edit(room, gh_message_get_rumor_id(original));
  }
  return TRUE;
}

typedef struct {
  RoomAdmission admission;
  GhMessagePolicyClassifier *classifier;
  gchar *wire, *account, *channel, *relay, *pin, *room_key;
  gint64 room_id, at, now;
  GhMessage *message;
  GCancellable *cancel;
  guint64 generation, epoch;
  gboolean strong, restore_original, forum, stream;
  gboolean accepted, evicted, changed;
} EditIngest;

static void
edit_ingest_free(gpointer data)
{
  EditIngest *edit = data;
  if (edit->admission.delivery)
    live_delivery_unref(edit->admission.delivery);
  g_object_unref(edit->admission.room);
  g_clear_pointer(&edit->classifier, gh_message_policy_classifier_free);
  g_clear_object(&edit->message);
  g_free(edit->wire);
  g_free(edit->account);
  g_free(edit->channel);
  g_free(edit->relay);
  g_free(edit->pin);
  g_free(edit->room_key);
  g_clear_object(&edit->cancel);
  g_free(edit);
}

static gboolean
write_edit_ingest(GhStore *store, gpointer data, GError **error)
{
  EditIngest *edit = data;
  GCancellable *cancel = edit->cancel;
  if (g_cancellable_set_error_if_cancelled(cancel, error))
    return FALSE;
  if (edit->restore_original) {
    g_autoptr(GhMessage) original = decode_room_message(edit->account, edit->relay,
      edit->room_key, edit->pin, TRUE, edit->forum, edit->stream, edit->now, edit->wire, NULL, error);
    if (!original)
      return FALSE;
    const gchar *id = gh_message_get_rumor_id(original);
    g_autoptr(GError) lookup_error = NULL;
    g_autoptr(GhStoreNip29BuzzMessage) row =
      gh_store_nip29_get_buzz_message(store, edit->room_id, id, &lookup_error);
    if (lookup_error) {
      g_propagate_error(error, g_steal_pointer(&lookup_error));
      return FALSE;
    }
    if (!row || row->body)
      return TRUE;
    if (!gh_buzz_edit_restore(store, edit->room_id, original, error))
      return FALSE;
    if (!gh_message_get_buzz_edit_id(original))
      edit->message = g_steal_pointer(&original);
  } else {
    g_autoptr(NostrEvent) event = nostr_event_new();
    if (nostr_event_deserialize_signed(event, edit->wire, NULL) != NOSTR_EVENT_VALIDATION_OK)
      return FALSE;
    if (!gh_buzz_edit_receive(store, edit->room_id, edit->channel, edit->account, edit->relay, edit->pin,
         event, edit->wire, edit->strong, &edit->message, &edit->accepted, &edit->evicted, error))
      return FALSE;
  }
  if (edit->message && !gh_message_get_buzz_edit_unavailable(edit->message)) {
    GhMessageDisposition disposition = GH_MESSAGE_INCLUDE;
    if ((edit->classifier && !gh_message_policy_classifier_classify(edit->classifier, edit->message,
                                                                       &disposition, error)) ||
        !store_buzz_projection(store, edit->room_id, edit->message, disposition, &edit->changed, error))
      return FALSE;
  }
  return !g_cancellable_set_error_if_cancelled(cancel, error);
}

static void
publish_edit_ingest(EditIngest *edit, GhNip29Service *self)
{
  RoomAdmission *admission = &edit->admission;
  GhNip29Room *room = admission->room;
  if (edit->evicted)
    for (guint i = 0; i < self->rooms->len; i++) {
      GhNip29Room *candidate = self->rooms->pdata[i];
      if (g_str_equal(room_relay(candidate), edit->relay))
        candidate->buzz_edit_incomplete = TRUE;
    }
  if (edit->message && !gh_message_get_buzz_edit_unavailable(edit->message)) {
    if (!room_show_projection(room, edit->message, edit->changed) && room_admission_current(admission))
      g_signal_emit(room, room_signals[ROOM_SIGNAL_BUZZ_PROJECTION], 0);
  } else if (edit->message && !edit->strong) {
    room_recover_edit(room, gh_message_get_rumor_id(edit->message));
  }
}

static void
edit_ingest_done(gpointer data, const GError *error)
{
  EditIngest *edit = data;
  RoomAdmission *admission = &edit->admission;
  LiveDelivery *delivery = admission->delivery;
  GhNip29Room *room = admission->room;
  gboolean delivering = delivery->delivering;
  delivery->delivering = TRUE;
  delivery->pending = FALSE;
  if (delivery->relay && room_admission_current(admission)) {
    g_autoptr(GhNip29Service) self = g_object_ref(room->service);
    if (!error) {
      publish_edit_ingest(edit, self);
      if (edit->accepted && room_admission_current(admission))
        room_advance_reaction_cursor(room, edit->at, admission->backfill);
    } else {
      room->reaction_sync_failed = TRUE;
      if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_message("Groundhog could not store a Workspace edit: %s", error->message);
    }
  }
  delivery->delivering = delivering;
  drain_live_delivery(delivery);
}

static EditIngest *
new_edit_ingest(GhNip29Room *room, const gchar *wire)
{
  GhNip29Service *self = room->service;
  GhMessagePolicy *policy = gh_conversation_store_get_policy(self->conversations);
  EditIngest *edit = g_new0(EditIngest, 1);
  edit->admission = (RoomAdmission){ .room = g_object_ref(room), .joined_at = room->joined_at,
    .left_at = room->left_at, .managed_epoch = room_managed_epoch(room),
    .generation = room->admission_generation };
  edit->classifier = policy ? gh_message_policy_capture_classifier(policy) : NULL;
  if (policy && !edit->classifier) {
    edit_ingest_free(edit);
    return NULL;
  }
  edit->wire = g_strdup(wire);
  edit->account = g_strdup(self->account);
  edit->channel = g_strdup(room_group_id(room));
  edit->relay = g_strdup(room_relay(room));
  edit->pin = g_strdup(workflow_pin_for_room(room->room_id, self));
  edit->room_id = room->conversation_id;
  return edit;
}

static void
submit_edit_ingest(GhNip29Room *room, const gchar *wire, gint64 at, gboolean backfill,
                   LiveDelivery *delivery)
{
  EditIngest *edit = new_edit_ingest(room, wire);
  if (!edit) {
    room->reaction_sync_failed = TRUE;
    return;
  }
  edit->admission.delivery = live_delivery_ref(delivery);
  edit->admission.backfill = backfill;
  edit->cancel = g_object_ref(delivery->cancellable);
  edit->at = at;
  delivery->pending = TRUE;
  gh_store_submit(room->service->store, write_edit_ingest, edit_ingest_done, edit, edit_ingest_free);
}


gboolean
gh_nip29_room_apply_buzz_edit_head(GhNip29Room *room, const gchar *wire, GError **error)
{
  if (!room->service || !room->buzz_access || !wire) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Workspace edit lookup lost access");
    return FALSE;
  }
  NostrEvent *edit = nostr_event_new();
  gboolean ok = nostr_event_deserialize_signed(edit, wire, NULL) == NOSTR_EVENT_VALIDATION_OK;
  if (ok) {
    gboolean accepted = FALSE;
    ok = room_receive_edit(room, edit, wire, TRUE, &accepted, error);
  } else {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid signed Workspace edit");
  }
  nostr_event_free(edit);
  return ok;
}

typedef struct {
  GhNip29Room *room;
  GCancellable *cancel;
  guint64 generation, epoch;
} EditRecovery;

static void
edit_recovery_done(gpointer data, const GError *error)
{
  EditIngest *edit = data;
  GhNip29Room *room = edit->admission.room;
  if (room->buzz_edit_lookup != edit->cancel)
    return;
  g_clear_object(&room->buzz_edit_lookup);
  if (!room_admission_current(&edit->admission))
    return;
  g_autoptr(GhNip29Service) self = g_object_ref(room->service);
  Relay *relay = g_hash_table_lookup(self->relays, edit->relay);
  if (!relay || relay->epoch != edit->epoch || self->generation != edit->generation)
    return;
  if (!error)
    publish_edit_ingest(edit, self);
  else if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_message("Groundhog could not recover a Workspace edit: %s", error->message);
}

static void
recovery_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  EditRecovery *read = data;
  g_autoptr(GhNip29Room) room = read->room;
  g_autoptr(GCancellable) cancel = read->cancel;
  guint64 generation = read->generation, epoch = read->epoch;
  g_free(read);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhBuzzEditHead) head = gh_buzz_http_edit_head_finish(result, &error);
  if (room->buzz_edit_lookup != cancel)
    return;
  GhNip29Service *self = room->service;
  Relay *relay = self ? g_hash_table_lookup(self->relays, room_relay(room)) : NULL;
  if (!relay || !room->buzz_access || self->generation != generation || relay->epoch != epoch || !head) {
    g_clear_object(&room->buzz_edit_lookup);
    return;
  }
  if (gh_store_has_worker(self->store)) {
    EditIngest *edit = new_edit_ingest(room, head->edit ? head->edit : head->original);
    if (!edit) {
      g_clear_object(&room->buzz_edit_lookup);
      return;
    }
    edit->strong = TRUE;
    edit->restore_original = !head->edit;
    edit->now = now_unix(self);
    edit->room_key = g_strdup(room->room_id);
    edit->forum = room->buzz_forum;
    edit->stream = room->buzz_stream;
    edit->cancel = g_object_ref(cancel);
    edit->generation = generation;
    edit->epoch = epoch;
    gh_store_submit(self->store, write_edit_ingest, edit_recovery_done, edit, edit_ingest_free);
    return;
  }
  g_clear_object(&room->buzz_edit_lookup);
  if (head->edit) {
    if (!gh_nip29_room_apply_buzz_edit_head(room, head->edit, &error))
      g_message("Groundhog could not recover a Workspace edit: %s", error ? error->message : "missing target");
    return;
  }
  /* A verified null head can restore the original only if it does not
   * contradict newer signed evidence that may have arrived during the read. */
  g_autoptr(GhMessage) message = room_new_message(room, head->original, &error);
  if (!message)
    return;
  const gchar *id = gh_message_get_rumor_id(message);
  g_autoptr(GhStoreNip29BuzzMessage) row =
    gh_store_nip29_get_buzz_message(self->store, room->conversation_id, id, &error);
  if (!row || row->body || !gh_buzz_edit_restore(self->store, room->conversation_id, message, &error) ||
      gh_message_get_buzz_edit_id(message))
    return;
  gboolean changed = FALSE;
  if (!gh_store_begin(self->store, &error))
    return;
  if (!room_store_projection(room, message, &changed, &error)) {
    gh_store_rollback(self->store);
    return;
  }
  if (gh_store_commit(self->store, &error)) {
    if (!room_show_projection(room, message, changed))
      g_signal_emit(room, room_signals[ROOM_SIGNAL_BUZZ_PROJECTION], 0);
  }
}

static void
room_recover_edit(GhNip29Room *room, const gchar *id)
{
  GhNip29Service *self = room->service;
  if (!self || !self->http || !room->buzz_access || room->buzz_edit_lookup || !self->generation)
    return;
  Relay *relay = g_hash_table_lookup(self->relays, room_relay(room));
  if (!relay || !relay->epoch || relay->generation != self->generation)
    return;
  room->buzz_edit_lookup = g_cancellable_new();
  EditRecovery *read = g_new0(EditRecovery, 1);
  *read = (EditRecovery){g_object_ref(room), g_object_ref(room->buzz_edit_lookup), self->generation, relay->epoch};
  gh_buzz_http_edit_head_async(self->http, self->accounts, self->account, self->generation,
    room_relay(room), room_group_id(room), id, read->cancel, recovery_ready, read);
}

typedef struct {
  RoomAdmission binding;  /* room is used only by the owner context */
  gchar *key, *channel, *relay, *pin;
  gint64 row, now;
  gboolean managed, forum, stream, edit_incomplete;
  GhMessagePolicyClassifier *classifier;
} ControlRoom;

static void
control_room_free(gpointer data)
{
  ControlRoom *copy = data;
  g_object_unref(copy->binding.room);
  g_free(copy->key);
  g_free(copy->channel);
  g_free(copy->relay);
  g_free(copy->pin);
  g_clear_pointer(&copy->classifier, gh_message_policy_classifier_free);
  g_free(copy);
}

static ControlRoom *
control_room_new(GhNip29Room *room, gboolean edits)
{
  GhNip29Service *self = room->service;
  ControlRoom *copy = g_new0(ControlRoom, 1);
  copy->binding = (RoomAdmission){ .room = g_object_ref(room), .joined_at = room->joined_at,
    .left_at = room->left_at, .managed_epoch = room_managed_epoch(room),
    .generation = room->admission_generation };
  copy->key = g_strdup(room->room_id);
  copy->channel = g_strdup(room_group_id(room));
  copy->relay = g_strdup(room_relay(room));
  copy->pin = g_strdup(workflow_pin_for_room(room->room_id, self));
  copy->row = room->conversation_id;
  copy->now = now_unix(self);
  copy->managed = room->buzz_managed;
  copy->forum = room->buzz_forum;
  copy->stream = room->buzz_stream;
  copy->edit_incomplete = room->buzz_edit_incomplete;
  GhMessagePolicy *policy = edits ? gh_conversation_store_get_policy(self->conversations) : NULL;
  if (policy && !(copy->classifier = gh_message_policy_capture_classifier(policy))) {
    control_room_free(copy);
    return NULL;
  }
  return copy;
}

typedef struct {
  ControlRoom *room;
  gchar *target;
  GhMessage *message;
  gboolean deleted, evicted, changed, notify, reaction_deleted;
} ControlDeletion;

static void
control_deletion_free(gpointer data)
{
  ControlDeletion *deletion = data;
  g_free(deletion->target);
  g_clear_object(&deletion->message);
  g_free(deletion);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(ControlRoom, control_room_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(ControlDeletion, control_deletion_free)

/* The caller owns the transaction, including any reaction tombstone. */
static gboolean
write_buzz_deletion(GhStore *store, const NostrEvent *event, const gchar *wire,
                   const gchar *event_id, gboolean moderator, ControlDeletion *deletion,
                   GError **error)
{
  ControlRoom *room = deletion->room;
  const gchar *target = deletion->target;
  gboolean was_winner = FALSE;
  g_autofree gchar *original_id = NULL;
  if (!gh_buzz_edit_delete(store, room->row, room->channel, event, wire,
        event_id, target, moderator, &original_id, &deletion->deleted, &deletion->evicted,
        room->edit_incomplete ? &was_winner : NULL, error))
    return FALSE;
  if (deletion->deleted && !gh_store_nip29_delete_message(store, room->key, target, error))
    return FALSE;
  if (original_id) {
    g_autoptr(GError) lookup_error = NULL;
    g_autoptr(GhStoreNip29BuzzMessage) row =
      gh_store_nip29_get_buzz_message(store, room->row, original_id, &lookup_error);
    if (lookup_error) {
      g_propagate_error(error, g_steal_pointer(&lookup_error));
      return FALSE;
    }
    if (row) {
      deletion->message = decode_room_message(gh_store_get_account_pubkey(store), room->relay,
        room->key, room->pin, TRUE, room->forum, room->stream, room->now, row->raw_json, NULL, error);
      if (!deletion->message)
        return FALSE;
      if (was_winner || !row->body) {
        if (!gh_store_buzz_withhold_projection(store, room->row, original_id, error))
          return FALSE;
        gh_message_set_buzz_edit_unavailable(deletion->message, TRUE);
      } else {
        GhMessageDisposition disposition = GH_MESSAGE_INCLUDE;
        if (!gh_buzz_edit_restore(store, room->row, deletion->message, error) ||
            (room->classifier && !gh_message_policy_classifier_classify(room->classifier,
                deletion->message, &disposition, error)) ||
            !store_buzz_projection(store, room->row, deletion->message, disposition,
                                   &deletion->changed, error))
          return FALSE;
      }
    }
  }
  deletion->notify = deletion->deleted || deletion->message ||
    gh_buzz_edit_channel_matches(event, room->channel, FALSE);
  return TRUE;
}

static void
publish_control_deletion(GhNip29Service *self, ControlDeletion *deletion)
{
  GhNip29Room *room = deletion->room->binding.room;
  if (deletion->evicted)
    for (guint i = 0; i < self->rooms->len; i++) {
      GhNip29Room *candidate = self->rooms->pdata[i];
      if (g_str_equal(room_relay(candidate), deletion->room->relay))
        candidate->buzz_edit_incomplete = TRUE;
    }
  if (deletion->deleted) {
    if (gh_nip29_timeline_remove(room->timeline, deletion->target))
      room_save(room);
    gh_conversation_store_remove_room_message(self->conversations, room->room_id, deletion->target);
    if (room->service != self)
      return;
  }
  gboolean refreshing = FALSE;
  GhMessage *message = deletion->message;
  if (message) {
    refreshing = room_show_projection(room, message, deletion->changed);
    if (gh_message_get_buzz_edit_unavailable(message))
      room_recover_edit(room, gh_message_get_rumor_id(message));
  }
  if (!refreshing && deletion->notify && room->service == self)
    g_signal_emit(room, room_signals[ROOM_SIGNAL_BUZZ_PROJECTION], 0);
}

/* The explicit local-operation path, not relay delivery. */
static gboolean
room_buzz_delete_target(GhNip29Room *room, const NostrEvent *event, const gchar *wire,
                       const gchar *target, gboolean moderator, GError **error)
{
  g_autoptr(ControlRoom) copy = control_room_new(room, TRUE);
  if (!copy)
    return FALSE;
  g_autoptr(ControlDeletion) deletion = g_new0(ControlDeletion, 1);
  deletion->room = copy;
  deletion->target = g_strdup(target);
  g_autoptr(GhNip29Service) self = g_object_ref(room->service);
  gchar id[65];
  if (nostr_event_compute_id(event, id) != NOSTR_EVENT_VALIDATION_OK ||
      !gh_store_begin(self->store, error))
    return FALSE;
  if (!write_buzz_deletion(self->store, event, wire, id, moderator, deletion, error)) {
    gh_store_rollback(self->store);
    return FALSE;
  }
  if (!gh_store_commit(self->store, error))
    return FALSE;
  publish_control_deletion(self, deletion);
  return TRUE;
}

static void
room_buzz_moderation(GhNip29Room *room, const NostrEvent *event, const gchar *wire)
{
  if (!gh_buzz_edit_channel_matches(event, room_group_id(room), FALSE))
    return;
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    if (g_strcmp0(nostr_tag_get_key(tag), "e") != 0 || !nostr_tag_get_value(tag))
      continue;
    g_autofree gchar *id = g_ascii_strdown(nostr_tag_get_value(tag), -1);
    g_autoptr(GError) error = NULL;
    if (gh_nip29_is_hex64(id) && !room_buzz_delete_target(room, event, wire, id, TRUE, &error)) {
      room->sync_failed = TRUE;
      g_message("Groundhog could not store Workspace moderation: %s", error ? error->message : "missing target");
      return;
    }
  }
}

typedef struct {
  GPtrArray *rooms, *deletions;
  LiveDelivery *delivery;
  GhReactionStore *reactions;  /* publication only */
  NostrEvent *event;
  gchar *wire;
  gchar id[65];
  gboolean tagless, backfill;
  ControlRoom *advance;
  GhReaction *reaction;
  gboolean publish_reaction;
} LiveControl;

static void
live_control_free(gpointer data)
{
  LiveControl *work = data;
  if (work->delivery) {
    for (guint i = 0; i < work->rooms->len; i++) {
      ControlRoom *room = work->rooms->pdata[i];
      room->binding.room->live_controls_pending--;
    }
    live_delivery_unref(work->delivery);
  }
  g_ptr_array_unref(work->rooms);
  g_ptr_array_unref(work->deletions);
  g_clear_object(&work->reactions);
  g_clear_object(&work->reaction);
  nostr_event_free(work->event);
  g_free(work->wire);
  g_free(work);
}

/* A tagless event only has authority in a unique target room of this REQ.
 * Edit evidence is a deletion target too; reactions still require a message. */
static gboolean
resolve_control_room(GhStore *store, LiveControl *work, const gchar *target, gboolean deletion,
                     ControlRoom **match, GError **error)
{
  *match = NULL;
  for (guint i = 0; i < work->rooms->len; i++) {
    ControlRoom *room = work->rooms->pdata[i];
    g_autoptr(GError) local = NULL;
    g_autoptr(GhStoreNip29BuzzMessage) row =
      gh_store_nip29_get_buzz_message(store, room->row, target, &local);
    g_autofree gchar *edit = !local && !row && deletion
      ? gh_store_buzz_lookup_edit_event(store, room->row, target, &local) : NULL;
    if (!local && !row && !edit && deletion)
      edit = gh_store_buzz_lookup_pending_edit_event(store, room->row, target, &local);
    if (local) {
      g_propagate_error(error, g_steal_pointer(&local));
      return FALSE;
    }
    if (row || edit) {
      if (*match) {
        *match = NULL;
        return TRUE;
      }
      *match = room;
    }
  }
  return TRUE;
}

static gboolean
write_control_target(GhStore *store, LiveControl *work, const gchar *target, GError **error)
{
  const NostrEvent *event = work->event;
  gint kind = nostr_event_get_kind(event);
  ControlRoom *room = work->tagless ? NULL : work->rooms->pdata[0];
  if (work->tagless && !resolve_control_room(store, work, target, kind == NOSTR_KIND_DELETION,
                                            &room, error))
    return FALSE;
  if (!room)
    return TRUE;
  const gchar *sender = nostr_event_get_pubkey(event);
  if (kind == NOSTR_KIND_REACTION) {
    const gchar *emoji = nostr_event_get_content(event);
    work->advance = room;
    work->reaction = gh_reaction_new(target, work->id, sender, emoji && *emoji ? emoji : "+",
                                     nostr_event_get_created_at(event), room->key);
    return !work->reaction ||
      gh_store_reactions_write_wrap(store, work->reaction, NULL, &work->publish_reaction, error);
  }

  g_autoptr(ControlDeletion) deletion = g_new0(ControlDeletion, 1);
  deletion->room = room;
  deletion->target = g_strdup(target);
  /* Tagless deletions only affect the resolved Buzz target, as before. */
  if (kind == NOSTR_KIND_DELETION && work->reactions && !work->tagless) {
    if (!gh_store_reactions_persist_deletion(store, target, sender, room->key, error))
      return FALSE;
    deletion->reaction_deleted = TRUE;
  }
  if (room->managed) {
    if (!write_buzz_deletion(store, event, work->wire, work->id, kind != NOSTR_KIND_DELETION,
                             deletion, error))
      return FALSE;
    if (deletion->evicted)
      for (guint i = 0; i < work->rooms->len; i++)
        ((ControlRoom *)work->rooms->pdata[i])->edit_incomplete = TRUE;
  } else if (!gh_store_delete_message(store, GH_STORE_BACKEND_NIP29, room->key, target, sender,
                                       &deletion->deleted, error)) {
    return FALSE;
  }
  g_ptr_array_add(work->deletions, g_steal_pointer(&deletion));
  return TRUE;
}

static gboolean
write_live_control(GhStore *store, gpointer data, GError **error)
{
  LiveControl *work = data;
  GCancellable *cancel = work->delivery ? work->delivery->cancellable : NULL;
  if (g_cancellable_set_error_if_cancelled(cancel, error))
    return FALSE;
  gint kind = nostr_event_get_kind(work->event);
  ControlRoom *room = work->tagless ? NULL : work->rooms->pdata[0];
  if (kind != NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT)
    work->advance = room;
  if (kind == GH_BUZZ_KIND_SYSTEM) {
    gchar target[65];
    if (gh_buzz_wire_moderated_target(work->event, target) &&
        !write_control_target(store, work, target, error))
      return FALSE;
  } else if (!room || !room->managed || kind == NOSTR_KIND_REACTION ||
             gh_buzz_edit_channel_matches(work->event, room->channel, kind == NOSTR_KIND_DELETION)) {
    const NostrTags *tags = nostr_event_get_tags(work->event);
    for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
      const NostrTag *tag = nostr_tags_get(tags, i);
      const gchar *id = nostr_tag_get_value(tag);
      if (!id || g_strcmp0(nostr_tag_get_key(tag), "e") != 0)
        continue;
      g_autofree gchar *lower = kind != NOSTR_KIND_REACTION && (work->tagless || room->managed)
        ? g_ascii_strdown(id, -1) : NULL;
      const gchar *target = lower ? lower : id;
      if (gh_nip29_is_hex64(target) && !write_control_target(store, work, target, error))
        return FALSE;
      if (kind == NOSTR_KIND_REACTION)
        break;
    }
  }
  return !g_cancellable_set_error_if_cancelled(cancel, error);
}

static gboolean
check_live_control(GhStore *store, gpointer data, GError **error)
{
  LiveControl *work = data;
  if (!work->publish_reaction)
    return TRUE;
  g_autoptr(GError) local = NULL;
  work->publish_reaction = gh_store_reactions_publishable(store, work->reaction, &local);
  if (local) {
    g_propagate_error(error, g_steal_pointer(&local));
    return FALSE;
  }
  return TRUE;
}

static gboolean
control_room_current(LiveControl *work, ControlRoom *room)
{
  return (!work->delivery || work->delivery->relay) && room_admission_current(&room->binding);
}

static void
live_control_done(gpointer data, const GError *error)
{
  LiveControl *work = data;
  LiveDelivery *delivery = work->delivery;
  gboolean delivering = delivery && delivery->delivering;
  if (delivery) {
    delivery->delivering = TRUE;
    delivery->pending = FALSE;
  }
  if (error) {
    gboolean moderation = nostr_event_get_kind(work->event) == NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT;
    gboolean current = FALSE;
    for (guint i = 0; i < work->rooms->len; i++) {
      ControlRoom *room = work->rooms->pdata[i];
      if (!control_room_current(work, room))
        continue;
      current = TRUE;
      if (moderation)
        room->binding.room->sync_failed = TRUE;
      else
        room->binding.room->reaction_sync_failed = TRUE;
    }
    if (current && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_message("Groundhog could not store a group reaction or deletion: %s", error->message);
  } else {
    for (guint i = 0; i < work->deletions->len; i++) {
      ControlDeletion *deletion = work->deletions->pdata[i];
      ControlRoom *room = deletion->room;
      if (!control_room_current(work, room))
        continue;
      g_autoptr(GhNip29Service) self = g_object_ref(room->binding.room->service);
      if (deletion->reaction_deleted && self->reactions == work->reactions)
        gh_reaction_store_publish_deletion(work->reactions, deletion->target,
                                            nostr_event_get_pubkey(work->event), room->key);
      if (control_room_current(work, room))
        publish_control_deletion(self, deletion);
    }
    if (work->advance && control_room_current(work, work->advance)) {
      GhNip29Room *room = work->advance->binding.room;
      if (work->publish_reaction && room->service->reactions == work->reactions)
        gh_reaction_store_publish_committed(work->reactions, work->reaction);
      if (control_room_current(work, work->advance))
        room_advance_reaction_cursor(room, nostr_event_get_created_at(work->event), work->backfill);
    }
  }
  if (delivery) {
    delivery->delivering = delivering;
    drain_live_delivery(delivery);
  }
}

/* Take ownership of the verified event, and put resolution and writes in one
 * queue slot. A later EOSE or moderation event can't pass this transaction. */
static void
submit_live_control(Relay *relay, GhNip29Room *room, NostrEvent *event, const gchar *wire,
                    gboolean backfill)
{
  gint kind = nostr_event_get_kind(event);
  gboolean tagless = room == NULL;
  LiveControl *work = g_new0(LiveControl, 1);
  work->event = event;
  work->wire = g_strdup(wire);
  work->rooms = g_ptr_array_new_with_free_func(control_room_free);
  work->deletions = g_ptr_array_new_with_free_func(control_deletion_free);
  work->tagless = tagless;
  work->backfill = backfill;
  GhNip29Service *self = relay->service;
  if (self->reactions)
    work->reactions = g_object_ref(self->reactions);
  if (nostr_event_compute_id(event, work->id) != NOSTR_EVENT_VALIDATION_OK) {
    live_control_free(work);
    return;
  }
  for (guint i = 0; i < (tagless ? relay->batch_rooms->len : 1); i++) {
    GhNip29Room *candidate = tagless ? relay->batch_rooms->pdata[i] : room;
    if (tagless && !candidate->buzz_access)
      continue;
    ControlRoom *copy = control_room_new(candidate, candidate->buzz_managed && kind != NOSTR_KIND_REACTION);
    if (!copy) {
      candidate->reaction_sync_failed = TRUE;
      if (kind == NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT)
        candidate->sync_failed = TRUE;
      live_control_free(work);
      return;
    }
    g_ptr_array_add(work->rooms, copy);
  }
  if (!work->rooms->len) {
    live_control_free(work);
    return;
  }
  if (relay->delivery) {
    work->delivery = live_delivery_ref(relay->delivery);
    for (guint i = 0; i < work->rooms->len; i++) {
      ControlRoom *binding = work->rooms->pdata[i];
      binding->binding.room->live_controls_pending++;
    }
    work->delivery->pending = TRUE;
    gh_relay_scope_pause_backfill(relay->scope, TRUE);
    gh_store_submit_checked(self->store, write_live_control,
      kind == NOSTR_KIND_REACTION ? check_live_control : NULL,
      live_control_done, work, live_control_free);
  } else {
    g_autoptr(GError) error = NULL;
    if (gh_store_begin(self->store, &error)) {
      if (write_live_control(self->store, work, &error))
        gh_store_commit(self->store, &error);
      else {
        gh_store_rollback(self->store);
        if (!error)
          g_set_error_literal(&error, GH_STORE_ERROR, GH_STORE_ERROR_FAILED, "Group control write failed");
      }
    }
    live_control_done(work, error);
    live_control_free(work);
  }
}

typedef struct {
  RoomAdmission admission;
  gchar *room_id;
  GPtrArray *ids;
} ModerationWrite;

static void
moderation_write_free(gpointer data)
{
  ModerationWrite *write = data;
  live_delivery_unref(write->admission.delivery);
  g_object_unref(write->admission.room);
  g_free(write->room_id);
  g_ptr_array_unref(write->ids);
  g_free(write);
}

static gboolean
write_moderation(GhStore *store, gpointer data, GError **error)
{
  ModerationWrite *write = data;
  GCancellable *cancel = write->admission.delivery->cancellable;
  for (guint i = 0; i < write->ids->len; i++)
    if (g_cancellable_set_error_if_cancelled(cancel, error) ||
        !gh_store_nip29_delete_message(store, write->room_id, write->ids->pdata[i], error))
      return FALSE;
  return !g_cancellable_set_error_if_cancelled(cancel, error);
}

static void
moderation_written(gpointer data, const GError *error)
{
  ModerationWrite *write = data;
  RoomAdmission *admission = &write->admission;
  GhNip29Room *room = admission->room;
  LiveDelivery *delivery = admission->delivery;
  gboolean delivering = delivery->delivering;
  delivery->delivering = TRUE;
  delivery->pending = FALSE;
  if (delivery->relay && room_admission_current(admission)) {
    if (error) {
      room->sync_failed = TRUE;
      if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_warning("Groundhog could not delete a removed group message: %s", error->message);
    } else {
      g_autoptr(GhNip29Service) self = g_object_ref(room->service);
      for (guint i = 0; i < write->ids->len && room_admission_current(admission); i++) {
        const gchar *id = write->ids->pdata[i];
        if (gh_nip29_timeline_remove(room->timeline, id))
          room_save(room);
        gh_conversation_store_remove_room_message(self->conversations, write->room_id, id);
      }
    }
  }
  delivery->delivering = delivering;
  drain_live_delivery(delivery);
}

static void
submit_moderation(GhNip29Room *room, const NostrEvent *event, LiveDelivery *delivery)
{
  if (!room_trusts(room, nostr_event_get_pubkey(event)))
    return;
  g_autoptr(GPtrArray) ids = g_ptr_array_new_with_free_func(g_free);
  const NostrTags *tags = nostr_event_get_tags(event);
  for (gsize i = 0; tags && i < nostr_tags_size(tags); i++) {
    const NostrTag *tag = nostr_tags_get(tags, i);
    const gchar *id = nostr_tag_get_value(tag);
    if (g_strcmp0(nostr_tag_get_key(tag), "e") == 0 && gh_nip29_is_hex64(id))
      g_ptr_array_add(ids, g_strdup(id));
  }
  if (!ids->len)
    return;
  ModerationWrite *write = g_new0(ModerationWrite, 1);
  write->admission = (RoomAdmission){ g_object_ref(room), live_delivery_ref(delivery),
    room->joined_at, room->left_at, 0, room->admission_generation, 0, FALSE };
  write->room_id = g_strdup(room->room_id);
  write->ids = g_steal_pointer(&ids);
  delivery->pending = TRUE;
  gh_store_submit(room->service->store, write_moderation, moderation_written, write,
                   moderation_write_free);
}

static void
relay_event(Relay *relay, const gchar *json, const gchar *verified_id, gboolean backfill)
{
  NostrEvent *event = nostr_event_new();
  if (nostr_event_deserialize_signed(event, json, NULL) != NOSTR_EVENT_VALIDATION_OK) {
    nostr_event_free(event);
    return;
  }
  gint kind = nostr_event_get_kind(event);
  if (kind >= NOSTR_KIND_SIMPLE_GROUP_METADATA && kind <= NOSTR_KIND_SIMPLE_GROUP_ROLES) {
    GhNip29Room *room = relay_room(relay, first_tag_value(event, "d"), TRUE);
    if (room) {
      AdmitOutcome outcome = room_admit_snapshot(room, event, json);
      if (outcome == ADMIT_NO_KEY) {
        relay_ensure_key(relay, FALSE);
      } else if (outcome == ADMIT_FOREIGN && !relay->key_refetched) {
        relay->key_refetched = TRUE;
        relay_ensure_key(relay, TRUE);
      }
    }
  } else {
    const gchar *channel = first_tag_value(event, "h");
    GhNip29Room *room = relay_room(relay, channel, FALSE);
    if ((room || (!channel && relay->batch_rooms)) &&
        (kind == NOSTR_KIND_DELETION || (kind == NOSTR_KIND_REACTION && relay->service->reactions))) {
      submit_live_control(relay, room, event, json, backfill);
      return;
    }
    if (room && (relay->managed
        ? (kind == NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE || kind == GH_BUZZ_KIND_RICH ||
           ((room->buzz_forum || room->buzz_stream) && kind == GH_BUZZ_KIND_FORUM_POST) ||
           (room->buzz_forum && kind == GH_BUZZ_KIND_FORUM_COMMENT))
        : (kind >= NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE && kind <= NOSTR_KIND_SIMPLE_GROUP_REPLY))) {
      room_admit_message(room, event, json, verified_id, backfill, relay->delivery);
    } else if (room && relay->managed && room->buzz_forum && kind == GH_BUZZ_KIND_FORUM_VOTE &&
               relay->delivery) {
      forum_submit_vote(room, event, json, backfill, relay->delivery);
    } else if (room && relay->managed && room->buzz_forum && kind == GH_BUZZ_KIND_FORUM_VOTE) {
      g_autoptr(GError) error = NULL;
      GhBuzzForumBinding binding = forum_admit_vote(room, event, &error);
      if (binding == FORUM_BOUND)
        room_advance_reaction_cursor(room, nostr_event_get_created_at(event), backfill);
      else if (binding != FORUM_INVALID) {
        gchar id[65];
        if (binding == FORUM_MISSING && nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK)
          forum_hold(room, id, json, backfill, 0);
        room->reaction_sync_failed = TRUE;
      }
    } else if (room && relay->managed && kind == GH_BUZZ_KIND_SYSTEM) {
      gchar target[65];
      if (room->relay_pubkey && g_str_equal(room->relay_pubkey, nostr_event_get_pubkey(event)) &&
          gh_buzz_wire_moderated_target(event, target)) {
        submit_live_control(relay, room, event, json, backfill);
        return;
      }
    } else if (room && relay->managed && kind == GH_BUZZ_KIND_EDIT) {
      g_autoptr(GError) error = NULL;
      GhBuzzEdit edit;
      if (gh_buzz_wire_edit(event, &edit) && g_strcmp0(edit.channel, room_group_id(room)) == 0 &&
          nostr_event_get_created_at(event) <= now_unix(room->service) + GH_NIP29_MAX_FUTURE_SKEW_SECONDS) {
        gboolean accepted = FALSE;
        if (relay->delivery) {
          submit_edit_ingest(room, json, nostr_event_get_created_at(event), backfill,
                             relay->delivery);
        } else if (room_receive_edit(room, event, json, FALSE, &accepted, &error)) {
          if (accepted)
            room_advance_reaction_cursor(room, nostr_event_get_created_at(event), backfill);
        } else {
          room->reaction_sync_failed = TRUE;
          g_message("Groundhog could not store a Workspace edit: %s", error ? error->message : "missing target");
        }
      }
    } else if (room && (kind == NOSTR_KIND_SIMPLE_GROUP_ADD_USER ||
                        kind == NOSTR_KIND_SIMPLE_GROUP_REMOVE_USER ||
                        kind == NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT)) {
      gchar id[65] = { 0 };
      if (nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK &&
          gh_nip29_timeline_add(room->timeline, id, nostr_event_get_pubkey(event),
                                nostr_event_get_created_at(event)))
        room_save(room);
      if (kind == NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT) {
        if (!room->buzz_managed) {
          if (relay->delivery)
            submit_moderation(room, event, relay->delivery);
          else
            room_deletion_event(room, event);
        } else if (room->relay_pubkey && g_str_equal(room->relay_pubkey, nostr_event_get_pubkey(event))) {
          submit_live_control(relay, room, event, json, backfill);
          return;
        }
      }
      else
        room_membership_event(room, event);
    }
  }
  nostr_event_free(event);
}

static void
deliver_scope_update(Relay *relay, const GhRelayUpdate *update)
{
  g_autoptr(GhNip29Service) self = g_object_ref(relay->service);
  switch (update->notice) {
  case GH_RELAY_NOTICE_EVENT:
    if (!relay->managed || update->authenticated)
      relay_event(relay, update->event_json, update->event_id, update->backfill);
    return;
  case GH_RELAY_NOTICE_AUTH_REFUSED:
    if (relay->managed)
      g_signal_emit(self, managed_auth_refused, 0, relay->url, update->detail);
    return;
  default:
    break;
  }
  /* A handler of the rooms' notifications may change the room list. */
  if (relay->parent && (update->notice == GH_RELAY_NOTICE_EOSE ||
      update->notice == GH_RELAY_NOTICE_ERROR || update->notice == GH_RELAY_NOTICE_DISCONNECTED ||
      (update->notice == GH_RELAY_NOTICE_CLOSED && !update->auth_retry_pending))) {
    relay->batch_syncing = FALSE;
    if (!relay->parent->batch_idle && relay->parent->epoch)
      relay->parent->batch_idle = g_idle_add(start_batches, relay->parent);
  }
  g_autoptr(GPtrArray) rooms = relay_rooms(relay);
  for (guint i = 0; i < rooms->len; i++)
    g_object_ref(g_ptr_array_index(rooms, i));
  g_ptr_array_set_free_func(rooms, g_object_unref);
  gboolean settled = FALSE;
  for (guint i = 0; i < rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(rooms, i);
    if (!join_subscribed(room->join)) {
      /* A refusal awaited the group state: the REQ's answer has ended (the
       * state the relay has came before its EOSE), or the relay refused the
       * REQ. The room is no longer read; at an EOSE the REQ is rebuilt
       * without it (a refused REQ is not asked again). */
      if (update->notice == GH_RELAY_NOTICE_EOSE || update->notice == GH_RELAY_NOTICE_CLOSED) {
        room->awaiting_state = FALSE;
        settled |= update->notice == GH_RELAY_NOTICE_EOSE;
      }
      continue;
    }
    switch (update->notice) {
    case GH_RELAY_NOTICE_EOSE:
      if (relay->managed && !update->authenticated)
        break;
      room_set_read(room, GH_NIP29_READ_LIVE, NULL);
      room->backfilled = TRUE;
      if (!update->incomplete && !room->sync_failed && room->cursor == 0)
        room->history_state = HISTORY_COMPLETE;
      /* The backfill is complete (paged past the relay's cap): what it
       * stored has nothing missing before it. An incomplete one keeps the
       * cursor for as long as this REQ lives -- live messages included, or
       * the first one would move it past the unfetched stretch (review B1)
       * -- so the next REQ asks for that stretch again. */
      if (!room->sync_failed || update->incomplete)
        room->catchup_partial = update->incomplete;
      if (update->incomplete) {
        gh_diagnostics_record_default(GH_DIAGNOSTIC_COMPONENT_NIP29,
                                      GH_DIAGNOSTIC_EVENT_HISTORY_PARTIAL,
                                      GH_DIAGNOSTIC_RESULT_FAILED);
        room->sync_failed = TRUE;
        room->reaction_sync_failed = TRUE;
        g_message("Groundhog could not fetch every older message of a group; its read "
                  "cursor stays where it was");
      } else {
        if (!room->sync_failed && room->sync_cursor > room->cursor)
          room->cursor = room->sync_cursor;
        if ((relay->managed || self->reactions) && !room->reaction_sync_failed)
          room->reaction_cursor = MAX(room->reaction_cursor, relay->managed ? room->reaction_sync_cursor
            : MAX(room->reaction_sync_cursor, now_unix(self)));
      }
      room_save(room);
      history_refresh_availability(room);
      break;
    case GH_RELAY_NOTICE_CLOSED:
      room_set_read(room, gh_relay_auth_is_required(update->detail)
                            ? GH_NIP29_READ_AUTH_REQUIRED : GH_NIP29_READ_REFUSED,
                    update->detail);
      break;
    case GH_RELAY_NOTICE_DISCONNECTED:
    case GH_RELAY_NOTICE_ERROR:
      if (room->read != GH_NIP29_READ_AUTH_REQUIRED && room->read != GH_NIP29_READ_REFUSED)
        room_set_read(room, GH_NIP29_READ_DISCONNECTED, NULL);
      break;
    default:
      break;
    }
  }
  if (settled)
    relay_resubscribe(relay);
}

static void
queued_update_free(gpointer data)
{
  QueuedUpdate *queued = data;
  g_free((gchar *)queued->update.url);
  g_free((gchar *)queued->update.event_json);
  g_free((gchar *)queued->update.event_id);
  g_free((gchar *)queued->update.detail);
  g_free(queued);
}

static LiveDelivery *
live_delivery_ref(LiveDelivery *delivery)
{
  delivery->refs++;
  return delivery;
}

static void
live_delivery_unref(LiveDelivery *delivery)
{
  if (--delivery->refs == 0) {
    g_queue_clear_full(&delivery->forum_retries, g_free);
    g_queue_clear_full(&delivery->queued, queued_update_free);
    g_object_unref(delivery->cancellable);
    g_free(delivery);
  }
}

static void
drain_live_delivery(LiveDelivery *delivery)
{
  if (delivery->delivering)
    return;
  live_delivery_ref(delivery);
  delivery->delivering = TRUE;
  while (delivery->relay && !delivery->pending && !delivery->overflowed) {
    g_autofree ForumPending *retry = g_queue_pop_head(&delivery->forum_retries);
    if (retry) {
      if (now_unix(delivery->relay->service) - retry->received < 24 * 60 * 60) {
        delivery->retry_received = retry->received;
        relay_event(delivery->relay, retry->json, retry->id, retry->history);
        delivery->retry_received = 0;
      }
      continue;
    }
    QueuedUpdate *queued = g_queue_pop_head(&delivery->queued);
    if (!queued)
      break;
    delivery->bytes -= queued->bytes;
    deliver_scope_update(delivery->relay, &queued->update);
    queued_update_free(queued);
  }
  delivery->delivering = FALSE;
  if (delivery->relay && !delivery->pending) {
    Relay *relay = delivery->relay;
    if (!delivery->overflowed) {
      gh_relay_scope_pause_backfill(relay->scope, FALSE);
    } else if (delivery->reached_eose) {
      if (relay->parent)
        batch_schedule(relay);
      else
        relay_resubscribe(relay);
    } else {
      /* Reopening the same incomplete catch-up would deliver the same
       * oversized answer again. Keep the old cursor and report a gap. */
      g_autoptr(GPtrArray) rooms = relay_rooms(relay);
      for (guint i = 0; i < rooms->len; i++)
        g_object_ref(rooms->pdata[i]);
      g_ptr_array_set_free_func(rooms, g_object_unref);
      relay_close(relay);
      if (relay->parent && !relay->parent->batch_idle && relay->parent->epoch)
        relay->parent->batch_idle = g_idle_add(start_batches, relay->parent);
      for (guint i = 0; i < rooms->len; i++) {
        GhNip29Room *room = rooms->pdata[i];
        room->catchup_partial = TRUE;
        room_save(room);
        room_set_read(room, GH_NIP29_READ_DISCONNECTED, NULL);
        history_refresh_availability(room);
      }
    }
  }
  live_delivery_unref(delivery);
}

static void
on_scope_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  Relay *relay = data;
  if (relay->scope != scope)
    return;
  if (!gh_store_has_worker(relay->service->store)) {
    deliver_scope_update(relay, update);
    return;
  }
  if (!relay->delivery) {
    relay->delivery = g_new0(LiveDelivery, 1);
    relay->delivery->refs = 1;
    relay->delivery->relay = relay;
    relay->delivery->cancellable = g_cancellable_new();
  }
  LiveDelivery *delivery = relay->delivery;
  if (delivery->overflowed)
    return;
  if (update->notice == GH_RELAY_NOTICE_EOSE)
    delivery->reached_eose = TRUE;
  else if (update->notice == GH_RELAY_NOTICE_CLOSED ||
           update->notice == GH_RELAY_NOTICE_DISCONNECTED)
    delivery->reached_eose = FALSE;
  if (!delivery->delivering && !delivery->pending && g_queue_is_empty(&delivery->queued)) {
    live_delivery_ref(delivery);
    delivery->delivering = TRUE;
    deliver_scope_update(relay, update);
    delivery->delivering = FALSE;
    drain_live_delivery(delivery);
    live_delivery_unref(delivery);
    return;
  }
  gsize bytes = sizeof(QueuedUpdate) +
    (update->url ? strlen(update->url) : 0) + (update->event_json ? strlen(update->event_json) : 0) +
    (update->event_id ? strlen(update->event_id) : 0) + (update->detail ? strlen(update->detail) : 0);
  /* Freeze both cursors on overflow. No terminal notice needs to fit. */
  const gsize limit = 4u * 1024 * 1024;
  if (bytes > limit || delivery->bytes > limit - bytes) {
    delivery->overflowed = TRUE;
    g_queue_clear_full(&delivery->queued, queued_update_free);
    delivery->bytes = 0;
    g_autoptr(GPtrArray) rooms = relay_rooms(relay);
    for (guint i = 0; i < rooms->len; i++) {
      GhNip29Room *room = g_ptr_array_index(rooms, i);
      room->sync_failed = TRUE;
      room->reaction_sync_failed = TRUE;
    }
    g_message("Groundhog could not keep up with a group relay; history may be incomplete");
    return;
  }
  QueuedUpdate *queued = g_new(QueuedUpdate, 1);
  *queued = (QueuedUpdate){ *update, bytes };
  queued->update.url = g_strdup(update->url);
  queued->update.event_json = g_strdup(update->event_json);
  queued->update.event_id = g_strdup(update->event_id);
  queued->update.detail = g_strdup(update->detail);
  delivery->bytes += bytes;
  g_queue_push_tail(&delivery->queued, queued);
  drain_live_delivery(delivery);
}

/* ---- Operations -------------------------------------------------------------------------- */

static GhNip29Room *
room_for_op(GhNip29Service *self, GhNip29Op *op)
{
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(gh_nip29_op_get_relay_url(op),
                                                          gh_nip29_op_get_group_id(op), NULL);
  return key ? g_hash_table_lookup(self->by_key, key) : NULL;
}

static void
apply_join_result(GhNip29Room *room, GhNip29Op *op)
{
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  const gchar *message = gh_nip29_op_get_relay_message(op);
  if (room->join != GH_NIP29_JOIN_REQUESTING && room->join != GH_NIP29_JOIN_PENDING &&
      room->join != GH_NIP29_JOIN_NOT_SENT)
    return; /* evidence (a 9000, a 39002) or a leave already decided */
  switch (result) {
  case GH_NIP29_OP_ACCEPTED:
  case GH_NIP29_OP_DUPLICATE:
    room_set_join(room, GH_NIP29_JOIN_MEMBER, 0, NULL);
    break;
  case GH_NIP29_OP_PENDING_APPROVAL:
    room_set_join(room, GH_NIP29_JOIN_PENDING, 0, message);
    break;
  case GH_NIP29_OP_REJECTED:
    /* A closed group refuses a request without a code: its 39000 tells
     * CLOSED from DENIED (room_sync_metadata() moves one to the other). The
     * answer comes on the publish connection and the group state on the
     * REQ's, so the refusal can come first, even when the relay sent the
     * state first (nostrc-kfso). While the REQ has not answered, the room
     * keeps reading the group state until its EOSE; nothing else of the
     * group is read. */
    if (!room->join_with_code &&
        (room->read == GH_NIP29_READ_SYNCING || room->read == GH_NIP29_READ_DISCONNECTED))
      room->awaiting_state = TRUE;
    room_set_join(room, room->closed && !room->join_with_code ? GH_NIP29_JOIN_CLOSED
                                                              : GH_NIP29_JOIN_DENIED,
                  0, message);
    /* Not reading messages, even while its state is still read. */
    room_set_read(room, GH_NIP29_READ_IDLE, NULL);
    break;
  case GH_NIP29_OP_NOT_SENT:
    room_set_join(room, GH_NIP29_JOIN_NOT_SENT, 0, message);
    break;
  case GH_NIP29_OP_CANCELLED:
    room_set_join(room, GH_NIP29_JOIN_NONE, 0, NULL);
    break;
  default:
    if (room->join == GH_NIP29_JOIN_NOT_SENT) /* a retry is under way */
      room_set_join(room, GH_NIP29_JOIN_REQUESTING, 0, NULL);
    break;
  }
}

static void
apply_leave_result(GhNip29Room *room, GhNip29Op *op)
{
  if (room->join != GH_NIP29_JOIN_LEAVING)
    return;
  switch (gh_nip29_op_get_result(op)) {
  case GH_NIP29_OP_ACCEPTED:
  case GH_NIP29_OP_DUPLICATE:
    room_set_join(room, GH_NIP29_JOIN_LEFT, 0, NULL);
    break;
  case GH_NIP29_OP_REJECTED:
  case GH_NIP29_OP_NOT_SENT:
  case GH_NIP29_OP_CANCELLED:
  case GH_NIP29_OP_PENDING_APPROVAL:
    /* Still in the group: the relay did not let the account out. */
    room_set_join(room, GH_NIP29_JOIN_MEMBER, 0, gh_nip29_op_get_relay_message(op));
    break;
  default:
    break;
  }
}

/* The worker does not access the live room or model. Forget before deleting
 * the group row, so the store can still scope its read-state cleanup. */
static gboolean
persist_room_removal(GhStore *store, gint64 id, GError **error)
{
  if (id <= 0)
    return TRUE;
  if (!gh_store_begin(store, error))
    return FALSE;
  if (!gh_store_forget_conversation(store, id, error) ||
      !gh_store_nip29_delete_group(store, id, error)) {
    gh_store_rollback(store);
    return FALSE;
  }
  return gh_store_commit(store, error);
}

static void
project_room_removal(GhNip29Room *room)
{
  if (!room->service)
    return;
  g_autoptr(GhNip29Service) self = g_object_ref(room->service);
  g_autoptr(GhNip29Room) hold = g_object_ref(room);
  g_autofree gchar *url = g_strdup(room_relay(room));
  gboolean awaiting = room->awaiting_state;
  room->awaiting_state = FALSE;
  guint position = 0;
  if (g_ptr_array_find(self->rooms, room, &position)) {
    g_hash_table_remove(self->by_key, room->key);
    g_hash_table_remove(self->by_room_id, room->room_id);
    thread_cancel(room);
    room->service = NULL;
    room_show(self, room, FALSE);
    g_ptr_array_remove(self->rooms, room);
  }
  if (self->conversations)
    gh_conversation_store_remove(self->conversations, room->room_id);
  Relay *relay = awaiting && self->relays ? g_hash_table_lookup(self->relays, url) : NULL;
  if (relay)
    relay_resubscribe(relay);
}

typedef struct {
  GhNip29Room *room;
  GTask *task;
  gint64 id;
} RoomRemoval;

static gboolean
write_room_removal(GhStore *store, gpointer data, GError **error)
{
  RoomRemoval *removal = data;
  return persist_room_removal(store, removal->id, error);
}

static void
room_removal_done(gpointer data, const GError *error)
{
  RoomRemoval *removal = data;
  GhNip29Room *room = removal->room;
  room->removing = FALSE;
  if (!error)
    project_room_removal(room);
  else if (room->service)
    room_save(room); /* restore the coalesced save canceled by removal */
  if (removal->task) {
    if (error)
      g_task_return_error(removal->task, g_error_copy(error));
    else
      g_task_return_boolean(removal->task, TRUE);
  } else if (error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    g_message("Groundhog could not drop a group the relay did not create: %s", error->message);
  }
}

static void
room_removal_free(gpointer data)
{
  RoomRemoval *removal = data;
  g_clear_object(&removal->task);
  g_object_unref(removal->room);
  g_free(removal);
}

static void
queue_room_removal(GhNip29Room *room, GTask *task)
{
  GhStore *store = room->service->store;
  room_save_cancel(room);
  room->removing = TRUE;
  RoomRemoval *removal = g_new0(RoomRemoval, 1);
  removal->task = task ? g_object_ref(task) : NULL;
  removal->room = g_object_ref(room);
  removal->id = room->conversation_id;
  if (gh_store_has_worker(store)) {
    gh_store_submit_metadata(store, write_room_removal, room_removal_done, removal,
                             room_removal_free);
  } else {
    g_autoptr(GError) error = NULL;
    write_room_removal(store, removal, &error);
    room_removal_done(removal, error);
    room_removal_free(removal);
  }
}

/* A group the relay did not create is not kept: its record and room go
 * after the store worker commits their removal. */
static gboolean
room_discard_now(gpointer data)
{
  GhNip29Room *room = data;
  room->discard_idle = 0;
  if (room->service && room->service->store && !room->removing && room->join == GH_NIP29_JOIN_NONE)
    queue_room_removal(room, NULL);
  return G_SOURCE_REMOVE;
}

/* The metadata chosen for a new group, sent as its first edit (9002). */
static void
room_send_create_meta(GhNip29Room *room)
{
  g_autofree gchar *meta = g_steal_pointer(&room->create_meta);
  if (!meta)
    return;
  room_save(room);
  g_autoptr(JsonParser) parser = json_parser_new();
  if (!json_parser_load_from_data(parser, meta, -1, NULL) ||
      !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
    return;
  JsonObject *object = json_node_get_object(json_parser_get_root(parser));
  g_autoptr(GhNip29Metadata) metadata = gh_nip29_metadata_new();
  metadata->name = g_strdup(json_object_get_string_member_with_default(object, "name", NULL));
  metadata->about = g_strdup(json_object_get_string_member_with_default(object, "about", NULL));
  metadata->is_private = json_object_get_boolean_member_with_default(object, "private", FALSE);
  metadata->is_closed = json_object_get_boolean_member_with_default(object, "closed", FALSE);
  GhNip29TemplateContext context;
  g_autoptr(GError) error = NULL;
  room_context(room, &context);
  g_autofree gchar *edit = gh_nip29_template_edit_metadata(room->key, &context, metadata, NULL,
                                                           &error);
  if (edit && gh_store_has_worker(room->service->store) && !room->intent) {
    queue_room_intent(room, GH_NIP29_JOIN_NONE, edit, context.created_at, FALSE, FALSE, 0, NULL);
    return;
  }
  g_autoptr(GhNip29Op) op = edit ? room_enqueue(room, edit, &error) : NULL;
  if (!op)
    g_message("Groundhog could not name a new group: %s", error ? error->message : "unknown");
}

static void
apply_create_result(GhNip29Room *room, GhNip29Op *op)
{
  if (room->join != GH_NIP29_JOIN_CREATING)
    return;
  GhNip29Service *self = room->service;
  switch (gh_nip29_op_get_result(op)) {
  case GH_NIP29_OP_ACCEPTED:
  case GH_NIP29_OP_DUPLICATE: /* the relay already has this very request */
    /* The relay made the account the group's admin; its snapshots follow. */
    room_set_join(room, GH_NIP29_JOIN_MEMBER, 0, NULL);
    if (self)
      gh_conversation_store_ensure_group(self->conversations, room->room_id, room->name);
    room_send_create_meta(room);
    break;
  case GH_NIP29_OP_REJECTED:
  case GH_NIP29_OP_NOT_SENT:
  case GH_NIP29_OP_CANCELLED:
  case GH_NIP29_OP_PENDING_APPROVAL:
    g_clear_pointer(&room->create_meta, g_free);
    room_set_join(room, GH_NIP29_JOIN_NONE, 0, gh_nip29_op_get_relay_message(op));
    if (!room->discard_idle)
      room->discard_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, room_discard_now,
                                           g_object_ref(room), g_object_unref);
    break;
  default:
    break;
  }
}

/* The local echo of a chat message shows its honest status. */
static void
apply_message_status(GhNip29Service *self, GhNip29Op *op)
{
  GhNip29Room *room = room_for_op(self, op);
  GhConversation *conversation = room && room->buzz_managed
    ? gh_conversation_store_lookup(self->conversations, room->room_id) : NULL;
  const gchar *id = gh_nip29_op_get_event_id(op);
  GhMessage *message = room && room->buzz_managed
    ? (conversation ? gh_conversation_lookup_message(conversation, id) : NULL)
    : gh_conversation_store_lookup_message(self->conversations, id);
  if (message)
    gh_message_set_status(message, gh_nip29_op_result_to_message_status(
                                     gh_nip29_op_get_result(op), running(self)));
}

static void
on_op_changed(GhNip29Outbox *outbox, GhNip29Op *op, gpointer data)
{
  GhNip29Service *self = data;
  (void)outbox;
  GhNip29Room *room = room_for_op(self, op);
  gint kind = gh_nip29_op_get_kind(op);
  if (kind >= NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE && kind <= NOSTR_KIND_SIMPLE_GROUP_REPLY)
    apply_message_status(self, op);
  if (!room)
    return;
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  if (room->buzz_forum && room->buzz_access && kind >= GH_BUZZ_KIND_FORUM_POST &&
      kind <= GH_BUZZ_KIND_FORUM_COMMENT &&
      (result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE)) {
    const gchar *wire = gh_nip29_op_get_signed_json(op);
    g_autoptr(NostrEvent) event = nostr_event_new();
    if (wire && nostr_event_deserialize_signed(event, wire, NULL) == NOSTR_EVENT_VALIDATION_OK &&
        g_strcmp0(nostr_event_get_pubkey(event), self->account) == 0) {
      if (kind == GH_BUZZ_KIND_FORUM_VOTE)
        forum_admit_vote(room, event, NULL);
      else {
        /* A matching OK proves this ID, not a gap-free subscription prefix. */
        g_autoptr(GhMessage) message = room_new_message(room, wire, NULL);
        if (message)
          gh_nip29_room_admit_history_lookup(room, message, NULL);
      }
    }
    return;
  }
  if (room->buzz_managed && room->buzz_access && kind == GH_BUZZ_KIND_EDIT &&
      (result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE)) {
    const gchar *wire = gh_nip29_op_get_signed_json(op);
    g_autofree gchar *known = gh_store_buzz_lookup_edit_event(self->store, room->conversation_id,
      gh_nip29_op_get_event_id(op), NULL);
    if (!known && wire) {
      NostrEvent *event = nostr_event_new();
      GhBuzzEdit edit;
      if (nostr_event_deserialize_signed(event, wire, NULL) == NOSTR_EVENT_VALIDATION_OK &&
          gh_buzz_wire_edit(event, &edit))
        room_recover_edit(room, edit.target);
      nostr_event_free(event);
    }
    return;
  }
  if (room->buzz_managed &&
      (kind == NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST || kind == NOSTR_KIND_SIMPLE_GROUP_LEAVE_REQUEST)) {
    gboolean accepted = result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE;
    if (accepted || result == GH_NIP29_OP_REJECTED || result == GH_NIP29_OP_NOT_SENT ||
        result == GH_NIP29_OP_CANCELLED || result == GH_NIP29_OP_PENDING_APPROVAL) {
      if (kind == NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST)
        room->buzz_join_id[0] = 0;
      if (accepted)
        g_signal_emit(self, managed_membership_changed, 0, room_relay(room), room_group_id(room),
                        kind == NOSTR_KIND_SIMPLE_GROUP_LEAVE_REQUEST);
      else if (kind == NOSTR_KIND_SIMPLE_GROUP_LEAVE_REQUEST && room->buzz_access)
        room_set_join(room, GH_NIP29_JOIN_MEMBER, 0, NULL);
    }
    return;
  }
  if (kind == NOSTR_KIND_DELETION && room->buzz_managed && room->buzz_access &&
      (result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE)) {
    const gchar *wire = gh_nip29_op_get_signed_json(op);
    g_autoptr(NostrEvent) event = nostr_event_new();
    GhConversation *conversation = gh_conversation_store_lookup(self->conversations, room->room_id);
    if (conversation && wire &&
        nostr_event_deserialize_signed(event, wire, NULL) == NOSTR_EVENT_VALIDATION_OK) {
      const gchar *target = first_tag_value(event, "e");
      g_autoptr(GError) error = NULL;
      if (target && gh_conversation_lookup_message(conversation, target) &&
          !room_buzz_delete_target(room, event, wire, target, FALSE, &error))
        g_message("Groundhog could not store a Workspace deletion: %s",
                  error ? error->message : "unknown error");
    }
    return;
  }
  if (kind == NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT &&
      (result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE)) {
    /* Our own deletion, accepted: at once, before the relay echoes it. */
    NostrEvent *event = nostr_event_new();
    if (gh_nip29_op_get_signed_json(op) &&
        nostr_event_deserialize_signed(event, gh_nip29_op_get_signed_json(op), NULL) ==
          NOSTR_EVENT_VALIDATION_OK) {
      if (room->buzz_managed && room->buzz_access)
        room_buzz_moderation(room, event, gh_nip29_op_get_signed_json(op));
      else if (!room->buzz_managed) {
        NostrTags *tags = nostr_event_get_tags(event);
        for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
          NostrTag *tag = nostr_tags_get(tags, i);
          if (nostr_tag_size(tag) >= 2 && g_strcmp0(nostr_tag_get(tag, 0), "e") == 0)
            room_forget_event(room, nostr_tag_get(tag, 1));
        }
      }
    }
    nostr_event_free(event);
  }
  if (kind == NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP &&
      gh_nip29_op_get_outbox_id(op) == room->create_op)
    apply_create_result(room, op);
  else if (kind == NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST &&
      gh_nip29_op_get_outbox_id(op) == room->join_op)
    apply_join_result(room, op);
  else if (kind == NOSTR_KIND_SIMPLE_GROUP_LEAVE_REQUEST &&
           gh_nip29_op_get_outbox_id(op) == room->leave_op)
    apply_leave_result(room, op);
}

static gboolean
check_active(GhNip29Service *self, GError **error)
{
  if (self->generation)
    return TRUE;
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                      "This account is not the active account");
  return FALSE;
}

/* The template context: the account, now, and the room's timeline. */
static void
room_context(GhNip29Room *room, GhNip29TemplateContext *context)
{
  gsize n = 0;
  const GhNip29TimelineRef *refs = gh_nip29_timeline_get_refs(room->timeline, &n);
  context->author_pubkey = room->service->account;
  context->created_at = now_unix(room->service);
  context->recent = refs;
  context->n_recent = n;
}

static void
room_remember_operation(GhNip29Room *room, GhNip29Op *op, const gchar *unsigned_json)
{
  /* Own events occupy slots of the timeline window (gh-nip29-template.h). */
  const gchar *id = gh_nip29_op_get_event_id(op);
  NostrEvent *event = nostr_event_new();
  if (nostr_event_deserialize_unsigned(event, unsigned_json, NULL) == NOSTR_EVENT_VALIDATION_OK &&
      gh_nip29_timeline_add(room->timeline, id, room->service->account, nostr_event_get_created_at(event)))
    room_save(room);
  nostr_event_free(event);
}

static GhNip29Op *
room_enqueue(GhNip29Room *room, const gchar *unsigned_json, GError **error)
{
  GhNip29Service *self = room->service;
  if (!unsigned_json)
    return NULL;
  if (room->conversation_id <= 0)
    room_save_flush(room);
  GhNip29Op *op = gh_nip29_outbox_enqueue(self->outbox, room->conversation_id, unsigned_json,
                                          error);
  if (!op)
    return NULL;
  room_remember_operation(room, op, unsigned_json);
  return op;
}

/* ---- Public: rooms ------------------------------------------------------------------------ */

static void
room_show(GhNip29Service *self, GhNip29Room *room, gboolean show)
{
  guint pos;
  if (show == room->listed)
    return;
  room->listed = show;
  if (show) {
    g_ptr_array_add(self->visible, room);
    g_list_model_items_changed(G_LIST_MODEL(self), self->visible->len - 1, 0, 1);
  } else {
    if (!g_ptr_array_find(self->visible, room, &pos))
      return;
    g_ptr_array_remove_index(self->visible, pos);
    g_list_model_items_changed(G_LIST_MODEL(self), pos, 1, 0);
  }
}

static GhNip29Room *
room_new(GhNip29Service *self, const GhNip29GroupKey *key)
{
  GhNip29Room *room = g_object_new(GH_TYPE_NIP29_ROOM, NULL);
  room->service = self;
  room->key = gh_nip29_group_key_copy(key);
  room->room_id = gh_message_nip29_room_id(gh_nip29_group_key_get_relay_url(key),
                                           gh_nip29_group_key_get_group_id(key));
  room->relay_pubkey = g_strdup("");
  room->timeline = gh_nip29_timeline_new();
  room->join = GH_NIP29_JOIN_NONE;
  room->read = GH_NIP29_READ_IDLE;
  room->key_state = GH_NIP29_RELAY_KEY_UNKNOWN;
  room->members = GH_NIP29_MEMBERS_UNAVAILABLE;
  g_ptr_array_add(self->rooms, room);
  g_hash_table_insert(self->by_key, room->key, room);
  g_hash_table_insert(self->by_room_id, room->room_id, room);
  Relay *relay = relay_get(self, room_relay(room));
  room->buzz_managed = relay->managed;
  room_show(self, room, !relay->managed);
  return room;
}

static gboolean
parse_join(const gchar *nick, GhNip29JoinState *join)
{
  GEnumClass *joins = g_type_class_ref(GH_TYPE_NIP29_JOIN_STATE);
  GEnumValue *value = nick ? g_enum_get_value_by_nick(joins, nick) : NULL;
  if (value)
    *join = value->value;
  g_type_class_unref(joins);
  return value != NULL;
}

/* A stored group: its record re-read, its snapshots admitted again (their
 * signatures are checked again, against the pinned key). */
static void
room_restore(GhNip29Service *self, const GhStoreNip29Group *stored)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(stored->relay_url, stored->group_id,
                                                          &error);
  if (!key || g_hash_table_contains(self->by_key, key)) {
    if (error)
      g_warning("Groundhog skipped a stored group: %s", error->message);
    return;
  }
  GhNip29Room *room = room_new(self, key);
  room->conversation_id = stored->conversation_id;
  g_autoptr(JsonParser) parser = json_parser_new();
  JsonObject *record = NULL;
  if (stored->state_json && json_parser_load_from_data(parser, stored->state_json, -1, NULL) &&
      JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
    record = json_node_get_object(json_parser_get_root(parser));
  if (record && json_object_get_int_member_with_default(record, "v", 0) == RECORD_VERSION) {
    GhNip29JoinState join = GH_NIP29_JOIN_NONE;
    if (parse_join(json_object_get_string_member_with_default(record, "join", NULL), &join))
      room->join = join;
    room->evidence_at = json_object_get_int_member_with_default(record, "evidence_at", 0);
    room->left_at = json_object_get_int_member_with_default(record, "left_at", 0);
    room->join_with_code = json_object_get_boolean_member_with_default(record, "join_code", FALSE);
    room->join_op = json_object_get_int_member_with_default(record, "join_op", 0);
    room->leave_op = json_object_get_int_member_with_default(record, "leave_op", 0);
    room->create_op = json_object_get_int_member_with_default(record, "create_op", 0);
    room->create_meta = g_strdup(json_object_get_string_member_with_default(record,
                                                                            "create_meta", NULL));
    room->detail = g_strdup(json_object_get_string_member_with_default(record, "detail", NULL));
    room->cursor = json_object_get_int_member_with_default(record, "cursor", 0);
    room->reaction_cursor = json_object_get_int_member_with_default(record, "reaction_cursor", 0);
    room->history_oldest = json_object_get_int_member_with_default(record, "oldest_until", 0);
    const gchar *history_state =
      json_object_get_string_member_with_default(record, "history_state", "incomplete");
    room->history_state = g_strcmp0(history_state, "complete") == 0 ? HISTORY_COMPLETE
                          : g_strcmp0(history_state, "partial") == 0 ? HISTORY_PARTIAL
                                                                    : HISTORY_INCOMPLETE;
    room->catchup_partial = json_object_get_boolean_member_with_default(record, "catchup_partial", FALSE);
    room->backfilled = json_object_get_boolean_member_with_default(record, "backfilled", FALSE);
    room->joined_at = json_object_get_int_member_with_default(record, "joined_at", 0);
    JsonArray *timeline = json_object_has_member(record, "timeline")
                            ? json_object_get_array_member(record, "timeline") : NULL;
    for (guint i = 0; timeline && i < json_array_get_length(timeline); i++) {
      JsonArray *entry = json_array_get_array_element(timeline, i);
      if (entry && json_array_get_length(entry) == 3)
        gh_nip29_timeline_add(room->timeline, json_array_get_string_element(entry, 0),
                              json_array_get_string_element(entry, 1),
                              json_array_get_int_element(entry, 2));
    }
  }
  if (stored->relay_pubkey && *stored->relay_pubkey) {
    Relay *relay = relay_get(self, stored->relay_url);
    room_set_relay_key(room, stored->relay_pubkey);
    if (!relay->key)
      relay->key = g_strdup(stored->relay_pubkey);
    JsonArray *snapshots = record && json_object_has_member(record, "snapshots")
                             ? json_object_get_array_member(record, "snapshots") : NULL;
    for (guint i = 0; snapshots && i < json_array_get_length(snapshots); i++) {
      const gchar *json = json_array_get_string_element(snapshots, i);
      NostrEvent *event = nostr_event_new();
      if (json && nostr_event_deserialize_signed(event, json, NULL) == NOSTR_EVENT_VALIDATION_OK &&
          room_admit_snapshot(room, event, json) != ADMIT_DONE)
        g_debug("Groundhog dropped a stored group snapshot that no longer verifies");
      nostr_event_free(event);
    }
    for (guint i = 0; i < SNAPSHOTS; i++)
      g_clear_pointer(&room->held[i], g_free);
  }
  room_sync_metadata(room);
  /* Joined (or joining) groups are listed before their first message; one
   * the relay has not created yet only once it has. */
  if (!gh_nip29_service_is_managed(self, room_relay(room)) &&
      ((join_subscribed(room->join) && room->join != GH_NIP29_JOIN_CREATING) ||
       room->join == GH_NIP29_JOIN_DENIED ||
       room->join == GH_NIP29_JOIN_CLOSED || room->join == GH_NIP29_JOIN_NOT_SENT))
    gh_conversation_store_ensure_group(self->conversations, room->room_id, room->name);
  history_refresh_availability(room);
}

/* The ops of the restored groups may have moved on after their last save. */
static void
reconcile_ops(GhNip29Service *self)
{
  g_autoptr(GPtrArray) ops = gh_nip29_outbox_dup_ops(self->outbox);
  for (guint i = 0; i < ops->len; i++)
    on_op_changed(self->outbox, g_ptr_array_index(ops, i), self);
}

static void
sync_all(GhNip29Service *self)
{
  g_autoptr(GList) relays = g_hash_table_get_values(self->relays);
  for (GList *l = relays; l; l = l->next)
    relay_resubscribe(l->data);
}

static void
update_activity(GhNip29Service *self)
{
  guint64 generation = 0;
  if (self->accounts &&
      gh_account_controller_get_state(self->accounts) == GH_ACCOUNT_STATE_ACTIVE) {
    const gchar *npub = gh_account_controller_get_active_npub(self->accounts);
    g_autofree gchar *active = npub ? gh_identity_pubkey_hex(npub) : NULL;
    if (g_strcmp0(active, self->account) == 0)
      generation = gh_account_controller_get_generation(self->accounts);
  }
  gboolean online = self->network && g_network_monitor_get_network_available(self->network);
  if (generation == self->generation && online == self->online)
    return;
  if (generation != self->generation) {
    /* Nothing of the old generation may complete in the new one. */
    GHashTableIter iter;
    gpointer value;
    g_hash_table_iter_init(&iter, self->relays);
    while (g_hash_table_iter_next(&iter, NULL, &value)) {
      Relay *relay = value;
      relay_close(relay);
      if (relay->key_fetch) {
        g_cancellable_cancel(relay->key_fetch);
        g_clear_object(&relay->key_fetch);
      }
    }
    for (guint i = 0; i < self->rooms->len; i++) {
      GhNip29Room *room = g_ptr_array_index(self->rooms, i);
      thread_cancel(room);
      history_close(room);
      if (room->intent)
        g_cancellable_cancel(room->intent);
    }
  } else if (!online) {
    for (guint i = 0; i < self->rooms->len; i++) {
      GhNip29Room *room = g_ptr_array_index(self->rooms, i);
      thread_cancel(room);
      /* Once EOSE has arrived, the page no longer depends on the relay. */
      if (!room->history_commit)
        history_close(room);
    }
  }
  self->generation = generation;
  self->online = online;
  sync_all(self);
  for (guint i = 0; i < self->rooms->len; i++)
    history_refresh_availability(g_ptr_array_index(self->rooms, i));
}

static void
on_accounts_changed(GhAccountController *accounts, gpointer data)
{
  (void)accounts;
  update_activity(data);
}

static void
on_network_changed(GNetworkMonitor *monitor, gboolean available, gpointer data)
{
  (void)monitor;
  (void)available;
  update_activity(data);
}

static gboolean
managed_target(const gchar *url, const gchar *id, gint kind, const gchar *event_id,
               const gchar *unsigned_json, gboolean *selected, gpointer data)
{
  GhNip29Service *self = data;
  Relay *relay = g_hash_table_lookup(self->relays, url);
  gboolean forum_kind = kind >= GH_BUZZ_KIND_FORUM_POST && kind <= GH_BUZZ_KIND_FORUM_COMMENT;
  if (!relay || !relay->managed)
    return kind != GH_BUZZ_KIND_EDIT && !forum_kind;
  *selected = TRUE;
  if (!relay->epoch || !self->generation || relay->generation != self->generation)
    return FALSE;
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(url, id, NULL);
  GhNip29Room *room = key ? g_hash_table_lookup(self->by_key, key) : NULL;
  if (!room)
    return FALSE;
  if (kind == NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP ||
      kind == NOSTR_KIND_SIMPLE_GROUP_EDIT_METADATA || kind == NOSTR_KIND_SIMPLE_GROUP_DELETE_GROUP ||
      kind == NOSTR_KIND_SIMPLE_GROUP_ADD_USER || kind == NOSTR_KIND_SIMPLE_GROUP_REMOVE_USER) {
    g_autoptr(GhBuzzWorkspace) workspace = g_weak_ref_get(&relay->admin_workspace);
    return workspace && (kind == NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP || room->buzz_access) &&
      gh_buzz_admin_allows_command(workspace, room, unsigned_json);
  }
  if (kind == NOSTR_KIND_SIMPLE_GROUP_JOIN_REQUEST)
    return room->buzz_join_id[0] && g_strcmp0(room->buzz_join_id, event_id) == 0;
  if (!room->buzz_access)
    return FALSE;
  if (kind == NOSTR_KIND_SIMPLE_GROUP_LEAVE_REQUEST)
    return TRUE;
  return !room->buzz_read_only &&
    ((room->buzz_forum ? forum_kind : kind == NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE) ||
     kind == GH_BUZZ_KIND_EDIT || kind == NOSTR_KIND_REACTION ||
     kind == NOSTR_KIND_DELETION || kind == NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT);
}

static void
managed_publish_refused(const gchar *url, const gchar *detail, gpointer data)
{
  g_signal_emit(data, managed_auth_refused, 0, url, detail);
}

/* §4.3/§4.4: when the account's AUTH state for a relay URL changes (e.g. the
 * signer becomes available after a prior failure, or the user approves a sign-in
 * prompt), rebuild the subscription so rooms stuck in AUTH_REQUIRED can recover.
 * Without this, the user sees only their own messages (local echo) while the
 * relay subscription stays dead (nostrc-qole). */
static void
on_auth_state_changed(GhNip29Service *self, const gchar *url)
{
  if (!running(self))
    return;
  Relay *relay = g_hash_table_lookup(self->relays, url);
  if (!relay || relay->managed || !relay->scope)
    return;
  /* Only rebuild when at least one room on this relay is stuck. */
  g_autoptr(GPtrArray) rooms = relay_rooms(relay);
  for (guint i = 0; i < rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(rooms, i);
    if (room->read == GH_NIP29_READ_AUTH_REQUIRED) {
      relay_resubscribe(relay);
      return;
    }
  }
}

GhNip29Service *
gh_nip29_service_new(const GhNip29ServiceConfig *config, GError **error)
{
  g_return_val_if_fail(config != NULL && config->store != NULL, NULL);
  g_return_val_if_fail(GH_IS_ACCOUNT_CONTROLLER(config->accounts), NULL);
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(config->conversations), NULL);
  g_return_val_if_fail(!config->scope_transport ||
                       (config->scope_transport->open && config->scope_transport->close), NULL);
  g_return_val_if_fail(!config->settings || G_IS_SETTINGS(config->settings), NULL);
  g_autoptr(GhNip29Service) self = g_object_new(GH_TYPE_NIP29_SERVICE, NULL);
  self->store = config->store;
  self->clock = gh_clock_ref(gh_store_get_clock(config->store));
  self->account = g_strdup(gh_store_get_account_pubkey(config->store));
  self->accounts = g_object_ref(config->accounts);
  self->policy = g_object_ref(gh_auth_policy_get_for_accounts(config->accounts));
  self->conversations = g_object_ref(config->conversations);
  self->reactions = config->reactions ? g_object_ref(config->reactions) : NULL;
  self->network = g_object_ref(config->network ? config->network
                                               : g_network_monitor_get_default());
  if (config->scope_transport) {
    self->scope_transport = *config->scope_transport;
    self->custom_scope = TRUE;
    if (config->scope_auth_transport) {
      self->scope_auth = *config->scope_auth_transport;
      self->has_scope_auth = TRUE;
    }
    self->scope_data = config->scope_transport_data;
  }
  self->http = gh_net_http_new(config->settings);

  /* Stored group rooms first, so the restored groups find their rooms. */
  self->rooms_store = gh_store_nip29_new(config->store);
  gh_store_nip29_set_workflow_pin_lookup(self->rooms_store, workflow_pin_for_room, self);
  if (!gh_store_nip29_attach(self->rooms_store, config->conversations, 0, error))
    return NULL;
  g_autoptr(GPtrArray) workspaces = gh_store_buzz_list_workspaces(config->store, error);
  if (!workspaces)
    return NULL;
  for (guint i = 0; i < workspaces->len; i++) {
    GhStoreBuzzWorkspace *row = g_ptr_array_index(workspaces, i);
    gh_nip29_service_register_managed(self, row->relay_url);
  }
  GhNip29OutboxConfig outbox = {
    .target_gate = managed_target,
    .target_data = self,
    .auth_refused = managed_publish_refused,
    .store = config->store,
    .accounts = config->accounts,
    .network = self->network,
    .transport = config->publish_transport,
    .auth_transport = config->publish_auth_transport,
    .transport_data = config->publish_transport_data,
    .publish_deadline = config->publish_deadline,
  };
  self->outbox = gh_nip29_outbox_new(&outbox, error);
  if (!self->outbox)
    return NULL;
  g_autoptr(GPtrArray) stored = gh_store_nip29_list_groups(config->store, error);
  if (!stored)
    return NULL;
  for (guint i = 0; i < stored->len; i++)
    room_restore(self, g_ptr_array_index(stored, i));
  self->op_handler = g_signal_connect(self->outbox, "op-changed", G_CALLBACK(on_op_changed),
                                      self);
  reconcile_ops(self);
  self->accounts_handler = g_signal_connect(self->accounts, "changed",
                                            G_CALLBACK(on_accounts_changed), self);
  self->network_handler = g_signal_connect(self->network, "network-changed",
                                           G_CALLBACK(on_network_changed), self);
  self->policy_handler = g_signal_connect_swapped(self->policy, "account-state-changed",
                                                  G_CALLBACK(on_auth_state_changed), self);
  update_activity(self);
  return g_steal_pointer(&self);
}

GhNip29Outbox *
gh_nip29_service_get_outbox(GhNip29Service *self)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  return self->outbox;
}

const gchar *
gh_nip29_service_get_account(GhNip29Service *self)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  return self->account;
}

GhNip29Room *
gh_nip29_service_lookup(GhNip29Service *self, const gchar *relay_url, const gchar *group_id)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(relay_url, group_id, NULL);
  GhNip29Room *room = key ? g_hash_table_lookup(self->by_key, key) : NULL;
  return room && room->listed ? g_object_ref(room) : NULL;
}

GhNip29Room *
gh_nip29_service_lookup_room(GhNip29Service *self, const gchar *room_id)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  GhNip29Room *room = room_id ? g_hash_table_lookup(self->by_room_id, room_id) : NULL;
  return room && room->listed ? g_object_ref(room) : NULL;
}

/* The room snapshot and operation id must survive the same crash cut.
 * Only immutable values below the owner references are used by the worker. */
typedef struct {
  GhNip29Room *room;
  GTask *task;
  GCancellable *cancel;
  guint64 generation, managed_epoch;
  gint64 evidence_at;
  gchar *relay, *group, *pubkey, *title, *record, *wire, *op_id;
  GhNip29JoinState state;
  gint64 at, room_id;
  gboolean invite, new_room, managed_join;
  gint admin_kind;
  GhStoreOutboxEntry *entry;
} RoomIntent;

static gboolean
persist_room_intent(GhStore *store, gpointer data, GError **error)
{
  RoomIntent *intent = data;
  if (g_cancellable_set_error_if_cancelled(intent->cancel, error))
    return FALSE;
  if (!intent->room_id &&
      !gh_store_nip29_save_room_snapshot(store, intent->relay, intent->group, intent->pubkey,
        intent->record, intent->title, &intent->room_id, error))
    return FALSE;
  if (!intent->wire)
    return !g_cancellable_set_error_if_cancelled(intent->cancel, error);
  gint64 id = 0;
  if (!gh_store_nip29_enqueue_operation(store, intent->room_id, intent->op_id, intent->wire,
                                        &id, error))
    return FALSE;
  if (intent->admin_kind) {
    intent->entry = gh_store_outbox_load(store, id, error);
    return intent->entry && !g_cancellable_set_error_if_cancelled(intent->cancel, error);
  }

  g_autoptr(JsonParser) parser = json_parser_new();
  if (!json_parser_load_from_data(parser, intent->record, -1, error))
    return FALSE;
  JsonNode *root = json_parser_get_root(parser);
  JsonObject *record = json_node_get_object(root);
  if (intent->state != GH_NIP29_JOIN_NONE)
    json_object_remove_member(record, "detail");
  if (intent->state == GH_NIP29_JOIN_LEAVING) {
    json_object_set_string_member(record, "join", "leaving");
    json_object_set_int_member(record, "leave_op", id);
    json_object_set_int_member(record, "left_at", intent->at);
  } else if (intent->state != GH_NIP29_JOIN_NONE) {
    gboolean create = intent->state == GH_NIP29_JOIN_CREATING;
    json_object_set_string_member(record, "join", create ? "creating" : "requesting");
    json_object_set_int_member(record, create ? "create_op" : "join_op", id);
    json_object_set_int_member(record, "joined_at", intent->at);
    if (!create)
      json_object_set_boolean_member(record, "join_code", intent->invite);
  } else if (intent->managed_join) {
    json_object_set_int_member(record, "join_op", id);
  }
  g_autofree gchar *updated = json_to_string(root, FALSE);
  if (!gh_store_nip29_save_room_snapshot(store, intent->relay, intent->group, intent->pubkey,
                                         updated, intent->title, NULL, error))
    return FALSE;
  intent->entry = gh_store_outbox_load(store, id, error);
  return intent->entry && !g_cancellable_set_error_if_cancelled(intent->cancel, error);
}

static void
room_intent_free(gpointer data)
{
  RoomIntent *intent = data;
  g_clear_object(&intent->task);
  g_object_unref(intent->cancel);
  g_object_unref(intent->room);
  g_free(intent->relay);
  g_free(intent->group);
  g_free(intent->pubkey);
  g_free(intent->title);
  g_free(intent->record);
  g_free(intent->wire);
  g_free(intent->op_id);
  if (intent->entry)
    gh_store_outbox_entry_free(intent->entry);
  g_free(intent);
}

static void
room_intent_done(gpointer data, const GError *error)
{
  RoomIntent *intent = data;
  GhNip29Room *room = intent->room;
  if (room->intent == intent->cancel)
    g_clear_object(&room->intent);
  g_autoptr(GhNip29Service) self = room->service ? g_object_ref(room->service) : NULL;
  g_autoptr(GError) stale = NULL;
  if (!self || self->generation != intent->generation || !self->outbox ||
      (intent->managed_epoch ?
        (!managed_relay(self, intent->relay, intent->generation, intent->managed_epoch) ||
         (intent->wire &&
          (intent->admin_kind ?
            !managed_target(intent->relay, intent->group, intent->admin_kind, NULL,
                            intent->wire, &(gboolean){FALSE}, self) :
            (intent->managed_join ? !room->buzz_join_id[0] : !room->buzz_access)))) :
        gh_nip29_service_is_managed(self, intent->relay)) ||
      g_cancellable_is_cancelled(intent->cancel)) {
    g_set_error_literal(&stale, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                        "The group request no longer belongs to the active account");
    error = stale;
  }

  g_autoptr(GhNip29Op) op = NULL;
  if (!error)
    room->conversation_id = intent->room_id;
  if (!error && intent->wire) {
    gint64 id = intent->entry->id;
    if (intent->state == GH_NIP29_JOIN_LEAVING) {
      room->leave_op = id;
      room->left_at = intent->at;
    } else if (intent->state != GH_NIP29_JOIN_NONE) {
      room->joined_at = intent->at;
      if (intent->state == GH_NIP29_JOIN_CREATING)
        room->create_op = id;
      else {
        room->join_op = id;
        room->join_with_code = intent->invite;
      }
    } else if (intent->managed_join) {
      room->join_op = id;
    }
    g_autoptr(GError) bad = NULL;
    op = gh_nip29_outbox_track_committed(self->outbox, intent->entry, intent->relay,
                                        intent->group, &bad);
    if (op) {
      intent->entry = NULL;
      if (room->service && intent->admin_kind && !intent->new_room)
        room_save(room); /* preserve changes coalesced while the intent was in flight */
      if (room->service && !intent->admin_kind) {
        room_remember_operation(room, op, intent->wire);
        if (intent->state == GH_NIP29_JOIN_REQUESTING)
          gh_conversation_store_ensure_group(self->conversations, room->room_id, room->name);
        /* New relay evidence can have completed a leave while storage worked. */
        if (intent->state != GH_NIP29_JOIN_NONE && room->evidence_at == intent->evidence_at)
          room_set_join(room, intent->state, 0, NULL);
        else
          room_save(room);
      }
    } else {
      stale = g_steal_pointer(&bad);
      error = stale;
    }
  }
  if (error && room->service) {
    gboolean cancelled = g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    if (intent->managed_join)
      room->buzz_join_id[0] = 0;
    if (intent->new_room) {
      project_room_removal(room); /* the transaction rolled back */
      room->join = GH_NIP29_JOIN_NOT_SENT;
    } else if (!cancelled && intent->state == GH_NIP29_JOIN_REQUESTING) {
      room_set_join(room, GH_NIP29_JOIN_NOT_SENT, 0, NULL);
    } else if (!cancelled) {
      room_save(room); /* resume writes coalesced during the operation */
    }
    if (!cancelled)
      g_message("Groundhog could not save a group request: %s", error->message);
  }
  room_notify(room, ROOM_PROP_JOIN_STATE);
  if (room->adoption_waiting && self && intent->managed_epoch) {
    room->adoption_waiting = FALSE;
    if (managed_relay(self, intent->relay, intent->generation, intent->managed_epoch))
      g_signal_emit(self, managed_room_prepared, 0, intent->relay, intent->group, !error);
  }
  if (intent->task) {
    if (error)
      g_task_return_error(intent->task, g_error_copy(error));
    else
      g_task_return_pointer(intent->task, g_steal_pointer(&op), g_object_unref);
  }
}

static void
queue_room_intent(GhNip29Room *room, GhNip29JoinState state, const gchar *wire,
                  gint64 at, gboolean invite, gboolean new_room, gint admin_kind, GTask *task)
{
  GhNip29Service *self = room->service;
  RoomIntent *intent = g_new0(RoomIntent, 1);
  intent->room = g_object_ref(room);
  intent->task = task ? g_object_ref(task) : NULL;
  intent->cancel = g_cancellable_new();
  intent->generation = self->generation;
  if (room->buzz_managed) {
    Relay *relay = g_hash_table_lookup(self->relays, room_relay(room));
    intent->managed_epoch = relay ? relay->epoch : 0;
    intent->managed_join = !admin_kind && state == GH_NIP29_JOIN_NONE && room->buzz_join_id[0];
  }
  intent->evidence_at = room->evidence_at;
  intent->relay = g_strdup(room_relay(room));
  intent->group = g_strdup(room_group_id(room));
  intent->pubkey = g_strdup(room->relay_pubkey);
  intent->title = g_strdup(room->name);
  intent->record = room_record(room);
  intent->op_id = gh_store_new_op_id();
  intent->wire = g_strdup(wire);
  intent->state = state;
  intent->at = at;
  intent->room_id = room->conversation_id;
  intent->invite = invite;
  intent->new_room = new_room;
  intent->admin_kind = admin_kind;
  room_save_cancel(room);
  room->intent = g_object_ref(intent->cancel);
  room->intent_state = state == GH_NIP29_JOIN_NONE ? room->join : state;
  gh_store_submit_metadata(self->store, persist_room_intent, room_intent_done, intent,
                           room_intent_free);
  room_notify(room, ROOM_PROP_JOIN_STATE);
}

static gboolean
relay_at_room_limit(Relay *relay)
{
  g_autoptr(GPtrArray) rooms = relay_rooms(relay);
  guint n = rooms->len;
  for (guint i = 0; i < relay->service->rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(relay->service->rooms, i);
    if (room->intent && !room_reads(room) && g_str_equal(room_relay(room), relay->url))
      n++;
  }
  return n >= GH_NIP29_SERVICE_MAX_GROUPS_PER_RELAY;
}

GhNip29Room *
gh_nip29_service_join(GhNip29Service *self, const gchar *relay_url, const gchar *group_id,
                      const gchar *reason, const gchar *invite_code, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  if (!check_active(self, error))
    return NULL;
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(relay_url, group_id, error);
  if (!key)
    return NULL;
  if (gh_nip29_service_is_managed(self, gh_nip29_group_key_get_relay_url(key))) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "Use the Workspace to manage this channel");
    return NULL;
  }
  GhNip29Room *room = g_hash_table_lookup(self->by_key, key);
  if (room && room->removing) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING, "This group is being removed");
    return NULL;
  }
  if (room && (room->intent || room->join == GH_NIP29_JOIN_MEMBER || room->join == GH_NIP29_JOIN_REQUESTING ||
               room->join == GH_NIP29_JOIN_PENDING))
    return g_object_ref(room);
  Relay *relay = g_hash_table_lookup(self->relays, gh_nip29_group_key_get_relay_url(key));
  if (relay && relay_at_room_limit(relay)) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_TOO_MANY_OPEN_FILES,
                "Groundhog follows at most %d groups on one relay",
                GH_NIP29_SERVICE_MAX_GROUPS_PER_RELAY);
    return NULL;
  }
  gboolean created = room == NULL;
  if (created)
    room = room_new(self, key);
  if (gh_store_has_worker(self->store)) {
    GhNip29TemplateContext context;
    room_context(room, &context);
    g_autofree gchar *wire = gh_nip29_template_join_request(room->key, &context, reason,
                                                            invite_code, error);
    if (!wire) {
      if (created)
        project_room_removal(room);
      return NULL;
    }
    g_object_ref(room);
    queue_room_intent(room, GH_NIP29_JOIN_REQUESTING, wire, context.created_at,
                      invite_code && *invite_code, created, 0, NULL);
    return room;
  }
  /* The group and its conversation are stored before anything is sent. */
  g_autofree gchar *record = room_record(room);
  gint64 conversation_id = 0;
  if (!gh_store_nip29_save_room_snapshot(self->store, room_relay(room), room_group_id(room),
                                 room->relay_pubkey, record, room->name, &conversation_id,
                                 error)) {
    if (created) {
      guint position = self->rooms->len - 1;
      g_hash_table_remove(self->by_key, room->key);
      g_hash_table_remove(self->by_room_id, room->room_id);
      room_show(self, room, FALSE);
      g_ptr_array_remove_index(self->rooms, position);
    }
    return NULL;
  }
  room->conversation_id = conversation_id;
  GhNip29TemplateContext context;
  room_context(room, &context);
  room->joined_at = context.created_at;
  g_autofree gchar *request = gh_nip29_template_join_request(room->key, &context, reason,
                                                             invite_code, error);
  g_autoptr(GhNip29Op) op = request ? room_enqueue(room, request, error) : NULL;
  if (!op)
    return NULL;
  room->join_op = gh_nip29_op_get_outbox_id(op);
  room->join_with_code = invite_code && *invite_code;
  gh_conversation_store_ensure_group(self->conversations, room->room_id, room->name);
  /* Subscribes to the relay (its scope is rebuilt for the new group). */
  room_set_join(room, GH_NIP29_JOIN_REQUESTING, 0, NULL);
  apply_join_result(room, op); /* it may have been answered already */
  return g_object_ref(room);
}

/* Stores a group record and lists a room for it (not its conversation). */
static GhNip29Room *
room_create_stored(GhNip29Service *self, const GhNip29GroupKey *key, GError **error)
{
  GhNip29Room *room = room_new(self, key);
  g_autofree gchar *record = room_record(room);
  gint64 conversation_id = 0;
  if (!gh_store_nip29_save_room_snapshot(self->store, room_relay(room), room_group_id(room),
                                 room->relay_pubkey, record, room->name, &conversation_id,
                                 error)) {
    guint position = self->rooms->len - 1;
    g_hash_table_remove(self->by_key, room->key);
    g_hash_table_remove(self->by_room_id, room->room_id);
    thread_cancel(room);
    room->service = NULL;
    room_show(self, room, FALSE);
    g_ptr_array_remove_index(self->rooms, position);
    return NULL;
  }
  room->conversation_id = conversation_id;
  return room;
}

gchar *
gh_nip29_new_group_id(void)
{
  g_autofree gchar *random = gh_store_new_op_id(); /* 32 lowercase hex, OS CSPRNG */
  return g_strndup(random, 16);
}

GhNip29Room *
gh_nip29_service_create_group(GhNip29Service *self, const gchar *relay_url,
                              const gchar *group_id, const GhNip29Metadata *metadata,
                              GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  if (!check_active(self, error))
    return NULL;
  g_autofree gchar *chosen = group_id && *group_id ? g_strdup(group_id) : gh_nip29_new_group_id();
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(relay_url, chosen, error);
  if (!key)
    return NULL;
  if (gh_nip29_service_is_managed(self, gh_nip29_group_key_get_relay_url(key))) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "Use the Workspace to manage this channel");
    return NULL;
  }
  if (g_hash_table_contains(self->by_key, key)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_EXISTS,
                        "This group is already in the list");
    return NULL;
  }
  Relay *relay = g_hash_table_lookup(self->relays, gh_nip29_group_key_get_relay_url(key));
  if (relay && relay_at_room_limit(relay)) {
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_TOO_MANY_OPEN_FILES,
                "Groundhog follows at most %d groups on one relay",
                GH_NIP29_SERVICE_MAX_GROUPS_PER_RELAY);
    return NULL;
  }
  gboolean worker = gh_store_has_worker(self->store);
  GhNip29Room *room = worker ? room_new(self, key) : room_create_stored(self, key, error);
  if (!room)
    return NULL;
  if (metadata) {
    g_autoptr(JsonBuilder) builder = json_builder_new();
    json_builder_begin_object(builder);
    if (metadata->name && *metadata->name) {
      json_builder_set_member_name(builder, "name");
      json_builder_add_string_value(builder, metadata->name);
    }
    if (metadata->about && *metadata->about) {
      json_builder_set_member_name(builder, "about");
      json_builder_add_string_value(builder, metadata->about);
    }
    json_builder_set_member_name(builder, "private");
    json_builder_add_boolean_value(builder, metadata->is_private);
    json_builder_set_member_name(builder, "closed");
    json_builder_add_boolean_value(builder, metadata->is_closed);
    json_builder_end_object(builder);
    g_autoptr(JsonNode) root = json_builder_get_root(builder);
    room->create_meta = json_to_string(root, FALSE);
  }
  GhNip29TemplateContext context;
  room_context(room, &context);
  room->joined_at = context.created_at;
  g_autofree gchar *request = gh_nip29_template_create_group(room->key, &context, NULL, error);
  if (worker) {
    if (!request) {
      project_room_removal(room);
      return NULL;
    }
    g_object_ref(room);
    queue_room_intent(room, GH_NIP29_JOIN_CREATING, request, context.created_at,
                      FALSE, TRUE, 0, NULL);
    return room;
  }
  g_autoptr(GhNip29Op) op = request ? room_enqueue(room, request, error) : NULL;
  if (!op) {
    room->join = GH_NIP29_JOIN_NONE;
    room->discard_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, room_discard_now,
                                         g_object_ref(room), g_object_unref);
    return NULL;
  }
  room->create_op = gh_nip29_op_get_outbox_id(op);
  /* Subscribes to the relay, which publishes the group's state once made. */
  room_set_join(room, GH_NIP29_JOIN_CREATING, 0, NULL);
  apply_create_result(room, op); /* it may have been answered already */
  return g_object_ref(room);
}

static gboolean
check_room(GhNip29Service *self, GhNip29Room *room, GError **error)
{
  if (GH_IS_NIP29_ROOM(room) && room->service == self)
    return check_active(self, error);
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                      "Not a group of this account");
  return FALSE;
}

GhNip29Op *
gh_nip29_service_leave(GhNip29Service *self, GhNip29Room *room, const gchar *reason,
                       GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  if (!check_room(self, room, error))
    return NULL;
  if (!join_subscribed(room->join) || room->join == GH_NIP29_JOIN_LEAVING ||
      room->join == GH_NIP29_JOIN_CREATING) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "The account is not in this group");
    return NULL;
  }
  GhNip29TemplateContext context;
  room_context(room, &context);
  g_autofree gchar *request = gh_nip29_template_leave_request(room->key, &context, reason, error);
  GhNip29Op *op = request ? room_enqueue(room, request, error) : NULL;
  if (!op)
    return NULL;
  room->leave_op = gh_nip29_op_get_outbox_id(op);
  room->left_at = context.created_at;
  room_set_join(room, GH_NIP29_JOIN_LEAVING, 0, NULL);
  apply_leave_result(room, op);
  return op;
}

void
gh_nip29_service_leave_async(GhNip29Service *self, GhNip29Room *room, const gchar *reason,
                             GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail(GH_IS_NIP29_SERVICE(self));
  g_autoptr(GTask) task = g_task_new(self, NULL, callback, data);
  g_task_set_source_tag(task, gh_nip29_service_leave_async);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *wire = NULL;
  if (!check_room(self, room, &error))
    goto fail;
  if (room->intent || room->removing || !join_subscribed(room->join) ||
      room->join == GH_NIP29_JOIN_LEAVING || room->join == GH_NIP29_JOIN_CREATING) {
    g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "The account cannot leave this group now");
    goto fail;
  }
  if (!gh_store_has_worker(self->store)) {
    GhNip29Op *op = gh_nip29_service_leave(self, room, reason, &error);
    if (!op)
      goto fail;
    g_task_return_pointer(task, op, g_object_unref);
    return;
  }
  if (room->buzz_managed) {
    Relay *relay = g_hash_table_lookup(self->relays, room_relay(room));
    if (!room->buzz_access || !relay ||
        !managed_relay(self, room_relay(room), self->generation, relay->epoch)) {
      g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                          "Workspace access changed");
      goto fail;
    }
  }
  GhNip29TemplateContext context;
  room_context(room, &context);
  wire = gh_nip29_template_leave_request(room->key, &context, reason, &error);
  if (wire) {
    queue_room_intent(room, GH_NIP29_JOIN_LEAVING, wire, context.created_at,
                      FALSE, FALSE, 0, task);
    return;
  }
  g_task_return_error(task, g_steal_pointer(&error));
  return;
fail:
  g_task_return_error(task, g_steal_pointer(&error));
}

GhNip29Op *
gh_nip29_service_leave_finish(GhNip29Service *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self) &&
                        g_async_result_is_tagged(result, gh_nip29_service_leave_async), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

static gboolean
can_send_chat(GhNip29Service *self, GhNip29Room *room, GError **error)
{
  if (!check_room(self, room, error))
    return FALSE;
  if (room->join == GH_NIP29_JOIN_MEMBER || room->join == GH_NIP29_JOIN_PENDING ||
      room->join == GH_NIP29_JOIN_REQUESTING)
    return TRUE;
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                      "Join the group before writing in it");
  return FALSE;
}

static GhNip29Op *
enqueue_chat(GhNip29Service *self, GhNip29Room *room, const gchar *chat,
             GError **error)
{
  GhNip29Op *op = room_enqueue(room, chat, error);
  if (!op)
    return NULL;
  g_autoptr(GError) echo_error = NULL;
  g_autoptr(GhMessage) echo = room_new_message(room, chat, &echo_error);
  if (!echo || gh_conversation_store_admit(self->conversations, echo, NULL, &echo_error) ==
                 GH_CONVERSATION_ADD_FAILED)
    g_warning("Groundhog could not list a sent group message: %s",
              echo_error ? echo_error->message : "unknown error");
  apply_message_status(self, op);
  return op;
}

GhNip29Op *
gh_nip29_service_send(GhNip29Service *self, GhNip29Room *room, const gchar *text,
                      GError **error)
{
  return gh_nip29_service_send_with_tags(self, room, text, NULL, error);
}

static GhNip29Op *
send_tagged_chat(GhNip29Service *self, GhNip29Room *room, const gchar *text,
                 GPtrArray *emoji, const NostrTags *thread_tags, NostrTag *imeta, GError **error)
{
  if (!can_send_chat(self, room, error))
    return NULL;
  GhNip29TemplateContext context;
  room_context(room, &context);
  g_autofree gchar *chat = gh_nip29_template_chat_media(room->key, &context, text, imeta, error);
  if (chat && (thread_tags || room->buzz_forum)) {
    NostrEvent *event = nostr_event_new();
    if (nostr_event_deserialize_unsigned(event, chat, NULL) != NOSTR_EVENT_VALIDATION_OK) {
      nostr_event_free(event);
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid chat template");
      return NULL;
    }
    if (room->buzz_forum)
      nostr_event_set_kind(event, thread_tags ? GH_BUZZ_KIND_FORUM_COMMENT : GH_BUZZ_KIND_FORUM_POST);
    NostrTags *existing = nostr_event_get_tags(event);
    for (gsize i = 0; thread_tags && i < nostr_tags_size(thread_tags); i++) {
      const NostrTag *tag = nostr_tags_get(thread_tags, i);
      NostrTag *copy = nostr_tag_new(nostr_tag_get(tag, 0), NULL);
      for (gsize k = 1; k < nostr_tag_size(tag); k++)
        nostr_tag_append(copy, nostr_tag_get(tag, k));
      nostr_tags_append(existing, copy);
    }
    g_free(chat);
    char *serialized = nostr_event_serialize_compact(event);
    chat = g_strdup(serialized);
    free(serialized);
    nostr_event_free(event);
  }
  g_autofree gchar *tagged = chat ? gh_emoji_tag_event(chat, emoji, NULL, error) : NULL;
  return tagged ? (room->buzz_forum ? room_enqueue(room, tagged, error)
                                   : enqueue_chat(self, room, tagged, error)) : NULL;
}

GhNip29Op *
gh_nip29_service_send_with_tags(GhNip29Service *self, GhNip29Room *room, const gchar *text,
                                GPtrArray *tags, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  return send_tagged_chat(self, room, text, tags, NULL, NULL, error);
}

GhNip29Op *
gh_nip29_room_enqueue_buzz_edit(GhNip29Room *room, const NostrEvent *original,
                               const NostrEvent *head, const gchar *body, gboolean clear_media,
                               GError **error)
{
  GhNip29Service *self = room->service;
  gchar target[65];
  gboolean deleted = FALSE;
  if (!self || !room->buzz_managed || !room->buzz_access || room->buzz_read_only ||
      !self->generation || !gh_buzz_wire_editable(original) ||
      gh_buzz_workflow_output_owner(original, workflow_pin_for_room(room->room_id, self)) ||
      nostr_event_compute_id(original, target) != NOSTR_EVENT_VALIDATION_OK ||
      g_strcmp0(nostr_event_get_pubkey(original), self->account) != 0 ||
      !gh_buzz_edit_channel_matches(original, room_group_id(room), FALSE)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "This message cannot be edited");
    return NULL;
  }
  if (!gh_store_buzz_has_tombstone(self->store, room->conversation_id, target, &deleted, error))
    return NULL;
  if (deleted) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "This message was deleted");
    return NULL;
  }
  gint64 now = now_unix(self);
  gint64 observed = MAX(nostr_event_get_created_at(original), nostr_event_get_created_at(head));
  if (observed > now + 60) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The edit head is too far ahead of this clock");
    return NULL;
  }
  NostrEvent *event = gh_buzz_wire_build_edit(room_group_id(room), target, body,
    clear_media ? NULL : nostr_event_get_tags(head));
  if (!event) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid replacement text");
    return NULL;
  }
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_created_at(event, MAX(now, observed + 1));
  char *wire = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  GhNip29Op *op = wire ? gh_nip29_outbox_enqueue(self->outbox, room->conversation_id, wire, error) : NULL;
  free(wire);
  if (!op && error && !*error)
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not queue the replacement");
  return op;
}

typedef struct {
  const gchar *account, *relay, *room_id, *pin;
  gboolean managed, forum, stream;
  gint64 now, conversation_id;
  GhConversationStore *model; /* owner-context compatibility path only */
} ThreadStoreScope;

static ThreadStoreScope
thread_store_scope(GhNip29Room *room)
{
  GhNip29Service *self = room->service;
  return (ThreadStoreScope){ .account = self->account, .relay = room_relay(room),
    .room_id = room->room_id, .pin = workflow_pin_for_room(room->room_id, self),
    .managed = room->buzz_managed, .forum = room->buzz_forum, .stream = room->buzz_stream,
    .now = now_unix(self), .conversation_id = room->conversation_id, .model = self->conversations };
}

static GhMessage *
thread_row_message(GhStore *store, const ThreadStoreScope *scope,
                   const GhStoreNip29BuzzMessage *row, GError **error)
{
  if (!row || row->hidden || (row->expires_at > 0 && row->expires_at <= scope->now))
    return NULL;
  GhMessage *message = decode_room_message(scope->account, scope->relay, scope->room_id, scope->pin,
    scope->managed, scope->forum, scope->stream, scope->now, row->raw_json, NULL, error);
  if (!message)
    return NULL;
  if (g_strcmp0(gh_message_get_room_id(message), scope->room_id) != 0 ||
      g_strcmp0(gh_message_get_rumor_id(message), row->event_id) != 0) {
    g_object_unref(message);
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid stored thread message");
    return NULL;
  }
  GhConversation *conversation = scope->model ? gh_conversation_store_lookup(scope->model, scope->room_id) : NULL;
  GhMessage *listed = conversation ? gh_conversation_lookup_message(conversation, row->event_id) : NULL;
  if (listed) {
    if (!gh_message_is_signed(message) || gh_message_is_signed(listed)) {
      g_object_unref(message);
      return g_object_ref(listed);
    }
    gh_message_set_status(message, gh_message_get_status(listed));
  }
  if (!row->body)
    gh_message_set_buzz_edit_unavailable(message, TRUE);
  else if (!gh_buzz_edit_restore(store, scope->conversation_id, message, error)) {
    g_object_unref(message);
    return NULL;
  }
  if (row->seq < 0)
    gh_message_mark_buzz_history(message);
  gh_message_set_seq(message, MAX(row->seq, 0));
  return message;
}

GhMessage *
gh_nip29_room_get_thread_message(GhNip29Room *room, const gchar *id, GError **error)
{
  if (!room->service || !room->buzz_access || !id)
    return NULL;
  GhStoreNip29BuzzMessage *row = gh_store_nip29_get_buzz_message(room->service->store,
                                                              room->conversation_id, id, error);
  ThreadStoreScope scope = thread_store_scope(room);
  GhMessage *message = thread_row_message(room->service->store, &scope, row, error);
  if (row)
    gh_store_nip29_buzz_message_free(row);
  if (message && gh_message_get_buzz_edit_unavailable(message))
    room_recover_edit(room, id);
  return message;
}

static GhNip29Op *
send_thread_reply(GhNip29Room *room, const gchar *root, const gchar *parent,
                  const gchar *text, gboolean broadcast, NostrTag *imeta, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(room), NULL);
  GhNip29Service *self = room->service;
  g_autoptr(GhMessage) original = NULL;
  g_autofree gchar *id = NULL;
  g_autoptr(GHashTable) visited = NULL;
  if (!self || !room->buzz_access || room->buzz_read_only || !root || !parent)
    goto unavailable;
  original = gh_nip29_room_get_thread_message(room, root, error);
  if (!original || !gh_message_is_signed(original) || gh_message_get_buzz_parent(original) ||
      (room->buzz_forum && (broadcast || gh_message_get_kind(original) != GH_BUZZ_KIND_FORUM_POST)) ||
      (broadcast && !g_str_equal(root, parent)))
    goto unavailable;
  id = g_strdup(parent);
  visited = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  for (guint depth = 0; !g_str_equal(id, root); depth++) {
    if (depth >= 64 || !g_hash_table_add(visited, g_strdup(id)))
      goto unavailable;
    g_autoptr(GhMessage) target = gh_nip29_room_get_thread_message(room, id, error);
    const gchar *next = target ? gh_message_get_buzz_parent(target) : NULL;
    const gchar *named = target ? gh_message_get_buzz_root(target) : NULL;
    if (!next || !gh_message_is_signed(target) ||
        (room->buzz_forum && gh_message_get_kind(target) != GH_BUZZ_KIND_FORUM_COMMENT) ||
        (g_strcmp0(next, named) != 0 && g_strcmp0(named, root) != 0))
      goto unavailable;
    g_free(id);
    id = g_strdup(next);
  }
  NostrTags *tags = gh_buzz_wire_thread_tags(root, parent, broadcast);
  GhNip29Op *op = tags ? send_tagged_chat(self, room, text, NULL, tags, imeta, error) : NULL;
  nostr_tags_free(tags);
  return op;
unavailable:
  if (!error || !*error)
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Thread target is unavailable");
  return NULL;
}

GhNip29Op *
gh_nip29_room_send_thread_reply(GhNip29Room *room, const gchar *root, const gchar *parent,
                                const gchar *text, gboolean broadcast, GError **error)
{
  return send_thread_reply(room, root, parent, text, broadcast, NULL, error);
}

GhNip29Op *
gh_nip29_room_send_buzz_media(GhNip29Room *room, const gchar *root, const gchar *parent,
                             const gchar *text, gboolean broadcast, NostrTag *imeta, GError **error)
{
  if (!room->service || !room->buzz_managed || !room->buzz_access || room->buzz_read_only ||
      !imeta || g_strcmp0(nostr_tag_get_key(imeta), "imeta")) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Workspace room is not writable");
    return NULL;
  }
  return root ? send_thread_reply(room, root, parent, text, broadcast, imeta, error)
              : send_tagged_chat(room->service, room, text, NULL, NULL, imeta, error);
}

GhNip29Op *
gh_nip29_room_forum_post(GhNip29Room *room, const gchar *body, GError **error)
{
  if (!room->service || !room->buzz_forum || !room->buzz_access || room->buzz_read_only) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Forum is read-only");
    return NULL;
  }
  return gh_nip29_service_send(room->service, room, body, error);
}

GhNip29Op *
gh_nip29_room_forum_delete(GhNip29Room *room, const gchar *id, GError **error)
{
  g_autoptr(GhMessage) message = NULL;
  if (!room->service || !room->buzz_forum || !room->buzz_access || room->buzz_read_only ||
      forum_target(room, id, &message, error) != FORUM_BOUND || !gh_message_is_self(message))
    return NULL;
  return gh_nip29_service_send_deletion(room->service, room, id, error);
}

gboolean
gh_nip29_room_forum_tally(GhNip29Room *room, const gchar *target, gint64 *tally, gint *own)
{
  return room->service && room->buzz_forum && room->buzz_access &&
    gh_store_buzz_vote_tally(room->service->store, room->conversation_id, target,
                            room->service->account, tally, own, NULL);
}

GhNip29Op *
gh_nip29_room_forum_vote(GhNip29Room *room, const gchar *target, gint direction, GError **error)
{
  GhNip29Service *self = room->service;
  if (!self || !room->buzz_access || !room->buzz_forum || room->buzz_read_only ||
      (direction != 1 && direction != -1) || forum_target(room, target, NULL, error) != FORUM_BOUND) {
    if (error && !*error)
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Forum vote target unavailable");
    return NULL;
  }
  gint64 at = now_unix(self), previous = 0;
  if (!gh_store_buzz_last_vote_at(self->store, room->conversation_id, target, self->account,
                                &previous, error))
    return NULL;
  if (previous >= at + GH_NIP29_MAX_FUTURE_SKEW_SECONDS) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Vote timestamp is too far ahead");
    return NULL;
  }
  g_autoptr(NostrEvent) event = nostr_event_new();
  nostr_event_set_kind(event, GH_BUZZ_KIND_FORUM_VOTE);
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_created_at(event, MAX(at, previous + 1));
  nostr_event_set_content(event, direction > 0 ? "+" : "-");
  nostr_event_set_tags(event, nostr_tags_new(2, nostr_tag_new("h", room_group_id(room), NULL),
                                           nostr_tag_new("e", target, NULL)));
  char *wire = nostr_event_serialize_compact(event);
  GhNip29Op *op = wire ? room_enqueue(room, wire, error) : NULL;
  free(wire);
  return op;
}

GhNip29Op *
gh_nip29_service_create_poll(GhNip29Service *self, GhNip29Room *room,
                             const gchar *question, const gchar *const *options,
                             guint n_options, gboolean multiple, gint64 ends_at,
                             GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  if (!can_send_chat(self, room, error))
    return NULL;
  GhNip29TemplateContext context;
  room_context(room, &context);
  g_autofree gchar *chat = gh_nip29_template_poll(room->key, &context, question, options,
                                                   n_options, multiple, ends_at, error);
  return chat ? enqueue_chat(self, room, chat, error) : NULL;
}

GhNip29Op *
gh_nip29_service_cast_poll_vote(GhNip29Service *self, GhNip29Room *room,
                                const gchar *poll_event_id,
                                const gchar *const *option_ids, guint n_options,
                                GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  if (!can_send_chat(self, room, error))
    return NULL;
  GhNip29TemplateContext context;
  room_context(room, &context);
  g_autofree gchar *chat = gh_nip29_template_poll_vote(room->key, &context, poll_event_id,
                                                        option_ids, n_options, error);
  return chat ? enqueue_chat(self, room, chat, error) : NULL;
}

GhNip29Op *
gh_nip29_service_send_reaction_with_tags(GhNip29Service *self, GhNip29Room *room,
                               const gchar *target_event_id,
                               const gchar *target_pubkey,
                               const gchar *target_kind_str,
                               const gchar *emoji,
                               GhReactionStore *reactions,
                               GPtrArray *tags, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  if (!check_room(self, room, error))
    return NULL;
  if (room->join != GH_NIP29_JOIN_MEMBER && room->join != GH_NIP29_JOIN_PENDING &&
      room->join != GH_NIP29_JOIN_REQUESTING) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                        "Join the group before reacting in it");
    return NULL;
  }
  GhNip29TemplateContext context;
  room_context(room, &context);
  g_autofree gchar *reaction_json = gh_nip29_template_reaction(
    room->key, &context, target_event_id, target_pubkey, target_kind_str, emoji, error);
  if (reaction_json && tags && tags->len) {
    gchar *tagged = gh_emoji_tag_event(reaction_json, tags, NULL, error);
    g_free(reaction_json);
    reaction_json = tagged;
  }
  GhNip29Op *op = reaction_json ? room_enqueue(room, reaction_json, error) : NULL;
  if (!op)
    return NULL;
  /* A Workspace shows reactions received from the relay. Ordinary NIP-29
   * retains its optimistic chip. */
  if (reactions && !room->buzz_managed) {
    NostrEvent *event = nostr_event_new();
    if (event && nostr_event_deserialize_compact(event, reaction_json, NULL) == 1) {
      gchar id[65] = { 0 };
      if (nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK) {
        g_autoptr(GhReaction) local =
          gh_reaction_new(target_event_id, id,
                          context.author_pubkey, emoji, context.created_at,
                          room->room_id);
        if (local)
          gh_reaction_store_admit(reactions, local, NULL);
      }
    }
    if (event)
      nostr_event_free(event);
  }
  return op;
}

GhNip29Op *
gh_nip29_service_send_reaction(GhNip29Service *self, GhNip29Room *room,
    const gchar *target, const gchar *pubkey, const gchar *kind, const gchar *emoji,
    GhReactionStore *reactions, GError **error)
{
  return gh_nip29_service_send_reaction_with_tags(self, room, target, pubkey, kind,
                                                 emoji, reactions, NULL, error);
}

/* W26 slice B review fix (F2): kind-5 NIP-09 author deletion for a NIP-29
 * group. A regular member can delete their own event (reaction) without admin
 * permission. Uses room_enqueue (member-level), not admin_enqueue. */
GhNip29Op *
gh_nip29_service_send_deletion(GhNip29Service *self, GhNip29Room *room,
                               const gchar *event_id, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  if (!check_room(self, room, error))
    return NULL;
  GhNip29TemplateContext context;
  room_context(room, &context);
  g_autofree gchar *deletion_json = gh_nip29_template_deletion(
    room->key, &context, event_id, error);
  return deletion_json ? room_enqueue(room, deletion_json, error) : NULL;
}

gboolean
gh_nip29_service_delete_message(GhNip29Service *self, GhNip29Room *room, const gchar *event_id,
                                gboolean for_everyone, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), FALSE);
  if (!GH_IS_NIP29_ROOM(room) || room->service != self || !gh_nip29_is_hex64(event_id)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "Not a message of a group of this account");
    return FALSE;
  }
  if (for_everyone) {
    g_autoptr(GhNip29Op) op = gh_nip29_service_send_deletion(self, room, event_id, error);
    if (!op)
      return FALSE;
    /* Wait for an OK or a signed echo before dropping a Workspace row. */
    if (room->buzz_managed)
      return TRUE;
    /* The relay deletes it (NIP-09): no later event may cite it. */
    if (gh_nip29_timeline_remove(room->timeline, event_id))
      room_save(room);
  }
  gboolean deleted = FALSE;
  if (self->store &&
      !gh_store_delete_message(self->store, GH_STORE_BACKEND_NIP29, room->room_id, event_id,
                               NULL, &deleted, error))
    return FALSE;
  gh_conversation_store_remove_message(self->conversations, event_id);
  return TRUE;
}

static GhNip29Op *
admin_enqueue(GhNip29Service *self, GhNip29Room *room, nostr_permission_t permission,
              gchar *(*build)(GhNip29Room *room, const GhNip29TemplateContext *context,
                              gconstpointer data, GError **error),
              gconstpointer data, GError **error)
{
  if (!check_room(self, room, error))
    return NULL;
  GhNip29Authz authz = gh_nip29_room_check_permission(room, permission);
  switch (authz) {
  case GH_NIP29_AUTHZ_DENIED_INVALID:
  case GH_NIP29_AUTHZ_DENIED_NOT_ADMIN:
  case GH_NIP29_AUTHZ_DENIED_UNADVERTISED_ROLES:
  case GH_NIP29_AUTHZ_DENIED_BY_POLICY:
    g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                "Not allowed in this group: %s", gh_nip29_authz_to_string(authz));
    return NULL;
  default:
    break; /* ALLOWED, or UNKNOWN: the relay decides (§7.10) */
  }
  GhNip29TemplateContext context;
  room_context(room, &context);
  g_autofree gchar *json = build(room, &context, data, error);
  return json ? room_enqueue(room, json, error) : NULL;
}

typedef struct {
  const gchar *pubkey;
  const gchar *const *roles;
  const gchar *reason;
  const GhNip29Metadata *metadata;
  const gchar *text;
} AdminArgs;

static gchar *
build_put_user(GhNip29Room *room, const GhNip29TemplateContext *context, gconstpointer data,
               GError **error)
{
  const AdminArgs *args = data;
  return gh_nip29_template_put_user(room->key, context, args->pubkey, args->roles, args->reason,
                                    error);
}

static gchar *
build_remove_user(GhNip29Room *room, const GhNip29TemplateContext *context, gconstpointer data,
                  GError **error)
{
  const AdminArgs *args = data;
  return gh_nip29_template_remove_user(room->key, context, args->pubkey, args->reason, error);
}

static gchar *
build_edit_metadata(GhNip29Room *room, const GhNip29TemplateContext *context,
                    gconstpointer data, GError **error)
{
  const AdminArgs *args = data;
  return gh_nip29_template_edit_metadata(room->key, context, args->metadata, args->reason, error);
}

static gchar *
build_delete_event(GhNip29Room *room, const GhNip29TemplateContext *context, gconstpointer data,
                   GError **error)
{
  const AdminArgs *args = data;
  return gh_nip29_template_delete_event(room->key, context, args->text, args->reason, error);
}

static gchar *
build_create_invite(GhNip29Room *room, const GhNip29TemplateContext *context,
                    gconstpointer data, GError **error)
{
  const AdminArgs *args = data;
  return gh_nip29_template_create_invite(room->key, context, args->text, args->reason, error);
}

GhNip29Op *
gh_nip29_service_put_user(GhNip29Service *self, GhNip29Room *room, const gchar *pubkey,
                          const gchar *const *roles, const gchar *reason, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  AdminArgs args = { .pubkey = pubkey, .roles = roles, .reason = reason };
  return admin_enqueue(self, room, NOSTR_PERMISSION_PUT_USER, build_put_user, &args, error);
}

GhNip29Op *
gh_nip29_service_remove_user(GhNip29Service *self, GhNip29Room *room, const gchar *pubkey,
                             const gchar *reason, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  AdminArgs args = { .pubkey = pubkey, .reason = reason };
  return admin_enqueue(self, room, NOSTR_PERMISSION_REMOVE_USER, build_remove_user, &args,
                       error);
}

GhNip29Op *
gh_nip29_service_edit_metadata(GhNip29Service *self, GhNip29Room *room,
                               const GhNip29Metadata *metadata, const gchar *reason,
                               GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  AdminArgs args = { .metadata = metadata, .reason = reason };
  return admin_enqueue(self, room, NOSTR_PERMISSION_EDIT_METADATA, build_edit_metadata, &args,
                       error);
}

GhNip29Op *
gh_nip29_service_delete_event(GhNip29Service *self, GhNip29Room *room, const gchar *event_id,
                              const gchar *reason, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  AdminArgs args = { .text = event_id, .reason = reason };
  return admin_enqueue(self, room, NOSTR_PERMISSION_DELETE_EVENT, build_delete_event, &args,
                       error);
}

GhNip29Op *
gh_nip29_service_create_invite(GhNip29Service *self, GhNip29Room *room, const gchar *code,
                               const gchar *reason, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), NULL);
  AdminArgs args = { .text = code, .reason = reason };
  return admin_enqueue(self, room, NOSTR_PERMISSION_CREATE_INVITE, build_create_invite, &args,
                       error);
}

void
gh_nip29_service_set_role_policy(GhNip29Service *self, const gchar *relay_url,
                                 GhNip29RolePolicy *policy)
{
  g_return_if_fail(GH_IS_NIP29_SERVICE(self));
  g_autofree gchar *url = gh_nip29_normalize_relay_url(relay_url, NULL);
  if (!url) {
    gh_nip29_role_policy_free(policy);
    return;
  }
  if (policy)
    g_hash_table_replace(self->role_policies, g_steal_pointer(&url), policy);
  else
    g_hash_table_remove(self->role_policies, url);
}

/* Historical REQs are separate from the live multi-room REQ. A page is
 * buffered until EOSE; its position is saved only after every admission.
 * Partial writes are idempotent on retry, and remain visible after failure. */
static gboolean history_start_page(GhNip29Room *room);

static gboolean
history_next_page(gpointer data)
{
  GhNip29Room *room = data;
  room->history_idle = 0;
  if (room->service && room->history_state == HISTORY_INCOMPLETE &&
      room->history_pages < GH_NIP29_SERVICE_MAX_PAGES && !history_start_page(room)) {
    history_refresh_availability(room);
    g_signal_emit(room, room_signals[ROOM_SIGNAL_HISTORY_PAGE], 0, FALSE);
  }
  return G_SOURCE_REMOVE;
}

static gboolean
history_commit_page(GhNip29Room *room, HistoryState next_state, gint64 next_oldest)
{
  GhNip29Service *self = room->service;
  g_autoptr(GError) error = NULL;
  for (guint i = 0; i < room->history_events->len; i++) {
    GhMessage *message = g_ptr_array_index(room->history_events, i);
    GhBuzzForumBinding binding = forum_comment_binding(room, message, &error);
    if (binding == FORUM_STORE_ERROR)
      goto fail;
    if (binding == FORUM_MISSING)
      forum_hold(room, gh_message_get_rumor_id(message), gh_message_get_rumor_json(message), TRUE, 0);
    if (binding != FORUM_BOUND)
      continue;
    GhConversationAddResult added = gh_conversation_store_admit(
      self->conversations, message, gh_message_get_rumor_id(message), &error);
    if (added == GH_CONVERSATION_ADD_FAILED || added == GH_CONVERSATION_ADD_REJECTED) {
      if (!error)
        g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "Group history message was rejected");
      goto fail;
    }
  }
  if (room->buzz_forum)
    forum_drain(room);
  if (!gh_store_nip29_save_history_position(self->store, room->conversation_id, next_oldest,
      next_state == HISTORY_COMPLETE ? "complete" :
      next_state == HISTORY_PARTIAL ? "partial" : "incomplete", &error))
    goto fail;
  room->history_oldest = next_oldest;
  room->history_state = next_state;
  return TRUE;
fail:
  g_warning("Groundhog could not commit a group history page: %s",
            error ? error->message : "unknown error");
  return FALSE;
}

static void
history_page_done(GhNip29Room *room, gboolean committed)
{
  history_close(room);
  if (committed && room->service && running(room->service) &&
      room->history_state == HISTORY_INCOMPLETE && room->history_pages < GH_NIP29_SERVICE_MAX_PAGES)
    room->history_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, history_next_page,
                                         g_object_ref(room), g_object_unref);
  history_refresh_availability(room);
  g_signal_emit(room, room_signals[ROOM_SIGNAL_HISTORY_PAGE], 0, committed);
}

typedef struct {
  RoomAdmission binding;
  GCancellable *cancel;
  GPtrArray *events, *missing;
  guint index;
  gboolean retrying;
  gint64 conversation_id, next_oldest;
  HistoryState next_state;
} HistoryPage;

static void
history_page_clear(gpointer data)
{
  HistoryPage *page = data;
  g_object_unref(page->binding.room);
  g_object_unref(page->cancel);
  g_ptr_array_unref(page->events);
  g_ptr_array_unref(page->missing);
}

static void
history_page_unref(gpointer data)
{
  g_rc_box_release_full(data, history_page_clear);
}

static gboolean
history_page_current(gpointer data)
{
  HistoryPage *page = data;
  return page->binding.room->history_commit == page->cancel &&
    room_admission_current(&page->binding);
}

static gboolean write_history_position(GhStore *, gpointer, GError **);

static void
history_page_write_done(gpointer data, const GError *error)
{
  HistoryPage *page = data;
  GhNip29Room *room = page->binding.room;
  if (room->history_commit != page->cancel)
    return;
  gboolean committed = !error && history_page_current(page);
  if (committed && room->history_state == HISTORY_COMPLETE &&
      page->next_state != HISTORY_COMPLETE) {
    /* Catch-up completed while this page was in flight. Confirm its stronger
     * result durably before reporting completion to the model. */
    page->next_state = HISTORY_COMPLETE;
    gh_store_submit(room->service->store, write_history_position, history_page_write_done,
                    g_rc_box_acquire(page), history_page_unref);
    return;
  }
  if (committed) {
    room->history_oldest = page->next_oldest;
    room->history_state = page->next_state;
  }
  if (!committed && error && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_warning("Groundhog could not commit a group history page: %s", error->message);
  history_page_done(room, committed);
}

static gboolean
write_history_position(GhStore *store, gpointer data, GError **error)
{
  HistoryPage *page = data;
  return !g_cancellable_set_error_if_cancelled(page->cancel, error) &&
    gh_store_nip29_save_history_position(store, page->conversation_id, page->next_oldest,
      page->next_state == HISTORY_COMPLETE ? "complete" :
      page->next_state == HISTORY_PARTIAL ? "partial" : "incomplete", error) &&
    !g_cancellable_set_error_if_cancelled(page->cancel, error);
}

static void history_page_admit_next(HistoryPage *page);

static void
history_page_admitted(GhMessage *message, const gchar *id, GhConversationAddResult result,
                      const GError *error, gpointer data)
{
  HistoryPage *page = data;
  (void)id;
  if (history_page_current(page) && g_error_matches(error, GH_BUZZ_FORUM_ERROR, FORUM_MISSING)) {
    if (page->missing->len >= 512) {
      history_page_done(page->binding.room, FALSE);
      return;
    }
    g_ptr_array_add(page->missing, g_object_ref(message));
    history_page_admit_next(page);
    return;
  }
  if (g_error_matches(error, GH_BUZZ_FORUM_ERROR, FORUM_INVALID)) {
    history_page_admit_next(page);
    return;
  }
  if (result == GH_CONVERSATION_ADD_FAILED || result == GH_CONVERSATION_ADD_REJECTED) {
    g_autoptr(GError) rejected = NULL;
    if (!error)
      rejected = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                                     "Group history message was rejected");
    history_page_write_done(data, error ? error : rejected);
    return;
  }
  history_page_admit_next(data);
}

static void
history_page_admit_next(HistoryPage *page)
{
  GhNip29Room *room = page->binding.room;
  if (!history_page_current(page)) {
    if (room->history_commit == page->cancel)
      history_page_done(room, FALSE);
    return;
  }
  while (page->index < page->events->len) {
    GhMessage *message = g_ptr_array_index(page->events, page->index++);
    const gchar *id = gh_message_get_rumor_id(message);
    if (gh_message_get_kind(message) == GH_BUZZ_KIND_FORUM_COMMENT && !room->buzz_forum)
      continue;
    gh_conversation_store_admit_inbound(room->service->conversations, message, id,
      page->cancel, history_page_current, history_page_admitted,
      g_rc_box_acquire(page), history_page_unref);
    return;
  }
  if (page->missing->len && (!page->retrying || page->missing->len < page->events->len)) {
    /* Parent events may follow their children in an EOSE batch. Retry
     * until the remaining dependency set stops shrinking. */
    g_ptr_array_unref(page->events);
    page->events = page->missing;
    page->missing = g_ptr_array_new_with_free_func(g_object_unref);
    page->retrying = TRUE;
    page->index = 0;
    history_page_admit_next(page);
    return;
  }
  if (page->missing->len) {
    /* Search older pages for ancestors without committing past a comment
     * that exists only in memory. A restart starts at the durable edge. */
    gboolean can_continue = room->history_state == HISTORY_INCOMPLETE &&
      page->next_state == HISTORY_INCOMPLETE && room->history_pages < GH_NIP29_SERVICE_MAX_PAGES;
    history_close(room);
    if (can_continue) {
      room->history_scan_oldest = page->next_oldest;
      room->history_dependencies = g_ptr_array_ref(page->missing);
      room->history_idle = g_idle_add_full(G_PRIORITY_DEFAULT_IDLE, history_next_page,
                                           g_object_ref(room), g_object_unref);
    } else {
      room->catchup_partial = TRUE;
    }
    history_refresh_availability(room);
    /* The caller must not mistake provisional paging for a saved edge. */
    if (!can_continue)
      g_signal_emit(room, room_signals[ROOM_SIGNAL_HISTORY_PAGE], 0, FALSE);
    return;
  }
  if (room->buzz_forum)
    forum_drain(room);
  if (!history_page_current(page)) {
    if (room->history_commit == page->cancel)
      history_page_done(room, FALSE);
    return;
  }
  if (room->history_state == HISTORY_COMPLETE)
    page->next_state = HISTORY_COMPLETE;
  gh_store_submit(room->service->store, write_history_position, history_page_write_done,
                  g_rc_box_acquire(page), history_page_unref);
}

static void
history_submit_page(GhNip29Room *room, HistoryState next_state, gint64 next_oldest)
{
  HistoryPage *page = g_rc_box_new0(HistoryPage);
  page->binding = (RoomAdmission){ .room = g_object_ref(room),
    .joined_at = room->joined_at, .left_at = room->left_at,
    .managed_epoch = room_managed_epoch(room), .generation = room->admission_generation };
  page->events = g_steal_pointer(&room->history_events);
  page->missing = g_ptr_array_new_with_free_func(g_object_unref);
  if (room->history_dependencies) {
    for (guint i = 0; i < room->history_dependencies->len; i++)
      g_ptr_array_add(page->events, g_object_ref(room->history_dependencies->pdata[i]));
  }
  page->cancel = g_cancellable_new();
  page->conversation_id = room->conversation_id;
  page->next_oldest = next_oldest;
  page->next_state = next_state;
  history_close(room);
  room->history_commit = g_object_ref(page->cancel);
  history_page_admit_next(page);
  history_page_unref(page);
}

static guint
room_history_limit(GhNip29Room *room, guint fallback)
{
  Relay *relay = room->buzz_managed
    ? g_hash_table_lookup(room->service->relays, room_relay(room)) : NULL;
  return relay && relay->page_limit ? MIN(relay->page_limit, fallback) : fallback;
}

static void
on_history_scope_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  GhNip29Room *room = data;
  if (room->history_scope != scope || !room->service)
    return;
  if (room->buzz_managed && update->notice == GH_RELAY_NOTICE_AUTH_REFUSED) {
    g_autoptr(GhNip29Service) service = g_object_ref(room->service);
    g_signal_emit(service, managed_auth_refused, 0, room_relay(room), update->detail);
    return;
  }
  if (update->notice == GH_RELAY_NOTICE_EVENT && update->stored) {
    g_autoptr(GError) error = NULL;
    g_autoptr(GhMessage) message = room_new_message_with_id(room, update->event_json, update->event_id, &error);
    if (message && g_strcmp0(gh_message_get_room_id(message), room->room_id) == 0) {
      gint64 at = gh_message_get_created_at(message);
      room->history_page_oldest = MIN(room->history_page_oldest, at);
      room->history_page_newest = MAX(room->history_page_newest, at);
      room->history_page_count++;
      g_ptr_array_add(room->history_events, g_steal_pointer(&message));
    }
    return;
  }
  if ((update->notice == GH_RELAY_NOTICE_CLOSED && !update->auth_retry_pending) ||
      update->notice == GH_RELAY_NOTICE_DISCONNECTED || update->notice == GH_RELAY_NOTICE_ERROR ||
      (update->notice == GH_RELAY_NOTICE_EOSE && (update->incomplete ||
                                                (room->buzz_managed && !update->authenticated)))) {
    history_close(room); /* no complete EOSE: keep the prior committed position */
    history_refresh_availability(room);
    g_signal_emit(room, room_signals[ROOM_SIGNAL_HISTORY_PAGE], 0, FALSE);
    return;
  }
  if (update->notice != GH_RELAY_NOTICE_EOSE)
    return;
  gint64 requested = room->history_requested_until;
  gint64 oldest = room->history_page_oldest;
  guint count = room->history_page_count;
  HistoryState next_state = HISTORY_INCOMPLETE;
  gint64 next_oldest = room->history_scan_oldest ? room->history_scan_oldest : room->history_oldest;
  guint limit = room_history_limit(room, GH_NIP29_SERVICE_PAGE_LIMIT);
  if (count == 0 || (oldest >= requested && count < gh_relay_page_threshold(limit))) {
    next_state = HISTORY_COMPLETE;
  } else if (oldest >= requested ||
             (count >= limit && oldest == room->history_page_newest)) {
    next_state = HISTORY_PARTIAL; /* a capped same-second page cannot advance safely */
  } else {
    next_oldest = oldest;
  }
  if (gh_store_has_worker(room->service->store)) {
    history_submit_page(room, next_state, next_oldest);
    return;
  }
  history_page_done(room, history_commit_page(room, next_state, next_oldest));
}

enum { THREAD_PAGE = 32, THREAD_BATCH = 16, THREAD_MAX_ROWS = 256, THREAD_MAX_REQS = 64 };

static gboolean
thread_child(GhMessage *message, const gchar *root, const gchar *anchor)
{
  const gchar *parent = gh_message_get_buzz_parent(message);
  const gchar *named = gh_message_get_buzz_root(message);
  return parent && (g_str_equal(named, root) ||
    (g_str_equal(named, parent) && g_str_equal(parent, anchor)));
}

static gint
thread_order(gconstpointer a, gconstpointer b, gpointer data)
{
  const gchar *root = data;
  GhMessage *ma = *(GhMessage *const *)a, *mb = *(GhMessage *const *)b;
  const gchar *ia = gh_message_get_rumor_id(ma), *ib = gh_message_get_rumor_id(mb);
  if (g_str_equal(ia, root) || g_str_equal(ib, root))
    return (gint)g_str_equal(ib, root) - (gint)g_str_equal(ia, root);
  gint64 ta = gh_message_get_created_at(ma), tb = gh_message_get_created_at(mb);
  return ta == tb ? g_strcmp0(ia, ib) : ta < tb ? -1 : 1;
}

static GPtrArray *
list_thread(GhStore *store, const ThreadStoreScope *scope, const gchar *root, gboolean *partial,
            GError **error)
{
  *partial = FALSE;
  g_autoptr(GPtrArray) list = g_ptr_array_new_with_free_func(g_object_unref);
  g_autoptr(GPtrArray) queue = g_ptr_array_new_with_free_func(g_free);
  g_autoptr(GHashTable) visited = g_hash_table_new(g_str_hash, g_str_equal);
  g_ptr_array_add(queue, g_strdup(root));
  g_hash_table_add(visited, g_ptr_array_index(queue, 0));
  g_autoptr(GhStoreNip29BuzzMessage) row =
    gh_store_nip29_get_buzz_message(store, scope->conversation_id, root, error);
  g_autoptr(GhMessage) original = thread_row_message(store, scope, row, error);
  if (error && *error)
    return NULL;
  if (original && !gh_message_get_buzz_parent(original) &&
      (!scope->forum || gh_message_get_kind(original) == GH_BUZZ_KIND_FORUM_POST))
    g_ptr_array_add(list, g_steal_pointer(&original));
  else
    *partial = TRUE;

  /* Explicitly rooted replies may survive a deleted intermediate parent.
   * Seed those links from durable history, not just the loaded window. */
  g_autoptr(GPtrArray) links = gh_store_nip29_list_buzz_root_links(store,
    scope->conversation_id, root, THREAD_MAX_ROWS, error);
  if (!links)
    return NULL;
  *partial |= links->len == THREAD_MAX_ROWS;
  for (guint i = 0; i < links->len && queue->len < THREAD_MAX_ROWS; i++) {
    const GhStoreNip29BuzzMessage *row = g_ptr_array_index(links, i);
    g_autoptr(GhMessage) m = thread_row_message(store, scope, row, error);
    if (error && *error)
      return NULL;
    if (m && (!scope->forum || gh_message_get_kind(m) == GH_BUZZ_KIND_FORUM_COMMENT) &&
        g_strcmp0(root, gh_message_get_buzz_root(m)) == 0 &&
        !g_hash_table_contains(visited, row->event_id)) {
      gchar *key = g_strdup(row->event_id);
      g_ptr_array_add(queue, key);
      g_hash_table_add(visited, key);
      g_ptr_array_add(list, g_steal_pointer(&m));
    }
  }
  guint pages = 0;
  for (guint i = 0; i < queue->len && queue->len < THREAD_MAX_ROWS && pages < THREAD_MAX_ROWS; i++) {
    const gchar *anchor = g_ptr_array_index(queue, i);
    g_autofree gchar *after = NULL;
    gboolean more = FALSE;
    do {
      pages++;
      g_autoptr(GPtrArray) rows = gh_store_nip29_list_buzz_children(store,
        scope->conversation_id, anchor, after, THREAD_PAGE, &more, error);
      if (!rows)
        return NULL;
      for (guint j = 0; j < rows->len && queue->len < THREAD_MAX_ROWS; j++) {
        const GhStoreNip29BuzzMessage *row = g_ptr_array_index(rows, j);
        g_autoptr(GhMessage) m = thread_row_message(store, scope, row, error);
        if (error && *error)
          return NULL;
        if (!m || (scope->forum && gh_message_get_kind(m) != GH_BUZZ_KIND_FORUM_COMMENT) ||
            !thread_child(m, root, anchor) || g_hash_table_contains(visited, row->event_id))
          continue;
        gchar *key = g_strdup(row->event_id);
        g_ptr_array_add(queue, key);
        g_hash_table_add(visited, key);
        g_ptr_array_add(list, g_steal_pointer(&m));
      }
      if (more) {
        const GhStoreNip29BuzzMessage *last = g_ptr_array_index(rows, rows->len - 1);
        g_free(after);
        after = g_strdup(last->event_id);
      }
    } while (more && queue->len < THREAD_MAX_ROWS && pages < THREAD_MAX_ROWS);
  }
  for (guint i = 0; i < list->len; i++) {
    const gchar *parent = gh_message_get_buzz_parent(g_ptr_array_index(list, i));
    if (parent && !g_hash_table_contains(visited, parent))
      *partial = TRUE;
  }
  *partial |= queue->len == THREAD_MAX_ROWS || pages == THREAD_MAX_ROWS;
  g_ptr_array_sort_with_data(list, thread_order, (gpointer)root);
  return g_steal_pointer(&list);
}

GPtrArray *
gh_nip29_room_list_thread(GhNip29Room *room, const gchar *root, gboolean *partial, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(room) && root && partial, NULL);
  *partial = FALSE;
  if (!room->service || !room->buzz_access)
    return NULL;
  ThreadStoreScope scope = thread_store_scope(room);
  GPtrArray *rows = list_thread(room->service->store, &scope, root, partial, error);
  if (rows && rows->len) {
    GhMessage *message = g_ptr_array_index(rows, 0);
    if (g_strcmp0(root, gh_message_get_rumor_id(message)) == 0 &&
        gh_message_get_buzz_edit_unavailable(message))
      room_recover_edit(room, root);
  }
  return rows;
}

typedef struct {
  GTask *task;
  ThreadStoreScope scope;
  guint64 generation, managed_epoch;
  gchar *account, *relay, *room_id, *pin, *target;
  gboolean single, partial;
  GPtrArray *rows;
} ThreadStoreRead;

static gboolean
read_stored_thread(GhStore *store, gpointer data, GError **error)
{
  ThreadStoreRead *read = data;
  if (g_cancellable_set_error_if_cancelled(g_task_get_cancellable(read->task), error))
    return FALSE;
  if (read->single) {
    g_autoptr(GhStoreNip29BuzzMessage) row =
      gh_store_nip29_get_buzz_message(store, read->scope.conversation_id, read->target, error);
    if (error && *error)
      return FALSE;
    GhMessage *message = thread_row_message(store, &read->scope, row, error);
    if (error && *error)
      return FALSE;
    read->rows = g_ptr_array_new_with_free_func(g_object_unref);
    if (message)
      g_ptr_array_add(read->rows, message);
  } else {
    read->rows = list_thread(store, &read->scope, read->target, &read->partial, error);
  }
  return read->rows != NULL;
}

static void
thread_store_read_free(gpointer data)
{
  ThreadStoreRead *read = data;
  g_object_unref(read->task);
  g_free(read->account);
  g_free(read->relay);
  g_free(read->room_id);
  g_free(read->pin);
  g_free(read->target);
  g_clear_pointer(&read->rows, g_ptr_array_unref);
  g_free(read);
}

static void
stored_thread_done(gpointer data, const GError *error)
{
  ThreadStoreRead *read = data;
  GhNip29Room *room = g_task_get_source_object(read->task);
  GhNip29Service *self = room->service;
  if (g_task_return_error_if_cancelled(read->task))
    return;
  if (!self || !room->buzz_access || self->generation != read->generation ||
      g_strcmp0(gh_conversation_store_get_account(self->conversations), read->account) != 0 ||
      room_managed_epoch(room) != read->managed_epoch ||
      g_strcmp0(workflow_pin_for_room(room->room_id, self), read->pin) != 0 ||
      room->buzz_forum != read->scope.forum || room->buzz_stream != read->scope.stream) {
    g_task_return_new_error(read->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Thread access changed");
    return;
  }
  if (error) {
    g_task_return_error(read->task, g_error_copy(error));
    return;
  }
  /* Only the current account may attach a worker result to the model.
   * Use the loaded object when it is at least as authoritative as the row. */
  GhConversation *conversation = gh_conversation_store_lookup(self->conversations, room->room_id);
  for (guint i = 0; i < read->rows->len;) {
    GhMessage *message = g_ptr_array_index(read->rows, i);
    const gchar *id = gh_message_get_rumor_id(message);
    GhMessageDisposition disposition;
    if (!gh_conversation_store_classify(self->conversations, message, &disposition, NULL) ||
        disposition != GH_MESSAGE_INCLUDE ||
        (gh_message_get_expires_at(message) > 0 &&
         gh_message_get_expires_at(message) <= now_unix(self))) {
      g_ptr_array_remove_index(read->rows, i);
      read->partial = TRUE;
      continue;
    }
    GhMessage *listed = conversation ? gh_conversation_lookup_message(conversation, id) : NULL;
    if (listed && (!gh_message_is_signed(message) || gh_message_is_signed(listed))) {
      g_ptr_array_index(read->rows, i) = g_object_ref(listed);
      g_object_unref(message);
    } else if (listed) {
      gh_message_set_status(message, gh_message_get_status(listed));
    }
    i++;
  }
  if (read->rows->len) {
    GhMessage *message = g_ptr_array_index(read->rows, 0);
    if (g_strcmp0(read->target, gh_message_get_rumor_id(message)) == 0 &&
        gh_message_get_buzz_edit_unavailable(message))
      room_recover_edit(room, read->target);
  }
  g_object_set_data(G_OBJECT(read->task), "gh-thread-partial", GINT_TO_POINTER(read->partial));
  g_task_return_pointer(read->task, g_steal_pointer(&read->rows), (GDestroyNotify)g_ptr_array_unref);
}

void
gh_nip29_room_read_stored_thread_async(GhNip29Room *room, const gchar *target, gboolean single,
                                       GCancellable *cancel, GAsyncReadyCallback callback,
                                       gpointer data)
{
  g_return_if_fail(GH_IS_NIP29_ROOM(room));
  g_autoptr(GTask) task = g_task_new(room, cancel, callback, data);
  g_task_set_source_tag(task, gh_nip29_room_read_stored_thread_async);
  GhNip29Service *self = room->service;
  if (!self || !self->store || !room->buzz_access || !target) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Thread access changed");
    return;
  }
  ThreadStoreRead *read = g_new0(ThreadStoreRead, 1);
  read->task = g_steal_pointer(&task);
  read->generation = self->generation;
  read->managed_epoch = room_managed_epoch(room);
  read->scope = thread_store_scope(room);
  read->scope.model = NULL;
  read->scope.account = read->account = g_strdup(read->scope.account);
  read->scope.relay = read->relay = g_strdup(read->scope.relay);
  read->scope.room_id = read->room_id = g_strdup(read->scope.room_id);
  read->scope.pin = read->pin = g_strdup(read->scope.pin);
  read->target = g_strdup(target);
  read->single = single;
  if (gh_store_has_worker(self->store)) {
    gh_store_submit_read(self->store, read_stored_thread, stored_thread_done, read,
                          thread_store_read_free);
  } else {
    g_autoptr(GError) error = NULL;
    read_stored_thread(self->store, read, &error);
    stored_thread_done(read, error);
    thread_store_read_free(read);
  }
}

GPtrArray *
gh_nip29_room_read_stored_thread_finish(GhNip29Room *room, GAsyncResult *result,
                                        gboolean *partial, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, room) &&
    g_async_result_is_tagged(result, gh_nip29_room_read_stored_thread_async), NULL);
  if (partial)
    *partial = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(result), "gh-thread-partial"));
  return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct {
  GhRelayScope *scope;
  GSource *cancel;
  GPtrArray *queue, *page;
  GHashTable *visited;
  guint anchor, end, requests, count, limit;
  gint64 oldest, until, snapshot;
  gboolean lookup_root;
} ThreadRead;

static void
thread_close_scope(ThreadRead *read)
{
  if (read->scope) {
    GhRelayScope *scope = g_steal_pointer(&read->scope);
    gh_relay_scope_cancel(scope);
    gh_relay_scope_unref(scope);
  }
}

static void
thread_read_free(gpointer data)
{
  ThreadRead *read = data;
  thread_close_scope(read);
  if (read->cancel) {
    g_source_destroy(read->cancel);
    g_source_unref(read->cancel);
  }
  g_hash_table_unref(read->visited);
  g_ptr_array_unref(read->queue);
  g_ptr_array_unref(read->page);
  g_free(read);
}

static void
thread_finish(GhNip29Room *room, GError *error)
{
  g_autoptr(GTask) task = g_steal_pointer(&room->thread_read);
  if (!task) {
    g_clear_error(&error);
    return;
  }
  ThreadRead *read = g_task_get_task_data(task);
  thread_close_scope(read);
  if (read->cancel)
    g_source_destroy(read->cancel);
  if (error)
    g_task_return_error(task, error);
  else
    g_task_return_boolean(task, TRUE);
}

static void
thread_cancel(GhNip29Room *room)
{
  if (room->thread_read)
    thread_finish(room, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, "Thread read cancelled"));
}

static gboolean
thread_caller_cancelled(GCancellable *cancel, gpointer data)
{
  (void)cancel;
  thread_cancel(data);
  return G_SOURCE_REMOVE;
}

static void thread_next(GhNip29Room *room);

static void
thread_scope_update(GhRelayScope *scope, const GhRelayUpdate *update, gpointer data)
{
  GhNip29Room *room = data;
  if (!room->thread_read || !room->service || !room->buzz_access)
    return;
  g_autoptr(GTask) task = g_object_ref(room->thread_read);
  ThreadRead *read = g_task_get_task_data(task);
  if (read->scope != scope)
    return;
  GCancellable *cancel = g_task_get_cancellable(task);
  if (cancel && g_cancellable_is_cancelled(cancel)) {
    thread_cancel(room);
    return;
  }
  const gchar *root = g_ptr_array_index(read->queue, 0);
  if (update->notice == GH_RELAY_NOTICE_EVENT && update->stored) {
    if (++read->count > (read->lookup_root ? 1 : read->limit)) {
      thread_finish(room, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT, "Thread page exceeded its limit"));
      return;
    }
    g_autoptr(GhMessage) m = room_new_message_with_id(room, update->event_json, update->event_id, NULL);
    if (!m || !gh_message_is_signed(m) || g_strcmp0(gh_message_get_room_id(m), room->room_id) != 0 ||
        (room->buzz_forum && gh_message_get_kind(m) !=
          (read->lookup_root ? GH_BUZZ_KIND_FORUM_POST : GH_BUZZ_KIND_FORUM_COMMENT)))
      return;
    gint64 at = gh_message_get_created_at(m);
    if (at > read->until)
      return;
    read->oldest = MIN(read->oldest, at);
    if (read->lookup_root) {
      if (g_str_equal(gh_message_get_rumor_id(m), root) && !gh_message_get_buzz_parent(m))
        g_ptr_array_add(read->page, g_steal_pointer(&m));
    } else {
      for (guint i = read->anchor; i < read->end; i++)
        if (thread_child(m, root, g_ptr_array_index(read->queue, i))) {
          g_ptr_array_add(read->page, g_steal_pointer(&m));
          break;
        }
    }
    return;
  }
  if (update->notice == GH_RELAY_NOTICE_AUTH_REFUSED) {
    g_autoptr(GhNip29Service) service = g_object_ref(room->service);
    thread_finish(room, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Thread sign-in refused"));
    g_signal_emit(service, managed_auth_refused, 0, room_relay(room), update->detail);
    return;
  }
  if (update->notice == GH_RELAY_NOTICE_CLOSED && update->auth_retry_pending) {
    /* AUTH restarts this REQ. Its interrupted page has no EOSE. */
    g_ptr_array_set_size(read->page, 0);
    read->oldest = G_MAXINT64;
    read->count = 0;
    return;
  }
  if (update->notice == GH_RELAY_NOTICE_CLOSED || update->notice == GH_RELAY_NOTICE_DISCONNECTED ||
      update->notice == GH_RELAY_NOTICE_ERROR ||
      (update->notice == GH_RELAY_NOTICE_EOSE && (update->incomplete || !update->authenticated))) {
    thread_finish(room, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT, "Thread history interrupted"));
    return;
  }
  if (update->notice != GH_RELAY_NOTICE_EOSE)
    return;
  thread_close_scope(read);
  GhNip29Service *self = room->service;
  for (guint i = 0; i < read->page->len && room->thread_read == task; i++) {
    if (cancel && g_cancellable_is_cancelled(cancel)) {
      thread_cancel(room);
      return;
    }
    GhMessage *m = g_ptr_array_index(read->page, i);
    const gchar *id = gh_message_get_rumor_id(m);
    gh_message_mark_buzz_history(m);
    g_autoptr(GError) error = NULL;
    GhBuzzForumBinding binding = forum_comment_binding(room, m, &error);
    if (binding == FORUM_STORE_ERROR) {
      thread_finish(room, g_steal_pointer(&error));
      return;
    }
    if (binding == FORUM_MISSING)
      forum_hold(room, id, gh_message_get_rumor_json(m), TRUE, 0);
    if (binding != FORUM_BOUND)
      continue;
    GhConversationAddResult added = gh_conversation_store_admit(self->conversations, m, id, &error);
    if (room->thread_read != task)
      return;
    if (added == GH_CONVERSATION_ADD_FAILED || added == GH_CONVERSATION_ADD_REJECTED) {
      thread_finish(room, error ? g_steal_pointer(&error) :
        g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED, "Could not store thread history"));
      return;
    }
    if (added != GH_CONVERSATION_ADD_HIDDEN && !g_hash_table_contains(read->visited, id)) {
      gchar *key = g_strdup(id);
      g_ptr_array_add(read->queue, key);
      g_hash_table_add(read->visited, key);
    }
  }
  if (room->buzz_forum)
    forum_drain(room);
  if (read->lookup_root) {
    read->lookup_root = FALSE;
  } else if (read->count < read->limit) {
    read->anchor = read->end;
    read->end = read->anchor;
    read->until = read->snapshot;
  } else if (read->oldest < read->until) {
    /* Inclusive cursor: never skip unseen rows sharing the boundary second. */
    read->until = read->oldest;
  } else {
    thread_finish(room, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT, "Thread page cannot advance safely"));
    return;
  }
  thread_next(room);
}

static void
thread_next(GhNip29Room *room)
{
  GhNip29Service *self = room->service;
  ThreadRead *read = g_task_get_task_data(room->thread_read);
  GCancellable *cancel = g_task_get_cancellable(room->thread_read);
  if (!self || !running(self) || !room->buzz_access || (cancel && g_cancellable_is_cancelled(cancel))) {
    thread_cancel(room);
    return;
  }
  if (read->anchor == read->queue->len) {
    thread_finish(room, NULL);
    return;
  }
  if (++read->requests > THREAD_MAX_REQS || read->queue->len >= THREAD_MAX_ROWS) {
    thread_finish(room, g_error_new_literal(G_IO_ERROR, G_IO_ERROR_PARTIAL_INPUT, "Thread history budget reached"));
    return;
  }
  g_ptr_array_set_size(read->page, 0);
  read->oldest = G_MAXINT64;
  read->count = 0;
  const gchar *anchor = g_ptr_array_index(read->queue, read->anchor);
  NostrFilters *filters = nostr_filters_new();
  NostrFilter *filter = nostr_filter_new();
  int kinds[] = { NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE, GH_BUZZ_KIND_RICH };
  int forum_kind = read->lookup_root ? GH_BUZZ_KIND_FORUM_POST : GH_BUZZ_KIND_FORUM_COMMENT;
  if (room->buzz_forum)
    nostr_filter_set_kinds(filter, &forum_kind, 1);
  else
    nostr_filter_set_kinds(filter, kinds, G_N_ELEMENTS(kinds));
  nostr_filter_tags_append(filter, "h", room_group_id(room), NULL);
  if (read->lookup_root)
    nostr_filter_set_ids(filter, &anchor, 1);
  else {
    if (read->end == read->anchor)
      read->end = MIN(read->queue->len, read->anchor + THREAD_BATCH);
    for (guint i = read->anchor; i < read->end; i++)
      nostr_filter_tags_append(filter, "e", g_ptr_array_index(read->queue, i), NULL);
  }
  nostr_filter_set_until_i64(filter, read->until);
  nostr_filter_set_limit(filter, read->lookup_root ? 1 : read->limit);
  nostr_filters_add(filters, filter);
  nostr_filter_free(filter);
  GhRelayScope *scope = self->custom_scope
    ? gh_relay_scope_new_with_transport(self->generation, filters, &self->scope_transport,
                                        self->scope_data, thread_scope_update, room)
    : gh_relay_scope_new(self->generation, filters, thread_scope_update, room);
  g_autofree gchar *isolation = gh_relay_group_isolation(self->account, room_relay(room));
  gh_relay_scope_set_isolation(scope, isolation);
  read->scope = scope;
  if (self->custom_scope && self->has_scope_auth)
    gh_relay_scope_set_auth_transport(scope, &self->scope_auth);
  g_autoptr(GError) error = NULL;
  if (!gh_relay_scope_add_url(scope, room_relay(room), &error) ||
      !gh_relay_scope_set_url_address_user_selected(scope, room_relay(room), TRUE, &error) ||
      !gh_auth_policy_apply_scope(self->policy, scope, gh_buzz_workspace_auth_purpose(), room_relay(room), &error)) {
    thread_finish(room, g_steal_pointer(&error));
    return;
  }
  gh_relay_scope_require_authenticated_events(scope);
  gh_relay_scope_start(scope);
}

void
gh_nip29_room_load_thread_async(GhNip29Room *room, const gchar *root, GCancellable *cancel,
                                GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail(GH_IS_NIP29_ROOM(room));
  g_autoptr(GTask) task = g_task_new(room, cancel, callback, data);
  if (!room->service || !room->buzz_access || !root || strlen(root) != 64 ||
      strspn(root, "0123456789abcdef") != 64) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid thread scope");
    return;
  }
  thread_cancel(room);
  ThreadRead *read = g_new0(ThreadRead, 1);
  read->queue = g_ptr_array_new_with_free_func(g_free);
  read->visited = g_hash_table_new(g_str_hash, g_str_equal);
  read->page = g_ptr_array_new_with_free_func(g_object_unref);
  read->lookup_root = TRUE;
  read->limit = room_history_limit(room, THREAD_PAGE);
  read->until = read->snapshot = now_unix(room->service) + GH_NIP29_MAX_FUTURE_SKEW_SECONDS;
  g_ptr_array_add(read->queue, g_strdup(root));
  g_hash_table_add(read->visited, g_ptr_array_index(read->queue, 0));
  g_task_set_task_data(task, read, thread_read_free);
  room->thread_read = g_steal_pointer(&task);
  if (cancel) {
    read->cancel = g_cancellable_source_new(cancel);
    g_source_set_callback(read->cancel, G_SOURCE_FUNC(thread_caller_cancelled), room, NULL);
    g_source_attach(read->cancel, g_task_get_context(room->thread_read));
  }
  thread_next(room);
}

gboolean
gh_nip29_room_load_thread_finish(GhNip29Room *room, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, room), FALSE);
  return g_task_propagate_boolean(G_TASK(result), error);
}

static gboolean
history_start_page(GhNip29Room *room)
{
  GhNip29Service *self = room->service;
  if (!self || !running(self) || !room_reads(room) || !join_subscribed(room->join) || room->history_scope)
    return FALSE;
  gint64 until = room->history_scan_oldest ? room->history_scan_oldest : room->history_oldest;
  if (until <= 0) {
    GhConversation *conversation =
      gh_conversation_store_lookup(self->conversations, room->room_id);
    guint n = conversation ? g_list_model_get_n_items(G_LIST_MODEL(conversation)) : 0;
    if (n > 0) {
      g_autoptr(GhMessage) oldest = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
      until = gh_message_get_created_at(oldest);
    }
  }
  NostrFilters *filters = nostr_filters_new();
  NostrFilter *filter = nostr_filter_new();
  int kinds[] = { NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE, NOSTR_KIND_SIMPLE_GROUP_THREADED_REPLY,
                  NOSTR_KIND_SIMPLE_GROUP_THREAD, NOSTR_KIND_SIMPLE_GROUP_REPLY };
  int buzz_kinds[] = { NOSTR_KIND_SIMPLE_GROUP_CHAT_MESSAGE, GH_BUZZ_KIND_RICH,
                       GH_BUZZ_KIND_FORUM_POST, GH_BUZZ_KIND_FORUM_COMMENT };
  if (room->buzz_managed)
    nostr_filter_set_kinds(filter, buzz_kinds,
                           room->buzz_forum ? G_N_ELEMENTS(buzz_kinds) : room->buzz_stream ? 3 : 2);
  else
    nostr_filter_set_kinds(filter, kinds, G_N_ELEMENTS(kinds));
  nostr_filter_tags_append(filter, "h", room_group_id(room), NULL);
  if (until > 0)
    nostr_filter_set_until_i64(filter, until);
  nostr_filter_set_limit(filter, room_history_limit(room, GH_NIP29_SERVICE_PAGE_LIMIT));
  nostr_filters_add(filters, filter);
  nostr_filter_free(filter);
  GhRelayScope *scope = self->custom_scope
    ? gh_relay_scope_new_with_transport(self->generation, filters, &self->scope_transport,
                                        self->scope_data, on_history_scope_update, room)
    : gh_relay_scope_new(self->generation, filters, on_history_scope_update, room);
  g_autofree gchar *isolation = gh_relay_group_isolation(self->account, room_relay(room));
  gh_relay_scope_set_isolation(scope, isolation);
  if (self->custom_scope && self->has_scope_auth)
    gh_relay_scope_set_auth_transport(scope, &self->scope_auth);
  g_autoptr(GError) error = NULL;
  if (!gh_relay_scope_add_url(scope, room_relay(room), &error)) {
    gh_relay_scope_unref(scope);
    g_warning("Groundhog cannot read group history: %s", error->message);
    return FALSE;
  }
  gboolean managed = gh_nip29_service_is_managed(self, room_relay(room));
  if (managed) {
    gh_relay_scope_require_authenticated_events(scope);
    gh_relay_scope_set_url_address_user_selected(scope, room_relay(room), TRUE, NULL);
  }
  if (!gh_auth_policy_apply_scope(self->policy, scope,
                                  managed ? gh_buzz_workspace_auth_purpose() : GH_AUTH_PURPOSE_GROUP,
                                  room_relay(room), &error))
    g_clear_error(&error);
  room->history_scope = scope;
  room->history_events = g_ptr_array_new_with_free_func(g_object_unref);
  room->history_requested_until = until > 0 ? until : G_MAXINT64;
  room->history_page_oldest = G_MAXINT64;
  room->history_page_newest = 0;
  room->history_page_count = 0;
  room->history_pages++;
  history_refresh_availability(room);
  gh_relay_scope_start(scope);
  return TRUE;
}

static void
recover_loaded_projection(GhNip29Service *self, GhConversation *conversation)
{
  GhNip29Room *room = g_hash_table_lookup(self->by_room_id, gh_conversation_get_room_id(conversation));
  if (!room || !room->buzz_access || room->buzz_edit_lookup)
    return;
  GListModel *model = G_LIST_MODEL(conversation);
  guint n = g_list_model_get_n_items(model);
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(model, i);
    if (gh_message_get_buzz_edit_unavailable(message)) {
      room_recover_edit(room, gh_message_get_rumor_id(message));
      break;
    }
  }
}

static gboolean
after_older_page(GhNip29Service *self, GhConversation *conversation, guint loaded, GError **error)
{
  if (loaded > 0)
    recover_loaded_projection(self, conversation);
  if (loaded > 0 || gh_conversation_get_floor(conversation, NULL, NULL))
    return TRUE;
  GhNip29Room *room = g_hash_table_lookup(self->by_room_id,
                                          gh_conversation_get_room_id(conversation));
  if (!room || room->history_state != HISTORY_INCOMPLETE)
    return TRUE;
  if (gh_nip29_room_history_pending(room))
    return TRUE;
  if (!running(self)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_CONNECTED,
                        "The group relay is offline");
    return FALSE;
  }
  room->history_pages = 0;
  return history_start_page(room);
}

gboolean
gh_nip29_service_load_older(GhNip29Service *self, GhConversation *conversation, guint limit,
                            guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), FALSE);
  guint loaded = 0;
  if (!gh_store_nip29_load_older(self->rooms_store, conversation, limit, &loaded, error))
    return FALSE;
  if (out_loaded)
    *out_loaded = loaded;
  return after_older_page(self, conversation, loaded, error);
}

typedef struct {
  GTask *task;
  GhNip29Room *room;
  GhConversation *conversation;
  GhStoreNip29PageDirection direction;
  guint64 generation, admission_generation;
  gboolean managed, forum, stream;
} TimelinePage;

static gboolean
timeline_page_current(gpointer data)
{
  TimelinePage *page = data;
  GhNip29Service *self = g_task_get_source_object(page->task);
  GhNip29Room *room = page->room;
  return room->service == self && self->store && self->generation == page->generation &&
    !room->removing && room->admission_generation == page->admission_generation &&
    room->buzz_managed == page->managed && (!page->managed || room->buzz_access) &&
    room->buzz_forum == page->forum && room->buzz_stream == page->stream &&
    gh_conversation_store_lookup(self->conversations, room->room_id) == page->conversation;
}

static void
timeline_page_free(TimelinePage *page)
{
  g_object_unref(page->task);
  g_object_unref(page->room);
  g_object_unref(page->conversation);
  g_free(page);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(TimelinePage, timeline_page_free)

static void
timeline_page_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(TimelinePage) page = data;
  GhNip29Service *self = g_task_get_source_object(page->task);
  if (g_task_return_error_if_cancelled(page->task))
    return;
  if (!timeline_page_current(page)) {
    g_task_return_new_error(page->task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "Group access changed");
    return;
  }
  g_autoptr(GError) error = NULL;
  if (!g_task_propagate_boolean(G_TASK(result), &error)) {
    g_task_return_error(page->task, g_steal_pointer(&error));
    return;
  }
  guint loaded = GPOINTER_TO_UINT(g_task_get_task_data(G_TASK(result)));
  if (page->direction == GH_STORE_NIP29_PAGE_OLDER) {
    if (!after_older_page(self, page->conversation, loaded, &error)) {
      if (error)
        g_task_return_error(page->task, g_steal_pointer(&error));
      else
        g_task_return_new_error(page->task, G_IO_ERROR, G_IO_ERROR_FAILED,
                                "Could not request older group messages");
      return;
    }
  } else {
    recover_loaded_projection(self, page->conversation);
  }
  g_task_set_task_data(page->task, GUINT_TO_POINTER(loaded), NULL);
  g_task_return_boolean(page->task, TRUE);
}

gboolean
gh_nip29_service_try_page_worker(GhNip29Service *self, GhConversation *conversation,
                                  GhStoreNip29PageDirection direction, GCancellable *cancel,
                                  GAsyncReadyCallback callback, gpointer data)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self) && GH_IS_CONVERSATION(conversation), FALSE);
  if (!self->rooms_store || !gh_store_has_worker(self->store))
    return FALSE;
  g_autoptr(GTask) task = g_task_new(self, cancel, callback, data);
  GhNip29Room *room = g_hash_table_lookup(self->by_room_id,
                                         gh_conversation_get_room_id(conversation));
  if (!room || room->removing || (room->buzz_managed && !room->buzz_access)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Group access changed");
    return TRUE;
  }
  TimelinePage *page = g_new0(TimelinePage, 1);
  page->task = g_steal_pointer(&task);
  page->room = g_object_ref(room);
  page->conversation = g_object_ref(conversation);
  page->direction = direction;
  page->generation = self->generation;
  page->admission_generation = room->admission_generation;
  page->managed = room->buzz_managed;
  page->forum = room->buzz_forum;
  page->stream = room->buzz_stream;
  if (!gh_store_nip29_try_page_worker(self->rooms_store, conversation, direction,
        GH_CONVERSATION_WINDOW_PAGE, cancel, timeline_page_current, page, timeline_page_ready, page)) {
    timeline_page_free(page);
    return FALSE;
  }
  return TRUE;
}

gboolean
gh_nip29_service_load_newer(GhNip29Service *self, GhConversation *conversation, guint limit,
                            guint *out_loaded, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), FALSE);
  if (!gh_store_nip29_load_newer(self->rooms_store, conversation, limit, out_loaded, error))
    return FALSE;
  recover_loaded_projection(self, conversation);
  return TRUE;
}

gboolean
gh_nip29_room_admit_history_lookup(GhNip29Room *room, GhMessage *message, GError **error)
{
  if (!room->service || !running(room->service) || !room->buzz_access ||
      !gh_message_is_buzz(message) || !gh_message_is_signed(message) ||
      g_strcmp0(room->room_id, gh_message_get_room_id(message)) != 0) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Invalid room history lookup");
    return FALSE;
  }
  if (forum_comment_binding(room, message, error) != FORUM_BOUND)
    return FALSE;
  gh_message_mark_buzz_history(message);
  GhConversationAddResult added = gh_conversation_store_admit(room->service->conversations,
    message, gh_message_get_rumor_id(message), error);
  if (room->buzz_forum && (added == GH_CONVERSATION_ADD_NEW || added == GH_CONVERSATION_ADD_DUPLICATE))
    forum_drain(room);
  return added == GH_CONVERSATION_ADD_NEW || added == GH_CONVERSATION_ADD_DUPLICATE;
}

static gboolean
history_lookup_current(gpointer data)
{
  GTask *task = data;
  return room_admission_current(g_task_get_task_data(task));
}

static void
history_lookup_admitted(GhMessage *message, const gchar *id, GhConversationAddResult added,
                        const GError *error, gpointer data)
{
  (void)message;
  (void)id;
  GTask *task = data;
  GhNip29Room *room = g_task_get_source_object(task);
  if (g_task_return_error_if_cancelled(task))
    return;
  if (error) {
    g_task_return_error(task, g_error_copy(error));
  } else {
    gboolean admitted = added == GH_CONVERSATION_ADD_NEW || added == GH_CONVERSATION_ADD_DUPLICATE;
    if (admitted && room->buzz_forum && history_lookup_current(task))
      forum_drain(room);
    g_task_return_boolean(task, admitted);
  }
}

void
gh_nip29_room_admit_history_lookup_async(GhNip29Room *room, GhMessage *message, GCancellable *cancel,
                                        GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(room, cancel, callback, data);
  g_task_set_source_tag(task, gh_nip29_room_admit_history_lookup_async);
  GhNip29Service *self = room->service;
  if (!self || !running(self) || !room->buzz_access || !gh_message_is_buzz(message) ||
      !gh_message_is_signed(message) || g_strcmp0(room->room_id, gh_message_get_room_id(message))) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Invalid room history lookup");
    return;
  }
  if (!gh_store_has_worker(self->store)) {
    g_autoptr(GError) error = NULL;
    gboolean admitted = gh_nip29_room_admit_history_lookup(room, message, &error);
    if (error)
      g_task_return_error(task, g_steal_pointer(&error));
    else
      g_task_return_boolean(task, admitted);
    return;
  }
  RoomAdmission *binding = g_new0(RoomAdmission, 1);
  *binding = (RoomAdmission){ .room = room, .joined_at = room->joined_at, .left_at = room->left_at,
    .managed_epoch = room_managed_epoch(room), .generation = room->admission_generation };
  g_task_set_task_data(task, binding, g_free);
  gh_message_mark_buzz_history(message);
  gh_conversation_store_admit_inbound(self->conversations, message, gh_message_get_rumor_id(message),
    cancel, history_lookup_current, history_lookup_admitted, g_steal_pointer(&task), g_object_unref);
}

gboolean
gh_nip29_room_admit_history_lookup_finish(GhNip29Room *room, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, room) &&
    g_async_result_is_tagged(result, gh_nip29_room_admit_history_lookup_async), FALSE);
  return g_task_propagate_boolean(G_TASK(result), error);
}

gboolean
gh_nip29_room_history_pending(GhNip29Room *room)
{
  return room->history_scope || room->history_idle || room->history_commit;
}

gboolean
gh_nip29_room_page_history(GhNip29Room *room, GhConversation *conversation,
                           gboolean newer, guint *loaded, GError **error)
{
  if (!room->service || !room->buzz_access ||
      g_strcmp0(room->room_id, gh_conversation_get_room_id(conversation)) != 0) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Room access changed");
    return FALSE;
  }
  return newer ? gh_nip29_service_load_newer(room->service, conversation,
                                            GH_CONVERSATION_WINDOW_PAGE, loaded, error) :
                 gh_nip29_service_load_older(room->service, conversation,
                                            GH_CONVERSATION_WINDOW_PAGE, loaded, error);
}

static void
page_history_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  g_autoptr(GError) error = NULL;
  if (g_task_propagate_boolean(G_TASK(result), &error))
    g_task_return_int(task, GPOINTER_TO_UINT(g_task_get_task_data(G_TASK(result))));
  else
    g_task_return_error(task, g_steal_pointer(&error));
}

void
gh_nip29_room_page_history_async(GhNip29Room *room, GhConversation *conversation,
                                 gboolean newer, GCancellable *cancel,
                                 GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(room, cancel, callback, data);
  g_task_set_source_tag(task, gh_nip29_room_page_history_async);
  if (!room->service || !room->buzz_access ||
      g_strcmp0(room->room_id, gh_conversation_get_room_id(conversation)) != 0) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Room access changed");
    return;
  }
  if (gh_nip29_service_try_page_worker(room->service, conversation,
        newer ? GH_STORE_NIP29_PAGE_NEWER : GH_STORE_NIP29_PAGE_OLDER,
        cancel, page_history_ready, task)) {
    g_steal_pointer(&task);
    return;
  }
  g_autoptr(GError) error = NULL;
  guint loaded = 0;
  if (gh_nip29_room_page_history(room, conversation, newer, &loaded, &error))
    g_task_return_int(task, loaded);
  else if (error)
    g_task_return_error(task, g_steal_pointer(&error));
  else
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED, "Could not load group history");
}

gint
gh_nip29_room_page_history_finish(GhNip29Room *room, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, room) &&
                       g_async_result_is_tagged(result, gh_nip29_room_page_history_async), -1);
  return (gint)g_task_propagate_int(G_TASK(result), error);
}

gboolean
gh_nip29_service_reset_latest(GhNip29Service *self, GhConversation *conversation,
                              GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), FALSE);
  if (!gh_store_nip29_reset_latest(self->rooms_store, conversation, error))
    return FALSE;
  recover_loaded_projection(self, conversation);
  return TRUE;
}

static gboolean
can_forget_room(GhNip29Service *self, GhNip29Room *room, GError **error)
{
  if (!GH_IS_NIP29_ROOM(room) || room->service != self || !self->store ||
      join_subscribed(room->join)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                        "Leave the group before forgetting it");
    return FALSE;
  }
  if (room->removing || room->intent) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING, "This group is being removed");
    return FALSE;
  }
  return TRUE;
}

gboolean
gh_nip29_service_forget(GhNip29Service *self, GhNip29Room *room, GError **error)
{
  g_return_val_if_fail(GH_IS_NIP29_SERVICE(self), FALSE);
  if (!can_forget_room(self, room, error))
    return FALSE;
  room_save_cancel(room);
  if (!persist_room_removal(self->store, room->conversation_id, error)) {
    room_save(room);
    return FALSE;
  }
  project_room_removal(room);
  return TRUE;
}

void
gh_nip29_service_forget_async(GhNip29Service *self, GhNip29Room *room,
                             GAsyncReadyCallback callback, gpointer data)
{
  g_return_if_fail(GH_IS_NIP29_SERVICE(self));
  g_autoptr(GTask) task = g_task_new(self, NULL, callback, data);
  g_task_set_source_tag(task, gh_nip29_service_forget_async);
  g_autoptr(GError) error = NULL;
  if (!can_forget_room(self, room, &error)) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  queue_room_removal(room, task);
}

gboolean
gh_nip29_service_forget_finish(GhNip29Service *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self) &&
                        g_async_result_is_tagged(result, gh_nip29_service_forget_async), FALSE);
  return g_task_propagate_boolean(G_TASK(result), error);
}

/* ---- Workspace admission --------------------------------------------------- */

gboolean
gh_nip29_service_is_managed(GhNip29Service *self, const gchar *url)
{
  g_autofree gchar *normalized = gh_nip29_normalize_relay_url(url, NULL);
  Relay *relay = normalized ? g_hash_table_lookup(self->relays, normalized) : NULL;
  return relay && relay->managed;
}

static void
managed_hide(GhNip29Service *self, GhNip29Room *room)
{
  if (room->hydration) {
    g_cancellable_cancel(room->hydration);
    g_clear_object(&room->hydration);
  }
  room->buzz_managed = TRUE;
  room->buzz_join_id[0] = 0;
  if (room->intent)
    g_cancellable_cancel(room->intent);
  gboolean had_access = room->buzz_access;
  if (had_access) {
    /* Serialize a revocation against a control's commit, not just against
     * publication. A tagless job may still own another room of this REQ. */
    if (room->live_controls_pending)
      gh_store_invalidate_work(self->store);
    room->admission_generation++;
  }
  room->buzz_access = FALSE;
  Relay *relay = forum_relay(room);
  for (GList *link = relay ? relay->forum_pending.head : NULL; link;) {
    GList *next = link->next;
    ForumPending *pending = link->data;
    if (g_str_equal(pending->channel, room_group_id(room))) {
      g_queue_delete_link(&relay->forum_pending, link);
      g_free(pending);
    }
    link = next;
  }
  if (room->buzz_edit_lookup) {
    g_cancellable_cancel(room->buzz_edit_lookup);
    g_clear_object(&room->buzz_edit_lookup);
  }
  thread_cancel(room);
  history_close(room);
  room_set_read(room, GH_NIP29_READ_IDLE, NULL);
  gh_conversation_store_remove(self->conversations, room->room_id);
  room_show(self, room, FALSE);
  if (had_access)
    room_notify(room, ROOM_PROP_BUZZ_ACCESS);
}

void
gh_nip29_service_suspend_managed(GhNip29Service *self, const gchar *url)
{
  Relay *relay = g_hash_table_lookup(self->relays, url);
  if (!relay || !relay->managed)
    return;
  relay->epoch = 0;
  g_clear_handle_id(&relay->batch_idle, g_source_remove);
  relay_close(relay);
  if (relay->key_fetch) {
    g_cancellable_cancel(relay->key_fetch);
    g_clear_object(&relay->key_fetch);
  }
  for (guint i = 0; relay->batches && i < relay->batches->len; i++)
    relay_close(g_ptr_array_index(relay->batches, i));
  if (self->outbox)
    gh_nip29_outbox_access_changed(self->outbox, url);
  for (guint i = 0; i < self->rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(self->rooms, i);
    if (g_str_equal(room_relay(room), url))
      managed_hide(self, room);
  }
}

void
gh_nip29_service_register_managed(GhNip29Service *self, const gchar *url)
{
  Relay *relay = relay_get(self, url);
  if (!relay->managed) {
    relay->managed = TRUE;
    relay->batches = g_ptr_array_new_with_free_func(relay_free);
    gh_nip29_service_suspend_managed(self, url);
  }
}

void
gh_nip29_service_drop_managed_rooms(GhNip29Service *self, const gchar *url)
{
  Relay *relay = g_hash_table_lookup(self->relays, url);
  if (!relay || !relay->managed)
    return;
  gh_nip29_service_suspend_managed(self, url);
  g_ptr_array_set_size(relay->batches, 0);
  for (guint i = self->rooms->len; i > 0; i--) {
    GhNip29Room *room = g_ptr_array_index(self->rooms, i - 1);
    if (!g_str_equal(room_relay(room), url))
      continue;
    room_save_cancel(room);
    g_hash_table_remove(self->by_key, room->key);
    g_hash_table_remove(self->by_room_id, room->room_id);
    room->batch = NULL;
    room->service = NULL;
    g_ptr_array_remove_index(self->rooms, i - 1);
  }
  /* Keep an in-session suppression for stale kind-10009 entries. */
}

void
gh_nip29_service_open_managed(GhNip29Service *self, const gchar *url, const gchar *key,
                             guint64 generation, guint64 epoch, guint page_limit,
                             GhBuzzWorkspace *workspace)
{
  Relay *relay = g_hash_table_lookup(self->relays, url);
  if (!relay || !relay->managed || !generation || self->generation != generation || !epoch)
    return;
  g_free(relay->key);
  relay->key = g_strdup(key);
  relay->generation = generation;
  relay->epoch = epoch;
  g_weak_ref_set(&relay->admin_workspace, workspace);
  relay->page_limit = page_limit;
}

static Relay *
managed_relay(GhNip29Service *self, const gchar *url, guint64 generation, guint64 epoch)
{
  Relay *relay = g_hash_table_lookup(self->relays, url);
  return relay && relay->managed && relay->key && generation && generation == self->generation &&
    generation == relay->generation && epoch && epoch == relay->epoch ? relay : NULL;
}

static GhNip29Room *
managed_room(GhNip29Service *self, GhNip29GroupKey *key, GError **error)
{
  GhNip29Room *room = g_hash_table_lookup(self->by_key, key);
  return room ? room : room_create_stored(self, key, error);
}

const gchar *
gh_nip29_room_get_buzz_role(GhNip29Room *room, const gchar *pubkey)
{
  return room->buzz_managed && room->buzz_access && room->buzz_roles && pubkey ?
    g_hash_table_lookup(room->buzz_roles, pubkey) : NULL;
}

NostrEvent *
gh_nip29_room_dup_buzz_snapshot(GhNip29Room *room, gint kind)
{
  gint slot = kind - NOSTR_KIND_SIMPLE_GROUP_METADATA;
  if (!room->buzz_managed || !room->buzz_access || slot < 0 || slot >= SNAPSHOTS ||
      !room->snapshots[slot])
    return NULL;
  g_autoptr(NostrEvent) event = nostr_event_new();
  return nostr_event_deserialize_signed(event, room->snapshots[slot], NULL) ==
    NOSTR_EVENT_VALIDATION_OK ? g_steal_pointer(&event) : NULL;
}

static GhNip29Room *
prepare_buzz_admin(GhNip29Service *self, const gchar *url, guint64 generation, guint64 epoch,
                   const gchar *channel, NostrEvent *event, gboolean worker, gboolean *created,
                   gchar **wire, GError **error)
{
  if (!managed_relay(self, url, generation, epoch) || !g_uuid_string_is_valid(channel) ||
      g_strcmp0(first_tag_value(event, "h"), channel) != 0) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "Workspace channel access has not been verified");
    return NULL;
  }
  gint kind = nostr_event_get_kind(event);
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(url, channel, error);
  if (!key)
    return NULL;
  GhNip29Room *room = g_hash_table_lookup(self->by_key, key);
  *created = !room && kind == NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP;
  if (*created)
    room = worker ? room_new(self, key) : managed_room(self, key, error);
  else if (!room || !gh_nip29_room_get_buzz_access(room) ||
           kind == NOSTR_KIND_SIMPLE_GROUP_CREATE_GROUP) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "Workspace channel access has not been verified");
    return NULL;
  }
  if (!room)
    return NULL;
  nostr_event_set_pubkey(event, self->account);
  nostr_event_set_created_at(event, now_unix(self));
  *wire = nostr_event_serialize_compact(event);
  if (!*wire || (worker && !managed_target(url, channel, kind, NULL, *wire,
                                            &(gboolean){FALSE}, self))) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "Workspace channel permissions changed");
    if (worker && *created)
      project_room_removal(room);
    return NULL;
  }
  return room;
}

GhNip29Op *
gh_nip29_service_enqueue_buzz_admin(GhNip29Service *self, const gchar *url,
  guint64 generation, guint64 epoch, const gchar *channel, NostrEvent *event, GError **error)
{
  gboolean created;
  g_autofree gchar *wire = NULL;
  GhNip29Room *room = prepare_buzz_admin(self, url, generation, epoch, channel, event, FALSE,
                                        &created, &wire, error);
  return room ? gh_nip29_outbox_enqueue(self->outbox, room->conversation_id, wire, error) : NULL;
}

void
gh_nip29_service_enqueue_buzz_admin_async(GhNip29Service *self, const gchar *url,
  guint64 generation, guint64 epoch, const gchar *channel, NostrEvent *event,
  GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, NULL, callback, data);
  g_autoptr(GError) error = NULL;
  if (!gh_store_has_worker(self->store)) {
    GhNip29Op *op = gh_nip29_service_enqueue_buzz_admin(self, url, generation, epoch, channel,
                                                       event, &error);
    if (op)
      g_task_return_pointer(task, op, g_object_unref);
    else
      g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  gboolean created;
  g_autofree gchar *wire = NULL;
  GhNip29Room *room = prepare_buzz_admin(self, url, generation, epoch, channel, event, TRUE,
                                        &created, &wire, &error);
  if (!room) {
    g_task_return_error(task, g_steal_pointer(&error));
  } else if (room->intent) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PENDING,
                            "Another group operation is being saved");
  } else {
    queue_room_intent(room, GH_NIP29_JOIN_NONE, wire, nostr_event_get_created_at(event), FALSE,
                      created, nostr_event_get_kind(event), task);
  }
}

GhNip29Op *
gh_nip29_service_enqueue_buzz_admin_finish(GhNip29Service *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

static void
assign_batch(Relay *relay, GhNip29Room *room)
{
  if (!room->batch) {
    Relay *batch = relay->batches->len ?
      g_ptr_array_index(relay->batches, relay->batches->len - 1) : NULL;
    if (!batch || batch->batch_rooms->len >= 4 /* Buzz: at most 10 filters; 2 + 2 per room */) {
      batch = g_new0(Relay, 1);
      batch->parent = relay;
      batch->service = relay->service;
      batch->url = g_strdup(relay->url);
      batch->managed = TRUE;
      batch->batch_rooms = g_ptr_array_new();
      g_ptr_array_add(relay->batches, batch);
    }
    room->batch = batch;
    g_ptr_array_add(batch->batch_rooms, room);
  }
  room->batch->generation = relay->generation;
  room->batch->page_limit = relay->page_limit;
}

gboolean
gh_nip29_room_get_buzz_dm(GhNip29Room *room)
{
  return room->buzz_managed && room->buzz_dm;
}

static void
show_managed_room(GhNip29Service *self, GhNip29Room *room)
{
  gh_conversation_store_ensure_group(self->conversations, room->room_id, room->name);
  room_show(self, room, TRUE);
  room_notify(room, ROOM_PROP_BUZZ_ACCESS);
  room_set_read(room, GH_NIP29_READ_SYNCING, NULL);
  batch_schedule(room->batch);
  room_save(room);
}

typedef struct {
  GhNip29Room *room;
  GCancellable *cancel;
  guint64 generation, epoch, admission;
} ManagedHydration;

static gboolean
managed_hydration_current(gpointer data)
{
  ManagedHydration *hydration = data;
  GhNip29Room *room = hydration->room;
  return room->service && room->hydration == hydration->cancel && room->buzz_access &&
    room->admission_generation == hydration->admission &&
    managed_relay(room->service, room_relay(room), hydration->generation, hydration->epoch);
}

static void
managed_hydrated(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autofree ManagedHydration *hydration = data;
  g_autoptr(GhNip29Room) room = hydration->room;
  g_autoptr(GCancellable) cancel = hydration->cancel;
  g_autoptr(GError) error = NULL;
  gboolean ok = g_task_propagate_boolean(G_TASK(result), &error);
  if (!managed_hydration_current(hydration))
    return;
  g_autoptr(GhNip29Service) self = g_object_ref(room->service);
  g_clear_object(&room->hydration);
  if (ok)
    show_managed_room(self, room);
  else {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_message("Groundhog could not restore a Workspace channel: %s", error->message);
    managed_hide(self, room);
  }
  if (managed_relay(self, room_relay(room), hydration->generation, hydration->epoch))
    g_signal_emit(self, managed_room_prepared, 0, room_relay(room), room_group_id(room), ok);
}

static gboolean
try_managed_hydration(GhNip29Service *self, GhNip29Room *room, guint64 epoch)
{
  if (!gh_store_has_worker(self->store))
    return FALSE;
  ManagedHydration *read = g_new0(ManagedHydration, 1);
  room->hydration = g_cancellable_new();
  read->room = g_object_ref(room);
  read->cancel = g_object_ref(room->hydration);
  read->generation = self->generation;
  read->epoch = epoch;
  read->admission = room->admission_generation;
  gh_store_nip29_try_hydrate_worker(self->rooms_store, room->room_id, read->cancel,
                                   managed_hydration_current, read, managed_hydrated, read);
  return TRUE;
}

GhNip29Room *
gh_nip29_service_adopt_managed(GhNip29Service *self, const gchar *url, guint64 generation,
                             guint64 epoch, const gchar *metadata, const gchar *members,
                             gboolean dm_visibility_ready, GError **error)
{
  Relay *relay = managed_relay(self, url, generation, epoch);
  g_autoptr(NostrEvent) meta = nostr_event_new();
  g_autoptr(NostrEvent) list = nostr_event_new();
  GhBuzzChannel decoded = {0};
  g_autoptr(GhNip29GroupKey) key = NULL;
  g_autoptr(GhNip29Group) verified = NULL;
  if (!relay || !metadata || !members ||
      nostr_event_deserialize_signed(meta, metadata, NULL) != NOSTR_EVENT_VALIDATION_OK ||
      nostr_event_deserialize_signed(list, members, NULL) != NOSTR_EVENT_VALIDATION_OK ||
      !gh_buzz_wire_channel(meta, &decoded) ||
      (g_str_equal(decoded.type, "dm") && !dm_visibility_ready) ||
      nostr_event_get_kind(list) != NOSTR_KIND_SIMPLE_GROUP_MEMBERS)
    goto unverified;
  key = gh_nip29_group_key_new(url, decoded.id, NULL);
  verified = key ? gh_nip29_group_new(key, relay->key, NULL) : NULL;
  if (!verified ||
      gh_nip29_group_admit_at(verified, meta, now_unix(self)) != GH_NIP29_ADMISSION_ACCEPTED ||
      gh_nip29_group_admit_at(verified, list, now_unix(self)) != GH_NIP29_ADMISSION_ACCEPTED ||
      gh_nip29_group_lookup_member(verified, self->account) != GH_NIP29_MEMBERSHIP_LISTED)
    goto unverified;
  GhNip29Room *room = g_hash_table_lookup(self->by_key, key);
  if (gh_store_has_worker(self->store) && (!room || room->conversation_id <= 0)) {
    gboolean created = !room;
    if (!room)
      room = room_new(self, key);
    g_object_ref(room);
    /* Don't grant access or put it in a REQ until the room row is durable.
     * The Workspace rechecks its current snapshots at completion. */
    room->adoption_waiting = TRUE;
    if (!room->intent)
      queue_room_intent(room, GH_NIP29_JOIN_NONE, NULL, 0, FALSE, created, 0, NULL);
    return room;
  }
  if (!room)
    room = managed_room(self, key, error);
  if (!room)
    return NULL;
  gboolean first = !room->buzz_access;
  room->buzz_dm = g_str_equal(decoded.type, "dm");
  assign_batch(relay, room);
  if (first) {
    g_clear_pointer(&room->group, gh_nip29_group_free);
    g_clear_pointer(&room->relay_pubkey, g_free);
    room_set_relay_key(room, relay->key);
  }
  room_admit_snapshot(room, meta, metadata);
  room_admit_snapshot(room, list, members);
  room->buzz_join_id[0] = 0;
  room->buzz_access = TRUE;
  if (first) {
    room->awaiting_state = FALSE;
    room->join = GH_NIP29_JOIN_MEMBER;
    room_notify(room, ROOM_PROP_JOIN_STATE);
    if (try_managed_hydration(self, room, epoch))
      return g_object_ref(room);
    gh_store_nip29_restore_managed(self->rooms_store, self->conversations,
                                  room->conversation_id, room->room_id, NULL);
    show_managed_room(self, room);
  }
  gh_nip29_outbox_access_changed(self->outbox, url);
  return g_object_ref(room);
unverified:
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                      "Workspace channel membership has not been verified");
  return NULL;
}

void
gh_nip29_service_suspend_managed_room(GhNip29Service *self, const gchar *url, const gchar *id)
{
  if (!gh_nip29_service_is_managed(self, url))
    return;
  g_autoptr(GhNip29GroupKey) key = gh_nip29_group_key_new(url, id, NULL);
  GhNip29Room *room = key ? g_hash_table_lookup(self->by_key, key) : NULL;
  if (!room)
    return;
  managed_hide(self, room);
  if (room->batch)
    batch_schedule(room->batch);
  gh_nip29_outbox_access_changed(self->outbox, url);
}

static GhNip29Room *
prepare_managed_join(GhNip29Service *self, const gchar *url, guint64 generation, guint64 epoch,
                     const gchar *metadata, gboolean worker, gchar **out_wire,
                     gboolean *created, gint64 *at, GError **error)
{
  Relay *relay = managed_relay(self, url, generation, epoch);
  g_autoptr(NostrEvent) meta = nostr_event_new();
  GhBuzzChannel channel = {0};
  g_autoptr(GhNip29GroupKey) key = NULL;
  g_autoptr(GhNip29Group) verified = NULL;
  if (relay && metadata &&
      nostr_event_deserialize_signed(meta, metadata, NULL) == NOSTR_EVENT_VALIDATION_OK &&
      gh_buzz_wire_channel(meta, &channel) && !g_str_equal(channel.type, "dm") &&
      channel.is_public && !channel.is_private && !channel.closed && !channel.admin_adds &&
      !channel.archived) {
    key = gh_nip29_group_key_new(url, channel.id, NULL);
    verified = key ? gh_nip29_group_new(key, relay->key, NULL) : NULL;
  }
  if (!verified ||
      gh_nip29_group_admit_at(verified, meta, now_unix(self)) != GH_NIP29_ADMISSION_ACCEPTED) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "This Workspace channel cannot be joined here");
    return NULL;
  }
  GhNip29Room *room = g_hash_table_lookup(self->by_key, key);
  *created = room == NULL;
  if (!room)
    room = worker ? room_new(self, key) : managed_room(self, key, error);
  if (!room)
    return NULL;
  if (room->intent || room->buzz_access || room->buzz_join_id[0]) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PENDING, "This channel is joined or pending");
    return NULL;
  }
  GhNip29TemplateContext context;
  room_context(room, &context);
  g_autofree gchar *request = gh_nip29_template_join_request(key, &context, NULL, NULL, error);
  g_autoptr(NostrEvent) event = nostr_event_new();
  if (!request ||
      nostr_event_deserialize_unsigned(event, request, NULL) != NOSTR_EVENT_VALIDATION_OK ||
      nostr_event_compute_id(event, room->buzz_join_id) != NOSTR_EVENT_VALIDATION_OK) {
    if (worker && *created)
      project_room_removal(room);
    if (error && !*error)
      g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid join request");
    return NULL;
  }
  *out_wire = g_steal_pointer(&request);
  *at = context.created_at;
  return room;
}

GhNip29Op *
gh_nip29_service_join_managed(GhNip29Service *self, const gchar *url, guint64 generation,
                              guint64 epoch, const gchar *metadata, GError **error)
{
  g_autofree gchar *wire = NULL;
  gboolean created;
  gint64 at;
  GhNip29Room *room = prepare_managed_join(self, url, generation, epoch, metadata,
                                         FALSE, &wire, &created, &at, error);
  if (!room)
    return NULL;
  GhNip29Op *op = room_enqueue(room, wire, error);
  if (!op)
    room->buzz_join_id[0] = 0;
  if (op)
    room->join_op = gh_nip29_op_get_outbox_id(op);
  return op;
}

void
gh_nip29_service_join_managed_async(GhNip29Service *self, const gchar *url, guint64 generation,
                                    guint64 epoch, const gchar *metadata,
                                    GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(self, NULL, callback, data);
  g_task_set_source_tag(task, gh_nip29_service_join_managed_async);
  g_autoptr(GError) error = NULL;
  if (!gh_store_has_worker(self->store)) {
    GhNip29Op *op = gh_nip29_service_join_managed(self, url, generation, epoch, metadata, &error);
    if (op)
      g_task_return_pointer(task, op, g_object_unref);
    else
      g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  g_autofree gchar *wire = NULL;
  gboolean created;
  gint64 at;
  GhNip29Room *room = prepare_managed_join(self, url, generation, epoch, metadata,
                                         TRUE, &wire, &created, &at, &error);
  if (!room) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  queue_room_intent(room, GH_NIP29_JOIN_NONE, wire, at, FALSE, created, 0, task);
}

GhNip29Op *
gh_nip29_service_join_managed_finish(GhNip29Service *self, GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, self) &&
                      g_async_result_is_tagged(result, gh_nip29_service_join_managed_async), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

gint64 gh_nip29_room_get_store_id(GhNip29Room *room) { return room->conversation_id; }

GhConversation *
gh_nip29_room_dup_buzz_conversation(GhNip29Room *room)
{
  if (!room->service || !room->buzz_access)
    return NULL;
  GhConversation *conversation = gh_conversation_store_lookup(room->service->conversations, room->room_id);
  return conversation ? g_object_ref(conversation) : NULL;
}

gboolean gh_nip29_room_get_buzz_access(GhNip29Room *room) { return room->buzz_access && !room->hydration; }
gboolean gh_nip29_room_get_buzz_read_only(GhNip29Room *room) { return room->buzz_read_only; }
gboolean gh_nip29_room_get_buzz_forum(GhNip29Room *room) { return room->buzz_forum; }

/* ---- GhNip29Room ----------------------------------------------------------------------- */

const gchar *
gh_nip29_room_get_relay_url(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), NULL);
  return room_relay(self);
}

const gchar *
gh_nip29_room_get_group_id(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), NULL);
  return room_group_id(self);
}

const gchar *
gh_nip29_room_get_room_id(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), NULL);
  return self->room_id;
}

const gchar *
gh_nip29_room_get_name(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), NULL);
  return self->name;
}

GhNip29JoinState
gh_nip29_room_get_join_state(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), GH_NIP29_JOIN_NONE);
  return self->intent ? self->intent_state : self->join;
}

GhNip29ReadState
gh_nip29_room_get_read_state(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), GH_NIP29_READ_IDLE);
  return self->read;
}

GhNip29RelayKeyState
gh_nip29_room_get_relay_key_state(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), GH_NIP29_RELAY_KEY_UNKNOWN);
  return self->key_state;
}

GhNip29MemberList
gh_nip29_room_get_members_state(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), GH_NIP29_MEMBERS_UNAVAILABLE);
  return self->members;
}

gboolean
gh_nip29_room_get_is_closed(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), FALSE);
  return self->closed;
}

gboolean
gh_nip29_room_get_is_private(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), FALSE);
  return self->private_;
}

gboolean
gh_nip29_room_get_is_restricted(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), FALSE);
  return self->restricted;
}

const gchar *
gh_nip29_room_get_detail(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), NULL);
  return self->detail;
}

const GhNip29Group *
gh_nip29_room_get_group(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), NULL);
  return self->group;
}

GhNip29Op *
gh_nip29_room_dup_request_op(GhNip29Room *self)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), NULL);
  gint64 id = self->join == GH_NIP29_JOIN_CREATING || (self->create_op && !self->join_op)
                ? self->create_op : self->join_op;
  if (self->intent)
    return NULL;
  if (!self->service || !self->service->outbox || id <= 0)
    return NULL;
  return gh_nip29_outbox_lookup(self->service->outbox, id);
}

GhNip29Authz
gh_nip29_room_check_permission(GhNip29Room *self, nostr_permission_t permission)
{
  g_return_val_if_fail(GH_IS_NIP29_ROOM(self), GH_NIP29_AUTHZ_DENIED_INVALID);
  if (!self->group || !self->service)
    return GH_NIP29_AUTHZ_UNKNOWN_NO_ADMINS;
  /* A caller's policy for the relay wins over one learnt from its NIP-11. */
  const GhNip29RolePolicy *policy = g_hash_table_lookup(self->service->role_policies,
                                                        room_relay(self));
  if (!policy)
    policy = g_hash_table_lookup(self->service->learned_policies, room_relay(self));
  return gh_nip29_group_check_permission(self->group, policy, self->service->account,
                                         permission);
}

static void
gh_nip29_room_get_property(GObject *object, guint prop_id, GValue *value, GParamSpec *pspec)
{
  GhNip29Room *self = GH_NIP29_ROOM(object);
  switch (prop_id) {
  case ROOM_PROP_RELAY_URL:
    g_value_set_string(value, room_relay(self));
    break;
  case ROOM_PROP_GROUP_ID:
    g_value_set_string(value, room_group_id(self));
    break;
  case ROOM_PROP_ROOM_ID:
    g_value_set_string(value, self->room_id);
    break;
  case ROOM_PROP_NAME:
    g_value_set_string(value, self->name);
    break;
  case ROOM_PROP_JOIN_STATE:
    g_value_set_enum(value, gh_nip29_room_get_join_state(self));
    break;
  case ROOM_PROP_READ_STATE:
    g_value_set_enum(value, self->read);
    break;
  case ROOM_PROP_RELAY_KEY_STATE:
    g_value_set_enum(value, self->key_state);
    break;
  case ROOM_PROP_MEMBERS_STATE:
    g_value_set_int(value, self->members);
    break;
  case ROOM_PROP_IS_CLOSED:
    g_value_set_boolean(value, self->closed);
    break;
  case ROOM_PROP_IS_PRIVATE:
    g_value_set_boolean(value, self->private_);
    break;
  case ROOM_PROP_IS_RESTRICTED:
    g_value_set_boolean(value, self->restricted);
    break;
  case ROOM_PROP_BUZZ_ACCESS:
    g_value_set_boolean(value, gh_nip29_room_get_buzz_access(self));
    break;
  case ROOM_PROP_BUZZ_READ_ONLY:
    g_value_set_boolean(value, self->buzz_read_only);
    break;
  case ROOM_PROP_DETAIL:
    g_value_set_string(value, self->detail);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
  }
}

static void
gh_nip29_room_finalize(GObject *object)
{
  GhNip29Room *self = GH_NIP29_ROOM(object);
  g_clear_object(&self->intent);
  g_clear_object(&self->hydration);
  g_assert(self->save_idle == 0);
  g_clear_object(&self->save_cancel);
  gh_nip29_group_key_free(self->key);
  g_free(self->room_id);
  g_free(self->relay_pubkey);
  g_clear_pointer(&self->group, gh_nip29_group_free);
  for (guint i = 0; i < SNAPSHOTS; i++) {
    g_free(self->snapshots[i]);
    g_free(self->held[i]);
  }
  gh_nip29_timeline_free(self->timeline);
  g_free(self->detail);
  g_free(self->name);
  g_free(self->create_meta);
  g_clear_pointer(&self->buzz_roles, g_hash_table_unref);
  g_clear_pointer(&self->buzz_dm_names, g_hash_table_unref);
  G_OBJECT_CLASS(gh_nip29_room_parent_class)->finalize(object);
}

static void
gh_nip29_room_class_init(GhNip29RoomClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->get_property = gh_nip29_room_get_property;
  object_class->finalize = gh_nip29_room_finalize;
  const GParamFlags ro = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS;
  const GParamFlags notified = ro | G_PARAM_EXPLICIT_NOTIFY;
  room_props[ROOM_PROP_RELAY_URL] = g_param_spec_string("relay-url", NULL, NULL, NULL, ro);
  room_props[ROOM_PROP_GROUP_ID] = g_param_spec_string("group-id", NULL, NULL, NULL, ro);
  room_props[ROOM_PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL, ro);
  room_props[ROOM_PROP_NAME] = g_param_spec_string("name", NULL, NULL, NULL, notified);
  room_props[ROOM_PROP_JOIN_STATE] = g_param_spec_enum("join-state", NULL, NULL,
    GH_TYPE_NIP29_JOIN_STATE, GH_NIP29_JOIN_NONE, notified);
  room_props[ROOM_PROP_READ_STATE] = g_param_spec_enum("read-state", NULL, NULL,
    GH_TYPE_NIP29_READ_STATE, GH_NIP29_READ_IDLE, notified);
  room_props[ROOM_PROP_RELAY_KEY_STATE] = g_param_spec_enum("relay-key-state", NULL, NULL,
    GH_TYPE_NIP29_RELAY_KEY_STATE, GH_NIP29_RELAY_KEY_UNKNOWN, notified);
  room_props[ROOM_PROP_MEMBERS_STATE] = g_param_spec_int("members-state", NULL, NULL,
    GH_NIP29_MEMBERS_UNAVAILABLE, GH_NIP29_MEMBERS_PARTIAL, GH_NIP29_MEMBERS_UNAVAILABLE,
    notified);
  room_props[ROOM_PROP_IS_CLOSED] = g_param_spec_boolean("is-closed", NULL, NULL, FALSE,
                                                         notified);
  room_props[ROOM_PROP_IS_PRIVATE] = g_param_spec_boolean("is-private", NULL, NULL, FALSE,
                                                          notified);
  room_props[ROOM_PROP_IS_RESTRICTED] = g_param_spec_boolean("is-restricted", NULL, NULL, FALSE,
                                                             notified);
  room_props[ROOM_PROP_DETAIL] = g_param_spec_string("detail", NULL, NULL, NULL, notified);
  room_props[ROOM_PROP_BUZZ_ACCESS] = g_param_spec_boolean(
    "buzz-access", NULL, NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  room_props[ROOM_PROP_BUZZ_READ_ONLY] = g_param_spec_boolean(
    "buzz-read-only", NULL, NULL, FALSE, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties(object_class, ROOM_N_PROPS, room_props);
  g_signal_new("buzz-vote-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
               0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  room_signals[ROOM_SIGNAL_HISTORY_PAGE] = g_signal_new("history-page", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
  room_signals[ROOM_SIGNAL_GROUP_CHANGED] = g_signal_new("group-changed",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  room_signals[ROOM_SIGNAL_BUZZ_PROJECTION] = g_signal_new("buzz-projection-changed",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
gh_nip29_room_init(GhNip29Room *self)
{
  (void)self;
}

/* ---- GhNip29Service: GListModel and GObject ------------------------------------------------ */

static GType
list_get_item_type(GListModel *model)
{
  (void)model;
  return GH_TYPE_NIP29_ROOM;
}

static guint
list_get_n_items(GListModel *model)
{
  return GH_NIP29_SERVICE(model)->visible->len;
}

static gpointer
list_get_item(GListModel *model, guint position)
{
  GhNip29Service *self = GH_NIP29_SERVICE(model);
  return position < self->visible->len ? g_object_ref(g_ptr_array_index(self->visible, position))
                                     : NULL;
}

static void
gh_nip29_service_list_model_init(GListModelInterface *iface)
{
  iface->get_item_type = list_get_item_type;
  iface->get_n_items = list_get_n_items;
  iface->get_item = list_get_item;
}

static void
gh_nip29_service_dispose(GObject *object)
{
  GhNip29Service *self = GH_NIP29_SERVICE(object);
  if (self->accounts_handler)
    g_clear_signal_handler(&self->accounts_handler, self->accounts);
  if (self->network_handler)
    g_clear_signal_handler(&self->network_handler, self->network);
  if (self->policy_handler)
    g_clear_signal_handler(&self->policy_handler, self->policy);
  if (self->relays)
    g_hash_table_remove_all(self->relays); /* cancels every REQ and key fetch */
  for (guint i = 0; self->rooms && i < self->rooms->len; i++) {
    GhNip29Room *room = g_ptr_array_index(self->rooms, i);
    history_close(room);
    thread_cancel(room);
    if (room->buzz_edit_lookup) {
      g_cancellable_cancel(room->buzz_edit_lookup);
      g_clear_object(&room->buzz_edit_lookup);
    }
    if (room->intent)
      g_cancellable_cancel(room->intent);
    else
      room_save_flush(room); /* the store is still open (see the header) */
    room->service = NULL;
  }
  if (self->outbox) {
    if (self->op_handler)
      g_clear_signal_handler(&self->op_handler, self->outbox);
    g_object_run_dispose(G_OBJECT(self->outbox));
    g_clear_object(&self->outbox);
  }
  if (self->rooms_store) {
    gh_store_nip29_close(self->rooms_store);
    g_clear_object(&self->rooms_store);
  }
  self->store = NULL;
  g_clear_object(&self->accounts);
  g_clear_object(&self->policy);
  g_clear_object(&self->network);
  g_clear_object(&self->http);
  g_clear_object(&self->conversations);
  g_clear_object(&self->reactions);
  G_OBJECT_CLASS(gh_nip29_service_parent_class)->dispose(object);
}

static void
gh_nip29_service_finalize(GObject *object)
{
  GhNip29Service *self = GH_NIP29_SERVICE(object);
  g_hash_table_unref(self->relays);
  g_hash_table_unref(self->by_key);
  g_hash_table_unref(self->by_room_id);
  g_hash_table_unref(self->role_policies);
  g_hash_table_unref(self->learned_policies);
  g_ptr_array_unref(self->visible);
  g_ptr_array_unref(self->rooms);
  g_clear_pointer(&self->clock, gh_clock_unref);
  g_free(self->account);
  G_OBJECT_CLASS(gh_nip29_service_parent_class)->finalize(object);
}

static void
gh_nip29_service_class_init(GhNip29ServiceClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  managed_membership_changed = g_signal_new("managed-membership-changed", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
    G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN);
  managed_room_prepared = g_signal_new("managed-room-prepared", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3,
    G_TYPE_STRING, G_TYPE_STRING, G_TYPE_BOOLEAN);
  managed_live_message = g_signal_new("managed-live-message", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 3, G_TYPE_STRING,
    G_TYPE_STRING, G_TYPE_UINT);
  managed_auth_refused = g_signal_new("managed-auth-refused", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_STRING);
  object_class->dispose = gh_nip29_service_dispose;
  object_class->finalize = gh_nip29_service_finalize;
}

static void
gh_nip29_service_init(GhNip29Service *self)
{
  self->visible = g_ptr_array_new();
  self->rooms = g_ptr_array_new_with_free_func(g_object_unref);
  self->by_key = g_hash_table_new(gh_nip29_group_key_hash, gh_nip29_group_key_equal);
  self->by_room_id = g_hash_table_new(g_str_hash, g_str_equal);
  self->relays = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, relay_free);
  self->role_policies = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                              (GDestroyNotify)gh_nip29_role_policy_free);
  self->learned_policies = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                                 (GDestroyNotify)gh_nip29_role_policy_free);
}
