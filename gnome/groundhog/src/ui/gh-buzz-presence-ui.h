#ifndef GH_BUZZ_PRESENCE_UI_H
#define GH_BUZZ_PRESENCE_UI_H
#include <adwaita.h>
#include "gh-buzz-workspace.h"

AdwNavigationPage *gh_buzz_presence_ui_page(GhBuzzWorkspace *, gboolean members);
GhBuzzWorkspace *gh_buzz_presence_ui_page_workspace(AdwNavigationPage *);
#endif
