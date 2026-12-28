#pragma once

#include "gh-buzz-workspace.h"
#include "gh-nip11.h"
#include "gh-store-buzz.h"

typedef struct _GhBuzzReadState GhBuzzReadState;

GhBuzzReadState *gh_buzz_read_state_new(GhBuzzWorkspace *, GhStore *, GhAccountController *,
                                      GhNip29Service *, GhNetHttp *);
void gh_buzz_read_state_free(GhBuzzReadState *);
void gh_buzz_read_state_stop(GhBuzzReadState *);
gboolean gh_buzz_read_state_configure(GhBuzzReadState *, const GhNip11BuzzV1 *, gboolean key_changed);
gboolean gh_buzz_read_state_supported(GhBuzzReadState *);
void gh_buzz_read_state_start(GhBuzzReadState *, guint64 generation);
gboolean gh_buzz_read_state_pending(GhBuzzReadState *);
void gh_buzz_read_state_refresh(GhBuzzReadState *, const gchar *channel);
void gh_buzz_read_state_forget(GhBuzzReadState *, const gchar *channel);
void gh_buzz_read_state_live(GhBuzzReadState *, const gchar *channel, guint kind);
GPtrArray *gh_buzz_read_state_rows(GhBuzzReadState *, const gchar *channel);
void gh_buzz_read_state_rows_async(GhBuzzReadState *, const gchar *channel, GCancellable *,
                                 GAsyncReadyCallback, gpointer);
void gh_buzz_read_state_mark(GhBuzzReadState *, const gchar *channel, const gchar *root,
                            const gchar *observed_anchor);
