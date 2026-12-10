#include "gh-buzz-dm-ui.h" /* shared Workspace room entry point */

static void
buzz_test_forum_ui(void)
{
  groundhog_register_resource();
  BuzzFixture f = {0};
  buzz_up(&f);
  f.relay.buzz_member = f.relay.buzz_forum = TRUE;
  f.relay.buzz_forum_hold = TRUE;
  g_object_set_data(G_OBJECT(f.relay.server), BUZZ_CHAN, "forum");
  Nip29TestGroup *group = nip29_add_group(&f.relay, BUZZ_CHAN, "Forum");
  nip29_set_member(&f.relay, group, hex_alice, NULL);
  nip29_set_member(&f.relay, group, hex_bob, NULL);
  g_autoptr(GhBuzzWorkspace) workspace = buzz_add(&f);
  BuzzWait ready = { workspace, GH_BUZZ_READY };
  workflow_wait(workspace, "notify::state", G_CALLBACK(workflow_property_changed), buzz_state_is, &ready);
  BuzzCountWait rooms = { G_LIST_MODEL(f.core.service), 1 };
  workflow_wait(rooms.model, "items-changed", G_CALLBACK(workflow_items_changed), buzz_count_is, &rooms);
  g_autoptr(GhNip29Room) room = gh_nip29_service_lookup(f.core.service, f.relay.url, BUZZ_CHAN);
  RoomWait live = { room, GH_NIP29_READ_LIVE };
  workflow_wait(room, "notify::read-state", G_CALLBACK(workflow_property_changed), read_is, &live);

  g_autoptr(GtkApplication) app = gtk_application_new("org.nostr.Groundhog.ForumTest", G_APPLICATION_NON_UNIQUE);
  g_assert_true(g_application_register(G_APPLICATION(app), NULL, NULL));
  GhWindow *window = gh_window_new(app);
  gh_conversation_list_attach(window, f.core.model, f.core.settings);
  gh_buzz_ui_set_service(window, f.service, f.core.model, hex_alice);
  gtk_window_set_default_size(GTK_WINDOW(window), 360, 294);
  gtk_window_present(GTK_WINDOW(window));
  gh_buzz_ui_open_room(window, workspace, room);
  GtkWidget *forum = buzz_widget(GTK_WIDGET(window), "buzz_forum");
  g_assert_nonnull(forum);
  GObject *composer = G_OBJECT(gh_content_page_get_composer(gh_window_get_content(window)));
  g_assert_false(gtk_widget_get_visible(GTK_WIDGET(composer)));
  g_assert_false(gtk_widget_get_visible(buzz_widget(GTK_WIDGET(composer), "attach_button")));

  GtkWidget *create = buzz_widget(forum, "forum_new_post");
  g_signal_emit_by_name(create, "clicked");
  GtkTextView *draft = GTK_TEXT_VIEW(buzz_widget(forum, "forum_draft"));
  gtk_text_buffer_set_text(gtk_text_view_get_buffer(draft), "<b>Literal title</b>\nFull body", -1);
  g_signal_emit_by_name(buzz_widget(forum, "forum_publish"), "clicked");
  forum_wait_for_write(&f.relay);
  g_assert_false(has_label(forum, "<b>Literal title</b>"));
  forum_answer(&f.relay, TRUE);
  UI_WAIT(has_label(forum, "<b>Literal title</b>"));
  GtkListBox *posts = GTK_LIST_BOX(buzz_widget(forum, "forum_posts"));
  GtkListBoxRow *row = gtk_list_box_get_row_at_index(posts, 0);
  g_assert_nonnull(row);
  g_assert_true(has_label(GTK_WIDGET(row), "0 loaded comments"));
  g_signal_emit_by_name(posts, "row-activated", row);
  AdwDialog *post = buzz_dialog(window);
  g_assert_cmpstr(adw_dialog_get_title(post), ==, "Post");
  g_assert_true(has_label(GTK_WIDGET(post), "<b>Literal title</b>\nFull body"));
  g_assert_true(gtk_widget_get_visible(buzz_widget(GTK_WIDGET(post), "thread_attach")));
  GtkWidget *thread_draft = buzz_widget(GTK_WIDGET(post), "thread_draft");
  gtk_editable_set_text(GTK_EDITABLE(thread_draft), "A forum comment");
  g_signal_emit_by_name(buzz_widget(GTK_WIDGET(post), "thread_send"), "clicked");
  forum_wait_for_write(&f.relay);
  g_assert_cmpint(nostr_event_get_kind(f.relay.buzz_forum_pending), ==, 45003);
  g_assert_false(has_label(GTK_WIDGET(post), "A forum comment"));
  forum_answer(&f.relay, TRUE);
  UI_WAIT(has_label(GTK_WIDGET(post), "A forum comment"));
  GhMessage *root_message = g_object_get_data(G_OBJECT(row), "message");
  const gchar *root = gh_message_get_rumor_id(root_message);
  NostrTag *imeta = nostr_tag_new("imeta",
    "url /media/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.png",
    "m image/png", NULL);
  g_autoptr(GhNip29Op) attached = gh_nip29_room_send_buzz_media(room, root, root, "Attached comment", FALSE, imeta, NULL);
  nostr_tag_free(imeta);
  g_assert_nonnull(attached);
  forum_wait_for_write(&f.relay);
  g_assert_cmpint(nostr_event_get_kind(f.relay.buzz_forum_pending), ==, 45003);
  g_assert_null(buzz_widget(GTK_WIDGET(post), "buzz_save_attachment"));
  forum_answer(&f.relay, TRUE);
  UI_WAIT(buzz_widget(GTK_WIDGET(post), "buzz_save_attachment") != NULL);
  adw_dialog_close(post);
  UI_WAIT(adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL);
  UI_WAIT(has_label(GTK_WIDGET(row), "2 loaded comments"));
  GtkButton *up = response_button(GTK_WIDGET(row), "Vote Up");
  g_assert_nonnull(up);
  g_signal_emit_by_name(up, "clicked");
  forum_wait_for_write(&f.relay);
  g_assert_true(has_label(GTK_WIDGET(row), "Score: 0"));
  forum_answer(&f.relay, TRUE);
  UI_WAIT(has_label(GTK_WIDGET(row), "Score: 1 · You voted up"));

  NostrEvent *incoming = nip29_member_event(gh_test_secret[KEY_BOB], 45001,
    nip29_now(&f.relay), BUZZ_CHAN, "Received post with a file");
  nostr_tags_append(nostr_event_get_tags(incoming), nostr_tag_new("imeta",
    "url /media/0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef.png",
    "m image/png", NULL));
  g_assert_cmpint(nostr_event_sign(incoming, gh_test_secret[KEY_BOB]), ==, 0);
  nip29_store(&f.relay, incoming);
  UI_WAIT(has_label(forum, "Received post with a file"));
  g_assert_nonnull(buzz_widget(forum, "buzz_save_attachment"));

  NostrTags *members = nostr_tags_new(5, nostr_tag_new("d", BUZZ_CHAN, NULL),
    nostr_tag_new("t", "forum", NULL), nostr_tag_new("P", f.relay.pk, NULL),
    nostr_tag_new("p", hex_alice, "", "guest", NULL), nostr_tag_new("p", hex_bob, "", "member", NULL));
  nip29_store(&f.relay, nip29_relay_sign(&f.relay, 39002, members, NULL));
  UI_WAIT(gh_nip29_room_get_buzz_read_only(room));
  row = NULL;
  for (GtkWidget *child = gtk_widget_get_first_child(GTK_WIDGET(posts)); child;
       child = gtk_widget_get_next_sibling(child)) {
    GhMessage *item = g_object_get_data(G_OBJECT(child), "message");
    if (item && g_str_equal(gh_message_get_rumor_id(item), root)) {
      row = GTK_LIST_BOX_ROW(child);
      break;
    }
  }
  g_assert_nonnull(row);
  g_signal_emit_by_name(posts, "row-activated", row);
  post = buzz_dialog(window);
  g_assert_false(gtk_widget_get_visible(buzz_widget(GTK_WIDGET(post), "thread_attach")));
  g_assert_nonnull(buzz_widget(GTK_WIDGET(post), "buzz_save_attachment"));
  g_autoptr(GhBuzzMedia) media = gh_buzz_workspace_dup_media(workspace);
  g_autoptr(GFile) unused_file = g_file_new_for_path("unused-guest-file.png");
  BuzzMediaResult transfer = {0};
  gh_buzz_media_upload_async(media, room, unused_file, NULL, buzz_media_uploaded, &transfer);
  buzz_media_refused(&transfer, G_IO_ERROR, G_IO_ERROR_CANCELLED);

  gh_buzz_ui_set_service(window, NULL, NULL, NULL);
  g_assert_null(buzz_widget(GTK_WIDGET(window), "buzz_forum"));
  g_assert_true(gtk_widget_get_visible(GTK_WIDGET(composer)));
  gtk_window_destroy(GTK_WINDOW(window));
  drain();
  buzz_down(&f);
}
