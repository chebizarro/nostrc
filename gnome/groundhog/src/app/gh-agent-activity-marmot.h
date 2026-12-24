#pragma once

#include "gh-agent-activity.h"
#include "gh-message.h"

G_BEGIN_DECLS

typedef enum {
  GH_MARMOT_ACTIVITY_OTHER,
  GH_MARMOT_ACTIVITY_LEGACY,
  GH_MARMOT_ACTIVITY_LEDGER,
  GH_MARMOT_ACTIVITY_IGNORE,
} GhMarmotActivityRoute;

/* Input has already passed MLS author authentication (or is ledger replay).
 * With @out NULL, only classify the carrier; do not decode the fields. */
GhMarmotActivityRoute gh_agent_activity_marmot_decode(GhMessage *message,
    guint64 epoch, GhAgentActivityEvent **out);
GhAgentActivityPresentation *gh_agent_activity_marmot_reduce(
    const GhAgentActivityItem *item, GPtrArray *events, gint64 now);

G_END_DECLS
