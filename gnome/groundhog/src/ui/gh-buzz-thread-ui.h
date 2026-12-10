#pragma once

#include <adwaita.h>
#include "gh-nip29-service.h"

/* Dialog owned and closed by the Workspace selection. */
AdwDialog *gh_buzz_thread_ui_new(GhNip29Room *room, GhConversation *conversation,
                                 const gchar *root);
/* No-op for another Workspace dialog; invalidates a thread before closing. */
void gh_buzz_thread_ui_focus_message(AdwDialog *dialog, const gchar *id);
void gh_buzz_thread_ui_cancel(AdwDialog *dialog);
