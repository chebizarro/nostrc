#include "gh-dialog-close.h"
#include "gh-buzz-dm-ui.h"
#include "gh-buzz-read-state-ui.h"

#include <glib/gi18n.h>

const gchar *
gh_buzz_dm_disclosure(void)
{
  return _("Not end-to-end encrypted. This workspace’s relay can read these messages.");
}

static GtkWidget *
label(const gchar *text)
{
  GtkWidget *widget = gtk_label_new(text);
  gtk_label_set_wrap(GTK_LABEL(widget), TRUE);
  gtk_label_set_xalign(GTK_LABEL(widget), 0);
  return widget;
}

static void
row_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  (void)data;
  GtkWidget *widget = label(NULL);
  gtk_label_set_wrap_mode(GTK_LABEL(widget), PANGO_WRAP_WORD_CHAR);
  gtk_widget_set_margin_start(widget, 12);
  gtk_widget_set_margin_end(widget, 12);
  gtk_widget_set_margin_top(widget, 8);
  gtk_widget_set_margin_bottom(widget, 8);
  gtk_list_item_set_child(item, widget);
}

static void
update_profile_row(GhBuzzWorkspace *workspace, GtkListItem *item)
{
  gpointer object = gtk_list_item_get_item(item);
  if (GH_IS_BUZZ_MEMBER(object)) {
    const gchar *key = gh_buzz_member_get_pubkey(object);
    g_autofree gchar *name = g_strdup_printf("%.12s…%.6s", key, key + 58);
    const gchar *resolved = gh_buzz_workspace_member_name(workspace, key);
    gtk_label_set_text(GTK_LABEL(gtk_list_item_get_child(item)), resolved ? resolved : name);
    gh_buzz_workspace_request_member_name(workspace, key);
    gtk_widget_set_tooltip_text(gtk_list_item_get_child(item), key);
  } else {
    g_autoptr(GhNip29Room) room = gh_buzz_channel_item_dup_room(object);
    if (room) {
      gh_buzz_workspace_request_dm_names(workspace, room);
      gh_buzz_read_state_ui_bind(item, workspace, room, gh_nip29_room_get_name(room));
    } else
      gtk_label_set_text(GTK_LABEL(gtk_list_item_get_child(item)), _("Direct Message"));
  }
}

static void
row_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  GhBuzzWorkspace *workspace = data;
  g_signal_connect_object(workspace, "member-names-changed", G_CALLBACK(update_profile_row), item, 0);
  update_profile_row(workspace, item);
}

static void
row_unbind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
  (void)factory;
  g_signal_handlers_disconnect_by_func(data, update_profile_row, item);
  gh_buzz_read_state_ui_unbind(item);
}

static GtkWidget *
new_list(GtkSelectionModel *model, GtkListView **view, const gchar *accessible_name, gint height,
         GhBuzzWorkspace *workspace)
{
  GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
  g_signal_connect(factory, "setup", G_CALLBACK(row_setup), NULL);
  g_signal_connect_object(factory, "bind", G_CALLBACK(row_bind), workspace, 0);
  g_signal_connect_object(factory, "unbind", G_CALLBACK(row_unbind), workspace, 0);
  *view = GTK_LIST_VIEW(gtk_list_view_new(model, factory));
  gtk_accessible_update_property(GTK_ACCESSIBLE(*view), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                 accessible_name, -1);
  GtkWidget *scrolled = gtk_scrolled_window_new();
  gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
  gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(scrolled), TRUE);
  gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(scrolled), height);
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scrolled), GTK_WIDGET(*view));
  return scrolled;
}

typedef struct {
  GhBuzzWorkspace *workspace;
  GWeakRef window;
  gchar *channel;
  GStrv excluded, peers;
  GtkSelectionModel *selection;
  GtkListView *view;
  GtkWidget *submit, *choice;
  GtkLabel *status;
  GCancellable *cancel;
  guint cap;
  gboolean hide, closed, choosing;
} Picker;

static Picker *picker_of(AdwDialog *dialog) { return g_object_get_data(G_OBJECT(dialog), "buzz-dm-picker"); }

static void
picker_free(gpointer data)
{
  Picker *p = data;
  if (p->cancel)
    g_cancellable_cancel(p->cancel);
  g_clear_object(&p->cancel);
  g_clear_object(&p->selection);
  g_clear_object(&p->workspace);
  g_weak_ref_clear(&p->window);
  g_strfreev(p->excluded);
  g_strfreev(p->peers);
  g_free(p->channel);
  g_free(p);
}

static gboolean
eligible(gpointer object, gpointer data)
{
  return !g_strv_contains((const gchar *const *)data, gh_buzz_member_get_pubkey(object));
}

static void
selection_changed(GtkSelectionModel *selection, guint pos, guint n_items, AdwDialog *dialog)
{
  (void)pos;
  (void)n_items;
  Picker *p = picker_of(dialog);
  g_autoptr(GtkBitset) bits = gtk_selection_model_get_selection(selection);
  guint64 n = gtk_bitset_get_size(bits);
  gtk_widget_set_sensitive(p->submit, !p->cancel && !p->choosing && n && n <= p->cap);
}

static void
picker_closed(AdwDialog *dialog)
{
  Picker *p = picker_of(dialog);
  p->closed = TRUE;
  if (p->cancel)
    g_cancellable_cancel(p->cancel);
}

static void
workspace_changed(GhBuzzWorkspace *workspace, GParamSpec *spec, AdwDialog *dialog)
{
  (void)spec;
  if (gh_buzz_workspace_get_state(workspace) != GH_BUZZ_READY)
    gh_dialog_force_close(dialog);
}

static void
command_done(GObject *source, GAsyncResult *result, gpointer data)
{
  GWeakRef *ref = data;
  g_autoptr(AdwDialog) dialog = g_weak_ref_get(ref);
  g_weak_ref_clear(ref);
  g_free(ref);
  g_autoptr(GhBuzzChannelItem) item = NULL;
  g_autoptr(GError) error = NULL;
  gboolean ok = gh_buzz_workspace_dm_finish(GH_BUZZ_WORKSPACE(source), result, &item, &error);
  if (!dialog || picker_of(dialog)->closed)
    return;
  Picker *p = picker_of(dialog);
  g_clear_object(&p->cancel);
  if (ok) {
    g_autoptr(GhWindow) window = g_weak_ref_get(&p->window);
    g_autoptr(GhNip29Room) room = item ? gh_buzz_channel_item_dup_room(item) : NULL;
    adw_dialog_close(dialog);
    if (window && room)
      gh_buzz_ui_open_room(window, GH_BUZZ_WORKSPACE(source), room);
    return;
  }
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK)) {
    p->choosing = TRUE;
    gtk_label_set_text(p->status, _("Should the new participant be able to read earlier messages?"));
    gtk_widget_set_sensitive(p->choice, TRUE);
    gtk_widget_set_visible(p->choice, TRUE);
    gtk_widget_grab_focus(gtk_widget_get_first_child(p->choice));
    return;
  }
  const gchar *message = p->hide ? _("Couldn’t confirm that the conversation was hidden") :
                                  _("Couldn’t confirm the conversation");
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED))
    message = _("The signer or workspace refused this request");
  else if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT))
    message = _("The workspace membership changed. Choose participants again.");
  gtk_label_set_text(p->status, message);
  p->choosing = FALSE;
  if (p->choice)
    gtk_widget_set_visible(p->choice, FALSE);
  if (p->view) {
    gtk_widget_set_sensitive(GTK_WIDGET(p->view), TRUE);
    selection_changed(p->selection, 0, 0, dialog);
  } else {
    gtk_widget_set_sensitive(p->submit, TRUE);
  }
}

static void
submit(AdwDialog *dialog, GhBuzzDmHistory history)
{
  Picker *p = picker_of(dialog);
  if (p->cancel)
    return;
  if (p->view) {
    gtk_widget_set_sensitive(GTK_WIDGET(p->view), FALSE);
    gtk_widget_set_sensitive(p->choice, FALSE);
  }
  gtk_widget_set_sensitive(p->submit, FALSE);
  gtk_label_set_text(p->status, p->hide ? _("Waiting for workspace visibility…") : _("Waiting for the workspace…"));
  p->cancel = g_cancellable_new();
  GWeakRef *ref = g_new0(GWeakRef, 1);
  g_weak_ref_init(ref, dialog);
  gh_buzz_workspace_dm_async(p->workspace, p->channel, (const gchar *const *)p->peers,
                            history, p->cancel, command_done, ref);
}

static void
picked(GtkButton *button, AdwDialog *dialog)
{
  (void)button;
  Picker *p = picker_of(dialog);
  if (!p->hide) {
    g_autoptr(GtkBitset) bits = gtk_selection_model_get_selection(p->selection);
    guint64 count = gtk_bitset_get_size(bits);
    if (!count || count > p->cap)
      return;
    g_clear_pointer(&p->peers, g_strfreev);
    p->peers = g_new0(gchar *, count + 1);
    GtkBitsetIter iter;
    guint pos, i = 0;
    for (gboolean ok = gtk_bitset_iter_init_first(&iter, bits, &pos); ok;
         ok = gtk_bitset_iter_next(&iter, &pos)) {
      g_autoptr(GhBuzzMember) member = g_list_model_get_item(G_LIST_MODEL(p->selection), pos);
      p->peers[i++] = g_strdup(gh_buzz_member_get_pubkey(member));
    }
  }
  submit(dialog, p->channel && !p->hide ? GH_BUZZ_DM_HISTORY_ASK : GH_BUZZ_DM_HISTORY_DEFAULT);
}

static void
history_clicked(GtkButton *button, AdwDialog *dialog)
{
  submit(dialog, g_object_get_data(G_OBJECT(button), "include-history") ?
         GH_BUZZ_DM_HISTORY_INCLUDE : GH_BUZZ_DM_HISTORY_DEFAULT);
}

static void
cancel_clicked(GtkButton *button, AdwDialog *dialog)
{
  (void)button;
  adw_dialog_close(dialog);
}

static void
show_picker(GhWindow *window, GhBuzzWorkspace *workspace, GhBuzzChannelItem *item, gboolean hide)
{
  g_auto(GStrv) keys = item ? gh_buzz_dm_dup_members(item) : NULL;
  if (!gh_buzz_workspace_get_dm_visibility_ready(workspace) ||
      (!hide && (!gh_buzz_workspace_get_roster_available(workspace) ||
                 (item && (!keys || g_strv_length(keys) >= 9)))) ||
      gh_buzz_workspace_get_state(workspace) != GH_BUZZ_READY)
    return;
  AdwDialog *dialog = adw_dialog_new();
  Picker *p = g_new0(Picker, 1);
  p->workspace = g_object_ref(workspace);
  g_weak_ref_init(&p->window, window);
  p->channel = item ? g_strdup(gh_buzz_channel_item_get_metadata(item)->id) : NULL;
  p->excluded = g_steal_pointer(&keys);
  p->hide = hide;
  p->cap = item ? 1 : 8;
  g_object_set_data_full(G_OBJECT(dialog), "buzz-dm-picker", p, picker_free);
  adw_dialog_set_title(dialog, hide ? _("Hide Direct Message") :
                       item ? _("Add a Participant") : _("New Direct Message"));
  adw_dialog_set_content_width(dialog, 380);
  if (!hide)
    adw_dialog_set_content_height(dialog, 430);
  AdwToolbarView *toolbar = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
  AdwHeaderBar *header = ADW_HEADER_BAR(adw_header_bar_new());
  adw_header_bar_set_show_start_title_buttons(header, FALSE);
  adw_header_bar_set_show_end_title_buttons(header, FALSE);
  GtkWidget *cancel = gtk_button_new_with_mnemonic(_("_Cancel"));
  adw_header_bar_pack_start(header, cancel);
  g_signal_connect(cancel, "clicked", G_CALLBACK(cancel_clicked), dialog);
  p->submit = gtk_button_new_with_mnemonic(hide ? _("_Hide") : item ? _("_Add") : _("_Open"));
  gtk_widget_set_name(p->submit, "buzz-dm-submit");
  gtk_widget_add_css_class(p->submit, "suggested-action");
  gtk_widget_set_sensitive(p->submit, hide);
  adw_header_bar_pack_end(header, p->submit);
  g_signal_connect(p->submit, "clicked", G_CALLBACK(picked), dialog);
  adw_toolbar_view_add_top_bar(toolbar, GTK_WIDGET(header));
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);
  gtk_widget_set_margin_top(box, 12);
  gtk_widget_set_margin_bottom(box, 12);
  GtkWidget *description = label(hide ?
    _("This hides the conversation from the workspace list without leaving it. To show it again, start a direct message with the same people.") :
    gh_buzz_dm_disclosure());
  if (!hide)
    gtk_widget_set_name(description, "buzz-dm-disclosure");
  gtk_box_append(GTK_BOX(box), description);
  if (!hide) {
    if (!p->excluded) {
      p->excluded = g_new0(gchar *, 2);
      p->excluded[0] = g_strdup(gh_buzz_workspace_get_account(workspace));
    }
    GtkCustomFilter *filter = gtk_custom_filter_new(eligible, g_strdupv(p->excluded), (GDestroyNotify)g_strfreev);
    GtkFilterListModel *choices = gtk_filter_list_model_new(g_object_ref(gh_buzz_workspace_get_roster(workspace)),
                                                              GTK_FILTER(filter));
    p->selection = item ? GTK_SELECTION_MODEL(gtk_single_selection_new(G_LIST_MODEL(choices))) :
                         GTK_SELECTION_MODEL(gtk_multi_selection_new(G_LIST_MODEL(choices)));
    if (item) {
      gtk_single_selection_set_autoselect(GTK_SINGLE_SELECTION(p->selection), FALSE);
      gtk_single_selection_set_can_unselect(GTK_SINGLE_SELECTION(p->selection), TRUE);
      gtk_selection_model_unselect_all(p->selection);
    } else {
      gtk_box_append(GTK_BOX(box), label(_("Select up to eight workspace members.")));
    }
    GtkWidget *scrolled = new_list(g_object_ref(p->selection), &p->view, _("Workspace Members"), 300, p->workspace);
    gtk_widget_set_name(GTK_WIDGET(p->view), "buzz-dm-roster");
    gtk_widget_add_css_class(GTK_WIDGET(p->view), "rich-list");
    gtk_widget_set_vexpand(scrolled, TRUE);
    gtk_box_append(GTK_BOX(box), scrolled);
    g_signal_connect_object(p->selection, "selection-changed", G_CALLBACK(selection_changed), dialog, 0);
    selection_changed(p->selection, 0, 0, dialog);
    p->choice = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *without = gtk_button_new_with_mnemonic(_("_Start Without History"));
    GtkWidget *include = gtk_button_new_with_mnemonic(_("_Share History"));
    g_object_set_data(G_OBJECT(include), "include-history", GINT_TO_POINTER(TRUE));
    g_signal_connect(without, "clicked", G_CALLBACK(history_clicked), dialog);
    g_signal_connect(include, "clicked", G_CALLBACK(history_clicked), dialog);
    gtk_box_append(GTK_BOX(p->choice), without);
    gtk_box_append(GTK_BOX(p->choice), include);
  }
  p->status = GTK_LABEL(label(NULL));
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(p->status));
  if (p->choice) {
    gtk_widget_set_visible(p->choice, FALSE);
    gtk_box_append(GTK_BOX(box), p->choice);
  }
  adw_toolbar_view_set_content(toolbar, box);
  adw_dialog_set_child(dialog, GTK_WIDGET(toolbar));
  adw_dialog_set_focus(dialog, hide ? cancel : GTK_WIDGET(p->view));
  g_signal_connect(dialog, "closed", G_CALLBACK(picker_closed), NULL);
  g_signal_connect_object(workspace, "notify::state", G_CALLBACK(workspace_changed), dialog, 0);
  gh_buzz_ui_present_dialog(window, dialog);
}

static void
info_response(AdwAlertDialog *dialog, const gchar *response, GhWindow *window)
{
  if (g_str_equal(response, "add") || g_str_equal(response, "hide"))
    show_picker(window, g_object_get_data(G_OBJECT(dialog), "workspace"),
                g_object_get_data(G_OBJECT(dialog), "dm"), g_str_equal(response, "hide"));
}

void
gh_buzz_dm_info(GhWindow *window, GhBuzzWorkspace *workspace, GhBuzzChannelItem *item, const gchar *title)
{
  AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(title, gh_buzz_dm_disclosure()));
  g_auto(GStrv) members = gh_buzz_dm_dup_members(item);
  adw_alert_dialog_add_response(dialog, "close", _("_Close"));
  adw_alert_dialog_set_close_response(dialog, "close");
  adw_alert_dialog_set_default_response(dialog, "close");
  if (members && g_strv_length(members) < 9 && gh_buzz_workspace_get_roster_available(workspace))
    adw_alert_dialog_add_response(dialog, "add", _("_Add a Participant…"));
  if (!gh_buzz_workspace_dm_is_hidden(workspace, gh_buzz_channel_item_get_metadata(item)->id))
    adw_alert_dialog_add_response(dialog, "hide", _("_Hide…"));
  g_object_set_data_full(G_OBJECT(dialog), "workspace", g_object_ref(workspace), g_object_unref);
  g_object_set_data_full(G_OBJECT(dialog), "dm", g_object_ref(item), g_object_unref);
  g_signal_connect_object(dialog, "response", G_CALLBACK(info_response), window, 0);
  gh_buzz_ui_present_dialog(window, ADW_DIALOG(dialog));
}

static void
new_dm(GtkButton *button, GhWindow *window)
{
  show_picker(window, g_object_get_data(G_OBJECT(button), "workspace"), NULL, FALSE);
}

static void
row_activated(GtkListView *view, guint position, GhWindow *window)
{
  GhBuzzWorkspace *workspace = g_object_get_data(G_OBJECT(view), "workspace");
  g_autoptr(GhBuzzChannelItem) item = g_list_model_get_item(gh_buzz_workspace_get_dms(workspace), position);
  g_autoptr(GhNip29Room) room = item ? gh_buzz_channel_item_dup_room(item) : NULL;
  if (room)
    gh_buzz_ui_open_room(window, workspace, room);
}

static void
dm_button_changed(GhBuzzWorkspace *workspace, GParamSpec *spec, GtkButton *button)
{
  (void)spec;
  gtk_widget_set_sensitive(GTK_WIDGET(button), gh_buzz_workspace_get_state(workspace) == GH_BUZZ_READY &&
    gh_buzz_workspace_get_dm_visibility_ready(workspace) && gh_buzz_workspace_get_roster_available(workspace));
}

GtkWidget *
gh_buzz_dm_section(GhWindow *window, GhBuzzWorkspace *workspace)
{
  GtkWidget *section = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
  gtk_widget_set_margin_start(section, 12);
  gtk_widget_set_margin_end(section, 12);
  gtk_widget_set_margin_bottom(section, 8);
  GtkWidget *title = label(_("Direct Messages"));
  gtk_widget_add_css_class(title, "heading");
  gtk_box_append(GTK_BOX(section), title);
  GtkWidget *privacy = label(gh_buzz_dm_disclosure());
  gtk_widget_set_name(privacy, "buzz-dm-disclosure");
  gtk_widget_add_css_class(privacy, "caption");
  gtk_box_append(GTK_BOX(section), privacy);
  GtkWidget *button = gtk_button_new_with_mnemonic(_("_New Direct Message…"));
  gtk_widget_set_name(button, "buzz-dm-new");
  gtk_widget_add_css_class(button, "flat");
  g_object_set_data_full(G_OBJECT(button), "workspace", g_object_ref(workspace), g_object_unref);
  g_signal_connect_object(button, "clicked", G_CALLBACK(new_dm), window, 0);
  g_signal_connect_object(workspace, "notify::state", G_CALLBACK(dm_button_changed), button, 0);
  g_signal_connect_object(workspace, "notify::roster-available", G_CALLBACK(dm_button_changed), button, 0);
  g_signal_connect_object(workspace, "notify::dm-visibility-ready", G_CALLBACK(dm_button_changed), button, 0);
  dm_button_changed(workspace, NULL, GTK_BUTTON(button));
  gtk_box_append(GTK_BOX(section), button);
  GtkListView *view;
  GtkNoSelection *model = gtk_no_selection_new(g_object_ref(gh_buzz_workspace_get_dms(workspace)));
  GtkWidget *scrolled = new_list(GTK_SELECTION_MODEL(model), &view, _("Direct Messages"), 96, workspace);
  gtk_widget_set_name(GTK_WIDGET(view), "buzz-dm-list");
  gtk_widget_add_css_class(GTK_WIDGET(view), "navigation-sidebar");
  gtk_list_view_set_single_click_activate(view, TRUE);
  g_object_set_data_full(G_OBJECT(view), "workspace", g_object_ref(workspace), g_object_unref);
  g_signal_connect_object(view, "activate", G_CALLBACK(row_activated), window, 0);
  gtk_box_append(GTK_BOX(section), scrolled);
  return section;
}
