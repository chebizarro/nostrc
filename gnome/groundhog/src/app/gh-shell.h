#ifndef GH_SHELL_H
#define GH_SHELL_H

#include <adwaita.h>
#include "gh-composer.h"
#include "gh-status.h"

G_BEGIN_DECLS

/* The sidebar and content pages of the window, shared between the
 * application (main.c) and the GUI tests. The widget trees are Blueprint
 * composite templates (data/ui/gh-sidebar-page.blp, gh-content-page.blp)
 * bundled in the Groundhog GResource, so groundhog_register_resource() must
 * run before either type is first used. This unit knows no model type: the
 * conversation list binder (src/ui/gh-conversation-list.c) supplies the
 * models, row factories, titles and the conversation view. It never touches
 * GSettings or the signer. */

/* The sidebar navigation page (charter §7.5): header, search entry, status
 * banner and a stack whose pages are "conversations" (the Message Requests
 * entry and the list), "empty", "no-results", "error", plus any account
 * page added from C. Properties: "selected" (the selected item, read-only),
 * "search-text" (the trimmed search, "" when none; read-only),
 * "show-requests" (the list shows message requests instead of
 * conversations) and "show-previews" (rows may show message text; default
 * FALSE, see gh_conversation_list_attach()). The action
 * "sidebar.show-requests" (boolean parameter) switches the list; Escape
 * clears the search first, then leaves Message Requests. */
#define GH_TYPE_SIDEBAR_PAGE (gh_sidebar_page_get_type())
G_DECLARE_FINAL_TYPE(GhSidebarPage, gh_sidebar_page, GH, SIDEBAR_PAGE, AdwNavigationPage)

AdwHeaderBar *gh_sidebar_page_get_header(GhSidebarPage *self);
AdwWindowTitle *gh_sidebar_page_get_window_title(GhSidebarPage *self);
/* The header's title outside Message Requests (e.g. the active account's
 * name); NULL or "" restores the template's ("Groundhog"). */
void gh_sidebar_page_set_title(GhSidebarPage *self, const gchar *title);
GtkStack *gh_sidebar_page_get_stack(GhSidebarPage *self);
GtkListView *gh_sidebar_page_get_list(GhSidebarPage *self);
AdwBanner *gh_sidebar_page_get_banner(GhSidebarPage *self);
/* The ongoing-call banner ("Return to Call", win.call-show), driven by
 * gh-call-ui.c; hidden until then. */
AdwBanner *gh_sidebar_page_get_call_banner(GhSidebarPage *self);

/* For builds without account support, where the onboarding flow cannot run:
 * adds the "onboarding" page (onboarding_unavailable in
 * data/ui/gh-sidebar-page.blp) to the stack and shows it. */
void gh_sidebar_page_show_onboarding(GhSidebarPage *self);

/* Shows the named account page added to the stack (see gh-account-ui.c)
 * instead of the conversation pages; NULL returns to them. */
void gh_sidebar_page_set_account_page(GhSidebarPage *self, const gchar *name);

/* The banner and the error page follow status (the window's own). */
void gh_sidebar_page_set_status(GhSidebarPage *self, GhStatus *status);

/* Binds the list: conversations are listed; requests (message requests) are
 * counted in the Message Requests entry and listed in show-requests mode.
 * Both are already filtered and ordered, and neither may contain the other's
 * items. Set once; the page takes references. */
void gh_sidebar_page_set_models(GhSidebarPage *self, GListModel *conversations,
                                GListModel *requests);
/* Pending encrypted-group invitations (qp24.13 part 2): the "Group
 * Invitations" entry beside Message Requests shows the count and runs
 * win.group-invitations; 0 hides it. Like a request, nothing is joined from
 * the list itself. */
void gh_sidebar_page_set_invitations(GhSidebarPage *self, guint count);
guint gh_sidebar_page_get_invitations(GhSidebarPage *self);
/* Whether the Group Invitations entry shows (only with invitations counted). */
gboolean gh_sidebar_page_get_invitations_entry_visible(GhSidebarPage *self);
/* The selected item of the visible list; borrowed, NULL for none. */
gpointer gh_sidebar_page_get_selected(GhSidebarPage *self);
void gh_sidebar_page_unselect(GhSidebarPage *self);
void gh_sidebar_page_set_panel_selection(GhSidebarPage *self, GObject *item);
void gh_sidebar_page_set_workspaces_available(GhSidebarPage *self, gboolean available);
/* Selects the previous (delta < 0) or next item of the visible list, or the
 * last or first when none is selected, and scrolls it into view; keyboard
 * focus follows only if it was in the list. FALSE when there is none. */
gboolean gh_sidebar_page_select_relative(GhSidebarPage *self, gint delta);
/* Selects item in whichever list holds it, switching to or from Message
 * Requests and clearing a search that hides it, and scrolls it into view.
 * FALSE (nothing changed) when neither list holds it or an account page
 * shows. */
gboolean gh_sidebar_page_select_item(GhSidebarPage *self, gpointer item);

/* The sidebar's own navigation view (charter §7.9): its root page, tagged
 * "conversations", holds everything above; a panel such as New Message
 * (gh-new-message-page.h) slides in over it and Back returns. push_panel()
 * closes any panel first; close_panel() returns to the list (no-op when it
 * shows); get_panel() is the visible panel, NULL while the list shows. */
AdwNavigationView *gh_sidebar_page_get_navigation(GhSidebarPage *self);
void gh_sidebar_page_push_panel(GhSidebarPage *self, AdwNavigationPage *panel);
void gh_sidebar_page_close_panel(GhSidebarPage *self);
AdwNavigationPage *gh_sidebar_page_get_panel(GhSidebarPage *self);

/* Leaves panel (a page pushed onto a navigation view, such as a flow pushed
 * over New Message): pops it and anything over it, back to the page under
 * it. A no-op when panel is not in a navigation view or is its root. */
void gh_sidebar_panel_leave(AdwNavigationPage *panel);

/* Focuses the sidebar's search entry (always shown). */
void gh_sidebar_page_start_search(GhSidebarPage *self);
/* Typing into widget starts a search (GtkSearchEntry key capture). */
void gh_sidebar_page_set_key_capture_widget(GhSidebarPage *self, GtkWidget *widget);
const gchar *gh_sidebar_page_get_search_text(GhSidebarPage *self);

gboolean gh_sidebar_page_get_show_requests(GhSidebarPage *self);
void gh_sidebar_page_set_show_requests(GhSidebarPage *self, gboolean show_requests);
gboolean gh_sidebar_page_get_show_previews(GhSidebarPage *self);
void gh_sidebar_page_set_show_previews(GhSidebarPage *self, gboolean show_previews);

/* The explicit focus target of the visible conversation page (charter
 * §7.14: never a page's implicit first child): the search entry on
 * "no-results", the New Message button on "empty", nothing on the others.
 * NULL while an account page shows; gh-account-ui.c names those pages'
 * targets. */
GtkWidget *gh_sidebar_page_get_focus_target(GhSidebarPage *self);

/* The content navigation page (charter §7.3, §7.4): the header, whose title
 * follows the selected conversation, over "No Conversation Selected"
 * ("none") or the conversation ("conversation"). The conversation page holds
 * the conversation view, set by the typed layer (gh_conversation_list_attach()
 * sets a GhConversationView), above the composer (GhComposer, charter G13),
 * which the send UI (gh-send-ui.h) drives, including the reason sending is
 * unavailable. Below 480sp the composer is compact, below 360sp high it
 * shows at most 3 lines (charter §7.12). */
#define GH_TYPE_CONTENT_PAGE (gh_content_page_get_type())
G_DECLARE_FINAL_TYPE(GhContentPage, gh_content_page, GH, CONTENT_PAGE, AdwNavigationPage)

GtkStack *gh_content_page_get_stack(GhContentPage *self);
const gchar *gh_content_page_get_title(GhContentPage *self);
const gchar *gh_content_page_get_subtitle(GhContentPage *self);
/* The conversation page's view; set once. */
void gh_content_page_set_view(GhContentPage *self, GtkWidget *view);
void gh_content_page_set_forum_view(GhContentPage *self, GtkWidget *view);
GtkWidget *gh_content_page_get_view(GhContentPage *self);
/* Shows the conversation page (TRUE), with the header's Conversation Info
 * button (win.conversation-info, gh-conversation-info-dialog.h), or "No
 * Conversation Selected". */
void gh_content_page_set_conversation_shown(GhContentPage *self, gboolean shown);
gboolean gh_content_page_get_conversation_shown(GhContentPage *self);
/* Moves keyboard focus into the shown conversation: the composer's entry
 * when sending is possible (charter §7.14), else the conversation view;
 * FALSE when none is shown or nothing can take focus. */
gboolean gh_content_page_focus_conversation(GhContentPage *self);
/* The page and header title; NULL restores the template's "Messages". */
void gh_content_page_set_title(GhContentPage *self, const gchar *title,
                               const gchar *subtitle);
/* The composer under the conversation (a template child). */
/* The conversation menu's button (charter §7.4 conversation_menu,
 * nostrc-qp24.86): hidden until gh-conversation-menu.c shows it for a
 * private conversation. */
GtkWidget *gh_content_page_get_menu_button(GhContentPage *self);
GhComposer *gh_content_page_get_composer(GhContentPage *self);
/* The header's Start Voice Call / Start Video Call buttons (win.call-voice,
 * win.call-video) and the ongoing-call banner: hidden until gh-call-ui.c
 * (nostrc-mqrgk.8) shows them. */
GtkWidget *gh_content_page_get_call_button(GhContentPage *self, gboolean video);
AdwBanner *gh_content_page_get_call_banner(GhContentPage *self);
AdwBanner *gh_content_page_get_workspace_banner(GhContentPage *self);
void gh_content_page_set_buzz_search_available(GhContentPage *self, gboolean available);
void gh_content_page_set_workspace_typing(GhContentPage *self, const gchar *text);
void gh_content_page_set_workspace_dm_privacy(GhContentPage *self, const gchar *disclosure);

G_END_DECLS
#endif
