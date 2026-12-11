#pragma once

#include <gtk/gtk.h>
#include "gh-buzz-workspace.h"

void gh_buzz_read_state_ui_bind(GtkListItem *, GhBuzzWorkspace *, GhNip29Room *, const gchar *title);
void gh_buzz_read_state_ui_unbind(GtkListItem *);
gboolean gh_buzz_read_state_ui_is_displayed(GtkWidget *row, GtkWidget *viewport);
gchar *gh_buzz_read_state_ui_summary(guint unread, guint64 mentions, gboolean thread_count);
