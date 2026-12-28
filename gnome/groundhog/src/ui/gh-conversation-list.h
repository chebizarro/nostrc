#ifndef GH_CONVERSATION_LIST_H
#define GH_CONVERSATION_LIST_H

#include "gh-conversation-store.h"
#include "gh-picture-cache.h"
#include "gh-requests-view.h"
#include "gh-window.h"

G_BEGIN_DECLS

/* Binds store (the active account's NIP-17 conversations) to window
 * (charter §7.5, §7.9):
 *  - the sidebar lists the conversations that are not message requests in
 *    the store's order (newest activity first) and counts the requests in its
 *    Message Requests entry, both filtered by the search text, which matches
 *    titles, subjects, cached profile names and participants' full npubs;
 *    an attached encrypted store also matches persisted message bodies;
 *  - rows are GhConversationRow; they show message previews only while the
 *    sidebar's show-previews is set, which follows the settings key
 *    show-message-previews when settings has it and stays off otherwise;
 *  - the content page shows the selected conversation in a
 *    GhConversationView (charter G12), which it installs and which takes
 *    settings for link previews; its messages are marked read locally once
 *    they are on screen, as are messages arriving while they are on screen
 *    in the active window. The view is gh_content_page_get_view() of the
 *    window's content page; its retry, unlock and delivery hooks are wired
 *    by their owners (gh-conversation-view.h), its older history through
 *    gh_conversation_list_set_history_source();
 *  - a selected message request shows in the content page's "requests"
 *    page instead, a GhRequestsView (G18); accepting it there opens it as a
 *    conversation.
 * Nothing here publishes anything. settings may be NULL. Everything is
 * released with window. */
void gh_conversation_list_attach(GhWindow *window, GhConversationStore *store,
                                 GSettings *settings);

/* Lists the next page of older stored messages of conversation into the
 * model (e.g. gh_account_store_load_older()); FALSE with error when they
 * can't be listed, e.g. while no message store is open. */
typedef gboolean (*GhConversationListLoadOlder)(GhConversation *conversation, GError **error,
                                                gpointer user_data);
/* Where the shown conversation's older history comes from (charter §7.6;
 * W13b review B1), for a window gh_conversation_list_attach() bound. When
 * the view asks (scrolling near the top), the page is
 * listed from an idle, the view finishes loading (or says it couldn't), and
 * the room is marked read again if it is on screen: what the page listed is
 * read, unread messages still unloaded stay unread. NULL removes it (the
 * view then lists no older history). user_data is released
 * with destroy when replaced or with window. */
/* Where the profile-picture cache keeps per-contact consent (the account's
 * encrypted store, through the app; NULL when no account is open). */
void gh_conversation_list_set_picture_consent(GhWindow *window, gconstpointer backend,
                                              gpointer data);
/* The account policy of the window's cache (followed, hidden; copied), and
 * the notice that its answers changed (the follow list, the hide policy):
 * every surface of the window asks again. */
void gh_conversation_list_set_picture_policy(GhWindow *window, const GhPicturePolicy *policy,
                                             gpointer data);
void gh_conversation_list_picture_policy_changed(GhWindow *window);
/* The loaded, consented profile picture of pubkey, or NULL (borrowed). */
GdkTexture *gh_conversation_list_get_picture(GhWindow *window, const gchar *pubkey);
/* Borrowed cache, for UI that needs to refresh when a picture finishes loading. */
GhPictureCache *gh_conversation_list_get_picture_cache(GhWindow *window);
void gh_conversation_list_set_history_source(GhWindow *window,
                                             GhConversationListLoadOlder load_older,
                                             gpointer user_data, GDestroyNotify destroy);
typedef gboolean (*GhConversationListTryWorkerOlder)(GhConversation *, GCancellable *,
                                                      GAsyncReadyCallback, gpointer callback_data,
                                                      gpointer user_data);
void gh_conversation_list_set_worker_history_source(GhWindow *, GhConversationListTryWorkerOlder,
                                                     gpointer data, GDestroyNotify destroy);
typedef gboolean (*GhConversationListTryWorkerNavigation)(GhConversation *, gboolean latest,
                                                           GCancellable *, GAsyncReadyCallback,
                                                           gpointer callback_data, gpointer user_data);
void gh_conversation_list_set_worker_window_source(GhWindow *,
                                                    GhConversationListTryWorkerNavigation,
                                                    gpointer data, GDestroyNotify destroy);
/* Newer adjacent page and direct reset to the newest 30, from one provider. */
void gh_conversation_list_set_window_source(GhWindow *window,
                                            GhConversationListLoadOlder load_newer,
                                            GhConversationListLoadOlder reset_latest,
                                            gpointer user_data, GDestroyNotify destroy);

/* Optional encrypted-store search. Returns a set of "<backend>:<backend_key>"
 * room keys matching stored message bodies, including unloaded pages. The
 * caller owns the set. Metadata search still works while no store is open. */
typedef gboolean (*GhConversationListSearchMessages)(const gchar *query,
                                                      GHashTable **out_rooms,
                                                      GError **error,
                                                      gpointer user_data);
void gh_conversation_list_set_message_search_source(GhWindow *window,
                                                    GhConversationListSearchMessages search,
                                                    gpointer user_data, GDestroyNotify destroy);

/* An encrypted group's member count, the account included (qp24.13 part 2:
 * the header's "Encrypted group · N members", charter §2.2 surface 1), or 0
 * when unknown ("Encrypted group"). Asked for MLS conversations only;
 * user_data is released with destroy when replaced or with window.
 * gh_conversation_list_refresh_title() asks again (the members changed). */
typedef guint (*GhConversationListMemberCount)(GhConversation *conversation,
                                               gpointer user_data);
void gh_conversation_list_set_member_count_func(GhWindow *window,
                                                GhConversationListMemberCount member_count,
                                                gpointer user_data, GDestroyNotify destroy);
void gh_conversation_list_refresh_title(GhWindow *window);
void gh_conversation_list_set_visibility_filter(GhWindow *window, GtkFilter *filter);

/* The Message Requests page installed by gh_conversation_list_attach(); its
 * Delete/Block backend is set by the owner of the store (gh-app-services.c).
 * NULL before attaching. */
GhRequestsView *gh_conversation_list_get_requests_view(GhWindow *window);

/* The settings key that governs list previews (owned by the schema, charter
 * §7.11); absent from schemas that predate it. */
#define GH_CONVERSATION_LIST_PREVIEWS_KEY "show-message-previews"

G_END_DECLS
#endif
