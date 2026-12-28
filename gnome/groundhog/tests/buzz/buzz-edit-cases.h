typedef struct {
  gboolean done;
  GPtrArray *hits;
} BuzzProjectedHit;

static void
buzz_projected_hit_ready(GObject *source, GAsyncResult *result, gpointer data)
{
  BuzzProjectedHit *projected = data;
  g_autoptr(GError) error = NULL;
  projected->hits = gh_nip29_room_project_search_hits_finish(GH_NIP29_ROOM(source), result, &error);
  g_assert_no_error(error);
  projected->done = TRUE;
}

static gboolean
buzz_projected_hit_done(gpointer data)
{
  return ((BuzzProjectedHit *)data)->done;
}

static GhMessage *
buzz_project_hit(GhNip29Room *room, const gchar *wire)
{
  g_autoptr(GhMessage) raw = gh_nip29_room_decode_search_event(room, wire);
  if (!raw)
    return NULL;
  g_autoptr(GPtrArray) input = g_ptr_array_new();
  g_ptr_array_add(input, raw);
  BuzzProjectedHit projected = {0};
  gh_nip29_room_project_search_hits_async(room, input, NULL, buzz_projected_hit_ready, &projected);
  gh_test_spin_until(buzz_projected_hit_done, &projected);
  g_autoptr(GPtrArray) hits = projected.hits;
  return hits->len ? g_object_ref(hits->pdata[0]) : NULL;
}

/* Included after the Buzz relay/service and thread fixtures. */
#include "gh-store-buzz.h"

static GhNip29Room *
buzz_edit_up_with_reactions(BuzzFixture *f, GhBuzzWorkspace **workspace, Nip29Reactions *reactions)
{
  buzz_up_with_reactions(f, reactions);
  f->relay.buzz_member = TRUE;
  f->relay.buzz_edits = TRUE;
  Nip29TestGroup *group = nip29_add_group(&f->relay, BUZZ_CHAN, "Edit channel");
  nip29_set_member(&f->relay, group, hex_alice, NULL);
  nip29_set_member(&f->relay, group, hex_bob, "admin");
  *workspace = buzz_add(f);
  buzz_wait_state(*workspace, GH_BUZZ_READY);
  BuzzCountWait rooms = { G_LIST_MODEL(f->core.service), 1 };
  gh_test_spin_until(buzz_count_is, &rooms);
  GhNip29Room *room = gh_nip29_service_lookup(f->core.service, f->relay.url, BUZZ_CHAN);
  wait_read(room, GH_NIP29_READ_LIVE);
  return room;
}

static GhNip29Room *
buzz_edit_up(BuzzFixture *f, GhBuzzWorkspace **workspace)
{
  return buzz_edit_up_with_reactions(f, workspace, NULL);
}

static NostrEvent *
buzz_edit_signed(gint kind, gint64 at, const gchar *channel, const gchar *target,
                 const gchar *body, gboolean attachment, guint key)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_created_at(event, at);
  nostr_event_set_content(event, body);
  NostrTags *tags = nostr_tags_new(0);
  if (channel)
    nostr_tags_append(tags, nostr_tag_new("h", channel, NULL));
  if (target)
    nostr_tags_append(tags, nostr_tag_new("e", target, NULL));
  if (attachment)
    nostr_tags_append(tags, nostr_tag_new("imeta", "url /media/fixture", "m image/png", NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, gh_test_secret[key]), ==, 0);
  return event;
}

typedef struct {
  GhStore *store;
  gint64 room;
  const gchar *id;
} BuzzPendingWait;

static gboolean
buzz_edit_pending(gpointer data)
{
  BuzzPendingWait *wait = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GPtrArray) rows = gh_store_buzz_list_pending_evidence(wait->store, wait->room, wait->id, &error);
  g_assert_no_error(error);
  return rows && rows->len > 0;
}

static gboolean
buzz_pending_edit_by_id(gpointer data)
{
  BuzzPendingWait *wait = data;
  g_autofree gchar *json = gh_store_buzz_lookup_pending_edit_event(wait->store, wait->room, wait->id, NULL);
  return json != NULL;
}

static gboolean
buzz_edit_tombstoned(gpointer data)
{
  BuzzPendingWait *wait = data;
  gboolean deleted = FALSE;
  g_assert_true(gh_store_buzz_has_tombstone(wait->store, wait->room, wait->id, &deleted, NULL));
  return deleted;
}

typedef struct {
  GhConversation *conversation;
  const gchar *id, *body, *edit;
} BuzzEditWait;

static gboolean
buzz_edit_visible(gpointer data)
{
  BuzzEditWait *wait = data;
  GhMessage *message = gh_conversation_lookup_message(wait->conversation, wait->id);
  return message && !g_strcmp0(wait->body, gh_message_get_content(message)) &&
         !g_strcmp0(wait->edit, gh_message_get_buzz_edit_id(message));
}

static void
edit_projection_published(GhNip29Room *room, gpointer data)
{
  (void)room;
  *(gboolean *)data = TRUE;
}

static gboolean
edit_projection_finished(gpointer data)
{
  return *(gboolean *)data;
}

static int
deny_owner_edit_reads(void *data, int action, const char *table, const char *column,
                     const char *db, const char *trigger)
{
  (void)data; (void)column; (void)db; (void)trigger;
  return action == SQLITE_READ && !g_strcmp0(table, "messages") ? SQLITE_DENY : SQLITE_OK;
}

static void
buzz_test_edit_visibility_worker(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = NULL;
  g_autoptr(GhNip29Room) room = buzz_edit_up(&f, &workspace);
  g_autoptr(GError) error = NULL;
  g_assert_true(gh_store_exec(f.core.store,
    "INSERT INTO social_mutes(entry_key,tag_name,value,position,is_private) "
    "VALUES('word:filtered','word','filtered',0,1)", &error));
  g_autoptr(GhStoreConversations) direct = gh_store_conversations_new(f.core.store);
  g_assert_true(gh_store_conversations_attach(direct, f.core.model, 0, &error));
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.core.store, key, &error));
  g_assert_no_error(error);

  GhConversation *conversation = gh_conversation_store_lookup(f.core.model, gh_nip29_room_get_room_id(room));
  gint64 now = gh_clock_get_unix(f.core.clock);
  NostrEvent *original = buzz_edit_signed(9, now - 5, BUZZ_CHAN, NULL, "original", FALSE, KEY_BOB);
  g_autofree gchar *id = g_strdup(nip29_event_id(original));
  nip29_store(&f.relay, original);
  BuzzEditWait visible = { conversation, id, "original", NULL };
  gh_test_spin_until(buzz_edit_visible, &visible);

  sqlite3 *db = gh_store_get_db(f.core.store);
  g_assert_cmpint(sqlite3_set_authorizer(db, deny_owner_edit_reads, NULL), ==, SQLITE_OK);
  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.core.store);
  NostrEvent *hidden = buzz_edit_signed(9, now - 4, BUZZ_CHAN, NULL, "filtered", FALSE, KEY_BOB);
  g_autofree gchar *hidden_id = g_strdup(nip29_event_id(hidden));
  nip29_store(&f.relay, hidden);
  NostrEvent *fence = buzz_edit_signed(9, now - 4, BUZZ_CHAN, NULL, "after hidden", FALSE, KEY_BOB);
  BuzzEditWait settled = { conversation, nip29_event_id(fence), "after hidden", NULL };
  nip29_store(&f.relay, fence);
  gh_test_spin_until(buzz_edit_visible, &settled);
  g_assert_null(gh_conversation_lookup_message(conversation, hidden_id));

  gboolean projected = FALSE;
  gulong handler = g_signal_connect(room, "buzz-projection-changed", G_CALLBACK(edit_projection_published),
                                     &projected);
  nip29_store(&f.relay, buzz_edit_signed(40003, now - 4, BUZZ_CHAN, id, "filtered", FALSE, KEY_BOB));
  gh_test_spin_until(edit_projection_finished, &projected);
  g_assert_null(gh_conversation_lookup_message(conversation, id));

  projected = FALSE;
  NostrEvent *revealed = buzz_edit_signed(40003, now - 3, BUZZ_CHAN, id, "changed", FALSE, KEY_BOB);
  g_autofree gchar *edit_id = g_strdup(nip29_event_id(revealed));
  nip29_store(&f.relay, revealed);
  gh_test_spin_until(edit_projection_finished, &projected);
  visible.body = "changed";
  visible.edit = edit_id;
  g_assert_true(buzz_edit_visible(&visible));
  g_signal_handler_disconnect(room, handler);
  gh_store_gtk_guard_clear(&guard);
  g_assert_cmpint(sqlite3_set_authorizer(db, NULL, NULL), ==, SQLITE_OK);
  gh_store_conversations_close(direct);
  buzz_down(&f);
}

/* The relay can route by the target's channel even when there is no h tag
 * in the signed event. Send the real EVENT frame on the matching REQ. */
static void
buzz_send_tagless(Nip29Relay *relay, NostrEvent *event, NostrEvent *routing)
{
  g_autofree gchar *wire = nip29_event_json(event);
  guint sent = 0;
  for (guint i = 0; i < relay->subs->len; i++) {
    Nip29Sub *sub = relay->subs->pdata[i];
    if (nostr_filters_match(sub->filters, routing)) {
      g_autofree gchar *frame = g_strdup_printf("[\"EVENT\",\"%s\",%s]", sub->sub_id, wire);
      nip29_send(sub->connection, frame);
      sent++;
    }
  }
  g_assert_cmpuint(sent, >, 0);
}

static gint64
buzz_live_reaction_cursor(GhStore *store)
{
  drain(); /* dispatch the model completion's idle room snapshot */
  RoomSaveBarrier barrier = { .field = "reaction_cursor" };
  gh_store_submit_read(store, read_saved_room_cursor, room_cursor_read_done, &barrier, NULL);
  gh_test_spin_until(room_cursor_read_complete, &barrier);
  return barrier.cursor;
}

static void
buzz_test_live_control_worker(void)
{
  BuzzFixture f = {0};
  Nip29Reactions reactions = {0};
  g_autoptr(GhBuzzWorkspace) workspace = NULL;
  g_autoptr(GhNip29Room) room = buzz_edit_up_with_reactions(&f, &workspace, &reactions);
  g_autoptr(GBytes) key = fixture_key();
  g_assert_true(gh_store_enable_worker(f.core.store, key, NULL));

  gint64 at = gh_clock_get_unix(f.core.clock);
  NostrEvent *first = live_post(&f.relay, KEY_BOB, BUZZ_CHAN, "tagless target");
  NostrEvent *second = live_post(&f.relay, KEY_BOB, BUZZ_CHAN, "managed moderation target");
  NostrEvent *third = live_post(&f.relay, KEY_BOB, BUZZ_CHAN, "failed moderation target");
  NostrEvent *fourth = live_post(&f.relay, KEY_BOB, BUZZ_CHAN, "system moderation target");
  TextWait ready = { &f.core, room, "system moderation target" };
  gh_test_spin_until(text_listed, &ready);
  const gchar *first_id = nip29_event_id(first);
  const gchar *second_id = nip29_event_id(second);
  const gchar *third_id = nip29_event_id(third);

  g_auto(GhStoreGtkGuard) guard = gh_store_gtk_guard(f.core.store);
  g_autoptr(NostrEvent) routed = buzz_edit_signed(7, at + 1, BUZZ_CHAN, first_id, "+", FALSE, KEY_BOB);
  g_autoptr(NostrEvent) tagless = buzz_edit_signed(7, at + 1, NULL, first_id, "+", FALSE, KEY_BOB);
  buzz_send_tagless(&f.relay, tagless, routed);
  Nip29ReactionWait wait = { &reactions, first_id, 1 };
  gh_test_spin_until(nip29_reaction_reached, &wait);
  member_deletes(&f.relay, KEY_BOB, BUZZ_CHAN, nip29_event_id(tagless));
  wait.count = 0;
  gh_test_spin_until(nip29_reaction_reached, &wait);
  g_clear_pointer(&routed, nostr_event_free);
  g_clear_pointer(&tagless, nostr_event_free);

  routed = buzz_edit_signed(5, at + 2, BUZZ_CHAN, first_id, "", FALSE, KEY_BOB);
  tagless = buzz_edit_signed(5, at + 2, NULL, first_id, "", FALSE, KEY_BOB);
  buzz_send_tagless(&f.relay, tagless, routed);
  TextWait deleted = { &f.core, room, "tagless target" };
  gh_test_spin_until(text_unlisted, &deleted);

  /* Delivery commits the earlier EVENT before applying the relay's 9005. */
  NostrEvent *moderated = nip29_relay_sign(&f.relay, NOSTR_KIND_SIMPLE_GROUP_DELETE_EVENT,
    nostr_tags_new(2, nostr_tag_new("h", BUZZ_CHAN, NULL), nostr_tag_new("e", second_id, NULL)), NULL);
  nip29_store(&f.relay, moderated);
  TextWait moderated_wait = { &f.core, room, "managed moderation target" };
  gh_test_spin_until(text_unlisted, &moderated_wait);
  g_autofree gchar *system_notice = g_strdup_printf(
    "{\"type\":\"message_deleted\",\"target_event_id\":\"%s\"}", nip29_event_id(fourth));
  NostrEvent *successful = buzz_edit_signed(40099, at + 2, BUZZ_CHAN, NULL, system_notice, FALSE, KEY_BOB);
  g_assert_cmpint(nostr_event_sign(successful, f.relay.sk), ==, 0);
  nip29_store(&f.relay, successful);
  gh_test_spin_until(text_unlisted, &ready);
  gint64 baseline = buzz_live_reaction_cursor(f.core.store);
  g_assert_cmpint(baseline, >=, at + 2);
  gh_store_gtk_guard_clear(&guard);

  /* A failed write publishes nothing and freezes this REQ's reaction
   * checkpoint even if a later live event commits on the same REQ. */
  g_assert_true(gh_store_exec(f.core.store, "CREATE TRIGGER fail_buzz_control "
    "BEFORE INSERT ON buzz_event_tombstones "
    "BEGIN SELECT RAISE(ABORT, 'test moderation failure'); END", NULL));
  g_autofree gchar *notice =
    g_strdup_printf("{\"type\":\"message_deleted\",\"target_event_id\":\"%s\"}", third_id);
  NostrEvent *system = buzz_edit_signed(40099, baseline + 1, BUZZ_CHAN, NULL, notice, FALSE, KEY_BOB);
  g_assert_cmpint(nostr_event_sign(system, f.relay.sk), ==, 0);
  g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, "*could not store a group reaction or deletion*");
  guard = gh_store_gtk_guard(f.core.store);
  nip29_store(&f.relay, system);
  nip29_store(&f.relay, buzz_edit_signed(7, baseline + 2, BUZZ_CHAN, third_id, "+", FALSE, KEY_BOB));
  Nip29ReactionWait later = { &reactions, third_id, 1 };
  gh_test_spin_until(nip29_reaction_reached, &later);
  g_test_assert_expected_messages();
  g_assert_nonnull(listed_text(&f.core, room, "failed moderation target"));
  g_assert_cmpint(buzz_live_reaction_cursor(f.core.store), ==, baseline);
  gh_store_gtk_guard_clear(&guard);

  nip29_reactions_close(&f.core, &reactions);
  buzz_down(&f);
}

static gchar *buzz_edit_envelope(NostrEvent *original, NostrEvent *edit);

static gboolean
buzz_edit_head_held(gpointer data)
{
  return ((Nip29Relay *)data)->buzz_pending_edit_head != NULL;
}

static void
buzz_test_edit_fold(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = NULL;
  g_autoptr(GhNip29Room) room = buzz_edit_up(&f, &workspace);
  GhConversation *model = gh_conversation_store_lookup(f.core.model, gh_nip29_room_get_room_id(room));
  gint64 at = gh_clock_get_unix(f.core.clock);
  NostrEvent *original = buzz_edit_signed(9, at - 20, BUZZ_CHAN, NULL, "original", TRUE, KEY_BOB);
  g_autofree gchar *id = g_strdup(nip29_event_id(original));
  g_autofree gchar *upper = g_ascii_strup(id, -1);
  NostrEvent *older = buzz_edit_signed(40003, at - 10, BUZZ_CHAN, upper, "first", FALSE, KEY_BOB);
  g_autofree gchar *older_id = g_strdup(nip29_event_id(older));
  nip29_store(&f.relay, older);
  BuzzPendingWait pending = { .store = f.core.store, .id = id };
  g_assert_true(gh_store_find_conversation(f.core.store, GH_STORE_BACKEND_NIP29,
    gh_nip29_room_get_room_id(room), &pending.room, NULL));
  gh_test_spin_until(buzz_edit_pending, &pending);
  NostrEvent *gone = buzz_edit_signed(40003, at - 9, BUZZ_CHAN, id, "deleted pending edit", FALSE, KEY_BOB);
  g_autofree gchar *gone_id = g_strdup(nip29_event_id(gone));
  nip29_store(&f.relay, gone);
  /* Wait for the pending candidate by its event ID, not another edit of id. */
  BuzzPendingWait gone_wait = {f.core.store, pending.room, gone_id};
  gh_test_spin_until(buzz_pending_edit_by_id, &gone_wait);
  NostrEvent *routed = buzz_edit_signed(5, at - 8, BUZZ_CHAN, gone_id, "", FALSE, KEY_BOB);
  NostrEvent *tagless = buzz_edit_signed(5, at - 8, NULL, gone_id, "", FALSE, KEY_BOB);
  g_autofree gchar *tagless_wire = nip29_event_json(tagless);
  for (guint i = 0; i < f.relay.subs->len; i++) {
    Nip29Sub *sub = g_ptr_array_index(f.relay.subs, i);
    if (!nostr_filters_match(sub->filters, routed))
      continue;
    g_autofree gchar *frame = g_strdup_printf("[\"EVENT\",\"%s\",%s]", sub->sub_id, tagless_wire);
    nip29_send(sub->connection, frame);
  }
  nostr_event_free(routed);
  nostr_event_free(tagless);
  gh_test_spin_until(buzz_edit_tombstoned, &gone_wait);
  nip29_store(&f.relay, original);
  BuzzEditWait wait = {model, id, "first", older_id};
  gh_test_spin_until(buzz_edit_visible, &wait);
  guint unread = gh_conversation_get_unread_count(model), commits = 0;
  g_signal_connect(f.core.model, "message-committed", G_CALLBACK(buzz_thread_committed), &commits);
  NostrEvent *unauthorized = buzz_edit_signed(40003, at, BUZZ_CHAN, id, "forged", FALSE, KEY_CAROL);
  nip29_store(&f.relay, unauthorized);
  NostrEvent *a = buzz_edit_signed(40003, at - 5, BUZZ_CHAN, id, "tie A", TRUE, KEY_BOB);
  NostrEvent *b = buzz_edit_signed(40003, at - 5, BUZZ_CHAN, id, "", FALSE, KEY_BOB);
  gboolean a_wins = strcmp(nip29_event_id(a), nip29_event_id(b)) > 0;
  NostrEvent *winner = a_wins ? a : b, *other = a_wins ? b : a;
  g_autofree gchar *winner_id = g_strdup(nip29_event_id(winner));
  g_autofree gchar *other_id = g_strdup(nip29_event_id(other));
  const gchar *winner_body = a_wins ? "tie A" : "", *other_body = a_wins ? "" : "tie A";
  nip29_store(&f.relay, winner);
  nip29_store(&f.relay, other);
  wait.body = winner_body;
  wait.edit = winner_id;
  gh_test_spin_until(buzz_edit_visible, &wait);
  /* Exhaust the bounded inbox, then delete its known winner. The local
   * runner-up isn't safe to show until the strong lookup has answered. */
  g_assert_true(gh_store_begin(f.core.store, NULL));
  for (guint i = 0; i < GH_STORE_BUZZ_PENDING_LIMIT; i++) {
    gchar target[65];
    g_snprintf(target, sizeof target, "%064x", i);
    NostrEvent *event = buzz_edit_signed(40003, at - 1, BUZZ_CHAN, target, "pending", FALSE, KEY_BOB);
    g_autofree gchar *wire = nostr_event_serialize_compact(event);
    GhStoreBuzzEvidence evidence = {GH_STORE_BUZZ_EDIT, nip29_event_id(event), target, wire, at - 1, TRUE};
    g_assert_true(gh_store_buzz_put_evidence(f.core.store, pending.room, &evidence, NULL, NULL));
    nostr_event_free(event);
  }
  g_assert_true(gh_store_commit(f.core.store, NULL));
  gh_clock_fake_advance(f.core.clock, G_TIME_SPAN_SECOND);
  g_autofree gchar *overflow_id = g_strnfill(64, 'f');
  nip29_store(&f.relay, buzz_edit_signed(40003, at, BUZZ_CHAN, overflow_id, "overflow", FALSE, KEY_BOB));
  BuzzPendingWait overflow = {f.core.store, pending.room, overflow_id};
  gh_test_spin_until(buzz_edit_pending, &overflow);
  g_autofree gchar *head = buzz_edit_envelope(original, other);
  f.relay.buzz_edit_head_json = head;
  f.relay.buzz_hold_edit_head = TRUE;
  nip29_store(&f.relay, buzz_edit_signed(5, at + 1, BUZZ_CHAN, winner_id, "", FALSE, KEY_BOB));
  gh_test_spin_until(buzz_edit_head_held, &f.relay);
  g_assert_true(gh_nip29_service_reset_latest(f.core.service, model, NULL));
  GhMessage *withheld = gh_conversation_lookup_message(model, id);
  g_assert_true(gh_message_get_buzz_edit_unavailable(withheld));
  g_assert_null(gh_message_get_buzz_effective_json(withheld));
  g_autofree gchar *search_wire = nip29_event_json(original);
  g_autoptr(GhMessage) hit = buzz_project_hit(room, search_wire);
  g_assert_nonnull(hit);
  g_assert_true(gh_message_get_buzz_edit_unavailable(hit));
  g_clear_object(&hit);
  f.relay.buzz_hold_edit_head = FALSE;
  soup_server_message_unpause(f.relay.buzz_pending_edit_head);
  g_clear_object(&f.relay.buzz_pending_edit_head);
  wait.body = other_body;
  wait.edit = other_id;
  gh_test_spin_until(buzz_edit_visible, &wait);
  GhMessage *row = gh_conversation_lookup_message(model, id);
  g_assert_cmpstr(gh_conversation_get_preview(model), ==, other_body);
  g_assert_nonnull(strstr(gh_message_get_rumor_json(row), "original"));
  g_assert_cmpint(strstr(gh_message_get_buzz_edit_json(row), "imeta") != NULL, ==, !a_wins);
  g_assert_cmpuint(gh_conversation_get_unread_count(model), ==, unread);
  g_assert_cmpuint(commits, ==, 0);
  g_autoptr(GhStoreNip29BuzzMessage) stored = gh_store_nip29_get_buzz_message(f.core.store, pending.room, id, NULL);
  g_assert_cmpstr(stored->body, ==, other_body);
  hit = buzz_project_hit(room, search_wire);
  g_assert_nonnull(hit);
  g_assert_cmpstr(gh_message_get_content(hit), ==, other_body);
  g_assert_true(gh_nip29_service_reset_latest(f.core.service, model, NULL));
  g_assert_true(buzz_edit_visible(&wait));
  NostrEvent *removed = buzz_edit_signed(40003, at + 2, BUZZ_CHAN, id, "deleted before delivery", TRUE, KEY_BOB);
  g_autofree gchar *removed_id = g_strdup(nip29_event_id(removed));
  nip29_store(&f.relay, buzz_edit_signed(5, at + 3, BUZZ_CHAN, removed_id, "", FALSE, KEY_BOB));
  BuzzPendingWait pending_delete = { f.core.store, pending.room, removed_id };
  gh_test_spin_until(buzz_edit_pending, &pending_delete);
  nip29_store(&f.relay, removed);
  gh_test_spin_until(buzz_edit_tombstoned, &pending_delete);
  g_assert_true(buzz_edit_visible(&wait));
  g_autofree gchar *notice = g_strdup_printf("{\"type\":\"message_deleted\",\"target_event_id\":\"%s\"}", id);
  nip29_store(&f.relay, buzz_edit_signed(40099, at + 4, BUZZ_CHAN, NULL, notice, FALSE, KEY_BOB));
  NostrEvent *barrier = buzz_edit_signed(40003, at + 5, BUZZ_CHAN, id, "still here", FALSE, KEY_BOB);
  g_autofree gchar *barrier_id = g_strdup(nip29_event_id(barrier));
  nip29_store(&f.relay, barrier);
  BuzzEditWait still_here = {model, id, "still here", barrier_id};
  gh_test_spin_until(buzz_edit_visible, &still_here);
  NostrEvent *moderated = buzz_edit_signed(40099, at + 4, BUZZ_CHAN, NULL, notice, FALSE, KEY_BOB);
  g_assert_cmpint(nostr_event_sign(moderated, f.relay.sk), ==, 0);
  nip29_store(&f.relay, moderated);
  BuzzCountWait none = { G_LIST_MODEL(model), 0 };
  gh_test_spin_until(buzz_count_is, &none);
  gboolean deleted = FALSE;
  g_assert_true(gh_store_buzz_has_tombstone(f.core.store, pending.room, id, &deleted, NULL));
  g_assert_true(deleted);
  g_assert_null(gh_store_buzz_lookup_edit(f.core.store, pending.room, id, NULL));
  g_assert_null(buzz_project_hit(room, search_wire));
  NostrEvent *not_loaded = buzz_edit_signed(9, at, BUZZ_CHAN, NULL, "deleted before search", FALSE, KEY_BOB);
  g_autofree gchar *not_loaded_id = g_strdup(nip29_event_id(not_loaded));
  g_autofree gchar *not_loaded_wire = nip29_event_json(not_loaded);
  nostr_event_free(not_loaded);
  nip29_store(&f.relay, buzz_edit_signed(5, at + 5, BUZZ_CHAN, not_loaded_id, "", FALSE, KEY_BOB));
  BuzzPendingWait before_search = {f.core.store, pending.room, not_loaded_id};
  gh_test_spin_until(buzz_edit_pending, &before_search);
  g_assert_null(buzz_project_hit(room, not_loaded_wire));
  g_assert_false(buzz_edit_tombstoned(&before_search)); /* Search did not promote evidence. */

  NostrEvent *late = buzz_edit_signed(9, at, BUZZ_CHAN, NULL, "late original", FALSE, KEY_BOB);
  g_autofree gchar *late_id = g_strdup(nip29_event_id(late));
  nip29_store(&f.relay, buzz_edit_signed(40003, at + 1, BUZZ_CHAN, late_id, "expired evidence", FALSE, KEY_BOB));
  BuzzPendingWait before_expiry = {f.core.store, pending.room, late_id};
  gh_test_spin_until(buzz_edit_pending, &before_expiry);
  gh_clock_fake_advance(f.core.clock, G_TIME_SPAN_SECOND * GH_STORE_BUZZ_PENDING_TTL);
  g_autofree gchar *null_head = buzz_edit_envelope(late, NULL);
  f.relay.buzz_edit_head_json = null_head;
  f.relay.buzz_hold_edit_head = TRUE;
  nip29_store(&f.relay, late);
  gh_test_spin_until(buzz_edit_head_held, &f.relay);
  g_assert_true(gh_message_get_buzz_edit_unavailable(gh_conversation_lookup_message(model, late_id)));
  g_assert_false(buzz_edit_pending(&before_expiry));
  f.relay.buzz_hold_edit_head = FALSE;
  soup_server_message_unpause(f.relay.buzz_pending_edit_head);
  g_clear_object(&f.relay.buzz_pending_edit_head);
  BuzzEditWait resolved = {model, late_id, "late original", NULL};
  gh_test_spin_until(buzz_edit_visible, &resolved);
  buzz_down(&f);
}

typedef struct {
  gboolean done;
  GhNip29Op *op;
  GError *error;
  gchar *review_id, *review_body;
  guint attachments;
} BuzzSaveWait;

static void
buzz_edit_saved(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  BuzzSaveWait *wait = data;
  wait->op = gh_buzz_workspace_save_edit_finish(result, &wait->review_id, &wait->review_body,
                                                &wait->attachments, NULL, &wait->error);
  wait->done = TRUE;
}

static gboolean
buzz_edit_save_done(gpointer data)
{
  return ((BuzzSaveWait *)data)->done;
}

static gchar *
buzz_edit_envelope(NostrEvent *original, NostrEvent *edit)
{
  g_autofree gchar *original_wire = nostr_event_serialize_compact(original);
  g_autofree gchar *edit_wire = edit ? nostr_event_serialize_compact(edit) : NULL;
  return g_strdup_printf("{\"effective_edit\":1,\"original\":%s,\"edit\":%s}",
                         original_wire, edit_wire ? edit_wire : "null");
}

static void
buzz_test_edit_save(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = NULL;
  g_autoptr(GhNip29Room) room = buzz_edit_up(&f, &workspace);
  GhConversation *model = gh_conversation_store_lookup(f.core.model, gh_nip29_room_get_room_id(room));
  gint64 at = gh_clock_get_unix(f.core.clock);
  NostrEvent *original = buzz_edit_signed(9, at - 2, BUZZ_CHAN, NULL, "old", TRUE, KEY_ALICE);
  g_autofree gchar *id = g_strdup(nip29_event_id(original));
  nip29_store(&f.relay, original);
  BuzzEditWait visible = {model, id, "old", NULL};
  gh_test_spin_until(buzz_edit_visible, &visible);
  BuzzSaveWait wait = {0};
  gh_buzz_workspace_save_edit_async(workspace, room, id, NULL, "draft", FALSE, NULL, buzz_edit_saved, &wait);
  gh_test_spin_until(buzz_edit_save_done, &wait);
  g_assert_error(wait.error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA);
  g_clear_error(&wait.error);
  g_assert_null(wait.op);
  g_assert_cmpuint(f.relay.buzz_edit_writes, ==, 0);
  g_assert_cmpuint(f.relay.buzz_edit_queries, ==, 1);
  NostrEvent *head = buzz_edit_signed(40003, at, BUZZ_CHAN, id, "concurrent", TRUE, KEY_ALICE);
  g_autofree gchar *head_id = g_strdup(nip29_event_id(head));
  g_autofree gchar *response = buzz_edit_envelope(original, head);
  f.relay.buzz_edit_head_json = response;
  nostr_event_free(head);
  wait.done = FALSE;
  gh_buzz_workspace_save_edit_async(workspace, room, id, NULL, "draft", FALSE, NULL, buzz_edit_saved, &wait);
  gh_test_spin_until(buzz_edit_save_done, &wait);
  g_assert_no_error(wait.error);
  g_assert_null(wait.op);
  g_assert_cmpstr(wait.review_id, ==, head_id);
  g_assert_cmpstr(wait.review_body, ==, "concurrent");
  g_assert_cmpuint(wait.attachments, ==, 1);
  g_clear_pointer(&wait.review_id, g_free);
  g_clear_pointer(&wait.review_body, g_free);
  g_assert_cmpuint(f.relay.buzz_edit_writes, ==, 0);
  wait.done = FALSE;
  gh_buzz_workspace_save_edit_async(workspace, room, id, head_id, "draft", TRUE, NULL, buzz_edit_saved, &wait);
  gh_test_spin_until(buzz_edit_save_done, &wait);
  g_assert_no_error(wait.error);
  g_assert_nonnull(wait.op);
  g_autoptr(GhNip29Op) op = wait.op;
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  visible.body = "draft";
  visible.edit = gh_nip29_op_get_event_id(op);
  gh_test_spin_until(buzz_edit_visible, &visible);
  g_assert_cmpuint(f.relay.buzz_edit_queries, ==, 3);
  g_assert_cmpuint(f.relay.buzz_edit_writes, ==, 1);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(model)), ==, 1);
  g_assert_null(strstr(gh_nip29_op_get_signed_json(op), "imeta"));
  g_autoptr(GhNip29Op) refused = NULL;
  NostrEvent *accepted = nip29_last_received(&f.relay, 40003);
  g_autofree gchar *current_head = buzz_edit_envelope(original, accepted);
  nostr_event_free(accepted);
  f.relay.buzz_edit_head_json = current_head;
  f.relay.buzz_refuse_edit = TRUE;
  wait.done = FALSE;
  gh_buzz_workspace_save_edit_async(workspace, room, id, visible.edit, "refused", FALSE, NULL, buzz_edit_saved, &wait);
  gh_test_spin_until(buzz_edit_save_done, &wait);
  g_assert_no_error(wait.error);
  refused = wait.op;
  g_assert_nonnull(refused);
  wait_op(refused, GH_NIP29_OP_REJECTED);
  g_assert_false(gh_nip29_op_get_can_retry(refused));
  g_assert_true(buzz_edit_visible(&visible));

  f.relay.buzz_refuse_edit = FALSE;
  f.relay.buzz_drop_edit_ok = TRUE;
  wait.done = FALSE;
  gh_buzz_workspace_save_edit_async(workspace, room, id, visible.edit, "lost OK", FALSE, NULL, buzz_edit_saved, &wait);
  gh_test_spin_until(buzz_edit_save_done, &wait);
  g_assert_no_error(wait.error);
  g_autoptr(GhNip29Op) ambiguous = wait.op;
  g_assert_nonnull(ambiguous);
  wait_op(ambiguous, GH_NIP29_OP_NOT_SENT);
  g_assert_false(gh_nip29_op_get_can_retry(ambiguous));
  g_assert_true(buzz_edit_visible(&visible));
  NostrEvent *unacknowledged = nip29_last_received(&f.relay, 40003);
  g_autofree gchar *reconciled = buzz_edit_envelope(original, unacknowledged);
  nostr_event_free(unacknowledged);
  f.relay.buzz_edit_head_json = reconciled;
  wait.done = FALSE;
  gh_buzz_workspace_save_edit_async(workspace, room, id, visible.edit, "lost OK", FALSE, NULL, buzz_edit_saved, &wait);
  gh_test_spin_until(buzz_edit_save_done, &wait);
  g_assert_no_error(wait.error);
  g_assert_null(wait.op);
  g_assert_cmpstr(wait.review_id, ==, gh_nip29_op_get_event_id(ambiguous));
  g_assert_cmpstr(wait.review_body, ==, "lost OK");
  g_assert_cmpuint(f.relay.buzz_edit_writes, ==, 3);
  g_free(wait.review_id);
  g_free(wait.review_body);
  buzz_down(&f);
}

static gboolean
buzz_edit_archived(gpointer data)
{
  return gh_nip29_room_get_buzz_read_only(data);
}

static void
buzz_test_edit_archive(void)
{
  BuzzFixture f = {0};
  g_autoptr(GhBuzzWorkspace) workspace = NULL;
  g_autoptr(GhNip29Room) room = buzz_edit_up(&f, &workspace);
  Nip29TestGroup *group = g_hash_table_lookup(f.relay.groups, BUZZ_CHAN);
  g_assert_nonnull(group);
  gint64 at = gh_clock_get_unix(f.core.clock);
  NostrEvent *original = buzz_edit_signed(9, at - 1, BUZZ_CHAN, NULL, "before archive", FALSE, KEY_ALICE);
  nip29_store(&f.relay, original);
  f.core.mock.hold = TRUE;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNip29Op) op = gh_nip29_room_enqueue_buzz_edit(room, original, original,
                                                          "queued edit", FALSE, &error);
  g_assert_no_error(error);
  g_assert_nonnull(op);
  HeldWait held = { &f.core.mock, 1 };
  gh_test_spin_until(signer_held, &held);
  buzz_admin_extra(group, "archived", "true");
  nip29_publish_state(&f.relay, group);
  gh_test_spin_until(buzz_edit_archived, room);
  f.core.mock.hold = FALSE;
  gh_test_signer_release_all(&f.core.mock);
  g_assert_null(gh_nip29_room_enqueue_buzz_edit(room, original, original, "blocked", FALSE, &error));
  g_assert_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED);
  g_assert_null(gh_nip29_op_get_signed_json(op));
  g_assert_cmpuint(f.relay.buzz_edit_writes, ==, 0);
  buzz_admin_extra(group, "archived", "false");
  nip29_publish_state(&f.relay, group);
  wait_op(op, GH_NIP29_OP_ACCEPTED);
  g_assert_cmpuint(f.relay.buzz_edit_writes, ==, 1);
  buzz_down(&f);
}
