#ifndef GH_BUZZ_SERVICE_H
#define GH_BUZZ_SERVICE_H

#include "gh-buzz-workspace.h"

G_BEGIN_DECLS

#define GH_TYPE_BUZZ_SERVICE (gh_buzz_service_get_type())
G_DECLARE_FINAL_TYPE(GhBuzzService, gh_buzz_service, GH, BUZZ_SERVICE, GObject)

/* The account owner disposes this service before disposing groups/store.
 * The service itself implements a read-only GListModel of Workspaces. */
GhBuzzService *gh_buzz_service_new(GhStore *, GhAccountController *, GhNip29Service *,
                                 GhNetHttp *, GError **);
/* Add is the confirmed user action. It accepts an origin or HTTPS invite
 * link but never contacts the link's path or stores the token. Full refs. */
GhBuzzWorkspace *gh_buzz_service_add_workspace(GhBuzzService *, const gchar *url, GError **);
GhBuzzWorkspace *gh_buzz_service_lookup_workspace(GhBuzzService *, const gchar *url);
gboolean gh_buzz_service_remove_workspace(GhBuzzService *, GhBuzzWorkspace *, GError **);

G_END_DECLS
#endif
