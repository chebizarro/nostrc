#ifndef GH_BUZZ_ADMIN_UI_H
#define GH_BUZZ_ADMIN_UI_H
#include "gh-buzz-ui.h"

void gh_buzz_admin_ui_create(GhWindow *, GhBuzzWorkspace *);
gboolean gh_buzz_admin_ui_has_settings(GhBuzzWorkspace *, GhNip29Room *);
void gh_buzz_admin_ui_settings(GhWindow *, GhBuzzWorkspace *, GhNip29Room *);
GtkWidget *gh_buzz_admin_ui_workspace_controls(GhBuzzWorkspace *, gboolean members);
GhBuzzWorkspace *gh_buzz_admin_ui_invite_workspace(AdwNavigationPage *);
void gh_buzz_admin_ui_workspace_member(GtkWidget *controls, const gchar *pubkey);
#endif
