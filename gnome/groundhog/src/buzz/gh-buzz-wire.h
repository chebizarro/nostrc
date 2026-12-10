#ifndef GH_BUZZ_WIRE_H
#define GH_BUZZ_WIRE_H

#include <glib.h>
#include <nostr-event.h>
#include <nostr-tag.h>

G_BEGIN_DECLS

/* Buzz-specific kinds; standard kinds come from nostr-kinds.h. */
enum {
  GH_BUZZ_KIND_RELAY_ADD = 9030, GH_BUZZ_KIND_RELAY_REMOVE = 9031,
  GH_BUZZ_KIND_RELAY_ROLE = 9032, GH_BUZZ_KIND_RELAY_ICON = 9033,
  GH_BUZZ_KIND_ROSTER = 13534,
  GH_BUZZ_KIND_PRESENCE = 20001, GH_BUZZ_KIND_TYPING = 20002,
  GH_BUZZ_KIND_WORKFLOW_DEFINITION = 30620, GH_BUZZ_KIND_DM_VISIBILITY = 30622,
  GH_BUZZ_KIND_RICH = 40002, GH_BUZZ_KIND_EDIT = 40003, GH_BUZZ_KIND_DIFF = 40008,
  GH_BUZZ_KIND_SYSTEM = 40099,
  GH_BUZZ_KIND_PRESENCE_SNAPSHOT = 40902,
  GH_BUZZ_KIND_DM_OPEN = 41010, GH_BUZZ_KIND_DM_ADD = 41011, GH_BUZZ_KIND_DM_HIDE = 41012,
  GH_BUZZ_KIND_MEMBER_ADDED = 44100, GH_BUZZ_KIND_MEMBER_REMOVED = 44101,
  GH_BUZZ_KIND_FORUM_POST = 45001, GH_BUZZ_KIND_FORUM_VOTE = 45002,
  GH_BUZZ_KIND_FORUM_COMMENT = 45003,
  GH_BUZZ_KIND_WORKFLOW_TRIGGERED = 46001, GH_BUZZ_KIND_WORKFLOW_STEP_STARTED = 46002,
  GH_BUZZ_KIND_WORKFLOW_STEP_COMPLETED = 46003, GH_BUZZ_KIND_WORKFLOW_STEP_FAILED = 46004,
  GH_BUZZ_KIND_WORKFLOW_COMPLETED = 46005, GH_BUZZ_KIND_WORKFLOW_FAILED = 46006,
  GH_BUZZ_KIND_WORKFLOW_CANCELLED = 46007,
  GH_BUZZ_KIND_APPROVAL_REQUESTED = 46010, GH_BUZZ_KIND_APPROVAL_GRANTED = 46011,
  GH_BUZZ_KIND_APPROVAL_DENIED = 46012, GH_BUZZ_KIND_WORKFLOW_TRIGGER = 46020,
  GH_BUZZ_KIND_APPROVAL_GRANT = 46030, GH_BUZZ_KIND_APPROVAL_DENY = 46031,
};

typedef enum {
  GH_BUZZ_AUTH_OTHER, GH_BUZZ_AUTH_NOT_MEMBER, GH_BUZZ_AUTH_VERIFICATION_FAILED,
  GH_BUZZ_AUTH_FEDERATED_DENIAL,
} GhBuzzAuthRefusal;
/* Compare bare origins, not permission to rewrite or retry a signed AUTH. */
gboolean gh_buzz_wire_auth_origin_matches(const gchar *connected, const gchar *tag);
GhBuzzAuthRefusal gh_buzz_wire_auth_refusal(const gchar *reason);

/* Shape only: callers verify signatures, pinned authors, account/room
 * binding, freshness and ordering before using decoded evidence. */
typedef struct {
  const gchar *id, *name, *type, *join_role, *creator; /* borrowed from event */
  gint64 created_at;
  gboolean is_public, is_private, restricted, closed, hidden;
  gboolean unlisted, admin_adds, auto_join, archived;
} GhBuzzChannel;
gboolean gh_buzz_wire_channel(const NostrEvent *event, GhBuzzChannel *out);
GHashTable *gh_buzz_wire_roster(const NostrEvent *event); /* owned hex -> role */
GHashTable *gh_buzz_wire_hidden_dms(const NostrEvent *event, const gchar *viewer); /* owned UUID set */

typedef enum {
  GH_BUZZ_DM_HISTORY_DEFAULT, GH_BUZZ_DM_HISTORY_INCLUDE,
  GH_BUZZ_DM_HISTORY_ASK, GH_BUZZ_DM_HISTORY_AGENTS,
} GhBuzzDmHistory;
/* Owned unsigned templates. Caller supplies author/time and excludes self. */
NostrEvent *gh_buzz_wire_dm_open(const gchar *const *peers, GhBuzzDmHistory history);
NostrEvent *gh_buzz_wire_dm_add(const gchar *channel, const gchar *peer, GhBuzzDmHistory history);
NostrEvent *gh_buzz_wire_dm_hide(const gchar *channel);
/* Feed only a correlated OK true; duplicate is not a decoded result. */
gchar *gh_buzz_wire_dm_response(const gchar *message, gboolean *created);
/* A correlated 9030–9033 OK can confirm receipt, not a roster change. */
gboolean gh_buzz_wire_admin_ok(int kind, gboolean accepted, const gchar *message);
/* Takes the command-specific tags and adds the channel's h tag. */
NostrEvent *gh_buzz_wire_channel_command(gint kind, const gchar *channel, NostrTags *tags);

typedef struct {
  gchar root[65], parent[65]; /* empty if absent; lowercase */
  gboolean broadcast;
} GhBuzzThread;
gboolean gh_buzz_wire_thread(const NostrEvent *event, GhBuzzThread *out);
NostrTags *gh_buzz_wire_thread_tags(const gchar *root, const gchar *parent, gboolean broadcast);

typedef struct {
  const gchar *channel, *body; /* borrowed; body can be empty */
  gchar target[65];
} GhBuzzEdit;
gboolean gh_buzz_wire_edit(const NostrEvent *event, GhBuzzEdit *out);
NostrEvent *gh_buzz_wire_build_edit(const gchar *channel, const gchar *target,
                                  const gchar *body, const NostrTags *media);
/* The original representation can be replaced by plain text without loss. */
gboolean gh_buzz_wire_editable(const NostrEvent *event);
/* Caller must verify the relay signature and bind the event to its room. */
gboolean gh_buzz_wire_moderated_target(const NostrEvent *, gchar target[65]);
gchar *gh_buzz_wire_rich_text(const NostrEvent *event); /* owned plain text; NULL = unsupported */
gchar *gh_buzz_wire_presence(const NostrEvent *event); /* owned raw status, never markup */
NostrEvent *gh_buzz_wire_typing(const gchar *channel, const gchar *root, const gchar *parent);
gboolean gh_buzz_wire_vote(const NostrEvent *event, gchar target[65], gint *direction);
NostrEvent *gh_buzz_wire_workflow_trigger(const gchar *workflow);
NostrEvent *gh_buzz_wire_workflow_approval(const gchar *token_hash, gboolean approve, const gchar *note);

/* Initialize to zero. Clear owned strings before reusing a result. */
typedef struct {
  gchar *terms, *privacy, *version;
  gboolean age_required;
} GhBuzzPolicy;
void gh_buzz_policy_clear(GhBuzzPolicy *policy);
gboolean gh_buzz_wire_join_policy(const gchar *json, GhBuzzPolicy *out);
gchar *gh_buzz_wire_accept_policy(const gchar *code, const gchar *version, gboolean age_confirmed);
gchar *gh_buzz_wire_policy_receipt(const gchar *json);
gchar *gh_buzz_wire_claim(const gchar *code, const gchar *receipt);
gboolean gh_buzz_wire_claim_result(const gchar *json, gboolean *already_member);

/* Structured response validation, not authority (in particular, no URL in
 * one of these responses is authorized for a fetch by parsing it). */
typedef enum {
  GH_BUZZ_JSON_API_ERROR, GH_BUZZ_JSON_INVITE_MINT, GH_BUZZ_JSON_INVITE_LIST,
  GH_BUZZ_JSON_INVITE_REVOKE, GH_BUZZ_JSON_MEMBER_RESULTS, GH_BUZZ_JSON_READ_CAPABILITY,
  GH_BUZZ_JSON_SIDEBAR, GH_BUZZ_JSON_READ_OUTCOMES, GH_BUZZ_JSON_MEDIA,
  GH_BUZZ_JSON_EFFECTIVE_EDIT,
} GhBuzzJsonShape;
gboolean gh_buzz_wire_json_shape(GhBuzzJsonShape shape, const gchar *wire);

typedef struct {
  const gchar *channel, *root, *message; /* root NULL for channel position */
} GhBuzzReadIntent;
gchar *gh_buzz_wire_mark_through(const GhBuzzReadIntent *intents, gsize count);

G_END_DECLS
#endif
