#ifndef GH_BUZZ_FORUM_UI_H
#define GH_BUZZ_FORUM_UI_H

#include "gh-buzz-ui.h"

GtkWidget *gh_buzz_forum_ui_new(GhWindow *, GhBuzzWorkspace *, GhNip29Room *, GhConversation *);
GtkWidget *gh_buzz_forum_ui_message_controls(GhNip29Room *, GhMessage *, gboolean actions);
gboolean gh_buzz_forum_ui_anchor_displayed(GtkWidget *, const gchar *id);
GtkAdjustment *gh_buzz_forum_ui_get_adjustment(GtkWidget *);

#endif
