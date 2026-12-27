#pragma once

#include <gio/gio.h>
#include "gh-agent-activity.h"

G_BEGIN_DECLS

typedef struct _GhConversation GhConversation;
typedef struct _GhAgentActivityModel GhAgentActivityModel;
typedef void (*GhAgentActivityWriteDone)(gboolean changed, gboolean inserted,
                                         const GError *error, gpointer data);

/* GTK-free storage seam. Loads return owned, currently visible parsed events. */
typedef struct {
  GPtrArray *(*window)(gpointer, const gchar *, gint64, gint64, gint64, GError **);
  GPtrArray *(*chain)(gpointer, const gchar *, const gchar *, const gchar *, gint64, GError **);
  GPtrArray *(*turn)(gpointer, const gchar *, const gchar *, const gchar *,
                    const gchar *, gint64, GError **);
  gboolean (*admit)(gpointer, const GhAgentActivityEvent *, const gchar *,
                    gboolean *changed, gboolean *inserted, GError **);
  /* TRUE takes the completion; caller keeps the event alive until it runs. */
  gboolean (*submit)(gpointer, const GhAgentActivityEvent *, const gchar *,
                     GhAgentActivityWriteDone, gpointer);
} GhAgentActivityStorage;

GhAgentActivityModel *gh_agent_activity_model_new(void);
/* Borrowed from the attached MLS conversation delegate. */
void gh_agent_activity_model_bind_mls(GhAgentActivityModel *self,
                                     const GhAgentActivityStorage *storage, gpointer data);
void gh_agent_activity_model_free(GhAgentActivityModel *self);
void gh_agent_activity_model_bind(GhAgentActivityModel *self,
                                  const GhAgentActivityStorage *storage, gpointer data);
guint64 gh_agent_activity_model_generation(GhAgentActivityModel *self);
void gh_agent_activity_model_set_visibility_updating(GhAgentActivityModel *self, gboolean updating);
void gh_agent_activity_model_invalidate(GhAgentActivityModel *self, const gchar *room);
void gh_agent_activity_model_end_eose(GhAgentActivityModel *self, const gchar *relay);
gboolean gh_agent_activity_model_admit(GhAgentActivityModel *self,
    const GhAgentActivityEvent *event, const gchar *wrap_id, const gchar *post_eose_relay,
    GError **error);

/* Persistence and publication are separate so a relay delivery can fence a
 * worker result against its session and EOSE before changing the model. */
void gh_agent_activity_model_write(GhAgentActivityModel *self, const GhAgentActivityEvent *event,
    const gchar *wrap_id, GhAgentActivityWriteDone done, gpointer data);
void gh_agent_activity_model_committed(GhAgentActivityModel *self, const GhAgentActivityEvent *event,
    const gchar *post_eose_relay, gboolean changed, gboolean inserted);

/* The caller owns the returned model. Only watched windows are projected;
 * dropping the last reference disconnects the watch. */
void gh_agent_activity_model_detach_room(GhAgentActivityModel *self, GhConversation *room);
GListModel *gh_agent_activity_model_watch(GhAgentActivityModel *self, GhConversation *room);

G_END_DECLS
