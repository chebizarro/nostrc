#ifndef GH_BUZZ_UI_H
#define GH_BUZZ_UI_H

#include "gh-buzz-service.h"
#include "gh-window.h"

/* Called with NULL before the active store is detached. */
void gh_buzz_ui_set_service(GhWindow *window, GhBuzzService *service,
                            GhConversationStore *conversations, const gchar *account);
void gh_buzz_ui_present_dialog(GhWindow *window, AdwDialog *dialog);
gboolean gh_buzz_ui_is_workspace_room(GhWindow *window, GhConversation *conversation);
gboolean gh_buzz_ui_show_channel_info(GhWindow *window, GhConversation *conversation);

#endif
