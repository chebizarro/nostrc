#pragma once

#include "gh-buzz-workspace.h"
#include "gh-conversation-view.h"

#include "gh-window.h"

AdwDialog *gh_buzz_search_ui_new(GhWindow *window, GhBuzzWorkspace *workspace,
                                 GhNip29Room *room, GhConversationView *view);
void gh_buzz_search_ui_cancel(AdwDialog *dialog);
