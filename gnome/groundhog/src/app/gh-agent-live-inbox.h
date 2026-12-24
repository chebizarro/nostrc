#pragma once

#include <gio/gio.h>
#include "gh-relay-scope.h"
#include "gh-agent-activity-mode.h"

G_BEGIN_DECLS

#define GH_TYPE_AGENT_LIVE_INBOX (gh_agent_live_inbox_get_type())
G_DECLARE_FINAL_TYPE(GhAgentLiveInbox, gh_agent_live_inbox, GH, AGENT_LIVE_INBOX, GObject)

typedef struct _GhAccountController GhAccountController;
typedef struct _GhAccountRelays GhAccountRelays;

/* GTK-free seam. The clock returns wall time in microseconds. NULL selects
 * the installed network-session transport and the system wall clock. */
typedef struct {
  const GhRelayTransport *transport;
  const GhRelayAuthTransport *auth;
  gint64 (*now)(gpointer data);
  gpointer data;
} GhAgentLiveInboxOptions;

GhAgentLiveInbox *gh_agent_live_inbox_new(GhAccountController *accounts,
    GhAccountRelays *relays, const GhAgentLiveInboxOptions *options);
/* Supply the open store's account generation, or zero on withdrawal. A
 * same-account close/reopen is still a new receive epoch. Owner context only. */
void gh_agent_live_inbox_bind(GhAgentLiveInbox *self, guint64 generation, gboolean enabled);
void gh_agent_live_inbox_network_changed(GhAgentLiveInbox *self);
gboolean gh_agent_live_inbox_is_healthy(GhAgentLiveInbox *self, guint64 generation);
GhAgentActivityMode gh_agent_live_inbox_get_mode(GhAgentLiveInbox *self,
                                                guint64 generation, gboolean enabled);

/* Transfer full; GhAgentActivityItem entries. Only the current room's view
 * holds the feed. All entries are invalidated on stop or account switch. */
GListModel *gh_agent_live_inbox_get_room_feed(GhAgentLiveInbox *self, const gchar *room_key);

G_END_DECLS
