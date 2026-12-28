/* Included by the NIP-29 integration driver: real account controller, mock
 * signer on a private bus, encrypted store and loopback Buzz relay double. */
#include <sqlite3.h>
#include "gh-buzz-ui.h"
#include "gh-conversation-list.h"
#include "gh-conversation-view.h"
#include "gh-group-ui.h"
#include "gh-message-row.h"
#include "gh-reaction-picker.h"
#include "../ui/send-stack.h"
#include "../ui/gh-test-active.h"

void groundhog_register_resource(void);

/* Advance only on main-context work; the deadline can only fail the test. */
#define UI_WAIT(condition) G_STMT_START {                          \
  gboolean expired = FALSE;                                       \
  guint watchdog = g_timeout_add_seconds(10, gh_test_deadline_hit, &expired); \
  while (!(condition) && !expired)                                \
    g_main_context_iteration(NULL, TRUE);                         \
  if (!expired)                                                   \
    g_source_remove(watchdog);                                    \
  g_assert_true(condition);                                       \
} G_STMT_END

static GtkWidget *
buzz_widget(GtkWidget *root, const gchar *id)
{
  const gchar *candidate = GTK_IS_BUILDABLE(root) ?
    gtk_buildable_get_buildable_id(GTK_BUILDABLE(root)) : NULL;
  if (g_strcmp0(candidate, id) == 0 || g_strcmp0(gtk_widget_get_name(root), id) == 0)
    return root;
  for (GtkWidget *c = gtk_widget_get_first_child(root); c; c = gtk_widget_get_next_sibling(c)) {
    GtkWidget *found = buzz_widget(c, id);
    if (found)
      return found;
  }
  return NULL;
}

static AdwDialog *
buzz_dialog(GhWindow *window)
{
  AdwApplicationWindow *host = ADW_APPLICATION_WINDOW(window);
  AdwDialog *visible = adw_application_window_get_visible_dialog(host);
  g_assert_nonnull(visible);
  g_autoptr(AdwDialog) dialog = g_object_ref(visible);
  /* libadwaita 1.5 registers the dialog before its sheet maps the content.
   * Do not drive controls until a user could interact with the dialog. */
  UI_WAIT(gtk_widget_get_mapped(adw_dialog_get_child(dialog)));
  g_assert_true(adw_application_window_get_visible_dialog(host) == dialog);
  return visible;
}

static GtkButton *
response_button(GtkWidget *widget, const gchar *label)
{
  if (GTK_IS_BUTTON(widget) && g_strcmp0(gtk_button_get_label(GTK_BUTTON(widget)), label) == 0)
    return GTK_BUTTON(widget);
  for (GtkWidget *c = gtk_widget_get_first_child(widget); c; c = gtk_widget_get_next_sibling(c)) {
    GtkButton *button = response_button(c, label);
    if (button)
      return button;
  }
  return NULL;
}

static void
click_response(GhWindow *window, const gchar *label)
{
  GtkButton *button = response_button(GTK_WIDGET(buzz_dialog(window)), label);
  g_assert_nonnull(button);
  g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(button)));
  /* Emitting clicked alone skips the focus change of a real button press. */
  g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(button)));
  g_signal_emit_by_name(button, "clicked");
}

static void
assert_status(AdwNavigationPage *page, const gchar *title)
{
  AdwBanner *banner = ADW_BANNER(buzz_widget(GTK_WIDGET(page), "workspace_status"));
  g_assert_true(adw_banner_get_revealed(banner));
  g_assert_cmpstr(adw_banner_get_title(banner), ==, title);
}

static gboolean
read_mentions_are(GhBuzzWorkspace *workspace, gint64 mentions)
{
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(workspace, BUZZ_CHAN);
  return rows && rows->len && ((GhStoreBuzzReadRow *)g_ptr_array_index(rows, 0))->mentions == mentions;
}

static gboolean
workflow_read_applied(GhBuzzWorkspace *workspace, const gchar *id)
{
  g_autoptr(GPtrArray) rows = gh_buzz_workspace_read_rows(workspace, BUZZ_CHAN);
  const GhStoreBuzzReadRow *row = rows && rows->len ? g_ptr_array_index(rows, 0) : NULL;
  return row && !*row->root_id && !row->unread && !row->mentions &&
    g_strcmp0(row->read_through_id, id) == 0;
}

static gboolean
has_label(GtkWidget *root, const gchar *text)
{
  if (GTK_IS_LABEL(root) && !g_strcmp0(gtk_label_get_text(GTK_LABEL(root)), text))
    return TRUE;
  for (GtkWidget *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child))
    if (has_label(child, text))
      return TRUE;
  return FALSE;
}

static AdwSwitchRow *
workspace_switch(GtkWidget *root, const gchar *title)
{
  if (ADW_IS_SWITCH_ROW(root) &&
      !g_strcmp0(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(root)), title))
    return ADW_SWITCH_ROW(root);
  for (GtkWidget *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child)) {
    AdwSwitchRow *row = workspace_switch(child, title);
    if (row)
      return row;
  }
  return NULL;
}

static void
composer_pulse(GhComposer *composer, guint *count)
{
  (void)composer;
  (*count)++;
}

static GhNip29Service *
buzz_ui_nip29(gpointer data)
{
  return GH_NIP29_SERVICE(gh_app_outbox_get_nip29_service(data));
}

static void
buzz_ui_react(GhConversation *conversation, GhMessage *message, const gchar *emoji,
              gboolean add, GPtrArray *tags, gpointer data)
{
  GhAppOutbox *sender = data;
  g_assert_true(add);
  GhNip29Service *service = buzz_ui_nip29(sender);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup_room(service,
    gh_conversation_get_room_id(conversation));
  g_autofree gchar *kind = g_strdup_printf("%d", gh_message_get_kind(message));
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) op = gh_nip29_service_send_reaction_with_tags(service, room,
    gh_message_get_rumor_id(message), gh_message_get_sender(message), kind, emoji,
    gh_app_outbox_get_reactions(sender), tags, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
}

static gboolean
buzz_ui_delete(GhConversation *conversation, GhMessage *message, gboolean everyone,
               gpointer data, GError **error)
{
  return gh_app_outbox_delete_group_message(data, conversation, message, everyone, error);
}

static GtkWidget *
buzz_widget_of_type(GtkWidget *root, GType type, GhMessage *message)
{
  if (G_TYPE_CHECK_INSTANCE_TYPE(root, type) &&
      (!message || gh_message_row_get_message(GH_MESSAGE_ROW(root)) == message))
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child)) {
    GtkWidget *found = buzz_widget_of_type(child, type, message);
    if (found)
      return found;
  }
  return NULL;
}

static GtkPopoverMenu *
buzz_open_message_menu(GhConversationView *view, GhMessage *message)
{
  GtkWidget *row = NULL;
  UI_WAIT((row = buzz_widget_of_type(GTK_WIDGET(view), GH_TYPE_MESSAGE_ROW, message)) &&
          gtk_widget_get_mapped(row));
  g_assert_true(gh_message_row_popup_menu(GH_MESSAGE_ROW(row), -1, -1));
  GtkPopover *menu = gh_message_row_get_menu(GH_MESSAGE_ROW(row));
  UI_WAIT(gtk_widget_get_mapped(GTK_WIDGET(menu)));
  gtk_test_widget_wait_for_draw(GTK_WIDGET(menu));
  return GTK_POPOVER_MENU(menu);
}

static gboolean
buzz_menu_item(GMenuModel *model, const gchar *label, gchar **action, GVariant **target)
{
  for (gint i = 0; i < g_menu_model_get_n_items(model); i++) {
    g_autoptr(GMenuModel) section = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
    if (section && buzz_menu_item(section, label, action, target))
      return TRUE;
    g_autofree gchar *name = NULL;
    if (!g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_LABEL, "s", &name) ||
        g_strcmp0(name, label) != 0)
      continue;
    if (action)
      g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_ACTION, "s", action);
    if (target)
      *target = g_menu_model_get_item_attribute_value(model, i, G_MENU_ATTRIBUTE_TARGET, NULL);
    return TRUE;
  }
  return FALSE;
}

static void
buzz_close_message_menu(GtkPopoverMenu *menu)
{
  gtk_popover_popdown(GTK_POPOVER(menu));
  UI_WAIT(!gtk_widget_get_mapped(GTK_WIDGET(menu)));
}

static void
buzz_choose_message_menu(GtkPopoverMenu *menu, const gchar *label)
{
  g_autofree gchar *action = NULL;
  g_autoptr(GVariant) target = NULL;
  g_assert_true(buzz_menu_item(gtk_popover_menu_get_menu_model(menu), label, &action, &target));
  g_assert_nonnull(action);
  buzz_close_message_menu(menu);
  g_assert_true(gtk_widget_activate_action_variant(GTK_WIDGET(menu), action, target));
}

static void
buzz_confirm_delete(GhWindow *window, GhConversationView *view, GhMessage *message)
{
  buzz_choose_message_menu(buzz_open_message_menu(view, message), "Delete for _Everyone…");
  g_assert_cmpstr(adw_alert_dialog_get_heading(ADW_ALERT_DIALOG(buzz_dialog(window))), ==,
                  "Delete for Everyone?");
  click_response(window, "_Delete for Everyone");
}

/* Stop holding the write, and send the OK separately from the live EVENT. */
static NostrEvent *
buzz_ack_write(Nip29Relay *relay)
{
  NostrEvent *event = g_steal_pointer(&relay->held_write);
  g_assert_nonnull(event);
  nip29_ok(relay, relay->held_write_connection, event, TRUE, "");
  g_clear_object(&relay->held_write_connection);
  relay->hold_write_kind = 0;
  return event;
}

static int
deny_owner_hydration(void *data, int action, const char *table, const char *column,
                     const char *db, const char *trigger)
{
  (void)db; (void)trigger;
  if (action == SQLITE_READ && g_strcmp0(table, "messages") == 0 &&
      g_strcmp0(column, "raw_json") == 0) {
    ++*(guint *)data;
    return SQLITE_DENY;
  }
  return SQLITE_OK;
}

static void
test_buzz_ui(void)
{
  groundhog_register_resource();
  g_autoptr(GtkCssProvider) css = gtk_css_provider_new();
  gtk_css_provider_load_from_resource(css, "/org/nostr/Groundhog/style.css");
  gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  BuzzFixture f = {0};
  SendStack stack = {0};
  const gchar *discovery[] = { NULL };
  gh_test_signer_up(&shared_bus, &f.core.mock);
  stack_keys_init();
  send_stack_init(&stack, KEY_ALICE, shared_bus.client, discovery);
  stack.clock = gh_clock_new_fake(g_get_real_time());
  g_settings_set_boolean(stack.settings, "allow-local-network", TRUE);
  f.network = gh_net_session_new(stack.settings);
  gh_relay_net_install(f.network);
  send_stack_up(&stack);
  g_assert_cmpint(gh_account_store_get_state(stack.store), ==, GH_ACCOUNT_STORE_OPEN);
  f.core.settings = stack.settings;
  f.core.clock = stack.clock;
  f.core.store = gh_account_store_get_store(stack.store);
  f.core.model = stack.model;
  f.core.service = buzz_ui_nip29(stack.sender);
  f.service = GH_BUZZ_SERVICE(gh_app_outbox_get_buzz_service(stack.sender));
  g_assert_nonnull(f.service);
  buzz_relay_init(&f.relay);
  f.relay.buzz_read_v1 = TRUE;
  f.relay.buzz_read_sidebar = read_rows;
  f.relay.buzz_search = TRUE;
  f.relay.buzz_policy = "{\"policy\":{\"terms_markdown\":\"**Terms**\",\"privacy_markdown\":\"Privacy\","
                        "\"age_attestation_required\":true,\"version\":\"w3\"}}";
  f.relay.buzz_require_receipt = TRUE;
  f.relay.buzz_hold_claim = TRUE;
  f.relay.buzz_edits = TRUE;
  g_object_set_data(G_OBJECT(f.relay.server), BUZZ_CHAN, "workflow");
  Nip29TestGroup *chat = nip29_add_group(&f.relay, BUZZ_CHAN, "Main");
  nip29_set_member(&f.relay, chat, hex_bob, NULL);
  nip29_store(&f.relay, buzz_thread_event(40002, nip29_now(&f.relay), BUZZ_CHAN,
    "{\"content\":\"<b>Workspace history</b>\"}", NULL, NULL, NULL));
  const gchar *roster[] = {hex_alice, hex_bob, hex_carol, NULL};
  buzz_dm_roster(&f.relay, roster);
  f.relay.buzz_dm_open_id = BUZZ_DM;
  f.relay.buzz_dm_moved_id = BUZZ_MOVED;

  g_test_message("Construct the workspace window");
  g_autoptr(GtkApplication) app = gtk_application_new("org.nostr.Groundhog.BuzzTest", G_APPLICATION_NON_UNIQUE);
  g_assert_true(g_application_register(G_APPLICATION(app), NULL, NULL));
  GhWindow *window = gh_window_new(app);
  g_test_message("Attach the conversation store and Workspace service");
  gh_conversation_list_attach(window, stack.model, stack.settings);
  GhSendUiConfig send_ui = { .accounts = stack.accounts, .conversations = stack.model,
    .account_store = stack.store, .inbox = stack.inbox, .settings = stack.settings };
  gh_send_ui_attach(window, &send_ui);
  GhGroupUiConfig group_ui = { .conversations = stack.model, .service = buzz_ui_nip29,
    .service_data = stack.sender };
  gh_group_ui_attach(window, &group_ui);
  GhConversationView *view = GH_CONVERSATION_VIEW(gh_content_page_get_view(gh_window_get_content(window)));
  gh_conversation_view_set_reaction_store(view, gh_app_outbox_get_reactions(stack.sender));
  gh_conversation_view_set_reaction_func(view, buzz_ui_react, stack.sender, NULL);
  gh_conversation_view_set_delete_func(view, buzz_ui_delete, stack.sender, NULL);
  gh_buzz_ui_set_service(window, f.service, f.core.model, hex_alice);
  gtk_window_set_default_size(GTK_WINDOW(window), 360, 294);
  gtk_window_present(GTK_WINDOW(window));
  g_test_message("Open Workspaces from the sidebar");
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  AdwNavigationView *nav = gh_sidebar_page_get_navigation(sidebar);
  GtkWidget *entrypoint = buzz_widget(GTK_WIDGET(sidebar), "workspaces_button");
  g_assert_true(gtk_widget_get_visible(entrypoint));
  g_assert_true(gtk_widget_activate_action(entrypoint, "win.workspaces", NULL));
  g_assert_cmpstr(adw_navigation_page_get_tag(gh_sidebar_page_get_panel(sidebar)), ==, "workspaces");
  g_test_message("Confirm the account and relay before adding");
  g_action_group_activate_action(G_ACTION_GROUP(window), "add-workspace", NULL);
  AdwAlertDialog *address = ADW_ALERT_DIALOG(buzz_dialog(window));
  GtkWidget *entry = buzz_widget(GTK_WIDGET(address), "relay_address");
  g_assert_false(adw_alert_dialog_get_response_enabled(address, "continue"));
  gtk_editable_set_text(GTK_EDITABLE(entry), f.relay.url);
  g_assert_true(adw_alert_dialog_get_response_enabled(address, "continue"));
  g_assert_cmpuint(f.relay.nip11_gets, ==, 0);
  click_response(window, "_Continue");
  AdwAlertDialog *confirm = ADW_ALERT_DIALOG(buzz_dialog(window));
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(confirm), f.relay.url));
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(confirm), npub_alice));
  g_assert_cmpuint(f.relay.nip11_gets, ==, 0);
  click_response(window, "_Add Workspace");
  g_autoptr(GhBuzzWorkspace) workspace = gh_buzz_service_lookup_workspace(f.service, f.relay.url);
  g_assert_nonnull(workspace);
  AdwNavigationPage *workspace_page = gh_sidebar_page_get_panel(sidebar);
  g_assert_cmpstr(adw_navigation_page_get_tag(workspace_page), ==, "workspace");
  UI_WAIT(gh_buzz_workspace_get_state(workspace) == GH_BUZZ_INVITE_REQUIRED);
  assert_status(workspace_page, "An invite is required to join this workspace");
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.invite", NULL));
  GtkWidget *invite = GTK_WIDGET(buzz_dialog(window));
  GtkWidget *age = buzz_widget(invite, "age_confirmed");
  GtkWidget *claim = buzz_widget(invite, "claim");
  gtk_editable_set_text(GTK_EDITABLE(buzz_widget(invite, "invite_code")), "v2.expired");
  UI_WAIT(gtk_widget_get_visible(age));
  g_assert_false(gtk_widget_get_sensitive(claim));
  gtk_check_button_set_active(GTK_CHECK_BUTTON(age), TRUE);
  g_assert_true(gtk_widget_get_sensitive(claim));
  g_assert_true(gtk_widget_grab_focus(claim));
  g_signal_emit_by_name(claim, "clicked");
  AdwBanner *claim_status = ADW_BANNER(buzz_widget(GTK_WIDGET(workspace_page), "channel_status"));
  UI_WAIT(g_strcmp0(adw_banner_get_title(claim_status), "This invite has expired") == 0);
  UI_WAIT(gh_buzz_workspace_get_state(workspace) == GH_BUZZ_INVITE_REQUIRED);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.invite", NULL));
  invite = GTK_WIDGET(buzz_dialog(window));
  age = buzz_widget(invite, "age_confirmed");
  claim = buzz_widget(invite, "claim");
  gtk_editable_set_text(GTK_EDITABLE(buzz_widget(invite, "invite_code")), "v2.fixture");
  UI_WAIT(gtk_widget_get_visible(age));
  gtk_check_button_set_active(GTK_CHECK_BUTTON(age), TRUE);
  g_assert_true(gtk_widget_grab_focus(claim));
  g_signal_emit_by_name(claim, "clicked");
  UI_WAIT(f.relay.buzz_pending_claim != NULL);
  g_assert_cmpuint(f.relay.buzz_accepts, ==, 2);
  g_assert_cmpint(gh_buzz_workspace_get_state(workspace), ==, GH_BUZZ_CLAIMING);
  g_assert_false(gtk_widget_is_sensitive(buzz_widget(GTK_WIDGET(workspace_page), "browse_channels")));
  soup_server_message_unpause(f.relay.buzz_pending_claim);
  g_clear_object(&f.relay.buzz_pending_claim);
  UI_WAIT(gh_buzz_workspace_get_state(workspace) == GH_BUZZ_READY);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);

  g_test_message("Workspace privacy switches and roster presence");
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.info", NULL));
  AdwNavigationPage *info = gh_sidebar_page_get_panel(sidebar);
  g_assert_cmpstr(adw_navigation_page_get_tag(info), ==, "workspace-info");
  AdwSwitchRow *read_sync = workspace_switch(GTK_WIDGET(info), "Sync Read State");
  g_assert_nonnull(read_sync);
  g_assert_true(adw_switch_row_get_active(read_sync));
  adw_switch_row_set_active(read_sync, FALSE);
  g_assert_false(gh_buzz_workspace_get_read_sync(workspace));
  adw_switch_row_set_active(read_sync, TRUE);
  g_assert_true(gh_buzz_workspace_get_read_sync(workspace));
  AdwSwitchRow *share = workspace_switch(GTK_WIDGET(info), "Share Typing");
  g_assert_nonnull(share);
  g_assert_false(adw_switch_row_get_active(share));
  adw_switch_row_set_active(share, TRUE);
  gboolean sharing_typing;
  gh_buzz_workspace_get_sharing(workspace, NULL, &sharing_typing);
  g_assert_true(sharing_typing);
  adw_switch_row_set_active(share, FALSE);
  g_assert_true(adw_navigation_view_pop(nav));

  /* Reuse the roster seeded for the DM picker; replacing it here would
   * remove the candidate needed by the add-participant test below. */
  UI_WAIT(gh_buzz_workspace_get_roster_available(workspace));
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.members", NULL));
  g_assert_cmpstr(adw_navigation_page_get_tag(gh_sidebar_page_get_panel(sidebar)), ==, "workspace-members");
  UI_WAIT(gh_buzz_workspace_presence_available(workspace));
  UI_WAIT(buzz_presence_subscribed(&f));
  buzz_presence_live(&f, "away", 0);
  AdwNavigationPage *members_page = gh_sidebar_page_get_panel(sidebar);
  UI_WAIT(has_label(GTK_WIDGET(members_page), "Member · Away"));
  GtkWidget *invite_button = buzz_widget(GTK_WIDGET(members_page), "invites");
  g_assert_false(gtk_widget_is_visible(invite_button));
  f.relay.buzz_community = TRUE;
  community_roster(&f.relay, "owner", "member");
  UI_WAIT(gtk_widget_is_visible(invite_button));
  GtkButton *manage = response_button(GTK_WIDGET(members_page), "Manage…");
  g_assert_nonnull(manage);
  g_signal_emit_by_name(manage, "clicked");
  g_assert_nonnull(response_button(GTK_WIDGET(buzz_dialog(window)), "Cancel"));
  click_response(window, "Cancel");
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);

  g_signal_emit_by_name(invite_button, "clicked");
  AdwNavigationPage *invites_page = adw_navigation_view_get_visible_page(nav);
  g_assert_cmpstr(adw_navigation_page_get_tag(invites_page), ==, "workspace-invites");
  UI_WAIT(has_label(GTK_WIDGET(invites_page), "No invites on this page"));
  g_assert_cmpuint(f.relay.buzz_invites_gets, ==, 1);
  g_autofree gchar *base_url = gh_nip11_document_url(f.relay.url, NULL);
  const gchar *test_code = "v2.BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBA";
  g_autofree gchar *link = g_strconcat(base_url, "invite/", test_code, NULL);
  g_autofree gchar *minted = g_strdup_printf(
    "{\"invite_id\":\"2b985763-9019-43d1-9df5-a7a2c26d470f\",\"code\":\"%s\","
    "\"url\":\"%s\",\"expires_at\":null,\"max_uses\":null,\"uses_remaining\":null}", test_code, link);
  f.relay.buzz_invites_response = minted;
  f.relay.buzz_invites_hold = TRUE;
  g_signal_emit_by_name(buzz_widget(GTK_WIDGET(invites_page), "mint"), "clicked");
  GtkSpinButton *days = g_object_get_data(G_OBJECT(buzz_dialog(window)), "days");
  gtk_spin_button_set_value(days, 0);
  click_response(window, "Create Invite");
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) != NULL);
  AdwAlertDialog *never_confirm = ADW_ALERT_DIALOG(buzz_dialog(window));
  g_assert_cmpstr(adw_alert_dialog_get_heading(never_confirm), ==, "Create an Invite That Never Expires?");
  g_assert_cmpuint(f.relay.buzz_invites_posts, ==, 0);
  click_response(window, "Create Invite");
  UI_WAIT(f.relay.buzz_invites_pending != NULL);
  g_assert_cmpuint(f.relay.buzz_invites_posts, ==, 1);
  f.relay.buzz_invites_response = NULL;
  f.relay.buzz_invites_hold = FALSE;
  soup_server_message_unpause(f.relay.buzz_invites_pending);
  g_clear_object(&f.relay.buzz_invites_pending);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) != NULL);
  AdwAlertDialog *minted_dialog = ADW_ALERT_DIALOG(buzz_dialog(window));
  g_assert_true(g_strcmp0(adw_alert_dialog_get_body(minted_dialog), link) == 0);
  g_assert_nonnull(response_button(GTK_WIDGET(minted_dialog), "Copy Link"));
  UI_WAIT(f.relay.buzz_invites_gets == 2);
  /* Demotion while the link is displayed removes the secret and its controls. */
  buzz_dm_roster(&f.relay, roster);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  UI_WAIT(!gtk_widget_is_visible(invite_button));
  g_assert_true(adw_navigation_view_pop(nav));
  g_assert_true(adw_navigation_view_pop(nav));

  g_test_message("Cancel a held catalog read, then browse and join");
  f.relay.hold_eose = TRUE;
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.browse", NULL));
  AdwNavigationPage *browser = gh_sidebar_page_get_panel(sidebar);
  g_assert_cmpstr(adw_navigation_page_get_tag(browser), ==, "workspace-channels");
  GtkListView *list = GTK_LIST_VIEW(buzz_widget(GTK_WIDGET(browser), "channel_list"));
  GListModel *channels = G_LIST_MODEL(gtk_list_view_get_model(list));
  AdwBanner *activity = ADW_BANNER(buzz_widget(GTK_WIDGET(browser), "channel_status"));
  g_assert_cmpstr(adw_banner_get_button_label(activity), ==, "Cancel");
  BuzzCatalog catalog = { .relay = &f.relay };
  UI_WAIT(buzz_catalog_received(&catalog));
  g_autoptr(SoupWebsocketConnection) held = g_object_ref(catalog.connection);
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(browser), "buzz.cancel", NULL));
  UI_WAIT(buzz_socket_closed(held));
  f.relay.hold_eose = FALSE;
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(browser), "buzz.refresh", NULL));
  UI_WAIT(g_strcmp0(adw_banner_get_button_label(activity), "Cancel") != 0);
  g_assert_cmpuint(g_list_model_get_n_items(channels), ==, 1);
  g_assert_null(gh_sidebar_page_get_selected(sidebar));
  g_signal_emit_by_name(list, "activate", 0u);
  click_response(window, "_Join");
  UI_WAIT(gh_sidebar_page_get_selected(sidebar) != NULL);
  GhConversation *conversation = gh_sidebar_page_get_selected(sidebar);
  g_assert_cmpstr(gh_conversation_get_title(conversation), ==, "Main");
  UI_WAIT(!g_strcmp0(f.relay.buzz_read_query, "channel_ids=" BUZZ_CHAN));
  GhContentPage *content = gh_window_get_content(window);
  g_assert_true(gh_conversation_view_get_conversation(view) == conversation);
  UI_WAIT(g_list_model_get_n_items(G_LIST_MODEL(conversation)) == 1);
  g_autoptr(GhMessage) first = g_list_model_get_item(G_LIST_MODEL(conversation), 0);
  g_assert_cmpstr(gh_message_get_content(first), ==, "<b>Workspace history</b>");
  GtkWidget *rich_body = NULL;
  UI_WAIT((rich_body = buzz_widget(GTK_WIDGET(view), "body_label")) != NULL);
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(rich_body)), ==, "<b>Workspace history</b>");
  g_assert_false(gtk_label_get_use_markup(GTK_LABEL(rich_body)));
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(gtk_list_view_get_model(
    gh_sidebar_page_get_list(sidebar)))), ==, 0);
  g_assert_cmpuint(g_list_model_get_n_items(gh_buzz_workspace_get_dms(workspace)), ==, 0);

  UI_WAIT(buzz_ephemeral_subscribed(&f));
  buzz_typing_live(&f, BUZZ_CHAN, 0);
  GtkWidget *typing_label = buzz_widget(GTK_WIDGET(content), "workspace_typing");
  g_assert_nonnull(typing_label);
  UI_WAIT(gtk_widget_get_visible(typing_label));
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(typing_label)), ==, "Someone is typing…");
  gh_clock_fake_advance(f.core.clock, 6 * G_USEC_PER_SEC);
  g_assert_false(gtk_widget_get_visible(typing_label));

  GhComposer *composer = gh_content_page_get_composer(content);
  GtkWidget *attach = buzz_widget(GTK_WIDGET(composer), "attach_button");
  g_assert_nonnull(attach);
  g_assert_true(gtk_widget_get_visible(attach));
  guint pulses = 0;
  gulong activity_id = g_signal_connect(composer, "user-activity", G_CALLBACK(composer_pulse), &pulses);
  gh_composer_set_text(composer, "restored draft");
  g_assert_cmpuint(pulses, ==, 0);
  GtkTextView *entry_view = GTK_TEXT_VIEW(buzz_widget(GTK_WIDGET(composer), "text_view"));
  GtkTextBuffer *buffer = gtk_text_view_get_buffer(entry_view);
  g_signal_emit_by_name(entry_view, "preedit-changed", "uncommitted");
  g_assert_cmpuint(pulses, ==, 0);
  g_signal_emit_by_name(entry_view, "preedit-changed", "");
  gtk_text_buffer_begin_user_action(buffer);
  gtk_text_buffer_insert_at_cursor(buffer, " committed", -1);
  gtk_text_buffer_end_user_action(buffer);
  g_assert_cmpuint(pulses, ==, 1);
  gh_composer_set_disabled_reason(composer, "Read-only fixture");
  gtk_text_buffer_begin_user_action(buffer);
  gtk_text_buffer_insert_at_cursor(buffer, " blocked", -1);
  gtk_text_buffer_end_user_action(buffer);
  g_assert_cmpuint(pulses, ==, 1);
  gh_composer_set_disabled_reason(composer, NULL);
  g_signal_handler_disconnect(composer, activity_id);
  gh_composer_set_text(composer, "");

  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup_room(f.core.service,
    gh_conversation_get_room_id(conversation));
  g_autoptr(GError) error = NULL;
  g_test_message("React through the message menu and emoji picker");
  f.relay.hold_write_kind = 7;
  buzz_choose_message_menu(buzz_open_message_menu(view, first), "Add _Reaction…");
  GtkWidget *first_row = buzz_widget_of_type(GTK_WIDGET(view), GH_TYPE_MESSAGE_ROW, first);
  GtkWidget *picker_widget = buzz_widget_of_type(first_row, GH_TYPE_REACTION_PICKER, NULL);
  g_assert_nonnull(picker_widget);
  UI_WAIT(gtk_widget_get_mapped(picker_widget));
  gtk_test_widget_wait_for_draw(picker_widget);
  g_signal_emit_by_name(picker_widget, "emoji-picked", "❤️");
  gtk_popover_popdown(GTK_POPOVER(picker_widget));
  UI_WAIT(f.relay.held_write != NULL);
  NostrEvent *wire = f.relay.held_write;
  g_assert_cmpint(nostr_event_get_kind(wire), ==, 7);
  g_assert_cmpstr(nostr_event_get_pubkey(wire), ==, hex_alice);
  g_assert_cmpstr(nip29_tag_value(wire, "h"), ==, BUZZ_CHAN);
  g_assert_cmpstr(nip29_tag_value(wire, "e"), ==, gh_message_get_rumor_id(first));
  g_assert_cmpstr(nip29_tag_value(wire, "p"), ==, gh_message_get_sender(first));
  g_assert_cmpstr(nostr_event_get_content(wire), ==, "❤️");
  g_assert_null(buzz_widget(first_row, "reaction_bar"));
  nip29_store(&f.relay, buzz_ack_write(&f.relay));
  GhReactionSummary *summary = NULL;
  UI_WAIT((summary = gh_reaction_store_lookup(gh_app_outbox_get_reactions(stack.sender),
            gh_message_get_rumor_id(first))) && gh_reaction_summary_get_total_count(summary) == 1);
  GtkWidget *bar = NULL;
  UI_WAIT((first_row = buzz_widget_of_type(GTK_WIDGET(view), GH_TYPE_MESSAGE_ROW, first)) &&
          (bar = buzz_widget(first_row, "reaction_bar")) && gtk_widget_get_mapped(bar));
  GtkWidget *chip = GTK_WIDGET(response_button(bar, "❤️"));
  g_assert_nonnull(chip);
  g_assert_true(gtk_widget_has_css_class(chip, "groundhog-reaction-own"));

  g_test_message("Type and send a plaintext message through the composer");
  GtkWidget *send_button = buzz_widget(GTK_WIDGET(composer), "send_button");
  g_assert_true(gtk_widget_is_sensitive(GTK_WIDGET(entry_view)));
  f.relay.hold_write_kind = 9;
  const gchar *body = "Typed into the Workspace composer";
  gtk_text_buffer_begin_user_action(buffer);
  gtk_text_buffer_insert_at_cursor(buffer, body, -1);
  gtk_text_buffer_end_user_action(buffer);
  g_assert_true(gtk_widget_is_sensitive(send_button));
  g_assert_cmpstr(gtk_actionable_get_action_name(GTK_ACTIONABLE(send_button)), ==, "composer.send");
  g_assert_true(gtk_widget_activate_action(send_button, "composer.send", NULL));
  UI_WAIT(f.relay.held_write != NULL);
  wire = f.relay.held_write;
  g_assert_cmpint(nostr_event_get_kind(wire), ==, 9);
  g_assert_cmpstr(nostr_event_get_pubkey(wire), ==, hex_alice);
  g_assert_cmpstr(nip29_tag_value(wire, "h"), ==, BUZZ_CHAN);
  g_assert_cmpstr(nostr_event_get_content(wire), ==, body);
  g_autofree gchar *plain_id = g_strdup(nip29_event_id(wire));
  GhMessage *pending = gh_conversation_lookup_message(conversation, plain_id);
  g_assert_nonnull(pending);
  g_autoptr(GhMessage) plain_message = g_object_ref(pending);
  gh_conversation_view_scroll_to_latest(view);
  GtkWidget *plain_row = NULL;
  UI_WAIT((plain_row = buzz_widget_of_type(GTK_WIDGET(view), GH_TYPE_MESSAGE_ROW, plain_message)) &&
          gtk_widget_get_mapped(plain_row) && has_label(plain_row, body));
  g_assert_cmpint(gh_message_get_status(plain_message), ==, GH_MESSAGE_STATUS_SENDING);
  wire = buzz_ack_write(&f.relay);
  UI_WAIT(gh_message_get_status(plain_message) == GH_MESSAGE_STATUS_SENT);
  nip29_store(&f.relay, wire);
  UI_WAIT(gh_message_can_buzz_edit(plain_message));

  g_test_message("Archive the channel while the author's message is still visible");
  GtkPopoverMenu *message_menu = buzz_open_message_menu(view, plain_message);
  GMenuModel *menu_model = gtk_popover_menu_get_menu_model(message_menu);
  g_assert_true(buzz_menu_item(menu_model, "_Edit Message…", NULL, NULL));
  g_assert_true(buzz_menu_item(menu_model, "Delete for _Everyone…", NULL, NULL));
  g_assert_true(buzz_menu_item(menu_model, "Add _Reaction…", NULL, NULL));
  buzz_close_message_menu(message_menu);
  buzz_admin_extra(chat, "archived", "true");
  nip29_publish_state(&f.relay, chat);
  UI_WAIT(gh_nip29_room_get_buzz_read_only(room));
  g_assert_false(gtk_widget_is_sensitive(GTK_WIDGET(entry_view)));
  g_assert_false(gtk_widget_is_sensitive(send_button));
  message_menu = buzz_open_message_menu(view, plain_message);
  menu_model = gtk_popover_menu_get_menu_model(message_menu);
  g_assert_false(buzz_menu_item(menu_model, "_Edit Message…", NULL, NULL));
  g_assert_false(buzz_menu_item(menu_model, "_Delete for Me…", NULL, NULL));
  g_assert_false(buzz_menu_item(menu_model, "Delete for _Everyone…", NULL, NULL));
  g_assert_false(buzz_menu_item(menu_model, "Add _Reaction…", NULL, NULL));
  plain_row = buzz_widget_of_type(GTK_WIDGET(view), GH_TYPE_MESSAGE_ROW, plain_message);
  g_assert_false(gtk_widget_get_visible(buzz_widget(plain_row, "react_button")));
  buzz_close_message_menu(message_menu);
  buzz_admin_extra(chat, "archived", "false");
  nip29_publish_state(&f.relay, chat);
  UI_WAIT(!gh_nip29_room_get_buzz_read_only(room));

  g_test_message("Delete through the message menu and confirmation");
  f.relay.hold_write_kind = 5;
  buzz_confirm_delete(window, view, plain_message);
  UI_WAIT(f.relay.held_write != NULL);
  wire = f.relay.held_write;
  g_assert_cmpint(nostr_event_get_kind(wire), ==, 5);
  g_assert_cmpstr(nostr_event_get_pubkey(wire), ==, hex_alice);
  g_assert_cmpstr(nip29_tag_value(wire, "h"), ==, BUZZ_CHAN);
  g_assert_cmpstr(nip29_tag_value(wire, "e"), ==, plain_id);
  g_assert_true(gh_conversation_lookup_message(conversation, plain_id) == plain_message);
  g_assert_true(has_label(GTK_WIDGET(view), body));
  wire = buzz_ack_write(&f.relay);
  UI_WAIT(gh_conversation_lookup_message(conversation, plain_id) == NULL);
  UI_WAIT(!has_label(GTK_WIDGET(view), body));
  nip29_store(&f.relay, wire);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  g_test_message("Disclose plaintext and send from the Workspace composer");
  gsize png_size;
  guint8 *png = g_base64_decode(media_png, &png_size);
  g_autoptr(GBytes) media_body = g_bytes_new_take(png, png_size);
  g_autofree gchar *media_hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, media_body);
  g_autofree gchar *media_origin = gh_nip11_document_url(f.relay.url, NULL);
  gsize origin_len = strlen(media_origin);
  if (media_origin[origin_len - 1] == '/')
    media_origin[origin_len - 1] = 0;
  BuzzMediaServer media = {.body = media_body, .origin = media_origin, .hash = media_hash};
  soup_server_add_handler(f.relay.server, "/media", buzz_media_http, &media, NULL);
  gchar media_dir[] = "w8-ui-media-XXXXXX";
  g_assert_nonnull(g_mkdtemp(media_dir));
  g_autofree gchar *file_path = g_build_filename(media_dir, "attachment.png", NULL);
  g_assert_true(g_file_set_contents(file_path, (const gchar *)png, png_size, NULL));
  g_autoptr(GFile) attachment = g_file_new_for_path(file_path);
  gh_composer_set_text(composer, "Sent from the channel");
  g_signal_emit_by_name(composer, "workspace-attach-requested", attachment);
  AdwAlertDialog *media_confirmation = ADW_ALERT_DIALOG(buzz_dialog(window));
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(media_confirmation), "unencrypted"));
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(media_confirmation), f.relay.url));
  g_assert_cmpuint(media.puts, ==, 0);
  f.relay.hold_write_kind = 9;
  click_response(window, "_Upload and Send");
  UI_WAIT(f.relay.held_write != NULL);
  NostrEvent *media_event = buzz_ack_write(&f.relay);
  g_autofree gchar *sent_id = g_strdup(nip29_event_id(media_event));
  g_assert_cmpstr(nostr_event_get_content(media_event), ==, "Sent from the channel");
  nip29_store(&f.relay, media_event);
  g_assert_cmpuint(media.puts, ==, 1);
  g_assert_cmpint(g_remove(file_path), ==, 0);
  g_assert_cmpint(g_rmdir(media_dir), ==, 0);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  g_test_message("Edit the sent message at compact width without replacing the composer draft");
  GhMessage *sent = NULL;
  UI_WAIT((sent = gh_conversation_lookup_message(conversation, sent_id)) != NULL);
  UI_WAIT(gh_message_can_buzz_edit(sent));
  UI_WAIT(buzz_widget(GTK_WIDGET(view), "buzz_save_attachment") != NULL);
  gh_composer_set_text(composer, "Regular draft");
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(view), "win.buzz-edit", "(ss)",
    gh_conversation_get_room_id(conversation), sent_id));
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) != NULL);
  AdwDialog *edit = buzz_dialog(window);
  g_assert_cmpstr(adw_dialog_get_title(edit), ==, "Edit Message");
  GtkWidget *edit_draft = buzz_widget(GTK_WIDGET(edit), "edit_draft");
  g_assert_nonnull(edit_draft);
  UI_WAIT(adw_dialog_get_focus(edit) == edit_draft);
  click_response(window, "_Cancel");
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  g_assert_cmpuint(f.relay.buzz_edit_queries, ==, 0);
  g_autofree gchar *draft = gh_composer_dup_text(composer);
  g_assert_cmpstr(draft, ==, "Regular draft");
  g_autofree gchar *edit_head = g_strdup_printf("{\"effective_edit\":1,\"original\":%s,\"edit\":null}",
                                               gh_message_get_rumor_json(sent));
  f.relay.buzz_edit_head_json = edit_head;
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(view), "win.buzz-edit", "(ss)",
    gh_conversation_get_room_id(conversation), sent_id));
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) != NULL);
  edit = buzz_dialog(window);
  edit_draft = buzz_widget(GTK_WIDGET(edit), "edit_draft");
  gtk_text_buffer_set_text(gtk_text_view_get_buffer(GTK_TEXT_VIEW(edit_draft)), "<b>Edited text</b>", -1);
  GtkWidget *remove = buzz_widget(GTK_WIDGET(edit), "edit_remove_attachments");
  g_assert_nonnull(remove);
  gtk_check_button_set_active(GTK_CHECK_BUTTON(remove), TRUE);
  click_response(window, "_Save Changes");
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  UI_WAIT(g_strcmp0(gh_message_get_content(sent), "<b>Edited text</b>") == 0);
  UI_WAIT(has_label(GTK_WIDGET(view), "<b>Edited text</b>"));
  g_assert_null(buzz_widget(GTK_WIDGET(view), "buzz_save_attachment"));
  g_assert_nonnull(gh_message_get_buzz_edit_id(sent));
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 2);
  g_clear_pointer(&draft, g_free);
  draft = gh_composer_dup_text(composer);
  g_assert_cmpstr(draft, ==, "Regular draft");
  gh_composer_set_text(composer, "");
  buzz_confirm_delete(window, view, sent);
  UI_WAIT(g_list_model_get_n_items(G_LIST_MODEL(conversation)) == 1);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  g_autoptr(NostrEvent) deletion = nip29_last_received(&f.relay, 5);
  g_assert_nonnull(deletion);
  g_assert_cmpstr(nip29_tag_value(deletion, "e"), ==, sent_id);

  g_test_message("Display live workflow output without making its owner a mention");
  NostrEvent *live_workflow = buzz_workflow_fixture(&f.relay, 9, 0, NULL, TRUE, FALSE,
                                                   "Live workflow output");
  const gchar *workflow_id = nip29_event_id(live_workflow);
  g_autofree gchar *workflow_sidebar = g_strdup_printf(
    "{\"channels\":[{\"channel_id\":\"" BUZZ_CHAN "\",\"unread\":true,\"mentions\":0,"
    "\"latest_id\":\"%s\",\"read_through_id\":null,\"threads\":[]}],\"next_cursor\":null}",
    workflow_id);
  g_autofree gchar *workflow_outcome = g_strdup_printf(
    "{\"outcomes\":[{\"status\":\"applied\"}],\"channels\":[{\"channel_id\":\"" BUZZ_CHAN "\","
    "\"unread\":false,\"mentions\":0,\"latest_id\":\"%s\",\"read_through_id\":\"%s\",\"threads\":[]}]}",
    workflow_id, workflow_id);
  f.relay.buzz_read_sidebar = workflow_sidebar;
  f.relay.buzz_read_outcomes = workflow_outcome;
  guint before_workflow_posts = f.relay.buzz_read_posts;
  nip29_store(&f.relay, live_workflow);
  GhMessage *live_output = NULL;
  UI_WAIT((live_output = gh_conversation_lookup_message(conversation, workflow_id)));
  g_assert_cmpstr(gh_message_get_buzz_workflow_owner(live_output), ==, hex_alice);
  gh_conversation_view_scroll_to_latest(view);
  UI_WAIT(has_label(GTK_WIDGET(view), "Live workflow output"));
  UI_WAIT(read_mentions_are(workspace, 0));
  if (!gtk_window_is_active(GTK_WINDOW(window))) {
    /* Merely rendering in an inactive window must not send a read. Still
     * verify the explicit channel mark against this same admitted anchor. */
    g_assert_cmpuint(f.relay.buzz_read_posts, ==, before_workflow_posts);
    g_test_message("Window inactive: verify explicit mark; automatic viewport mark not exercised");
    gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, NULL, workflow_id);
  } else {
    g_test_message("Window active: verify automatic viewport mark");
  }
  UI_WAIT(f.relay.buzz_read_posts > before_workflow_posts);
  g_assert_cmpuint(f.relay.buzz_read_posts, ==, before_workflow_posts + 1);
  g_assert_nonnull(strstr(f.relay.buzz_read_body, "mark_through"));
  g_assert_nonnull(strstr(f.relay.buzz_read_body, workflow_id));
  g_assert_nonnull(strstr(f.relay.buzz_read_body, BUZZ_CHAN));
  g_assert_null(strstr(f.relay.buzz_read_body, "root_id"));
  UI_WAIT(workflow_read_applied(workspace, workflow_id));
  f.relay.buzz_read_outcomes = NULL;

  g_test_message("Open and reply in the thread pane at compact width");
  GListModel *timeline = gh_conversation_view_get_timeline(view);
  guint visible_before = g_list_model_get_n_items(timeline);
  guint before_thread_posts = f.relay.buzz_read_posts;
  g_autofree gchar *thread_sidebar = g_strdup_printf(
    "{\"channels\":[{\"channel_id\":\"" BUZZ_CHAN "\",\"unread\":true,\"mentions\":3,"
    "\"latest_id\":null,\"read_through_id\":\"%s\",\"threads\":[{\"root_id\":\"%s\","
    "\"unread\":true,\"mentions\":2,\"latest_id\":\"" READ_REPLY "\",\"read_through_id\":null}]}],"
    "\"next_cursor\":null}", workflow_id, gh_message_get_rumor_id(first));
  f.relay.buzz_read_sidebar = thread_sidebar;
  gh_buzz_workspace_refresh_read_state(workspace);
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(view), "win.buzz-thread", "(ss)",
    gh_conversation_get_room_id(conversation), gh_message_get_rumor_id(first)));
  AdwDialog *thread = buzz_dialog(window);
  g_assert_cmpstr(adw_dialog_get_title(thread), ==, "Thread");
  GtkWidget *thread_load = buzz_widget(GTK_WIDGET(thread), "thread_load");
  g_assert_nonnull(thread_load);
  UI_WAIT(adw_dialog_get_focus(thread) == thread_load);
  g_signal_emit_by_name(thread_load, "clicked");
  UI_WAIT(g_strcmp0(gtk_button_get_label(GTK_BUTTON(thread_load)), "Load _Older Replies") == 0);
  UI_WAIT(has_label(GTK_WIDGET(thread), "Unread · 2 mentions"));
  g_assert_null(gh_nip29_room_get_thread_message(room, READ_REPLY, NULL));
  g_assert_cmpuint(f.relay.buzz_read_posts, ==, before_thread_posts);
  g_autoptr(GPtrArray) thread_intents = read_intents(&f);
  g_assert_cmpuint(thread_intents->len, ==, 0);
  GtkWidget *thread_attach = buzz_widget(GTK_WIDGET(thread), "thread_attach");
  g_assert_nonnull(thread_attach);
  g_assert_true(gtk_widget_is_sensitive(thread_attach));
  GtkWidget *thread_draft = buzz_widget(GTK_WIDGET(thread), "thread_draft");
  GtkWidget *thread_send = buzz_widget(GTK_WIDGET(thread), "thread_send");
  g_assert_false(gtk_widget_get_sensitive(thread_send));
  gboolean thread_sharing;
  gh_buzz_workspace_get_sharing(workspace, NULL, &thread_sharing);
  g_assert_false(thread_sharing);
  gtk_editable_set_text(GTK_EDITABLE(thread_draft), "Sent from the thread pane");
  g_assert_true(gtk_widget_get_sensitive(thread_send));
  g_signal_emit_by_name(thread_send, "clicked");
  GhMessage *echo = NULL;
  for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(conversation)); i++) {
    g_autoptr(GhMessage) item = g_list_model_get_item(G_LIST_MODEL(conversation), i);
    if (g_strcmp0(gh_message_get_content(item), "Sent from the thread pane") == 0)
      echo = gh_conversation_lookup_message(conversation, gh_message_get_rumor_id(item));
  }
  g_assert_nonnull(echo);
  g_autofree gchar *echo_id = g_strdup(gh_message_get_rumor_id(echo));
  UI_WAIT(nip29_stored(&f.relay, echo_id));
  NostrEvent *thread_event = nip29_last_received(&f.relay, 9);
  g_assert_cmpstr(nip29_event_id(thread_event), ==, echo_id);
  GhBuzzThread tags;
  g_assert_true(gh_buzz_wire_thread(thread_event, &tags));
  g_assert_cmpstr(tags.parent, ==, gh_message_get_rumor_id(first));
  g_assert_false(tags.broadcast);
  g_assert_null(nip29_last_received(&f.relay, GH_BUZZ_KIND_TYPING));
  nostr_event_free(thread_event);
  g_assert_cmpuint(g_list_model_get_n_items(timeline), ==, visible_before);

  g_test_message("A relay-signed archive disables thread replies and typing");
  g_assert_true(gh_buzz_workspace_set_sharing(workspace, FALSE, TRUE, &error));
  g_assert_no_error(error);
  gh_buzz_workspace_select_ephemeral(workspace, TRUE, TRUE, BUZZ_CHAN, TRUE);
  const gchar *thread_root = gh_message_get_rumor_id(first);
  g_autoptr(NostrEvent) peer_typing = buzz_pulse(&f, GH_BUZZ_KIND_TYPING, "",
    nostr_tags_new(2, nostr_tag_new("h", BUZZ_CHAN, NULL),
                     nostr_tag_new("e", thread_root, "", "root", NULL)),
    gh_test_secret[KEY_BOB], 0);
  nip29_broadcast(&f.relay, peer_typing);
  GtkWidget *thread_typing = buzz_widget(GTK_WIDGET(thread), "thread_typing");
  UI_WAIT(gtk_widget_get_visible(thread_typing));
  g_assert_false(gtk_widget_get_visible(typing_label));
  gtk_editable_set_text(GTK_EDITABLE(thread_draft), "Typing in this thread");
  UI_WAIT(f.relay.buzz_typing_writes == 1);
  g_autoptr(NostrEvent) sent_typing = nip29_last_received(&f.relay, GH_BUZZ_KIND_TYPING);
  g_assert_cmpstr(nip29_tag_value(sent_typing, "h"), ==, BUZZ_CHAN);
  g_assert_cmpstr(nip29_tag_value(sent_typing, "e"), ==, thread_root);
  gh_clock_fake_advance(f.core.clock, 6 * G_USEC_PER_SEC);
  g_assert_false(gtk_widget_get_visible(thread_typing));
  f.core.mock.hold = TRUE;
  gtk_editable_set_text(GTK_EDITABLE(thread_draft), "Still typing in this thread");
  HeldWait held_typing = { &f.core.mock, 1 };
  gh_test_spin_until(signer_held, &held_typing);
  buzz_admin_extra(chat, "archived", "true");
  nip29_publish_state(&f.relay, chat);
  UI_WAIT(gh_nip29_room_get_buzz_read_only(room));
  g_assert_false(gtk_widget_is_sensitive(thread_draft));
  gtk_editable_set_text(GTK_EDITABLE(thread_draft), "Must not be sent");
  g_assert_false(gtk_widget_is_sensitive(thread_send));
  g_signal_emit_by_name(thread_send, "clicked");
  g_assert_null(gh_nip29_room_send_thread_reply(room, gh_message_get_rumor_id(first),
    gh_message_get_rumor_id(first), "Must not be queued", FALSE, &error));
  g_clear_error(&error);
  f.core.mock.hold = FALSE;
  gh_test_signer_release_all(&f.core.mock);
  gh_clock_fake_advance(f.core.clock, 3 * G_USEC_PER_SEC);
  g_signal_emit_by_name(gh_content_page_get_composer(content), "user-activity");
  gh_buzz_workspace_user_activity(workspace);
  drain();
  g_assert_cmpuint(f.relay.buzz_typing_writes, ==, 1);
  g_assert_true(gh_buzz_workspace_set_sharing(workspace, FALSE, FALSE, &error));
  g_assert_no_error(error);
  adw_dialog_close(thread);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);

  g_test_message("Search an archived channel and jump through stored history and a relay thread page");
  NostrEvent *older = buzz_workflow_fixture(&f.relay, 9, nip29_now(&f.relay) - 90, NULL,
                                            TRUE, FALSE, "<b>Earlier search hit</b>");
  nostr_tags_append(nostr_event_get_tags(older), nostr_tag_new("imeta",
    "url https://example.invalid/media/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.png",
    "m image/png", NULL));
  g_assert_cmpint(nostr_event_sign(older, f.relay.sk), ==, 0);
  const gchar *older_id = nip29_event_id(older);
  nip29_store(&f.relay, older);
  const gchar *tail_id = NULL;
  NostrEvent *lookalike = NULL;
  for (guint i = 0; i < 31; i++) {
    g_autofree gchar *body = g_strdup_printf("Later history %u", i);
    NostrEvent *later = i == 0
      ? (lookalike = buzz_workflow_fixture(&f.relay, 9, nip29_now(&f.relay) - 60,
                                           gh_test_secret[KEY_BOB], TRUE, FALSE, "Member search hit"))
      : buzz_thread_event(9, nip29_now(&f.relay) - 60 + i, BUZZ_CHAN, body, NULL, NULL, NULL);
    tail_id = nip29_event_id(later);
    nip29_store(&f.relay, later);
  }
  UI_WAIT(gh_conversation_lookup_message(conversation, tail_id));
  g_assert_true(gh_nip29_service_reset_latest(f.core.service, conversation, &error));
  g_assert_no_error(error);
  g_assert_true(gh_conversation_get_has_older(conversation));
  g_assert_null(gh_conversation_lookup_message(conversation, older_id));
  NostrEvent *archived_parent = buzz_thread_event(9, nip29_now(&f.relay) - 11, BUZZ_CHAN,
    "Archived parent", gh_message_get_rumor_id(first), gh_message_get_rumor_id(first), NULL);
  const gchar *parent_id = nip29_event_id(archived_parent);
  NostrEvent *archived_reply = buzz_thread_event(9, nip29_now(&f.relay) - 10, BUZZ_CHAN,
    "Archived search reply", parent_id, parent_id, NULL);
  g_ptr_array_add(f.relay.events, archived_parent); /* no live echo */
  g_ptr_array_add(f.relay.events, archived_reply);
  g_autofree gchar *archived_sidebar = g_strdup_printf(
    "{\"channels\":[{\"channel_id\":\"" BUZZ_CHAN "\",\"unread\":true,\"mentions\":11,"
    "\"latest_id\":null,\"read_through_id\":\"%s\",\"threads\":[{\"root_id\":\"%s\","
    "\"unread\":true,\"mentions\":5,\"latest_id\":\"%s\",\"read_through_id\":null}]}],\"next_cursor\":null}",
    workflow_id, gh_message_get_rumor_id(first), nip29_event_id(archived_reply));
  f.relay.buzz_read_sidebar = archived_sidebar;
  gh_buzz_workspace_refresh_read_state(workspace);
  /* The sidebar can publish before its queued channel refresh completes.
   * Count only traffic caused after the search starts. */
  UI_WAIT(read_mentions_are(workspace, 11) && !gh_buzz_workspace_read_sync_pending(workspace));
  GhTestActiveSpan search_focus;
  gh_test_active_span_begin(&search_focus, GTK_WINDOW(window));
  /* Focus can start unrelated Workspace HTTP refreshes under a parallel GUI
   * run. Let the reply settle after the guarded history/search phases. */
  f.relay.buzz_hold_read = TRUE;
  guint before_search_gets = f.relay.buzz_read_gets;
  guint before_search_posts = f.relay.buzz_read_posts;
  guint64 before_search_read_seq = gh_conversation_get_read_seq(conversation);
  GtkWidget *search_button = buzz_widget(GTK_WIDGET(content), "buzz_search_button");
  g_assert_true(gtk_widget_get_visible(search_button));
  g_assert_true(gtk_widget_activate_action(search_button, "win.buzz-search", NULL));
  GtkWidget *search = GTK_WIDGET(buzz_dialog(window));
  GtkWidget *search_entry = buzz_widget(search, "buzz_search_entry");
  gtk_editable_set_text(GTK_EDITABLE(search_entry), "search");
  g_assert_cmpuint(f.relay.buzz_search_reqs, ==, 0);
  g_signal_emit_by_name(search_entry, "activate");
  UI_WAIT(f.relay.buzz_search_reqs == 1);
  g_autoptr(SoupWebsocketConnection) pending_search = g_object_ref(f.relay.buzz_search_connection);
  click_response(window, "_Cancel");
  UI_WAIT(buzz_socket_closed(pending_search));
  click_response(window, "_Search");
  UI_WAIT(f.relay.buzz_search_reqs == 2);
  buzz_search_event(&f.relay, older);
  buzz_search_event(&f.relay, archived_reply);
  buzz_search_event(&f.relay, lookalike);
  buzz_search_frame(&f.relay, "EOSE", "");
  GtkListBox *hits = GTK_LIST_BOX(buzz_widget(search, "buzz_search_results"));
  UI_WAIT(gtk_list_box_get_row_at_index(hits, 2));
  GtkListBoxRow *hit = gtk_list_box_get_row_at_index(hits, 0);
  GtkWidget *workflow_row = gtk_list_box_row_get_child(hit);
  GtkLabel *heading = GTK_LABEL(gtk_widget_get_first_child(workflow_row));
  g_autofree gchar *attribution = g_strdup(gtk_label_get_text(heading));
  g_assert_true(g_str_has_prefix(attribution, "Workflow · run for "));
  GtkLabel *snippet = GTK_LABEL(gtk_widget_get_last_child(workflow_row));
  GtkWidget *plain = gtk_list_box_row_get_child(gtk_list_box_get_row_at_index(hits, 2));
  g_assert_true(GTK_IS_LABEL(plain));
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(plain)), ==, "Member search hit");
  g_assert_cmpstr(gtk_label_get_text(snippet), ==, "<b>Earlier search hit</b>");
  g_assert_false(gtk_label_get_use_markup(snippet));
  g_assert_null(gh_nip29_room_get_thread_message(room, nip29_event_id(archived_reply), NULL));
  g_assert_true(gh_store_has_worker(f.core.store));
  {
    g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.core.store);
    /* A focus-driven unread notification can arrive during search navigation.
     * Drive the real sidebar binding without depending on desktop focus. */
    g_object_notify(G_OBJECT(conversation), "unread-count");
    g_signal_emit_by_name(hits, "row-activated", hit);
    UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  }
  GhMessage *jumped = gh_conversation_lookup_message(conversation, older_id);
  g_assert_nonnull(jumped);
  g_assert_cmpstr(gh_message_get_buzz_workflow_owner(jumped), ==, hex_alice);
  UI_WAIT(has_label(GTK_WIDGET(view), attribution));
  UI_WAIT(buzz_widget(GTK_WIDGET(view), "buzz_save_attachment"));
  g_assert_true(gh_nip29_room_get_buzz_read_only(room));
  g_assert_false(gtk_widget_get_visible(attach));
  g_autoptr(GhBuzzMedia) archived_media = gh_buzz_workspace_dup_media(workspace);
  BuzzMediaResult archived_transfer = {0};
  gh_buzz_media_download_async(archived_media, room, older_id, 0, NULL, buzz_media_downloaded, &archived_transfer);
  buzz_media_refused(&archived_transfer, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  gh_buzz_media_upload_async(archived_media, room, attachment, NULL, buzz_media_uploaded, &archived_transfer);
  buzz_media_refused(&archived_transfer, G_IO_ERROR, G_IO_ERROR_CANCELLED);
  g_assert_cmpuint(media.gets, ==, 0);
  g_assert_cmpuint(media.puts, ==, 1);
  g_assert_null(gh_nip29_service_send(f.core.service, room, "Must not be sent after jump", &error));
  g_assert_nonnull(error);
  g_clear_error(&error);

  NostrEvent *gone = buzz_thread_event(9, nip29_now(&f.relay) - 40, BUZZ_CHAN,
                                       "Gone from history", NULL, NULL, NULL);
  NostrEvent *gap = buzz_thread_event(9, nip29_now(&f.relay) - 41, BUZZ_CHAN,
                                      "Gap in local history", NULL, NULL, NULL);
  const gchar *gap_id = nip29_event_id(gap);
  g_ptr_array_add(f.relay.events, gap);
  g_assert_true(gtk_widget_activate_action(search_button, "win.buzz-search", NULL));
  search = GTK_WIDGET(buzz_dialog(window));
  search_entry = buzz_widget(search, "buzz_search_entry");
  gtk_editable_set_text(GTK_EDITABLE(search_entry), "history");
  g_signal_emit_by_name(search_entry, "activate");
  UI_WAIT(f.relay.buzz_search_reqs == 3);
  {
    g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.core.store);
    buzz_search_event(&f.relay, gone);
    buzz_search_event(&f.relay, gap);
    buzz_search_frame(&f.relay, "EOSE", "");
    hits = GTK_LIST_BOX(buzz_widget(search, "buzz_search_results"));
    UI_WAIT(gtk_list_box_get_row_at_index(hits, 1));
    g_signal_emit_by_name(hits, "row-activated", gtk_list_box_get_row_at_index(hits, 0));
    UI_WAIT(has_label(search, "Message unavailable"));
  }
  g_assert_null(gh_nip29_room_get_thread_message(room, nip29_event_id(gone), NULL));
  g_assert_null(gh_nip29_room_get_thread_message(room, gap_id, NULL));
  nostr_event_free(gone);
  {
    g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.core.store);
    g_signal_emit_by_name(hits, "row-activated", gtk_list_box_get_row_at_index(hits, 1));
    UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  }
  g_assert_nonnull(gh_conversation_lookup_message(conversation, gap_id));

  g_assert_true(gtk_widget_activate_action(search_button, "win.buzz-search", NULL));
  search = GTK_WIDGET(buzz_dialog(window));
  search_entry = buzz_widget(search, "buzz_search_entry");
  gtk_editable_set_text(GTK_EDITABLE(search_entry), "reply");
  g_signal_emit_by_name(search_entry, "activate");
  UI_WAIT(f.relay.buzz_search_reqs == 4);
  buzz_search_event(&f.relay, archived_reply);
  buzz_search_frame(&f.relay, "EOSE", "");
  hits = GTK_LIST_BOX(buzz_widget(search, "buzz_search_results"));
  UI_WAIT((hit = gtk_list_box_get_row_at_index(hits, 0)));
  g_signal_emit_by_name(hits, "row-activated", hit);
  UI_WAIT(g_strcmp0(adw_dialog_get_title(buzz_dialog(window)), "Thread") == 0);
  UI_WAIT(has_label(GTK_WIDGET(buzz_dialog(window)), "Archived search reply"));
  GtkWidget *focus = adw_dialog_get_focus(buzz_dialog(window));
  g_assert_true(GTK_IS_LIST_BOX_ROW(focus));
  g_assert_true(has_label(focus, "Archived search reply"));
  GtkWidget *search_thread = GTK_WIDGET(buzz_dialog(window));
  UI_WAIT(has_label(search_thread, "Unread · 5 mentions"));
  /* Regaining focus independently refreshes the Workspace sidebar. */
  if (gh_test_active_span_end(&search_focus, NULL)) {
    g_assert_cmpuint(f.relay.buzz_read_gets, ==, before_search_gets);
    g_assert_cmpuint(gh_conversation_get_read_seq(conversation), ==, before_search_read_seq);
  }
  g_assert_cmpuint(f.relay.buzz_read_posts, ==, before_search_posts);
  f.relay.buzz_hold_read = FALSE;
  if (f.relay.buzz_pending_read)
    read_release(&f.relay);
  UI_WAIT(!gh_buzz_workspace_read_sync_pending(workspace));
  g_autoptr(GPtrArray) search_intents = read_intents(&f);
  g_assert_cmpuint(search_intents->len, ==, 0);
  g_assert_false(gtk_widget_is_sensitive(buzz_widget(search_thread, "thread_draft")));
  g_assert_false(gtk_widget_is_sensitive(buzz_widget(search_thread, "thread_send")));
  g_assert_false(gtk_widget_get_visible(buzz_widget(search_thread, "thread_attach")));
  adw_dialog_close(buzz_dialog(window));
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);

  g_assert_true(gtk_widget_activate_action(search_button, "win.buzz-search", NULL));
  search = GTK_WIDGET(buzz_dialog(window));
  search_entry = buzz_widget(search, "buzz_search_entry");
  gtk_editable_set_text(GTK_EDITABLE(search_entry), "Member search hit");
  g_signal_emit_by_name(search_entry, "activate");
  UI_WAIT(f.relay.buzz_search_reqs == 5);
  buzz_search_event(&f.relay, lookalike);
  buzz_search_frame(&f.relay, "EOSE", "");
  hits = GTK_LIST_BOX(buzz_widget(search, "buzz_search_results"));
  UI_WAIT((hit = gtk_list_box_get_row_at_index(hits, 0)));
  g_signal_emit_by_name(hits, "row-activated", hit);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  GhMessage *ordinary = gh_conversation_lookup_message(conversation, nip29_event_id(lookalike));
  g_assert_nonnull(ordinary);
  g_assert_null(gh_message_get_buzz_workflow_owner(ordinary));
  UI_WAIT(has_label(GTK_WIDGET(view), "Member search hit"));

  /* Leaving the search preview does not mark the thread, but an explicit
   * observed anchor remains writable even when the room is archived. */
  g_assert_true(gh_nip29_room_get_buzz_read_only(room));
  g_assert_false(g_action_group_get_action_enabled(G_ACTION_GROUP(window), "buzz-edit"));
  f.relay.buzz_read_outcomes = "{\"outcomes\":[{\"status\":\"applied\"}]}";
  f.relay.buzz_read_sidebar = thread_sidebar;
  gh_buzz_workspace_mark_through(workspace, BUZZ_CHAN, gh_message_get_rumor_id(first),
                                 nip29_event_id(archived_reply));
  UI_WAIT(f.relay.buzz_read_posts == before_search_posts + 1);
  g_assert_nonnull(strstr(f.relay.buzz_read_body, nip29_event_id(archived_reply)));
  UI_WAIT(read_mentions_are(workspace, 3));
  buzz_admin_extra(chat, "archived", "false");
  nip29_publish_state(&f.relay, chat);
  UI_WAIT(!gh_nip29_room_get_buzz_read_only(room));

  f.relay.buzz_admin = TRUE;
  nip29_set_member(&f.relay, chat, hex_alice, "owner");
  UI_WAIT(gh_buzz_admin_can_delete(workspace, room));
  g_assert_true(gh_buzz_ui_show_channel_info(window, conversation));
  click_response(window, "_Channel Settings");
  UI_WAIT(g_strcmp0(adw_dialog_get_title(buzz_dialog(window)), "Channel Settings") == 0);
  click_response(window, "_Archive…");
  click_response(window, "_Cancel");
  UI_WAIT(g_strcmp0(adw_dialog_get_title(buzz_dialog(window)), "Channel Settings") == 0);
  g_assert_null(nip29_last_received(&f.relay, 9002));
  adw_dialog_close(buzz_dialog(window));
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);

  AdwNavigationSplitView *split = gh_window_get_split(window);
  g_assert_true(adw_navigation_split_view_get_collapsed(split));
  g_assert_true(adw_navigation_split_view_get_show_content(split));
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(content), "navigation.pop", NULL));
  g_assert_false(adw_navigation_split_view_get_show_content(split));
  g_assert_true(gh_sidebar_page_get_panel(sidebar) == browser);
  g_assert_null(gh_conversation_view_get_conversation(view));
  g_assert_true(adw_navigation_view_pop(nav));
  g_assert_true(gh_sidebar_page_get_panel(sidebar) == workspace_page);

  UI_WAIT(has_label(GTK_WIDGET(workspace_page), "Main · Unread · 3 mentions · 1 unread thread · 2 mentions"));

  g_test_message("Open a DM using the roster, then move and hide it");
  GtkWidget *new_channel = buzz_widget(GTK_WIDGET(workspace_page), "new_channel");
  g_assert_true(gtk_widget_get_visible(new_channel));
  g_assert_true(gtk_widget_activate_action(new_channel, "buzz.new-channel", NULL));
  GtkWidget *create_dialog = GTK_WIDGET(buzz_dialog(window));
  g_assert_false(gtk_widget_is_sensitive(buzz_widget(create_dialog, "submit")));
  gtk_editable_set_text(GTK_EDITABLE(buzz_widget(create_dialog, "name")), "Duplicate");
  click_response(window, "_Create");
  UI_WAIT(gtk_widget_get_visible(buzz_widget(create_dialog, "name_error")));
  click_response(window, "_Cancel");
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);

  f.relay.buzz_read_sidebar = "{\"channels\":[{\"channel_id\":\"" BUZZ_DM
    "\",\"unread\":true,\"mentions\":7,\"read_through_id\":null,\"latest_id\":null,"
    "\"threads\":[]}],\"next_cursor\":null}";
  GtkWidget *new_dm = buzz_widget(GTK_WIDGET(workspace_page), "buzz-dm-new");
  g_assert_true(gtk_widget_is_sensitive(new_dm));
  GtkWidget *sidebar_disclosure = buzz_widget(GTK_WIDGET(workspace_page), "buzz-dm-disclosure");
  g_assert_true(gtk_widget_get_visible(sidebar_disclosure));
  g_assert_true(gtk_label_get_wrap(GTK_LABEL(sidebar_disclosure)));
  g_assert_null(gh_buzz_workspace_member_name(workspace, hex_bob));
  nip29_store(&f.relay, buzz_pulse(&f, 0, "{\"display_name\":\"Workspace Bob\"}", NULL,
                                  gh_test_secret[KEY_BOB], 0));
  g_signal_emit_by_name(new_dm, "clicked");
  GtkWidget *picker_disclosure = buzz_widget(GTK_WIDGET(buzz_dialog(window)), "buzz-dm-disclosure");
  g_assert_true(gtk_widget_get_visible(picker_disclosure));
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(picker_disclosure)), ==,
                  gtk_label_get_text(GTK_LABEL(sidebar_disclosure)));
  GtkListView *picker = GTK_LIST_VIEW(buzz_widget(GTK_WIDGET(buzz_dialog(window)), "buzz-dm-roster"));
  UI_WAIT(has_label(GTK_WIDGET(picker), "Workspace Bob"));
  GtkSelectionModel *picks = gtk_list_view_get_model(picker);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(picks)), ==, 2);
  for (guint i = 0; i < 2; i++) {
    g_autoptr(GhBuzzMember) member = g_list_model_get_item(G_LIST_MODEL(picks), i);
    if (g_str_equal(gh_buzz_member_get_pubkey(member), hex_bob))
      g_assert_true(gtk_selection_model_select_item(picks, i, TRUE));
  }
  sqlite3 *owner_db = gh_store_get_db(f.core.store);
  guint owner_hydration_reads = 0;
  g_assert_cmpint(sqlite3_set_authorizer(owner_db, deny_owner_hydration, &owner_hydration_reads),
                  ==, SQLITE_OK);
  click_response(window, "_Open");
  UI_WAIT(gh_sidebar_page_get_selected(sidebar) != NULL);
  UI_WAIT(g_list_model_get_n_items(gh_buzz_workspace_get_dms(workspace)) == 1);
  g_assert_cmpint(sqlite3_set_authorizer(owner_db, NULL, NULL), ==, SQLITE_OK);
  g_assert_cmpuint(owner_hydration_reads, ==, 0);
  GhConversation *selected_dm = gh_sidebar_page_get_selected(sidebar);
  g_assert_nonnull(strstr(gh_conversation_get_room_id(selected_dm), BUZZ_DM));
  g_autoptr(GhNip29Room) dm_room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_DM);
  g_assert_cmpstr(gh_nip29_room_get_name(dm_room), ==, "Workspace Bob");
  g_assert_cmpstr(gh_conversation_get_title(selected_dm), ==, "Workspace Bob");
  g_autofree gchar *dm_badge = g_strdup_printf("%s · Unread · 7 mentions", gh_nip29_room_get_name(dm_room));
  UI_WAIT(has_label(GTK_WIDGET(workspace_page), dm_badge));
  g_assert_false(gtk_widget_get_visible(search_button));
  g_assert_true(gtk_widget_get_visible(attach));
  GtkWidget *disclosure = buzz_widget(GTK_WIDGET(content), "workspace_dm_privacy");
  g_assert_true(gtk_widget_get_visible(disclosure));
  g_assert_nonnull(strstr(gtk_label_get_text(GTK_LABEL(disclosure)), "Not end-to-end encrypted"));

  g_test_message("Render rich DM content and open its thread without adding a DM-list entry");
  NostrEvent *dm_root = buzz_thread_event(40002, nip29_now(&f.relay), BUZZ_DM,
    "{\"content\":\"<b>Private thread</b>\"}", NULL, NULL, NULL);
  g_autofree gchar *dm_root_id = g_strdup(nip29_event_id(dm_root));
  nip29_store(&f.relay, dm_root);
  UI_WAIT(gh_conversation_lookup_message(selected_dm, dm_root_id) != NULL);
  g_assert_cmpstr(gh_message_get_content(gh_conversation_lookup_message(selected_dm, dm_root_id)),
                  ==, "<b>Private thread</b>");
  guint dm_visible = g_list_model_get_n_items(gh_conversation_view_get_timeline(view));
  guint typing_before_dm = f.relay.buzz_typing_writes;
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(view), "win.buzz-thread", "(ss)",
    gh_conversation_get_room_id(selected_dm), dm_root_id));
  AdwDialog *dm_thread = buzz_dialog(window);
  g_assert_cmpstr(adw_dialog_get_title(dm_thread), ==, "Thread");
  GtkWidget *dm_draft = buzz_widget(GTK_WIDGET(dm_thread), "thread_draft");
  gtk_editable_set_text(GTK_EDITABLE(dm_draft), "Reply in the private thread");
  UI_WAIT(gtk_widget_is_sensitive(buzz_widget(GTK_WIDGET(dm_thread), "thread_send")));
  g_signal_emit_by_name(buzz_widget(GTK_WIDGET(dm_thread), "thread_send"), "clicked");
  UI_WAIT(g_list_model_get_n_items(G_LIST_MODEL(selected_dm)) == 2);
  g_autoptr(GhMessage) dm_echo = g_list_model_get_item(G_LIST_MODEL(selected_dm), 0);
  if (g_str_equal(gh_message_get_rumor_id(dm_echo), dm_root_id)) {
    g_clear_object(&dm_echo);
    dm_echo = g_list_model_get_item(G_LIST_MODEL(selected_dm), 1);
  }
  g_assert_cmpstr(gh_message_get_buzz_parent(dm_echo), ==, dm_root_id);
  UI_WAIT(nip29_stored(&f.relay, gh_message_get_rumor_id(dm_echo)));
  g_assert_cmpuint(f.relay.buzz_typing_writes, ==, typing_before_dm);
  g_assert_cmpuint(g_list_model_get_n_items(gh_conversation_view_get_timeline(view)), ==, dm_visible);
  g_assert_cmpuint(g_list_model_get_n_items(gh_buzz_workspace_get_dms(workspace)), ==, 1);
  adw_dialog_close(dm_thread);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);

  g_assert_true(gh_buzz_ui_show_channel_info(window, selected_dm));
  click_response(window, "_Add a Participant…");
  picker = GTK_LIST_VIEW(buzz_widget(GTK_WIDGET(buzz_dialog(window)), "buzz-dm-roster"));
  picks = gtk_list_view_get_model(picker);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(picks)), ==, 1);
  g_assert_true(gtk_selection_model_select_item(picks, 0, TRUE));
  click_response(window, "_Add");
  UI_WAIT(response_button(GTK_WIDGET(buzz_dialog(window)), "_Start Without History") &&
    gtk_widget_is_visible(GTK_WIDGET(response_button(GTK_WIDGET(buzz_dialog(window)), "_Start Without History"))));
  click_response(window, "_Start Without History");
  UI_WAIT(gh_sidebar_page_get_selected(sidebar) != selected_dm);
  GhConversation *moved_dm = gh_sidebar_page_get_selected(sidebar);
  g_assert_nonnull(strstr(gh_conversation_get_room_id(moved_dm), BUZZ_MOVED));
  g_assert_cmpuint(g_list_model_get_n_items(gh_buzz_workspace_get_dms(workspace)), ==, 2);
  g_assert_true(gh_buzz_ui_show_channel_info(window, moved_dm));
  click_response(window, "_Hide…");
  click_response(window, "_Hide");
  UI_WAIT(g_list_model_get_n_items(gh_buzz_workspace_get_dms(workspace)) == 1);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(content), "navigation.pop", NULL));
  g_assert_false(gtk_widget_get_visible(disclosure));
  GtkWidget *dm_list = buzz_widget(GTK_WIDGET(workspace_page), "buzz-dm-list");
  g_signal_emit_by_name(dm_list, "activate", 0u);
  g_assert_true(gh_sidebar_page_get_selected(sidebar) == selected_dm);
  g_assert_true(gtk_widget_get_visible(disclosure));
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(content), "navigation.pop", NULL));

  GtkWidget *joined = buzz_widget(GTK_WIDGET(workspace_page), "channel_list");
  g_signal_emit_by_name(joined, "activate", 0u);
  g_assert_true(gh_conversation_view_get_conversation(view) == conversation);
  f.relay.buzz_member = FALSE;
  gh_buzz_workspace_retry(workspace);
  UI_WAIT(gh_buzz_workspace_get_state(workspace) == GH_BUZZ_ACCESS_REMOVED);
  g_assert_null(gh_conversation_view_get_conversation(view));
  assert_status(workspace_page, "Access to this workspace was removed");

  f.relay.buzz_member = TRUE;
  f.relay.buzz_refusal = "auth-required: verification failed";
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.retry", NULL));
  UI_WAIT(gh_buzz_workspace_get_state(workspace) == GH_BUZZ_AUTH_REFUSED);
  assert_status(workspace_page, "This relay refused this account’s sign-in");
  g_settings_set_boolean(f.core.settings, "allow-local-network", FALSE);
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.retry", NULL));
  UI_WAIT(gh_buzz_workspace_get_state(workspace) == GH_BUZZ_OFFLINE);
  assert_status(workspace_page, "This workspace is offline");

  g_settings_set_boolean(f.core.settings, "allow-local-network", TRUE);
  f.relay.buzz_refusal = NULL;
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.retry", NULL));
  UI_WAIT(gh_buzz_workspace_get_state(workspace) == GH_BUZZ_READY);
  UI_WAIT(gh_buzz_admin_can_delete(workspace, room));
  g_signal_emit_by_name(joined, "activate", 0u);
  g_assert_true(gtk_widget_get_visible(search_button));
  g_assert_true(gtk_widget_activate_action(search_button, "win.buzz-search", NULL));
  search_entry = buzz_widget(GTK_WIDGET(buzz_dialog(window)), "buzz_search_entry");
  gtk_editable_set_text(GTK_EDITABLE(search_entry), "pending on deletion");
  guint before_delete_search = f.relay.buzz_search_reqs;
  g_signal_emit_by_name(search_entry, "activate");
  UI_WAIT(f.relay.buzz_search_reqs == before_delete_search + 1);
  g_autoptr(SoupWebsocketConnection) deleted_search = g_object_ref(f.relay.buzz_search_connection);
  g_test_message("Signed channel deletion closes a held search without EOSE");
  f.relay.buzz_admin_hold_state = TRUE;
  g_autoptr(GhNip29Op) send = test_admin_delete(workspace, room, &error);
  g_assert_no_error(error);
  g_assert_nonnull(send);
  UI_WAIT(gh_nip29_op_result_is_final(gh_nip29_op_get_result(send)));
  g_assert_cmpint(gh_nip29_op_get_result(send), ==, GH_NIP29_OP_ACCEPTED);
  g_assert_true(gh_nip29_room_get_buzz_access(room));
  g_assert_false(buzz_socket_closed(deleted_search));
  /* Keep the intent queued to verify the deletion, not an HTTP ACK, drops it. */
  g_assert_true(gh_buzz_workspace_set_read_sync(workspace, FALSE, &error));
  g_assert_no_error(error);
  gint64 deleted_room_id = gh_nip29_room_get_store_id(room);
  GhStoreBuzzReadRow before_delete_row = { .unread = 1, .mentions = 1, .latest_id = READ_ANCHOR };
  GhStoreBuzzReadIntent before_delete_intent = { .channel_id = BUZZ_CHAN, .message_id = READ_ANCHOR,
    .queued_at = gh_clock_get_real_time(f.core.clock) };
  g_assert_true(gh_store_buzz_put_read_row(f.core.store, deleted_room_id, &before_delete_row, &error));
  g_assert_true(gh_store_buzz_queue_read(f.core.store, f.relay.url, &before_delete_intent, &error));
  g_assert_no_error(error);
  buzz_admin_delete_state(&f.relay, BUZZ_CHAN, hex_alice);
  f.relay.buzz_admin_hold_state = FALSE;
  UI_WAIT(buzz_socket_closed(deleted_search));
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  UI_WAIT(g_list_model_get_n_items(gh_buzz_workspace_get_channels(workspace)) == 0);
  g_autoptr(GPtrArray) deleted_intents = read_intents(&f);
  g_assert_cmpuint(deleted_intents->len, ==, 0);
  g_autoptr(GPtrArray) deleted_rows = gh_store_buzz_list_read_rows(f.core.store, deleted_room_id, 26, NULL, &error);
  g_assert_no_error(error);
  g_assert_cmpuint(deleted_rows->len, ==, 0);
  g_assert_false(gh_nip29_room_get_buzz_access(room));
  g_assert_cmpint(gh_buzz_workspace_get_state(workspace), ==, GH_BUZZ_READY);
  g_assert_null(gh_conversation_view_get_conversation(view));
  g_assert_false(gtk_widget_get_visible(search_button));
  f.relay.hold_eose = TRUE;
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.browse", NULL));
  BuzzCatalog detached = { .relay = &f.relay };
  UI_WAIT(buzz_catalog_received(&detached));
  g_autoptr(SoupWebsocketConnection) detached_connection = g_object_ref(detached.connection);
  gh_buzz_ui_set_service(window, NULL, NULL, NULL);
  UI_WAIT(buzz_socket_closed(detached_connection));
  g_assert_null(gh_sidebar_page_get_panel(sidebar));
  g_assert_null(gh_conversation_view_get_conversation(view));
  g_assert_false(gtk_widget_get_visible(entrypoint));

  gh_buzz_ui_set_service(window, f.service, f.core.model, hex_alice);
  g_action_group_activate_action(G_ACTION_GROUP(window), "workspaces", NULL);
  GtkWidget *workspace_list = buzz_widget(GTK_WIDGET(gh_sidebar_page_get_panel(sidebar)), "workspace_list");
  g_signal_emit_by_name(workspace_list, "activate", 0u);
  workspace_page = gh_sidebar_page_get_panel(sidebar);
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(workspace_page), "buzz.remove", NULL));
  click_response(window, "_Remove");
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(f.service)), ==, 0);
  g_assert_cmpstr(adw_navigation_page_get_tag(gh_sidebar_page_get_panel(sidebar)), ==, "workspaces");

  gh_buzz_ui_set_service(window, NULL, NULL, NULL);
  g_assert_false(gtk_widget_get_visible(entrypoint));
  gtk_window_destroy(GTK_WINDOW(window));
  drain();
  send_stack_clear(&stack);
  GhTestSenders check = { &shared_bus, &f.core.mock };
  gh_test_spin_until(gh_test_signer_senders_closed, &check);
  gh_test_signer_down(&shared_bus, &f.core.mock);
  stack_keys_clear();
  nip29_relay_clear(&f.relay);
  gh_relay_net_install(NULL);
  g_object_unref(f.network);
  gtk_style_context_remove_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css));
}

#include "buzz-forum-ui-cases.h"

#undef UI_WAIT
