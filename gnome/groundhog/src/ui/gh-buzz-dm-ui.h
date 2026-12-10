#ifndef GH_BUZZ_DM_UI_H
#define GH_BUZZ_DM_UI_H

#include "gh-buzz-ui.h"

const gchar *gh_buzz_dm_disclosure(void);
GtkWidget *gh_buzz_dm_section(GhWindow *, GhBuzzWorkspace *);
void gh_buzz_dm_info(GhWindow *, GhBuzzWorkspace *, GhBuzzChannelItem *, const gchar *title);

/* W4 owns selection, dialog replacement and sign-out teardown. */
void gh_buzz_ui_open_room(GhWindow *, GhBuzzWorkspace *, GhNip29Room *);
void gh_buzz_ui_present_dialog(GhWindow *, AdwDialog *);

#endif
