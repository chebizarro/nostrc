#include "gh-buzz-presence-ui.h"
#include "gh-buzz-admin-ui.h"
#include "gh-buzz-admin.h"
#include <glib/gi18n.h>

#define WORKSPACE_KEY "buzz-presence-workspace"

typedef struct {
  GhBuzzWorkspace *workspace; /* page-owned */
  AdwSwitchRow *presence, *typing, *read_sync;
  GtkLabel *error;
  gboolean updating;
} Sharing;

static void
sharing_changed(AdwSwitchRow *row, GParamSpec *pspec, Sharing *s)
{
  (void)row;
  (void)pspec;
  if (s->updating)
    return;
  gboolean presence = adw_switch_row_get_active(s->presence);
  gboolean typing = adw_switch_row_get_active(s->typing);
  gboolean ok = gh_buzz_workspace_set_sharing(s->workspace, presence, typing, NULL);
  if (!ok) {
    s->updating = TRUE;
    gh_buzz_workspace_get_sharing(s->workspace, &presence, &typing);
    adw_switch_row_set_active(s->presence, presence);
    adw_switch_row_set_active(s->typing, typing);
    s->updating = FALSE;
  }
  gtk_widget_set_visible(GTK_WIDGET(s->error), !ok);
}

static void
read_sync_changed(AdwSwitchRow *row, GParamSpec *pspec, Sharing *s)
{
  (void)pspec;
  if (s->updating)
    return;
  gboolean ok = gh_buzz_workspace_set_read_sync(s->workspace, adw_switch_row_get_active(row), NULL);
  if (!ok) {
    s->updating = TRUE;
    adw_switch_row_set_active(row, gh_buzz_workspace_get_read_sync(s->workspace));
    s->updating = FALSE;
  }
  gtk_widget_set_visible(GTK_WIDGET(s->error), !ok);
}

static void
read_sync_status(GhBuzzWorkspace *workspace, AdwSwitchRow *row)
{
  gboolean supported = gh_buzz_workspace_read_sync_supported(workspace);
  gtk_widget_set_sensitive(GTK_WIDGET(row), supported);
  adw_action_row_set_subtitle(ADW_ACTION_ROW(row), supported
    ? _("Share your reading position with this workspace’s relay")
    : _("This relay does not sync read state"));
}

static GtkWidget *
info_content(AdwNavigationPage *page, GhBuzzWorkspace *workspace)
{
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
  gtk_widget_set_margin_top(box, 12);
  gtk_widget_set_margin_start(box, 12);
  gtk_widget_set_margin_end(box, 12);
  GtkWidget *clamp = adw_clamp_new();
  adw_clamp_set_child(ADW_CLAMP(clamp), box);
  AdwPreferencesGroup *group = ADW_PREFERENCES_GROUP(adw_preferences_group_new());
  adw_preferences_group_set_title(group, _("Privacy"));
  g_autoptr(GtkWidget) controls = gh_buzz_admin_ui_workspace_controls(workspace, FALSE);
  gtk_box_append(GTK_BOX(box), controls);
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(group));
  Sharing *s = g_new0(Sharing, 1);
  g_object_set_data_full(G_OBJECT(page), "buzz-sharing", s, g_free);
  s->workspace = workspace;
  s->presence = ADW_SWITCH_ROW(adw_switch_row_new());
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(s->presence), _("Share Presence"));
  adw_action_row_set_subtitle(ADW_ACTION_ROW(s->presence), _("Let the workspace know when you’re active"));
  adw_preferences_group_add(group, GTK_WIDGET(s->presence));
  s->typing = ADW_SWITCH_ROW(adw_switch_row_new());
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(s->typing), _("Share Typing"));
  adw_action_row_set_subtitle(ADW_ACTION_ROW(s->typing), _("Let people in a channel know when you’re typing"));
  adw_preferences_group_add(group, GTK_WIDGET(s->typing));
  s->read_sync = ADW_SWITCH_ROW(adw_switch_row_new());
  adw_preferences_row_set_title(ADW_PREFERENCES_ROW(s->read_sync), _("Sync Read State"));
  adw_switch_row_set_active(s->read_sync, gh_buzz_workspace_get_read_sync(workspace));
  read_sync_status(workspace, s->read_sync);
  adw_preferences_group_add(group, GTK_WIDGET(s->read_sync));
  g_signal_connect_object(workspace, "read-state-changed", G_CALLBACK(read_sync_status), s->read_sync, 0);
  g_signal_connect(s->read_sync, "notify::active", G_CALLBACK(read_sync_changed), s);
  s->error = GTK_LABEL(gtk_label_new(_("Could not save workspace privacy settings")));
  gtk_label_set_wrap(s->error, TRUE);
  gtk_widget_add_css_class(GTK_WIDGET(s->error), "error");
  gtk_widget_set_visible(GTK_WIDGET(s->error), FALSE);
  gtk_box_append(GTK_BOX(box), GTK_WIDGET(s->error));
  gboolean presence, typing;
  gh_buzz_workspace_get_sharing(workspace, &presence, &typing);
  adw_switch_row_set_active(s->presence, presence);
  adw_switch_row_set_active(s->typing, typing);
  g_signal_connect(s->presence, "notify::active", G_CALLBACK(sharing_changed), s);
  g_signal_connect(s->typing, "notify::active", G_CALLBACK(sharing_changed), s);
  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), clamp);
  return scroll;
}

static void
member_sync(GhBuzzWorkspace *workspace, GtkListItem *item)
{
  GhBuzzMember *member = gtk_list_item_get_item(item);
  if (!member)
    return;
  const gchar *key = gh_buzz_member_get_pubkey(member);
  const gchar *status = NULL;
  switch (gh_buzz_workspace_member_presence(workspace, key)) {
  case GH_BUZZ_MEMBER_ACTIVE: status = _("Active"); break;
  case GH_BUZZ_MEMBER_AWAY: status = _("Away"); break;
  case GH_BUZZ_MEMBER_OFFLINE: status = _("Offline"); break;
  case GH_BUZZ_MEMBER_UNKNOWN: break;
  }
  g_autofree gchar *name = g_strdup_printf("%.12s…", key);
  GtkWidget *row = gtk_list_item_get_child(item);
  GtkLabel *name_label = GTK_LABEL(gtk_widget_get_first_child(row));
  GtkWidget *manage = gtk_widget_get_last_child(row);
  GtkLabel *status_label = GTK_LABEL(gtk_widget_get_prev_sibling(manage));
  const gchar *role = gh_buzz_member_get_role(member);
  const gchar *role_label = g_str_equal(role, "owner") ? _("Owner") :
    g_str_equal(role, "admin") ? _("Admin") : _("Member");
  g_autofree gchar *detail = status ? g_strdup_printf(_("%s · %s"), role_label, status) : g_strdup(role_label);
  gtk_label_set_text(name_label, name);
  gtk_widget_set_tooltip_text(GTK_WIDGET(name_label), key);
  gtk_label_set_text(status_label, detail);
  gtk_widget_set_visible(manage, gh_buzz_admin_can_manage_workspace(workspace));
}

static void
manage_clicked(GtkButton *button, GtkListItem *item)
{
  GhBuzzMember *member = gtk_list_item_get_item(item);
  GtkWidget *controls = g_object_get_data(G_OBJECT(button), "workspace-controls");
  if (member)
    gh_buzz_admin_ui_workspace_member(controls, gh_buzz_member_get_pubkey(member));
}

static void
member_authority(GhBuzzWorkspace *workspace, GParamSpec *pspec, GtkListItem *item)
{
  (void)pspec;
  member_sync(workspace, item);
}

static void
member_setup(GtkSignalListItemFactory *factory, GtkListItem *item, GtkWidget *controls)
{
  (void)factory;
  GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
  gtk_widget_set_margin_start(row, 12);
  gtk_widget_set_margin_end(row, 12);
  gtk_widget_set_margin_top(row, 8);
  gtk_widget_set_margin_bottom(row, 8);
  GtkWidget *name = gtk_label_new(NULL);
  gtk_widget_set_hexpand(name, TRUE);
  gtk_label_set_xalign(GTK_LABEL(name), 0);
  gtk_box_append(GTK_BOX(row), name);
  GtkWidget *status = gtk_label_new(NULL);
  gtk_widget_add_css_class(status, "dim-label");
  gtk_box_append(GTK_BOX(row), status);
  GtkWidget *manage = gtk_button_new_with_label(_("Manage…"));
  gtk_widget_set_valign(manage, GTK_ALIGN_CENTER);
  g_object_set_data_full(G_OBJECT(manage), "workspace-controls", g_object_ref(controls), g_object_unref);
  g_signal_connect_object(manage, "clicked", G_CALLBACK(manage_clicked), item, 0);
  gtk_box_append(GTK_BOX(row), manage);
  gtk_list_item_set_activatable(item, FALSE);
  gtk_list_item_set_child(item, row);
}

static void
member_bind(GtkSignalListItemFactory *factory, GtkListItem *item, GhBuzzWorkspace *workspace)
{
  (void)factory;
  g_signal_connect_object(workspace, "ephemeral-changed", G_CALLBACK(member_sync), item, 0);
  g_signal_connect_object(workspace, "notify::state", G_CALLBACK(member_authority), item, 0);
  g_signal_connect_object(workspace, "notify::roster-available", G_CALLBACK(member_authority), item, 0);
  member_sync(workspace, item);
}

static void
member_unbind(GtkSignalListItemFactory *factory, GtkListItem *item, GhBuzzWorkspace *workspace)
{
  (void)factory;
  g_signal_handlers_disconnect_by_func(workspace, member_sync, item);
  g_signal_handlers_disconnect_by_func(workspace, member_authority, item);
}

static void
availability(GhBuzzWorkspace *workspace, AdwBanner *banner)
{
  adw_banner_set_revealed(banner, !gh_buzz_workspace_presence_available(workspace));
}

static void
roster_availability(GhBuzzWorkspace *workspace, GParamSpec *pspec, GtkStack *stack)
{
  (void)pspec;
  gtk_stack_set_visible_child_name(stack,
    gh_buzz_workspace_get_roster_available(workspace) ? "roster" : "unavailable");
}

static GtkWidget *
roster_content(GhBuzzWorkspace *workspace)
{
  GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
  g_autoptr(GtkWidget) controls = gh_buzz_admin_ui_workspace_controls(workspace, TRUE);
  gtk_box_append(GTK_BOX(box), controls);
  GtkWidget *banner = adw_banner_new(_("Presence unavailable"));
  gtk_box_append(GTK_BOX(box), banner);
  availability(workspace, ADW_BANNER(banner));
  g_signal_connect_object(workspace, "ephemeral-changed", G_CALLBACK(availability), banner, 0);
  GtkWidget *stack = gtk_stack_new();
  gtk_widget_set_vexpand(stack, TRUE);
  gtk_box_append(GTK_BOX(box), stack);
  GtkWidget *unavailable = adw_status_page_new();
  adw_status_page_set_title(ADW_STATUS_PAGE(unavailable), _("Members Unavailable"));
  gtk_stack_add_named(GTK_STACK(stack), unavailable, "unavailable");
  GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
  g_signal_connect_object(factory, "setup", G_CALLBACK(member_setup), controls, 0);
  g_signal_connect_object(factory, "bind", G_CALLBACK(member_bind), workspace, 0);
  g_signal_connect_object(factory, "unbind", G_CALLBACK(member_unbind), workspace, 0);
  GtkSelectionModel *model = GTK_SELECTION_MODEL(gtk_no_selection_new(
    g_object_ref(gh_buzz_workspace_get_roster(workspace))));
  GtkWidget *list = gtk_list_view_new(model, factory);
  GtkWidget *scroll = gtk_scrolled_window_new();
  gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
  gtk_stack_add_named(GTK_STACK(stack), scroll, "roster");
  roster_availability(workspace, NULL, GTK_STACK(stack));
  g_signal_connect_object(workspace, "notify::roster-available", G_CALLBACK(roster_availability), stack, 0);
  return box;
}

AdwNavigationPage *
gh_buzz_presence_ui_page(GhBuzzWorkspace *workspace, gboolean members)
{
  AdwToolbarView *view = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
  adw_toolbar_view_add_top_bar(view, adw_header_bar_new());
  AdwNavigationPage *page = adw_navigation_page_new(GTK_WIDGET(view), members ? _("Workspace Members") : _("Workspace Info"));
  adw_navigation_page_set_tag(page, members ? "workspace-members" : "workspace-info");
  g_object_set_data_full(G_OBJECT(page), WORKSPACE_KEY, g_object_ref(workspace), g_object_unref);
  adw_toolbar_view_set_content(view, members ? roster_content(workspace) : info_content(page, workspace));
  return page;
}

GhBuzzWorkspace *
gh_buzz_presence_ui_page_workspace(AdwNavigationPage *page)
{
  return page ? g_object_get_data(G_OBJECT(page), WORKSPACE_KEY) : NULL;
}
