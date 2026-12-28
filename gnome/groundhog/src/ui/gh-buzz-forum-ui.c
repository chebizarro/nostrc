#include "gh-buzz-forum-ui.h"
#include "gh-buzz-read-state-ui.h"
#include "gh-buzz-wire.h"
#include "gh-message-row.h"

#include <glib/gi18n.h>
#include <string.h>

#define FORUM_DATA "gh-buzz-forum"
#define VOTE_DATA "gh-buzz-forum-vote"

typedef struct {
  GhNip29Room *room;
  gchar *id;
  GtkWidget *up, *down, *actions;
  GtkLabel *summary, *feedback;
  GhNip29Op *pending;
} VoteControls;

static gboolean
writable(GhNip29Room *room)
{
  return gh_nip29_room_get_buzz_access(room) && !gh_nip29_room_get_buzz_read_only(room);
}

static void
vote_free(gpointer data)
{
  VoteControls *vote = data;
  g_clear_object(&vote->pending);
  g_object_unref(vote->room);
  g_free(vote->id);
  g_free(vote);
}

static void
vote_refresh(GtkWidget *box)
{
  VoteControls *vote = g_object_get_data(G_OBJECT(box), VOTE_DATA);
  gint64 tally = 0;
  gint own = 0;
  gboolean known = gh_nip29_room_forum_tally(vote->room, vote->id, &tally, &own);
  g_autofree gchar *summary = !known ? g_strdup(_("Score unavailable")) :
    g_strdup_printf(own > 0 ? _("Score: %" G_GINT64_FORMAT " · You voted up") :
                    own < 0 ? _("Score: %" G_GINT64_FORMAT " · You voted down") :
                              _("Score: %" G_GINT64_FORMAT), tally);
  gtk_label_set_text(vote->summary, summary);
  gboolean allowed = writable(vote->room);
  gtk_widget_set_sensitive(vote->up, known && allowed && !vote->pending && own != 1);
  gtk_widget_set_sensitive(vote->down, known && allowed && !vote->pending && own != -1);
  if (vote->actions)
    gtk_widget_set_visible(vote->actions, allowed);
}

static void
vote_changed(GhNip29Room *room, const gchar *id, GtkWidget *box)
{
  (void)room;
  VoteControls *vote = g_object_get_data(G_OBJECT(box), VOTE_DATA);
  if (g_str_equal(id, vote->id))
    vote_refresh(box);
}

static void
vote_result(GhNip29Op *op, GParamSpec *pspec, GtkWidget *box)
{
  (void)pspec;
  VoteControls *vote = g_object_get_data(G_OBJECT(box), VOTE_DATA);
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  gboolean final = gh_nip29_op_result_is_final(result);
  gboolean accepted = result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE;
  gtk_label_set_text(vote->feedback, final ? (accepted ? "" : _("Vote was not sent")) : _("Vote queued"));
  if (final)
    g_clear_object(&vote->pending);
  vote_refresh(box);
}

static void
vote_clicked(GtkButton *button, GtkWidget *box)
{
  VoteControls *vote = g_object_get_data(G_OBJECT(box), VOTE_DATA);
  if (vote->pending)
    return;
  vote->pending = gh_nip29_room_forum_vote(vote->room, vote->id, GTK_WIDGET(button) == vote->up ? 1 : -1, NULL);
  if (!vote->pending) {
    gtk_label_set_text(vote->feedback, _("Could not queue the vote"));
    return;
  }
  g_signal_connect_object(vote->pending, "notify::result", G_CALLBACK(vote_result), box, 0);
  vote_result(vote->pending, NULL, box);
}

static void
delete_response(AdwAlertDialog *dialog, const gchar *response, GtkWidget *box)
{
  (void)dialog;
  if (!g_str_equal(response, "delete"))
    return;
  VoteControls *vote = g_object_get_data(G_OBJECT(box), VOTE_DATA);
  g_autoptr(GhNip29Op) op = gh_nip29_room_forum_delete(vote->room, vote->id, NULL);
  gtk_label_set_text(vote->feedback, op ? _("Deletion requested") : _("Could not request deletion"));
}

static void
delete_clicked(GtkWidget *button, GtkWidget *box)
{
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(_("Delete this message?"),
    _("This requests deletion from the workspace relay.")));
  adw_alert_dialog_add_responses(dialog, "cancel", _("Cancel"), "delete", _("Delete"), NULL);
  adw_alert_dialog_set_response_appearance(dialog, "delete", ADW_RESPONSE_DESTRUCTIVE);
  adw_alert_dialog_set_default_response(dialog, "cancel");
  adw_alert_dialog_set_close_response(dialog, "cancel");
  g_signal_connect_object(dialog, "response", G_CALLBACK(delete_response), box, 0);
  adw_dialog_present(ADW_DIALOG(dialog), button);
}

GtkWidget *
gh_buzz_forum_ui_message_controls(GhNip29Room *room, GhMessage *message, gboolean actions)
{
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  VoteControls *vote = g_new0(VoteControls, 1);
  vote->room = g_object_ref(room);
  vote->id = g_strdup(gh_message_get_rumor_id(message));
  g_object_set_data_full(G_OBJECT(box), VOTE_DATA, vote, vote_free);
  vote->summary = GTK_LABEL(gtk_label_new(NULL));
  gtk_label_set_wrap(vote->summary, TRUE);
  gtk_label_set_xalign(vote->summary, 0);
  gtk_widget_add_css_class(GTK_WIDGET(vote->summary), "dim-label");
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(vote->summary));
  GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
  vote->up = gtk_button_new_with_label(_("Vote Up"));
  vote->down = gtk_button_new_with_label(_("Vote Down"));
  gtk_box_append(GTK_BOX(buttons), vote->up);
  gtk_box_append(GTK_BOX(buttons), vote->down);
  gtk_box_append(GTK_BOX(box), buttons);
  vote->feedback = GTK_LABEL(gtk_label_new(NULL));
  gtk_label_set_wrap(vote->feedback, TRUE);
  gtk_label_set_xalign(vote->feedback, 0);
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(vote->feedback));
  if (actions && gh_message_is_self(message)) {
    vote->actions = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    if (gh_message_can_buzz_edit(message)) {
      GtkWidget *edit = gtk_button_new_with_label(_("Edit…"));
      gtk_actionable_set_action_name(GTK_ACTIONABLE(edit), "win.buzz-edit");
      gtk_actionable_set_action_target(GTK_ACTIONABLE(edit), "(ss)", gh_nip29_room_get_room_id(room), vote->id);
      gtk_box_append(GTK_BOX(vote->actions), edit);
    }
    GtkWidget *remove = gtk_button_new_with_label(_("Delete…"));
    g_signal_connect_object(remove, "clicked", G_CALLBACK(delete_clicked), box, 0);
    gtk_box_append(GTK_BOX(vote->actions), remove);
    gtk_box_append(GTK_BOX(box), vote->actions);
  }
  g_signal_connect_object(vote->up, "clicked", G_CALLBACK(vote_clicked), box, 0);
  g_signal_connect_object(vote->down, "clicked", G_CALLBACK(vote_clicked), box, 0);
  g_signal_connect_object(room, "buzz-vote-changed", G_CALLBACK(vote_changed), box, 0);
  g_signal_connect_object(room, "notify::buzz-read-only", G_CALLBACK(vote_refresh), box, G_CONNECT_SWAPPED);
  vote_refresh(box);
  return box;
}

typedef struct {
  GhNip29Room *room;
  GhConversation *conversation;
  GtkWidget *viewport, *older, *create, *editor, *publish;
  GtkTextBuffer *draft;
  GtkLabel *status;
  GtkListBox *list;
  GhNip29Op *post;
  gboolean loading_local;
} ForumPage;

static ForumPage *page_of(GtkWidget *box) { return g_object_get_data(G_OBJECT(box), FORUM_DATA); }

static void
page_free(gpointer data)
{
  ForumPage *page = data;
  g_clear_object(&page->post);
  g_object_unref(page->room);
  g_object_unref(page->conversation);
  g_free(page);
}

static void
preview_changed(GhMessage *message, GParamSpec *pspec, GtkLabel *label)
{
  (void)pspec;
  const gchar *body = gh_message_get_content(message);
  g_autofree gchar *title = body ? g_strndup(body, strcspn(body, "\r\n")) : NULL;
  gtk_label_set_text(label, title && *title ? title : _("Untitled Post"));
}

static gboolean
is_top_level(gpointer item, gpointer data)
{
  (void)data;
  GhMessage *message = item;
  return gh_message_is_signed(message) && (gh_message_get_kind(message) == GH_BUZZ_KIND_FORUM_POST ||
                                          gh_message_get_kind(message) == 9);
}

static gint
newest_first(gconstpointer a, gconstpointer b, gpointer data)
{
  (void)data;
  return gh_message_compare((GhMessage *)b, (GhMessage *)a);
}

static GtkWidget *
make_row(gpointer item, gpointer data)
{
  GhMessage *message = item;
  ForumPage *page = data;
  gboolean post = gh_message_get_kind(message) == GH_BUZZ_KIND_FORUM_POST;
  GtkWidget *row = gtk_list_box_row_new();
  gtk_list_box_row_set_activatable(GTK_LIST_BOX_ROW(row), post);
  g_object_set_data_full(G_OBJECT(row), "message", g_object_ref(message), g_object_unref);
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);
  gtk_widget_set_margin_top(box, 8);
  gtk_widget_set_margin_bottom(box, 8);
  gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
  GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
  GtkLabel *title = GTK_LABEL(gtk_label_new(NULL));
  gtk_label_set_xalign(title, 0);
  gtk_widget_set_hexpand(GTK_WIDGET(title), TRUE);
  gtk_box_append(GTK_BOX(line), GTK_WIDGET(title));
  gtk_box_append(GTK_BOX(box), line);
  if (post) {
    gtk_label_set_ellipsize(title, PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(GTK_WIDGET(title), "heading");
    preview_changed(message, NULL, title);
    g_signal_connect_object(message, "notify::body", G_CALLBACK(preview_changed), title, 0);
    gtk_box_append(GTK_BOX(line), gtk_image_new_from_icon_name("go-next-symbolic"));
  } else {
    gtk_label_set_wrap(title, TRUE);
    gtk_label_set_wrap_mode(title, PANGO_WRAP_WORD_CHAR);
    g_object_bind_property(message, "body", title, "label", G_BINDING_SYNC_CREATE);
  }
  g_autofree gchar *author = g_strdup_printf("%.12s…", gh_message_get_sender(message));
  GtkWidget *sender = gtk_label_new(author);
  gtk_label_set_xalign(GTK_LABEL(sender), 0);
  gtk_widget_add_css_class(sender, "dim-label");
  gtk_box_append(GTK_BOX(box), sender);
  gtk_box_append(GTK_BOX(box), gh_message_row_new_buzz_attachments(message, "win.buzz-save-attachment"));
  if (post) {
    GtkWidget *count = gtk_label_new(NULL);
    gtk_label_set_xalign(GTK_LABEL(count), 0);
    g_object_set_data(G_OBJECT(row), "count", count);
    gtk_box_append(GTK_BOX(box), count);
    gtk_box_append(GTK_BOX(box), gh_buzz_forum_ui_message_controls(page->room, message, FALSE));
  }
  return row;
}

static void
refresh_counts(GtkWidget *box)
{
  ForumPage *page = page_of(box);
  GListModel *items = G_LIST_MODEL(page->conversation);
  g_autoptr(GHashTable) counts = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  for (guint i = 0, n = g_list_model_get_n_items(items); i < n; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(items, i);
    if (gh_message_get_kind(message) != GH_BUZZ_KIND_FORUM_COMMENT)
      continue;
    const gchar *id = gh_message_get_buzz_root(message);
    for (guint depth = 0; id && depth < 64; depth++) {
      GhMessage *root = gh_conversation_lookup_message(page->conversation, id);
      if (!root)
        break;
      if (gh_message_get_kind(root) == GH_BUZZ_KIND_FORUM_POST) {
        guint count = GPOINTER_TO_UINT(g_hash_table_lookup(counts, id));
        g_hash_table_replace(counts, g_strdup(id), GUINT_TO_POINTER(count + 1));
        break;
      }
      id = gh_message_get_buzz_parent(root);
    }
  }
  for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(page->list)); row;
       row = gtk_widget_get_next_sibling(row)) {
    GtkLabel *label = g_object_get_data(G_OBJECT(row), "count");
    GhMessage *message = g_object_get_data(G_OBJECT(row), "message");
    if (!label)
      continue;
    guint count = GPOINTER_TO_UINT(g_hash_table_lookup(counts, gh_message_get_rumor_id(message)));
    g_autofree gchar *text = g_strdup_printf(ngettext("%u loaded comment", "%u loaded comments", count), count);
    gtk_label_set_text(label, text);
  }
}

static void
refresh_page(GtkWidget *box)
{
  ForumPage *page = page_of(box);
  gtk_widget_set_visible(page->create, writable(page->room));
  gtk_widget_set_sensitive(page->older, gh_conversation_get_has_older(page->conversation) &&
                            !page->loading_local && !gh_nip29_room_history_pending(page->room));
  gtk_widget_set_sensitive(page->publish, writable(page->room) && !page->post &&
                            gtk_text_buffer_get_char_count(page->draft) > 0);
  if (!writable(page->room))
    gtk_widget_set_visible(page->editor, FALSE);
}

static void
history_done(GhNip29Room *room, gboolean committed, GtkWidget *box)
{
  (void)room;
  gtk_label_set_text(page_of(box)->status, committed ? "" : _("Could not load older posts"));
  refresh_page(box);
}

static void
older_loaded(GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *ref = data;
  g_autoptr(GtkWidget) box = g_weak_ref_get(ref);
  g_weak_ref_clear(ref);
  g_free(ref);
  gint loaded = gh_nip29_room_page_history_finish(GH_NIP29_ROOM(source), result, NULL);
  if (!box)
    return;
  ForumPage *page = page_of(box);
  page->loading_local = FALSE;
  gtk_label_set_text(page->status, loaded < 0 ? _("Could not load older posts") :
    gh_nip29_room_history_pending(page->room) ? _("Loading older posts…") : "");
  refresh_page(box);
}

static void
load_older(GtkWidget *box)
{
  ForumPage *page = page_of(box);
  if (page->loading_local || gh_nip29_room_history_pending(page->room))
    return;
  page->loading_local = TRUE;
  GWeakRef *ref = g_new0(GWeakRef, 1);
  g_weak_ref_init(ref, box);
  gtk_label_set_text(page->status, _("Loading older posts…"));
  gh_nip29_room_page_history_async(page->room, page->conversation, FALSE, NULL,
                                   older_loaded, ref);
  refresh_page(box);
}

static void
post_result(GhNip29Op *op, GParamSpec *pspec, GtkWidget *box)
{
  (void)pspec;
  ForumPage *page = page_of(box);
  GhNip29OpResult result = gh_nip29_op_get_result(op);
  gboolean final = gh_nip29_op_result_is_final(result);
  gboolean accepted = result == GH_NIP29_OP_ACCEPTED || result == GH_NIP29_OP_DUPLICATE;
  gtk_label_set_text(page->status, final ? (accepted ? _("Post sent") : _("Post was not sent")) : _("Post queued"));
  if (accepted) {
    gtk_text_buffer_set_text(page->draft, "", 0);
    gtk_widget_set_visible(page->editor, FALSE);
  }
  if (final)
    g_clear_object(&page->post);
  gtk_text_view_set_editable(GTK_TEXT_VIEW(g_object_get_data(G_OBJECT(page->editor), "text-view")), !page->post);
  refresh_page(box);
}

static void
publish_post(GtkWidget *box)
{
  ForumPage *page = page_of(box);
  if (!gtk_widget_get_sensitive(page->publish))
    return;
  GtkTextIter begin, end;
  gtk_text_buffer_get_bounds(page->draft, &begin, &end);
  g_autofree gchar *body = gtk_text_buffer_get_text(page->draft, &begin, &end, FALSE);
  page->post = gh_nip29_room_forum_post(page->room, body, NULL);
  if (!page->post) {
    gtk_label_set_text(page->status, _("Could not queue the post"));
    return;
  }
  g_signal_connect_object(page->post, "notify::result", G_CALLBACK(post_result), box, 0);
  post_result(page->post, NULL, box);
}

static void
compose_post(GtkWidget *box)
{
  ForumPage *page = page_of(box);
  gtk_widget_set_visible(page->editor, TRUE);
  gtk_widget_grab_focus(g_object_get_data(G_OBJECT(page->editor), "text-view"));
}

static void
cancel_compose(GtkWidget *box)
{
  ForumPage *page = page_of(box);
  gtk_widget_set_visible(page->editor, FALSE);
  gtk_widget_grab_focus(page->create);
}

static void
open_post(GtkListBox *list, GtkListBoxRow *row, GhWindow *window)
{
  (void)list;
  GhMessage *message = g_object_get_data(G_OBJECT(row), "message");
  if (!message || gh_message_get_kind(message) != GH_BUZZ_KIND_FORUM_POST)
    return;
  gtk_widget_activate_action(GTK_WIDGET(window), "win.buzz-thread", "(ss)",
                             gh_message_get_room_id(message), gh_message_get_rumor_id(message));
}

gboolean
gh_buzz_forum_ui_anchor_displayed(GtkWidget *box, const gchar *id)
{
  ForumPage *page = page_of(box);
  for (GtkWidget *row = gtk_widget_get_first_child(GTK_WIDGET(page->list)); row;
       row = gtk_widget_get_next_sibling(row)) {
    GhMessage *message = g_object_get_data(G_OBJECT(row), "message");
    if (message && g_str_equal(gh_message_get_rumor_id(message), id) &&
        gh_buzz_read_state_ui_is_displayed(row, page->viewport))
      return TRUE;
  }
  return FALSE;
}

GtkAdjustment *
gh_buzz_forum_ui_get_adjustment(GtkWidget *box)
{
  return gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(page_of(box)->viewport));
}

GtkWidget *
gh_buzz_forum_ui_new(GhWindow *window, GhBuzzWorkspace *workspace, GhNip29Room *room, GhConversation *conversation)
{
  (void)workspace;
  g_autoptr(GtkBuilder) builder = gtk_builder_new_from_resource("/org/nostr/Groundhog/ui/gh-buzz-forum-page.ui");
  GtkWidget *box = GTK_WIDGET(gtk_builder_get_object(builder, "forum_page"));
  ForumPage *page = g_new0(ForumPage, 1);
  page->room = g_object_ref(room);
  page->conversation = g_object_ref(conversation);
  g_object_set_data_full(G_OBJECT(box), FORUM_DATA, page, page_free);
  page->create = GTK_WIDGET(gtk_builder_get_object(builder, "new_post"));
  page->older = GTK_WIDGET(gtk_builder_get_object(builder, "older"));
  page->status = GTK_LABEL(gtk_builder_get_object(builder, "status"));
  page->editor = GTK_WIDGET(gtk_builder_get_object(builder, "editor"));
  GtkWidget *text = GTK_WIDGET(gtk_builder_get_object(builder, "draft"));
  gtk_accessible_update_property(GTK_ACCESSIBLE(text), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Post text"), -1);
  page->draft = gtk_text_view_get_buffer(GTK_TEXT_VIEW(text));
  g_object_set_data(G_OBJECT(page->editor), "text-view", text);
  GtkWidget *cancel = GTK_WIDGET(gtk_builder_get_object(builder, "cancel"));
  page->publish = GTK_WIDGET(gtk_builder_get_object(builder, "publish"));
  page->viewport = GTK_WIDGET(gtk_builder_get_object(builder, "viewport"));
  page->list = GTK_LIST_BOX(gtk_builder_get_object(builder, "post_list"));
  gtk_list_box_set_placeholder(page->list, GTK_WIDGET(gtk_builder_get_object(builder, "empty_state")));
  GtkFilterListModel *filtered = gtk_filter_list_model_new(g_object_ref(G_LIST_MODEL(conversation)),
    GTK_FILTER(gtk_custom_filter_new(is_top_level, NULL, NULL)));
  g_autoptr(GtkSortListModel) sorted = gtk_sort_list_model_new(G_LIST_MODEL(filtered),
    GTK_SORTER(gtk_custom_sorter_new(newest_first, NULL, NULL)));
  gtk_list_box_bind_model(page->list, G_LIST_MODEL(sorted), make_row, page, NULL);
  g_signal_connect_object(page->list, "row-activated", G_CALLBACK(open_post), window, 0);
  g_signal_connect_object(conversation, "items-changed", G_CALLBACK(refresh_counts), box, G_CONNECT_SWAPPED | G_CONNECT_AFTER);
  g_signal_connect_object(room, "notify::buzz-read-only", G_CALLBACK(refresh_page), box, G_CONNECT_SWAPPED);
  g_signal_connect_object(room, "history-page", G_CALLBACK(history_done), box, 0);
  g_signal_connect_object(conversation, "notify::has-older", G_CALLBACK(refresh_page), box, G_CONNECT_SWAPPED);
  g_signal_connect_object(page->draft, "changed", G_CALLBACK(refresh_page), box, G_CONNECT_SWAPPED);
  g_signal_connect_swapped(page->create, "clicked", G_CALLBACK(compose_post), box);
  g_signal_connect_swapped(page->older, "clicked", G_CALLBACK(load_older), box);
  g_signal_connect_swapped(cancel, "clicked", G_CALLBACK(cancel_compose), box);
  g_signal_connect_swapped(page->publish, "clicked", G_CALLBACK(publish_post), box);
  refresh_counts(box);
  refresh_page(box);
  return g_object_ref(box);
}
