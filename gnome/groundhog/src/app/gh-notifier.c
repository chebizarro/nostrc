#include "gh-notifier.h"
#include "gh-display-name.h"
#include "gn-notify-owner.h"
#ifndef GH_NOTIFIER_CALLS
#define GH_NOTIFIER_CALLS 0
#endif
#if GH_NOTIFIER_CALLS
#include "gh-call-service.h"
#endif

#include <glib/gi18n.h>
#include <nostr-utils.h>
#include <nostr/nip19/nip19.h>
#include <pango/pango.h>
#include <stdlib.h>
#include <string.h>

#define NOTIFIER_DATA "groundhog-notifier"
#define KEY_ENABLED "notifications-enabled"
#define KEY_PRIVACY "notification-privacy"
#define KEY_SOUND "sound-enabled"
/* Earlier account generations whose account the stale toast may still name. */
#define MAX_STALE 16
#define NEVER G_MININT64

typedef enum { LEVEL_HIDDEN, LEVEL_SENDER, LEVEL_PREVIEW } Level;

/* The new incoming messages of one conversation that a notification counts. */
typedef struct {
  GhNotifier *self;
  gchar *room_id;
  GhConversation *conversation;
  GPtrArray *messages;  /* GhMessage, in message order */
  gboolean fresh;       /* at least one not-yet-notified retained message */
  GHashTable *fresh_messages; /* ids whose arrival can still trigger an alert */
  guint expiry;         /* GhClock timeout: the earliest expires_at among them */
  gint64 expiry_at;
} Room;

/* One notification id. */
typedef struct {
  GhNotifier *self;
  gchar *id;
  gint64 last_sent;     /* monotonic µs, NEVER */
  guint timer;          /* GhClock timeout of the next send */
  gboolean shown;
} Slot;

struct _GhNotifier {
  GObject parent_instance;
  GApplication *app;        /* weak */
  GSettings *settings;
  GhConversationStore *model;
  GhClock *clock;
  GhNotifierRoomStateFunc room_state;
  gpointer room_state_data;
  GSimpleAction *action;

  gboolean coordinate_delivery;
  GDBusConnection *owner_bus;
  gchar *intent_name;
  gchar *delivery_name;
  guint delivery_sub;
  gboolean delivery_owned;

  gchar *account;           /* the model's account, last seen */
  guint64 generation;       /* the targets' t: random base, +1 per account switch */
  GHashTable *stale;        /* guint64 generation -> account hex */
  GQueue stale_order;       /* guint64 *, oldest first */
  gint64 session_start;     /* unix seconds: the model bound the account */
  GhNotifierLastSeenFunc last_seen;
  gpointer last_seen_data;
  /* unix seconds: messages written before it are old history (N1); the
   * last-seen marker less the grace, or session_start without one. */
  gint64 notify_since;
  guint next_number;
  GHashTable *numbers;      /* room id -> number */
  GHashTable *number_rooms; /* number -> room id */
  GHashTable *rooms;        /* room id -> Room */
  GHashTable *slots;        /* id -> Slot */
  GhConversation *visible;
  gint64 last_sound;        /* monotonic µs, NEVER */
  gboolean store_locked;
  gboolean group_invitation_shown;
  gboolean notice_shown;
  GhWindow *window;         /* weak */
  GhSidebarPage *sidebar;   /* weak: the window's, which it clears before "destroy" */
  AdwNavigationSplitView *split; /* weak */
  gboolean (*do_not_disturb)(gpointer data);
  gpointer do_not_disturb_data;
  GObject *calls;           /* the GhCallService */
  GObject *ringing_call;    /* the GhCall whose notification shows */
  gchar *ringing_id;        /* its notification id */
  gboolean ringing;         /* the ringer */
  guint ring_timer;         /* GhClock timeout: the ring bound */
  gint64 ring_until;        /* monotonic µs: when the ringer stops at the latest */
  GPtrArray *missed_ids;    /* missed-call notification ids shown */
};

enum { SIGNAL_OPEN_CONVERSATION, SIGNAL_STALE_ACTIVATION, SIGNAL_PLAY_SOUND,
       SIGNAL_ANSWER_CALL, SIGNAL_RINGER, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(GhNotifier, gh_notifier, G_TYPE_OBJECT)

static void refresh(GhNotifier *self, gboolean ask_store);

/* ---- helpers ------------------------------------------------------------------- */

static gint64
now_unix(GhNotifier *self)
{
  return gh_clock_get_unix(self->clock);
}

static gboolean
enabled(GhNotifier *self)
{
  return g_settings_get_boolean(self->settings, KEY_ENABLED);
}

static gboolean
may_deliver(GhNotifier *self)
{
  return !self->coordinate_delivery ||
         (self->delivery_owned && !g_dbus_connection_is_closed(self->owner_bus));
}

/* Anything but a known level counts as hidden. */
static Level
level_of(GhNotifier *self)
{
  g_autofree gchar *value = g_settings_get_string(self->settings, KEY_PRIVACY);
  if (g_strcmp0(value, "preview") == 0)
    return LEVEL_PREVIEW;
  if (g_strcmp0(value, "sender") == 0)
    return LEVEL_SENDER;
  return LEVEL_HIDDEN;
}

/* "npub1…" of a lowercase hex pubkey, or "npub1abcde…wxyz" when short. */
static gchar *
npub_of(const gchar *hex, gboolean short_form)
{
  guint8 bytes[32];
  char *npub = NULL;
  if (!hex || strlen(hex) != 64 || !nostr_hex2bin(bytes, hex, sizeof bytes) ||
      nostr_nip19_encode_npub(bytes, &npub) != 0 || !npub)
    return NULL;
  gsize length = strlen(npub);
  gchar *out = short_form && length > 16 ? g_strdup_printf("%.10s…%s", npub, npub + length - 4)
                                         : g_strdup(npub);
  free(npub);
  return out;
}

static guint
number_of(GhNotifier *self, const gchar *room_id)
{
  gpointer number = g_hash_table_lookup(self->numbers, room_id);
  if (number)
    return GPOINTER_TO_UINT(number);
  guint assigned = self->next_number++;
  g_hash_table_insert(self->numbers, g_strdup(room_id), GUINT_TO_POINTER(assigned));
  g_hash_table_insert(self->number_rooms, GUINT_TO_POINTER(assigned), g_strdup(room_id));
  return assigned;
}

/* Requests always share the app-wide, count-only notification. */
static gchar *
slot_id_for(GhNotifier *self, Room *room, Level level)
{
  if (level == LEVEL_HIDDEN || gh_conversation_get_is_request(room->conversation))
    return g_strdup(GH_NOTIFIER_ID_MESSAGES);
  return g_strdup_printf(GH_NOTIFIER_ID_CONVERSATION_PREFIX "%u",
                         number_of(self, room->room_id));
}

static GhMessage *
room_newest(Room *room)
{
  return room->messages->len ? g_ptr_array_index(room->messages, room->messages->len - 1)
                             : NULL;
}

/* ---- rooms ----------------------------------------------------------------------- */

static void
room_free(gpointer data)
{
  Room *room = data;
  g_signal_handlers_disconnect_by_data(room->conversation, room->self);
  if (room->expiry)
    gh_clock_source_remove(room->self->clock, room->expiry);
  g_ptr_array_unref(room->messages);
  g_hash_table_unref(room->fresh_messages);
  g_object_unref(room->conversation);
  g_free(room->room_id);
  g_free(room);
}

static Slot *slot_get(GhNotifier *self, const gchar *id);
static void schedule(GhNotifier *self, Slot *slot);
static void withdraw_slot(GhNotifier *self, Slot *slot);

static gboolean
message_allowed(GhNotifier *self, GhMessage *message)
{
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  GhMessagePolicy *policy = gh_conversation_store_get_policy(self->model);
  if (!policy)
    return TRUE;
  GhMessageDisposition disposition;
  return gh_message_policy_classify(policy, message, &disposition, NULL) &&
         disposition == GH_MESSAGE_INCLUDE;
#else
  (void)self;
  (void)message;
  return TRUE; /* no account hide feature without encrypted storage */
#endif
}

/* Read, accepted (its messages move to their own id), or a message purged
 * from it. */
static void
on_room_changed(GhNotifier *self)
{
  if (gh_conversation_store_is_restoring_visibility(self->model))
    return;
  refresh(self, FALSE);
  GHashTableIter iter;
  Room *room;
  g_hash_table_iter_init(&iter, self->rooms);
  while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&room)) {
    if (!room->fresh)
      continue;
    g_autofree gchar *id = slot_id_for(self, room, level_of(self));
    schedule(self, slot_get(self, id));
  }
}

static Room *
room_get(GhNotifier *self, GhConversation *conversation)
{
  const gchar *room_id = gh_conversation_get_room_id(conversation);
  Room *room = g_hash_table_lookup(self->rooms, room_id);
  if (room && room->conversation == conversation)
    return room;
  room = g_new0(Room, 1);
  room->self = self;
  room->room_id = g_strdup(room_id);
  room->conversation = g_object_ref(conversation);
  room->messages = g_ptr_array_new_with_free_func(g_object_unref);
  room->fresh_messages = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  g_signal_connect_swapped(conversation, "notify::unread-count", G_CALLBACK(on_room_changed),
                           self);
  g_signal_connect_swapped(conversation, "notify::is-request", G_CALLBACK(on_room_changed),
                           self);
  g_signal_connect_swapped(conversation, "items-changed", G_CALLBACK(on_room_changed), self);
  g_hash_table_replace(self->rooms, room->room_id, room);
  return room;
}

static gboolean room_expired(gpointer data);

static void
room_arm_expiry(GhNotifier *self, Room *room)
{
  gint64 earliest = 0;
  for (guint i = 0; i < room->messages->len; i++) {
    gint64 expires = gh_message_get_expires_at(g_ptr_array_index(room->messages, i));
    if (expires > 0 && (earliest == 0 || expires < earliest))
      earliest = expires;
  }
  if (earliest == room->expiry_at && room->expiry)
    return;
  if (room->expiry)
    gh_clock_source_remove(self->clock, room->expiry);
  room->expiry = 0;
  room->expiry_at = earliest;
  if (!earliest)
    return;
  gint64 wait = MAX(earliest - now_unix(self), 0);
  room->expiry = gh_clock_timeout_add(self->clock, (guint64)wait * 1000, room_expired, room, NULL);
}

/* A counted message disappears: what named it is withdrawn (charter §3.7). */
static gboolean
room_expired(gpointer data)
{
  Room *room = data;
  GhNotifier *self = room->self;
  room->expiry = 0;
  g_autofree gchar *room_id = g_strdup(room->room_id);
  refresh(self, FALSE);
  /* Early (a clamped system-clock interval): wait for the rest. */
  Room *left = g_hash_table_lookup(self->rooms, room_id);
  if (left)
    room_arm_expiry(self, left);
  return G_SOURCE_REMOVE;
}

/* Mute and block, from the encrypted store; unreadable counts as muted. */
static gboolean
room_allowed(GhNotifier *self, Room *room)
{
  if (!self->room_state)
    return TRUE;
  GhNotifierRoomState state = { 0 };
  if (!self->room_state(self->room_state_data, room->room_id, &state))
    return FALSE;
  return !state.blocked && state.muted_until <= now_unix(self);
}

/* Drops what the notification may no longer count; FALSE when nothing is
 * left. A read message goes, whatever its place: one that arrived after the
 * room was read is unread even if it sorts before read ones (nostrc-
 * qp24.75), so the newest are not simply the unread ones. */
static gboolean
room_prune(GhNotifier *self, Room *room, gboolean ask_store)
{
  if (gh_conversation_store_lookup(self->model, room->room_id) != room->conversation ||
      room->conversation == self->visible)
    return FALSE; /* forgotten, another account's, or on screen */
  gint64 now = now_unix(self);
  for (guint i = room->messages->len; i-- > 0;) {
    GhMessage *message = g_ptr_array_index(room->messages, i);
    gint64 expires = gh_message_get_expires_at(message);
    if (!message_allowed(self, message) || (expires > 0 && expires <= now) ||
        (!gh_conversation_store_get_visibility_updating(self->model) &&
         !gh_conversation_lookup_message(room->conversation, gh_message_get_rumor_id(message)))) {
      g_autofree gchar *id = slot_id_for(self, room, level_of(self));
      Slot *slot = g_hash_table_lookup(self->slots, id);
      if (slot)
        withdraw_slot(self, slot);
      g_hash_table_remove(room->fresh_messages, gh_message_get_rumor_id(message));
      g_ptr_array_remove_index(room->messages, i);
    }
  }
  for (guint i = room->messages->len; i-- > 0;)
    if (!gh_conversation_is_unread(room->conversation, g_ptr_array_index(room->messages, i))) {
      g_hash_table_remove(room->fresh_messages, gh_message_get_rumor_id(room->messages->pdata[i]));
      g_ptr_array_remove_index(room->messages, i);
    }
  room->fresh = g_hash_table_size(room->fresh_messages) > 0;
  if (room->messages->len == 0)
    return FALSE;
  return !ask_store || room_allowed(self, room);
}

/* ---- slots ------------------------------------------------------------------------ */

static void
slot_free(gpointer data)
{
  Slot *slot = data;
  if (slot->timer)
    gh_clock_source_remove(slot->self->clock, slot->timer);
  g_free(slot->id);
  g_free(slot);
}

static Slot *
slot_get(GhNotifier *self, const gchar *id)
{
  Slot *slot = g_hash_table_lookup(self->slots, id);
  if (slot)
    return slot;
  slot = g_new0(Slot, 1);
  slot->self = self;
  slot->id = g_strdup(id);
  slot->last_sent = NEVER;
  g_hash_table_insert(self->slots, slot->id, slot);
  return slot;
}

/* The rooms an id counts now. */
static GPtrArray *
slot_rooms(GhNotifier *self, const gchar *id, Level level)
{
  GPtrArray *rooms = g_ptr_array_new();
  GHashTableIter iter;
  Room *room;
  g_hash_table_iter_init(&iter, self->rooms);
  while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&room)) {
    g_autofree gchar *room_slot = slot_id_for(self, room, level);
    if (g_str_equal(room_slot, id))
      g_ptr_array_add(rooms, room);
  }
  return rooms;
}

static void
withdraw_slot(GhNotifier *self, Slot *slot)
{
  if (!slot->shown)
    return;
  slot->shown = FALSE;
  if (self->app)
    g_application_withdraw_notification(self->app, slot->id);
}

/* A shown notification that counts nothing any more goes. One that counts
 * less is not sent again: that would alert again. */
static void
withdraw_empty(GhNotifier *self)
{
  Level level = level_of(self);
  GHashTableIter iter;
  Slot *slot;
  g_hash_table_iter_init(&iter, self->slots);
  while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&slot)) {
    if (!slot->shown)
      continue;
    g_autoptr(GPtrArray) rooms = slot_rooms(self, slot->id, level);
    if (rooms->len == 0)
      withdraw_slot(self, slot);
  }
}

static void
refresh(GhNotifier *self, gboolean ask_store)
{
  GHashTableIter iter;
  Room *room;
  g_hash_table_iter_init(&iter, self->rooms);
  while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&room))
    if (!room_prune(self, room, ask_store))
      g_hash_table_iter_remove(&iter);
  withdraw_empty(self);
}

/* Everything shown goes; pending messages are dropped. */
static void
clear_shown(GhNotifier *self)
{
  GHashTableIter iter;
  Slot *slot;
  g_hash_table_iter_init(&iter, self->slots);
  while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&slot))
    withdraw_slot(self, slot);
  g_hash_table_remove_all(self->slots);
  g_hash_table_remove_all(self->rooms);
  gh_notifier_withdraw_group_invitation(self);
  if (self->missed_ids) {
    for (guint i = 0; self->app && i < self->missed_ids->len; i++)
      g_application_withdraw_notification(self->app, self->missed_ids->pdata[i]);
    g_ptr_array_set_size(self->missed_ids, 0);
  }
}

/* ---- content ---------------------------------------------------------------------- */

static gboolean
is_line_break(gunichar c)
{
  return c == '\n' || c == '\r' || c == 0x0b || c == 0x0c || c == 0x85 || c == 0x2028 ||
         c == 0x2029;
}

/* One line: every run of line breaks (and the spaces around it) becomes one
 * space; other control characters are dropped. */
static gchar *
collapse_lines(const gchar *text)
{
  g_autofree gchar *valid = g_utf8_make_valid(text ? text : "", -1);
  GString *out = g_string_new(NULL);
  gboolean gap = FALSE;
  for (const gchar *p = valid; *p; p = g_utf8_next_char(p)) {
    gunichar c = g_utf8_get_char(p);
    if (is_line_break(c)) {
      gap = TRUE;
      continue;
    }
    if (c == '\t')
      c = ' ';
    else if (g_unichar_iscntrl(c))
      continue;
    if (gap) {
      if (g_unichar_isspace(c))
        continue;
      while (out->len && out->str[out->len - 1] == ' ')
        g_string_truncate(out, out->len - 1);
      if (out->len)
        g_string_append_c(out, ' ');
      gap = FALSE;
    }
    g_string_append_unichar(out, c);
  }
  return g_strstrip(g_string_free(out, FALSE));
}

/* At most max graphemes (extended grapheme clusters): a longer text keeps
 * max - 1 of them and ends with "…". */
static gchar *
truncate_graphemes(const gchar *text, guint max)
{
  glong n_chars = g_utf8_strlen(text, -1);
  if (n_chars <= (glong)max)
    return g_strdup(text);
  g_autofree PangoLogAttr *attrs = g_new0(PangoLogAttr, n_chars + 1);
  pango_get_log_attrs(text, -1, -1, pango_language_from_string("und"), attrs, n_chars + 1);
  guint graphemes = 0;
  glong keep = n_chars;
  for (glong i = 1; i <= n_chars; i++) {
    if (!attrs[i].is_cursor_position)
      continue;
    if (++graphemes == max - 1)
      keep = i;
  }
  if (graphemes <= max)
    return g_strdup(text);
  const gchar *end = g_utf8_offset_to_pointer(text, keep);
  g_autofree gchar *head = g_strndup(text, end - text);
  return g_strconcat(head, "…", NULL);
}

/* preview: the newest message's text, prefixed with its author in a group. */
static gchar *
preview_of(Room *room)
{
  GhMessage *message = room_newest(room);
  g_autofree gchar *shown = gh_message_dup_display_text(message);
  g_autofree gchar *text = collapse_lines(shown);
  if (!*text) {
    g_free(text);
    text = g_strdup(_("New message"));
  }
  const gchar *const *peers = gh_conversation_get_peers(room->conversation);
  const gboolean group =
    gh_conversation_get_backend(room->conversation) != GH_CONVERSATION_BACKEND_NIP17 ||
    (peers && peers[0] && peers[1]);
  g_autofree gchar *author = group
                               ? gh_display_name_for(gh_message_get_sender(message)) : NULL;
  g_autofree gchar *body = author ? g_strdup_printf(_("%s: %s"), author, text)
                                  : g_steal_pointer(&text);
  return truncate_graphemes(body, GH_NOTIFIER_PREVIEW_MAX);
}

static gchar *
count_text(guint total)
{
  return g_strdup_printf(ngettext("%u new message", "%u new messages", total), total);
}

static GNotification *
build(GhNotifier *self, Level level, const gchar *id, GPtrArray *rooms, guint total)
{
  GNotification *notification;
  Room *newest = NULL;
  for (guint i = 0; i < rooms->len; i++) {
    Room *room = g_ptr_array_index(rooms, i);
    if (!newest || gh_message_compare(room_newest(room), room_newest(newest)) > 0)
      newest = room;
  }
  if (g_str_equal(id, GH_NOTIFIER_ID_MESSAGES)) {
    /* Count only: no name, npub, subject or text. */
    notification = g_notification_new(_("New message"));
    g_autofree gchar *body = count_text(total);
    g_notification_set_body(notification, body);
  } else {
    notification = g_notification_new(gh_conversation_get_title(newest->conversation));
    g_autofree gchar *body = level == LEVEL_PREVIEW ? preview_of(newest)
                             : total == 1           ? g_strdup(_("New message"))
                                                    : count_text(total);
    g_notification_set_body(notification, body);
  }
  g_notification_set_category(notification, GH_NOTIFIER_CATEGORY);
  g_notification_set_priority(notification, G_NOTIFICATION_PRIORITY_NORMAL);
  if (rooms->len == 1)
    g_notification_set_default_action_and_target_value(notification, "app." GH_NOTIFIER_ACTION,
      g_variant_new("(tx)", self->generation, (gint64)number_of(self, newest->room_id)));
  return notification;
}

/* ---- sending -------------------------------------------------------------------------- */

static void
maybe_sound(GhNotifier *self)
{
  if (!g_settings_get_boolean(self->settings, KEY_SOUND))
    return;
  gint64 now = gh_clock_get_monotonic_time(self->clock);
  if (self->last_sound != NEVER &&
      now - self->last_sound < (gint64)GH_NOTIFIER_SOUND_INTERVAL_MS * 1000)
    return;
  self->last_sound = now;
  g_signal_emit(self, signals[SIGNAL_PLAY_SOUND], 0);
}

void
gh_notifier_notify_group_invitation(GhNotifier *self, const gchar *account,
                                    const gchar *inviter)
{
  g_return_if_fail(GH_IS_NOTIFIER(self));
  if (!self->app || self->store_locked || !enabled(self) || !account || !inviter ||
      g_strcmp0(account, gh_conversation_store_get_account(self->model)) != 0)
    return;
#if GROUNDHOG_HAVE_MESSAGE_POLICY
  GhMessagePolicy *policy = gh_conversation_store_get_policy(self->model);
  if (policy && (!gh_message_policy_is_loaded(policy) ||
                 gh_message_policy_hides_author(policy, inviter)))
    return;
#endif
  if (self->room_state) {
    g_autoptr(GPtrArray) peer = g_ptr_array_new();
    g_ptr_array_add(peer, (gpointer)account);
    g_autofree gchar *dm_room = gh_message_room_key_for_roster(inviter, peer, NULL);
    GhNotifierRoomState dm = { 0 };
    if (!dm_room || !self->room_state(self->room_state_data, dm_room, &dm) ||
        dm.blocked || dm.muted_until > now_unix(self))
      return;
  }

  /* A request carries no title, author, preview, or identifier from the invite. */
  g_autoptr(GNotification) notification = g_notification_new(_("New group invitation"));
  g_notification_set_category(notification, GH_NOTIFIER_CATEGORY);
  g_notification_set_priority(notification, G_NOTIFICATION_PRIORITY_NORMAL);
  g_application_send_notification(self->app, GH_NOTIFIER_ID_GROUP_INVITATION, notification);
  self->group_invitation_shown = TRUE;
  maybe_sound(self);
}

void
gh_notifier_withdraw_group_invitation(GhNotifier *self)
{
  g_return_if_fail(GH_IS_NOTIFIER(self));
  if (!self->group_invitation_shown)
    return;
  self->group_invitation_shown = FALSE;
  if (self->app)
    g_application_withdraw_notification(self->app, GH_NOTIFIER_ID_GROUP_INVITATION);
}

static void
flush(GhNotifier *self, Slot *slot)
{
  if (gh_conversation_store_get_visibility_updating(self->model))
    return; /* defer fresh arrivals until thread/content visibility is complete */
  refresh(self, TRUE);
  if (!self->app || !enabled(self) || !may_deliver(self))
    return;
  Level level = level_of(self);
  g_autoptr(GPtrArray) rooms = slot_rooms(self, slot->id, level);
  guint total = 0;
  gboolean fresh = FALSE;
  for (guint i = 0; i < rooms->len; i++) {
    Room *room = g_ptr_array_index(rooms, i);
    total += room->messages->len;
    fresh = fresh || room->fresh;
  }
  if (!fresh || total == 0)
    return;
  g_autoptr(GNotification) notification = build(self, level, slot->id, rooms, total);
  g_application_send_notification(self->app, slot->id, notification);
  for (guint i = 0; i < rooms->len; i++) {
    Room *room = rooms->pdata[i];
    room->fresh = FALSE;
    g_hash_table_remove_all(room->fresh_messages);
  }
  slot->shown = TRUE;
  slot->last_sent = gh_clock_get_monotonic_time(self->clock);
  maybe_sound(self);
}

static gboolean
slot_due(gpointer data)
{
  Slot *slot = data;
  slot->timer = 0;
  flush(slot->self, slot);
  return G_SOURCE_REMOVE;
}

/* On the next main-loop turn (a burst, and a read in the same turn, fold
 * in), and never sooner than GH_NOTIFIER_UPDATE_INTERVAL_MS after the last
 * send of the id. */
static void
schedule(GhNotifier *self, Slot *slot)
{
  if (slot->timer)
    return;
  gint64 wait_us = 0;
  if (slot->last_sent != NEVER)
    wait_us = slot->last_sent + (gint64)GH_NOTIFIER_UPDATE_INTERVAL_MS * 1000 -
              gh_clock_get_monotonic_time(self->clock);
  guint64 wait_ms = wait_us > 0 ? (guint64)(wait_us + 999) / 1000 : 0;
  slot->timer = gh_clock_timeout_add(self->clock, wait_ms, slot_due, slot, NULL);
}

/* ---- the locked-store notice (charter §3.4, NO-11) ---------------------------------- */

/* The notice names nothing (no account, sender or count), so only an
 * explicit "off" keeps it back (charter §5.3 B4). notifications-enabled is
 * false by default only until onboarding asks (PD-9); gating on that default
 * would leave background delivery stopped without a word (W14 review
 * non-blocking #1). */
static gboolean
notice_allowed(GhNotifier *self)
{
  if (enabled(self))
    return TRUE;
  g_autoptr(GVariant) chosen = g_settings_get_user_value(self->settings, KEY_ENABLED);
  return chosen == NULL;
}

static void
update_notice(GhNotifier *self)
{
  gboolean want = self->app && self->store_locked && !self->window && notice_allowed(self);
  if (want == self->notice_shown || !self->app)
    return;
  self->notice_shown = want;
  if (!want) {
    g_application_withdraw_notification(self->app, GH_NOTIFIER_ID_STORE_LOCKED);
    return;
  }
  /* Hidden level: no account, no count. Activating it opens the window,
   * whose locked state offers Unlock (the way back). */
  g_autoptr(GNotification) notice = g_notification_new(_("Unlock to receive messages"));
  g_notification_set_body(notice, _("Your keyring is locked, so Groundhog can't receive "
                                    "messages. Open Groundhog to unlock it."));
  g_notification_set_priority(notice, G_NOTIFICATION_PRIORITY_NORMAL);
  g_application_send_notification(self->app, GH_NOTIFIER_ID_STORE_LOCKED, notice);
}

/* ---- the model and settings --------------------------------------------------------- */

static void
remember_stale(GhNotifier *self, guint64 generation, const gchar *account)
{
  guint64 *key = g_new(guint64, 1);
  *key = generation;
  g_hash_table_replace(self->stale, key, g_strdup(account));
  g_queue_push_tail(&self->stale_order, key);
  while (g_queue_get_length(&self->stale_order) > MAX_STALE)
    g_hash_table_remove(self->stale, g_queue_pop_head(&self->stale_order));
}

/* N1 (nostrc-qp24.84): what came while Groundhog was not receiving is
 * notified when it was written after the account's last-seen marker (the
 * time by which everything the inbox relays had was received, less
 * GH_NOTIFIER_LAST_SEEN_GRACE); without a marker (a first session, or a
 * store that keeps none) only what was written since binding is, so old
 * history is never replayed. */
static void
sync_since(GhNotifier *self)
{
  gint64 last_seen = self->account && self->last_seen
                       ? self->last_seen(self->last_seen_data, self->account) : 0;
  self->notify_since = last_seen > 0
    ? MIN(self->session_start, last_seen - GH_NOTIFIER_LAST_SEEN_GRACE)
    : self->session_start;
}

static void
delivery_acquired(GDBusConnection *bus, const gchar *sender, const gchar *path,
                  const gchar *iface, const gchar *signal, GVariant *parameters,
                  gpointer data)
{
  (void)bus; (void)sender; (void)path; (void)iface; (void)signal; (void)parameters;
  GhNotifier *self = data;
  self->delivery_owned = TRUE;
  /* Do not replay messages from the interval in which the fallback
   * notifier owned delivery. The shared conversation model still has them. */
  self->notify_since = MAX(self->notify_since, now_unix(self) + 1);
}

static void
release_delivery(GhNotifier *self)
{
  self->delivery_owned = FALSE;
  if (!self->owner_bus)
    return;
  if (self->delivery_sub)
    g_dbus_connection_signal_unsubscribe(self->owner_bus, self->delivery_sub);
  self->delivery_sub = 0;
  gn_notify_release(self->owner_bus, self->delivery_name);
  g_clear_pointer(&self->delivery_name, g_free);
  gn_notify_release(self->owner_bus, self->intent_name);
  g_clear_pointer(&self->intent_name, g_free);
}

static void
claim_delivery(GhNotifier *self)
{
  if (!self->owner_bus)
    return;
  g_autofree gchar *intent = gn_notify_name(GN_NOTIFY_INTENT, self->account);
  if (!intent)
    return;
  self->delivery_name = gn_notify_name(GN_NOTIFY_DELIVERY, self->account);
  self->delivery_sub = g_dbus_connection_signal_subscribe(
    self->owner_bus, GN_NOTIFY_DBUS, GN_NOTIFY_DBUS, "NameAcquired", GN_NOTIFY_DBUS_PATH,
    self->delivery_name, G_DBUS_SIGNAL_FLAGS_NONE, delivery_acquired, self, NULL);
  /* Queue before advertising intent: the fallback must not be able to
   * release before RequestName reports that this is a takeover. */
  GnNotifyRequest reply = gn_notify_request(self->owner_bus, self->delivery_name, TRUE);
  if ((reply != GN_NOTIFY_PRIMARY_OWNER && reply != GN_NOTIFY_QUEUED) ||
      gn_notify_request(self->owner_bus, intent, FALSE) != GN_NOTIFY_PRIMARY_OWNER) {
    release_delivery(self);
    return;
  }
  self->intent_name = g_steal_pointer(&intent);
  if (reply == GN_NOTIFY_PRIMARY_OWNER) {
    self->delivery_owned = TRUE;
    g_dbus_connection_signal_unsubscribe(self->owner_bus, self->delivery_sub);
    self->delivery_sub = 0;
  }
}

/* The model switched accounts: withdraw every id, start a new generation. */
static void
sync_account(GhNotifier *self)
{
  const gchar *account = gh_conversation_store_get_account(self->model);
  if (g_strcmp0(account, self->account) == 0)
    return;
  clear_shown(self);
  release_delivery(self);
  g_hash_table_remove_all(self->numbers);
  g_hash_table_remove_all(self->number_rooms);
  self->next_number = 1;
  if (self->account)
    remember_stale(self, self->generation, self->account);
  g_free(self->account);
  self->account = g_strdup(account);
  self->generation++;
  self->session_start = now_unix(self);
  sync_since(self);
  claim_delivery(self);
  g_clear_object(&self->visible);
}

static void
on_message_added(GhNotifier *self, GhConversation *conversation, GhMessage *message)
{
  sync_account(self);
  if (!self->account || g_strcmp0(gh_message_get_account(message), self->account) != 0 ||
      !enabled(self) || !may_deliver(self) || gh_message_is_self(message) || conversation == self->visible ||
      gh_message_get_buzz_workflow_owner(message) ||
      !message_allowed(self, message))
    return;
  /* Old history: written before the last-seen marker (N1). What came while
   * Groundhog was not receiving but after it is new, and coalesces like
   * any burst (N2). */
  if (gh_message_get_created_at(message) < self->notify_since)
    return;
  gint64 expires = gh_message_get_expires_at(message);
  if (expires > 0 && expires <= now_unix(self))
    return;
  Room *room = room_get(self, conversation);
  guint position = room->messages->len;
  while (position > 0 &&
         gh_message_compare(g_ptr_array_index(room->messages, position - 1), message) > 0)
    position--;
  g_ptr_array_insert(room->messages, position, g_object_ref(message));
  g_hash_table_add(room->fresh_messages, g_strdup(gh_message_get_rumor_id(message)));
  room->fresh = TRUE;
  room_arm_expiry(self, room);
  g_autofree gchar *id = slot_id_for(self, room, level_of(self));
  schedule(self, slot_get(self, id));
}

static void
on_account(GhNotifier *self)
{
  sync_account(self);
}

static void
on_model_changed(GhNotifier *self)
{
  if (gh_conversation_store_is_restoring_visibility(self->model))
    return;
  if (g_hash_table_size(self->rooms))
    refresh(self, FALSE);
}

static void
on_visibility_updating(GhNotifier *self)
{
  gboolean updating = gh_conversation_store_get_visibility_updating(self->model);
  if (!updating)
    refresh(self, FALSE);
  GHashTableIter iter;
  Slot *slot;
  g_hash_table_iter_init(&iter, self->slots);
  while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&slot)) {
    if (updating)
      withdraw_slot(self, slot);
    else
      schedule(self, slot); /* fresh IDs only; never replay an already-sent alert */
  }
}

static void
on_enabled_changed(GhNotifier *self)
{
  if (!enabled(self))
    clear_shown(self);
  update_notice(self);
}

/* Later messages use the new level; what the old one showed goes now. */
static void
on_level_changed(GhNotifier *self)
{
  clear_shown(self);
}

/* ---- activation ----------------------------------------------------------------------- */

static void
on_open_conversation(GSimpleAction *action, GVariant *target, gpointer data)
{
  GhNotifier *self = data;
  guint64 generation = 0;
  gint64 number = 0;
  (void)action;
  g_variant_get(target, "(tx)", &generation, &number);
  sync_account(self);
  gboolean current = self->account && generation == self->generation;
  g_autoptr(GhConversation) conversation = NULL;
  g_autofree gchar *npub = NULL;
  if (current && number > 0 && number <= G_MAXUINT) {
    const gchar *room_id = g_hash_table_lookup(self->number_rooms,
                                               GUINT_TO_POINTER((guint)number));
    GhConversation *listed = room_id ? gh_conversation_store_lookup(self->model, room_id) : NULL;
    conversation = listed ? g_object_ref(listed) : NULL;
  } else if (!current) {
    npub = npub_of(g_hash_table_lookup(self->stale, &generation), FALSE);
  }
  g_object_ref(self);
  /* The window comes up (or to the front) first. */
  if (self->app)
    g_application_activate(self->app);
  if (!current)
    g_signal_emit(self, signals[SIGNAL_STALE_ACTIVATION], 0, npub);
  else if (conversation)
    g_signal_emit(self, signals[SIGNAL_OPEN_CONVERSATION], 0, conversation);
  g_object_unref(self);
}

static void
real_open_conversation(GhNotifier *self, GhConversation *conversation)
{
  if (!self->window || !self->sidebar)
    return;
  gh_window_open_item(self->window, conversation);
  gtk_window_present(GTK_WINDOW(self->window));
}

/* N7: the main list and a toast, never the other account's thread. */
static void
real_stale_activation(GhNotifier *self, const gchar *npub)
{
  GhWindow *window = self->window;
  if (!window || !self->sidebar || !self->split)
    return;
  gh_sidebar_page_set_show_requests(self->sidebar, FALSE);
  gh_sidebar_page_unselect(self->sidebar);
  adw_navigation_split_view_set_show_content(self->split, FALSE);
  AdwToast *toast = adw_toast_new(_("That notification was for another account"));
  if (npub) {
    adw_toast_set_button_label(toast, _("Switch"));
    adw_toast_set_action_name(toast, "account.select");
    adw_toast_set_action_target_value(toast, g_variant_new_string(npub));
  }
  adw_toast_overlay_add_toast(gh_window_get_toasts(window), toast);
  gtk_window_present(GTK_WINDOW(window));
}

/* The desktop's alert sound. */
static void
real_play_sound(GhNotifier *self)
{
  GdkDisplay *display = GTK_IS_APPLICATION(self->app) ? gdk_display_get_default() : NULL;
  if (display)
    gdk_display_beep(display);
}

/* ---- the window ------------------------------------------------------------------------ */

static void
update_visible(GhNotifier *self)
{
  GhWindow *window = self->window;
  GhConversation *visible = NULL;
  if (window && self->sidebar && self->split && gtk_widget_get_visible(GTK_WIDGET(window)) &&
      gtk_window_is_active(GTK_WINDOW(window)) && gh_window_get_content_visible(window)) {
    gpointer selected = gh_sidebar_page_get_selected(self->sidebar);
    if (GH_IS_CONVERSATION(selected))
      visible = selected;
  }
  gh_notifier_set_visible_conversation(self, visible);
}

static void
detach_window(GhNotifier *self)
{
  if (self->window)
    g_signal_handlers_disconnect_by_data(self->window, self);
  if (self->sidebar)
    g_signal_handlers_disconnect_by_data(self->sidebar, self);
  if (self->split)
    g_signal_handlers_disconnect_by_data(self->split, self);
  g_clear_weak_pointer(&self->window);
  g_clear_weak_pointer(&self->sidebar);
  g_clear_weak_pointer(&self->split);
}

static void
on_window_destroy(GhNotifier *self)
{
  detach_window(self);
  gh_notifier_set_visible_conversation(self, NULL);
  update_notice(self);
}

/* ---- calls (nostrc-mqrgk.7) ------------------------------------------------------ */

static const gchar *const CALL_ACTIONS[] = { "call-answer", "call-answer-video", "call-decline" };

static void
set_ringer(GhNotifier *self, gboolean on)
{
  if (!on && self->ring_timer) {
    gh_clock_source_remove(self->clock, self->ring_timer);
    self->ring_timer = 0;
  }
  if (self->ringing == on)
    return;
  self->ringing = on;
  g_signal_emit(self, signals[SIGNAL_RINGER], 0, on);
}

#if GH_NOTIFIER_CALLS
/* The accepted one-to-one private conversation with peer, or NULL. */
static GhConversation *
call_conversation(GhNotifier *self, const gchar *peer)
{
  GListModel *model = G_LIST_MODEL(self->model);
  for (guint i = 0; i < g_list_model_get_n_items(model); i++) {
    g_autoptr(GhConversation) c = g_list_model_get_item(model, i);
    const gchar *const *peers = gh_conversation_get_peers(c);
    if (gh_conversation_get_backend(c) == GH_CONVERSATION_BACKEND_NIP17 &&
        !gh_conversation_get_is_request(c) && peers && peers[0] && !peers[1] &&
        g_strcmp0(peers[0], peer) == 0)
      return c; /* the model keeps a reference */
  }
  return NULL;
}

/* The caller's name, only when the level allows it and they are accepted. */
static const gchar *
call_name(GhNotifier *self, GhCall *call)
{
  if (level_of(self) == LEVEL_HIDDEN)
    return NULL;
  GhConversation *conversation = call_conversation(self, gh_call_get_peer(call));
  return conversation ? gh_conversation_get_title(conversation) : NULL;
}

static void
withdraw_ringing(GhNotifier *self)
{
  if (self->ringing_id && self->app)
    g_application_withdraw_notification(self->app, self->ringing_id);
  g_clear_pointer(&self->ringing_id, g_free);
  g_clear_object(&self->ringing_call);
  set_ringer(self, FALSE);
}

static gboolean ring_bound(gpointer data);

static void
arm_ring_bound(GhNotifier *self)
{
  gint64 left = self->ring_until - gh_clock_get_monotonic_time(self->clock);
  self->ring_timer = gh_clock_timeout_add(self->clock, (guint64)MAX(left, 0) / 1000 + 1,
                                          ring_bound, self, NULL);
}

/* The clock may clamp a long interval: re-check the deadline. */
static gboolean
ring_bound(gpointer data)
{
  GhNotifier *self = data;
  self->ring_timer = 0;
  if (gh_clock_get_monotonic_time(self->clock) < self->ring_until)
    arm_ring_bound(self);
  else
    set_ringer(self, FALSE);
  return G_SOURCE_REMOVE;
}

static void
on_incoming_ring(GObject *service, GhCall *call, GhNotifier *self)
{
  (void)service;
  withdraw_ringing(self);
  if (!self->app)
    return;
  gboolean video = gh_call_get_call_type(call) == GH_CALL_VIDEO;
  const gchar *id = gh_call_get_id(call);
  if (notice_allowed(self)) {
    g_autoptr(GNotification) n = g_notification_new(video ? _("Incoming Video Call")
                                                           : _("Incoming Call"));
    const gchar *name = call_name(self, call);
    if (name) {
      g_autofree gchar *body = g_strdup_printf(video ? _("%s is calling with video")
                                                     : _("%s is calling"), name);
      g_notification_set_body(n, body);
    }
    g_notification_set_category(n, GH_NOTIFIER_CALL_CATEGORY);
    g_notification_set_priority(n, G_NOTIFICATION_PRIORITY_HIGH);
    g_notification_add_button_with_target_value(n, _("Decline"), "app.call-decline",
                                                g_variant_new_string(id));
    g_notification_add_button_with_target_value(n, _("Answer"), "app.call-answer",
                                                g_variant_new_string(id));
    if (video)
      g_notification_add_button_with_target_value(n, _("Answer With Video"),
                                                  "app.call-answer-video", g_variant_new_string(id));
    self->ringing_id = g_strconcat(GH_NOTIFIER_ID_CALL_PREFIX, id, NULL);
    g_application_send_notification(self->app, self->ringing_id, n);
  }
  self->ringing_call = g_object_ref(G_OBJECT(call));
  if (!self->do_not_disturb || !self->do_not_disturb(self->do_not_disturb_data)) {
    set_ringer(self, TRUE);
    self->ring_until = gh_clock_get_monotonic_time(self->clock) +
                       (gint64)GH_NOTIFIER_RING_SECONDS * G_USEC_PER_SEC;
    arm_ring_bound(self);
  }
}

static void
on_call_state(GObject *service, GhCall *call, GhNotifier *self)
{
  (void)service;
  if (G_OBJECT(call) == self->ringing_call && gh_call_get_state(call) != GH_CALL_RINGING)
    withdraw_ringing(self);
}

static void
on_missed_call(GObject *service, GhCall *call, GhNotifier *self)
{
  (void)service;
  if (G_OBJECT(call) == self->ringing_call)
    withdraw_ringing(self);
  if (!self->app || !notice_allowed(self))
    return;
  g_autoptr(GNotification) n = g_notification_new(_("Missed Call"));
  GhConversation *conversation = call_conversation(self, gh_call_get_peer(call));
  const gchar *name = call_name(self, call);
  if (name) {
    g_autofree gchar *body = g_strdup_printf(_("From %s"), name);
    g_notification_set_body(n, body);
  } else if (!conversation && level_of(self) != LEVEL_HIDDEN) {
    g_notification_set_body(n, _("From a message request"));
  }
  if (conversation)
    g_notification_set_default_action_and_target_value(n, "app." GH_NOTIFIER_ACTION,
      g_variant_new("(tx)", self->generation,
                    (gint64)number_of(self, gh_conversation_get_room_id(conversation))));
  g_notification_set_category(n, GH_NOTIFIER_MISSED_CATEGORY);
  g_notification_set_priority(n, G_NOTIFICATION_PRIORITY_NORMAL);
  gchar *id = g_strconcat(GH_NOTIFIER_ID_MISSED_PREFIX, gh_call_get_id(call), NULL);
  g_application_send_notification(self->app, id, n);
  g_ptr_array_add(self->missed_ids, id);
}

static void
on_call_action(GSimpleAction *action, GVariant *target, gpointer data)
{
  GhNotifier *self = data;
  const gchar *name = g_action_get_name(G_ACTION(action));
  const gchar *id = g_variant_get_string(target, NULL);
  GhCallService *service = self->calls ? GH_CALL_SERVICE(self->calls) : NULL;
  GhCall *call = service ? gh_call_service_get_current(service) : NULL;
  if (!call || g_strcmp0(gh_call_get_id(call), id) != 0 ||
      gh_call_get_state(call) != GH_CALL_RINGING) {
    /* A stale button (another call, or one already over). */
    if (self->app) {
      g_autofree gchar *stale = g_strconcat(GH_NOTIFIER_ID_CALL_PREFIX, id, NULL);
      g_application_withdraw_notification(self->app, stale);
    }
    return;
  }
  if (g_str_equal(name, "call-decline")) {
    gh_call_service_decline(service);
    return;
  }
  gboolean video = g_str_equal(name, "call-answer-video");
  g_object_ref(self);
  g_object_ref(call);
  if (self->app)
    g_application_activate(self->app); /* the window comes up first */
  gboolean handled = FALSE;
  g_signal_emit(self, signals[SIGNAL_ANSWER_CALL], 0, call, video, &handled);
  if (!handled && gh_call_get_state(call) == GH_CALL_RINGING &&
      (video || gh_call_get_call_type(call) == GH_CALL_VOICE))
    gh_call_service_answer(service, NULL);
  g_object_unref(call);
  g_object_unref(self);
}
#endif

void
gh_notifier_set_call_service(GhNotifier *self, GObject *service)
{
  g_return_if_fail(GH_IS_NOTIFIER(self));
#if GH_NOTIFIER_CALLS
  g_return_if_fail(service == NULL || GH_IS_CALL_SERVICE(service));
  if (self->calls == service)
    return;
  if (self->calls) {
    g_signal_handlers_disconnect_by_data(self->calls, self);
    withdraw_ringing(self);
    for (guint i = 0; self->app && i < G_N_ELEMENTS(CALL_ACTIONS); i++)
      g_action_map_remove_action(G_ACTION_MAP(self->app), CALL_ACTIONS[i]);
  }
  g_set_object(&self->calls, service);
  if (!service)
    return;
  g_signal_connect(service, "incoming-ring", G_CALLBACK(on_incoming_ring), self);
  g_signal_connect(service, "state-changed", G_CALLBACK(on_call_state), self);
  g_signal_connect(service, "missed-call", G_CALLBACK(on_missed_call), self);
  for (guint i = 0; self->app && i < G_N_ELEMENTS(CALL_ACTIONS); i++) {
    g_autoptr(GSimpleAction) action = g_simple_action_new(CALL_ACTIONS[i], G_VARIANT_TYPE_STRING);
    g_signal_connect(action, "activate", G_CALLBACK(on_call_action), self);
    g_action_map_add_action(G_ACTION_MAP(self->app), G_ACTION(action));
  }
  /* GSettings reports a change only for keys read since connecting. */
  (void)level_of(self);
#else
  (void)service;
#endif
}

gboolean
gh_notifier_get_ringing(GhNotifier *self)
{
  g_return_val_if_fail(GH_IS_NOTIFIER(self), FALSE);
  return self->ringing;
}

/* ---- GObject ------------------------------------------------------------------------- */

static void
gh_notifier_dispose(GObject *object)
{
  GhNotifier *self = GH_NOTIFIER(object);
  detach_window(self);
  gh_notifier_set_call_service(self, NULL);
  set_ringer(self, FALSE);
  if (self->model)
    g_signal_handlers_disconnect_by_data(self->model, self);
  if (self->settings)
    g_signal_handlers_disconnect_by_data(self->settings, self);
  clear_shown(self);
  self->store_locked = FALSE;
  update_notice(self);
  release_delivery(self);
  g_clear_object(&self->owner_bus);
  if (self->app) {
    g_action_map_remove_action(G_ACTION_MAP(self->app), GH_NOTIFIER_ACTION);
    if (g_object_get_data(G_OBJECT(self->app), NOTIFIER_DATA) == self)
      g_object_set_data(G_OBJECT(self->app), NOTIFIER_DATA, NULL);
    g_clear_weak_pointer(&self->app);
  }
  g_clear_object(&self->visible);
  G_OBJECT_CLASS(gh_notifier_parent_class)->dispose(object);
}

static void
gh_notifier_finalize(GObject *object)
{
  GhNotifier *self = GH_NOTIFIER(object);
  g_hash_table_unref(self->rooms);
  g_hash_table_unref(self->slots);
  g_hash_table_unref(self->numbers);
  g_hash_table_unref(self->number_rooms);
  g_hash_table_unref(self->stale);
  g_queue_clear(&self->stale_order);
  g_ptr_array_unref(self->missed_ids);
  g_clear_object(&self->action);
  g_clear_object(&self->settings);
  g_clear_object(&self->model);
  g_clear_pointer(&self->clock, gh_clock_unref);
  g_free(self->account);
  G_OBJECT_CLASS(gh_notifier_parent_class)->finalize(object);
}

static void
gh_notifier_class_init(GhNotifierClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->dispose = gh_notifier_dispose;
  object_class->finalize = gh_notifier_finalize;
  signals[SIGNAL_OPEN_CONVERSATION] = g_signal_new_class_handler("open-conversation",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, G_CALLBACK(real_open_conversation),
    NULL, NULL, NULL, G_TYPE_NONE, 1, GH_TYPE_CONVERSATION);
  signals[SIGNAL_STALE_ACTIVATION] = g_signal_new_class_handler("stale-activation",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, G_CALLBACK(real_stale_activation),
    NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  signals[SIGNAL_PLAY_SOUND] = g_signal_new_class_handler("play-sound",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, G_CALLBACK(real_play_sound),
    NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_ANSWER_CALL] = g_signal_new("answer-call", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, g_signal_accumulator_true_handled, NULL, NULL,
    G_TYPE_BOOLEAN, 2, G_TYPE_OBJECT, G_TYPE_BOOLEAN);
  signals[SIGNAL_RINGER] = g_signal_new("ringer", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_BOOLEAN);
}

static void
gh_notifier_init(GhNotifier *self)
{
  self->rooms = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, room_free);
  self->slots = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, slot_free);
  self->numbers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->number_rooms = g_hash_table_new_full(g_direct_hash, g_direct_equal, NULL, g_free);
  self->stale = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, g_free);
  g_queue_init(&self->stale_order);
  self->next_number = 1;
  self->last_sound = NEVER;
  self->missed_ids = g_ptr_array_new_with_free_func(g_free);
}

/* ---- public ------------------------------------------------------------------------------ */

GhNotifier *
gh_notifier_new(GApplication *app, const GhNotifierConfig *config)
{
  g_return_val_if_fail(G_IS_APPLICATION(app), NULL);
  g_return_val_if_fail(config != NULL, NULL);
  g_return_val_if_fail(G_IS_SETTINGS(config->settings), NULL);
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(config->conversations), NULL);
  GhNotifier *self = g_object_new(GH_TYPE_NOTIFIER, NULL);
  g_set_weak_pointer(&self->app, app);
  self->settings = g_object_ref(config->settings);
  self->model = g_object_ref(config->conversations);
  self->clock = config->clock ? gh_clock_ref(config->clock) : gh_clock_new_system();
  self->room_state = config->room_state;
  self->room_state_data = config->room_state_data;
  /* Unique to this notifier, so no earlier process's target is current. */
  self->generation = ((guint64)g_random_int() << 32 | g_random_int()) & G_MAXINT64;
  self->account = g_strdup(gh_conversation_store_get_account(self->model));
  self->session_start = now_unix(self);
  self->last_seen = config->last_seen;
  self->last_seen_data = config->last_seen_data;
  self->do_not_disturb = config->do_not_disturb;
  self->do_not_disturb_data = config->do_not_disturb_data;
  sync_since(self);
  self->coordinate_delivery = config->coordinate_delivery;
  if (self->coordinate_delivery && g_application_get_is_registered(app)) {
    GDBusConnection *bus = g_application_get_dbus_connection(app);
    if (bus)
      self->owner_bus = g_object_ref(bus);
  }
  claim_delivery(self);

  self->action = g_simple_action_new(GH_NOTIFIER_ACTION, G_VARIANT_TYPE("(tx)"));
  g_signal_connect(self->action, "activate", G_CALLBACK(on_open_conversation), self);
  g_action_map_add_action(G_ACTION_MAP(app), G_ACTION(self->action));
  g_object_set_data(G_OBJECT(app), NOTIFIER_DATA, self);

  g_signal_connect_swapped(self->model, "message-added", G_CALLBACK(on_message_added), self);
  g_signal_connect_swapped(self->model, "notify::account", G_CALLBACK(on_account), self);
  g_signal_connect_swapped(self->model, "items-changed", G_CALLBACK(on_model_changed), self);
  g_signal_connect_swapped(self->model, "policy-changed", G_CALLBACK(on_model_changed), self);
  g_signal_connect_swapped(self->model, "visibility-changed", G_CALLBACK(on_model_changed), self);
  g_signal_connect_swapped(self->model, "notify::visibility-updating", G_CALLBACK(on_visibility_updating), self);
  g_signal_connect_swapped(self->settings, "changed::" KEY_ENABLED,
                           G_CALLBACK(on_enabled_changed), self);
  g_signal_connect_swapped(self->settings, "changed::" KEY_PRIVACY,
                           G_CALLBACK(on_level_changed), self);
  /* GSettings reports a change only for keys read since connecting. */
  (void)enabled(self);
  (void)level_of(self);
  return self;
}

GhNotifier *
gh_notifier_get_for_application(GApplication *app)
{
  g_return_val_if_fail(G_IS_APPLICATION(app), NULL);
  return g_object_get_data(G_OBJECT(app), NOTIFIER_DATA);
}

void
gh_notifier_set_visible_conversation(GhNotifier *self, GhConversation *conversation)
{
  g_return_if_fail(GH_IS_NOTIFIER(self));
  g_return_if_fail(!conversation || GH_IS_CONVERSATION(conversation));
  if (self->visible == conversation)
    return;
  g_set_object(&self->visible, conversation);
  if (conversation)
    refresh(self, FALSE);
}

GhConversation *
gh_notifier_get_visible_conversation(GhNotifier *self)
{
  g_return_val_if_fail(GH_IS_NOTIFIER(self), NULL);
  return self->visible;
}

void
gh_notifier_withdraw_message(GhNotifier *self, const gchar *message_id)
{
  g_return_if_fail(GH_IS_NOTIFIER(self));
  GHashTableIter iter;
  Room *room;
  g_hash_table_iter_init(&iter, self->rooms);
  while (g_hash_table_iter_next(&iter, NULL, (gpointer *)&room)) {
    for (guint i = room->messages->len; i-- > 0;) {
      GhMessage *message = room->messages->pdata[i];
      if (g_strcmp0(gh_message_get_rumor_id(message), message_id))
        continue;
      g_autofree gchar *id = slot_id_for(self, room, level_of(self));
      Slot *slot = g_hash_table_lookup(self->slots, id);
      if (slot)
        withdraw_slot(self, slot);
      g_hash_table_remove(room->fresh_messages, gh_message_get_rumor_id(message));
      g_ptr_array_remove_index(room->messages, i);
    }
    room->fresh = g_hash_table_size(room->fresh_messages) > 0;
    if (!room->messages->len)
      g_hash_table_iter_remove(&iter);
    else
      room_arm_expiry(self, room);
  }
  withdraw_empty(self);
}

void
gh_notifier_withdraw_conversation(GhNotifier *self, const gchar *room_id)
{
  g_return_if_fail(GH_IS_NOTIFIER(self));
  g_return_if_fail(room_id != NULL);
  if (g_hash_table_remove(self->rooms, room_id))
    withdraw_empty(self);
}

void
gh_notifier_set_store_locked(GhNotifier *self, gboolean locked)
{
  g_return_if_fail(GH_IS_NOTIFIER(self));
  self->store_locked = !!locked;
  if (locked)
    gh_notifier_withdraw_group_invitation(self);
  update_notice(self);
}

void
gh_notifier_attach_window(GhNotifier *self, GhWindow *window)
{
  g_return_if_fail(GH_IS_NOTIFIER(self));
  g_return_if_fail(GH_IS_WINDOW(window));
  detach_window(self);
  g_set_weak_pointer(&self->window, window);
  g_set_weak_pointer(&self->sidebar, gh_window_get_sidebar(window));
  g_set_weak_pointer(&self->split, gh_window_get_split(window));
  g_signal_connect_swapped(window, "notify::is-active", G_CALLBACK(update_visible), self);
  g_signal_connect_swapped(window, "notify::visible", G_CALLBACK(update_visible), self);
  g_signal_connect_swapped(window, "destroy", G_CALLBACK(on_window_destroy), self);
  g_signal_connect_swapped(self->sidebar, "notify::selected", G_CALLBACK(update_visible), self);
  g_signal_connect_swapped(self->split, "notify::show-content", G_CALLBACK(update_visible), self);
  g_signal_connect_swapped(self->split, "notify::collapsed", G_CALLBACK(update_visible), self);
  update_visible(self);
  /* The window shows a locked store itself. */
  update_notice(self);
}
