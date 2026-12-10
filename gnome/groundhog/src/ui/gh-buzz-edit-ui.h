#ifndef GH_BUZZ_EDIT_UI_H
#define GH_BUZZ_EDIT_UI_H

#include <adwaita.h>
#include "gh-buzz-workspace.h"

AdwDialog *gh_buzz_edit_ui_new(GhBuzzWorkspace *, GhNip29Room *, GhMessage *);
void gh_buzz_edit_ui_cancel(AdwDialog *);

#endif
