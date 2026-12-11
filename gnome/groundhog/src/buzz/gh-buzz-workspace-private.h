#ifndef GH_BUZZ_WORKSPACE_PRIVATE_H
#define GH_BUZZ_WORKSPACE_PRIVATE_H

#include "gh-buzz-workspace.h"
#include "gh-store-buzz.h"
#include "gh-auth-policy.h"

/* Used by managed NIP-29 only after checking its confirmed URL/epoch gate. */
GhAuthPurpose gh_buzz_workspace_auth_purpose(void);
gboolean gh_buzz_workspace_configure_scope(GhBuzzWorkspace *, GhRelayScope *);

/* The service detaches every Workspace before destroying store/signing state. */
GhBuzzWorkspace *gh_buzz_workspace_new(const GhStoreBuzzWorkspace *, GhStore *,
                                       GhAccountController *, GhNip29Service *, GhNetHttp *);
void gh_buzz_workspace_detach(GhBuzzWorkspace *);
void gh_buzz_workspace_suspend(GhBuzzWorkspace *);
void gh_buzz_workspace_membership_changed(GhBuzzWorkspace *, const gchar *id, gboolean left);
void gh_buzz_workspace_read_live(GhBuzzWorkspace *, const gchar *id, guint kind);
void gh_buzz_workspace_auth_refused(GhBuzzWorkspace *, const gchar *detail);

#endif
