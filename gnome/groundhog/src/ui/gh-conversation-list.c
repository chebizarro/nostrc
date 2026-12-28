#include "gh-conversation-list.h"
#include "gh-display-name.h"
#include "gh-conversation-row.h"
#include "gh-picture-cache.h"
#include "gh-conversation-view.h"
#include "gh-privacy-summary.h"
#include "gh-requests-view.h"

#include <glib/gi18n.h>
#include <nostr-utils.h>
#include <nostr/nip19/nip19.h>
#include <stdlib.h>
#include <string.h>

#define LIST_DATA "groundhog-conversation-list"

typedef struct {
  GhWindow *window;       /* not owned: the struct is its data */
  GhSidebarPage *sidebar;
  GhContentPage *content;
  GhConversationView *view; /* a reference: a queued load may outlive the window's dispose */
  GhPictureCache *pictures;  /* shared profile pictures (W32) */
  GhRequestsView *requests_view; /* the content page's "requests" page (G18) */
  GhConversationStore *store;
  GtkFilter *accepted;
  GtkMultiFilter *visibility;        /* not a message request */
  GtkFilter *requests;        /* a message request */
  GtkFilter *accepted_search; /* the sidebar's search text */
  GtkFilter *requests_search;
  GhConversationListSearchMessages search_messages;
  gpointer search_messages_data;
  GDestroyNotify search_messages_destroy;
  GHashTable *matched_rooms;
  GListModel *listed;
  GtkListItemFactory *sections; /* "Pinned" and "Recent" headers */
  GhConversation *shown;
  /* Older history (gh_conversation_list_set_history_source()). */
  GhConversationListLoadOlder load_older;
  gpointer load_older_data;
  GDestroyNotify load_older_destroy;
  GhConversationListTryWorkerOlder load_older_worker;
  gpointer load_older_worker_data;
  GDestroyNotify load_older_worker_destroy;
  GCancellable *load_cancel;
  guint load_idle;
  GhConversation *loading; /* the room whose older page load_idle lists */
  GhConversationListLoadOlder load_newer;
  GhConversationListLoadOlder reset_latest;
  gpointer window_data;
  GDestroyNotify window_destroy;
  GhConversationListTryWorkerNavigation navigate_worker;
  gpointer navigate_worker_data;
  GDestroyNotify navigate_worker_destroy;
  GCancellable *navigate_cancel;
  GCancellable *target_cancel;
  guint navigate_idle;
  GhConversation *navigating;
  GhConversationWindowNavigation navigation;
  guint target_idle;
  GhConversation *target_room;
  gchar *target_id;
  gboolean target_started;
  /* An encrypted group's member count (gh_conversation_list_set_member_count_func()). */
  GhConversationListMemberCount member_count;
  gpointer member_count_data;
  GDestroyNotify member_count_destroy;
} GhConversationList;

static void
cancel_read(GCancellable **cancel)
{
  g_cancellable_cancel(*cancel);
  g_clear_object(cancel);
}

static void
list_free(gpointer data)
{
  GhConversationList *list = data;
  if (list->pictures)
    gh_picture_cache_close(list->pictures);
  cancel_read(&list->load_cancel);
  cancel_read(&list->navigate_cancel);
  cancel_read(&list->target_cancel);
  if (list->navigate_worker_destroy)
    list->navigate_worker_destroy(list->navigate_worker_data);
  if (list->load_older_worker_destroy)
    list->load_older_worker_destroy(list->load_older_worker_data);
  g_clear_handle_id(&list->load_idle, g_source_remove);
  g_clear_handle_id(&list->navigate_idle, g_source_remove);
  g_clear_handle_id(&list->target_idle, g_source_remove);
  g_clear_object(&list->target_room);
  g_clear_pointer(&list->target_id, g_free);
  g_clear_object(&list->loading);
  g_clear_object(&list->navigating);
  if (list->window_destroy)
    list->window_destroy(list->window_data);
  if (list->load_older_destroy)
    list->load_older_destroy(list->load_older_data);
  if (list->member_count_destroy)
    list->member_count_destroy(list->member_count_data);
  if (list->search_messages_destroy)
    list->search_messages_destroy(list->search_messages_data);
  g_clear_pointer(&list->matched_rooms, g_hash_table_unref);
  g_clear_object(&list->view);
  g_clear_object(&list->pictures);
  g_clear_object(&list->store);
  g_clear_object(&list->accepted);
  g_clear_object(&list->visibility);
  g_clear_object(&list->requests);
  g_clear_object(&list->accepted_search);
  g_clear_object(&list->requests_search);
  g_clear_object(&list->listed);
  g_clear_object(&list->sections);
  g_clear_object(&list->shown);
  g_free(list);
}

static GhConversationList *
list_of(GhWindow *window)
{
  return g_object_get_data(G_OBJECT(window), LIST_DATA);
}

/* "npub1…" for a lowercase hex pubkey, abbreviated to "npub1abcde…wxyz". */
static gchar *
npub_of(const gchar *pubkey_hex, gboolean abbreviated)
{
  guint8 bytes[32];
  char *npub = NULL;
  if (!nostr_hex2bin(bytes, pubkey_hex, sizeof bytes) ||
      nostr_nip19_encode_npub(bytes, &npub) != 0 || !npub)
    return g_strdup(pubkey_hex);
  gsize length = strlen(npub);
  gchar *out = abbreviated && length > 16
                 ? g_strdup_printf("%.10s…%s", npub, npub + length - 4)
                 : g_strdup(npub);
  free(npub);
  return out;
}

/* ---- conversation rows ------------------------------------------------------ */

static void
setup_row(GtkSignalListItemFactory *factory, GtkListItem *item, GhSidebarPage *sidebar)
{
  (void)factory;
  GtkWidget *row = gh_conversation_row_new();
  gtk_list_item_set_child(item, row);
  g_object_bind_property(sidebar, "show-previews", row, "show-preview", G_BINDING_SYNC_CREATE);
  g_object_bind_property(row, "summary", item, "accessible-label", G_BINDING_SYNC_CREATE);
}

static gchar *
row_picture_uri(const gchar *pubkey, gpointer data)
{
  return gh_conversation_view_dup_picture_uri_for(GH_CONVERSATION_VIEW(data), pubkey);
}

static void
bind_row(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  GhConversationList *list = data;
  GhConversationRow *row = GH_CONVERSATION_ROW(gtk_list_item_get_child(item));
  gh_conversation_row_set_picture_cache(row, list->pictures ? G_OBJECT(list->pictures) : NULL,
                                        row_picture_uri, list->view);
  gh_conversation_row_set_conversation(row, GH_CONVERSATION(gtk_list_item_get_item(item)));
}

static void
unbind_row(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  (void)data;
  gh_conversation_row_set_conversation(GH_CONVERSATION_ROW(gtk_list_item_get_child(item)),
                                       NULL);
}

/* ---- sections: Pinned and Recent (charter §7.5, nostrc-qp24.86) --------------- */

static void
setup_section(GtkSignalListItemFactory *factory, GObject *item, gpointer data)
{
  (void)factory;
  (void)data;
  g_autoptr(GtkBuilder) builder =
    gtk_builder_new_from_resource("/org/nostr/Groundhog/ui/gh-conversation-section.ui");
  gtk_list_header_set_child(GTK_LIST_HEADER(item),
                            GTK_WIDGET(gtk_builder_get_object(builder, "section_label")));
}

static void
bind_section(GtkSignalListItemFactory *factory, GObject *item, gpointer data)
{
  (void)factory;
  (void)data;
  gpointer first = gtk_list_header_get_item(GTK_LIST_HEADER(item));
  gtk_label_set_text(GTK_LABEL(gtk_list_header_get_child(GTK_LIST_HEADER(item))),
                     GH_IS_CONVERSATION(first) && gh_conversation_get_pinned(first)
                       ? _("Pinned") : _("Recent"));
}

/* Headers only while a pinned conversation is listed (pinned ones come
 * first), and never over Message Requests. */
static void
sync_sections(GhConversationList *list)
{
  g_autoptr(GhConversation) first = g_list_model_get_n_items(list->listed) > 0
                                      ? g_list_model_get_item(list->listed, 0) : NULL;
  gboolean pinned = first && gh_conversation_get_pinned(first) &&
                    !gh_sidebar_page_get_show_requests(list->sidebar);
  GtkListView *view = gh_sidebar_page_get_list(list->sidebar);
  if ((gtk_list_view_get_header_factory(view) != NULL) != pinned)
    gtk_list_view_set_header_factory(view, pinned ? list->sections : NULL);
}

static void
on_listed_changed(GhWindow *window)
{
  sync_sections(g_object_get_data(G_OBJECT(window), LIST_DATA));
}

/* The store lists pinned conversations first; this only groups them. */
static GListModel *
sectioned(GListModel *conversations)
{
  GtkExpression *pinned = gtk_property_expression_new(GH_TYPE_CONVERSATION, NULL, "pinned");
  GtkNumericSorter *by_pin = gtk_numeric_sorter_new(pinned);
  gtk_numeric_sorter_set_sort_order(by_pin, GTK_SORT_DESCENDING);
  GtkSortListModel *model = gtk_sort_list_model_new(g_object_ref(conversations), NULL);
  gtk_sort_list_model_set_section_sorter(model, GTK_SORTER(by_pin));
  g_object_unref(by_pin);
  return G_LIST_MODEL(model);
}

/* ---- filters ---------------------------------------------------------------- */

/* What a search matches: metadata, every participant's full npub and
 * message-body matches returned from the encrypted store. */
static gchar *
search_key(GObject *item, gpointer data)
{
  GhConversationList *list = data;
  if (!GH_IS_CONVERSATION(item))
    return NULL;
  GhConversation *conversation = GH_CONVERSATION(item);
  g_autoptr(GString) key = g_string_new(gh_conversation_get_title(conversation));
  const gchar *subject = gh_conversation_get_subject(conversation);
  if (subject) {
    g_string_append_c(key, '\n');
    g_string_append(key, subject);
  }
  for (const gchar *const *p = gh_conversation_get_participants(conversation); *p; p++) {
    g_autofree gchar *npub = npub_of(*p, FALSE);
    g_string_append_c(key, '\n');
    g_string_append(key, npub);
    const gchar *name = gh_display_name_lookup(*p); /* W33: search finds names too */
    if (name) {
      g_string_append_c(key, '\n');
      g_string_append(key, name);
    }
  }
  if (list->matched_rooms) {
    g_autofree gchar *room_key = g_strdup_printf("%d:%s", gh_conversation_get_backend(conversation),
                                                gh_conversation_get_room_id(conversation));
    if (g_hash_table_contains(list->matched_rooms, room_key)) {
      g_string_append_c(key, '\n');
      g_string_append(key, gh_sidebar_page_get_search_text(list->sidebar));
    }
  }
  return g_string_free(g_steal_pointer(&key), FALSE);
}

static void
refresh_message_search(GhConversationList *list)
{
  g_clear_pointer(&list->matched_rooms, g_hash_table_unref);
  const gchar *query = gh_sidebar_page_get_search_text(list->sidebar);
  if (*query && list->search_messages) {
    g_autoptr(GError) error = NULL;
    if (!list->search_messages(query, &list->matched_rooms, &error,
                               list->search_messages_data))
      g_message("Groundhog could not search stored messages: %s",
                error ? error->message : "the store is unavailable");
  }
  gtk_filter_changed(list->accepted_search, GTK_FILTER_CHANGE_DIFFERENT);
  gtk_filter_changed(list->requests_search, GTK_FILTER_CHANGE_DIFFERENT);
}

static void
on_search_text_changed(GhWindow *window)
{
  GhConversationList *list = list_of(window);
  if (list)
    refresh_message_search(list);
}

static GtkFilter *
search_filter(GhConversationList *list)
{
  GtkExpression *expression = gtk_cclosure_expression_new(G_TYPE_STRING, NULL, 0, NULL,
                                                          G_CALLBACK(search_key), list, NULL);
  GtkStringFilter *filter = gtk_string_filter_new(expression);
  gtk_string_filter_set_ignore_case(filter, TRUE);
  gtk_string_filter_set_match_mode(filter, GTK_STRING_FILTER_MATCH_MODE_SUBSTRING);
  g_object_bind_property(list->sidebar, "search-text", filter, "search", G_BINDING_SYNC_CREATE);
  return GTK_FILTER(filter);
}

static GListModel *
filtered(GhConversationList *list, GtkFilter *kind, GtkFilter *search)
{
  GtkEveryFilter *every = gtk_every_filter_new();
  gtk_multi_filter_append(GTK_MULTI_FILTER(every), g_object_ref(kind));
  gtk_multi_filter_append(GTK_MULTI_FILTER(every), g_object_ref(search));
  gtk_multi_filter_append(GTK_MULTI_FILTER(every), g_object_ref(GTK_FILTER(list->visibility)));
  return G_LIST_MODEL(gtk_filter_list_model_new(g_object_ref(G_LIST_MODEL(list->store)),
                                                GTK_FILTER(every)));
}

/* ---- the shown conversation ------------------------------------------------ */

static void
update_title(GhConversationList *list)
{
  if (!list->shown) {
    gh_content_page_set_title(list->content, NULL, NULL);
    return;
  }
  /* A request is titled by its sender's npub; the subject the sender chose
   * is only part of the subtitle (charter §7.9), which says what the
   * conversation protects (charter §2.2 surface 1): one strings table for
   * every backend, so a NIP-29 relay group, readable by its relay's
   * operators, is never called encrypted here either. */
  GhPrivacyContext context = {
    .backend = (GhPrivacyBackend)gh_conversation_get_backend(list->shown),
    .is_direct = gh_conversation_get_is_direct(list->shown),
    .is_request = gh_conversation_get_is_request(list->shown),
    .subject = gh_conversation_get_subject(list->shown),
  };
  /* "Encrypted group · N members" (§2.2 surface 1): the group's own count,
   * the account included; a room has no peers to count. A Marmot DM shows
   * "Marmot · end-to-end encrypted" instead. */
  if (context.backend == GH_PRIVACY_BACKEND_MLS && !context.is_direct && list->member_count)
    context.n_people = list->member_count(list->shown, list->member_count_data);
  g_autofree gchar *subtitle = gh_privacy_summary_dup_subtitle(&context);
  gh_content_page_set_title(list->content, gh_conversation_get_title(list->shown), subtitle);
}

/* Local only (charter P8): nothing is published. The shown conversation is
 * read once its messages are on screen: when chosen or navigated to, and for
 * new messages only while the window is active. A collapsed list the
 * keyboard moves through marks nothing. */
static void
mark_read_if_visible(GhWindow *window, GhConversationList *list)
{
  if (list->shown && gh_window_get_content_visible(window))
    gh_conversation_mark_read(list->shown);
}

static void
mark_read_if_seen(GhWindow *window, GhConversationList *list)
{
  if (gtk_window_is_active(GTK_WINDOW(window)))
    mark_read_if_visible(window, list);
}

static void
inactive_reset_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  (void)data;
  g_autoptr(GError) error = NULL;
  if (!g_task_propagate_boolean(G_TASK(result), &error) &&
      !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_message("Groundhog could not reset an inactive conversation: %s", error->message);
}

static void
on_selected(GhWindow *window)
{
  GhConversationList *list = list_of(window);
  gpointer selected = gh_sidebar_page_get_selected(list->sidebar);
  GhConversation *conversation = GH_IS_CONVERSATION(selected) ? selected : NULL;
  if (conversation == list->shown)
    return;
  cancel_read(&list->load_cancel);
  cancel_read(&list->navigate_cancel);
  cancel_read(&list->target_cancel);
  g_clear_handle_id(&list->target_idle, g_source_remove);
  g_clear_object(&list->target_room);
  g_clear_pointer(&list->target_id, g_free);
  g_autoptr(GhConversation) previous = list->shown ? g_object_ref(list->shown) : NULL;
  g_set_object(&list->shown, conversation);
  /* A message request opens in the Message Requests page (charter §7.9,
   * G18): its npub, count and first message as plain text, with Accept,
   * Delete and Block; its messages are read in the conversation view only
   * once it is accepted. */
  gboolean request = conversation && gh_conversation_get_is_request(conversation);
  gh_requests_view_set_request(list->requests_view, request ? conversation : NULL);
  /* Before marking it read: the unread count decides where the view opens. */
  gh_conversation_view_set_conversation(list->view, request ? NULL : conversation);
  if (previous && gh_conversation_get_has_newer(previous) &&
      !(list->navigate_worker && list->navigate_worker(previous, TRUE, NULL,
         inactive_reset_done, NULL, list->navigate_worker_data)) && list->reset_latest) {
    g_autoptr(GError) error = NULL;
    if (!list->reset_latest(previous, &error, list->window_data))
      g_message("Groundhog could not reset an inactive conversation: %s",
                error ? error->message : "no message storage is available");
  }
  if (request)
    gtk_stack_set_visible_child_name(gh_content_page_get_stack(list->content), "requests");
  else
    gh_content_page_set_conversation_shown(list->content, conversation != NULL);
  update_title(list);
  mark_read_if_visible(window, list);
}

/* Accepted from the Message Requests page: open it as a conversation. */
static void
on_request_accepted(GhWindow *window, GhConversation *conversation)
{
  gh_window_open_item(window, conversation);
}

static void
on_content_shown(GhWindow *window)
{
  mark_read_if_visible(window, list_of(window));
}

static void
on_active_changed(GhWindow *window)
{
  mark_read_if_seen(window, list_of(window));
}

/* ---- older history ----------------------------------------------------------- */

static void
worker_older_done(GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *ref = data;
  g_autoptr(GhWindow) window = g_weak_ref_get(ref);
  g_weak_ref_clear(ref);
  g_free(ref);
  g_autoptr(GError) error = NULL;
  (void)source;
  gboolean ok = g_task_propagate_boolean(G_TASK(result), &error);
  GhConversationList *list = window ? list_of(window) : NULL;
  if (!list || list->load_cancel != g_task_get_cancellable(G_TASK(result)))
    return;
  g_clear_object(&list->load_cancel);
  if (ok) {
    gh_conversation_view_finish_loading_older(list->view);
    mark_read_if_visible(window, list);
  } else {
    if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
      g_message("Groundhog could not list earlier messages: %s", error->message);
    gh_conversation_view_fail_loading_older(list->view);
  }
}

/* In an idle: the view asks while it lays out or scrolls, and listing the
 * page changes its model. */
static gboolean
run_load_older(gpointer data)
{
  GhConversationList *list = data;
  list->load_idle = 0;
  g_autoptr(GhConversation) conversation = g_steal_pointer(&list->loading);
  /* The view moved on (another room, or it was disposed): nothing waits. */
  if (!conversation || conversation != gh_conversation_view_get_conversation(list->view) ||
      !gh_conversation_view_get_loading_older(list->view))
    return G_SOURCE_REMOVE;
  if (list->load_older_worker) {
    GWeakRef *window = g_new0(GWeakRef, 1);
    g_weak_ref_init(window, list->window);
    list->load_cancel = g_cancellable_new();
    if (list->load_older_worker(conversation, list->load_cancel, worker_older_done, window,
                                list->load_older_worker_data))
      return G_SOURCE_REMOVE;
    g_clear_object(&list->load_cancel);
    g_weak_ref_clear(window);
    g_free(window);
  }
  g_autoptr(GError) error = NULL;
  if (!list->load_older || !list->load_older(conversation, &error, list->load_older_data)) {
    g_message("Groundhog could not list earlier messages: %s",
              error ? error->message : "no message history is available");
    gh_conversation_view_fail_loading_older(list->view);
    return G_SOURCE_REMOVE;
  }
  gh_conversation_view_finish_loading_older(list->view);
  /* What is listed now is read like the rest of the room once it is on
   * screen; unread messages still unloaded stay unread
   * (gh_conversation_mark_read()). */
  if (conversation == list->shown)
    mark_read_if_visible(list->window, list);
  return G_SOURCE_REMOVE;
}

static void
on_load_older(GhConversationView *view, GhConversation *conversation, gpointer data)
{
  GhConversationList *list = data;
  (void)view;
  g_set_object(&list->loading, conversation);
  if (!list->load_idle)
    list->load_idle = g_idle_add(run_load_older, list);
}

typedef struct {
  GWeakRef window;
  GhConversationWindowNavigation navigation;
  gchar *before;
  gboolean check_advance;
} WindowRead;

static WindowRead *
window_read_new(GhConversationList *list)
{
  WindowRead *read = g_new0(WindowRead, 1);
  g_weak_ref_init(&read->window, list->window);
  read->navigation = list->navigation;
  return read;
}

static void
window_read_free(WindowRead *read)
{
  g_weak_ref_clear(&read->window);
  g_free(read->before);
  g_free(read);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(WindowRead, window_read_free)

static void
worker_navigation_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(WindowRead) read = data;
  g_autoptr(GhWindow) window = g_weak_ref_get(&read->window);
  g_autoptr(GError) error = NULL;
  gboolean ok = g_task_propagate_boolean(G_TASK(result), &error);
  GhConversationList *list = window ? list_of(window) : NULL;
  if (!list || list->navigate_cancel != g_task_get_cancellable(G_TASK(result)))
    return;
  g_clear_object(&list->navigate_cancel);
  if (!ok && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_message("Groundhog could not navigate the message window: %s", error->message);
  gh_conversation_view_finish_window_navigation(list->view, read->navigation, ok);
  if (ok)
    mark_read_if_visible(window, list);
}

static gboolean
run_window_navigation(gpointer data)
{
  GhConversationList *list = data;
  list->navigate_idle = 0;
  g_autoptr(GhConversation) conversation = g_steal_pointer(&list->navigating);
  if (!conversation || conversation != gh_conversation_view_get_conversation(list->view) ||
      !gh_conversation_view_get_loading_newer(list->view))
    return G_SOURCE_REMOVE;
  if (list->navigate_worker) {
    g_autoptr(WindowRead) read = window_read_new(list);
    cancel_read(&list->navigate_cancel);
    list->navigate_cancel = g_cancellable_new();
    if (list->navigate_worker(conversation, list->navigation == GH_CONVERSATION_WINDOW_LATEST,
         list->navigate_cancel, worker_navigation_done, read, list->navigate_worker_data)) {
      g_steal_pointer(&read);
      return G_SOURCE_REMOVE;
    }
    g_clear_object(&list->navigate_cancel);
  }
  GhConversationListLoadOlder loader = list->navigation == GH_CONVERSATION_WINDOW_LATEST
    ? list->reset_latest : list->load_newer;
  g_autoptr(GError) error = NULL;
  gboolean success = loader && loader(conversation, &error, list->window_data);
  if (!success)
    g_message("Groundhog could not navigate the message window: %s",
              error ? error->message : "no message storage is available");
  gh_conversation_view_finish_window_navigation(list->view, list->navigation, success);
  if (success && conversation == list->shown)
    mark_read_if_visible(list->window, list);
  return G_SOURCE_REMOVE;
}

static void
on_window_navigation(GhConversationView *view, GhConversation *conversation,
                     GhConversationWindowNavigation navigation, gpointer data)
{
  (void)view;
  GhConversationList *list = data;
  g_set_object(&list->navigating, conversation);
  list->navigation = navigation;
  if (!list->navigate_idle)
    list->navigate_idle = g_idle_add(run_window_navigation, list);
}

static gboolean run_load_target(gpointer data);

static void
finish_load_target(GhConversationList *list)
{
  g_clear_object(&list->target_room);
  g_clear_pointer(&list->target_id, g_free);
}

static void
worker_target_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(WindowRead) read = data;
  g_autoptr(GhWindow) window = g_weak_ref_get(&read->window);
  g_autoptr(GError) error = NULL;
  gboolean ok = g_task_propagate_boolean(G_TASK(result), &error);
  GhConversationList *list = window ? list_of(window) : NULL;
  if (!list || list->target_cancel != g_task_get_cancellable(G_TASK(result)))
    return;
  g_clear_object(&list->target_cancel);
  if (!ok)
    goto done;
  if (read->check_advance) {
    if (gh_conversation_view_scroll_to_message(list->view, list->target_id))
      goto done;
    g_autoptr(GhMessage) next = g_list_model_get_item(G_LIST_MODEL(list->target_room), 0);
    if (!next || g_strcmp0(read->before, gh_message_get_rumor_id(next)) == 0)
      goto done;
  }
  if (!list->target_idle)
    list->target_idle = g_idle_add(run_load_target, list);
  return;
done:
  if (!ok && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    g_message("Groundhog could not load a reply target: %s", error->message);
  finish_load_target(list);
}

static gboolean
try_worker_target(GhConversationList *list, GhConversation *conversation, gboolean reset,
                  const gchar *before)
{
  if (reset ? !list->navigate_worker : !list->load_older_worker)
    return FALSE;
  g_autoptr(WindowRead) read = window_read_new(list);
  read->check_advance = !reset;
  read->before = g_strdup(before);
  list->target_cancel = g_cancellable_new();
  if (reset
      ? list->navigate_worker(conversation, TRUE, list->target_cancel, worker_target_done, read,
                              list->navigate_worker_data)
      : list->load_older_worker(conversation, list->target_cancel, worker_target_done, read,
                                list->load_older_worker_data)) {
    g_steal_pointer(&read);
    return TRUE;
  }
  g_clear_object(&list->target_cancel);
  return FALSE;
}

static gboolean
run_load_target(gpointer data)
{
  GhConversationList *list = data;
  list->target_idle = 0;
  GhConversation *conversation = list->target_room;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *before = NULL;
  g_autoptr(GhMessage) first = NULL;
  g_autoptr(GhMessage) next = NULL;
  if (!conversation || conversation != gh_conversation_view_get_conversation(list->view))
    goto done;
  if (!list->target_started) {
    list->target_started = TRUE;
    if (try_worker_target(list, conversation, TRUE, NULL))
      return G_SOURCE_REMOVE;
    if (!list->reset_latest ||
        !list->reset_latest(conversation, &error, list->window_data))
      goto fail;
  }
  if (gh_conversation_view_scroll_to_message(list->view, list->target_id))
    goto done;
  if (!gh_conversation_get_has_older(conversation) || !list->load_older)
    goto done;
  first = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
  if (first)
    before = g_strdup(gh_message_get_rumor_id(first));
  if (try_worker_target(list, conversation, FALSE, before))
    return G_SOURCE_REMOVE;
  if (!list->load_older(conversation, &error, list->load_older_data))
    goto fail;
  if (gh_conversation_view_scroll_to_message(list->view, list->target_id))
    goto done;
  next = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
  if (!next || g_strcmp0(before, gh_message_get_rumor_id(next)) == 0)
    goto done; /* no local page advanced; a relay request may still be pending */
  list->target_idle = g_idle_add(run_load_target, list);
  return G_SOURCE_REMOVE;
fail:
  g_message("Groundhog could not load a reply target: %s",
            error ? error->message : "no message storage is available");
done:
  finish_load_target(list);
  return G_SOURCE_REMOVE;
}

static void
on_load_target(GhConversationView *view, GhConversation *conversation,
               const gchar *rumor_id, gpointer data)
{
  (void)view;
  GhConversationList *list = data;
  cancel_read(&list->target_cancel);
  g_set_object(&list->target_room, conversation);
  g_free(list->target_id);
  list->target_id = g_strdup(rumor_id);
  list->target_started = FALSE;
  if (!list->target_idle)
    list->target_idle = g_idle_add(run_load_target, list);
}

void
gh_conversation_list_set_worker_window_source(GhWindow *window,
                                              GhConversationListTryWorkerNavigation navigate,
                                              gpointer data, GDestroyNotify destroy)
{
  GhConversationList *list = list_of(window);
  g_return_if_fail(list != NULL);
  if (list->navigate_worker_destroy)
    list->navigate_worker_destroy(list->navigate_worker_data);
  list->navigate_worker = navigate;
  list->navigate_worker_data = data;
  list->navigate_worker_destroy = destroy;
}

void
gh_conversation_list_set_window_source(GhWindow *window,
                                       GhConversationListLoadOlder load_newer,
                                       GhConversationListLoadOlder reset_latest,
                                       gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhConversationList *list = list_of(window);
  g_return_if_fail(list != NULL);
  if (list->window_destroy)
    list->window_destroy(list->window_data);
  list->load_newer = load_newer;
  list->reset_latest = reset_latest;
  list->window_data = user_data;
  list->window_destroy = destroy;
  gh_conversation_view_set_window_loader(list->view,
    load_newer && reset_latest ? on_window_navigation : NULL, list);
  gh_conversation_view_set_target_loader(list->view,
    list->load_older && reset_latest ? on_load_target : NULL, list);
}

void
gh_conversation_list_set_picture_consent(GhWindow *window, gconstpointer backend, gpointer data)
{
  GhConversationList *list = list_of(window);
  if (list && list->pictures)
    gh_picture_cache_set_consent(list->pictures, backend, data);
}

void
gh_conversation_list_set_picture_policy(GhWindow *window, const GhPicturePolicy *policy,
                                        gpointer data)
{
  GhConversationList *list = list_of(window);
  if (list && list->pictures)
    gh_picture_cache_set_policy(list->pictures, policy, data);
}

void
gh_conversation_list_picture_policy_changed(GhWindow *window)
{
  GhConversationList *list = list_of(window);
  if (list && list->pictures)
    gh_picture_cache_policy_changed(list->pictures, NULL);
}

GhPictureCache *
gh_conversation_list_get_picture_cache(GhWindow *window)
{
  GhConversationList *list = list_of(window);
  return list ? list->pictures : NULL;
}

/* The Message Requests page's identity source (D3): the window's picture
 * decision and the cache's follow answer, under the picture switch. */
static GdkTexture *
requests_picture(gpointer data, const gchar *pubkey)
{
  return gh_conversation_list_get_picture(GH_WINDOW(data), pubkey);
}

static gboolean
requests_followed(gpointer data, const gchar *pubkey)
{
  GhConversationList *list = list_of(GH_WINDOW(data));
  return list && list->pictures && gh_picture_cache_is_followed(list->pictures, pubkey);
}

static void
on_requests_pictures_changed(GhRequestsView *view)
{
  gh_requests_view_refresh(view);
}

GdkTexture *
gh_conversation_list_get_picture(GhWindow *window, const gchar *pubkey)
{
  GhConversationList *list = list_of(window);
  if (!list || !list->pictures || !pubkey || !gh_picture_cache_is_allowed(list->pictures, pubkey))
    return NULL;
  g_autofree gchar *uri = gh_conversation_view_dup_picture_uri_for(list->view, pubkey);
  return gh_picture_cache_get(list->pictures, pubkey, uri);
}

void
gh_conversation_list_set_worker_history_source(GhWindow *window, GhConversationListTryWorkerOlder older,
                                               gpointer data, GDestroyNotify destroy)
{
  GhConversationList *list = list_of(window);
  g_return_if_fail(list != NULL);
  if (list->load_older_worker_destroy)
    list->load_older_worker_destroy(list->load_older_worker_data);
  list->load_older_worker = older;
  list->load_older_worker_data = data;
  list->load_older_worker_destroy = destroy;
}

void
gh_conversation_list_set_history_source(GhWindow *window, GhConversationListLoadOlder load_older,
                                        gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhConversationList *list = list_of(window);
  g_return_if_fail(list != NULL);
  if (list->load_older_destroy)
    list->load_older_destroy(list->load_older_data);
  list->load_older = load_older;
  list->load_older_data = user_data;
  list->load_older_destroy = destroy;
  gh_conversation_view_set_history_loader(list->view, load_older ? on_load_older : NULL, list,
                                          NULL);
  gh_conversation_view_set_target_loader(list->view,
    load_older && list->reset_latest ? on_load_target : NULL, list);
}

void
gh_conversation_list_set_message_search_source(GhWindow *window,
                                                GhConversationListSearchMessages search,
                                                gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhConversationList *list = list_of(window);
  g_return_if_fail(list != NULL);
  if (list->search_messages_destroy)
    list->search_messages_destroy(list->search_messages_data);
  list->search_messages = search;
  list->search_messages_data = user_data;
  list->search_messages_destroy = destroy;
  refresh_message_search(list);
}

static void
on_message_added(GhWindow *window, GhConversation *conversation, GhMessage *message)
{
  GhConversationList *list = list_of(window);
  (void)message;
  if (*gh_sidebar_page_get_search_text(list->sidebar))
    refresh_message_search(list);
  if (conversation == list->shown)
    mark_read_if_seen(window, list);
}

/* is-request only turns off (accepting, or replying); the filters do not
 * watch item properties, so they are told. */
static void
on_request_changed(GhWindow *window, GParamSpec *pspec, GhConversation *conversation)
{
  GhConversationList *list = list_of(window);
  (void)pspec;
  gtk_filter_changed(list->accepted, GTK_FILTER_CHANGE_DIFFERENT);
  gtk_filter_changed(list->requests, GTK_FILTER_CHANGE_DIFFERENT);
  if (conversation == list->shown)
    update_title(list);
}

static void
on_title_changed(GhWindow *window, GParamSpec *pspec, GhConversation *conversation)
{
  GhConversationList *list = list_of(window);
  (void)pspec;
  if (*gh_sidebar_page_get_search_text(list->sidebar)) {
    gtk_filter_changed(list->accepted_search, GTK_FILTER_CHANGE_DIFFERENT);
    gtk_filter_changed(list->requests_search, GTK_FILTER_CHANGE_DIFFERENT);
  }
  if (conversation == list->shown)
    update_title(list);
}

static void
watch(GhWindow *window, GhConversation *conversation)
{
  /* A moved conversation is re-added: never watch it twice. */
  g_signal_handlers_disconnect_by_func(conversation, on_request_changed, window);
  g_signal_handlers_disconnect_by_func(conversation, on_title_changed, window);
  g_signal_connect_object(conversation, "notify::is-request", G_CALLBACK(on_request_changed),
                          window, G_CONNECT_SWAPPED);
  g_signal_connect_object(conversation, "notify::title", G_CALLBACK(on_title_changed),
                          window, G_CONNECT_SWAPPED);
  g_signal_connect_object(conversation, "notify::subject", G_CALLBACK(on_title_changed),
                          window, G_CONNECT_SWAPPED);
}

static void
on_store_changed(GhWindow *window, guint position, guint removed, guint added,
                 GListModel *store)
{
  (void)removed;
  for (guint i = position; i < position + added; i++) {
    g_autoptr(GhConversation) conversation = g_list_model_get_item(store, i);
    watch(window, conversation);
  }
}

void
gh_conversation_list_attach(GhWindow *window, GhConversationStore *store, GSettings *settings)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(GH_IS_CONVERSATION_STORE(store));
  g_return_if_fail(!settings || G_IS_SETTINGS(settings));
  g_return_if_fail(list_of(window) == NULL);

  GhConversationList *list = g_new0(GhConversationList, 1);
  list->window = window;
  list->sidebar = gh_window_get_sidebar(window);
  list->content = gh_window_get_content(window);
  list->store = g_object_ref(store);
  g_object_set_data_full(G_OBJECT(window), LIST_DATA, list, list_free);
  list->view = g_object_ref_sink(GH_CONVERSATION_VIEW(gh_conversation_view_new()));
  gh_conversation_view_set_settings(list->view, settings);
  gh_conversation_view_enable_web_content(list->view, NULL, NULL);
  /* Profile pictures: consent per contact, one download per URL, shown in
   * the message rows and the sidebar alike (W32). Its own GhWebContent
   * shares the HTTP policy; nothing is fetched without consent. */
  {
    g_autoptr(GhWebContent) web = gh_web_content_new(settings, NULL, NULL);
    list->pictures = gh_picture_cache_new(web);
    /* The master switch (load-profile-pictures): off means no picture on any
     * surface of this window, and turning it off revokes everything. */
    if (settings)
      gh_picture_cache_bind_settings(list->pictures, settings);
    gh_conversation_view_set_picture_cache(list->view, G_OBJECT(list->pictures));
  }
  gh_content_page_set_view(list->content, GTK_WIDGET(list->view));
  list->requests_view = GH_REQUESTS_VIEW(gh_requests_view_new());
  gtk_stack_add_named(gh_content_page_get_stack(list->content), GTK_WIDGET(list->requests_view),
                      "requests");
  g_signal_connect_object(list->requests_view, "accepted", G_CALLBACK(on_request_accepted),
                          window, G_CONNECT_SWAPPED);
  {
    static const GhRequestsIdentity identity = { requests_picture, requests_followed };
    gh_requests_view_set_identity(list->requests_view, &identity, window, NULL);
    g_signal_connect_object(list->pictures, "picture-changed",
                            G_CALLBACK(on_requests_pictures_changed), list->requests_view,
                            G_CONNECT_SWAPPED);
    g_signal_connect_object(list->pictures, "policy-changed",
                            G_CALLBACK(on_requests_pictures_changed), list->requests_view,
                            G_CONNECT_SWAPPED);
  }

  if (settings) {
    g_autoptr(GSettingsSchema) schema = NULL;
    g_object_get(settings, "settings-schema", &schema, NULL);
    if (schema && g_settings_schema_has_key(schema, GH_CONVERSATION_LIST_PREVIEWS_KEY))
      g_settings_bind(settings, GH_CONVERSATION_LIST_PREVIEWS_KEY, list->sidebar,
                      "show-previews", G_SETTINGS_BIND_GET);
  }

  GtkExpression *is_request = gtk_property_expression_new(GH_TYPE_CONVERSATION, NULL,
                                                          "is-request");
  list->accepted = GTK_FILTER(gtk_bool_filter_new(gtk_expression_ref(is_request)));
  gtk_bool_filter_set_invert(GTK_BOOL_FILTER(list->accepted), TRUE);
  list->requests = GTK_FILTER(gtk_bool_filter_new(is_request));
  list->accepted_search = search_filter(list);
  list->requests_search = search_filter(list);
  g_signal_connect_object(list->sidebar, "notify::search-text",
                          G_CALLBACK(on_search_text_changed), window, G_CONNECT_SWAPPED);
  list->visibility = GTK_MULTI_FILTER(gtk_every_filter_new());
  g_autoptr(GListModel) conversations = filtered(list, list->accepted, list->accepted_search);
  g_autoptr(GListModel) requests = filtered(list, list->requests, list->requests_search);

  GtkListItemFactory *rows = gtk_signal_list_item_factory_new();
  g_signal_connect(rows, "setup", G_CALLBACK(setup_row), list->sidebar);
  g_signal_connect(rows, "bind", G_CALLBACK(bind_row), list);
  g_signal_connect(rows, "unbind", G_CALLBACK(unbind_row), NULL);
  gtk_list_view_set_factory(gh_sidebar_page_get_list(list->sidebar), rows);
  g_object_unref(rows);

  list->listed = sectioned(conversations);
  list->sections = gtk_signal_list_item_factory_new();
  g_signal_connect(list->sections, "setup", G_CALLBACK(setup_section), NULL);
  g_signal_connect(list->sections, "bind", G_CALLBACK(bind_section), NULL);
  gh_sidebar_page_set_models(list->sidebar, list->listed, requests);
  g_signal_connect_object(list->listed, "items-changed", G_CALLBACK(on_listed_changed), window,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(list->sidebar, "notify::show-requests", G_CALLBACK(on_listed_changed),
                          window, G_CONNECT_SWAPPED);
  sync_sections(list);
  on_store_changed(window, 0, 0, g_list_model_get_n_items(G_LIST_MODEL(store)),
                   G_LIST_MODEL(store));
  g_signal_connect_object(store, "items-changed", G_CALLBACK(on_store_changed), window,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(store, "message-added", G_CALLBACK(on_message_added), window,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(list->sidebar, "notify::selected", G_CALLBACK(on_selected), window,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(window, "notify::is-active", G_CALLBACK(on_active_changed), window,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(gh_window_get_split(window), "notify::show-content",
                          G_CALLBACK(on_content_shown), window, G_CONNECT_SWAPPED);
  on_selected(window);
}

void
gh_conversation_list_set_member_count_func(GhWindow *window,
                                           GhConversationListMemberCount member_count,
                                           gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhConversationList *list = list_of(window);
  g_return_if_fail(list != NULL);
  if (list->member_count_destroy)
    list->member_count_destroy(list->member_count_data);
  list->member_count = member_count;
  list->member_count_data = user_data;
  list->member_count_destroy = destroy;
  update_title(list);
}

void
gh_conversation_list_set_visibility_filter(GhWindow *window, GtkFilter *filter)
{
  GhConversationList *list = list_of(window);
  if (!list)
    return;
  if (g_list_model_get_n_items(G_LIST_MODEL(list->visibility)))
    gtk_multi_filter_remove(list->visibility, 0);
  if (filter)
    gtk_multi_filter_append(list->visibility, g_object_ref(filter));
}

void
gh_conversation_list_refresh_title(GhWindow *window)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  GhConversationList *list = list_of(window);
  if (list)
    update_title(list);
}

GhRequestsView *
gh_conversation_list_get_requests_view(GhWindow *window)
{
  g_return_val_if_fail(GH_IS_WINDOW(window), NULL);
  GhConversationList *list = list_of(window);
  return list ? list->requests_view : NULL;
}
