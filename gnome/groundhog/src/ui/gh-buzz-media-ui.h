#ifndef GH_BUZZ_MEDIA_UI_H
#define GH_BUZZ_MEDIA_UI_H

#include <adwaita.h>
#include "gh-buzz-workspace.h"

/* editor is a GhComposer or a thread GtkEntry. The scope is cancelled when
 * its room/thread is no longer shown. The draft is captured before picking. */
void gh_buzz_media_ui_attach(GtkWidget *editor, GFile *dropped, GhBuzzWorkspace *, GhNip29Room *,
                             const gchar *root, const gchar *parent, gboolean broadcast,
                             GCancellable *scope);
void gh_buzz_media_ui_save(GtkWidget *anchor, GhBuzzWorkspace *, GhNip29Room *,
                           const gchar *id, guint index, GCancellable *scope);

#endif
