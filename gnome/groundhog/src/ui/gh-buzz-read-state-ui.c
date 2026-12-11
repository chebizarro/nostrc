#include "gh-buzz-read-state-ui.h"
#include "gh-store-buzz.h"

#include <glib/gi18n.h>

#define READ_ROW "buzz-read-row"

typedef struct {
  GhBuzzWorkspace *workspace;
  GhConversation *conversation;
  gchar *channel, *title;
  gulong state_handler, unread_handler;
} ReadRow;

static void
read_row_free(gpointer data)
{
  ReadRow *row = data;
  g_clear_signal_handler(&row->state_handler, row->workspace);
  g_clear_signal_handler(&row->unread_handler, row->conversation);
  g_object_unref(row->workspace);
  g_clear_object(&row->conversation);
  g_free(row->channel);
  g_free(row->title);
  g_free(row);
}

gboolean
gh_buzz_read_state_ui_is_displayed(GtkWidget *row, GtkWidget *viewport)
{
  graphene_rect_t bounds;
  if (!gtk_widget_get_mapped(row) || !gtk_widget_compute_bounds(row, viewport, &bounds))
    return FALSE;
  return bounds.size.height > 0 && bounds.origin.y < gtk_widget_get_height(viewport) &&
    bounds.origin.y + bounds.size.height > 0;
}

gchar *
gh_buzz_read_state_ui_summary(guint unread, guint64 mentions, gboolean thread_count)
{
  g_autofree gchar *unread_text = !unread ? NULL : thread_count
    ? g_strdup_printf(ngettext("%u unread thread", "%u unread threads", unread), unread)
    : g_strdup(_("Unread"));
  g_autofree gchar *mention_text = mentions ? g_strdup_printf(
    ngettext("%" G_GUINT64_FORMAT " mention", "%" G_GUINT64_FORMAT " mentions",
             (gulong)MIN(mentions, G_MAXULONG)), mentions) : NULL;
  if (unread_text && mention_text)
    return g_strdup_printf(_("%s · %s"), unread_text, mention_text);
  return g_strdup(unread_text ? unread_text : mention_text);
}

static void
update_row(GtkListItem *item)
{
  ReadRow *row = g_object_get_data(G_OBJECT(item), READ_ROW);
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(row->workspace, row->channel);
  const GhStoreBuzzReadRow *channel = rows && rows->len ? g_ptr_array_index(rows, 0) : NULL;
  g_autofree gchar *base = NULL, *threads = NULL;
  if (channel && !*channel->root_id) {
    base = gh_buzz_read_state_ui_summary(channel->unread != 0, channel->mentions, FALSE);
    guint unread = 0;
    guint64 mentions = 0;
    for (guint i = 1; i < rows->len; i++) {
      const GhStoreBuzzReadRow *thread = g_ptr_array_index(rows, i);
      unread += thread->unread != 0;
      mentions += MIN((guint64)thread->mentions, G_MAXUINT64 - mentions);
    }
    threads = gh_buzz_read_state_ui_summary(unread, mentions, TRUE);
  } else if (row->conversation) {
    guint local = gh_conversation_get_unread_count(row->conversation);
    if (local)
      base = g_strdup_printf(ngettext("%u unread message", "%u unread messages", local), local);
  }
  g_autofree gchar *text = base && threads ? g_strdup_printf(_("%s · %s · %s"), row->title, base, threads)
    : base || threads ? g_strdup_printf(_("%s · %s"), row->title, base ? base : threads)
    : g_strdup(row->title);
  gtk_label_set_text(GTK_LABEL(gtk_list_item_get_child(item)), text);
  gtk_widget_set_tooltip_text(gtk_list_item_get_child(item), text);
}

void
gh_buzz_read_state_ui_bind(GtkListItem *item, GhBuzzWorkspace *workspace, GhNip29Room *room,
                          const gchar *title)
{
  ReadRow *row = g_new0(ReadRow, 1);
  row->workspace = g_object_ref(workspace);
  row->conversation = gh_nip29_room_dup_buzz_conversation(room);
  row->channel = g_strdup(gh_nip29_room_get_group_id(room));
  row->title = g_strdup(title);
  g_object_set_data_full(G_OBJECT(item), READ_ROW, row, read_row_free);
  row->state_handler = g_signal_connect_swapped(workspace, "read-state-changed", G_CALLBACK(update_row), item);
  if (row->conversation)
    row->unread_handler = g_signal_connect_swapped(row->conversation, "notify::unread-count",
                                                  G_CALLBACK(update_row), item);
  update_row(item);
}

void
gh_buzz_read_state_ui_unbind(GtkListItem *item)
{
  g_object_set_data(G_OBJECT(item), READ_ROW, NULL);
  gtk_widget_set_tooltip_text(gtk_list_item_get_child(item), NULL);
}
