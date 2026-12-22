#pragma once

#include "gh-agent-activity.h"

G_BEGIN_DECLS

#define GH_AGENT_ACTIVITY_DM_ERROR (gh_agent_activity_dm_error_quark())
typedef enum {
  GH_AGENT_ACTIVITY_DM_ERROR_RUMOR,
  GH_AGENT_ACTIVITY_DM_ERROR_SCOPE,
  GH_AGENT_ACTIVITY_DM_ERROR_TAGS,
  GH_AGENT_ACTIVITY_DM_ERROR_FIELDS,
  GH_AGENT_ACTIVITY_DM_ERROR_CARRIER,
} GhAgentActivityDmError;
GQuark gh_agent_activity_dm_error_quark(void);

/* Durable 1059 path only. Upstream must verify the wrap, seal and canonical
 * rumor ID first; @author is the seal signer, @account the addressed account.
 * The roster comes from the authenticated rumor, not caller/display metadata.
 * Errors are redacted. Also used to reparse canonical ledger rows. The
 * caller may attach trusted expires_at metadata from unwrap or ledger replay
 * before handing off the returned value; live_until is never accepted. */
GhAgentActivityEvent *gh_agent_activity_dm_parse(const gchar *rumor_json,
    const gchar *author, const gchar *account, GError **error);

/* Authenticated 21059 delivery only. Returns reasoning, never canonical JSON. */
GhAgentActivityEvent *gh_agent_activity_dm_parse_live(const gchar *rumor_json,
    const gchar *author, const gchar *account, GError **error);

typedef struct {
  /* Optional set of event IDs first admitted post-EOSE in the current
   * process/subscription. NULL denotes historical replay. */
  GHashTable *post_eose_ids;
  /* Optional authoritative turn item; only used if scope and turn match. */
  GhAgentActivityItem *turn;
} GhAgentActivityDmContext;

/* Reduce one scoped chain (extra out-of-scope events are ignored). The
 * returned snapshot is owned. Callers can replace it on the same item when
 * a provisional anchor becomes authoritative. Input events are borrowed. */
GhAgentActivityPresentation *gh_agent_activity_dm_reduce(const GhAgentActivityItem *item,
    const GPtrArray *events, const GhAgentActivityDmContext *context);

G_END_DECLS
