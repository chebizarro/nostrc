#include "gh-conversation-private.h"
#include "gh-display-name.h"
#include "gh-conversation-window.h"
#include "gh-agent-event.h"

#include <glib/gi18n.h>

#include <nostr-utils.h>
#include <nostr/nip19/nip19.h>
#include <stdlib.h>
#include <string.h>

#define PREVIEW_CHARS 80

struct _GhConversation {
  GObject parent_instance;
  gchar *account;
  gchar *room_id;
  GStrv participants;
  GStrv peers;
  GPtrArray *messages;       /* GhMessage, in gh_message_compare order */
  GHashTable *by_id;         /* rumor id (owned by the message) -> message */
  GhMessage *subject_source; /* latest loaded message with a subject tag */
  gchar *stored_subject;     /* the durable room name; used while no loaded
                              * message carries a subject */
  /* The read state (nostrc-qp24.75). A message from someone else is read
   * when it sorts at or before the reply boundary, or at or before the
   * marker and arrived (gh_message_get_seq()) by the time it was set: one
   * that arrives later is unread wherever its sender-claimed time sorts it.
   *  - The marker: the last message read on this device (shown, or an own
   *    message written here), with read_seq, the newest arrival it covered.
   *    It may lie in the unloaded older history.
   *  - The reply boundary: the newest own message another device wrote
   *    (relay-delivered): whatever sorts before it was read there. */
  gboolean has_marker;       /* FALSE: nothing read yet */
  gint64 marker_created_at;
  gchar *marker_id;
  guint64 read_seq;
  gboolean has_reply;
  gint64 reply_created_at;
  gchar *reply_id;
  guint unread;
  guint unread_older;        /* unread messages in the unloaded older history */
  /* Listed messages read on screen while older unread ones were still
   * unloaded (W13b review B1): [seen_first, seen_last] in the message order,
   * arrived by seen_seq. The marker cannot say "these are read, older ones
   * are not", so it stays put (and nothing is persisted) until the older
   * unread are listed; the range only keeps this session's count honest. */
  gboolean has_seen;
  gint64 seen_first_created_at;
  gchar *seen_first_id;
  gint64 seen_last_created_at;
  gchar *seen_last_id;
  guint64 seen_seq;
  gint64 pinned_rank;        /* 0: not pinned; else its place among pins (nostrc-qp24.86) */
  gint64 timer_seconds;      /* the disappearing timer after its last change */
  gint64 timer_changed_at;   /* when it last changed (0: never; nostrc-qp24.83) */
  GVariant *departures;
  gint64 departures_first, departures_last;
  guint64 departures_revision;
  gboolean departures_loaded, departures_pending, departures_starting;
  /* Durable paging: stored messages before the floor are not loaded. */
  gboolean has_older;
  gboolean has_newer;
  gboolean window_enabled;
  gboolean window_active;
  guint newer_arrivals;
  gint64 latest_activity;   /* sidebar activity survives trimming the newer edge */
  gchar *latest_id;          /* resolve same-second sidebar preview by store order */
  gboolean remote_older;
  gboolean history_partial;    /* an unpageable same-second boundary */
  gint64 floor_created_at;
  gchar *floor_id;
  gchar *fallback_title;     /* abbreviated npubs of the peers */
  gchar *contact_title;      /* the peers' cached display names (never a request's) */
  gchar *preview;
  gboolean has_own_message;
  gboolean accepted;
  gint64 opened_at;          /* an empty room the user opened: its activity */
  GhConversationStore *store; /* persists read state and acceptance; not a ref */
  GhConversationBackend backend;
  gboolean is_direct;
  gboolean visibility_updating;
};

enum {
  PROP_0,
  PROP_ROOM_ID,
  PROP_BACKEND,
  PROP_TITLE,
  PROP_SUBJECT,
  PROP_PREVIEW,
  PROP_LAST_ACTIVITY,
  PROP_UNREAD_COUNT,
  PROP_IS_REQUEST,
  PROP_PINNED,
  PROP_TIMER_SECONDS,
  PROP_TIMER_CHANGED_AT,
  PROP_IS_DIRECT,
  PROP_HAS_OLDER,
  PROP_HAS_NEWER,
  PROP_NEWER_ARRIVALS,
  PROP_HISTORY_PARTIAL,
  PROP_VISIBILITY_UPDATING,
  N_PROPS
};
static GParamSpec *props[N_PROPS];

static void gh_conversation_list_model_init(GListModelInterface *iface);

static guint departures_changed_signal;

G_DEFINE_FINAL_TYPE_WITH_CODE(GhConversation, gh_conversation, G_TYPE_OBJECT,
  G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, gh_conversation_list_model_init))

GType
gh_conversation_backend_get_type(void)
{
  static gsize type = 0;
  if (g_once_init_enter(&type)) {
    static const GEnumValue values[] = {
      { GH_CONVERSATION_BACKEND_NIP17, "GH_CONVERSATION_BACKEND_NIP17", "nip17" },
      { GH_CONVERSATION_BACKEND_NIP29, "GH_CONVERSATION_BACKEND_NIP29", "nip29" },
      { GH_CONVERSATION_BACKEND_MLS, "GH_CONVERSATION_BACKEND_MLS", "mls" },
      { 0, NULL, NULL }
    };
    g_once_init_leave(&type, g_enum_register_static(
      g_intern_static_string("GhConversationBackend"), values));
  }
  return type;
}

static void
visible_items_changed(GhConversation *self, guint at, guint removed, guint added)
{
  if (!self->visibility_updating)
    g_list_model_items_changed(G_LIST_MODEL(self), at, removed, added);
}

void
gh_conversation_set_visibility_updating(GhConversation *self, gboolean updating)
{
  if (self->visibility_updating == !!updating)
    return;
  guint n = self->messages->len;
  self->visibility_updating = !!updating;
  if (n)
    g_list_model_items_changed(G_LIST_MODEL(self), 0, updating ? n : 0, updating ? 0 : n);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_VISIBILITY_UPDATING]);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PREVIEW]);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SUBJECT]);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_UNREAD_COUNT]);
}

gboolean
gh_conversation_get_visibility_updating(GhConversation *self)
{
  return self->visibility_updating;
}

static GType
list_get_item_type(GListModel *model)
{
  (void)model;
  return GH_TYPE_MESSAGE;
}

static guint
list_get_n_items(GListModel *model)
{
  GhConversation *self = GH_CONVERSATION(model);
  return self->visibility_updating ? 0 : self->messages->len;
}

static gpointer
list_get_item(GListModel *model, guint position)
{
  GhConversation *self = GH_CONVERSATION(model);
  if (self->visibility_updating || position >= self->messages->len)
    return NULL;
  return g_object_ref(g_ptr_array_index(self->messages, position));
}

static void
gh_conversation_list_model_init(GListModelInterface *iface)
{
  iface->get_item_type = list_get_item_type;
  iface->get_n_items = list_get_n_items;
  iface->get_item = list_get_item;
}

/* A person by name when the kind 0 is cached (W33), else "npub1abcde…wxyz". */
static gchar *
abbreviated_npub(const gchar *pubkey_hex)
{
  return gh_display_name_for(pubkey_hex);
}

static gchar *
fallback_title(GhConversation *self)
{
  /* A group without a relay-signed name is shown by its id, never by who
   * happened to write in it. */
  g_autofree gchar *group_id = NULL;
  if (self->backend == GH_CONVERSATION_BACKEND_NIP29 &&
      gh_message_nip29_room_split(self->room_id, NULL, &group_id))
    return g_steal_pointer(&group_id);
  /* An encrypted group without a name: never its random id, never who wrote.
   * A Marmot DM (is_direct) falls through to the peer-npub path below. */
  if (self->backend == GH_CONVERSATION_BACKEND_MLS && !self->is_direct)
    /* TRANSLATORS: the title of an encrypted (MLS) group that has no name. */
    return g_strdup(_("Encrypted group"));
  if (!self->peers[0])
    return abbreviated_npub(self->account);
  g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; self->peers[i]; i++)
    g_ptr_array_add(names, abbreviated_npub(self->peers[i]));
  g_ptr_array_add(names, NULL);
  return g_strjoinv(", ", (gchar **)names->pdata);
}

static gchar *
preview_of(GhMessage *message)
{
  /* A file message previews as "Photo"/"File", never its URL. */
  g_autofree gchar *body = gh_message_dup_display_text(message);
  const gchar *newline = strchr(body, '\n');
  g_autofree gchar *line = newline ? g_strndup(body, newline - body) : g_strdup(body);
  if (!g_utf8_validate(line, -1, NULL))
    return g_strdup("");
  if (g_utf8_strlen(line, -1) <= PREVIEW_CHARS)
    return g_steal_pointer(&line);
  g_autofree gchar *cut = g_utf8_substring(line, 0, PREVIEW_CHARS);
  return g_strconcat(cut, "…", NULL);
}

GhConversation *
gh_conversation_new_for_message(GhMessage *message)
{
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  GhConversation *self = g_object_new(GH_TYPE_CONVERSATION, NULL);
  self->backend = gh_message_is_nip29(message) ? GH_CONVERSATION_BACKEND_NIP29
                  : gh_message_is_mls(message) ? GH_CONVERSATION_BACKEND_MLS
                                               : GH_CONVERSATION_BACKEND_NIP17;
  self->account = g_strdup(gh_message_get_account(message));
  self->room_id = g_strdup(gh_message_get_room_id(message));
  self->participants = g_strdupv((GStrv)gh_message_get_participants(message));
  g_autoptr(GStrvBuilder) peers = g_strv_builder_new();
  for (guint i = 0; self->participants[i]; i++)
    if (!g_str_equal(self->participants[i], self->account))
      g_strv_builder_add(peers, self->participants[i]);
  self->peers = g_strv_builder_end(peers);
  self->fallback_title = fallback_title(self);
  return self;
}

GhConversation *
gh_conversation_new_for_room(const gchar *account, const gchar *const *participants,
                             gint64 opened_at)
{
  g_return_val_if_fail(account != NULL && participants != NULL, NULL);
  g_return_val_if_fail(g_strv_contains(participants, account), NULL);
  GhConversation *self = g_object_new(GH_TYPE_CONVERSATION, NULL);
  self->backend = GH_CONVERSATION_BACKEND_NIP17;
  self->account = g_strdup(account);
  self->participants = g_strdupv((GStrv)participants);
  self->room_id = g_strjoinv(",", self->participants);
  g_autoptr(GStrvBuilder) peers = g_strv_builder_new();
  for (guint i = 0; self->participants[i]; i++)
    if (!g_str_equal(self->participants[i], self->account))
      g_strv_builder_add(peers, self->participants[i]);
  self->peers = g_strv_builder_end(peers);
  self->fallback_title = fallback_title(self);
  /* Starting a conversation is accepting it (charter §7.9). */
  self->accepted = TRUE;
  self->opened_at = MAX(opened_at, 0);
  return self;
}

GhConversation *
gh_conversation_new_nip29(const gchar *account, const gchar *room_id)
{
  g_return_val_if_fail(account != NULL, NULL);
  g_return_val_if_fail(gh_message_nip29_room_split(room_id, NULL, NULL), NULL);
  GhConversation *self = g_object_new(GH_TYPE_CONVERSATION, NULL);
  self->backend = GH_CONVERSATION_BACKEND_NIP29;
  self->account = g_strdup(account);
  self->room_id = g_strdup(room_id);
  self->participants = g_new0(gchar *, 2);
  self->participants[0] = g_strdup(account);
  self->peers = g_new0(gchar *, 1);
  self->fallback_title = fallback_title(self);
  return self;
}

GhConversation *
gh_conversation_new_mls(const gchar *account, const gchar *room_id)
{
  g_return_val_if_fail(account != NULL, NULL);
  g_return_val_if_fail(gh_message_mls_room_split(room_id, NULL), NULL);
  GhConversation *self = g_object_new(GH_TYPE_CONVERSATION, NULL);
  self->backend = GH_CONVERSATION_BACKEND_MLS;
  self->account = g_strdup(account);
  self->room_id = g_strdup(room_id);
  self->participants = g_new0(gchar *, 2);
  self->participants[0] = g_strdup(account);
  self->peers = g_new0(gchar *, 1);
  self->fallback_title = fallback_title(self);
  return self;
}

void
gh_conversation_set_name(GhConversation *self, const gchar *name)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  if (name && !*name)
    name = NULL;
  if (g_strcmp0(self->stored_subject, name) == 0)
    return;
  g_autofree gchar *old_subject = g_strdup(gh_conversation_get_subject(self));
  g_autofree gchar *old_title = g_strdup(gh_conversation_get_title(self));
  g_free(self->stored_subject);
  self->stored_subject = g_strdup(name);
  g_object_freeze_notify(G_OBJECT(self));
  if (g_strcmp0(old_subject, gh_conversation_get_subject(self)) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SUBJECT]);
  if (g_strcmp0(old_title, gh_conversation_get_title(self)) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
  g_object_thaw_notify(G_OBJECT(self));
}

/* <0, 0 or >0 as place a sorts before, at or after place b of the message
 * order. */
static gint
compare_places(gint64 a_created_at, const gchar *a_id, gint64 b_created_at, const gchar *b_id)
{
  if (a_created_at != b_created_at)
    return a_created_at < b_created_at ? -1 : 1;
  return strcmp(a_id, b_id);
}

/* <0, 0 or >0 as message sorts before, at or after the (created_at, id)
 * place of the message order. */
static gint
compare_place(GhMessage *message, gint64 created_at, const gchar *id)
{
  return compare_places(gh_message_get_created_at(message), gh_message_get_rumor_id(message),
                        created_at, id);
}

static gboolean
after_marker(GhConversation *self, GhMessage *message)
{
  return !self->has_marker ||
         compare_place(message, self->marker_created_at, self->marker_id) > 0;
}

/* See the read state in struct _GhConversation. */
static gboolean
is_read(GhConversation *self, GhMessage *message)
{
  if (gh_message_is_buzz_history(message))
    return TRUE;
  if (self->has_reply &&
      compare_place(message, self->reply_created_at, self->reply_id) <= 0)
    return TRUE;
  return self->has_marker &&
         compare_place(message, self->marker_created_at, self->marker_id) <= 0 &&
         gh_message_get_seq(message) <= self->read_seq;
}

static gboolean
is_unread(GhConversation *self, GhMessage *message)
{
  return !gh_agent_event_is_kind(gh_message_get_kind(message)) &&
         !gh_message_is_self(message) && !is_read(self, message);
}

static gboolean
in_seen(GhConversation *self, GhMessage *message)
{
  return self->has_seen &&
         compare_place(message, self->seen_first_created_at, self->seen_first_id) >= 0 &&
         compare_place(message, self->seen_last_created_at, self->seen_last_id) <= 0 &&
         gh_message_get_seq(message) <= self->seen_seq;
}

static void
clear_seen(GhConversation *self)
{
  self->has_seen = FALSE;
  g_clear_pointer(&self->seen_first_id, g_free);
  g_clear_pointer(&self->seen_last_id, g_free);
}

static void
set_marker(GhConversation *self, gint64 created_at, const gchar *id)
{
  gchar *copy = g_strdup(id);
  g_free(self->marker_id);
  self->marker_id = copy;
  self->marker_created_at = created_at;
  self->has_marker = TRUE;
}

static void
set_marker_to(GhConversation *self, GhMessage *message)
{
  set_marker(self, gh_message_get_created_at(message), gh_message_get_rumor_id(message));
}

static void
clear_marker(GhConversation *self)
{
  self->has_marker = FALSE;
  g_clear_pointer(&self->marker_id, g_free);
  self->marker_created_at = 0;
}

static void
set_reply(GhConversation *self, gint64 created_at, const gchar *id)
{
  gchar *copy = g_strdup(id);
  g_free(self->reply_id);
  self->reply_id = copy;
  self->reply_created_at = created_at;
  self->has_reply = TRUE;
}

static void
clear_reply(GhConversation *self)
{
  self->has_reply = FALSE;
  g_clear_pointer(&self->reply_id, g_free);
  self->reply_created_at = 0;
}

/* Everything the seen range held is now read by the marker itself. */
static void
absorb_seen(GhConversation *self)
{
  if (self->has_seen && self->has_marker && self->read_seq >= self->seen_seq &&
      compare_places(self->marker_created_at, self->marker_id, self->seen_last_created_at,
                     self->seen_last_id) >= 0)
    clear_seen(self);
}

/* An own message moves the read state: one written on this device (not
 * delivered by a relay) reads what had arrived before it and sorts before
 * it; one another device wrote reads whatever sorts before it (the reply
 * boundary). TRUE when something moved. */
static gboolean
note_own(GhConversation *self, GhMessage *message, gboolean delivered)
{
  if (delivered) {
    if (self->has_reply &&
        compare_place(message, self->reply_created_at, self->reply_id) <= 0)
      return FALSE;
    set_reply(self, gh_message_get_created_at(message), gh_message_get_rumor_id(message));
    return TRUE;
  }
  /* Unread messages are still in the unloaded older history: the marker
   * stays before them (nostrc-xn4b); gh_conversation_insert() reads what is
   * listed for this session only, as gh_conversation_mark_read() does. */
  if (self->unread_older > 0)
    return FALSE;
  gboolean later = after_marker(self, message);
  if (!later && compare_place(message, self->marker_created_at, self->marker_id) != 0)
    return FALSE; /* written before what was read: nothing new is read */
  if (later)
    set_marker_to(self, message);
  self->read_seq = MAX(self->read_seq, gh_message_get_seq(message));
  absorb_seen(self);
  return TRUE;
}

/* The newest arrival among the listed messages. */
static guint64
listed_seq(GhConversation *self)
{
  guint64 seq = 0;
  for (guint i = 0; i < self->messages->len; i++)
    seq = MAX(seq, gh_message_get_seq(g_ptr_array_index(self->messages, i)));
  return seq;
}

/* Reads exactly the listed messages for this session (W13b review B1): the
 * marker is neither moved nor persisted. The caller updates the count. */
static void
see_listed(GhConversation *self)
{
  if (self->messages->len == 0)
    return;
  GhMessage *first = g_ptr_array_index(self->messages, 0);
  GhMessage *last = g_ptr_array_index(self->messages, self->messages->len - 1);
  gchar *first_id = g_strdup(gh_message_get_rumor_id(first));
  gchar *last_id = g_strdup(gh_message_get_rumor_id(last));
  guint64 seq = listed_seq(self);
  clear_seen(self);
  self->has_seen = TRUE;
  self->seen_first_created_at = gh_message_get_created_at(first);
  self->seen_first_id = first_id;
  self->seen_last_created_at = gh_message_get_created_at(last);
  self->seen_last_id = last_id;
  self->seen_seq = seq;
}

/* First index whose message sorts after message. */
static guint
insertion_point(GhConversation *self, GhMessage *message)
{
  guint low = 0, high = self->messages->len;
  while (low < high) {
    guint mid = low + (high - low) / 2;
    if (gh_message_compare(g_ptr_array_index(self->messages, mid), message) <= 0)
      low = mid + 1;
    else
      high = mid;
  }
  return low;
}

/* Loaded unread messages: all of them (what the durable count covers), or
 * with skip_seen only those not read on screen (what the unread count
 * shows). *out_first (nullable) is the position of the first one counted,
 * the number of loaded messages when none is. Unread messages need not be
 * the newest: one that arrived after the read can sort before read ones. */
static guint
count_loaded_unread(GhConversation *self, gboolean skip_seen, guint *out_first)
{
  guint unread = 0, first = self->messages->len;
  for (guint i = self->messages->len; i-- > 0;) {
    GhMessage *message = g_ptr_array_index(self->messages, i);
    if (is_unread(self, message) && !(skip_seen && in_seen(self, message))) {
      unread++;
      first = i;
    }
  }
  if (out_first)
    *out_first = first;
  return unread;
}

static void
update_unread(GhConversation *self)
{
  guint unread = self->unread_older + count_loaded_unread(self, TRUE, NULL);
  if (unread == self->unread)
    return;
  self->unread = unread;
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_UNREAD_COUNT]);
}

static gboolean
belongs(GhConversation *self, GhMessage *message)
{
  return g_strcmp0(gh_message_get_room_id(message), self->room_id) == 0 &&
         g_strcmp0(gh_message_get_account(message), self->account) == 0 &&
         !g_hash_table_contains(self->by_id, gh_message_get_rumor_id(message));
}

/* Places message in order and updates what derives from the message list
 * (subject source, own-message flag, preview). Returns its position. */
static guint
place_message(GhConversation *self, GhMessage *message)
{
  guint position = insertion_point(self, message);
  g_ptr_array_insert(self->messages, position, g_object_ref(message));
  g_hash_table_insert(self->by_id, (gpointer)gh_message_get_rumor_id(message), message);
  if (gh_message_get_subject(message) &&
      (!self->subject_source || gh_message_compare(message, self->subject_source) > 0))
    self->subject_source = message;
  if (gh_message_is_self(message) &&
      !gh_agent_event_is_kind(gh_message_get_kind(message)))
    self->has_own_message = TRUE;
  if (!gh_agent_event_is_kind(gh_message_get_kind(message)) &&
      (!self->latest_id || compare_place(message, self->latest_activity,
                                         self->latest_id) > 0)) {
    self->latest_activity = gh_message_get_created_at(message);
    g_free(self->latest_id);
    self->latest_id = g_strdup(gh_message_get_rumor_id(message));
    g_free(self->preview);
    self->preview = preview_of(message);
  }
  return position;
}

void
gh_conversation_buzz_body_changed(GhConversation *self, GhMessage *message)
{
  if (g_strcmp0(self->latest_id, gh_message_get_rumor_id(message)) == 0) {
    g_free(self->preview);
    self->preview = preview_of(message);
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PREVIEW]);
  }
}

gboolean
gh_conversation_insert(GhConversation *self, GhMessage *message, gboolean delivered)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  g_return_val_if_fail(GH_IS_MESSAGE(message), FALSE);
  if (!belongs(self, message))
    return FALSE;
  gint64 last_activity = gh_conversation_get_last_activity(self);
  g_autofree gchar *old_subject = g_strdup(gh_conversation_get_subject(self));
  g_autofree gchar *old_title = g_strdup(gh_conversation_get_title(self));
  gboolean was_request = gh_conversation_get_is_request(self);
  if (self->window_enabled && self->messages->len >=
      (self->window_active ? GH_CONVERSATION_WINDOW_MAX : GH_CONVERSATION_WINDOW_OPEN))
    gh_conversation_window_trim(self, self->has_newer,
      (self->window_active ? GH_CONVERSATION_WINDOW_MAX - GH_CONVERSATION_WINDOW_PAGE :
                             GH_CONVERSATION_WINDOW_OPEN - 1));
  guint position = place_message(self, message);
  /* Replying implies having read what came before, but only what is listed
   * while unread older history is not (nostrc-xn4b). */
  if (gh_message_is_self(message) &&
      !gh_agent_event_is_kind(gh_message_get_kind(message)) &&
      !note_own(self, message, delivered) && !delivered && self->unread_older > 0)
    see_listed(self);
  gboolean subject_changed = g_strcmp0(old_subject, gh_conversation_get_subject(self)) != 0;
  gboolean newest = g_strcmp0(gh_message_get_rumor_id(message), self->latest_id) == 0;

  g_object_freeze_notify(G_OBJECT(self));
  visible_items_changed(self, position, 0, 1);
  if (subject_changed)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SUBJECT]);
  if (g_strcmp0(old_title, gh_conversation_get_title(self)) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
  if (newest)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PREVIEW]);
  if (gh_conversation_get_last_activity(self) != last_activity)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LAST_ACTIVITY]);
  if (was_request != gh_conversation_get_is_request(self))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_IS_REQUEST]);
  update_unread(self);
  g_object_thaw_notify(G_OBJECT(self));
  return TRUE;
}

typedef struct {
  GWeakRef room;
  guint64 revision;
} DepartureWindow;

static void
departure_window_free(gpointer data)
{
  DepartureWindow *window = data;
  g_weak_ref_clear(&window->room);
  g_free(window);
}

static void
departure_window_ready(GVariant *rows, const GError *error, gpointer data)
{
  DepartureWindow *window = data;
  g_autoptr(GhConversation) self = g_weak_ref_get(&window->room);
  if (!self)
    return;
  self->departures_pending = FALSE;
  if (!self->store)
    return;
  if (window->revision == self->departures_revision) {
    self->departures_loaded = error == NULL;
    if (!error && rows) {
      g_clear_pointer(&self->departures, g_variant_unref);
      self->departures = g_variant_ref(rows);
    }
    if (error) {
      if (!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        g_message("Groundhog could not read group departures: %s", error->message);
      return; /* retry on the next refresh, not a self-triggered loop */
    }
  }
  if (!self->departures_starting)
    g_signal_emit(self, departures_changed_signal, 0);
}

GVariant *
gh_conversation_load_departures(GhConversation *self)
{
  if (!self->store || gh_conversation_get_backend(self) != GH_CONVERSATION_BACKEND_MLS)
    return NULL;
  gint64 first = 0, last = G_MAXINT64;
  guint count = self->messages->len;
  if (count && gh_conversation_get_has_older(self))
    first = gh_message_get_created_at(self->messages->pdata[0]);
  if (count && gh_conversation_get_has_newer(self))
    last = gh_message_get_created_at(self->messages->pdata[count - 1]);
  if (first != self->departures_first || last != self->departures_last) {
    self->departures_first = first;
    self->departures_last = last;
    self->departures_revision++;
    self->departures_loaded = FALSE;
    g_clear_pointer(&self->departures, g_variant_unref);
  }
  if (!self->departures_loaded && !self->departures_pending) {
    DepartureWindow *window = g_new0(DepartureWindow, 1);
    g_weak_ref_init(&window->room, self);
    window->revision = self->departures_revision;
    self->departures_pending = self->departures_starting = TRUE;
    gh_conversation_store_load_departures(self->store, self, first, last, departure_window_ready,
                                          window, departure_window_free);
    self->departures_starting = FALSE;
  }
  return self->departures ? g_variant_ref(self->departures) :
    g_variant_ref_sink(g_variant_new_array(G_VARIANT_TYPE("(sx)"), NULL, 0));
}

void
gh_conversation_departures_changed(GhConversation *self)
{
  self->departures_revision++;
  self->departures_loaded = FALSE;
  g_signal_emit(self, departures_changed_signal, 0);
}

GListModel *
gh_conversation_watch_agent_activity(GhConversation *self)
{
  return self->store && gh_conversation_get_backend(self) == GH_CONVERSATION_BACKEND_NIP17
    ? gh_agent_activity_model_watch(gh_conversation_store_get_activity(self->store), self) : NULL;
}

void
gh_conversation_set_store(GhConversation *self, GhConversationStore *store)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  if (self->store != store) {
    if (self->store)
      gh_agent_activity_model_detach_room(gh_conversation_store_get_activity(self->store), self);
    self->departures_revision++;
    self->departures_loaded = FALSE;
    g_clear_pointer(&self->departures, g_variant_unref);
    self->store = store;
  }
}

gboolean
gh_conversation_remove(GhConversation *self, const gchar *rumor_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  GhMessage *found = rumor_id ? g_hash_table_lookup(self->by_id, rumor_id) : NULL;
  guint position = 0;
  if (!found || !g_ptr_array_find(self->messages, found, &position))
    return FALSE;
  gint64 last_activity = gh_conversation_get_last_activity(self);
  g_autofree gchar *old_subject = g_strdup(gh_conversation_get_subject(self));
  gboolean was_request = gh_conversation_get_is_request(self);
  /* The hash key is the message's own id: unhash before the list drops it. */
  g_autoptr(GhMessage) message = g_object_ref(found);
  g_hash_table_remove(self->by_id, gh_message_get_rumor_id(message));
  g_ptr_array_remove_index(self->messages, position);
  /* An own message accepted the room when it was added; has_own_message
   * stays set so the room does not turn back into a request. */
  if (self->subject_source == message) {
    self->subject_source = NULL;
    for (guint i = self->messages->len; i-- > 0 && !self->subject_source;) {
      GhMessage *candidate = g_ptr_array_index(self->messages, i);
      if (gh_message_get_subject(candidate))
        self->subject_source = candidate;
    }
  }
  gboolean newest = g_strcmp0(gh_message_get_rumor_id(message), self->latest_id) == 0;
  if (newest && !self->has_newer) {
    GhMessage *latest = NULL;
    for (guint i = self->messages->len; i-- > 0;) {
      GhMessage *candidate = g_ptr_array_index(self->messages, i);
      if (!gh_agent_event_is_kind(gh_message_get_kind(candidate))) {
        latest = candidate;
        break;
      }
    }
    self->latest_activity = latest ? gh_message_get_created_at(latest) : 0;
    g_free(self->latest_id);
    self->latest_id = latest ? g_strdup(gh_message_get_rumor_id(latest)) : NULL;
    g_free(self->preview);
    self->preview = latest ? preview_of(latest) : NULL;
  }

  g_object_freeze_notify(G_OBJECT(self));
  visible_items_changed(self, position, 1, 0);
  if (g_strcmp0(old_subject, gh_conversation_get_subject(self)) != 0) {
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SUBJECT]);
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
  }
  if (newest && !self->has_newer)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PREVIEW]);
  if (gh_conversation_get_last_activity(self) != last_activity)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LAST_ACTIVITY]);
  if (was_request != gh_conversation_get_is_request(self))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_IS_REQUEST]);
  update_unread(self);
  g_object_thaw_notify(G_OBJECT(self));
  return TRUE;
}

void
gh_conversation_restore(GhConversation *self, GPtrArray *messages,
                        const GhConversationState *state)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  g_return_if_fail(state != NULL);
  g_return_if_fail(!state->has_marker || state->marker_id);
  g_return_if_fail(!state->has_older || state->floor_id);
  gint64 last_activity = gh_conversation_get_last_activity(self);
  g_autofree gchar *old_subject = g_strdup(gh_conversation_get_subject(self));
  g_autofree gchar *old_title = g_strdup(gh_conversation_get_title(self));
  g_autofree gchar *old_preview = g_strdup(self->preview);
  gboolean was_request = gh_conversation_get_is_request(self);
  gboolean had_older = gh_conversation_get_has_older(self);
  gboolean older_page = FALSE;
  if (self->messages->len && messages && messages->len) {
    GhMessage *first = g_ptr_array_index(self->messages, 0);
    for (guint i = 0; i < messages->len; i++) {
      GhMessage *item = g_ptr_array_index(messages, i);
      if (GH_IS_MESSAGE(item) && gh_message_compare(item, first) < 0) {
        older_page = TRUE;
        break;
      }
    }
  }

  g_object_freeze_notify(G_OBJECT(self));
  for (guint i = 0; messages && i < messages->len; i++) {
    GhMessage *message = g_ptr_array_index(messages, i);
    if (!GH_IS_MESSAGE(message) || !belongs(self, message))
      continue;
    guint window_limit = self->window_active ? GH_CONVERSATION_WINDOW_MAX :
                                               GH_CONVERSATION_WINDOW_OPEN;
    if (self->window_enabled && self->messages->len >= window_limit)
      gh_conversation_window_trim(self, self->window_active && older_page,
                                  window_limit - GH_CONVERSATION_WINDOW_PAGE);
    guint position = place_message(self, message);
    visible_items_changed(self, position, 0, 1);
  }
  /* A request accepted in memory stays accepted even if persisting it failed. */
  self->accepted = self->accepted || state->accepted;
  if (state->has_marker)
    set_marker(self, state->marker_created_at, state->marker_id);
  else
    clear_marker(self);
  self->read_seq = state->read_seq;
  if (state->has_reply)
    set_reply(self, state->reply_created_at, state->reply_id);
  else
    clear_reply(self);
  absorb_seen(self);
  gboolean pinned_changed = (self->pinned_rank > 0) != (state->pinned_rank > 0);
  self->pinned_rank = MAX(state->pinned_rank, 0);
  gboolean timer_changed = self->timer_changed_at != state->timer_changed_at ||
                           self->timer_seconds != state->timer_seconds;
  self->timer_seconds = state->timer_seconds;
  self->timer_changed_at = MAX(state->timer_changed_at, 0);
  g_free(self->stored_subject);
  self->stored_subject = g_strdup(state->subject);
  g_free(self->floor_id);
  self->floor_id = state->has_older ? g_strdup(state->floor_id) : NULL;
  self->floor_created_at = state->has_older ? state->floor_created_at : 0;
  self->has_older = state->has_older;
  if (had_older != gh_conversation_get_has_older(self))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_OLDER]);
  guint loaded = count_loaded_unread(self, FALSE, NULL);
  self->unread_older = state->unread > loaded ? state->unread - loaded : 0;

  if (g_strcmp0(old_subject, gh_conversation_get_subject(self)) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SUBJECT]);
  if (g_strcmp0(old_title, gh_conversation_get_title(self)) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
  if (g_strcmp0(old_preview, self->preview) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PREVIEW]);
  if (gh_conversation_get_last_activity(self) != last_activity)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LAST_ACTIVITY]);
  if (was_request != gh_conversation_get_is_request(self))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_IS_REQUEST]);
  if (pinned_changed)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PINNED]);
  if (timer_changed) {
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TIMER_SECONDS]);
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TIMER_CHANGED_AT]);
  }
  update_unread(self);
  g_object_thaw_notify(G_OBJECT(self));
  if (self->window_enabled)
    gh_conversation_window_trim(self, self->window_active && older_page,
      self->window_active ? GH_CONVERSATION_WINDOW_MAX : GH_CONVERSATION_WINDOW_OPEN);
}

gboolean
gh_conversation_is_older_history(GhConversation *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  g_return_val_if_fail(GH_IS_MESSAGE(message), FALSE);
  if (self->has_older)
    return compare_place(message, self->floor_created_at, self->floor_id) < 0;
  if (self->window_enabled && !self->window_active &&
      self->messages->len >= GH_CONVERSATION_WINDOW_OPEN) {
    GhMessage *first = g_ptr_array_index(self->messages, 0);
    return gh_message_compare(message, first) < 0;
  }
  return FALSE;
}

void
gh_conversation_add_older_history(GhConversation *self, GhMessage *message, gboolean delivered)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  g_return_if_fail(GH_IS_MESSAGE(message));
  gboolean was_request = gh_conversation_get_is_request(self);
  if (!self->has_older && self->messages->len) {
    GhMessage *first = g_ptr_array_index(self->messages, 0);
    self->has_older = TRUE;
    self->floor_created_at = gh_message_get_created_at(first);
    g_free(self->floor_id);
    self->floor_id = g_strdup(gh_message_get_rumor_id(first));
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_OLDER]);
  }
  if (gh_message_is_self(message)) {
    self->has_own_message = TRUE;
    /* How many unloaded messages it read is the store's to say (sync). */
    if (note_own(self, message, delivered))
      self->unread_older = 0;
  } else if (is_unread(self, message)) {
    self->unread_older++;
  }
  g_object_freeze_notify(G_OBJECT(self));
  if (was_request != gh_conversation_get_is_request(self))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_IS_REQUEST]);
  update_unread(self);
  g_object_thaw_notify(G_OBJECT(self));
}

void
gh_conversation_sync_unread(GhConversation *self, guint unread)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  guint loaded = count_loaded_unread(self, FALSE, NULL);
  self->unread_older = unread > loaded ? unread - loaded : 0;
  update_unread(self);
}

gboolean
gh_conversation_get_has_newer(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  return self->has_newer;
}

guint
gh_conversation_get_newer_arrivals(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), 0);
  return self->newer_arrivals;
}

void
gh_conversation_window_set_has_newer(GhConversation *self, gboolean has_newer)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  has_newer = !!has_newer;
  if (self->has_newer != has_newer) {
    self->has_newer = has_newer;
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_NEWER]);
  }
  if (!has_newer && self->newer_arrivals) {
    self->newer_arrivals = 0;
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_NEWER_ARRIVALS]);
  }
}

gboolean
gh_conversation_get_newer_cursor(GhConversation *self, gint64 *created_at,
                                 const gchar **id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  if (self->messages->len == 0)
    return FALSE;
  GhMessage *last = g_ptr_array_index(self->messages, self->messages->len - 1);
  if (created_at)
    *created_at = gh_message_get_created_at(last);
  if (id)
    *id = gh_message_get_rumor_id(last);
  return TRUE;
}

/* Remove whole pages from the end opposite an active reader; an inactive room
 * keeps exactly its newest 30. Nothing is removed from the encrypted store. */
void
gh_conversation_window_trim(GhConversation *self, gboolean keep_older, guint limit)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  g_return_if_fail(limit > 0);
  if (self->messages->len <= limit)
    return;
  while (self->messages->len > limit) {
    guint count = MIN(GH_CONVERSATION_WINDOW_PAGE,
      !self->window_active && limit <= GH_CONVERSATION_WINDOW_OPEN
        ? self->messages->len - limit : self->messages->len - 1);
    guint start = keep_older ? self->messages->len - count : 0;
    for (guint i = 0; i < count; i++) {
      GhMessage *message = g_ptr_array_index(self->messages, start);
      if (is_unread(self, message) && !in_seen(self, message))
        self->unread_older++;
      if (self->subject_source == message)
        self->subject_source = NULL;
      g_hash_table_remove(self->by_id, gh_message_get_rumor_id(message));
      g_ptr_array_remove_index(self->messages, start);
    }
    visible_items_changed(self, start, count, 0);
  }
  if (keep_older) {
    gh_conversation_window_set_has_newer(self, TRUE);
  } else {
    GhMessage *first = g_ptr_array_index(self->messages, 0);
    self->has_older = TRUE;
    self->floor_created_at = gh_message_get_created_at(first);
    g_free(self->floor_id);
    self->floor_id = g_strdup(gh_message_get_rumor_id(first));
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_OLDER]);
  }
  update_unread(self);
  if (self->store)
    gh_conversation_store_reindex_window(self->store, self);
}

void
gh_conversation_window_enable(GhConversation *self)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  if (self->window_enabled)
    return;
  self->window_enabled = TRUE;
  if (!self->has_newer)
    gh_conversation_window_trim(self, FALSE, self->window_active ?
                                GH_CONVERSATION_WINDOW_MAX : GH_CONVERSATION_WINDOW_OPEN);
}

void
gh_conversation_window_set_active(GhConversation *self, gboolean active)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  self->window_active = !!active;
  if (!active && self->window_enabled && !self->has_newer)
    gh_conversation_window_trim(self, FALSE, GH_CONVERSATION_WINDOW_OPEN);
}

/* Merge a worker-read historical page without restoring stale room metadata
 * or replacing the read marker the user moved while SQL was in flight. */
void
gh_conversation_window_add_older(GhConversation *self, GPtrArray *messages, gboolean has_older,
                                 gint64 floor_at, const gchar *floor_id)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  g_return_if_fail(!has_older || floor_id);
  gboolean had_older = gh_conversation_get_has_older(self);
  guint limit = self->window_active ? GH_CONVERSATION_WINDOW_MAX : GH_CONVERSATION_WINDOW_OPEN;
  g_object_freeze_notify(G_OBJECT(self));
  for (guint i = 0; messages && i < messages->len; i++) {
    GhMessage *message = g_ptr_array_index(messages, i);
    if (!belongs(self, message) ||
        g_hash_table_contains(self->by_id, gh_message_get_rumor_id(message)))
      continue;
    if (self->window_enabled && self->messages->len >= limit)
      gh_conversation_window_trim(self, self->window_active, limit - GH_CONVERSATION_WINDOW_PAGE);
    guint position = place_message(self, message);
    if (is_unread(self, message) && !in_seen(self, message) && self->unread_older)
      self->unread_older--;
    visible_items_changed(self, position, 0, 1);
  }
  self->has_older = has_older;
  self->floor_created_at = has_older ? floor_at : 0;
  g_free(self->floor_id);
  self->floor_id = has_older ? g_strdup(floor_id) : NULL;
  if (had_older != gh_conversation_get_has_older(self))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_OLDER]);
  update_unread(self);
  g_object_thaw_notify(G_OBJECT(self));
  if (self->store)
    gh_conversation_store_reindex_window(self->store, self);
}

void
gh_conversation_window_add_newer(GhConversation *self, GPtrArray *messages,
                                 gboolean has_newer)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  guint incoming = 0;
  for (guint i = 0; messages && i < messages->len; i++) {
    GhMessage *message = g_ptr_array_index(messages, i);
    if (GH_IS_MESSAGE(message) && belongs(self, message))
      incoming++;
  }
  g_return_if_fail(incoming <= GH_CONVERSATION_WINDOW_MAX);
  if (incoming > 0 && self->messages->len + incoming > GH_CONVERSATION_WINDOW_MAX)
    gh_conversation_window_trim(self, FALSE, GH_CONVERSATION_WINDOW_MAX - incoming);
  for (guint i = 0; messages && i < messages->len; i++) {
    GhMessage *message = g_ptr_array_index(messages, i);
    if (!GH_IS_MESSAGE(message) || !belongs(self, message))
      continue;
    guint position = place_message(self, message);
    if (is_unread(self, message) && !in_seen(self, message) && self->unread_older)
      self->unread_older--;
    visible_items_changed(self, position, 0, 1);
  }
  gh_conversation_window_set_has_newer(self, has_newer);
  update_unread(self);
  if (self->store)
    gh_conversation_store_reindex_window(self->store, self);
}

void
gh_conversation_window_clear(GhConversation *self)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  guint n = self->messages->len;
  g_hash_table_remove_all(self->by_id);
  g_ptr_array_set_size(self->messages, 0);
  if (n)
    visible_items_changed(self, 0, n, 0);
  self->subject_source = NULL;
  self->latest_activity = 0;
  g_clear_pointer(&self->latest_id, g_free);
  g_clear_pointer(&self->preview, g_free);
  self->has_older = FALSE;
  g_clear_pointer(&self->floor_id, g_free);
  self->floor_created_at = 0;
  gh_conversation_window_set_has_newer(self, FALSE);
  if (self->store)
    gh_conversation_store_reindex_window(self->store, self);
}

void
gh_conversation_add_newer_history(GhConversation *self, GhMessage *message,
                                  gboolean delivered)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  g_return_if_fail(GH_IS_MESSAGE(message));
  if (gh_message_is_self(message) &&
      !gh_agent_event_is_kind(gh_message_get_kind(message))) {
    self->has_own_message = TRUE;
    if (note_own(self, message, delivered))
      self->unread_older = 0;
  } else if (is_unread(self, message)) {
    self->unread_older++;
  }
  if (!gh_agent_event_is_kind(gh_message_get_kind(message)) &&
      (!self->latest_id || compare_place(message, self->latest_activity,
                                        self->latest_id) > 0)) {
    if (gh_message_get_subject(message)) {
      g_free(self->stored_subject);
      self->stored_subject = g_strdup(gh_message_get_subject(message));
      g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SUBJECT]);
      g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
    }
    self->latest_activity = gh_message_get_created_at(message);
    g_free(self->latest_id);
    self->latest_id = g_strdup(gh_message_get_rumor_id(message));
    g_free(self->preview);
    self->preview = preview_of(message);
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_LAST_ACTIVITY]);
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PREVIEW]);
  }
  gh_conversation_window_set_has_newer(self, TRUE);
  if (!gh_agent_event_is_kind(gh_message_get_kind(message))) {
    if (self->newer_arrivals < G_MAXUINT)
      self->newer_arrivals++;
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_NEWER_ARRIVALS]);
  }
  update_unread(self);
}

gboolean
gh_conversation_get_floor(GhConversation *self, gint64 *created_at, const gchar **id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  if (created_at)
    *created_at = self->has_older ? self->floor_created_at : 0;
  if (id)
    *id = self->has_older ? self->floor_id : NULL;
  return self->has_older;
}

const gchar *
gh_conversation_get_account(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), NULL);
  return self->account;
}

const gchar *
gh_conversation_get_room_id(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), NULL);
  return self->room_id;
}

const gchar *const *
gh_conversation_get_participants(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), NULL);
  return (const gchar *const *)self->participants;
}

const gchar *const *
gh_conversation_get_peers(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), NULL);
  return (const gchar *const *)self->peers;
}

const gchar *
gh_conversation_get_subject(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), NULL);
  if (self->visibility_updating && self->backend == GH_CONVERSATION_BACKEND_NIP17)
    return NULL;
  /* Loaded messages are the newest ones, so a loaded subject is never older
   * than the stored name of the unloaded history. */
  const gchar *subject = self->has_newer ? self->stored_subject :
    self->subject_source ? gh_message_get_subject(self->subject_source) : self->stored_subject;
  return subject && *subject ? subject : NULL;
}

gint64
gh_conversation_get_last_activity(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), 0);
  return MAX(self->opened_at, self->latest_activity);
}

guint
gh_conversation_get_unread_count(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), 0);
  return self->unread;
}


void
gh_conversation_mark_read(GhConversation *self)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  if (self->visibility_updating ||
      (self->store && gh_conversation_store_is_restoring_visibility(self->store)))
    return;
  if (self->messages->len == 0)
    return;
  GhMessage *last = g_ptr_array_index(self->messages, self->messages->len - 1);
  /* Exactly what is listed now is read: a message that arrives later is
   * unread wherever it sorts (nostrc-qp24.75). */
  guint64 seq = listed_seq(self);
  if (self->unread_older > 0) {
    /* Unread messages are still in the unloaded older history: only what is
     * listed is read. The marker stays before the unloaded ones, so they stay
     * unread (here and after a restart) until they are listed too. */
    see_listed(self);
    update_unread(self);
    return;
  }
  gboolean moved = after_marker(self, last) || seq > self->read_seq;
  if (after_marker(self, last))
    set_marker_to(self, last);
  self->read_seq = MAX(self->read_seq, seq);
  absorb_seen(self);
  update_unread(self);
  if (moved && self->store)
    gh_conversation_store_persist_read(self->store, self, last);
}

/* The newest listed message from someone else, with its position. */
static GhMessage *
newest_incoming(GhConversation *self, guint *out_position)
{
  for (guint i = self->messages->len; i-- > 0;) {
    GhMessage *message = g_ptr_array_index(self->messages, i);
    if (!gh_message_is_self(message)) {
      *out_position = i;
      return message;
    }
  }
  return NULL;
}

gboolean
gh_conversation_can_mark_unread(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  guint position = 0;
  GhMessage *target = newest_incoming(self, &position);
  /* Its place just before must be known: listed, or the room's start. */
  return target && self->unread == 0 && (position > 0 || !self->has_older);
}

gboolean
gh_conversation_mark_unread(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  if (!gh_conversation_can_mark_unread(self))
    return FALSE;
  guint position = 0;
  GhMessage *target = newest_incoming(self, &position);
  GhMessage *before = position > 0 ? g_ptr_array_index(self->messages, position - 1) : NULL;
  /* Everything before it stays read; it and what follows are unread. */
  clear_seen(self);
  if (before)
    set_marker_to(self, before);
  else
    clear_marker(self);
  self->read_seq = MAX(self->read_seq, listed_seq(self));
  if (self->has_reply && compare_place(target, self->reply_created_at, self->reply_id) <= 0) {
    if (before)
      set_reply(self, gh_message_get_created_at(before), gh_message_get_rumor_id(before));
    else
      clear_reply(self);
  }
  update_unread(self);
  if (self->store)
    gh_conversation_store_persist_unread(self->store, self, target);
  return TRUE;
}

gboolean
gh_conversation_is_unread(GhConversation *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  g_return_val_if_fail(GH_IS_MESSAGE(message), FALSE);
  return is_unread(self, message) && !in_seen(self, message);
}

guint64
gh_conversation_get_read_seq(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), 0);
  return self->read_seq;
}

guint
gh_conversation_get_unread_older(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), 0);
  return self->unread_older;
}

gboolean
gh_conversation_get_pinned(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  return self->pinned_rank > 0;
}

gint64
gh_conversation_get_pinned_rank(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), 0);
  return self->pinned_rank;
}

void
gh_conversation_set_pinned_rank(GhConversation *self, gint64 rank)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  rank = MAX(rank, 0);
  gboolean was = self->pinned_rank > 0;
  self->pinned_rank = rank;
  if (was != (rank > 0))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_PINNED]);
}

gint64
gh_conversation_get_timer_change(GhConversation *self, gint64 *out_seconds)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), 0);
  if (out_seconds)
    *out_seconds = self->timer_seconds;
  return self->timer_changed_at;
}

void
gh_conversation_set_timer_change(GhConversation *self, gint64 seconds, gint64 changed_at)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  changed_at = MAX(changed_at, 0);
  if (self->timer_seconds == seconds && self->timer_changed_at == changed_at)
    return;
  self->timer_seconds = seconds;
  self->timer_changed_at = changed_at;
  g_object_freeze_notify(G_OBJECT(self));
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TIMER_SECONDS]);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TIMER_CHANGED_AT]);
  g_object_thaw_notify(G_OBJECT(self));
}

guint
gh_conversation_get_listed_unread(GhConversation *self, guint *out_first)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), 0);
  return count_loaded_unread(self, TRUE, out_first);
}

gboolean
gh_conversation_get_has_older(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  return self->has_older || self->remote_older;
}

void
gh_conversation_set_remote_older(GhConversation *self, gboolean remote_older)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  g_return_if_fail(self->backend == GH_CONVERSATION_BACKEND_NIP29);
  gboolean before = gh_conversation_get_has_older(self);
  self->remote_older = !!remote_older;
  if (before != gh_conversation_get_has_older(self))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HAS_OLDER]);
}

gboolean
gh_conversation_get_history_partial(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  return self->history_partial;
}

void
gh_conversation_set_history_partial(GhConversation *self, gboolean partial)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  g_return_if_fail(self->backend == GH_CONVERSATION_BACKEND_NIP29);
  if (self->history_partial == !!partial)
    return;
  self->history_partial = !!partial;
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_HISTORY_PARTIAL]);
}

GhConversationBackend
gh_conversation_get_backend(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), GH_CONVERSATION_BACKEND_NIP17);
  return self->backend;
}

gboolean
gh_conversation_get_is_direct(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  if (self->backend == GH_CONVERSATION_BACKEND_NIP17)
    return self->peers && self->peers[0] && !self->peers[1];
  return self->is_direct;
}

void
gh_conversation_set_is_direct(GhConversation *self, gboolean is_direct)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  is_direct = !!is_direct;
  if (self->is_direct == is_direct)
    return;
  g_autofree gchar *old_title = g_strdup(gh_conversation_get_title(self));
  self->is_direct = is_direct;
  /* The fallback title changes: "Encrypted group" vs the peer's npub. */
  g_free(self->fallback_title);
  self->fallback_title = fallback_title(self);
  g_object_freeze_notify(G_OBJECT(self));
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_IS_DIRECT]);
  if (g_strcmp0(old_title, gh_conversation_get_title(self)) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
  g_object_thaw_notify(G_OBJECT(self));
}

void
gh_conversation_set_mls_peers(GhConversation *self, const gchar *const *members)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  g_return_if_fail(self->backend == GH_CONVERSATION_BACKEND_MLS);
  g_autoptr(GStrvBuilder) peers = g_strv_builder_new();
  if (members) {
    for (guint i = 0; members[i]; i++)
      if (!g_str_equal(members[i], self->account))
        g_strv_builder_add(peers, members[i]);
  }
  GStrv new_peers = g_strv_builder_end(peers);
  g_autofree gchar *old_title = g_strdup(gh_conversation_get_title(self));
  g_strfreev(self->peers);
  self->peers = new_peers;
  g_free(self->fallback_title);
  self->fallback_title = fallback_title(self);
  if (g_strcmp0(old_title, gh_conversation_get_title(self)) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
}

const gchar *
gh_conversation_get_title(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), NULL);
  /* The account is the sole participant of a NIP-17 self-chat. Its purpose
   * wins over a stale subject or cached contact name, including on restore. */
  if (self->backend == GH_CONVERSATION_BACKEND_NIP17 && self->participants &&
      self->participants[0] && !self->participants[1] &&
      g_strcmp0(self->participants[0], self->account) == 0)
    return _("Note to Self");
  /* A request's subject is whatever its sender chose: never its name. */
  gboolean request = gh_conversation_get_is_request(self);
  const gchar *subject = request ? NULL : gh_conversation_get_subject(self);
  if (subject)
    return subject;
  /* PT-8: a request is titled by its npubs, whatever is cached. */
  return self->contact_title && !request ? self->contact_title : self->fallback_title;
}

void
gh_conversation_set_contact_title(GhConversation *self, const gchar *title)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  if (title && !*title)
    title = NULL;
  if (g_strcmp0(self->contact_title, title) == 0)
    return;
  g_autofree gchar *old_title = g_strdup(gh_conversation_get_title(self));
  g_free(self->contact_title);
  self->contact_title = g_strdup(title);
  if (g_strcmp0(old_title, gh_conversation_get_title(self)) != 0)
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
}

const gchar *
gh_conversation_get_preview(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), NULL);
  return self->visibility_updating ? _("Updating Hidden Messages…") : self->preview;
}

gboolean
gh_conversation_get_is_request(GhConversation *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), FALSE);
  /* A group is listed because the account joined it, never as a request. */
  if (self->backend == GH_CONVERSATION_BACKEND_NIP29)
    return FALSE;
  /* A Marmot DM from a stranger is a request (charter §7.9: strangers
   * go to Requests). Non-DM MLS groups are never requests. */
  if (self->backend == GH_CONVERSATION_BACKEND_MLS && !self->is_direct)
    return FALSE;
  return !self->accepted && !self->has_own_message;
}

void
gh_conversation_accept_committed(GhConversation *self)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  gboolean was_request = gh_conversation_get_is_request(self);
  self->accepted = TRUE;
  if (!was_request)
    return;
  g_object_freeze_notify(G_OBJECT(self));
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_IS_REQUEST]);
  if (gh_conversation_get_subject(self))
    g_object_notify_by_pspec(G_OBJECT(self), props[PROP_TITLE]);
  g_object_thaw_notify(G_OBJECT(self));
}

void
gh_conversation_accept(GhConversation *self)
{
  g_return_if_fail(GH_IS_CONVERSATION(self));
  gboolean was_request = gh_conversation_get_is_request(self);
  gh_conversation_accept_committed(self);
  if (was_request && self->store)
    gh_conversation_store_persist_accept(self->store, self);
}

GhMessage *
gh_conversation_lookup_message(GhConversation *self, const gchar *rumor_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION(self), NULL);
  return rumor_id ? g_hash_table_lookup(self->by_id, rumor_id) : NULL;
}

static void
gh_conversation_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhConversation *self = GH_CONVERSATION(object);
  switch (id) {
  case PROP_ROOM_ID:
    g_value_set_string(value, self->room_id);
    break;
  case PROP_BACKEND:
    g_value_set_enum(value, gh_conversation_get_backend(self));
    break;
  case PROP_TITLE:
    g_value_set_string(value, gh_conversation_get_title(self));
    break;
  case PROP_VISIBILITY_UPDATING:
    g_value_set_boolean(value, self->visibility_updating);
    break;
  case PROP_PREVIEW:
    g_value_set_string(value, gh_conversation_get_preview(self));
    break;
  case PROP_IS_REQUEST:
    g_value_set_boolean(value, gh_conversation_get_is_request(self));
    break;
  case PROP_SUBJECT:
    g_value_set_string(value, gh_conversation_get_subject(self));
    break;
  case PROP_LAST_ACTIVITY:
    g_value_set_int64(value, gh_conversation_get_last_activity(self));
    break;
  case PROP_UNREAD_COUNT:
    g_value_set_uint(value, self->unread);
    break;
  case PROP_PINNED:
    g_value_set_boolean(value, self->pinned_rank > 0);
    break;
  case PROP_TIMER_SECONDS:
    g_value_set_int64(value, self->timer_seconds);
    break;
  case PROP_TIMER_CHANGED_AT:
    g_value_set_int64(value, self->timer_changed_at);
    break;
  case PROP_IS_DIRECT:
    g_value_set_boolean(value, gh_conversation_get_is_direct(self));
    break;
  case PROP_HAS_OLDER:
    g_value_set_boolean(value, gh_conversation_get_has_older(self));
    break;
  case PROP_HAS_NEWER:
    g_value_set_boolean(value, self->has_newer);
    break;
  case PROP_NEWER_ARRIVALS:
    g_value_set_uint(value, self->newer_arrivals);
    break;
  case PROP_HISTORY_PARTIAL:
    g_value_set_boolean(value, self->history_partial);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

static void
gh_conversation_finalize(GObject *object)
{
  GhConversation *self = GH_CONVERSATION(object);
  g_clear_pointer(&self->departures, g_variant_unref);
  g_hash_table_unref(self->by_id);
  g_ptr_array_unref(self->messages);
  g_free(self->account);
  g_free(self->room_id);
  g_strfreev(self->participants);
  g_strfreev(self->peers);
  g_free(self->stored_subject);
  g_free(self->marker_id);
  g_free(self->reply_id);
  clear_seen(self);
  g_free(self->floor_id);
  g_free(self->fallback_title);
  g_free(self->contact_title);
  g_free(self->preview);
  g_free(self->latest_id);
  G_OBJECT_CLASS(gh_conversation_parent_class)->finalize(object);
}

static void
gh_conversation_class_init(GhConversationClass *klass)
{
  departures_changed_signal = g_signal_new("departures-changed", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->get_property = gh_conversation_get_property;
  object_class->finalize = gh_conversation_finalize;
  props[PROP_ROOM_ID] = g_param_spec_string("room-id", NULL, NULL, NULL,
    G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  props[PROP_BACKEND] = g_param_spec_enum("backend", NULL, NULL,
    GH_TYPE_CONVERSATION_BACKEND, GH_CONVERSATION_BACKEND_NIP17,
    G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
  props[PROP_TITLE] = g_param_spec_string("title", NULL, NULL, NULL,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_PREVIEW] = g_param_spec_string("preview", NULL, NULL, NULL,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_IS_REQUEST] = g_param_spec_boolean("is-request", NULL, NULL, TRUE,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_SUBJECT] = g_param_spec_string("subject", NULL, NULL, NULL,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_LAST_ACTIVITY] = g_param_spec_int64("last-activity", NULL, NULL,
    0, G_MAXINT64, 0, G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_UNREAD_COUNT] = g_param_spec_uint("unread-count", NULL, NULL,
    0, G_MAXUINT, 0, G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_PINNED] = g_param_spec_boolean("pinned", NULL, NULL, FALSE,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_HAS_OLDER] = g_param_spec_boolean("has-older", NULL, NULL, FALSE,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_HAS_NEWER] = g_param_spec_boolean("has-newer", NULL, NULL, FALSE,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_NEWER_ARRIVALS] = g_param_spec_uint("newer-arrivals", NULL, NULL,
    0, G_MAXUINT, 0, G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_HISTORY_PARTIAL] = g_param_spec_boolean("history-partial", NULL, NULL, FALSE,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_TIMER_SECONDS] = g_param_spec_int64("timer-seconds", NULL, NULL,
    G_MININT64, G_MAXINT64, 0, G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_TIMER_CHANGED_AT] = g_param_spec_int64("timer-changed-at", NULL, NULL,
    0, G_MAXINT64, 0, G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_IS_DIRECT] = g_param_spec_boolean("is-direct", NULL, NULL, FALSE,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_VISIBILITY_UPDATING] = g_param_spec_boolean("visibility-updating", NULL, NULL, FALSE,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties(object_class, N_PROPS, props);
}

static void
gh_conversation_init(GhConversation *self)
{
  self->backend = GH_CONVERSATION_BACKEND_NIP17;
  self->messages = g_ptr_array_new_with_free_func(g_object_unref);
  self->by_id = g_hash_table_new(g_str_hash, g_str_equal);
}
