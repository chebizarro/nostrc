#pragma once

#include <glib-object.h>

G_BEGIN_DECLS

typedef enum {
  GH_AGENT_ACTIVITY_NIP17 = 1,
  GH_AGENT_ACTIVITY_MLS = 3,
} GhAgentActivityBackend;

typedef enum {
  GH_AGENT_ACTIVITY_TURN,
  GH_AGENT_ACTIVITY_TOOL,
  GH_AGENT_ACTIVITY_PLAN,
  GH_AGENT_ACTIVITY_GENERIC,
  GH_AGENT_ACTIVITY_REASONING,
} GhAgentActivityType;

typedef enum {
  GH_AGENT_ACTIVITY_RUNNING,
  GH_AGENT_ACTIVITY_WAITING,
  GH_AGENT_ACTIVITY_DONE,
  GH_AGENT_ACTIVITY_FAILED,
  GH_AGENT_ACTIVITY_DECLINED,
  GH_AGENT_ACTIVITY_CANCELLED,
} GhAgentActivityState;

typedef enum {
  GH_AGENT_ACTIVITY_CUT_TEXT,
  GH_AGENT_ACTIVITY_CUT_PLAN,
  GH_AGENT_ACTIVITY_CUT_ENTRIES,
  GH_AGENT_ACTIVITY_CUT_COMMAND,
  GH_AGENT_ACTIVITY_CUT_PATH,
  GH_AGENT_ACTIVITY_CUT_QUERY,
  GH_AGENT_ACTIVITY_N_CUTS,
} GhAgentActivityCut;

typedef struct {
  gboolean present;
  gint64 value;
} GhAgentActivityOptionalInt;

typedef enum {
  GH_AGENT_ACTIVITY_STEP_PENDING,
  GH_AGENT_ACTIVITY_STEP_RUNNING,
  GH_AGENT_ACTIVITY_STEP_DONE,
} GhAgentActivityStepState;

typedef struct {
  gchar *text;
  GhAgentActivityStepState state;
} GhAgentActivityStep;

typedef struct {
  gchar *started_by;
  gchar *tool_kind;
  gchar *tool_name;
  gchar *command;
  gchar *path;
  gchar *query;
  GhAgentActivityOptionalInt duration_ms;
  GPtrArray *entries; /* GhAgentActivityStep, in wire order */
  gchar *note;
} GhAgentActivityFields;

/* Owned value, immutable once returned by a profile parser. The canonical
 * JSON is for the protected ledger, never a display or diagnostic field. */
typedef struct _GhAgentActivityEvent {
  GhAgentActivityBackend backend;
  gchar *event_id, *root_id, *raw_json, *author, *room_key;
  gint kind;
  GhAgentActivityType type;
  gchar *wire_type;
  GhAgentActivityState state;
  gchar *title, *harness, *item_id, *session_id, *turn_id, *request_id, *content;
  gint64 version, wire_seq, created_at;
  GhAgentActivityOptionalInt expires_at, mls_epoch, live_until;
  GhAgentActivityFields fields;
  GhAgentActivityOptionalInt cuts[GH_AGENT_ACTIVITY_N_CUTS];
  gboolean peer_shortened; /* Marmot also defines cuts for fields not shown here */
} GhAgentActivityEvent;

/* Owned, sanitized plain-text snapshot. The placement scope for DM is the
 * (request_id, turn_id) pair within the item's immutable room/author scope. */
typedef struct {
  GhAgentActivityType type;
  GhAgentActivityState state;
  gchar *title, *fallback, *request_id, *turn_id, *anchor_id, *session_scope;
  gint64 created_at, wire_seq;
  gint64 live_deadline; /* wall-clock microseconds; only for transient reasoning */
  gboolean provisional, outcome_unknown, peer_shortened;
  GhAgentActivityFields fields;
} GhAgentActivityPresentation;

void gh_agent_activity_step_free(GhAgentActivityStep *step);
void gh_agent_activity_event_free(GhAgentActivityEvent *event);
void gh_agent_activity_presentation_free(GhAgentActivityPresentation *presentation);
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhAgentActivityEvent, gh_agent_activity_event_free)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(GhAgentActivityPresentation, gh_agent_activity_presentation_free)

/* Shared profile/presentation helpers. */
gboolean gh_agent_activity_decimal(const gchar *text, gint64 *out);
gboolean gh_agent_activity_state_is_terminal(GhAgentActivityState state);
gchar *gh_agent_activity_compact_text(const gchar *raw, guint max_chars);
GhAgentActivityPresentation *gh_agent_activity_presentation_new(
    const GhAgentActivityEvent *anchor, const GhAgentActivityEvent *winner);

#define GH_TYPE_AGENT_ACTIVITY_ITEM (gh_agent_activity_item_get_type())
G_DECLARE_FINAL_TYPE(GhAgentActivityItem, gh_agent_activity_item, GH, AGENT_ACTIVITY_ITEM, GObject)

GhAgentActivityItem *gh_agent_activity_item_new(GhAgentActivityBackend backend,
    const gchar *room_key, const gchar *author, const gchar *root_id);
GhAgentActivityBackend gh_agent_activity_item_get_backend(const GhAgentActivityItem *self);
const gchar *gh_agent_activity_item_get_room_key(const GhAgentActivityItem *self);
const gchar *gh_agent_activity_item_get_author(const GhAgentActivityItem *self);
const gchar *gh_agent_activity_item_get_root_id(const GhAgentActivityItem *self);
const GhAgentActivityPresentation *gh_agent_activity_item_get_presentation(const GhAgentActivityItem *self);
/* Owned same-second placement partition key, or NULL for unscoped items. */
gchar *gh_agent_activity_item_dup_sequence_scope(const GhAgentActivityItem *self);
/* Consumes @next (nullable). Emits notify::presentation only on semantic change. */
void gh_agent_activity_item_replace_presentation(GhAgentActivityItem *self,
                                                  GhAgentActivityPresentation *next);

G_END_DECLS
