#ifndef GH_BUZZ_PRESENCE_H
#define GH_BUZZ_PRESENCE_H

#include "gh-buzz-workspace.h"

typedef struct _GhBuzzPresence GhBuzzPresence;
GhBuzzPresence *gh_buzz_presence_new(GhBuzzWorkspace *, GhAccountController *, GhNetHttp *,
                                    GhClock *, const gchar *account, const gchar *relay);
void gh_buzz_presence_free(GhBuzzPresence *);
void gh_buzz_presence_stop(GhBuzzPresence *);
void gh_buzz_presence_leave(GhBuzzPresence *, gboolean share_presence);
void gh_buzz_presence_start(GhBuzzPresence *, guint64 generation, const gchar *relay_key);
void gh_buzz_presence_roster_changed(GhBuzzPresence *);
void gh_buzz_presence_channel(GhBuzzPresence *, const gchar *channel, gboolean writable);
void gh_buzz_presence_sharing(GhBuzzPresence *, gboolean presence, gboolean typing,
                              gboolean foreground);
void gh_buzz_presence_activity(GhBuzzPresence *, const gchar *root, const gchar *parent,
                              GCancellable *scope);
GhBuzzMemberPresence gh_buzz_presence_get(GhBuzzPresence *, const gchar *pubkey);
gboolean gh_buzz_presence_available(GhBuzzPresence *);
guint gh_buzz_presence_typing_count(GhBuzzPresence *, const gchar *root);

#endif
