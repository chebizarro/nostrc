#include "gh-buzz-search-ui.h"
#include "gh-buzz-thread-ui.h"
#include "gh-buzz-ui.h"
#include "gh-message-row.h"

#include <glib/gi18n.h>

#define SEARCH_DATA "gh-buzz-search"
#define MAX_JUMP_PAGES 64

typedef struct {
  GhBuzzWorkspace *workspace;
  GhNip29Room *room;
  GhConversation *conversation;
  GWeakRef window, view;
  GCancellable *request, *projection;
  GtkSearchEntry *entry;
  GtkWidget *progress, *results;
  GtkLabel *progress_text, *feedback;
  AdwStatusPage *status;
  GtkListBox *list;
  GhMessage *hit;
  gchar *thread_root;
  GHashTable *ancestors;
  guint jump_idle, pages;
  gboolean closed, tried_lookup, lookup_pending, paging;
} SearchPane;

typedef struct {
  GWeakRef dialog;
  GCancellable *request;
  gboolean checked_relay, projection;
} Pending;

static SearchPane *pane_of(AdwDialog *dialog) { return g_object_get_data(G_OBJECT(dialog), SEARCH_DATA); }

static Pending *
pending_new(AdwDialog *dialog)
{
  Pending *pending = g_new0(Pending, 1);
  g_weak_ref_init(&pending->dialog, dialog);
  pending->request = g_object_ref(pane_of(dialog)->request);
  return pending;
}

static AdwDialog *
pending_take_dialog(Pending *pending)
{
  AdwDialog *dialog = g_weak_ref_get(&pending->dialog);
  if (dialog) {
    SearchPane *pane = pane_of(dialog);
    if ((pending->projection ? pane->projection : pane->request) != pending->request)
      g_clear_object(&dialog);
  }
  g_object_unref(pending->request);
  g_weak_ref_clear(&pending->dialog);
  g_free(pending);
  return dialog;
}

static void
stop(SearchPane *pane)
{
  pane->paging = FALSE;
  g_clear_handle_id(&pane->jump_idle, g_source_remove);
  if (pane->request)
    g_cancellable_cancel(pane->request);
  g_clear_object(&pane->request);
  if (pane->projection)
    g_cancellable_cancel(pane->projection);
  g_clear_object(&pane->projection);
  g_clear_object(&pane->hit);
  g_clear_pointer(&pane->thread_root, g_free);
  g_clear_pointer(&pane->ancestors, g_hash_table_unref);
}

void
gh_buzz_search_ui_cancel(AdwDialog *dialog)
{
  SearchPane *pane = pane_of(dialog);
  if (pane) {
    pane->closed = TRUE;
    stop(pane);
  }
}

static void
pane_free(gpointer data)
{
  SearchPane *pane = data;
  stop(pane);
  g_weak_ref_clear(&pane->window);
  g_weak_ref_clear(&pane->view);
  g_object_unref(pane->workspace);
  g_object_unref(pane->room);
  g_object_unref(pane->conversation);
  g_free(pane);
}

static void
show_progress(SearchPane *pane, const gchar *description)
{
  gtk_label_set_text(pane->progress_text, description ? description : "");
  gtk_widget_set_visible(pane->progress, description != NULL);
  gtk_widget_set_sensitive(pane->results, description == NULL);
}

static void
show_status(SearchPane *pane, const gchar *title)
{
  adw_status_page_set_title(pane->status, title ? title : "");
  gtk_widget_set_visible(GTK_WIDGET(pane->status), title != NULL);
  gtk_widget_set_visible(pane->results, title == NULL);
}

static void
update_hit_text(GtkLabel *label, GhMessage *hit)
{
  const gchar *text = gh_message_get_content(hit);
  g_autofree gchar *snippet = g_utf8_substring(text, 0, MIN(g_utf8_strlen(text, -1), 240));
  gtk_label_set_text(label, *snippet ? snippet : _("Message"));
}

static void
projection_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GPtrArray) hits = gh_nip29_room_project_search_hits_finish(GH_NIP29_ROOM(source), result, NULL);
  g_autoptr(AdwDialog) dialog = pending_take_dialog(data);
  if (!dialog)
    return;
  SearchPane *pane = pane_of(dialog);
  g_clear_object(&pane->projection);
  for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(pane->list)), *next;
       row; row = next) {
    next = gtk_widget_get_next_sibling(row);
    GhMessage *hit = g_object_get_data(G_OBJECT(row), "hit");
    GhMessage *current = NULL;
    for (guint i = 0; hits && i < hits->len; i++) {
      GhMessage *candidate = hits->pdata[i];
      if (g_str_equal(gh_message_get_rumor_id(candidate), gh_message_get_rumor_id(hit))) {
        current = candidate;
        break;
      }
    }
    if (!current)
      gtk_list_box_remove(pane->list, row);
    else {
      update_hit_text(g_object_get_data(G_OBJECT(row), "snippet"), current);
      g_object_set_data_full(G_OBJECT(row), "hit", g_object_ref(current), g_object_unref);
    }
  }
  gtk_widget_set_visible(GTK_WIDGET(pane->list), TRUE);
}

static void
projection_changed(GhNip29Room *room, AdwDialog *dialog)
{
  SearchPane *pane = pane_of(dialog);
  if (pane->closed)
    return;
  g_autoptr(GPtrArray) hits = g_ptr_array_new();
  for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(pane->list)); row;
       row = gtk_widget_get_next_sibling(row))
    g_ptr_array_add(hits, g_object_get_data(G_OBJECT(row), "hit"));
  if (!hits->len)
    return;
  /* Do not expose stale snippets while a hide or deletion is being read. */
  gtk_widget_set_visible(GTK_WIDGET(pane->list), FALSE);
  if (pane->projection)
    g_cancellable_cancel(pane->projection);
  g_clear_object(&pane->projection);
  pane->projection = g_cancellable_new();
  Pending *pending = g_new0(Pending, 1);
  g_weak_ref_init(&pending->dialog, dialog);
  pending->request = g_object_ref(pane->projection);
  pending->projection = TRUE;
  gh_nip29_room_project_search_hits_async(room, hits, pane->projection, projection_ready, pending);
}

static void
search_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) hits = gh_buzz_workspace_search_finish(GH_BUZZ_WORKSPACE(source), result, &error);
  g_autoptr(AdwDialog) dialog = pending_take_dialog(data);
  if (!dialog)
    return;
  SearchPane *pane = pane_of(dialog);
  g_clear_object(&pane->request);
  show_progress(pane, NULL);
  if (!hits || !gh_buzz_workspace_can_search(pane->workspace, pane->room)) {
    show_status(pane, _("Channel Search Unavailable"));
    return;
  }
  for (guint i = 0; i < hits->len; i++) {
    GhMessage *hit = g_ptr_array_index(hits, i);
    GtkWidget *label = gtk_label_new(NULL);
    update_hit_text(GTK_LABEL(label), hit);
    gtk_label_set_xalign(GTK_LABEL(label), 0);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_lines(GTK_LABEL(label), 3);
    gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
    GtkWidget *child = label;
    if (gh_message_get_buzz_workflow_owner(hit)) {
      g_autofree gchar *sender = gh_message_row_sender_name(hit);
      GtkWidget *attribution = gtk_label_new(sender);
      gtk_label_set_xalign(GTK_LABEL(attribution), 0);
      gtk_label_set_ellipsize(GTK_LABEL(attribution), PANGO_ELLIPSIZE_END);
      gtk_widget_add_css_class(attribution, "caption");
      child = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
      gtk_box_append(GTK_BOX(child), attribution);
      gtk_box_append(GTK_BOX(child), label);
    }
    gtk_widget_set_margin_start(child, 12);
    gtk_widget_set_margin_end(child, 12);
    gtk_widget_set_margin_top(child, 9);
    gtk_widget_set_margin_bottom(child, 9);
    GtkWidget *row = gtk_list_box_row_new();
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), child);
    g_object_set_data(G_OBJECT(row), "snippet", label);
    g_object_set_data_full(G_OBJECT(row), "hit", g_object_ref(hit), g_object_unref);
    gtk_list_box_append(pane->list, row);
  }
  show_status(pane, gtk_widget_get_first_child(GTK_WIDGET(pane->list)) ? NULL : _("No Results"));
}

static void
submit(GtkSearchEntry *entry, AdwDialog *dialog)
{
  SearchPane *pane = pane_of(dialog);
  g_autofree gchar *query = g_strdup(gtk_editable_get_text(GTK_EDITABLE(entry)));
  if (pane->closed || !*g_strstrip(query))
    return;
  stop(pane);
  gtk_widget_set_visible(GTK_WIDGET(pane->list), TRUE);
  GtkWidget *row;
  while ((row = gtk_widget_get_first_child(GTK_WIDGET(pane->list))))
    gtk_list_box_remove(pane->list, row);
  gtk_label_set_text(pane->feedback, "");
  show_status(pane, NULL);
  show_progress(pane, _("Searching the relay…"));
  pane->request = g_cancellable_new();
  gh_buzz_workspace_search_async(pane->workspace, pane->room, query, pane->request,
                                search_done, pending_new(dialog));
}

static void
submit_clicked(AdwDialog *dialog)
{
  submit(pane_of(dialog)->entry, dialog);
}

static void
cancel_clicked(AdwDialog *dialog)
{
  SearchPane *pane = pane_of(dialog);
  gboolean jumping = pane->hit != NULL;
  stop(pane);
  show_progress(pane, NULL);
  if (!jumping)
    show_status(pane, _("Search Cancelled"));
  gtk_widget_grab_focus(GTK_WIDGET(pane->entry));
}

static void
unavailable(SearchPane *pane)
{
  stop(pane);
  show_progress(pane, NULL);
  gtk_label_set_text(pane->feedback, _("Message unavailable"));
}

static gboolean
open_thread_hit(AdwDialog *dialog, GPtrArray *rows)
{
  SearchPane *pane = pane_of(dialog);
  if (!gh_buzz_workspace_can_search(pane->workspace, pane->room))
    return FALSE;
  const gchar *id = gh_message_get_rumor_id(pane->hit);
  for (guint i = 0; rows && i < rows->len; i++) {
    if (g_str_equal(gh_message_get_rumor_id(g_ptr_array_index(rows, i)), id)) {
      g_autoptr(GhWindow) window = g_weak_ref_get(&pane->window);
      if (!window)
        return FALSE;
      AdwDialog *thread = gh_buzz_thread_ui_new(pane->room, pane->conversation, pane->thread_root,
                                                pane->workspace, GTK_WINDOW(window));
      gh_buzz_thread_ui_focus_message(thread, id);
      g_object_set_data(G_OBJECT(thread), "gh-workspace-thread-dialog", GINT_TO_POINTER(1));
      gh_buzz_ui_present_dialog(window, thread);
      return TRUE;
    }
  }
  return FALSE;
}

static void request_thread_rows(AdwDialog *dialog, gboolean checked_relay);

static void
thread_done(GObject *source, GAsyncResult *result, gpointer data)
{
  gh_nip29_room_load_thread_finish(GH_NIP29_ROOM(source), result, NULL);
  g_autoptr(AdwDialog) dialog = pending_take_dialog(data);
  if (dialog)
    request_thread_rows(dialog, TRUE);
}

static void
thread_rows_done(GObject *source, GAsyncResult *result, gpointer data)
{
  Pending *pending = data;
  gboolean checked_relay = pending->checked_relay;
  g_autoptr(GPtrArray) rows =
    gh_nip29_room_read_stored_thread_finish(GH_NIP29_ROOM(source), result, NULL, NULL);
  g_autoptr(AdwDialog) dialog = pending_take_dialog(pending);
  if (!dialog || open_thread_hit(dialog, rows))
    return;
  SearchPane *pane = pane_of(dialog);
  if (checked_relay || !gh_buzz_workspace_can_search(pane->workspace, pane->room))
    unavailable(pane);
  else
    gh_nip29_room_load_thread_async(pane->room, pane->thread_root, pane->request,
                                   thread_done, pending_new(dialog));
}

static void
request_thread_rows(AdwDialog *dialog, gboolean checked_relay)
{
  SearchPane *pane = pane_of(dialog);
  Pending *read = pending_new(dialog);
  read->checked_relay = checked_relay;
  gh_nip29_room_read_stored_thread_async(pane->room, pane->thread_root, FALSE, pane->request,
                                        thread_rows_done, read);
}

static void
jump_thread(AdwDialog *dialog)
{
  request_thread_rows(dialog, FALSE);
}

static void resolve_root(AdwDialog *dialog, GhMessage *message);

static void
ancestor_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_search_finish(GH_BUZZ_WORKSPACE(source), result, NULL);
  g_autoptr(AdwDialog) dialog = pending_take_dialog(data);
  if (!dialog)
    return;
  if (!rows) {
    unavailable(pane_of(dialog));
    return;
  }
  GhMessage *parent = rows->len ? g_ptr_array_index(rows, 0) : NULL;
  if (parent && gh_message_get_buzz_parent(parent))
    resolve_root(dialog, parent);
  else
    jump_thread(dialog); /* missing root: let the thread pane show its placeholder */
}

static void
stored_ancestor_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GPtrArray) rows =
    gh_nip29_room_read_stored_thread_finish(GH_NIP29_ROOM(source), result, NULL, NULL);
  g_autoptr(AdwDialog) dialog = pending_take_dialog(data);
  if (!dialog)
    return;
  SearchPane *pane = pane_of(dialog);
  GhMessage *parent = rows && rows->len ? g_ptr_array_index(rows, 0) : NULL;
  if (parent && gh_message_get_buzz_parent(parent))
    resolve_root(dialog, parent);
  else if (parent)
    jump_thread(dialog);
  else
    gh_buzz_workspace_lookup_search_message_async(pane->workspace, pane->room, pane->thread_root,
                                                 pane->request, ancestor_done, pending_new(dialog));
}

static void
resolve_root(AdwDialog *dialog, GhMessage *message)
{
  SearchPane *pane = pane_of(dialog);
  const gchar *root = gh_message_get_buzz_root(message);
  if (!root || g_hash_table_size(pane->ancestors) == 32 ||
      !g_hash_table_add(pane->ancestors, g_strdup(root))) {
    unavailable(pane);
    return;
  }
  g_free(pane->thread_root);
  pane->thread_root = g_strdup(root);
  if (g_strcmp0(root, gh_message_get_buzz_parent(message)) != 0) {
    jump_thread(dialog);
    return;
  }
  /* Parent-only links can name another reply, not the root. Resolve that
   * exact event in the same room, without admitting it from this lookup. */
  gh_nip29_room_read_stored_thread_async(pane->room, root, TRUE, pane->request,
                                        stored_ancestor_done, pending_new(dialog));
}

static gboolean jump_page(gpointer data);

static void
queue_jump(AdwDialog *dialog)
{
  SearchPane *pane = pane_of(dialog);
  if (pane->hit && !pane->jump_idle)
    pane->jump_idle = g_idle_add(jump_page, dialog);
}

static void
history_page(GhNip29Room *room, gboolean committed, AdwDialog *dialog)
{
  (void)room;
  SearchPane *pane = pane_of(dialog);
  if (!pane->hit || pane->thread_root || pane->lookup_pending)
    return;
  if (committed)
    queue_jump(dialog);
  else
    unavailable(pane);
}

static void
lookup_admitted(GObject *source, GAsyncResult *result, gpointer data)
{
  gboolean admitted = gh_nip29_room_admit_history_lookup_finish(GH_NIP29_ROOM(source), result, NULL);
  g_autoptr(AdwDialog) dialog = pending_take_dialog(data);
  if (!dialog)
    return;
  SearchPane *pane = pane_of(dialog);
  pane->lookup_pending = FALSE;
  if (admitted)
    queue_jump(dialog);
  else
    unavailable(pane);
}

static void
lookup_done(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_search_finish(GH_BUZZ_WORKSPACE(source), result, NULL);
  g_autoptr(AdwDialog) dialog = pending_take_dialog(data);
  if (!dialog)
    return;
  SearchPane *pane = pane_of(dialog);
  if (rows && rows->len) {
    gh_nip29_room_admit_history_lookup_async(pane->room, rows->pdata[0], pane->request,
                                           lookup_admitted, pending_new(dialog));
  } else {
    pane->lookup_pending = FALSE;
    unavailable(pane);
  }
}

static gboolean
jump_unavailable(SearchPane *pane)
{
  unavailable(pane);
  return G_SOURCE_REMOVE;
}

static gboolean
lookup_or_unavailable(AdwDialog *dialog)
{
  SearchPane *pane = pane_of(dialog);
  if (pane->tried_lookup)
    return jump_unavailable(pane);
  pane->tried_lookup = pane->lookup_pending = TRUE;
  gh_buzz_workspace_lookup_search_message_async(pane->workspace, pane->room,
    gh_message_get_rumor_id(pane->hit), pane->request, lookup_done, pending_new(dialog));
  return G_SOURCE_REMOVE;
}

static void
jump_page_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(AdwDialog) dialog = pending_take_dialog(data);
  gint loaded = gh_nip29_room_page_history_finish(GH_NIP29_ROOM(source), result, NULL);
  if (!dialog)
    return;
  SearchPane *pane = pane_of(dialog);
  pane->paging = FALSE;
  if (loaded < 0)
    jump_unavailable(pane);
  else if (loaded)
    queue_jump(dialog);
  else if (!gh_nip29_room_history_pending(pane->room))
    lookup_or_unavailable(dialog);
}

static gboolean
jump_page(gpointer data)
{
  AdwDialog *dialog = data;
  SearchPane *pane = pane_of(dialog);
  pane->jump_idle = 0;
  if (pane->paging)
    return G_SOURCE_REMOVE;
  g_autoptr(GhConversationView) view = g_weak_ref_get(&pane->view);
  if (!view || gh_conversation_view_get_conversation(view) != pane->conversation ||
      !gh_buzz_workspace_can_search(pane->workspace, pane->room))
    return jump_unavailable(pane);
  const gchar *id = gh_message_get_rumor_id(pane->hit);
  if (gh_message_get_buzz_parent(pane->hit)) {
    pane->ancestors = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    resolve_root(dialog, pane->hit);
    return G_SOURCE_REMOVE;
  }
  if (gh_nip29_room_get_buzz_forum(pane->room)) {
    pane->thread_root = g_strdup(id);
    jump_thread(dialog);
    return G_SOURCE_REMOVE;
  }
  if (gh_conversation_view_scroll_to_message(view, id)) {
    adw_dialog_close(dialog);
    return G_SOURCE_REMOVE;
  }
  if (gh_conversation_lookup_message(pane->conversation, id) || ++pane->pages > MAX_JUMP_PAGES)
    return jump_unavailable(pane);
  GListModel *messages = G_LIST_MODEL(pane->conversation);
  guint n = g_list_model_get_n_items(messages);
  g_autoptr(GhMessage) first = n ? g_list_model_get_item(messages, 0) : NULL;
  g_autoptr(GhMessage) last = n ? g_list_model_get_item(messages, n - 1) : NULL;
  gboolean newer = last && gh_message_compare(pane->hit, last) > 0 &&
    gh_conversation_get_has_newer(pane->conversation);
  if (!newer && gh_nip29_room_history_pending(pane->room))
    return G_SOURCE_REMOVE; /* resume on a page boundary, not on a timer */
  if (!newer && (!gh_conversation_get_has_older(pane->conversation) ||
      (first && gh_message_compare(pane->hit, first) >= 0)))
    return lookup_or_unavailable(dialog);
  pane->paging = TRUE;
  gh_nip29_room_page_history_async(pane->room, pane->conversation, newer, pane->request,
                                  jump_page_loaded, pending_new(dialog));
  return G_SOURCE_REMOVE;
}

static void
activate_hit(GtkListBox *list, GtkListBoxRow *row, AdwDialog *dialog)
{
  (void)list;
  SearchPane *pane = pane_of(dialog);
  if (pane->request || pane->projection || pane->closed)
    return;
  pane->hit = g_object_ref(g_object_get_data(G_OBJECT(row), "hit"));
  pane->request = g_cancellable_new();
  pane->pages = 0;
  pane->tried_lookup = pane->lookup_pending = FALSE;
  gtk_label_set_text(pane->feedback, "");
  show_progress(pane, _("Loading message history…"));
  queue_jump(dialog);
}

static void
focus_entry(AdwDialog *dialog)
{
  gtk_widget_grab_focus(GTK_WIDGET(pane_of(dialog)->entry));
}

AdwDialog *
gh_buzz_search_ui_new(GhWindow *window, GhBuzzWorkspace *workspace, GhNip29Room *room,
                     GhConversationView *view)
{
  AdwDialog *dialog = ADW_DIALOG(adw_dialog_new());
  adw_dialog_set_title(dialog, _("Search Channel"));
  adw_dialog_set_content_width(dialog, 440);
  adw_dialog_set_content_height(dialog, 480);
  SearchPane *pane = g_new0(SearchPane, 1);
  pane->workspace = g_object_ref(workspace);
  pane->room = g_object_ref(room);
  pane->conversation = g_object_ref(gh_conversation_view_get_conversation(view));
  g_weak_ref_init(&pane->window, window);
  g_weak_ref_init(&pane->view, view);
  g_object_set_data_full(G_OBJECT(dialog), SEARCH_DATA, pane, pane_free);
  AdwToolbarView *toolbar = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
  adw_toolbar_view_add_top_bar(toolbar, adw_header_bar_new());
  GtkSearchBar *bar = GTK_SEARCH_BAR(gtk_search_bar_new());
  GtkWidget *controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  pane->entry = GTK_SEARCH_ENTRY(gtk_search_entry_new());
  gtk_widget_set_name(GTK_WIDGET(pane->entry), "buzz_search_entry");
  gtk_widget_set_hexpand(GTK_WIDGET(pane->entry), TRUE);
  gtk_accessible_update_property(GTK_ACCESSIBLE(pane->entry), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Search Channel"), -1);
  gtk_box_append(GTK_BOX(controls), GTK_WIDGET(pane->entry));
  GtkWidget *submit_button = gtk_button_new_with_mnemonic(_("_Search"));
  gtk_box_append(GTK_BOX(controls), submit_button);
  gtk_search_bar_set_child(bar, controls);
  gtk_search_bar_connect_entry(bar, GTK_EDITABLE(pane->entry));
  gtk_search_bar_set_search_mode(bar, TRUE);
  adw_toolbar_view_add_top_bar(toolbar, GTK_WIDGET(bar));
  GtkWidget *content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
  GtkWidget *description = gtk_label_new(_("Search runs on the relay. Results may not reflect recent edits."));
  gtk_label_set_wrap(GTK_LABEL(description), TRUE);
  gtk_label_set_justify(GTK_LABEL(description), GTK_JUSTIFY_CENTER);
  gtk_widget_set_margin_start(description, 12);
  gtk_widget_set_margin_end(description, 12);
  gtk_widget_add_css_class(description, "dim-label");
  gtk_box_append(GTK_BOX(content), description);
  pane->progress = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  gtk_widget_set_halign(pane->progress, GTK_ALIGN_CENTER);
  GtkWidget *spinner = gtk_spinner_new();
  gtk_spinner_start(GTK_SPINNER(spinner));
  gtk_box_append(GTK_BOX(pane->progress), spinner);
  pane->progress_text = GTK_LABEL(gtk_label_new(NULL));
  gtk_box_append(GTK_BOX(pane->progress), GTK_WIDGET(pane->progress_text));
  GtkWidget *cancel = gtk_button_new_with_mnemonic(_("_Cancel"));
  gtk_box_append(GTK_BOX(pane->progress), cancel);
  gtk_box_append(GTK_BOX(content), pane->progress);
  pane->feedback = GTK_LABEL(gtk_label_new(NULL));
  gtk_box_append(GTK_BOX(content), GTK_WIDGET(pane->feedback));
  pane->status = ADW_STATUS_PAGE(adw_status_page_new());
  gtk_widget_add_css_class(GTK_WIDGET(pane->status), "compact");
  gtk_widget_set_vexpand(GTK_WIDGET(pane->status), TRUE);
  gtk_box_append(GTK_BOX(content), GTK_WIDGET(pane->status));
  pane->results = gtk_scrolled_window_new();
  gtk_widget_set_vexpand(pane->results, TRUE);
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(pane->results), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  pane->list = GTK_LIST_BOX(gtk_list_box_new());
  gtk_widget_set_name(GTK_WIDGET(pane->list), "buzz_search_results");
  gtk_list_box_set_selection_mode(pane->list, GTK_SELECTION_NONE);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(pane->results), GTK_WIDGET(pane->list));
  gtk_box_append(GTK_BOX(content), pane->results);
  adw_toolbar_view_set_content(toolbar, content);
  adw_dialog_set_child(dialog, GTK_WIDGET(toolbar));
  show_progress(pane, NULL);
  show_status(pane, _("Enter a Search Term"));
  g_signal_connect(pane->entry, "activate", G_CALLBACK(submit), dialog);
  g_signal_connect_swapped(pane->entry, "stop-search", G_CALLBACK(adw_dialog_close), dialog);
  g_signal_connect_swapped(submit_button, "clicked", G_CALLBACK(submit_clicked), dialog);
  g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(cancel_clicked), dialog);
  g_signal_connect(pane->list, "row-activated", G_CALLBACK(activate_hit), dialog);
  g_signal_connect_object(room, "buzz-projection-changed", G_CALLBACK(projection_changed), dialog, 0);
  g_signal_connect_object(room, "history-page", G_CALLBACK(history_page), dialog, 0);
  g_signal_connect_after(dialog, "map", G_CALLBACK(focus_entry), NULL);
  g_signal_connect(dialog, "closed", G_CALLBACK(gh_buzz_search_ui_cancel), NULL);
  return dialog;
}
