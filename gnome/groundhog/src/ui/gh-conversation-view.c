#include "gh-dialog-close.h"
#include "gh-announce.h"
#include "gh-timeline-merge.h"
#include "gh-conversation-view.h"
#include "gh-emoji.h"
#include "gh-conversation-private.h"
#include "gh-link-policy.h"
#include "gh-net-session.h"
#include "gh-display-name.h"
#include "gh-shell.h"
#include "gh-window.h"
#include "gh-composer.h"
#include <nostr-gtk-1.0/gn-nostr-reference.h>
#include <nostr-gtk-1.0/gn-nostr-reference-card.h>
#include "gh-message-row.h"
#include "gh-timeline-row.h"
#include "gh-conversation-row.h"
#include "gh-reaction.h"
#include "gh-reaction-store.h"
#include "gh-picture-cache.h"
#include "gh-conversation-open-probe-private.h"
#include "gh-agent-event.h"

#include <glib/gi18n.h>
#include <nostr-event.h>
#include <nostr-tag.h>
#include <stdlib.h>

/* Consecutive messages from one sender this close together form a run. */
#define RUN_GAP_SECONDS (5 * 60)
#define STREAM_PENDING_SECONDS 60
/* Within this many pixels of the bottom counts as at the bottom. Small, so
 * a slight touchpad scroll up is not undone when rows get measured. */
#define EDGE_SLACK 4.0
/* Settings keys (charter §7.11), owned by the schema. */
#define LINK_PREVIEWS_KEY "link-previews"
#define NETWORK_MODE_KEY "network-mode"
#define RENDER_CACHE_MAX_ITEMS 256u
#define RENDER_CACHE_MAX_BYTES (2u * 1024u * 1024u)
#define RENDER_WORKER_THRESHOLD 4096u
/* nostrc-bgjcp: decoded images, page artwork and pictures the view loaded
 * itself, kept for the account's session, take at most this much memory. */
#define WEB_TEXTURE_BUDGET_BYTES ((gsize)64 * 1024 * 1024)
#define RENDER_PREWARM_ITEMS 40u

/* ---- GhTimelineItem --------------------------------------------------------------- */

struct _GhTimelineItem {
  GObject parent_instance;
  GhMessage *message;  /* NULL for an activity or local event */
  GhAgentActivityItem *activity;
  GhMessage *stream_start; /* event row, never an unread chat anchor */
  gchar *activity_anchor, *activity_turn, *activity_request;
  gint64 activity_seq;
  gboolean agent;      /* activity, not a chat bubble */
  gboolean arriving;   /* newly added chat in the current projection signal */
  gchar *event_text;   /* a local event (nostrc-qp24.83), else NULL */
  gint64 event_at;
  gint day;        /* local calendar day of created_at, as yyyymmdd */
  gchar *day_label;
  gboolean run_start;
  gboolean run_end;
  gboolean show_sender;
  GhReactionSummary *reaction_summary; /* W26 slice B (nostrc-191r) */
};

enum {
  ITEM_PROP_0,
  ITEM_PROP_MESSAGE,
  ITEM_PROP_RUN_START,
  ITEM_PROP_RUN_END,
  ITEM_PROP_SHOW_SENDER,
  ITEM_PROP_DAY_LABEL,
  ITEM_PROP_IS_MESSAGE,
  ITEM_PROP_IS_EVENT,
  ITEM_PROP_IS_AGENT,
  ITEM_PROP_EVENT_TEXT,
  ITEM_PROP_REACTION_SUMMARY,
  ITEM_N_PROPS
};
static GParamSpec *item_props[ITEM_N_PROPS];

G_DEFINE_FINAL_TYPE(GhTimelineItem, gh_timeline_item, G_TYPE_OBJECT)

static gint
day_key(GDateTime *when)
{
  return g_date_time_get_year(when) * 10000 + g_date_time_get_month(when) * 100 +
         g_date_time_get_day_of_month(when);
}

/* Noon of the day, which (unlike midnight) exists on every day. */
static GDateTime *
local_noon(GDateTime *when)
{
  return g_date_time_new_local(g_date_time_get_year(when), g_date_time_get_month(when),
                               g_date_time_get_day_of_month(when), 12, 0, 0);
}

gchar *
gh_conversation_view_format_day(GDateTime *when, GDateTime *now)
{
  g_return_val_if_fail(when != NULL && now != NULL, NULL);
  g_autoptr(GDateTime) local_when = g_date_time_to_local(when);
  g_autoptr(GDateTime) local_now = g_date_time_to_local(now);
  g_autoptr(GDateTime) day = local_noon(local_when);
  g_autoptr(GDateTime) today = local_noon(local_now);
  gint64 days = g_date_time_difference(today, day) / G_TIME_SPAN_DAY;
  if (days == 0)
    return g_strdup(_("Today"));
  if (days == 1)
    return g_strdup(_("Yesterday"));
  if (days > 1 && days < 7)
    return g_date_time_format(local_when, "%A");
  if (g_date_time_get_year(local_when) == g_date_time_get_year(local_now))
    /* TRANSLATORS: a day separator for a date this year, as a
     * g_date_time_format() format, e.g. "Monday, 21 September". */
    return g_date_time_format(local_when, _("%A, %-d %B"));
  /* TRANSLATORS: a day separator for a date in another year, as a
   * g_date_time_format() format, e.g. "21 September 2025". */
  return g_date_time_format(local_when, _("%-d %B %Y"));
}

/* When the entry happened: the message's sender-claimed time, or the
 * event's. */
static gint64
item_time(GhTimelineItem *self)
{
  return self->message ? gh_message_get_created_at(self->message) : self->event_at;
}

static GhTimelineItem *
timeline_item_init_time(GhTimelineItem *self, GDateTime *now)
{
  (void)now;
  g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(item_time(self));
  self->day = when ? day_key(when) : 0;
  /* The label is formatted when first read (a separator needs it; most
   * items never do): 36 us each added up on a long conversation (W32). */
  self->day_label = NULL;
  self->run_start = TRUE;
  self->run_end = TRUE;
  return self;
}

static GhTimelineItem *
timeline_item_new(GhMessage *message, GDateTime *now)
{
  GhTimelineItem *self = g_object_new(GH_TYPE_TIMELINE_ITEM, NULL);
  self->message = g_object_ref(message);
  self->agent = gh_agent_event_is_kind(gh_message_get_kind(message));
  return timeline_item_init_time(self, now);
}

/* The local timer-change row (charter §3.7 UI, §7.6; nostrc-qp24.83):
 * what the account set, in its own words. Local only: never sent. */
static gchar *
timer_event_text(gint64 seconds)
{
  if (seconds <= 0)
    return g_strdup(_("You turned off disappearing messages"));
  if (seconds % (7 * 86400) == 0) {
    guint weeks = (guint)(seconds / (7 * 86400));
    return g_strdup_printf(g_dngettext(NULL, "You set messages to disappear after %u week",
                                       "You set messages to disappear after %u weeks", weeks),
                           weeks);
  }
  if (seconds % 86400 == 0) {
    guint days = (guint)(seconds / 86400);
    return g_strdup_printf(g_dngettext(NULL, "You set messages to disappear after %u day",
                                       "You set messages to disappear after %u days", days),
                           days);
  }
  return g_strdup(_("You changed when messages disappear"));
}

static GhTimelineItem *
timeline_item_new_event(gchar *text, gint64 at, GDateTime *now)
{
  GhTimelineItem *self = g_object_new(GH_TYPE_TIMELINE_ITEM, NULL);
  self->event_text = text;
  self->event_at = at;
  return timeline_item_init_time(self, now);
}

static void
item_set_flag(GhTimelineItem *self, gboolean *flag, gboolean value, guint prop)
{
  if (*flag == !!value)
    return;
  *flag = !!value;
  g_object_notify_by_pspec(G_OBJECT(self), item_props[prop]);
}

static void
item_refresh_day(GhTimelineItem *self, GDateTime *now)
{
  if (!self->day_label)
    return; /* never read: formatted with the current day when it is */
  g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(item_time(self));
  g_autofree gchar *label = when ? gh_conversation_view_format_day(when, now) : g_strdup("");
  if (g_strcmp0(label, self->day_label) == 0)
    return;
  g_free(self->day_label);
  self->day_label = g_steal_pointer(&label);
  g_object_notify_by_pspec(G_OBJECT(self), item_props[ITEM_PROP_DAY_LABEL]);
}

GhMessage *
gh_timeline_item_get_message(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), NULL);
  return self->message;
}

GhAgentActivityItem *
gh_timeline_item_get_activity(GhTimelineItem *self)
{
  return self->activity;
}

gboolean
gh_timeline_item_get_run_start(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), FALSE);
  return self->run_start;
}

gboolean
gh_timeline_item_get_run_end(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), FALSE);
  return self->run_end;
}

gboolean
gh_timeline_item_get_show_sender(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), FALSE);
  return self->show_sender;
}

const gchar *
gh_timeline_item_get_day_label(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), NULL);
  if (!self->day_label) {
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(item_time(self));
    self->day_label = when ? gh_conversation_view_format_day(when, now) : g_strdup("");
  }
  return self->day_label;
}

const gchar *
gh_timeline_item_get_event_text(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), NULL);
  return self->event_text;
}

gboolean
gh_timeline_item_get_is_agent(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), FALSE);
  return self->agent;
}

gint64
gh_timeline_item_get_event_at(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), 0);
  return self->event_at;
}

/* W26 slice B (nostrc-191r): the live reaction summary for this message. */
GhReactionSummary *
gh_timeline_item_get_reaction_summary(GhTimelineItem *self)
{
  g_return_val_if_fail(GH_IS_TIMELINE_ITEM(self), NULL);
  return self->reaction_summary;
}

static void
timeline_item_set_reaction_summary(GhTimelineItem *self, GhReactionSummary *summary)
{
  if (!g_set_object(&self->reaction_summary, summary))
    return;
  g_object_notify_by_pspec(G_OBJECT(self), item_props[ITEM_PROP_REACTION_SUMMARY]);
}

static void
gh_timeline_item_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhTimelineItem *self = GH_TIMELINE_ITEM(object);
  switch (id) {
  case ITEM_PROP_MESSAGE:
    g_value_set_object(value, self->message);
    break;
  case ITEM_PROP_RUN_START:
    g_value_set_boolean(value, self->run_start);
    break;
  case ITEM_PROP_RUN_END:
    g_value_set_boolean(value, self->run_end);
    break;
  case ITEM_PROP_SHOW_SENDER:
    g_value_set_boolean(value, self->show_sender);
    break;
  case ITEM_PROP_DAY_LABEL:
    g_value_set_string(value, gh_timeline_item_get_day_label(self));
    break;
  case ITEM_PROP_IS_MESSAGE:
    g_value_set_boolean(value, self->message != NULL && !self->agent);
    break;
  case ITEM_PROP_IS_EVENT:
    g_value_set_boolean(value, self->message == NULL);
    break;
  case ITEM_PROP_IS_AGENT:
    g_value_set_boolean(value, self->agent);
    break;
  case ITEM_PROP_EVENT_TEXT:
    g_value_set_string(value, self->event_text);
    break;
  case ITEM_PROP_REACTION_SUMMARY:
    g_value_set_object(value, self->reaction_summary);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

static void
gh_timeline_item_finalize(GObject *object)
{
  GhTimelineItem *self = GH_TIMELINE_ITEM(object);
  g_clear_object(&self->message);
  g_clear_object(&self->stream_start);
  g_clear_object(&self->activity);
  g_free(self->activity_anchor);
  g_free(self->activity_turn);
  g_free(self->activity_request);
  g_clear_object(&self->reaction_summary);
  g_free(self->event_text);
  g_free(self->day_label);
  G_OBJECT_CLASS(gh_timeline_item_parent_class)->finalize(object);
}

static void
gh_timeline_item_class_init(GhTimelineItemClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->get_property = gh_timeline_item_get_property;
  object_class->finalize = gh_timeline_item_finalize;
  const GParamFlags ro = G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS;
  item_props[ITEM_PROP_MESSAGE] = g_param_spec_object("message", NULL, NULL, GH_TYPE_MESSAGE,
                                                      ro);
  item_props[ITEM_PROP_RUN_START] = g_param_spec_boolean("run-start", NULL, NULL, TRUE, ro);
  item_props[ITEM_PROP_RUN_END] = g_param_spec_boolean("run-end", NULL, NULL, TRUE, ro);
  item_props[ITEM_PROP_SHOW_SENDER] = g_param_spec_boolean("show-sender", NULL, NULL, FALSE,
                                                           ro);
  item_props[ITEM_PROP_DAY_LABEL] = g_param_spec_string("day-label", NULL, NULL, "", ro);
  /* Constant for an item: a message, or a local event (nostrc-qp24.83). */
  const GParamFlags constant = G_PARAM_READABLE | G_PARAM_STATIC_STRINGS;
  item_props[ITEM_PROP_IS_MESSAGE] = g_param_spec_boolean("is-message", NULL, NULL, TRUE,
                                                          constant);
  item_props[ITEM_PROP_IS_EVENT] = g_param_spec_boolean("is-event", NULL, NULL, FALSE, constant);
  item_props[ITEM_PROP_IS_AGENT] = g_param_spec_boolean("is-agent", NULL, NULL, FALSE, constant);
  item_props[ITEM_PROP_EVENT_TEXT] = g_param_spec_string("event-text", NULL, NULL, NULL,
                                                         constant);
  item_props[ITEM_PROP_REACTION_SUMMARY] = g_param_spec_object("reaction-summary", NULL, NULL,
    GH_TYPE_REACTION_SUMMARY, ro);
  g_object_class_install_properties(object_class, ITEM_N_PROPS, item_props);
}

static void
gh_timeline_item_init(GhTimelineItem *self)
{
  (void)self;
}

/* ---- GhTimeline: the visible messages as timeline items, sectioned by day ----------- */

#define GH_TYPE_TIMELINE (gh_timeline_get_type())
G_DECLARE_FINAL_TYPE(GhTimeline, gh_timeline, GH, TIMELINE, GObject)

struct _GhTimeline {
  GObject parent_instance;
  GListModel *source; /* GhMessage in conversation order (the GhConversation) */
  GPtrArray *items;   /* visible GhTimelineItem; kind-1018 responses stay in source */
  GListModel *activity; /* current room's durable sidecar */
  GListModel *live;
  gboolean multi_party;
  GhReactionStore *reactions; /* W26 slice B: look up summaries on creation */
  GhTimelineItem *event; /* owned local timer-change row */
  GVariant *departure_state;
  GPtrArray *departures; /* owned local departure rows */
  guint stream_expiry;
};

static void gh_timeline_list_model_init(GListModelInterface *iface);
static void gh_timeline_section_model_init(GtkSectionModelInterface *iface);

G_DEFINE_FINAL_TYPE_WITH_CODE(GhTimeline, gh_timeline, G_TYPE_OBJECT,
  G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, gh_timeline_list_model_init)
  G_IMPLEMENT_INTERFACE(GTK_TYPE_SECTION_MODEL, gh_timeline_section_model_init))

static GType
gh_timeline_get_item_type(GListModel *model)
{
  (void)model;
  return GH_TYPE_TIMELINE_ITEM;
}

static guint
gh_timeline_get_n_items(GListModel *model)
{
  return GH_TIMELINE(model)->items->len;
}

static gpointer
gh_timeline_get_item(GListModel *model, guint position)
{
  GhTimeline *self = GH_TIMELINE(model);
  return position < self->items->len ? g_object_ref(g_ptr_array_index(self->items, position))
                                     : NULL;
}

static void
gh_timeline_list_model_init(GListModelInterface *iface)
{
  iface->get_item_type = gh_timeline_get_item_type;
  iface->get_n_items = gh_timeline_get_n_items;
  iface->get_item = gh_timeline_get_item;
}

static GhTimelineItem *
timeline_at(GhTimeline *self, guint position)
{
  return g_ptr_array_index(self->items, position);
}

/* A section is one local calendar day. */
static void
gh_timeline_get_section(GtkSectionModel *model, guint position, guint *out_start,
                        guint *out_end)
{
  GhTimeline *self = GH_TIMELINE(model);
  guint n = self->items->len;
  if (position >= n) {
    *out_start = n;
    *out_end = G_MAXUINT;
    return;
  }
  gint day = timeline_at(self, position)->day;
  guint start = position;
  while (start > 0 && timeline_at(self, start - 1)->day == day)
    start--;
  guint end = position + 1;
  while (end < n && timeline_at(self, end)->day == day)
    end++;
  *out_start = start;
  *out_end = end;
}

static void
gh_timeline_section_model_init(GtkSectionModelInterface *iface)
{
  iface->get_section = gh_timeline_get_section;
}

static gboolean
same_run(GhTimelineItem *a, GhTimelineItem *b)
{
  if (!a->message || !b->message || a->agent || b->agent)
    return FALSE; /* an event stands alone */
  gint64 gap = gh_message_get_created_at(b->message) - gh_message_get_created_at(a->message);
  return a->day == b->day && gap >= 0 && gap <= RUN_GAP_SECONDS &&
         g_strcmp0(gh_message_get_sender(a->message), gh_message_get_sender(b->message)) == 0;
}

/* Recomputes the run flags of the items in [from, to). */
static void
timeline_refresh_runs(GhTimeline *self, guint from, guint to)
{
  guint n = self->items->len;
  for (guint i = from; i < MIN(to, n); i++) {
    GhTimelineItem *item = timeline_at(self, i);
    gboolean start = i == 0 || !same_run(timeline_at(self, i - 1), item);
    gboolean end = i + 1 == n || !same_run(item, timeline_at(self, i + 1));
    item_set_flag(item, &item->run_start, start, ITEM_PROP_RUN_START);
    item_set_flag(item, &item->run_end, end, ITEM_PROP_RUN_END);
    item_set_flag(item, &item->show_sender,
                  self->multi_party && start && item->message &&
                    !gh_message_is_self(item->message),
                  ITEM_PROP_SHOW_SENDER);
  }
}

static void timeline_rebuild(GhTimeline *self);

static void
on_activity_changed(GhTimeline *self, GParamSpec *prop, GhAgentActivityItem *activity)
{
  (void)prop;
  const GhAgentActivityPresentation *p = gh_agent_activity_item_get_presentation(activity);
  for (guint i = 0; i < self->items->len; i++) {
    GhTimelineItem *item = self->items->pdata[i];
    if (item->activity != activity)
      continue;
    if (!p || item->event_at != p->created_at || item->activity_seq != p->wire_seq ||
        g_strcmp0(item->activity_anchor, p->anchor_id) || g_strcmp0(item->activity_turn, p->turn_id) ||
        g_strcmp0(item->activity_request, p->request_id))
      timeline_rebuild(self);
    break;
  }
}

static gboolean
stream_id_valid(const gchar *id)
{
  return id && strlen(id) == 64 && strspn(id, "0123456789abcdef") == 64;
}

/* Return a room-local correlation key. Both anchors were authenticated as
 * MLS application messages before entering the conversation. Endpoint tags
 * are deliberately ignored; the only output of a start is a local row. */
static gchar *
stream_anchor_key(GhMessage *message, gboolean start)
{
  const gchar *raw = gh_message_get_rumor_json(message);
  NostrEvent *event = raw ? nostr_event_new() : NULL;
  gchar *key = NULL;
  if (event && nostr_event_deserialize_unsigned(event, raw, NULL) == NOSTR_EVENT_VALIDATION_OK) {
    const gchar *name[] = { "stream", "stream-start", "stream-type", "final-kind", "route" };
    const gchar *values[G_N_ELEMENTS(name)] = { 0 };
    gboolean seen[G_N_ELEMENTS(name)] = { 0 };
    gboolean valid = TRUE;
    NostrTags *tags = nostr_event_get_tags(event);
    for (gsize i = 0; valid && tags && i < nostr_tags_size(tags); ++i) {
      NostrTag *tag = nostr_tags_get(tags, i);
      for (guint j = 0; j < G_N_ELEMENTS(name); ++j) {
        if (g_strcmp0(nostr_tag_get(tag, 0), name[j]) != 0)
          continue;
        valid = !seen[j] && nostr_tag_size(tag) == 2;
        seen[j] = TRUE;
        values[j] = nostr_tag_get(tag, 1);
        break;
      }
    }
    const gchar *start_id = start ? gh_message_get_rumor_id(message) : values[1];
    if (valid && stream_id_valid(values[0]) && stream_id_valid(start_id) &&
        (!start || (!g_strcmp0(values[2], "text") && !g_strcmp0(values[3], "9") &&
                    !g_strcmp0(values[4], "quic"))))
      key = g_strconcat(gh_message_get_sender(message), "/", start_id, "/", values[0], NULL);
  }
  if (event)
    nostr_event_free(event);
  return key;
}

static gboolean
stream_expired(gpointer data)
{
  GhTimeline *self = data;
  self->stream_expiry = 0;
  timeline_rebuild(self);
  return G_SOURCE_REMOVE;
}

static void
timeline_add_pending_streams(GhTimeline *self, GHashTable *old, GPtrArray *refs,
                             GArray *placements)
{
  if (self->stream_expiry)
    g_clear_handle_id(&self->stream_expiry, g_source_remove);
  if (!GH_IS_CONVERSATION(self->source) ||
      !gh_message_mls_room_split(gh_conversation_get_room_id(GH_CONVERSATION(self->source)), NULL))
    return;

  gint64 now = g_get_real_time() / G_USEC_PER_SEC;
  gint64 next = G_MAXINT64;
  g_autoptr(GHashTable) pending = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
  guint count = g_list_model_get_n_items(self->source);
  for (guint i = 0; i < count; ++i) {
    g_autoptr(GhMessage) message = g_list_model_get_item(self->source, i);
    gint64 at = gh_message_get_created_at(message);
    gint64 expiration = gh_message_get_expires_at(message);
    if (gh_message_get_kind(message) != GH_AGENT_STREAM_START_KIND ||
        !gh_message_is_mls(message) || at <= now - STREAM_PENDING_SECONDS ||
        at > now || (expiration > 0 && expiration <= now))
      continue;
    g_autofree gchar *key = stream_anchor_key(message, TRUE);
    if (key)
      g_hash_table_insert(pending, g_steal_pointer(&key), g_object_ref(message));
  }
  if (!g_hash_table_size(pending))
    return;

  /* A matching final can already be present when a historical start arrives. */
  for (guint i = 0; i < count && g_hash_table_size(pending); ++i) {
    g_autoptr(GhMessage) message = g_list_model_get_item(self->source, i);
    if (!gh_message_is_mls(message) || gh_message_get_kind(message) != GH_MESSAGE_MLS_KIND)
      continue;
    g_autofree gchar *key = stream_anchor_key(message, FALSE);
    if (key)
      g_hash_table_remove(pending, key);
  }
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, pending);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    GhMessage *message = value;
    gint64 at = gh_message_get_created_at(message);
    gint64 expiration = gh_message_get_expires_at(message);
    next = MIN(next, expiration > 0 ? MIN(expiration, at + STREAM_PENDING_SECONDS)
                                    : at + STREAM_PENDING_SECONDS);
    GhTimelineItem *item = g_hash_table_lookup(old, message);
    if (!item) {
      item = timeline_item_new_event(g_strdup(_("Agent is writing…")), at, NULL);
      item->stream_start = g_object_ref(message);
      g_ptr_array_add(refs, item);
    }
    GhTimelinePlacement placement = { .item = item, .at = at,
      .id = gh_message_get_rumor_id(message) };
    g_array_append_val(placements, placement);
  }
  if (next != G_MAXINT64)
    self->stream_expiry = g_timeout_add_seconds((guint)(next - now), stream_expired, self);
}

static void
timeline_rebuild(GhTimeline *self)
{
  g_autoptr(GHashTable) old_by_object = g_hash_table_new(g_direct_hash, g_direct_equal);
  g_autoptr(GPtrArray) refs = g_ptr_array_new_with_free_func(g_object_unref);
  g_autoptr(GArray) placements = g_array_new(FALSE, FALSE, sizeof(GhTimelinePlacement));
  g_autoptr(GPtrArray) scopes = g_ptr_array_new_with_free_func(g_free);
  gboolean sections_changed = FALSE;
  for (guint i = 0; i < self->items->len; i++) {
    GhTimelineItem *item = self->items->pdata[i];
    if (item->message || item->activity)
      g_hash_table_insert(old_by_object, item->message ? (gpointer)item->message : item->activity, item);
    else if (item->stream_start)
      g_hash_table_insert(old_by_object, item->stream_start, item);
  }

  for (guint i = 0, count = g_list_model_get_n_items(self->source); i < count; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(self->source, i);
    GhTimelineItem *item = g_hash_table_lookup(old_by_object, message);
    if (item && item->stream_start)
      continue; /* projected alongside other starts, not as a chat */
    if (!item) {
      if (!gh_message_is_buzz_top_level(message) ||
          gh_message_get_kind(message) == GH_MESSAGE_MLS_POLL_VOTE_KIND ||
          !gh_agent_event_is_visible(gh_message_get_kind(message), gh_message_get_content(message)))
        continue;
      item = timeline_item_new(message, NULL);
      item->arriving = !item->agent;
      g_ptr_array_add(refs, item);
      if (self->reactions && !item->agent && gh_message_get_rumor_id(message))
        timeline_item_set_reaction_summary(item,
          gh_reaction_store_lookup(self->reactions, gh_message_get_rumor_id(message)));
    }
    GhTimelinePlacement placement = { .item = item, .at = item_time(item),
      .id = gh_message_get_rumor_id(message) };
    g_array_append_val(placements, placement);
  }

  timeline_add_pending_streams(self, old_by_object, refs, placements);

  GListModel *feeds[] = { self->activity, self->live };
  for (guint f = 0; f < G_N_ELEMENTS(feeds); f++) {
    GListModel *feed = feeds[f];
    if (!feed)
      continue;
    for (guint i = 0, count = g_list_model_get_n_items(feed); i < count; i++) {
      g_autoptr(GhAgentActivityItem) activity = g_list_model_get_item(feed, i);
      const GhAgentActivityPresentation *p = gh_agent_activity_item_get_presentation(activity);
      if (!p || (p->live_deadline && p->live_deadline <= g_get_real_time()))
        continue;
      GhTimelineItem *item = g_hash_table_lookup(old_by_object, activity);
      if (!item) {
        item = g_object_new(GH_TYPE_TIMELINE_ITEM, NULL);
        g_ptr_array_add(refs, item);
        item->activity = g_object_ref(activity);
        item->agent = TRUE;
        item->event_at = p->created_at;
        timeline_item_init_time(item, NULL);
        g_signal_connect_object(activity, "notify::presentation", G_CALLBACK(on_activity_changed),
                                self, G_CONNECT_SWAPPED);
      } else if (item->event_at != p->created_at) {
        item->event_at = p->created_at;
        g_autoptr(GDateTime) when = g_date_time_new_from_unix_local(p->created_at);
        gint day = when ? day_key(when) : 0;
        sections_changed |= item->day != day;
        item->day = day;
        if (item->day_label) {
          g_autoptr(GDateTime) now = g_date_time_new_now_local();
          item_refresh_day(item, now);
        }
      }
      item->activity_seq = p->wire_seq;
      if (g_strcmp0(item->activity_anchor, p->anchor_id) || g_strcmp0(item->activity_turn, p->turn_id) ||
          g_strcmp0(item->activity_request, p->request_id)) {
        g_free(item->activity_anchor);
        g_free(item->activity_turn);
        g_free(item->activity_request);
        item->activity_anchor = g_strdup(p->anchor_id);
        item->activity_turn = g_strdup(p->turn_id);
        item->activity_request = g_strdup(p->request_id);
      }
      gchar *scope = gh_agent_activity_item_dup_sequence_scope(activity);
      g_ptr_array_add(scopes, scope);
      GhTimelinePlacement placement = { .item = item, .at = p->created_at,
        .id = p->anchor_id, .scope = scope, .seq = p->wire_seq, .live = feed == self->live };
      g_array_append_val(placements, placement);
    }
  }

  if (self->event) {
    GhTimelinePlacement placement = { .item = self->event, .at = self->event->event_at, .timer = TRUE };
    g_array_append_val(placements, placement);
  }

  for (guint i = 0; self->departures && i < self->departures->len; i++) {
    GhTimelineItem *item = self->departures->pdata[i];
    GhTimelinePlacement placement = { .item = item, .at = item->event_at,
                                      .id = item->event_text, .timer = TRUE };
    g_array_append_val(placements, placement);
  }

  g_autoptr(GPtrArray) next = gh_timeline_merge(placements);
  GhTimelineSplice splice = gh_timeline_merge_splice(self->items, next);
  if (splice.removed || splice.added) {
    /* Ref before removing: repositioned rows can occur on both sides. */
    for (guint i = 0; i < splice.added; i++)
      g_object_ref(next->pdata[splice.position + i]);
    for (guint i = 0; i < splice.removed; i++) {
      GhTimelineItem *item = self->items->pdata[splice.position + i];
      if (item->activity && !g_ptr_array_find(next, item, NULL))
        g_signal_handlers_disconnect_by_data(item->activity, self);
    }
    g_ptr_array_remove_range(self->items, splice.position, splice.removed);
    for (guint i = 0; i < splice.added; i++)
      g_ptr_array_insert(self->items, splice.position + i, next->pdata[splice.position + i]);
    timeline_refresh_runs(self, splice.position ? splice.position - 1 : 0,
                          splice.position + splice.added + 1);
    g_list_model_items_changed(G_LIST_MODEL(self), splice.position, splice.removed, splice.added);
  }
  for (guint i = 0; i < refs->len; i++)
    GH_TIMELINE_ITEM(refs->pdata[i])->arriving = FALSE;
  if (sections_changed && self->items->len)
    gtk_section_model_sections_changed(GTK_SECTION_MODEL(self), 0, self->items->len);
}

static gboolean
timeline_read_departures(GhTimeline *self)
{
  if (!GH_IS_CONVERSATION(self->source))
    return FALSE;
  g_autoptr(GVariant) rows = gh_conversation_load_departures(GH_CONVERSATION(self->source));
  if (!rows || (self->departure_state && g_variant_equal(rows, self->departure_state)))
    return FALSE;
  g_clear_pointer(&self->departure_state, g_variant_unref);
  self->departure_state = g_variant_ref(rows);
  g_clear_pointer(&self->departures, g_ptr_array_unref);
  self->departures = g_ptr_array_new_with_free_func(g_object_unref);
  GVariantIter iter;
  const gchar *pubkey;
  gint64 at;
  g_variant_iter_init(&iter, rows);
  while (g_variant_iter_next(&iter, "(&sx)", &pubkey, &at)) {
    g_autofree gchar *name = gh_display_name_for(pubkey);
    /* TRANSLATORS: %s is the member's name or short npub. */
    gchar *text = g_strdup_printf(_("%s left the group"), name);
    g_ptr_array_add(self->departures, timeline_item_new_event(text, at, NULL));
  }
  return TRUE;
}

static void
timeline_sync_departures(GhTimeline *self)
{
  if (timeline_read_departures(self))
    timeline_rebuild(self);
}

static void
timeline_source_changed(GhTimeline *self)
{
  timeline_read_departures(self);
  timeline_rebuild(self);
}

static void
timeline_sync_event(GhTimeline *self)
{
  gint64 seconds = 0;
  gint64 at = gh_conversation_get_timer_change(GH_CONVERSATION(self->source), &seconds);
  g_clear_object(&self->event);
  if (at > 0)
    self->event = timeline_item_new_event(timer_event_text(seconds), at, NULL);
  timeline_rebuild(self);
}

static void
timeline_set_live(GhTimeline *self, GListModel *live)
{
  if (self->live == live)
    return;
  if (self->live)
    g_signal_handlers_disconnect_by_data(self->live, self);
  g_set_object(&self->live, live);
  if (self->live)
    g_signal_connect_object(self->live, "items-changed", G_CALLBACK(timeline_rebuild),
                            self, G_CONNECT_SWAPPED);
  timeline_rebuild(self);
}

static GhTimeline *
timeline_new(GListModel *source, gboolean multi_party, GhReactionStore *reactions)
{
  GhTimeline *self = g_object_new(GH_TYPE_TIMELINE, NULL);
  self->source = g_object_ref(source);
  self->multi_party = multi_party;
  self->reactions = reactions;
  if (GH_IS_CONVERSATION(source)) {
    self->activity = gh_conversation_watch_agent_activity(GH_CONVERSATION(source));
    if (self->activity)
      g_signal_connect_object(self->activity, "items-changed", G_CALLBACK(timeline_rebuild),
                              self, G_CONNECT_SWAPPED);
    g_signal_connect_object(source, "notify::timer-changed-at", G_CALLBACK(timeline_sync_event),
                            self, G_CONNECT_SWAPPED);
    g_signal_connect_object(source, "departures-changed", G_CALLBACK(timeline_sync_departures),
                            self, G_CONNECT_SWAPPED);
    g_signal_connect_object(source, "notify::has-older", G_CALLBACK(timeline_sync_departures),
                            self, G_CONNECT_SWAPPED);
    g_signal_connect_object(source, "notify::has-newer", G_CALLBACK(timeline_sync_departures),
                            self, G_CONNECT_SWAPPED);
    timeline_read_departures(self);
    timeline_sync_event(self);
  } else {
    timeline_rebuild(self);
  }
  g_signal_connect_object(source, "items-changed", G_CALLBACK(timeline_source_changed), self,
                          G_CONNECT_SWAPPED);
  return self;
}

/* Find the first visible chat row at or after the raw source position.
 * Activity never serves as an unread anchor. */
static guint
timeline_index_of(GhTimeline *self, guint position)
{
  for (guint i = position; i < g_list_model_get_n_items(self->source); i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(self->source, i);
    for (guint j = 0; j < self->items->len; j++)
      if (timeline_at(self, j)->message == message && !timeline_at(self, j)->agent)
        return j;
  }
  return self->items->len;
}

static void
timeline_refresh_days(GhTimeline *self)
{
  g_autoptr(GDateTime) now = g_date_time_new_now_local();
  for (guint i = 0; i < self->items->len; i++)
    item_refresh_day(timeline_at(self, i), now);
}

static void
gh_timeline_dispose(GObject *object)
{
  GhTimeline *self = GH_TIMELINE(object);
  if (self->stream_expiry)
    g_clear_handle_id(&self->stream_expiry, g_source_remove);
  if (self->source)
    g_signal_handlers_disconnect_by_data(self->source, self);
  if (self->activity)
    g_signal_handlers_disconnect_by_data(self->activity, self);
  for (guint i = 0; i < self->items->len; i++) {
    GhTimelineItem *item = self->items->pdata[i];
    if (item->activity)
      g_signal_handlers_disconnect_by_data(item->activity, self);
  }
  g_clear_object(&self->activity);
  if (self->live)
    g_signal_handlers_disconnect_by_data(self->live, self);
  g_clear_object(&self->live);
  g_clear_pointer(&self->departure_state, g_variant_unref);
  g_clear_pointer(&self->departures, g_ptr_array_unref);
  g_clear_object(&self->event);
  g_clear_object(&self->source);
  G_OBJECT_CLASS(gh_timeline_parent_class)->dispose(object);
}

static void
gh_timeline_finalize(GObject *object)
{
  g_ptr_array_unref(GH_TIMELINE(object)->items);
  G_OBJECT_CLASS(gh_timeline_parent_class)->finalize(object);
}

static void
gh_timeline_class_init(GhTimelineClass *klass)
{
  G_OBJECT_CLASS(klass)->dispose = gh_timeline_dispose;
  G_OBJECT_CLASS(klass)->finalize = gh_timeline_finalize;
}

static void
gh_timeline_init(GhTimeline *self)
{
  self->items = g_ptr_array_new_with_free_func(g_object_unref);
}

/* ---- GhConversationView ------------------------------------------------------------- */

typedef struct {
  GhLinkPreviewState state;
  gchar *uri;
  gchar *sender;
  gchar *room; /* the conversation's room id: loaded bytes are reused only there */
  gchar *title;
  gchar *description;
  gchar *image_url;
  gchar *site_name;
  GhWebKind kind;
  GdkTexture *texture;
  /* The user allowed this message's uri to be loaded (a dialog, or a
   * "don't ask again" that was in force). Kept for the account's session
   * so that leaving the conversation never asks for it again. */
  gboolean approved;
  /* The texture's place in the view's budget (nostrc-bgjcp): only one the
   * view loaded itself (the picture cache bounds its own). */
  struct TextureBudget *budget;
  GList link;
} Preview;

/* Session-kept textures: their previews, least recently viewed first, and
 * the size of the distinct textures they hold (one picture shows under
 * every message of its sender: counted once). */
typedef struct TextureBudget {
  GQueue lru;
  GHashTable *holders; /* GdkTexture -> number of previews holding it */
  gsize bytes;
  gsize limit;
} TextureBudget;

static gsize
texture_bytes(GdkTexture *texture)
{
  return (gsize)gdk_texture_get_width(texture) * (gsize)gdk_texture_get_height(texture) * 4;
}

static gboolean picture_via_cache(GhConversationView *self, const gchar *id, Preview *preview);

static void
texture_budget_forget(Preview *preview)
{
  if (!preview->budget)
    return;
  TextureBudget *budget = preview->budget;
  g_queue_unlink(&budget->lru, &preview->link);
  guint holders = GPOINTER_TO_UINT(g_hash_table_lookup(budget->holders, preview->texture));
  if (holders > 1) {
    g_hash_table_insert(budget->holders, preview->texture, GUINT_TO_POINTER(holders - 1));
  } else {
    g_hash_table_remove(budget->holders, preview->texture);
    budget->bytes -= texture_bytes(preview->texture);
  }
  preview->budget = NULL;
}

static void
preview_free(Preview *preview)
{
  texture_budget_forget(preview);
  g_free(preview->uri);
  g_free(preview->sender);
  g_free(preview->room);
  g_free(preview->title);
  g_clear_object(&preview->texture);
  g_free(preview->description);
  g_free(preview->image_url);
  g_free(preview->site_name);
  g_free(preview);
}

typedef enum {
  OPEN_NONE,       /* nothing pending */
  OPEN_LATEST,     /* open at the newest message */
  OPEN_FIRST_UNREAD
} OpenScroll;

struct _GhConversationView {
  AdwBreakpointBin parent_instance;
  AdwBanner *banner;
  AdwBanner *visibility_banner;
  AdwBanner *history_banner;
  AdwBanner *group_banner;
  GtkScrolledWindow *scroller;
  GtkListView *message_list;
  GtkWidget *loading_box;
  GtkButton *jump_button;
  GtkLabel *jump_count;
  GtkWidget *locked_row;
  GtkLabel *locked_label;
  GtkWidget *undecryptable_row;
  GtkLabel *undecryptable_label;
  gboolean decrypt_pending;
  gchar *unreadable_reason;   /* why the group can't be read past a change (nostrc-prrl) */
  AdwBreakpoint *compact_breakpoint;
  AdwAlertDialog *link_dialog;
  AdwAlertDialog *preview_dialog;
  GtkCheckButton *preview_dont_ask;
  AdwAlertDialog *delete_dialog;

  GhConversation *conversation;
  GObject *live_feed_source;
  GhConversationLiveFeedFunc live_feed;
  TextureBudget textures;      /* nostrc-bgjcp */
  GhTimeline *timeline;
  GSettings *settings;
  gboolean compact;

  /* Scrolling */
  gboolean sticky;       /* keep the newest message in view */
  gboolean pin_pending;  /* a scroll to the newest message is queued */
  guint pin_idle;
  OpenScroll open_scroll;
  guint open_idle;
  guint open_target;     /* the first unread message's position */
  guint new_below;
  guint seen_newer_arrivals;
  gboolean loading_older;
  gboolean older_failed; /* the last load failed */
  gboolean older_retry_armed; /* left the top since: reaching it retries */
  gchar *older_raw_floor;
  guint older_visible, older_project_idle;
  GhConversationViewLoadOlder load_older;
  gpointer load_older_data;
  GDestroyNotify load_older_destroy;
  GhConversationViewWindowNavigate navigate_window;
  gpointer navigate_window_data;
  GhConversationViewLoadTarget load_target;
  gpointer load_target_data;
  gboolean loading_newer;
  gboolean newer_failed;

  /* Day changes */
  guint midnight_source;

  /* Delivery details */
  GhConversationViewDeliveryReport report_func;
  gpointer report_data;
  GDestroyNotify report_destroy;

  /* Links and previews */
  gchar *pending_link;     /* awaiting confirmation */
  gchar *pending_preview;  /* rumor id awaiting consent */
  GhWebContent *web;
  GhPictureUriFunc picture_uri;
  GObject *picture_source;
  GHashTable *allowed_senders; /* kind + sender, for the open conversation only */
  GhPictureCache *pictures;    /* nullable: per-contact consent and textures, app-wide */
  guint64 web_generation;
  GhSocialLists *emoji_lists;
  GHashTable *previews;    /* rumor id -> Preview */
  GCancellable *cancellable;
  GhLinkPreviewFetch fetch;
  GhLinkPreviewFinish finish;
  gpointer fetch_data;
  GDestroyNotify fetch_destroy;

  /* Immutable message bodies are formatted once per account/name generation.
   * The queue owns recency order, the hash owns entries. Worker results never
   * hold a row; they notify only the current generation on the main context. */
  GHashTable *render_cache;
  GQueue render_lru;
  gsize render_bytes;
  gchar *render_account;
  gchar *previews_account; /* whose loaded web content previews holds */
  guint64 render_generation;
  GCancellable *render_cancel;
  GnNostrReferenceResolver *reference_resolver;

  /* W26 slice B: reactions */
  GhReactionStore *reactions;
  GhConversationViewReactFunc react_func;
  gpointer react_data;
  GDestroyNotify react_destroy;

  /* Delete for Me / Delete for Everyone (groundhog/bubble-menu). */
  GhConversationViewDeleteFunc delete_func;
  gpointer delete_data;
  GDestroyNotify delete_destroy;
  gboolean read_only;
  GhConversationViewCanAskFunc can_ask_func;
  gpointer can_ask_data;
  GDestroyNotify can_ask_destroy;
  gchar *pending_delete;      /* the rumor id awaiting confirmation */
  gboolean pending_delete_everyone;

  guint announcements[3];
  gchar *last_announcement;

  /* Charter §7.15 state 11 (nostrc-lff5: a room too). */
  gchar *no_inbox_name;
  gboolean no_inbox_room;

  /* Row enricher (W26 polls). */
  GhConversationViewRowEnricher enricher;
  gpointer enricher_data;
};

enum { PROP_0, PROP_CONVERSATION, PROP_COMPACT, PROP_SETTINGS, PROP_RECIPIENT_WITHOUT_INBOX, N_PROPS };
static GParamSpec *props[N_PROPS];

enum { SIGNAL_CAN_REMOVE_GROUP_MESSAGE, SIGNAL_REMOVE_GROUP_MESSAGE, SIGNAL_GROUP_RETRY, SIGNAL_RETRY_REQUESTED, SIGNAL_UNLOCK_REQUESTED, SIGNAL_OPEN_URI, SIGNAL_OPEN_NOSTR_LINK, SIGNAL_COPY_TEXT,
       SIGNAL_PREVIEW_CHANGED, SIGNAL_RENDER_CHANGED, SIGNAL_ACTIONS_CHANGED,
       SIGNAL_PUBLIC_REFERENCE_ACTION, N_SIGNALS };
static guint signals[N_SIGNALS];

#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
static GhConversationView *open_probe_view;
static GhConversationOpenProbe open_probe;
static guint64 open_probe_generation;

GhConversationOpenProbe *
gh_conversation_open_probe_arm(GhConversationView *view, gboolean trace)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(view), NULL);
  open_probe_view = view;
  open_probe = (GhConversationOpenProbe) { 0 };
  open_probe.generation = ++open_probe_generation;
  open_probe.trace = trace;
  return &open_probe;
}

void
gh_conversation_open_probe_disarm(GhConversationView *view)
{
  if (open_probe_view == view)
    open_probe_view = NULL;
}

gboolean
gh_conversation_open_probe_scroll_pending(GhConversationView *view)
{
  return view->open_scroll != OPEN_NONE || view->open_idle || view->pin_idle ||
         view->pin_pending;
}

void
gh_conversation_open_probe_bind(GhMessageRow *row, gint64 elapsed_us,
                                guint widgets, guint optional_flags)
{
  /* GtkListView may bind synchronously in set_model(), before the row has
   * an ancestor. The opt-in test arms exactly one view at a time. */
  (void)row;
  if (!open_probe_view || !open_probe.entry_us || !open_probe.trace)
    return;
  gint64 now = g_get_monotonic_time();
  if (!open_probe.first_bind_us)
    open_probe.first_bind_us = now - elapsed_us;
  open_probe.last_bind_us = now;
  open_probe.bind_count++;
  open_probe.bind_wall_us += elapsed_us;
  open_probe.bind_wall_max_us = MAX(open_probe.bind_wall_max_us, elapsed_us);
  if (!optional_flags && !open_probe.plain_row_widgets)
    open_probe.plain_row_widgets = widgets;
  open_probe.optional_replies += !!(optional_flags & GH_OPEN_REPLY);
  open_probe.optional_attachments += !!(optional_flags & GH_OPEN_ATTACHMENT);
  open_probe.optional_polls += !!(optional_flags & GH_OPEN_POLL);
  open_probe.optional_links += !!(optional_flags & GH_OPEN_LINK);
  open_probe.optional_audio += !!(optional_flags & GH_OPEN_AUDIO);
  open_probe.optional_reactions += !!(optional_flags & GH_OPEN_REACTION);
}

void
gh_conversation_open_probe_construct(gint64 elapsed_us)
{
  if (!open_probe_view || !open_probe.entry_us || !open_probe.trace)
    return;
  open_probe.row_construct_count++;
  open_probe.row_construct_wall_us += elapsed_us;
}

void
gh_conversation_open_probe_dispose(gint64 elapsed_us)
{
  if (!open_probe_view || !open_probe.entry_us || !open_probe.trace)
    return;
  open_probe.row_dispose_count++;
  open_probe.row_dispose_wall_us += elapsed_us;
}
#endif

G_DEFINE_FINAL_TYPE(GhConversationView, gh_conversation_view, ADW_TYPE_BREAKPOINT_BIN)

/* ---- announcements ------------------------------------------------------------------ */

/* Only while the window is active: notifications cover the rest (charter
 * §7.14). */
static void
announce(GhConversationView *self, const gchar *text, GtkAccessibleAnnouncementPriority priority)
{
  GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));
  if (!GTK_IS_WINDOW(root) || !gtk_window_is_active(GTK_WINDOW(root)) ||
      !gtk_widget_get_mapped(GTK_WIDGET(self)))
    return;
  gh_accessible_announce(GTK_ACCESSIBLE(self), text, priority);
  if ((guint)priority < G_N_ELEMENTS(self->announcements))
    self->announcements[priority]++;
  g_free(self->last_announcement);
  self->last_announcement = g_strdup(text);
}

/* ---- scrolling ---------------------------------------------------------------------- */

static GtkAdjustment *
vadjustment(GhConversationView *self)
{
  return gtk_scrolled_window_get_vadjustment(self->scroller);
}

static gdouble
distance_to_bottom(GhConversationView *self)
{
  GtkAdjustment *adj = vadjustment(self);
  return gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj) -
         gtk_adjustment_get_value(adj);
}

static guint
n_visible(GhConversationView *self)
{
  return self->timeline ? g_list_model_get_n_items(G_LIST_MODEL(self->timeline)) : 0;
}

static void
update_jump(GhConversationView *self)
{
  gboolean shown = (!self->sticky ||
                    (self->conversation && gh_conversation_get_has_newer(self->conversation))) &&
                   n_visible(self) > 0;
  gtk_widget_set_visible(GTK_WIDGET(self->jump_button), shown);
  gtk_widget_set_visible(GTK_WIDGET(self->jump_count), self->new_below > 0);
  g_autofree gchar *count = g_strdup_printf("%u", self->new_below);
  gtk_label_set_text(self->jump_count, count);
  g_autofree gchar *label =
    self->new_below > 0
      ? g_strdup_printf(g_dngettext(NULL, "Jump to Latest, %u new message",
                                    "Jump to Latest, %u new messages", self->new_below),
                        self->new_below)
      : g_strdup(_("Jump to Latest"));
  gtk_accessible_update_property(GTK_ACCESSIBLE(self->jump_button),
                                 GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
}

static void
on_newer_arrivals(GhConversationView *self)
{
  guint arrivals = self->conversation
    ? gh_conversation_get_newer_arrivals(self->conversation) : 0;
  if (arrivals > self->seen_newer_arrivals)
    self->new_below += arrivals - self->seen_newer_arrivals;
  self->seen_newer_arrivals = arrivals;
  update_jump(self);
}

static void
set_sticky(GhConversationView *self, gboolean sticky)
{
  self->sticky = sticky;
  if (sticky && (!self->conversation || !gh_conversation_get_has_newer(self->conversation)))
    self->new_below = 0;
  update_jump(self);
}

/* Older history is listed as the reader reaches the top of what is listed
 * (nostrc-p15n5.2: no button; the sliding window loads it). The top is its
 * first quarter page: the first message scrolled into view rests below its
 * day separator. The messages on screen stay where they are. After a
 * failure it is not asked for again until the reader has left the top (more
 * than a page down) and come back, so a failing loader cannot spin. */
static void
request_older(GhConversationView *self)
{
  if (!self->conversation || !self->load_older || self->loading_older ||
      !gh_conversation_get_has_older(self->conversation))
    return;
  self->loading_older = TRUE;
  g_clear_pointer(&self->older_raw_floor, g_free);
  g_autoptr(GhMessage) first = g_list_model_get_item(G_LIST_MODEL(self->conversation), 0);
  const gchar *floor = NULL;
  if (first && gh_message_is_buzz(first) && gh_conversation_get_floor(self->conversation, NULL, &floor)) {
    self->older_raw_floor = g_strdup(floor);
    self->older_visible = n_visible(self);
  }
  self->older_failed = FALSE;
  gtk_widget_set_visible(self->loading_box, TRUE);
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
  if (open_probe_view == self && open_probe.entry_us && open_probe.trace)
    open_probe.older_requests++;
#endif
  self->load_older(self, self->conversation, self->load_older_data);
}

static void
maybe_load_older(GhConversationView *self)
{
  GtkAdjustment *adj = vadjustment(self);
  gdouble page = gtk_adjustment_get_page_size(adj);
  if (page <= 0)
    return;
  gdouble value = gtk_adjustment_get_value(adj);
  if (self->older_failed) {
    if (value > page)
      self->older_retry_armed = TRUE;
    if (!self->older_retry_armed)
      return;
  }
  if (value > page / 4)
    return;
  self->older_retry_armed = FALSE;
  request_older(self);
}

static void
maybe_load_newer(GhConversationView *self)
{
  if (!self->conversation || !self->navigate_window || self->loading_newer ||
      self->newer_failed || !gh_conversation_get_has_newer(self->conversation) ||
      self->open_scroll != OPEN_NONE)
    return;
  GtkAdjustment *adj = vadjustment(self);
  gdouble page = gtk_adjustment_get_page_size(adj);
  if (page <= 0 || distance_to_bottom(self) > page / 4)
    return;
  self->loading_newer = TRUE;
  self->navigate_window(self, self->conversation, GH_CONVERSATION_WINDOW_NEWER,
                        self->navigate_window_data);
}

static gboolean
pin_to_latest(gpointer data)
{
  GhConversationView *self = data;
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
  if (open_probe_view == self && open_probe.entry_us && open_probe.trace) {
    open_probe.pin_count++;
    open_probe.last_scroll_us = g_get_monotonic_time();
  }
#endif
  self->pin_idle = 0;
  GtkAdjustment *adj = vadjustment(self);
  gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
  self->pin_pending = FALSE;
  set_sticky(self, TRUE);
  return G_SOURCE_REMOVE;
}

static void
queue_pin(GhConversationView *self)
{
  self->pin_pending = TRUE;
  if (!self->pin_idle)
    self->pin_idle = g_idle_add_full(G_PRIORITY_HIGH_IDLE, pin_to_latest, self, NULL);
}

/* The scroll a newly shown conversation opens with, once the list has a
 * size: the newest message, or the first unread one at the top. It runs
 * after layout (an idle): a scroll made while the list allocates is
 * overridden by the list's own anchor. */
static gboolean
run_open_scroll(gpointer data)
{
  GhConversationView *self = data;
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
  if (open_probe_view == self && open_probe.entry_us && open_probe.trace) {
    open_probe.open_scroll_count++;
    open_probe.last_scroll_us = g_get_monotonic_time();
  }
#endif
  self->open_idle = 0;
  GtkAdjustment *adj = vadjustment(self);
  if (self->open_scroll == OPEN_NONE || gtk_adjustment_get_page_size(adj) <= 0)
    return G_SOURCE_REMOVE;
  /* open_scroll stays set until the end, so on_value_changed() ignores
   * these moves. */
  gdouble upper = gtk_adjustment_get_upper(adj);
  gdouble page = gtk_adjustment_get_page_size(adj);
  gtk_adjustment_set_value(adj, upper - page);
  if (self->open_scroll == OPEN_FIRST_UNREAD && self->open_target < n_visible(self)) {
    /* From the bottom, scrolling an earlier message into view puts it at
     * the top of the list. Whether the view then rests at the bottom is
     * known once it is laid out (on_value_changed()), unless it all fits. */
    gtk_list_view_scroll_to(self->message_list, self->open_target, GTK_LIST_SCROLL_NONE, NULL);
    self->open_scroll = OPEN_NONE;
    if (upper <= page + EDGE_SLACK) {
      set_sticky(self, TRUE);
    } else {
      self->sticky = FALSE;
      update_jump(self);
    }
  } else {
    self->open_scroll = OPEN_NONE;
    set_sticky(self, TRUE);
    queue_pin(self);
  }
  /* Opened at the top (unread messages still unloaded), or all of it fits:
   * no scroll may follow to ask for the older history, so ask now. */
  maybe_load_older(self);
  return G_SOURCE_REMOVE;
}

static void
queue_open_scroll(GhConversationView *self)
{
  if (self->open_scroll != OPEN_NONE && !self->open_idle &&
      gtk_adjustment_get_page_size(vadjustment(self)) > 0)
    self->open_idle = g_idle_add_full(G_PRIORITY_HIGH_IDLE, run_open_scroll, self, NULL);
}

static void
on_adjustment_changed(GhConversationView *self)
{
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
  if (open_probe_view == self && open_probe.entry_us && open_probe.trace) {
    open_probe.adjustment_changes++;
    if (!open_probe.first_allocation_us &&
        gtk_adjustment_get_page_size(vadjustment(self)) > 0)
      open_probe.first_allocation_us = g_get_monotonic_time();
  }
#endif
  queue_open_scroll(self);
  if (self->sticky && self->open_scroll == OPEN_NONE)
    queue_pin(self);
  maybe_load_older(self);
  maybe_load_newer(self);
}

static void
on_value_changed(GhConversationView *self)
{
  if (self->pin_pending || self->open_scroll != OPEN_NONE)
    return;
  gboolean at_bottom = distance_to_bottom(self) <= EDGE_SLACK;
  if (at_bottom != self->sticky || (at_bottom && self->new_below))
    set_sticky(self, at_bottom);
  maybe_load_older(self);
  maybe_load_newer(self);
}

void
gh_conversation_view_scroll_to_latest(GhConversationView *self)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  guint n = n_visible(self);
  if (n > 0)
    gtk_list_view_scroll_to(self->message_list, n - 1, GTK_LIST_SCROLL_NONE, NULL);
  set_sticky(self, TRUE);
  queue_pin(self);
}

gboolean
gh_conversation_view_get_at_latest(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  return self->sticky;
}

guint
gh_conversation_view_get_new_below(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), 0);
  return self->new_below;
}

/* ---- day changes -------------------------------------------------------------------- */

/* Expiry (charter §3.7) has one source of truth: the conversation itself.
 * G07's GhExpiry takes a message out of it when it expires (and the store
 * never lists or admits an expired one), so the view shows exactly what the
 * conversation holds and runs no expiry timer of its own. */

static void schedule_midnight(GhConversationView *self);

static gboolean
on_midnight(gpointer data)
{
  GhConversationView *self = data;
  self->midnight_source = 0;
  if (self->timeline)
    timeline_refresh_days(self->timeline);
  schedule_midnight(self);
  return G_SOURCE_REMOVE;
}

/* "Today" becomes "Yesterday" at the next local midnight. */
static void
schedule_midnight(GhConversationView *self)
{
  g_clear_handle_id(&self->midnight_source, g_source_remove);
  if (!self->timeline)
    return;
  g_autoptr(GDateTime) now = g_date_time_new_now_local();
  g_autoptr(GDateTime) today = g_date_time_new_local(g_date_time_get_year(now),
                                                     g_date_time_get_month(now),
                                                     g_date_time_get_day_of_month(now), 0, 0, 0);
  g_autoptr(GDateTime) tomorrow = g_date_time_add_days(today, 1);
  gint64 seconds = g_date_time_difference(tomorrow, now) / G_TIME_SPAN_SECOND + 1;
  self->midnight_source = g_timeout_add_seconds((guint)CLAMP(seconds, 1, 86400 + 3600),
                                                on_midnight, self);
}

typedef struct {
  gchar *id;
  gchar *markup;
  GPtrArray *blocks;     /* GnMarkdownPangoBlock; NULL without a table */
  gchar *reference_uri;
  GnNostrReference *reference_descriptor;
  GnNostrReferenceCardRole reference_role;
  gchar *reference_original; /* verified embedded original of a repost */
  gchar *copy_text;      /* a repost's or quote's human text (nostrc-tv98u) */
  gboolean repost;       /* the reference came from a repost or quote body */
  gchar *preview_uri;
  gchar *image_uri;
  gsize bytes;
  gboolean pending;
} RenderEntry;

typedef struct {
  gchar *id;
  gchar *account;
  gchar *body;
  guint64 generation;
} RenderJob;

typedef struct {
  GnMarkdownDocument *document;
  gchar *preview_uri;
  gchar *image_uri;
} RenderResult;

static void
render_result_free(RenderResult *result)
{
  if (!result) return;
  gn_markdown_document_free(result->document);
  g_free(result->preview_uri);
  g_free(result->image_uri);
  g_free(result);
}
G_DEFINE_AUTOPTR_CLEANUP_FUNC(RenderResult, render_result_free)

static void
render_entry_free(RenderEntry *entry)
{
  g_free(entry->id);
  g_free(entry->markup);
  g_clear_pointer(&entry->blocks, g_ptr_array_unref);
  g_free(entry->reference_uri);
  gn_nostr_reference_free(entry->reference_descriptor);
  g_free(entry->reference_original);
  g_free(entry->copy_text);
  g_free(entry->preview_uri);
  g_free(entry->image_uri);
  g_free(entry);
}

static void
render_job_free(RenderJob *job)
{
  g_free(job->id);
  g_free(job->account);
  g_free(job->body);
  g_free(job);
}

/* A repost or quote body (nostrc-boq9.5, nostrc-tv98u): the card shows the
 * shared note. A quote's bubble shows its own text (@quote_text, rendered as
 * any message); a repost's shows a sentence only while the card can't show
 * the note, and the row hides it once the card has resolved it. */
static void
render_entry_set_repost(RenderEntry *entry, GnNostrRepostDescriptor *repost,
                        const gchar *quote_text)
{
  entry->repost = TRUE;
  entry->reference_descriptor = g_steal_pointer(&repost->target);
  entry->reference_uri = g_strdup(entry->reference_descriptor->uri);
  entry->reference_role = repost->quote ? GN_NOSTR_REFERENCE_CARD_ROLE_QUOTE
                                        : GN_NOSTR_REFERENCE_CARD_ROLE_REPOST;
  entry->reference_original = g_steal_pointer(&repost->original_json);
  entry->copy_text = gn_nostr_shared_note_copy_text(quote_text, entry->reference_descriptor);
  if (!repost->quote) {
    g_free(entry->markup);
    entry->markup = g_markup_escape_text(_("The reposted note isn't available on this device."), -1);
  }
}

/* A message mentioning a note or address shows it on a card too. */
static void
render_entry_collect_reference(RenderEntry *entry, const GnMarkdownDocument *document)
{
  if (entry->repost)
    return;
  g_clear_pointer(&entry->reference_uri, g_free);
  g_clear_pointer(&entry->reference_descriptor, gn_nostr_reference_free);
  entry->reference_role = GN_NOSTR_REFERENCE_CARD_ROLE_MENTION;
  for (guint i = 0; document && i < document->tokens->len; i++) {
    const GnMarkdownToken *token = g_ptr_array_index(document->tokens, i);
    if (token->kind != GN_MARKDOWN_NOSTR_REFERENCE &&
        !(token->kind == GN_MARKDOWN_LINK && token->target &&
          g_str_has_prefix(token->target, "nostr:")))
      continue;
    g_autoptr(GnNostrReference) parsed = gn_nostr_reference_parse(token->target);
    if (parsed && (parsed->type == GN_NOSTR_REFERENCE_EVENT ||
                   parsed->type == GN_NOSTR_REFERENCE_ADDRESS)) {
      entry->reference_descriptor = g_steal_pointer(&parsed);
      entry->reference_uri = g_strdup(entry->reference_descriptor->uri);
      return;
    }
  }
}

static gsize
render_blocks_size(GPtrArray *blocks)
{
  gsize size = 0;
  for (guint i = 0; blocks && i < blocks->len; i++) {
    GnMarkdownPangoBlock *block = g_ptr_array_index(blocks, i);
    size += sizeof *block + (block->markup ? strlen(block->markup) : 0) +
            (block->source ? strlen(block->source) : 0);
    for (gchar **cell = block->cells; cell && *cell; cell++)
      size += strlen(*cell) + sizeof *cell;
  }
  return size;
}

/* Formats a parsed message into the entry: its markup and, with a table,
 * its blocks (the row lays a table out as a grid of cells). */
static void
render_entry_format(RenderEntry *entry, const GnMarkdownDocument *document,
                    const gchar *account)
{
  g_free(entry->markup);
  entry->markup = gh_link_policy_format_markdown(document, account);
  g_clear_pointer(&entry->blocks, g_ptr_array_unref);
  entry->blocks = gh_link_policy_format_markdown_blocks(document, account);
  /* Opt-in (G_MESSAGES_DEBUG): pipe lines that are not a table say why,
   * by line and code point, never with the message text. */
  if (!gn_markdown_pango_blocks_have_table(entry->blocks) && strchr(document->source, '|') &&
      !g_log_writer_default_would_drop(G_LOG_LEVEL_DEBUG, G_LOG_DOMAIN)) {
    g_autofree gchar *why = gn_markdown_explain_no_table(document->source, -1);
    if (why)
      g_debug("Groundhog found no Markdown table in message %.8s: %s", entry->id, why);
  }
}

static gsize
render_entry_size(RenderEntry *entry)
{
  return strlen(entry->markup) + render_blocks_size(entry->blocks) +
         (entry->reference_uri ? strlen(entry->reference_uri) : 0) +
         (entry->reference_original ? strlen(entry->reference_original) : 0) +
         (entry->copy_text ? strlen(entry->copy_text) : 0) +
         (entry->preview_uri ? strlen(entry->preview_uri) : 0) +
         (entry->image_uri ? strlen(entry->image_uri) : 0);
}

static void
render_cache_reset(GhConversationView *self)
{
  self->render_generation++;
  if (self->render_cancel)
    g_cancellable_cancel(self->render_cancel);
  g_clear_object(&self->render_cancel);
  self->render_cancel = g_cancellable_new();
  g_queue_clear(&self->render_lru);
  g_hash_table_remove_all(self->render_cache);
  self->render_bytes = 0;
}

static void
render_cache_trim(GhConversationView *self)
{
  while (g_hash_table_size(self->render_cache) > RENDER_CACHE_MAX_ITEMS ||
         self->render_bytes > RENDER_CACHE_MAX_BYTES) {
    RenderEntry *oldest = g_queue_pop_head(&self->render_lru);
    if (!oldest) break;
    self->render_bytes -= oldest->bytes;
    g_hash_table_remove(self->render_cache, oldest->id);
  }
}

static void
render_worker(GTask *task, gpointer source, gpointer task_data, GCancellable *cancel)
{
  (void)source;
  RenderJob *job = task_data;
  if (g_cancellable_is_cancelled(cancel)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "render cancelled");
    return;
  }
  RenderResult *result = g_new0(RenderResult, 1);
  result->document = gn_markdown_parse(job->body, -1);
  result->preview_uri = gh_link_policy_dup_preview_uri(job->body);
  result->image_uri = gh_link_policy_dup_image_uri(job->body);
  g_task_return_pointer(task, result, (GDestroyNotify)render_result_free);
}

static void
render_worker_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)data;
  GhConversationView *self = GH_CONVERSATION_VIEW(source);
  GTask *task = G_TASK(result);
  RenderJob *job = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autoptr(RenderResult) rendered = g_task_propagate_pointer(task, &error);
  if (!rendered || !rendered->document ||
      job->generation != self->render_generation ||
      g_strcmp0(job->account, self->render_account) != 0)
    return;
  RenderEntry *entry = g_hash_table_lookup(self->render_cache, job->id);
  if (!entry || !entry->pending)
    return;
  self->render_bytes -= entry->bytes;
  if (!rendered->document->truncated) {
    render_entry_format(entry, rendered->document, job->account);
    render_entry_collect_reference(entry, rendered->document);
  }
  g_free(entry->preview_uri);
  g_free(entry->image_uri);
  entry->preview_uri = g_steal_pointer(&rendered->preview_uri);
  entry->image_uri = g_steal_pointer(&rendered->image_uri);
  entry->bytes = render_entry_size(entry);
  self->render_bytes += entry->bytes;
  /* A budgeted parser must not silently drop message text. The full escaped
   * fallback stays visible when its input or token limit was reached. */
  entry->pending = FALSE;
  render_cache_trim(self);
  g_signal_emit(self, signals[SIGNAL_RENDER_CHANGED], 0, job->id);
}

static RenderEntry *
render_cache_ensure(GhConversationView *self, GhMessage *message, gboolean eager)
{
  const gchar *id = gh_message_get_rumor_id(message);
  if (!id || !self->render_account ||
      g_strcmp0(self->render_account, gh_message_get_account(message)) != 0)
    return NULL;
  RenderEntry *entry = g_hash_table_lookup(self->render_cache, id);
  if (entry) {
    g_queue_remove(&self->render_lru, entry);
    g_queue_push_tail(&self->render_lru, entry);
    return entry;
  }
  const gchar *content = gh_message_get_content(message);
  /* A repost or quote's JSON is never shown or parsed as text: the bubble
   * renders a quote's own text, a repost only a sentence (nostrc-tv98u),
   * already in the first, unrendered markup. */
  g_autofree gchar *quote_text = NULL;
  g_autoptr(GnNostrRepostDescriptor) repost = gn_nostr_shared_note_parse(content, &quote_text);
  g_autofree gchar *shown = repost && repost->quote
    ? gn_nostr_shared_note_shown_text(quote_text, repost->target) : NULL;
  const gchar *body = repost ? (shown ? shown : "") : (content ? content : "");
  g_autofree gchar *valid = g_utf8_make_valid(body, -1);
  entry = g_new0(RenderEntry, 1);
  entry->id = g_strdup(id);
  entry->markup = g_markup_escape_text(valid, -1);
  if (repost)
    render_entry_set_repost(entry, repost, quote_text);
  if (repost && !repost->quote) {
    /* Nothing of a repost's own to render. */
  } else if (eager && strlen(body) <= RENDER_WORKER_THRESHOLD) {
    g_autoptr(GnMarkdownDocument) document = gn_markdown_parse(body, -1);
    entry->preview_uri = gh_link_policy_dup_preview_uri(body);
    entry->image_uri = gh_link_policy_dup_image_uri(body);
    if (!document->truncated) {
      render_entry_format(entry, document, self->render_account);
      render_entry_collect_reference(entry, document);
    }
  } else {
    /* The portable parser rejects oversized input. Do not copy or queue it;
     * the escaped body above remains selectable in full. */
    entry->pending = strlen(body) <= GN_MARKDOWN_MAX_INPUT_BYTES;
  }
  entry->bytes = render_entry_size(entry);
  g_hash_table_insert(self->render_cache, g_strdup(id), entry);
  g_queue_push_tail(&self->render_lru, entry);
  self->render_bytes += entry->bytes;
  if (entry->pending) {
    RenderJob *job = g_new0(RenderJob, 1);
    job->id = g_strdup(id);
    job->account = g_strdup(self->render_account);
    job->body = g_strdup(body);
    job->generation = self->render_generation;
    GTask *task = g_task_new(self, self->render_cancel, render_worker_done, NULL);
    g_task_set_task_data(task, job, (GDestroyNotify)render_job_free);
    g_task_run_in_thread(task, render_worker);
    g_object_unref(task);
  }
  render_cache_trim(self);
  return g_hash_table_lookup(self->render_cache, id);
}

const gchar *
gh_conversation_view_get_render_markup(GhConversationView *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), "");
  g_return_val_if_fail(GH_IS_MESSAGE(message), "");
  RenderEntry *entry = render_cache_ensure(self, message, FALSE);
  return entry ? entry->markup : NULL;
}

GPtrArray *
gh_conversation_view_get_render_blocks(GhConversationView *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  RenderEntry *entry = render_cache_ensure(self, message, FALSE);
  return entry ? entry->blocks : NULL;
}

gboolean
gh_conversation_view_get_reference(GhConversationView *self, GhMessage *message,
                                   const gchar **uri)
{
  return gh_conversation_view_get_reference_target(self, message, uri, NULL, NULL) != NULL;
}

const GnNostrReference *
gh_conversation_view_get_reference_target(GhConversationView *self, GhMessage *message,
                                          const gchar **uri,
                                          GnNostrReferenceCardRole *role,
                                          const gchar **verified_original)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  RenderEntry *entry = render_cache_ensure(self, message, FALSE);
  gboolean found = entry && entry->reference_uri != NULL;
  if (uri) *uri = found ? entry->reference_uri : NULL;
  if (role) *role = found ? entry->reference_role : GN_NOSTR_REFERENCE_CARD_ROLE_MENTION;
  if (verified_original) *verified_original = found ? entry->reference_original : NULL;
  return found ? entry->reference_descriptor : NULL;
}

const gchar *
gh_conversation_view_get_preview_uri(GhConversationView *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  RenderEntry *entry = render_cache_ensure(self, message, FALSE);
  return entry ? entry->preview_uri : NULL;
}

const gchar *
gh_conversation_view_get_image_uri(GhConversationView *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  RenderEntry *entry = render_cache_ensure(self, message, FALSE);
  return entry ? entry->image_uri : NULL;
}

void
gh_conversation_view_set_reference_resolver(GhConversationView *self,
                                             GnNostrReferenceResolver *resolver)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  g_return_if_fail(!resolver || GN_IS_NOSTR_REFERENCE_RESOLVER(resolver));
  if (g_set_object(&self->reference_resolver, resolver))
    gh_conversation_view_references_changed(self);
}

GnNostrReferenceResolver *
gh_conversation_view_get_reference_resolver(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  return self->reference_resolver;
}

void
gh_conversation_view_references_changed(GhConversationView *self)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  g_signal_emit(self, signals[SIGNAL_RENDER_CHANGED], 0, NULL);
}

static void
on_render_name_changed(GhConversationView *self, const gchar *pubkey)
{
  (void)pubkey;
  render_cache_reset(self);
  if (!self->conversation) return;
  GListModel *model = G_LIST_MODEL(self->conversation);
  guint n = g_list_model_get_n_items(model);
  for (guint i = n > RENDER_PREWARM_ITEMS ? n - RENDER_PREWARM_ITEMS : 0; i < n; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(model, i);
    render_cache_ensure(self, message, TRUE);
    g_signal_emit(self, signals[SIGNAL_RENDER_CHANGED], 0,
                  gh_message_get_rumor_id(message));
  }
}

/* ---- messages of the shown conversation ---------------------------------------------- */

/* A send failure is announced assertively (charter §7.6, §7.14). */
static void
on_message_status(GhConversationView *self, GParamSpec *pspec, GhMessage *message)
{
  (void)pspec;
  GhMessageStatus status = gh_message_get_status(message);
  if (status == GH_MESSAGE_STATUS_NOT_SENT)
    announce(self, _("Message not sent"), GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
  else if (status == GH_MESSAGE_STATUS_CANNOT_SEND_NO_INBOX)
    announce(self, gh_message_status_get_accessible_description_for(
               status, g_strv_length((gchar **) gh_message_get_recipients(message))),
             GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
}

static void
watch_message(GhConversationView *self, GhMessage *message)
{
  if (gh_message_is_self(message))
    g_signal_connect_object(message, "notify::status", G_CALLBACK(on_message_status), self,
                            G_CONNECT_SWAPPED);
}

static void
unwatch_messages(GhConversationView *self)
{
  if (!self->conversation)
    return;
  GListModel *model = G_LIST_MODEL(self->conversation);
  for (guint i = 0; i < g_list_model_get_n_items(model); i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(model, i);
    g_signal_handlers_disconnect_by_data(message, self);
  }
}

static void
on_conversation_changed(GhConversationView *self, guint position, guint removed, guint added,
                        GListModel *model)
{
  (void)removed;
  for (guint i = position; i < position + added; i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(model, i);
    g_signal_handlers_disconnect_by_data(message, self);
    watch_message(self, message);
    /* Only the opening viewport and nearby rows are warm. Historic pages
     * outside it render on a worker if a row is actually requested. */
    if (i + RENDER_PREWARM_ITEMS >= position + added && gh_message_is_buzz_top_level(message) &&
        !gh_message_is_buzz_rich(message))
      render_cache_ensure(self, message, TRUE);
  }
}

/* New messages at the end: stick to them, or count them for "Jump to
 * Latest", and announce a new incoming one. Older history arrives at the
 * start and moves nothing. */
static void
on_timeline_changed(GhConversationView *self, guint position, guint removed, guint added,
                    GListModel *timeline)
{
  if (added == 0 || position + added != g_list_model_get_n_items(timeline) ||
      self->open_scroll != OPEN_NONE || self->loading_newer)
    return;
  guint incoming = 0, messages = 0;
  g_autoptr(GhTimelineItem) last_incoming = NULL;
  for (guint i = position; i < position + added; i++) {
    g_autoptr(GhTimelineItem) item = g_list_model_get_item(timeline, i);
    if (!item->arriving || gh_message_is_buzz_history(item->message))
      continue; /* repositions, activity and explicit thread history do not announce */
    messages++;
    if (!gh_message_is_self(item->message)) {
      incoming++;
      g_set_object(&last_incoming, item);
    }
  }
  if (messages == 0)
    return;
  /* An own message (a local echo) always brings the view to the end. */
  if (self->sticky || incoming < messages) {
    set_sticky(self, TRUE);
    queue_pin(self);
  } else if (removed == 0) {
    self->new_below += incoming;
    update_jump(self);
  }
  if (last_incoming) {
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree gchar *text = gh_message_row_compose_summary(last_incoming->message, now);
    announce(self, text, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
  }
}

/* Closes a dialog of this conversation if it is on screen. */
static void
close_dialog(AdwDialog *dialog)
{
  if (gtk_widget_get_root(GTK_WIDGET(dialog)))
    gh_dialog_force_close(dialog);
}

static void
on_request_changed(GhConversationView *self)
{
  /* A newly accepted request may offer explicit web actions; a request may
   * never offer one. Refresh the bound rows when that status changes. */
  g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
}

static gboolean
is_multi_party(GhConversation *conversation)
{
  const gchar *const *peers = gh_conversation_get_peers(conversation);
  return peers && peers[0] && peers[1];
}

static void
cancel_previews(GhConversationView *self)
{
  if (self->cancellable) {
    g_cancellable_cancel(self->cancellable);
    g_clear_object(&self->cancellable);
  }
  self->web_generation++;
  g_hash_table_remove_all(self->allowed_senders);
  g_hash_table_remove_all(self->previews);
  g_clear_pointer(&self->pending_preview, g_free);
  g_clear_pointer(&self->pending_link, g_free);
}

/* Leaving a conversation (owner report: approvals were asked for again after
 * switching back). Its pending loads stop and its "don't ask again" senders
 * are forgotten (charter §2.1), but what this account's session already
 * loaded stays shown without another fetch, and a message whose uri the user
 * allowed is not asked about again: rumor ids are unique, so a kept entry
 * only ever matches its own message. An account switch, the Web Content
 * switch turning off, or a new fetcher still forget everything. */
static void
leave_conversation_previews(GhConversationView *self)
{
  if (self->cancellable) {
    g_cancellable_cancel(self->cancellable);
    g_clear_object(&self->cancellable);
  }
  self->web_generation++;
  g_hash_table_remove_all(self->allowed_senders);
  GHashTableIter iter;
  gpointer value;
  g_hash_table_iter_init(&iter, self->previews);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Preview *preview = value;
    if (preview->state == GH_LINK_PREVIEW_LOADED)
      continue;
    if (!preview->approved) {
      g_hash_table_iter_remove(&iter);
      continue;
    }
    /* Cancelled or failed: loads again, without asking, when next asked for. */
    preview->state = GH_LINK_PREVIEW_NONE;
  }
  g_clear_pointer(&self->pending_preview, g_free);
  g_clear_pointer(&self->pending_link, g_free);
}

void
gh_conversation_view_set_group_banner(GhConversationView *self, const gchar *title,
                                      gboolean can_retry)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  adw_banner_set_title(self->group_banner, title ? title : "");
  adw_banner_set_button_label(self->group_banner, can_retry ? _("Retry") : NULL);
  adw_banner_set_revealed(self->group_banner, title != NULL);
}

static void
on_group_retry(AdwBanner *banner, GhConversationView *self)
{
  (void)banner;
  g_signal_emit(self, signals[SIGNAL_GROUP_RETRY], 0);
}

static void
sync_history_partial(GhConversationView *self)
{
  adw_banner_set_revealed(self->history_banner,
    self->conversation && gh_conversation_get_history_partial(self->conversation));
}

static void
sync_visibility(GhConversationView *self)
{
  adw_banner_set_revealed(self->visibility_banner,
    self->conversation && gh_conversation_get_visibility_updating(self->conversation));
}

static void
sync_live_feed(GhConversationView *self)
{
  if (!self->timeline)
    return;
  g_autoptr(GListModel) feed = NULL;
  if (self->live_feed && self->conversation &&
      gh_conversation_get_backend(self->conversation) == GH_CONVERSATION_BACKEND_NIP17)
    feed = self->live_feed(self->live_feed_source, gh_conversation_get_room_id(self->conversation));
  timeline_set_live(self->timeline, feed);
}

void
gh_conversation_view_set_live_feed_source(GhConversationView *self, GObject *source,
                                          GhConversationLiveFeedFunc get_feed)
{
  g_set_object(&self->live_feed_source, source);
  self->live_feed = source ? get_feed : NULL;
  sync_live_feed(self);
}

void
gh_conversation_view_set_conversation(GhConversationView *self, GhConversation *conversation)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  g_return_if_fail(!conversation || GH_IS_CONVERSATION(conversation));
  if (self->conversation == conversation)
    return;
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
  if (open_probe_view == self)
    open_probe.entry_us = g_get_monotonic_time();
#endif

  unwatch_messages(self);
  if (self->conversation)
    g_signal_handlers_disconnect_by_data(self->conversation, self);
  if (self->timeline)
    g_signal_handlers_disconnect_by_data(self->timeline, self);
  gtk_list_view_set_model(self->message_list, NULL);
  g_clear_object(&self->timeline);
  if (self->conversation)
    gh_conversation_window_set_active(self->conversation, FALSE);
  g_clear_handle_id(&self->midnight_source, g_source_remove);
  g_clear_handle_id(&self->pin_idle, g_source_remove);
  g_clear_handle_id(&self->open_idle, g_source_remove);
  self->pin_pending = FALSE;
  /* No conversation in between (a request, an emptied list) keeps them. */
  const gchar *next_account = conversation ? gh_conversation_get_account(conversation) : NULL;
  if (!conversation || g_strcmp0(self->previews_account, next_account) == 0) {
    leave_conversation_previews(self);
  } else {
    cancel_previews(self);
    g_free(self->previews_account);
    self->previews_account = g_strdup(next_account);
  }
  close_dialog(ADW_DIALOG(self->link_dialog));
  close_dialog(ADW_DIALOG(self->preview_dialog));
  close_dialog(ADW_DIALOG(self->delete_dialog));
  g_clear_pointer(&self->pending_delete, g_free);
  if (self->loading_older) {
    self->loading_older = FALSE;
    gtk_widget_set_visible(self->loading_box, FALSE);
  }
  g_clear_handle_id(&self->older_project_idle, g_source_remove);
  g_clear_pointer(&self->older_raw_floor, g_free);
  self->older_failed = FALSE;
  self->older_retry_armed = FALSE;
  self->loading_newer = FALSE;
  self->newer_failed = FALSE;
  self->new_below = 0;
  self->seen_newer_arrivals = 0;
  self->open_scroll = OPEN_NONE;
  g_set_object(&self->conversation, conversation);
  sync_visibility(self);
  sync_history_partial(self);
  const gchar *account = conversation ? gh_conversation_get_account(conversation) : NULL;
  if (g_strcmp0(self->render_account, account) != 0) {
    render_cache_reset(self);
    g_free(self->render_account);
    self->render_account = g_strdup(account);
  }
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
  if (open_probe_view == self && open_probe.entry_us && open_probe.trace) {
    open_probe.cleanup_end_us = g_get_monotonic_time();
    open_probe.timeline_start_us = open_probe.cleanup_end_us;
  }
#endif

  if (conversation) {
    gh_conversation_window_set_active(conversation, TRUE);
    g_signal_connect_object(conversation, "notify::visibility-updating", G_CALLBACK(sync_visibility),
                            self, G_CONNECT_SWAPPED);
    g_signal_connect_object(conversation, "notify::history-partial", G_CALLBACK(sync_history_partial),
                            self, G_CONNECT_SWAPPED);
    self->timeline = timeline_new(G_LIST_MODEL(conversation), is_multi_party(conversation),
                                  self->reactions);
    sync_live_feed(self);
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
    if (open_probe_view == self && open_probe.entry_us && open_probe.trace) {
      open_probe.timeline_end_us = g_get_monotonic_time();
      open_probe.timeline_items = g_list_model_get_n_items(G_LIST_MODEL(self->timeline));
    }
#endif
    on_conversation_changed(self, 0, 0, g_list_model_get_n_items(G_LIST_MODEL(conversation)),
                            G_LIST_MODEL(conversation));
    g_signal_connect_object(conversation, "items-changed", G_CALLBACK(on_conversation_changed),
                            self, G_CONNECT_SWAPPED);
    g_signal_connect_object(conversation, "notify::has-newer", G_CALLBACK(update_jump),
                            self, G_CONNECT_SWAPPED);
    g_signal_connect_object(conversation, "notify::newer-arrivals",
                            G_CALLBACK(on_newer_arrivals), self, G_CONNECT_SWAPPED);
    g_signal_connect_object(conversation, "notify::is-request", G_CALLBACK(on_request_changed),
                            self, G_CONNECT_SWAPPED);
    g_signal_connect_object(self->timeline, "items-changed", G_CALLBACK(on_timeline_changed),
                            self, G_CONNECT_SWAPPED);
    guint n = g_list_model_get_n_items(G_LIST_MODEL(conversation));
    guint first = n;
    guint listed = gh_conversation_get_listed_unread(conversation, &first);
    /* Unread messages still in the unloaded older history come before every
     * listed one: open at the top, where scrolling lists them. */
    if (gh_conversation_get_unread_count(conversation) > listed)
      first = 0;
    gboolean unread = first < n;
    self->open_scroll = unread ? OPEN_FIRST_UNREAD : OPEN_LATEST;
    /* A timer-change row before it shifts it in the timeline. */
    guint visible = n_visible(self);
    /* A vote is unread in the source but has no timeline row. If it is the
     * last source item, its mapped position is one past the visible model. */
    self->open_target = unread && visible
      ? timeline_index_of(self->timeline, first) : visible;

    /* GTK initially keeps a 200-item range at position zero. Establish the
     * opening anchor without building those message rows, then populate only
     * the range around the requested position. The idle scroll below still
     * corrects the final adjustment after real row heights are measured. */
    g_autoptr(GtkListItemFactory) factory =
      g_object_ref(gtk_list_view_get_factory(self->message_list));
    gtk_list_view_set_factory(self->message_list, NULL);
    g_autoptr(GtkNoSelection) selection =
      gtk_no_selection_new(g_object_ref(G_LIST_MODEL(self->timeline)));
    gtk_list_view_set_model(self->message_list, GTK_SELECTION_MODEL(selection));
    if (visible && (!unread || self->open_target < visible))
      gtk_list_view_scroll_to(self->message_list,
                              unread ? self->open_target : visible - 1,
                              GTK_LIST_SCROLL_NONE, NULL);
    gtk_list_view_set_factory(self->message_list, factory);
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
    if (open_probe_view == self && open_probe.entry_us && open_probe.trace)
      open_probe.attach_end_us = g_get_monotonic_time();
#endif
    self->new_below = listed;
    self->sticky = !unread;
    schedule_midnight(self);
    queue_open_scroll(self);
  } else {
    self->sticky = TRUE;
  }
  update_jump(self);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_CONVERSATION]);
#ifdef GROUNDHOG_CONVERSATION_OPEN_PROBE
  if (open_probe_view == self && open_probe.entry_us)
    open_probe.return_us = g_get_monotonic_time();
#endif
}

GhConversation *
gh_conversation_view_get_conversation(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  return self->conversation;
}

GListModel *
gh_conversation_view_get_timeline(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  return self->timeline ? G_LIST_MODEL(self->timeline) : NULL;
}

GtkListView *
gh_conversation_view_get_message_list(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  return self->message_list;
}

/* ---- older history ------------------------------------------------------------------ */

void
gh_conversation_view_set_history_loader(GhConversationView *self,
                                        GhConversationViewLoadOlder load_older,
                                        gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (self->load_older_destroy)
    self->load_older_destroy(self->load_older_data);
  self->load_older = load_older;
  self->load_older_data = user_data;
  self->load_older_destroy = destroy;
}

static gboolean
continue_projected_history(gpointer data)
{
  GhConversationView *self = data;
  self->older_project_idle = 0;
  maybe_load_older(self);
  return G_SOURCE_REMOVE;
}

void
gh_conversation_view_finish_loading_older(GhConversationView *self)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (!self->loading_older)
    return;
  self->loading_older = FALSE;
  gtk_widget_set_visible(self->loading_box, FALSE);
  const gchar *floor = NULL;
  if (self->older_raw_floor && n_visible(self) == self->older_visible && self->conversation &&
      !self->older_project_idle && gh_conversation_get_has_older(self->conversation) &&
      gh_conversation_get_floor(self->conversation, NULL, &floor) &&
      g_strcmp0(floor, self->older_raw_floor))
    /* A raw page containing only thread replies may not move the adjustment. */
    self->older_project_idle = g_idle_add(continue_projected_history, self);
  g_clear_pointer(&self->older_raw_floor, g_free);
}

void
gh_conversation_view_fail_loading_older(GhConversationView *self)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (!self->loading_older)
    return;
  self->loading_older = FALSE;
  self->older_failed = TRUE;
  g_clear_pointer(&self->older_raw_floor, g_free);
  gtk_widget_set_visible(self->loading_box, FALSE);
  announce(self, _("Couldn't load earlier messages"), GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

gboolean
gh_conversation_view_get_older_failed(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  return self->older_failed;
}

gboolean
gh_conversation_view_get_loading_older(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  return self->loading_older;
}

void
gh_conversation_view_set_window_loader(GhConversationView *self,
                                       GhConversationViewWindowNavigate navigate,
                                       gpointer user_data)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  self->navigate_window = navigate;
  self->navigate_window_data = user_data;
  update_jump(self);
}

void
gh_conversation_view_finish_window_navigation(GhConversationView *self,
                                              GhConversationWindowNavigation navigation,
                                              gboolean success)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  self->loading_newer = FALSE;
  if (!success) {
    self->newer_failed = TRUE;
    announce(self, _("Couldn't load newer messages"),
             GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
  } else if (navigation == GH_CONVERSATION_WINDOW_LATEST) {
    self->newer_failed = FALSE;
    gh_conversation_view_scroll_to_latest(self);
  }
  update_jump(self);
}

gboolean
gh_conversation_view_get_loading_newer(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  return self->loading_newer;
}

/* ---- delivery details ---------------------------------------------------------------- */

void
gh_conversation_view_set_delivery_report_func(GhConversationView *self,
                                              GhConversationViewDeliveryReport func,
                                              gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (self->report_destroy)
    self->report_destroy(self->report_data);
  self->report_func = func;
  self->report_data = user_data;
  self->report_destroy = destroy;
}

GhDeliveryReport *
gh_conversation_view_dup_delivery_report(GhConversationView *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  return self->report_func ? self->report_func(message, self->report_data) : NULL;
}

/* ---- links ---------------------------------------------------------------------------- */

static void
gh_conversation_view_real_open_uri(GhConversationView *self, const gchar *uri)
{
  g_autoptr(GtkUriLauncher) launcher = gtk_uri_launcher_new(uri);
  GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));
  gtk_uri_launcher_launch(launcher, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL, NULL,
                          NULL);
}

static void
gh_conversation_view_real_copy_text(GhConversationView *self, const gchar *text)
{
  gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(self)), text);
}

static void
show_toast(GhConversationView *self, const gchar *title)
{
  GtkWidget *overlay = gtk_widget_get_ancestor(GTK_WIDGET(self), ADW_TYPE_TOAST_OVERLAY);
  if (overlay)
    adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(overlay), adw_toast_new(title));
}

static gboolean tor_mode(GhConversationView *self);

static gchar *
confirmation_body(GhLinkConfirmReasons reasons, gboolean tor, const gchar *open_uri)
{
  GString *body = g_string_new(NULL);
  if (tor)
    g_string_append(body, _("Your browser doesn't use Groundhog's Tor connection, so the "
                            "website may see your IP address. "));
  if (reasons & GH_LINK_CONFIRM_IDN)
    g_string_append(body, _("This address uses letters that can look like other letters, "
                            "so it may not be the website it seems to be. "));
  if (reasons & GH_LINK_CONFIRM_USER_INFO)
    g_string_append(body, _("The part before “@” is not the website. "));
  if (reasons & GH_LINK_CONFIRM_INSECURE)
    g_string_append(body, _("This link isn't secure: others on your network can see and "
                            "change what it loads. "));
  /* TRANSLATORS: followed by the full web address a link opens. */
  g_string_append_printf(body, _("It opens:\n\n%s"), open_uri);
  return g_string_free(body, FALSE);
}

static void
open_link(GhConversationView *self, const gchar *uri)
{
  if (uri && g_str_has_prefix(uri, "nostr:")) {
    gboolean handled = FALSE;
    g_signal_emit(self, signals[SIGNAL_OPEN_NOSTR_LINK], 0, uri, &handled);
    if (handled)
      return;
  }
  GhLinkConfirmReasons reasons = GH_LINK_CONFIRM_NONE;
  g_autofree gchar *open_uri = NULL;
  GhLinkAction action = gh_link_policy_classify(uri, &reasons, &open_uri);
  /* In Tor mode a web link is confirmed too: the browser it goes to is
   * outside Groundhog's Tor connection (W16 review #4). */
  gboolean tor = (action == GH_LINK_ACTION_OPEN || action == GH_LINK_ACTION_CONFIRM) &&
                 tor_mode(self);
  if (action == GH_LINK_ACTION_OPEN && tor)
    action = GH_LINK_ACTION_CONFIRM;
  switch (action) {
  case GH_LINK_ACTION_OPEN:
    g_signal_emit(self, signals[SIGNAL_OPEN_URI], 0, open_uri);
    break;
  case GH_LINK_ACTION_CONFIRM: {
    g_autofree gchar *body = confirmation_body(reasons, tor, open_uri);
    adw_alert_dialog_set_body(self->link_dialog, body);
    g_free(self->pending_link);
    self->pending_link = g_steal_pointer(&open_uri);
    adw_dialog_present(ADW_DIALOG(self->link_dialog), GTK_WIDGET(self));
    break;
  }
  case GH_LINK_ACTION_NOSTR:
    /* Never fetched or handed to another app: the address is copied. */
    g_signal_emit(self, signals[SIGNAL_COPY_TEXT], 0, uri);
    show_toast(self, _("Nostr address copied"));
    announce(self, _("Nostr address copied"), GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
    break;
  case GH_LINK_ACTION_REFUSE:
    break;
  }
}

static void
on_link_response(GhConversationView *self, const gchar *response)
{
  g_autofree gchar *uri = g_steal_pointer(&self->pending_link);
  if (uri && g_strcmp0(response, "link-open") == 0)
    g_signal_emit(self, signals[SIGNAL_OPEN_URI], 0, uri);
}

/* ---- link previews (charter §2.1, D13) ------------------------------------------------- */

static Preview *
preview_for(GhConversationView *self, const gchar *rumor_id)
{
  return g_hash_table_lookup(self->previews, rumor_id);
}

static void
set_preview_state(GhConversationView *self, const gchar *rumor_id, GhLinkPreviewState state)
{
  Preview *preview = preview_for(self, rumor_id);
  if (!preview || preview->state == state)
    return;
  preview->state = state;
  g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, rumor_id);
}

static void texture_budget_trim(GhConversationView *self, Preview *keep);

/* A texture the view loaded itself for @preview, counted against the
 * session budget (nostrc-bgjcp). Past the budget the least recently viewed
 * others give theirs up: their rows offer the button again, and since the
 * allow is kept, it loads without asking. */
static void
preview_keep_texture(GhConversationView *self, Preview *preview, GdkTexture *texture)
{
  TextureBudget *budget = &self->textures;
  texture_budget_forget(preview);
  g_set_object(&preview->texture, texture);
  if (!texture)
    return;
  preview->budget = budget;
  preview->link.data = preview;
  g_queue_push_tail_link(&budget->lru, &preview->link);
  guint holders = GPOINTER_TO_UINT(g_hash_table_lookup(budget->holders, texture));
  g_hash_table_insert(budget->holders, texture, GUINT_TO_POINTER(holders + 1));
  if (holders == 0)
    budget->bytes += texture_bytes(texture);
  texture_budget_trim(self, preview);
}

/* Gives up the least recently viewed textures, never @keep's, until the
 * kept ones fit the budget. */
static void
texture_budget_trim(GhConversationView *self, Preview *keep)
{
  TextureBudget *budget = &self->textures;
  gboolean evicted = FALSE;
  GList *link = budget->lru.head;
  while (budget->bytes > budget->limit && link) {
    GList *next = link->next;
    Preview *oldest = link->data;
    if (oldest != keep) {
      texture_budget_forget(oldest);
      g_clear_object(&oldest->texture);
      /* A page card keeps its words; an image is offered again. */
      if (oldest->kind != GH_WEB_PREVIEW && oldest->state == GH_LINK_PREVIEW_LOADED)
        oldest->state = GH_LINK_PREVIEW_NONE;
      evicted = TRUE;
    }
    link = next;
  }
  if (evicted)
    g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
}

void
gh_conversation_view_set_web_texture_budget(GhConversationView *self, gsize bytes)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  self->textures.limit = bytes ? bytes : WEB_TEXTURE_BUDGET_BYTES;
  texture_budget_trim(self, NULL);
}

gsize
gh_conversation_view_get_web_texture_bytes(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), 0);
  return self->textures.bytes;
}

/* @preview's texture was just shown: last in line to be given up. */
static void
preview_viewed(Preview *preview)
{
  if (!preview->budget)
    return;
  g_queue_unlink(&preview->budget->lru, &preview->link);
  g_queue_push_tail_link(&preview->budget->lru, &preview->link);
}

typedef struct {
  GWeakRef view;
  gchar *rumor_id;
  guint64 generation;
} FetchClosure;

static void
on_preview_fetched(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  FetchClosure *closure = data;
  g_autoptr(GhConversationView) self = g_weak_ref_get(&closure->view);
  g_weak_ref_clear(&closure->view);
  g_autofree gchar *rumor_id = closure->rumor_id;
  guint64 generation = closure->generation;
  g_free(closure);
  g_autofree gchar *title = NULL;
  g_autofree gchar *description = NULL;
  g_autoptr(GError) error = NULL;
  if (!self || self->web_generation != generation || !self->finish)
    return;
  gboolean ok = self->finish(result, &title, &description, &error, self->fetch_data);
  if (!ok && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  Preview *preview = preview_for(self, rumor_id);
  if (!preview)
    return;
  if (ok) {
    g_free(preview->title);
    g_free(preview->description);
    preview->title = g_steal_pointer(&title);
    preview->description = g_steal_pointer(&description);
  }
  set_preview_state(self, rumor_id, ok ? GH_LINK_PREVIEW_LOADED : GH_LINK_PREVIEW_FAILED);
}

static void
on_web_fetched(GObject *source, GAsyncResult *answer, gpointer data)
{
  FetchClosure *closure = data;
  g_autoptr(GhConversationView) self = g_weak_ref_get(&closure->view);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhWebResult) result = gh_web_content_load_finish(GH_WEB_CONTENT(source), answer, &error);
  if (self && self->web_generation == closure->generation) {
    Preview *preview = preview_for(self, closure->rumor_id);
    if (preview && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
      if (result) {
        g_free(preview->title);
        g_free(preview->description);
        preview->title = g_steal_pointer(&result->title);
        preview->description = g_steal_pointer(&result->description);
        g_free(preview->image_url);
        preview->image_url = g_steal_pointer(&result->image_url);
        g_free(preview->site_name);
        preview->site_name = g_steal_pointer(&result->site_name);
        preview_keep_texture(self, preview, result->texture);
      } else {
        /* Why, for the debug log (owner report: GitHub answered HTTP 503). */
        g_debug("web content %s for %s failed: %s", gh_web_content_setting(preview->kind),
                preview->uri, error ? error->message : "no result");
      }
      set_preview_state(self, closure->rumor_id, result ? GH_LINK_PREVIEW_LOADED : GH_LINK_PREVIEW_FAILED);
      g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
    }
  }
  g_weak_ref_clear(&closure->view);
  g_free(closure->rumor_id);
  g_free(closure);
}

static void
fetch_preview(GhConversationView *self, const gchar *rumor_id)
{
  Preview *preview = preview_for(self, rumor_id);
  if (!preview)
    return;
  if (!self->web && (!self->fetch || !self->finish)) {
    /* The fetcher went away while the user was asked: load nothing. */
    set_preview_state(self, rumor_id, GH_LINK_PREVIEW_UNAVAILABLE);
    return;
  }
  if (!self->cancellable)
    self->cancellable = g_cancellable_new();
  preview->approved = TRUE;
  set_preview_state(self, rumor_id, GH_LINK_PREVIEW_LOADING);
  FetchClosure *closure = g_new0(FetchClosure, 1);
  g_weak_ref_init(&closure->view, self);
  closure->rumor_id = g_strdup(rumor_id);
  closure->generation = self->web_generation;
  if (self->web) {
    gh_web_content_load_async(self->web, preview->uri, preview->kind, self->cancellable,
                              on_web_fetched, closure);
    return;
  }
  self->fetch(preview->uri, self->cancellable, on_preview_fetched, closure, self->fetch_data);
}

static gboolean
settings_has_key(GSettings *settings, const gchar *key)
{
  g_autoptr(GSettingsSchema) schema = NULL;
  g_object_get(settings, "settings-schema", &schema, NULL);
  return schema && g_settings_schema_has_key(schema, key);
}

static gboolean
previews_allowed(GhConversationView *self, Preview *preview)
{
  const gchar *key = gh_web_content_setting(preview->kind);
  if (!self->settings || !settings_has_key(self->settings, key) ||
      !g_settings_get_boolean(self->settings, key)) return FALSE;
  g_autofree gchar *sender_key = g_strdup_printf("%u:%s", preview->kind, preview->sender);
  return g_hash_table_contains(self->allowed_senders, sender_key);
}

static gboolean
tor_mode(GhConversationView *self)
{
  g_autoptr(GhNetSession) session = gh_net_session_dup_default();
  if (session)
    return gh_net_session_get_mode(session) == GH_NET_MODE_TOR;

  g_autofree gchar *mode = self->settings && settings_has_key(self->settings, NETWORK_MODE_KEY)
                             ? g_settings_get_string(self->settings, NETWORK_MODE_KEY)
                             : NULL;
  return g_strcmp0(mode, "tor") == 0;
}

static gchar *
consent_body(GhConversationView *self, const gchar *host)
{
  if (tor_mode(self))
    return g_strdup_printf(_("This connects to %s through Tor to load this web content."),
                           host);
  return g_strdup_printf(_("This connects to %s from your IP address to load this web "
                           "content, so that website learns your IP address."), host);
}

static void
show_preview(GhConversationView *self, const gchar *rumor_id)
{
  GhWebKind kind = GH_WEB_PREVIEW;
  const gchar *message_id = rumor_id;
  if (g_str_has_prefix(rumor_id, "image:")) { kind = GH_WEB_IMAGE; message_id += 6; }
  if (g_str_has_prefix(rumor_id, "picture:")) { kind = GH_WEB_PICTURE; message_id += 8; }
  if (g_str_has_prefix(rumor_id, "og-image:")) { kind = GH_WEB_OG_IMAGE; message_id += 9; }
  GhMessage *message = self->conversation
                         ? gh_conversation_lookup_message(self->conversation, message_id)
                         : NULL;
  if (self->pending_preview || !message || gh_message_get_withdrawn(message) ||
      gh_conversation_get_is_request(self->conversation)) return;
  /* No fetcher, no preview: never ask consent for a fetch that can't happen
   * (W13b review, non-blocking #1). */
  if (!message || !gh_conversation_view_get_previews_available(self))
    return;
  if (kind != GH_WEB_PREVIEW && !self->web) return;
  Preview *metadata = kind == GH_WEB_OG_IMAGE ? preview_for(self, message_id) : NULL;
  g_autofree gchar *uri = kind == GH_WEB_PICTURE
    ? gh_conversation_view_dup_picture_uri(self, message)
    : kind == GH_WEB_OG_IMAGE
      ? g_strdup(metadata && metadata->state == GH_LINK_PREVIEW_LOADED
                   ? metadata->image_url : NULL)
      /* nostrc-p15n5.4: an image link loads as an image, any other link
       * as a page preview; never the other way (a page fetched as an image
       * failed with "The image couldn't be loaded"). */
      : kind == GH_WEB_IMAGE ? gh_link_policy_dup_image_uri(gh_message_get_content(message))
      : gh_link_policy_dup_preview_uri(gh_message_get_content(message));
  if (!uri)
    return;
  Preview *preview = preview_for(self, rumor_id);
  if (!preview) {
    preview = g_new0(Preview, 1);
    preview->uri = g_steal_pointer(&uri);
    preview->sender = g_strdup(gh_message_get_sender(message));
    preview->room = g_strdup(gh_conversation_get_room_id(self->conversation));
    preview->kind = kind;
    g_hash_table_insert(self->previews, g_strdup(rumor_id), preview);
  }
  if (preview->state != GH_LINK_PREVIEW_NONE && preview->state != GH_LINK_PREVIEW_FAILED)
    return;
  if (uri && g_strcmp0(uri, preview->uri) != 0) {
    /* Another uri now (a changed profile picture): a new question. */
    g_free(preview->uri);
    preview->uri = g_steal_pointer(&uri);
    preview->approved = FALSE;
  }
  if (preview->approved || previews_allowed(self, preview)) {
    fetch_preview(self, rumor_id);
    return;
  }
  /* Consent first (charter §2.1, P9): who is contacted, and how. */
  g_autofree gchar *host = gh_link_policy_dup_host(preview->uri);
  g_autofree gchar *body = consent_body(self, host);
  adw_alert_dialog_set_heading(self->preview_dialog, kind == GH_WEB_PREVIEW
    ? _("Show Link Preview?") : kind == GH_WEB_PICTURE
      ? _("Load Profile Picture?") : _("Load Image?"));
  adw_alert_dialog_set_response_label(self->preview_dialog, "preview-show", _("_Allow"));
  adw_alert_dialog_set_body(self->preview_dialog, body);
  gtk_check_button_set_active(self->preview_dont_ask, FALSE);
  gtk_widget_set_visible(GTK_WIDGET(self->preview_dont_ask),
                         self->settings && settings_has_key(self->settings, LINK_PREVIEWS_KEY));
  g_free(self->pending_preview);
  self->pending_preview = g_strdup(rumor_id);
  set_preview_state(self, rumor_id, GH_LINK_PREVIEW_ASKING);
  adw_dialog_present(ADW_DIALOG(self->preview_dialog), GTK_WIDGET(self));
}

static void
on_preview_response(GhConversationView *self, const gchar *response)
{
  g_autofree gchar *rumor_id = g_steal_pointer(&self->pending_preview);
  if (!rumor_id)
    return;
  if (g_strcmp0(response, "preview-show") != 0) {
    set_preview_state(self, rumor_id, GH_LINK_PREVIEW_NONE);
    return;
  }
  Preview *preview = preview_for(self, rumor_id);
  if (!preview) return;
  const gchar *key = gh_web_content_setting(preview->kind);
  if (gtk_check_button_get_active(self->preview_dont_ask) && self->settings &&
      settings_has_key(self->settings, key)) {
    g_settings_set_boolean(self->settings, key, TRUE);
    g_hash_table_add(self->allowed_senders,
                     g_strdup_printf("%u:%s", preview->kind, preview->sender));
  }
  /* A profile picture: the allow is for that person, everywhere, and kept
   * (owner decision, W32); the shared cache fetches once per URL. */
  if (preview->kind == GH_WEB_PICTURE && self->pictures) {
    gh_picture_cache_allow(self->pictures, preview->sender);
    if (picture_via_cache(self, rumor_id, preview))
      return;
  }
  fetch_preview(self, rumor_id);
}

GhLinkPreviewState
gh_conversation_view_get_link_preview(GhConversationView *self, GhMessage *message,
                                      const gchar **title, const gchar **description)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), GH_LINK_PREVIEW_NONE);
  g_return_val_if_fail(GH_IS_MESSAGE(message), GH_LINK_PREVIEW_NONE);
  Preview *preview = preview_for(self, gh_message_get_rumor_id(message));
  if (title)
    *title = preview ? preview->title : NULL;
  if (description)
    *description = preview ? preview->description : NULL;
  return preview ? preview->state : GH_LINK_PREVIEW_NONE;
}

const gchar *
gh_conversation_view_get_og_image_uri(GhConversationView *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  Preview *preview = preview_for(self, gh_message_get_rumor_id(message));
  return preview && preview->state == GH_LINK_PREVIEW_LOADED ? preview->image_url : NULL;
}

const gchar *
gh_conversation_view_get_link_preview_site(GhConversationView *self, GhMessage *message)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  g_return_val_if_fail(GH_IS_MESSAGE(message), NULL);
  Preview *preview = preview_for(self, gh_message_get_rumor_id(message));
  return preview && preview->state == GH_LINK_PREVIEW_LOADED ? preview->site_name : NULL;
}

void
gh_conversation_view_set_link_preview_fetcher(GhConversationView *self, GhLinkPreviewFetch fetch,
                                              GhLinkPreviewFinish finish, gpointer user_data,
                                              GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  g_return_if_fail((fetch == NULL) == (finish == NULL));
  gboolean was_available = self->fetch != NULL;
  if (self->fetch_destroy)
    self->fetch_destroy(self->fetch_data);
  self->fetch = fetch;
  self->finish = finish;
  self->fetch_data = user_data;
  self->fetch_destroy = destroy;
  /* Every row offers previews, or stops offering them (a NULL rumor id). */
  if (was_available != (fetch != NULL) && gtk_widget_get_root(GTK_WIDGET(self)))
    g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
}

gboolean
gh_conversation_view_get_previews_available(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  return self->conversation && !gh_conversation_get_is_request(self->conversation) &&
         (self->web || (self->fetch != NULL && self->finish != NULL));
}

void
gh_conversation_view_enable_web_content(GhConversationView *self,
                                         const GhHttpTransport *transport, gpointer data)
{
  cancel_previews(self);
  g_clear_object(&self->web);
  self->web = gh_web_content_new(self->settings, transport, data);
  g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
}

gboolean gh_conversation_view_has_web_content(GhConversationView *self)
{
  return self->web && self->conversation && !gh_conversation_get_is_request(self->conversation);
}

static void
on_picture_source_changed(GhConversationView *self, const gchar *pubkey, GObject *source)
{
  (void)pubkey;
  (void)source;
  /* A cached kind-0 picture URL may arrive after the rows were built. */
  g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
}

void
gh_conversation_view_set_picture_source(GhConversationView *self, GhPictureUriFunc func, GObject *source)
{
  if (self->picture_source)
    g_signal_handlers_disconnect_by_data(self->picture_source, self);
  self->picture_uri = func;
  g_set_object(&self->picture_source, source);
  if (source && g_signal_lookup("profile-changed", G_OBJECT_TYPE(source)))
    g_signal_connect_object(source, "profile-changed", G_CALLBACK(on_picture_source_changed),
                            self, G_CONNECT_SWAPPED);
  g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
}

gchar *
gh_conversation_view_dup_picture_uri(GhConversationView *self, GhMessage *message)
{
  if (!self->web || !self->picture_uri || !self->conversation ||
      gh_conversation_get_is_request(self->conversation)) return NULL;
  gchar *uri = self->picture_uri(gh_message_get_sender(message), self->picture_source);
  if (uri && !gh_link_policy_can_preview(uri)) g_clear_pointer(&uri, g_free);
  return uri;
}

gchar *
gh_conversation_view_dup_picture_uri_for(GhConversationView *self, const gchar *pubkey)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  if (!self->picture_uri || !pubkey) return NULL;
  gchar *uri = self->picture_uri(pubkey, self->picture_source);
  if (uri && !gh_link_policy_can_preview(uri)) g_clear_pointer(&uri, g_free);
  return uri;
}

/* A picture arrived in (or left) the shared cache: every picture preview of
 * that sender takes it, and the rows redraw. */
static void
on_cache_picture_changed(GhPictureCache *cache, const gchar *pubkey, GhConversationView *self)
{
  GHashTableIter iter;
  gpointer key, value;
  gboolean changed = FALSE;
  g_hash_table_iter_init(&iter, self->previews);
  while (g_hash_table_iter_next(&iter, &key, &value)) {
    Preview *preview = value;
    if (preview->kind != GH_WEB_PICTURE || g_strcmp0(preview->sender, pubkey) != 0) continue;
    GdkTexture *texture = gh_picture_cache_get(cache, pubkey, preview->uri);
    if (texture) {
      texture_budget_forget(preview); /* the cache's, bounded there */
      g_set_object(&preview->texture, texture);
      preview->state = GH_LINK_PREVIEW_LOADED;
    } else if (gh_picture_cache_has_failed(cache, preview->uri)) {
      preview->state = GH_LINK_PREVIEW_FAILED;
    } else if (!gh_picture_cache_is_allowed(cache, pubkey)) {
      preview_keep_texture(self, preview, NULL);
      preview->state = GH_LINK_PREVIEW_NONE;
    }
    changed = TRUE;
  }
  if (changed)
    g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
}

/* The cache's policy changed (the master switch, the follow list, the own
 * identities, the hide policy): every row asks for its sender again. */
static void
on_cache_policy_changed(GhPictureCache *cache, GhConversationView *self)
{
  (void)cache;
  g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
}

void
gh_conversation_view_set_picture_cache(GhConversationView *self, GObject *cache)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (self->pictures)
    g_signal_handlers_disconnect_by_data(self->pictures, self);
  GhPictureCache *pictures = cache ? GH_PICTURE_CACHE(cache) : NULL;
  g_set_object(&self->pictures, pictures);
  if (self->pictures) {
    g_signal_connect_object(self->pictures, "picture-changed",
                            G_CALLBACK(on_cache_picture_changed), self, 0);
    g_signal_connect_object(self->pictures, "policy-changed",
                            G_CALLBACK(on_cache_policy_changed), self, 0);
  }
}

/* A picture through the shared cache: the texture now, or a fetch with
 * "picture-changed" to follow. TRUE when the cache handles this preview. */
static gboolean
picture_via_cache(GhConversationView *self, const gchar *id, Preview *preview)
{
  if (!self->pictures || preview->kind != GH_WEB_PICTURE ||
      !gh_picture_cache_is_allowed(self->pictures, preview->sender))
    return FALSE;
  GdkTexture *texture = gh_picture_cache_get(self->pictures, preview->sender, preview->uri);
  if (texture) {
    texture_budget_forget(preview); /* the cache's, bounded there */
    g_set_object(&preview->texture, texture);
    set_preview_state(self, id, GH_LINK_PREVIEW_LOADED);
  } else if (gh_picture_cache_has_failed(self->pictures, preview->uri)) {
    set_preview_state(self, id, GH_LINK_PREVIEW_FAILED);
  } else {
    set_preview_state(self, id, GH_LINK_PREVIEW_LOADING);
  }
  g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
  return TRUE;
}

GdkTexture *
gh_conversation_view_get_web_texture(GhConversationView *self, GhMessage *message,
                                      GhWebKind kind, GhLinkPreviewState *state)
{
  const gchar *prefix = kind == GH_WEB_IMAGE ? "image:"
                        : kind == GH_WEB_OG_IMAGE ? "og-image:" : "picture:";
  g_autofree gchar *id = g_strconcat(prefix, gh_message_get_rumor_id(message), NULL);
  Preview *preview = preview_for(self, id);
  *state = preview ? preview->state : GH_LINK_PREVIEW_NONE;
  if (preview && preview->texture)
    preview_viewed(preview);
  return preview ? preview->texture : NULL;
}

/* A texture already loaded for uri (and kind) in this conversation: the
 * same profile picture appears under every message of its sender. Another
 * conversation's loads (kept for when it is shown again) never count. */
static GdkTexture *
loaded_texture_for(GhConversationView *self, GhWebKind kind, const gchar *uri)
{
  GHashTableIter iter;
  gpointer value;
  const gchar *room = gh_conversation_get_room_id(self->conversation);
  g_hash_table_iter_init(&iter, self->previews);
  while (g_hash_table_iter_next(&iter, NULL, &value)) {
    Preview *other = value;
    if (other->kind == kind && other->state == GH_LINK_PREVIEW_LOADED && other->texture &&
        g_strcmp0(other->uri, uri) == 0 && g_strcmp0(other->room, room) == 0)
      return other->texture;
  }
  return NULL;
}

/* Shows the message's picture or linked image without asking when the same
 * URL was already loaded in this conversation (the bytes are here; no one
 * is contacted again), and fetches it without asking when its sender was
 * allowed for that kind here with "don't ask again" (owner report: an
 * allow applied to one message only). The preference alone never grants
 * consent (charter P9, tested); it only keeps an allow from asking again.
 * Otherwise nothing happens: the row keeps its button, which asks. */
void
gh_conversation_view_auto_load(GhConversationView *self, GhMessage *message, GhWebKind kind)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (!message || !self->web || !self->conversation ||
      kind == GH_WEB_PREVIEW || kind == GH_WEB_OG_IMAGE ||
      gh_message_get_withdrawn(message) || gh_conversation_get_is_request(self->conversation))
    return;
  g_autofree gchar *id = g_strconcat(kind == GH_WEB_IMAGE ? "image:" : "picture:",
                                    gh_message_get_rumor_id(message), NULL);
  Preview *preview = preview_for(self, id);
  if (preview && preview->state != GH_LINK_PREVIEW_NONE)
    return;
  g_autofree gchar *uri = kind == GH_WEB_PICTURE
    ? gh_conversation_view_dup_picture_uri(self, message)
    : gh_link_policy_dup_image_uri(gh_message_get_content(message));
  if (!uri)
    return;
  g_autofree gchar *sender_key = g_strdup_printf("%u:%s", kind, gh_message_get_sender(message));
  gboolean loaded_already = loaded_texture_for(self, kind, uri) != NULL;
  /* Your own picture needs no asking (W33, owner), nor does a followed
   * sender's (D2): the cache's policy says so (gh_picture_cache_set_own,
   * set_policy); nothing here writes consent for them. */
  gboolean by_cache = kind == GH_WEB_PICTURE && self->pictures &&
                      gh_picture_cache_is_allowed(self->pictures, gh_message_get_sender(message));
  if (!loaded_already && !by_cache && !g_hash_table_contains(self->allowed_senders, sender_key))
    return;
  if (!preview) {
    preview = g_new0(Preview, 1);
    preview->uri = g_steal_pointer(&uri);
    preview->sender = g_strdup(gh_message_get_sender(message));
    preview->room = g_strdup(gh_conversation_get_room_id(self->conversation));
    preview->kind = kind;
    g_hash_table_insert(self->previews, g_strdup(id), preview);
  }
  if (by_cache && picture_via_cache(self, id, preview))
    return;
  GdkTexture *loaded = loaded_texture_for(self, kind, preview->uri);
  if (loaded) {
    preview_keep_texture(self, preview, loaded);
    set_preview_state(self, id, GH_LINK_PREVIEW_LOADED);
    g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
    return;
  }
  fetch_preview(self, id);
}

static void
web_setting_changed(GSettings *settings, const gchar *key, GhConversationView *self)
{
  (void)settings;
  for (guint i = 0; i < GH_WEB_N_KINDS; i++) {
    if (!g_str_equal(key, gh_web_content_setting(i))) continue;
    if (!g_settings_get_boolean(self->settings, key)) {
      cancel_previews(self);
      close_dialog(ADW_DIALOG(self->preview_dialog));
      if (i == GH_WEB_PICTURE && self->pictures)
        gh_picture_cache_revoke_all(self->pictures);
      g_signal_emit(self, signals[SIGNAL_PREVIEW_CHANGED], 0, NULL);
    }
    return;
  }
}

/* ---- conversation states ---------------------------------------------------------------- */

/* One banner (charter §7.1): a room where nobody has an inbox, else the one
 * person who has none. */
static void
sync_no_inbox(GhConversationView *self)
{
  if (self->no_inbox_room) {
    adw_banner_set_title(self->banner,
                         _("No one in this conversation has set up private messaging yet"));
  } else if (self->no_inbox_name) {
    g_autofree gchar *title = g_strdup_printf(_("%s hasn't set up private messaging yet"),
                                              self->no_inbox_name);
    adw_banner_set_title(self->banner, title);
  }
  adw_banner_set_revealed(self->banner, self->no_inbox_room || self->no_inbox_name);
}

void
gh_conversation_view_set_recipient_without_inbox(GhConversationView *self, const gchar *name)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (g_strcmp0(name, self->no_inbox_name) == 0)
    return;
  gchar *copy = g_strdup(name);
  g_free(self->no_inbox_name);
  self->no_inbox_name = copy;
  sync_no_inbox(self);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_RECIPIENT_WITHOUT_INBOX]);
}

const gchar *
gh_conversation_view_get_recipient_without_inbox(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  return self->no_inbox_name;
}

void
gh_conversation_view_set_room_without_inbox(GhConversationView *self, gboolean nobody)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  self->no_inbox_room = !!nobody;
  sync_no_inbox(self);
}

void
gh_conversation_view_set_locked_messages(GhConversationView *self, guint count,
                                         gboolean grotto)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (count > 0) {
    g_autofree gchar *text = g_strdup_printf(
      grotto ? g_dngettext(NULL, "Waiting for Grotto to unlock %u message",
                           "Waiting for Grotto to unlock %u messages", count)
             : g_dngettext(NULL, "Your signer hasn’t unlocked %u message",
                           "Your signer hasn’t unlocked %u messages", count), count);
    gtk_label_set_text(self->locked_label, text);
  }
  gtk_widget_set_visible(self->locked_row, count > 0);
}

static void
sync_undecryptable(GhConversationView *self)
{
  /* No number and no cause (nostrc-oya4, W22 review N4): what can't be
   * read may be messages, group changes or junk anyone posted -- unless
   * the cause is known for good (a refused change, nostrc-prrl). */
  gtk_label_set_text(self->undecryptable_label,
                     self->unreadable_reason
                       ? self->unreadable_reason
                       : _("Some messages in this group can't be read yet."));
  gtk_widget_set_visible(self->undecryptable_row,
                         self->decrypt_pending || self->unreadable_reason);
}

void
gh_conversation_view_set_decrypt_pending(GhConversationView *self, gboolean pending)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  self->decrypt_pending = !!pending;
  sync_undecryptable(self);
}

void
gh_conversation_view_set_unreadable_reason(GhConversationView *self, const gchar *reason)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  g_free(self->unreadable_reason);
  self->unreadable_reason = reason && *reason ? g_strdup(reason) : NULL;
  sync_undecryptable(self);
}

const gchar *
gh_conversation_view_get_unreadable_reason(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  return self->unreadable_reason;
}

gboolean
gh_conversation_view_get_decrypt_pending(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  return self->decrypt_pending;
}

guint
gh_conversation_view_get_announcements(GhConversationView *self,
                                       GtkAccessibleAnnouncementPriority priority)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), 0);
  return (guint)priority < G_N_ELEMENTS(self->announcements) ? self->announcements[priority] : 0;
}

const gchar *
gh_conversation_view_get_last_announcement(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), NULL);
  return self->last_announcement;
}

/* ---- actions ----------------------------------------------------------------------------- */

static void
action_open_link(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  open_link(GH_CONVERSATION_VIEW(widget), g_variant_get_string(parameter, NULL));
}

static void
action_show_preview(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  show_preview(GH_CONVERSATION_VIEW(widget), g_variant_get_string(parameter, NULL));
}

static gchar *
visible_text_from_markup(const gchar *markup)
{
  /* GtkLabel understands the link markup that plain Pango rejects. This is
   * only called on an explicit Copy action, never on a list bind. */
  GtkWidget *label = gtk_label_new(NULL);
  g_object_ref_sink(label);
  gtk_label_set_markup(GTK_LABEL(label), markup);
  gchar *text = g_strdup(gtk_label_get_text(GTK_LABEL(label)));
  g_object_unref(label);
  return text;
}

/* The text of a body with a table as shown: its paragraphs, and each table
 * as tab-separated rows, which paste as a table into a spreadsheet or a
 * document and read as one in plain text (a monospace grid only lines up
 * in a monospace font). */
static gchar *
visible_text_from_blocks(GPtrArray *blocks)
{
  GString *text = g_string_new(NULL);
  for (guint i = 0; i < blocks->len; i++) {
    const GnMarkdownPangoBlock *block = g_ptr_array_index(blocks, i);
    if (text->len)
      g_string_append(text, "\n\n");
    if (block->source) {
      /* A table that was written in a code fence copies as written. */
      g_string_append(text, block->source);
      continue;
    }
    if (block->kind != GN_MARKDOWN_PANGO_BLOCK_TABLE) {
      g_autofree gchar *paragraph = visible_text_from_markup(block->markup);
      g_string_append(text, paragraph);
      continue;
    }
    for (guint r = 0; r < block->rows; r++) {
      for (guint c = 0; c < block->columns; c++) {
        g_autofree gchar *cell = visible_text_from_markup(block->cells[r * block->columns + c]);
        g_strdelimit(cell, "\t\n", ' ');
        g_string_append(text, cell);
        g_string_append_c(text, c + 1 < block->columns ? '\t' : '\n');
      }
    }
    g_string_truncate(text, text->len - 1);
  }
  return g_string_free(text, FALSE);
}

static void
action_copy_message(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  if (!self->conversation) return;
  const gchar *id = g_variant_get_string(parameter, NULL);
  GhMessage *message = gh_conversation_lookup_message(self->conversation, id);
  if (!message ||
      g_strcmp0(gh_message_get_account(message),
                gh_conversation_get_account(self->conversation)) != 0 ||
      gh_message_get_withdrawn(message) ||
      gh_message_get_kind(message) == GH_MESSAGE_MLS_POLL_VOTE_KIND ||
      (gh_message_get_expires_at(message) > 0 &&
       gh_message_get_expires_at(message) <= g_get_real_time() / G_USEC_PER_SEC))
    return;
  g_autofree gchar *text = NULL;
  if (gh_message_get_kind(message) == GH_NIP17_FILE_KIND) {
    g_autoptr(GhNip17File) file = gh_message_dup_file(message);
    if (!file) return;
    text = g_strdup(file->url);
  } else if (gh_message_is_buzz_rich(message) || gh_message_get_kind(message) == GH_MESSAGE_MLS_POLL_KIND) {
    text = gh_message_dup_display_text(message);
  } else {
    /* A repost or quote copies its text and the shared note's address,
     * never its JSON (nostrc-tv98u); anything else the text it shows. */
    RenderEntry *entry = render_cache_ensure(self, message, FALSE);
    if (!entry) {
      text = gn_nostr_shared_note_dup_copy_text(gh_message_get_content(message));
    } else if (entry->copy_text) {
      text = g_strdup(entry->copy_text);
    } else {
      text = entry->blocks && entry->blocks->len ? visible_text_from_blocks(entry->blocks)
                                                 : visible_text_from_markup(entry->markup);
    }
    if (!text)
      text = gh_message_dup_display_text(message);
  }
  if (!text) return;
  g_signal_emit(self, signals[SIGNAL_COPY_TEXT], 0, text);
  show_toast(self, _("Copied"));
  announce(self, _("Copied"), GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

/* "Copy" in a bubble's menu: the text selected there. */
static void
action_copy_text(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  const gchar *text = g_variant_get_string(parameter, NULL);
  if (!self->conversation || !text || !*text)
    return;
  g_signal_emit(self, signals[SIGNAL_COPY_TEXT], 0, text);
  show_toast(self, _("Copied"));
  announce(self, _("Copied"), GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

/* ---- Delete for Me / Delete for Everyone (groundhog/bubble-menu) ------------------------ */

gboolean
gh_conversation_view_can_remove_group_message(GhConversationView *self, GhMessage *message)
{
  gboolean allowed = FALSE;
  if (!self->read_only && self->conversation && message)
    g_signal_emit(self, signals[SIGNAL_CAN_REMOVE_GROUP_MESSAGE], 0, message, &allowed);
  return allowed;
}

static void
action_remove_group_message(GtkWidget *widget, const gchar *name, GVariant *parameter)
{
  (void)name;
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  GhMessage *message = self->conversation ? gh_conversation_lookup_message(
    self->conversation, g_variant_get_string(parameter, NULL)) : NULL;
  if (gh_conversation_view_can_remove_group_message(self, message))
    g_signal_emit(self, signals[SIGNAL_REMOVE_GROUP_MESSAGE], 0, message);
}

gboolean
gh_conversation_view_can_delete_message(GhConversationView *self, GhMessage *message,
                                        gboolean for_everyone)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  /* Any conversation (groundhog/deletion: NIP-17, encrypted and NIP-29
   * groups alike). */
  if (self->read_only || !self->delete_func || !self->conversation || !message ||
      g_strcmp0(gh_message_get_account(message),
                gh_conversation_get_account(self->conversation)) != 0 ||
      !gh_conversation_lookup_message(self->conversation, gh_message_get_rumor_id(message)))
    return FALSE;
  if (!for_everyone)
    return TRUE;
  /* A request to delete only makes sense for an own message that reached
   * someone: one still sending (or never sent) is simply deleted here,
   * which also stops it. */
  if (!gh_message_is_self(message) || gh_message_get_withdrawn(message))
    return FALSE;
  /* Not where nothing can be sent any more (a group left: nostrc-knbkr). */
  if (!gh_conversation_view_can_ask(self))
    return FALSE;
  switch (gh_message_get_status(message)) {
  case GH_MESSAGE_STATUS_NONE:
  case GH_MESSAGE_STATUS_SENT:
  case GH_MESSAGE_STATUS_PARTIALLY_SENT:
    return TRUE;
  default:
    return FALSE;
  }
}

/* What each delete does where (charter §3.8). A NIP-29 group's relay keeps
 * its own copy, which only a request for everyone asks it to delete. */
static const gchar *
delete_body(GhConversation *conversation, gboolean everyone)
{
  switch (gh_conversation_get_backend(conversation)) {
  case GH_CONVERSATION_BACKEND_MLS:
    return everyone
      ? _("The message is deleted from this device, and everyone in the group is asked to "
          "delete it too. Their apps may ignore the request, and they may already have read "
          "or saved it.")
      : _("The message is deleted from this device only. Everyone else in the group keeps "
          "their copy.");
  case GH_CONVERSATION_BACKEND_NIP29:
    return everyone
      ? _("The message is deleted from this device, and the group’s relay and everyone in "
          "the group are asked to delete it too. The relay or their apps may ignore the "
          "request, and they may already have read or saved it.")
      : _("The message is deleted from this device only. The group’s relay and everyone "
          "else in the group keep their copies.");
  default:
    return everyone
      ? _("The message is deleted from this device, and everyone in the conversation is "
          "asked to delete it too. Their apps may ignore the request, and they may "
          "already have read or saved it.")
      : _("The message is deleted from this device only. Everyone else in the "
          "conversation keeps their copy.");
  }
}

static void
action_delete_message(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  const gchar *rumor_id = NULL;
  gboolean everyone = FALSE;
  g_variant_get(parameter, "(&sb)", &rumor_id, &everyone);
  GhMessage *message = self->conversation
    ? gh_conversation_lookup_message(self->conversation, rumor_id) : NULL;
  if (!gh_conversation_view_can_delete_message(self, message, everyone))
    return;
  g_free(self->pending_delete);
  self->pending_delete = g_strdup(rumor_id);
  self->pending_delete_everyone = everyone;
  adw_alert_dialog_set_heading(self->delete_dialog,
    everyone ? _("Delete for Everyone?") : _("Delete for Me?"));
  adw_alert_dialog_set_body(self->delete_dialog, delete_body(self->conversation, everyone));
  adw_alert_dialog_set_response_label(self->delete_dialog, "delete-confirm",
    everyone ? _("_Delete for Everyone") : _("_Delete for Me"));
  adw_dialog_present(ADW_DIALOG(self->delete_dialog), GTK_WIDGET(self));
}

static void
on_delete_response(GhConversationView *self, const gchar *response)
{
  g_autofree gchar *rumor_id = g_steal_pointer(&self->pending_delete);
  if (!rumor_id || g_strcmp0(response, "delete-confirm") != 0)
    return;
  gboolean everyone = self->pending_delete_everyone;
  GhMessage *message = self->conversation
    ? gh_conversation_lookup_message(self->conversation, rumor_id) : NULL;
  /* Gone meanwhile (expired, deleted elsewhere): nothing left to do. */
  if (!gh_conversation_view_can_delete_message(self, message, everyone))
    return;
  g_autoptr(GError) error = NULL;
  gboolean deferred = everyone && gh_message_is_buzz(message);
  if (!self->delete_func(self->conversation, message, everyone, self->delete_data, &error)) {
    g_message("Groundhog could not delete a message: %s",
              error ? error->message : "unknown error");
    show_toast(self, _("Couldn’t delete the message"));
    announce(self, _("Couldn’t delete the message"), GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
    return;
  }
  const gchar *done = deferred ? _("Deletion requested") :
    everyone ? _("Deleted. Others were asked to delete it.") : _("Deleted");
  show_toast(self, done);
  announce(self, done, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

void
gh_conversation_view_set_delete_func(GhConversationView *self,
                                     GhConversationViewDeleteFunc func,
                                     gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (self->delete_destroy)
    self->delete_destroy(self->delete_data);
  self->delete_func = func;
  self->delete_data = user_data;
  self->delete_destroy = destroy;
}

gboolean
gh_conversation_view_can_ask(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  return self->conversation && !self->read_only &&
    (!self->can_ask_func || self->can_ask_func(self->conversation, self->can_ask_data));
}

void
gh_conversation_view_actions_changed(GhConversationView *self)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  g_signal_emit(self, signals[SIGNAL_ACTIONS_CHANGED], 0);
}

void
gh_conversation_view_set_read_only(GhConversationView *self, gboolean read_only)
{
  if (self->read_only == read_only)
    return;
  self->read_only = read_only;
  gh_conversation_view_actions_changed(self);
}

void
gh_conversation_view_set_can_ask_func(GhConversationView *self,
                                      GhConversationViewCanAskFunc func,
                                      gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (self->can_ask_destroy)
    self->can_ask_destroy(self->can_ask_data);
  self->can_ask_func = func;
  self->can_ask_data = user_data;
  self->can_ask_destroy = destroy;
  gh_conversation_view_actions_changed(self);
}

/* Menu and Shift+F10 on a message (its list item, its text or a button in
 * it) open its bubble's menu, before a label's own default menu can. */
static gboolean
on_list_key_pressed(GtkEventControllerKey *controller, guint keyval, guint keycode,
                    GdkModifierType state, GhConversationView *self)
{
  (void)controller; (void)keycode;
  if (keyval != GDK_KEY_Menu && !(keyval == GDK_KEY_F10 && (state & GDK_SHIFT_MASK)))
    return FALSE;
  GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));
  GtkWidget *focus = root ? gtk_root_get_focus(root) : NULL;
  if (!focus)
    return FALSE;
  GtkWidget *row = gtk_widget_get_ancestor(focus, GH_TYPE_MESSAGE_ROW);
  if (!row) {
    /* The focused list item: its child is the row's GhTimelineRow. */
    GtkWidget *child = gtk_widget_get_first_child(focus);
    GhMessageRow *message_row = GH_IS_TIMELINE_ROW(child)
      ? gh_timeline_row_get_message_row(GH_TIMELINE_ROW(child)) : NULL;
    row = message_row && gh_message_row_get_message(message_row) ? GTK_WIDGET(message_row)
                                                               : NULL;
  }
  return row && gh_message_row_popup_menu_for_focus(GH_MESSAGE_ROW(row), focus);
}

static void
action_share_reference(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  if (!self->conversation) return;
  const gchar *id = g_variant_get_string(parameter, NULL);
  GhMessage *message = gh_conversation_lookup_message(self->conversation, id);
  if (!message || gh_message_get_withdrawn(message) ||
      (gh_message_get_expires_at(message) > 0 &&
       gh_message_get_expires_at(message) <= g_get_real_time() / G_USEC_PER_SEC) ||
      g_strcmp0(gh_message_get_account(message),
                gh_conversation_get_account(self->conversation)) != 0)
    return;
  const gchar *uri = NULL;
  if (!gh_conversation_view_get_reference(self, message, &uri)) return;
  GhWindow *window = GH_WINDOW(gtk_widget_get_ancestor(widget, GH_TYPE_WINDOW));
  GhContentPage *content = window ? gh_window_get_content(window) : NULL;
  GhComposer *composer = content ? gh_content_page_get_composer(content) : NULL;
  if (!composer) return;
  gh_composer_insert_text(composer, uri);
  gtk_widget_grab_focus(GTK_WIDGET(composer));
  announce(self, _("Reference added to chat draft"),
           GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

static void
action_public_reference(GtkWidget *widget, const char *name, GVariant *parameter)
{
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  if (!self->conversation) return;
  const gchar *id = g_variant_get_string(parameter, NULL);
  GhMessage *message = gh_conversation_lookup_message(self->conversation, id);
  if (!message || gh_message_get_withdrawn(message) ||
      g_strcmp0(gh_message_get_account(message),
                gh_conversation_get_account(self->conversation)) != 0 ||
      (gh_message_get_expires_at(message) > 0 &&
       gh_message_get_expires_at(message) <= g_get_real_time() / G_USEC_PER_SEC))
    return;
  RenderEntry *entry = render_cache_ensure(self, message, FALSE);
  if (!entry || !entry->reference_descriptor ||
      (entry->reference_descriptor->type != GN_NOSTR_REFERENCE_EVENT &&
       entry->reference_descriptor->type != GN_NOSTR_REFERENCE_ADDRESS)) return;
  /* Both the cache and a verified embedded original are local sources. */
  g_autofree gchar *local = self->reference_resolver
    ? gn_nostr_reference_resolver_lookup_local(self->reference_resolver, entry->reference_descriptor)
    : NULL;
  const gchar *original = local ? local : entry->reference_original;
  if (!original) return;
  const gchar *operation =
    g_str_equal(name, "conversation.repost-reference") ? "repost" : "quote";
  g_signal_emit(self, signals[SIGNAL_PUBLIC_REFERENCE_ACTION], 0,
                operation, entry->reference_descriptor->uri, original);
}

static void
action_retry(GtkWidget *widget, const char *name, GVariant *parameter)
{
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  (void)name;
  GhMessage *message =
    self->conversation
      ? gh_conversation_lookup_message(self->conversation, g_variant_get_string(parameter, NULL))
      : NULL;
  if (message && gh_message_is_self(message))
    g_signal_emit(self, signals[SIGNAL_RETRY_REQUESTED], 0, message);
}

/* W26 slice B (nostrc-191r): the user toggled a reaction chip (add or
 * remove). Parameters: (target_rumor_id, emoji, add). */
static void
action_react(GtkWidget *widget, const char *name, GVariant *parameter)
{
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  (void)name;
  if (!self->react_func || !gh_conversation_view_can_ask(self))
    return;
  const gchar *rumor_id = NULL, *emoji = NULL;
  gboolean add = FALSE;
  g_variant_get(parameter, "(&s&sb)", &rumor_id, &emoji, &add);
  GhMessage *message = gh_conversation_lookup_message(self->conversation, rumor_id);
  if (!message)
    return;
  self->react_func(self->conversation, message, emoji, add, NULL, self->react_data);
}

void
gh_conversation_view_react_custom(GhConversationView *self, GhMessage *message,
                                  const gchar *emoji, GPtrArray *tags)
{
  if (!self->react_func || !gh_conversation_view_can_ask(self) || !message ||
      gh_conversation_get_is_request(self->conversation) ||
      gh_conversation_lookup_message(self->conversation, gh_message_get_rumor_id(message)) != message)
    return;
  self->react_func(self->conversation, message, emoji, TRUE, tags, self->react_data);
}

void gh_conversation_view_set_emoji_source(GhConversationView *self, GhSocialLists *lists)
{
  g_set_object(&self->emoji_lists, lists);
}
GhSocialLists *gh_conversation_view_get_emoji_source(GhConversationView *self) { return self->emoji_lists; }
GSettings *gh_conversation_view_get_emoji_settings(GhConversationView *self) { return self->settings; }
GhWebContent *gh_conversation_view_get_emoji_web(GhConversationView *self) { return self->web; }

gboolean
gh_conversation_view_scroll_to_message(GhConversationView *self, const gchar *rumor_id)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  if (!self->conversation || !gh_conversation_lookup_message(self->conversation, rumor_id))
    return FALSE;
  guint n = n_visible(self);
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhTimelineItem) item = g_list_model_get_item(G_LIST_MODEL(self->timeline), i);
    GhMessage *message = gh_timeline_item_get_message(item);
    if (message && g_strcmp0(gh_message_get_rumor_id(message), rumor_id) == 0) {
      gtk_list_view_scroll_to(self->message_list, i, GTK_LIST_SCROLL_SELECT, NULL);
      return TRUE;
    }
  }
  return FALSE;
}

void
gh_conversation_view_set_target_loader(GhConversationView *self,
                                       GhConversationViewLoadTarget load_target,
                                       gpointer user_data)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  self->load_target = load_target;
  self->load_target_data = user_data;
}

/* nostrc-zjkv: scroll to the message being replied to. */
static void
action_scroll_to_reply(GtkWidget *widget, const char *name, GVariant *parameter)
{
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  (void)name;
  if (!self->conversation)
    return;
  const gchar *reply_id = g_variant_get_string(parameter, NULL);
  if (gh_conversation_view_scroll_to_message(self, reply_id))
    return;
  if (self->load_target)
    self->load_target(self, self->conversation, reply_id, self->load_target_data);
  else
    show_toast(self, _("Original message unavailable"));
}

static void
action_jump(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  (void)parameter;
  GhConversationView *self = GH_CONVERSATION_VIEW(widget);
  if (self->conversation && gh_conversation_get_has_newer(self->conversation) &&
      self->navigate_window) {
    self->loading_newer = TRUE;
    self->navigate_window(self, self->conversation, GH_CONVERSATION_WINDOW_LATEST,
                          self->navigate_window_data);
  } else {
    gh_conversation_view_scroll_to_latest(self);
  }
}

static void
action_unlock(GtkWidget *widget, const char *name, GVariant *parameter)
{
  (void)name;
  (void)parameter;
  g_signal_emit(widget, signals[SIGNAL_UNLOCK_REQUESTED], 0);
}

/* ---- widget ------------------------------------------------------------------------------ */

static void
set_compact(GhConversationView *self, gboolean compact)
{
  if (self->compact == compact)
    return;
  self->compact = compact;
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_COMPACT]);
}

static void
on_compact_apply(GhConversationView *self)
{
  set_compact(self, TRUE);
}

static void
on_compact_unapply(GhConversationView *self)
{
  set_compact(self, FALSE);
}

/* High contrast outlines the bubbles (charter §7.6; GTK 4.14 has no
 * prefers-contrast media query). */
static void
on_high_contrast(GhConversationView *self)
{
  if (adw_style_manager_get_high_contrast(adw_style_manager_get_default()))
    gtk_widget_add_css_class(GTK_WIDGET(self), "hc");
  else
    gtk_widget_remove_css_class(GTK_WIDGET(self), "hc");
}

static gboolean
gh_conversation_view_grab_focus(GtkWidget *widget)
{
  return gtk_widget_grab_focus(GTK_WIDGET(GH_CONVERSATION_VIEW(widget)->message_list));
}

GtkWidget *
gh_conversation_view_new(void)
{
  return g_object_new(GH_TYPE_CONVERSATION_VIEW, NULL);
}

static void
on_reaction_changed(GhReactionStore *store, const gchar *target_id,
                    GhConversationView *self)
{
  if (!self->timeline)
    return;
  for (guint i = 0; i < self->timeline->items->len; i++) {
    GhTimelineItem *item = g_ptr_array_index(self->timeline->items, i);
    if (item->message &&
        g_strcmp0(gh_message_get_rumor_id(item->message), target_id) == 0)
      timeline_item_set_reaction_summary(item,
                                         gh_reaction_store_lookup(store, target_id));
  }
}

/* W26 slice B (nostrc-191r): the reaction store for emoji chips on message
 * bubbles. Setting it passes it to the timeline so new items automatically
 * look up their summaries; existing items are retroactively bound too. */
void
gh_conversation_view_set_reaction_store(GhConversationView *self, GhReactionStore *store)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (self->reactions == store)
    return;
  if (self->reactions)
    g_signal_handlers_disconnect_by_data(self->reactions, self);
  g_set_object(&self->reactions, store);
  if (self->timeline)
    self->timeline->reactions = store;  /* borrowed; outlives the timeline */
  if (store)
    g_signal_connect_object(store, "reaction-changed", G_CALLBACK(on_reaction_changed),
                            self, 0);
  /* Rebind existing rows, including clearing them when the account closes. */
  if (self->timeline) {
    guint n = self->timeline->items->len;
    for (guint i = 0; i < n; i++) {
      GhTimelineItem *item = g_ptr_array_index(self->timeline->items, i);
      if (item->message) {
        const gchar *rumor_id = gh_message_get_rumor_id(item->message);
        timeline_item_set_reaction_summary(item,
          store && rumor_id ? gh_reaction_store_lookup(store, rumor_id) : NULL);
      }
    }
  }
}

void
gh_conversation_view_set_reaction_func(GhConversationView *self,
                                       GhConversationViewReactFunc func,
                                       gpointer user_data, GDestroyNotify destroy)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (self->react_destroy)
    self->react_destroy(self->react_data);
  self->react_func = func;
  self->react_data = user_data;
  self->react_destroy = destroy;
}

void
gh_conversation_view_set_settings(GhConversationView *self, GSettings *settings)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  g_return_if_fail(!settings || G_IS_SETTINGS(settings));
  if (self->settings == settings) return;
  if (self->settings) g_signal_handlers_disconnect_by_data(self->settings, self);
  cancel_previews(self);
  g_set_object(&self->settings, settings);
  if (settings) g_signal_connect_object(settings, "changed", G_CALLBACK(web_setting_changed), self, 0);
  if (self->web) gh_conversation_view_enable_web_content(self, NULL, NULL);
  g_object_notify_by_pspec(G_OBJECT(self), props[PROP_SETTINGS]);
}

gboolean
gh_conversation_view_get_compact(GhConversationView *self)
{
  g_return_val_if_fail(GH_IS_CONVERSATION_VIEW(self), FALSE);
  return self->compact;
}

static void
gh_conversation_view_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhConversationView *self = GH_CONVERSATION_VIEW(object);
  switch (id) {
  case PROP_CONVERSATION:
    g_value_set_object(value, self->conversation);
    break;
  case PROP_COMPACT:
    g_value_set_boolean(value, self->compact);
    break;
  case PROP_SETTINGS:
    g_value_set_object(value, self->settings);
    break;
  case PROP_RECIPIENT_WITHOUT_INBOX:
    g_value_set_string(value, self->no_inbox_name);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

static void
gh_conversation_view_set_property(GObject *object, guint id, const GValue *value,
                                  GParamSpec *pspec)
{
  GhConversationView *self = GH_CONVERSATION_VIEW(object);
  switch (id) {
  case PROP_CONVERSATION:
    gh_conversation_view_set_conversation(self, g_value_get_object(value));
    break;
  case PROP_SETTINGS:
    gh_conversation_view_set_settings(self, g_value_get_object(value));
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

void
gh_conversation_view_set_row_enricher(GhConversationView *self,
                                     GhConversationViewRowEnricher enricher,
                                     gpointer data)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  self->enricher = enricher;
  self->enricher_data = data;
}

void
gh_conversation_view_enrich_row(GhConversationView *self, GhMessageRow *row)
{
  g_return_if_fail(GH_IS_CONVERSATION_VIEW(self));
  if (self->enricher)
    self->enricher(row, gh_message_row_get_message(row), self->enricher_data);
}

static void
gh_conversation_view_unroot(GtkWidget *widget)
{
  /* A worker owns a view reference until its result is delivered, so disposal
   * alone is too late to cancel work when a window closes. */
  render_cache_reset(GH_CONVERSATION_VIEW(widget));
  GTK_WIDGET_CLASS(gh_conversation_view_parent_class)->unroot(widget);
}

static void
gh_conversation_view_dispose(GObject *object)
{
  GhConversationView *self = GH_CONVERSATION_VIEW(object);
  gh_conversation_view_set_picture_cache(self, NULL);
  if (self->message_list)
    gh_conversation_view_set_conversation(self, NULL);
  g_clear_object(&self->live_feed_source);
  self->live_feed = NULL;
  if (self->cancellable)
    g_cancellable_cancel(self->cancellable);
  g_clear_object(&self->cancellable);
  g_clear_handle_id(&self->pin_idle, g_source_remove);
  g_clear_handle_id(&self->open_idle, g_source_remove);
  g_clear_handle_id(&self->midnight_source, g_source_remove);
  gh_conversation_view_set_history_loader(self, NULL, NULL, NULL);
  gh_conversation_view_set_delivery_report_func(self, NULL, NULL, NULL);
  gh_conversation_view_set_link_preview_fetcher(self, NULL, NULL, NULL, NULL);
  gh_conversation_view_set_reaction_func(self, NULL, NULL, NULL);
  g_clear_object(&self->emoji_lists);
  gh_conversation_view_set_delete_func(self, NULL, NULL, NULL);
  gh_conversation_view_set_can_ask_func(self, NULL, NULL, NULL);
  g_clear_pointer(&self->pending_delete, g_free);
  g_clear_object(&self->reference_resolver);
  if (self->settings) g_signal_handlers_disconnect_by_data(self->settings, self);
  g_clear_object(&self->web);
  if (self->picture_source)
    g_signal_handlers_disconnect_by_data(self->picture_source, self);
  g_clear_object(&self->picture_source);
  g_clear_object(&self->settings);
  g_clear_object(&self->reactions);
  if (self->render_cancel)
    g_cancellable_cancel(self->render_cancel);
  g_clear_object(&self->render_cancel);
  gtk_widget_dispose_template(GTK_WIDGET(object), GH_TYPE_CONVERSATION_VIEW);
  G_OBJECT_CLASS(gh_conversation_view_parent_class)->dispose(object);
}

static void
gh_conversation_view_finalize(GObject *object)
{
  GhConversationView *self = GH_CONVERSATION_VIEW(object);
  g_hash_table_unref(self->previews);
  g_hash_table_unref(self->textures.holders);
  g_hash_table_unref(self->allowed_senders);
  g_queue_clear(&self->render_lru);
  g_hash_table_unref(self->render_cache);
  g_free(self->render_account);
  g_free(self->previews_account);
  g_free(self->pending_link);
  g_free(self->pending_preview);
  g_free(self->last_announcement);
  g_free(self->no_inbox_name);
  g_free(self->unreadable_reason);
  G_OBJECT_CLASS(gh_conversation_view_parent_class)->finalize(object);
}

static void
gh_conversation_view_class_init(GhConversationViewClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

  object_class->get_property = gh_conversation_view_get_property;
  object_class->set_property = gh_conversation_view_set_property;
  object_class->dispose = gh_conversation_view_dispose;
  object_class->finalize = gh_conversation_view_finalize;
  widget_class->grab_focus = gh_conversation_view_grab_focus;
  widget_class->unroot = gh_conversation_view_unroot;

  props[PROP_CONVERSATION] = g_param_spec_object("conversation", NULL, NULL,
    GH_TYPE_CONVERSATION, G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_COMPACT] = g_param_spec_boolean("compact", NULL, NULL, FALSE,
    G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_SETTINGS] = g_param_spec_object("settings", NULL, NULL, G_TYPE_SETTINGS,
    G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  props[PROP_RECIPIENT_WITHOUT_INBOX] = g_param_spec_string("recipient-without-inbox", NULL, NULL,
    NULL, G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties(object_class, N_PROPS, props);

  signals[SIGNAL_CAN_REMOVE_GROUP_MESSAGE] = g_signal_new("can-remove-group-message",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, g_signal_accumulator_true_handled,
    NULL, NULL, G_TYPE_BOOLEAN, 1, GH_TYPE_MESSAGE);
  signals[SIGNAL_REMOVE_GROUP_MESSAGE] = g_signal_new("remove-group-message",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, GH_TYPE_MESSAGE);
  signals[SIGNAL_GROUP_RETRY] = g_signal_new("group-retry", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_RETRY_REQUESTED] = g_signal_new("retry-requested", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, GH_TYPE_MESSAGE);
  signals[SIGNAL_UNLOCK_REQUESTED] = g_signal_new("unlock-requested", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_OPEN_NOSTR_LINK] = g_signal_new("open-nostr-link", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, g_signal_accumulator_true_handled, NULL, NULL,
    G_TYPE_BOOLEAN, 1, G_TYPE_STRING);
  signals[SIGNAL_OPEN_URI] = g_signal_new_class_handler("open-uri", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, G_CALLBACK(gh_conversation_view_real_open_uri), NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_STRING);
  signals[SIGNAL_COPY_TEXT] = g_signal_new_class_handler("copy-text", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, G_CALLBACK(gh_conversation_view_real_copy_text), NULL, NULL, NULL,
    G_TYPE_NONE, 1, G_TYPE_STRING);
  signals[SIGNAL_PREVIEW_CHANGED] = g_signal_new("preview-changed", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  signals[SIGNAL_ACTIONS_CHANGED] = g_signal_new("actions-changed", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
  signals[SIGNAL_RENDER_CHANGED] = g_signal_new("render-changed", G_TYPE_FROM_CLASS(klass),
    G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
  signals[SIGNAL_PUBLIC_REFERENCE_ACTION] = g_signal_new("public-reference-action",
    G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
    G_TYPE_NONE, 3, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);

  /* The templates name these types; they resolve by name. */
  g_type_ensure(GH_TYPE_TIMELINE_ITEM);
  g_type_ensure(GH_TYPE_MESSAGE_ROW);
  g_type_ensure(GH_TYPE_TIMELINE_ROW);
  gtk_widget_class_set_template_from_resource(widget_class,
                                              "/org/nostr/Groundhog/ui/gh-conversation-view.ui");
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, banner);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, scroller);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, message_list);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, loading_box);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, visibility_banner);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, history_banner);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, group_banner);
  gtk_widget_class_bind_template_callback(widget_class, on_group_retry);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, jump_button);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, jump_count);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, locked_row);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, locked_label);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, undecryptable_row);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, undecryptable_label);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, compact_breakpoint);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, link_dialog);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, preview_dialog);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, preview_dont_ask);
  gtk_widget_class_bind_template_child(widget_class, GhConversationView, delete_dialog);
  gtk_widget_class_bind_template_child_full(widget_class, "unlock_button", FALSE, 0);

  gtk_widget_class_install_action(widget_class, "conversation.open-link", "s", action_open_link);
  gtk_widget_class_install_action(widget_class, "conversation.show-preview", "s",
                                  action_show_preview);
  gtk_widget_class_install_action(widget_class, "conversation.retry-message", "s", action_retry);
  gtk_widget_class_install_action(widget_class, "conversation.copy-message", "s",
                                  action_copy_message);
  gtk_widget_class_install_action(widget_class, "conversation.copy-text", "s",
                                  action_copy_text);
  gtk_widget_class_install_action(widget_class, "conversation.remove-group-message", "s",
                                  action_remove_group_message);
  gtk_widget_class_install_action(widget_class, "conversation.delete-message", "(sb)",
                                  action_delete_message);
  gtk_widget_class_install_action(widget_class, "conversation.share-reference", "s",
                                  action_share_reference);
  gtk_widget_class_install_action(widget_class, "conversation.repost-reference", "s",
                                  action_public_reference);
  gtk_widget_class_install_action(widget_class, "conversation.quote-reference", "s",
                                  action_public_reference);
  gtk_widget_class_install_action(widget_class, "conversation.scroll-to-reply", "s",
                                  action_scroll_to_reply);
  gtk_widget_class_install_action(widget_class, "conversation.react", "(ssb)", action_react);
  gtk_widget_class_install_action(widget_class, "conversation.jump-to-latest", NULL,
                                  action_jump);
  gtk_widget_class_install_action(widget_class, "conversation.unlock-messages", NULL,
                                  action_unlock);
}

static void
gh_conversation_view_init(GhConversationView *self)
{
  gtk_widget_init_template(GTK_WIDGET(self));
  self->sticky = TRUE;
  g_queue_init(&self->textures.lru);
  self->textures.holders = g_hash_table_new(g_direct_hash, g_direct_equal);
  self->textures.limit = WEB_TEXTURE_BUDGET_BYTES;
  self->previews = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                         (GDestroyNotify)preview_free);
  self->allowed_senders = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->render_cache = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                               (GDestroyNotify)render_entry_free);
  g_queue_init(&self->render_lru);
  self->render_cancel = g_cancellable_new();
  g_signal_connect_object(gh_display_name_get_notifier(), "changed",
                          G_CALLBACK(on_render_name_changed), self, G_CONNECT_SWAPPED);
  g_autoptr(GtkListItemFactory) headers = gtk_builder_list_item_factory_new_from_resource(
    NULL, "/org/nostr/Groundhog/ui/gh-day-separator.ui");
  gtk_list_view_set_header_factory(self->message_list, headers);

  GtkAdjustment *adj = vadjustment(self);
  g_signal_connect_object(adj, "changed", G_CALLBACK(on_adjustment_changed), self,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(adj, "value-changed", G_CALLBACK(on_value_changed), self,
                          G_CONNECT_SWAPPED);
  g_signal_connect_swapped(self->compact_breakpoint, "apply", G_CALLBACK(on_compact_apply), self);
  g_signal_connect_swapped(self->compact_breakpoint, "unapply", G_CALLBACK(on_compact_unapply),
                           self);
  g_signal_connect_swapped(self->link_dialog, "response", G_CALLBACK(on_link_response), self);
  g_signal_connect_swapped(self->delete_dialog, "response", G_CALLBACK(on_delete_response),
                           self);
  GtkEventController *keys = gtk_event_controller_key_new();
  gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
  g_signal_connect(keys, "key-pressed", G_CALLBACK(on_list_key_pressed), self);
  gtk_widget_add_controller(GTK_WIDGET(self->message_list), keys);
  g_signal_connect_swapped(self->preview_dialog, "response", G_CALLBACK(on_preview_response),
                           self);
  g_signal_connect_object(adw_style_manager_get_default(), "notify::high-contrast",
                          G_CALLBACK(on_high_contrast), self, G_CONNECT_SWAPPED);
  on_high_contrast(self);
  update_jump(self);
}
