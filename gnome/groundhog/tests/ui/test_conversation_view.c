/* The conversation view (charter G12: PT-2 render side, PT-3, UX-3
 * messages, UX-5, UX-8 states 11-13, D13) on a real GhConversationStore fed
 * through its admission API with fixture rumors: no relay, no signer, no
 * network. A counting fake stands in for a link-preview fetcher, and
 * "open-uri" is intercepted, so nothing is ever launched or fetched.
 * Covered: bubbles (alignment, classes, literal markup, selectable text),
 * runs and sender names, day separators, the delivery indicator and its
 * details for every GhMessageStatus, retry, links (open, confirm, refuse,
 * nostr: copy), previews behind consent and none without a fetcher, expiry,
 * scrolling (stick to the newest, "Jump to Latest", first unread), paging
 * older history as the top is reached (no button, nostrc-p15n5.2; unread count,
 * failure without automatic retry),
 * announcements, compact width and the §7.15 states 11-13. Needs a display:
 * it self-skips (77) without one. Waits iterate the main context against a
 * deadline; they never sleep. With GROUNDHOG_TEST_SCREENSHOTS=<dir> the
 * screenshots case renders <dir>/groundhog-g12-*.png (wide and narrow, light
 * and dark, a three-person room and a failed message with its details).
 */
#include "gh-attachment-card.h"
#include "gh-conversation-list.h"
#include "gh-conversation-open-probe-private.h"
#include "gh-window.h"
#include "gh-shell.h"
#include "gh-composer.h"

#include "nostrc-test-gdk-frame.h"
#include "gh-conversation-private.h"
#include "gh-conversation-window.h"
#include "gh-preferences-dialog.h"
#include "blossom-fixture.h"
#include "gh-conversation-row.h"
#include "gh-conversation-view.h"
#include <math.h>
#include "gh-timeline-row.h"
#include "gh-delivery-indicator.h"
#include "gh-message-row.h"
#include "gh-agent-event-row.h"
#include <nostr-gtk-1.0/gn-nostr-reference.h>
#include <nostr-gtk-1.0/gn-nostr-reference-card.h>
#include <nostr-gtk-1.0/gn-og-preview-card.h>
#include "gh-link-policy.h"
#include <nostr-gtk-1.0/gn-animated-image.h>
#include <nostr-gtk-1.0/gn-media-viewer.h>
#include "gh-reaction-store.h"
#include "gh-reaction-picker.h"

#include "json.h"
#include "nostr-event.h"
#include "nostr-keys.h"
#include "nostr-tag.h"
#include "gh-test-active.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>

void groundhog_register_resource(void);

/* A (1) is the account; B-D (2-4) are the other people. */
#define KEYS 5
static const gchar *const secrets[KEYS] = {
  NULL,
  "0000000000000000000000000000000000000000000000000000000000000001",
  "0000000000000000000000000000000000000000000000000000000000000002",
  "0000000000000000000000000000000000000000000000000000000000000003",
  "0000000000000000000000000000000000000000000000000000000000000004",
};
static gchar *hex[KEYS];

static const gchar *const nprofile =
  "nostr:nprofile1qqsrhuxx8l9ex335q7he0f09aej04zpazpl0ne2cgukyawd24mayt8gpp4mhxue69";

static void
init_keys(void)
{
  for (guint key = 1; key < KEYS; key++) {
    char *pub = nostr_key_get_public(secrets[key]);
    g_assert_nonnull(pub);
    hex[key] = g_strdup(pub);
    free(pub);
  }
}

/* ---- fixture rumors ------------------------------------------------------------- */

/* A kind-14 rumor from author to recipients (key indexes, 0-terminated). */
static GhMessage *
rumor(guint author, const guint *recipients, gint64 created_at, const gchar *content,
      const gchar *subject)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 14);
  nostr_event_set_pubkey(event, hex[author]);
  nostr_event_set_created_at(event, created_at);
  nostr_event_set_content(event, content);
  NostrTags *tags = nostr_tags_new(0);
  for (const guint *r = recipients; *r; r++)
    nostr_tags_append(tags, nostr_tag_new("p", hex[*r], NULL));
  if (subject)
    nostr_tags_append(tags, nostr_tag_new("subject", subject, NULL));
  nostr_event_set_tags(event, tags);
  event->id = nostr_event_get_id(event);
  char *json = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  g_autoptr(GError) error = NULL;
  GhMessage *message = gh_message_new_from_rumor(hex[1], json, &error);
  free(json);
  g_assert_no_error(error);
  return message;
}

/* Admitted as a local echo (no wrap); borrowed: the store holds it. */
static GhMessage *
add_to(GhConversationStore *store, guint author, const guint *recipients, gint64 created_at,
       const gchar *content, const gchar *subject)
{
  g_autoptr(GhMessage) message = rumor(author, recipients, created_at, content, subject);
  g_autoptr(GError) error = NULL;
  g_assert_cmpint(gh_conversation_store_add_message(store, message, &error), ==,
                  GH_CONVERSATION_ADD_NEW);
  g_assert_no_error(error);
  return message;
}

static GhMessage *
add_dm(GhConversationStore *store, guint author, guint recipient, gint64 created_at,
       const gchar *content)
{
  const guint to[] = { recipient, 0 };
  return add_to(store, author, to, created_at, content, NULL);
}

static GhConversation *
room_of(GhConversationStore *store, GhMessage *message)
{
  GhConversation *conversation =
    gh_conversation_store_lookup(store, gh_message_get_room_id(message));
  g_assert_nonnull(conversation);
  return conversation;
}

static gint64
now_seconds(void)
{
  return g_get_real_time() / G_USEC_PER_SEC;
}

/* Local noon today: "Today" whatever the time of the run. */
static gint64
noon_today(void)
{
  g_autoptr(GDateTime) now = g_date_time_new_now_local();
  g_autoptr(GDateTime) noon = g_date_time_new_local(g_date_time_get_year(now),
                                                    g_date_time_get_month(now),
                                                    g_date_time_get_day_of_month(now), 12, 0, 0);
  return g_date_time_to_unix(noon);
}

/* ---- waits ------------------------------------------------------------------------ */

static gboolean
deadline_hit(gpointer data)
{
  *(gboolean *)data = TRUE;
  return G_SOURCE_REMOVE;
}

static void
spin_until_at(gboolean (*pred)(gpointer), gpointer data, int line)
{
  gboolean expired = FALSE;
  guint timer = g_timeout_add_seconds(5, deadline_hit, &expired);
  while (!pred(data) && !expired)
    g_main_context_iteration(NULL, TRUE);
  if (expired)
    g_error("condition waited for at line %d did not hold within 5s", line);
  g_source_remove(timer);
}
#define spin_until(pred, data) spin_until_at((pred), (data), __LINE__)

static void
drain_idle(void)
{
  for (int i = 0; i < 200 && g_main_context_iteration(NULL, FALSE); i++)
    ;
}

static gboolean
is_null(gpointer data)
{
  return *(gpointer *)data == NULL;
}

/* ---- widget lookups ---------------------------------------------------------------- */

static gpointer
template_child(gpointer widget, GType type, const char *name)
{
  GObject *child = gtk_widget_get_template_child(GTK_WIDGET(widget), type, name);
  g_assert_nonnull(child);
  return child;
}

static GtkWidget *
find_named_widget(GtkWidget *root, const char *name)
{
  if (g_strcmp0(gtk_widget_get_name(root), name) == 0)
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child)) {
    GtkWidget *found = find_named_widget(child, name);
    if (found)
      return found;
  }
  return NULL;
}

static gpointer
row_child(GhMessageRow *row, const char *name)
{
  gpointer child = gtk_widget_get_template_child(GTK_WIDGET(row), GH_TYPE_MESSAGE_ROW, name);
  return child ? child : find_named_widget(GTK_WIDGET(row), name);
}

static gpointer
view_child(GhConversationView *view, const char *name)
{
  return template_child(view, GH_TYPE_CONVERSATION_VIEW, name);
}

/* The details popover exists only once it has been opened (nostrc-boq9.5). */
static gpointer
indicator_child(GhDeliveryIndicator *indicator, const char *name)
{
  GObject *child = gtk_widget_get_template_child(GTK_WIDGET(indicator),
                                                 GH_TYPE_DELIVERY_INDICATOR, name);
  if (child)
    return child;
  GtkMenuButton *button = template_child(indicator, GH_TYPE_DELIVERY_INDICATOR, "button");
  GtkPopover *details = gtk_menu_button_get_popover(button);
  g_assert_nonnull(details);
  if (g_str_equal(name, "details"))
    return details;
  return template_child(details, G_OBJECT_TYPE(details), name);
}

/* A click (GtkWidget::activate on a button waits for its pressed look). */
static void
click(gpointer button)
{
  g_assert_true(gtk_widget_get_sensitive(GTK_WIDGET(button)));
  g_signal_emit_by_name(button, "clicked");
}

static gboolean
shown(gpointer widget)
{
  return widget && gtk_widget_get_visible(GTK_WIDGET(widget));
}

static const char *
text_of(gpointer label)
{
  return gtk_label_get_text(GTK_LABEL(label));
}

static void
collect(GtkWidget *widget, GType type, GPtrArray *found)
{
  for (GtkWidget *c = gtk_widget_get_first_child(widget); c; c = gtk_widget_get_next_sibling(c)) {
    if (G_TYPE_CHECK_INSTANCE_TYPE(c, type))
      g_ptr_array_add(found, c);
    collect(c, type, found);
  }
}

/* A list item widget's message row (its child is a GhTimelineRow), or NULL
 * for a header or a local event. */
static GhMessageRow *
item_row(GtkWidget *item)
{
  GtkWidget *child = gtk_widget_get_first_child(item);
  if (!GH_IS_TIMELINE_ROW(child))
    return NULL;
  GhMessageRow *row = gh_timeline_row_get_message_row(GH_TIMELINE_ROW(child));
  return gh_message_row_get_message(row) ? row : NULL;
}

/* Pictures under widget that show an image: a decoded one (PT-2). A file
 * message's card (G22) keeps an empty, hidden picture until its Download. */
static guint
decoded_pictures(GtkWidget *widget)
{
  g_autoptr(GPtrArray) pictures = g_ptr_array_new();
  collect(widget, GTK_TYPE_PICTURE, pictures);
  guint decoded = 0;
  for (guint i = 0; i < pictures->len; i++)
    decoded += gtk_picture_get_paintable(g_ptr_array_index(pictures, i)) != NULL;
  return decoded;
}

/* The list item widgets holding a bound GhMessageRow, in list order. */
static GPtrArray *
item_widgets(GhConversationView *view)
{
  GPtrArray *items = g_ptr_array_new();
  GtkWidget *list = GTK_WIDGET(gh_conversation_view_get_message_list(view));
  for (GtkWidget *c = gtk_widget_get_first_child(list); c; c = gtk_widget_get_next_sibling(c))
    if (item_row(c))
      g_ptr_array_add(items, c);
  return items;
}

static GtkWidget *
item_for(GhConversationView *view, GhMessage *message)
{
  g_autoptr(GPtrArray) items = item_widgets(view);
  for (guint i = 0; i < items->len; i++) {
    GtkWidget *item = g_ptr_array_index(items, i);
    if (gh_message_row_get_message(item_row(item)) == message)
      return item;
  }
  return NULL;
}

static GhMessageRow *
row_for(GhConversationView *view, GhMessage *message)
{
  GtkWidget *item = item_for(view, message);
  if (!item)
    g_error("no row for \"%s\"", gh_message_get_content(message));
  return item_row(item);
}


/* ---- the bubble's menu (groundhog/bubble-menu) ---------------------------------------------- */

/* Every item label of a menu model, sections flattened, in order. */
static void
menu_collect(GMenuModel *model, GPtrArray *labels, GPtrArray *actions, GPtrArray *targets)
{
  for (int i = 0; i < g_menu_model_get_n_items(model); i++) {
    GMenuModel *section = g_menu_model_get_item_link(model, i, G_MENU_LINK_SECTION);
    if (section) {
      menu_collect(section, labels, actions, targets);
      g_object_unref(section);
      continue;
    }
    gchar *label = NULL, *action = NULL;
    g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_LABEL, "s", &label);
    g_menu_model_get_item_attribute(model, i, G_MENU_ATTRIBUTE_ACTION, "s", &action);
    g_ptr_array_add(labels, label);
    g_ptr_array_add(actions, action);
    g_ptr_array_add(targets, g_menu_model_get_item_attribute_value(model, i,
                                                                   G_MENU_ATTRIBUTE_TARGET, NULL));
  }
}

static gboolean popover_mapped(gpointer data);

static gboolean popover_unmapped(gpointer data);

/* Closes a popover and waits until it has gone: macOS cannot present a
 * popup again while its surface is still hiding. */
static void
close_popover(gpointer popover)
{
  gtk_popover_popdown(GTK_POPOVER(popover));
  spin_until(popover_unmapped, popover);
}

/* Opens the row's bubble menu (as right-click, long press and Menu do) and
 * returns it, shown. */
static GtkPopover *
open_menu(GhMessageRow *row)
{
  g_assert_true(gh_message_row_popup_menu(row, -1, -1));
  GtkPopover *menu = gh_message_row_get_menu(row);
  g_assert_true(GTK_IS_POPOVER_MENU(menu));
  spin_until(popover_mapped, menu);
  /* Drawn once before anything closes it (macOS thaws its surface then). */
  gtk_test_widget_wait_for_draw(GTK_WIDGET(menu));
  return menu;
}

/* The open menu's labels joined with "|". */
static gchar *
menu_labels(GtkPopover *menu)
{
  g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
  g_autoptr(GPtrArray) actions = g_ptr_array_new_with_free_func(g_free);
  g_autoptr(GPtrArray) targets = g_ptr_array_new();
  menu_collect(gtk_popover_menu_get_menu_model(GTK_POPOVER_MENU(menu)), labels, actions, targets);
  for (guint i = 0; i < targets->len; i++)
    if (g_ptr_array_index(targets, i))
      g_variant_unref(g_ptr_array_index(targets, i));
  g_ptr_array_add(labels, NULL);
  return g_strjoinv("|", (gchar **)labels->pdata);
}

static void
choose_clipboard_item(GtkPopover *menu, const gchar *label)
{
  GtkWidget *button = find_named_widget(GTK_WIDGET(menu), "clipboard_item");
  g_assert_true(GTK_IS_BUTTON(button));
  g_assert_true(gtk_widget_get_mapped(button));
  g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button)), ==, label);
  gtk_test_accessible_assert_property(GTK_ACCESSIBLE(button),
    GTK_ACCESSIBLE_PROPERTY_DESCRIPTION, "Other applications may be able to read the clipboard.");
  g_signal_emit_by_name(button, "clicked");
  spin_until(popover_unmapped, menu);
}

/* Chooses @label in the open menu: its action, with its target, from the
 * menu (where its items look actions up), then the menu closes. */
static void
menu_choose(GtkPopover *menu, const gchar *label)
{
  g_autoptr(GPtrArray) labels = g_ptr_array_new_with_free_func(g_free);
  g_autoptr(GPtrArray) actions = g_ptr_array_new_with_free_func(g_free);
  g_autoptr(GPtrArray) targets = g_ptr_array_new();
  menu_collect(gtk_popover_menu_get_menu_model(GTK_POPOVER_MENU(menu)), labels, actions, targets);
  for (guint i = 0; i < labels->len; i++) {
    if (g_strcmp0(g_ptr_array_index(labels, i), label) != 0)
      continue;
    GVariant *target = g_ptr_array_index(targets, i);
    close_popover(menu);
    g_assert_true(gtk_widget_activate_action_variant(GTK_WIDGET(menu),
                                                     g_ptr_array_index(actions, i), target));
    for (guint j = 0; j < targets->len; j++)
      if (g_ptr_array_index(targets, j))
        g_variant_unref(g_ptr_array_index(targets, j));
    return;
  }
  g_error("no \"%s\" in the bubble menu", label);
}

/* Copy Message from the row's menu. */
static void
copy_message(GhMessageRow *row)
{
  menu_choose(open_menu(row), "Copy _Message");
}

typedef struct {
  GhConversationView *view;
  GhMessage *message;
} VisibleRowWait;

static gboolean
row_visible(gpointer data)
{
  VisibleRowWait *wait = data;
  GtkWidget *item = item_for(wait->view, wait->message);
  GtkWidget *scroller = view_child(wait->view, "scroller");
  graphene_rect_t bounds;
  return item && gtk_widget_get_mapped(item) &&
         gtk_widget_compute_bounds(item, scroller, &bounds) &&
         bounds.origin.y + bounds.size.height > 0 &&
         bounds.origin.y < gtk_widget_get_height(scroller);
}

/* The day separator texts, in list order. */
static GPtrArray *
header_texts(GhConversationView *view)
{
  GPtrArray *texts = g_ptr_array_new();
  GtkWidget *list = GTK_WIDGET(gh_conversation_view_get_message_list(view));
  for (GtkWidget *c = gtk_widget_get_first_child(list); c; c = gtk_widget_get_next_sibling(c))
    if (g_str_equal(gtk_widget_get_css_name(c), "header") &&
        GTK_IS_LABEL(gtk_widget_get_first_child(c)))
      g_ptr_array_add(texts, (gpointer)text_of(gtk_widget_get_first_child(c)));
  return texts;
}

static GhTimelineItem *
timeline_item(GhConversationView *view, guint position)
{
  GListModel *timeline = gh_conversation_view_get_timeline(view);
  GhTimelineItem *item = g_list_model_get_item(timeline, position);
  g_assert_nonnull(item);
  g_object_unref(item); /* the timeline keeps it */
  return item;
}

static guint
timeline_length(GhConversationView *view)
{
  GListModel *timeline = gh_conversation_view_get_timeline(view);
  return timeline ? g_list_model_get_n_items(timeline) : 0;
}

/* ---- fake link-preview fetcher ------------------------------------------------------ */

typedef struct {
  gchar *title;
  gchar *description;
} FakePreview;

static void
fake_preview_free(FakePreview *preview)
{
  g_free(preview->title);
  g_free(preview->description);
  g_free(preview);
}

typedef struct {
  GtkWindow *window;
  GhConversationView *view;
  GhConversationStore *store;
  GSettings *settings;
  guint opened;           /* "open-uri" emissions (never launched) */
  gchar *opened_uri;
  gchar *copied;          /* "copy-text" (never on the system clipboard) */
  guint retries;
  GhMessage *retried;
  guint unlocks;
  guint fetches;          /* fetcher calls: anything the network would see */
  gchar *fetched_uri;
  GTask *pending;         /* the fetch waiting for the test to answer */
  guint loads;            /* history loader calls */
} Fixture;

static void
fake_fetch(const gchar *uri, GCancellable *cancellable, GAsyncReadyCallback callback,
           gpointer callback_data, gpointer user_data)
{
  Fixture *f = user_data;
  f->fetches++;
  g_free(f->fetched_uri);
  f->fetched_uri = g_strdup(uri);
  g_assert_null(f->pending);
  f->pending = g_task_new(NULL, cancellable, callback, callback_data);
}

static gboolean
fake_finish(GAsyncResult *result, gchar **title, gchar **description, GError **error,
            gpointer user_data)
{
  (void)user_data;
  FakePreview *preview = g_task_propagate_pointer(G_TASK(result), error);
  if (!preview)
    return FALSE;
  *title = g_steal_pointer(&preview->title);
  *description = g_steal_pointer(&preview->description);
  fake_preview_free(preview);
  return TRUE;
}

static void
answer_fetch(Fixture *f, const gchar *title, const gchar *description)
{
  g_assert_nonnull(f->pending);
  GTask *task = g_steal_pointer(&f->pending);
  if (title) {
    FakePreview *preview = g_new0(FakePreview, 1);
    preview->title = g_strdup(title);
    preview->description = g_strdup(description);
    g_task_return_pointer(task, preview, (GDestroyNotify)fake_preview_free);
  } else {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_TIMED_OUT, "timed out");
  }
  g_object_unref(task);
}

/* ---- fixture ------------------------------------------------------------------------ */

static void
on_open_uri(GhConversationView *view, const gchar *uri, Fixture *f)
{
  f->opened++;
  g_free(f->opened_uri);
  f->opened_uri = g_strdup(uri);
  /* Never launch anything from a test. */
  g_signal_stop_emission_by_name(view, "open-uri");
}

/* The system clipboard is shared (on macOS it is the user's own, and a
 * pending item there re-enters the main loop later): never written here. */
static void
on_copy_text(GhConversationView *view, const gchar *text, Fixture *f)
{
  g_free(f->copied);
  f->copied = g_strdup(text);
  g_signal_stop_emission_by_name(view, "copy-text");
}

static void
on_retry(GhConversationView *view, GhMessage *message, Fixture *f)
{
  (void)view;
  f->retries++;
  f->retried = message;
}

static void
on_unlock(GhConversationView *view, Fixture *f)
{
  (void)view;
  f->unlocks++;
}

static void
fixture_setup(Fixture *f, gconstpointer data)
{
  (void)data;
  f->store = gh_conversation_store_new();
  gh_conversation_store_set_account(f->store, hex[1], NULL, NULL, NULL);
  f->settings = g_settings_new("org.nostr.Groundhog");
  g_settings_reset(f->settings, "link-previews");
  g_settings_reset(f->settings, "network-mode");
  /* An AdwWindow, as the application's is one: dialogs present inside it. */
  f->window = GTK_WINDOW(adw_window_new());
  GtkWidget *toasts = adw_toast_overlay_new();
  f->view = GH_CONVERSATION_VIEW(gh_conversation_view_new());
  adw_toast_overlay_set_child(ADW_TOAST_OVERLAY(toasts), GTK_WIDGET(f->view));
  adw_window_set_content(ADW_WINDOW(f->window), toasts);
  gh_conversation_view_set_settings(f->view, f->settings);
  g_signal_connect(f->view, "open-uri", G_CALLBACK(on_open_uri), f);
  g_signal_connect(f->view, "copy-text", G_CALLBACK(on_copy_text), f);
  g_signal_connect(f->view, "retry-requested", G_CALLBACK(on_retry), f);
  g_signal_connect(f->view, "unlock-requested", G_CALLBACK(on_unlock), f);
}

/* Nothing outlives the window: the view releases the conversation. */
static void
fixture_teardown(Fixture *f, gconstpointer data)
{
  (void)data;
  gpointer weak = f->store;
  g_object_add_weak_pointer(G_OBJECT(f->store), &weak);
  gtk_window_destroy(f->window);
  if (f->pending) {
    answer_fetch(f, NULL, NULL);
    drain_idle();
  }
  g_object_unref(f->store);
  spin_until(is_null, &weak);
  g_settings_reset(f->settings, "link-previews");
  g_settings_reset(f->settings, "network-mode");
  g_object_unref(f->settings);
  g_free(f->opened_uri);
  g_free(f->copied);
  g_free(f->fetched_uri);
}

/* Mapped, not necessarily active: whether a window becomes active is up to
 * the platform (a macOS app in the background never does). */
static gboolean
is_mapped(gpointer data)
{
  Fixture *f = data;
  return gtk_widget_get_mapped(GTK_WIDGET(f->window));
}

/* Announcements are made only while the window is active (charter §7.14):
 * how many one event should add here. */
static guint
announced_if_active(Fixture *f)
{
  return gtk_window_is_active(f->window) ? 1 : 0;
}

/* Rows are bound: all of a short conversation, some of a long one (the
 * list only makes rows for what is near the view). */
static gboolean
rows_bound(gpointer data)
{
  Fixture *f = data;
  g_autoptr(GPtrArray) items = item_widgets(f->view);
  guint n = timeline_length(f->view);
  return items->len > 0 && (n > 10 || items->len == n);
}

static void
show(Fixture *f, GhConversation *conversation, int width, int height)
{
  gh_conversation_view_set_conversation(f->view, conversation);
  gtk_window_set_default_size(f->window, width, height);
  gtk_window_present(f->window);
  spin_until(is_mapped, f);
  spin_until(rows_bound, f);
  drain_idle();
}

typedef struct {
  gint64 at;
  guint revision;
  guint committed;
  guint splices;
} ActivityUi;

static GPtrArray *
activity_window(gpointer data, const gchar *room, gint64 first, gint64 last,
                gint64 now, GError **error)
{
  (void)first; (void)last; (void)now; (void)error;
  ActivityUi *fixture = data;
  GPtrArray *events = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_event_free);
  for (guint i = 0; i <= fixture->revision; i++) {
    GhAgentActivityEvent *event = g_new0(GhAgentActivityEvent, 1);
    event->backend = GH_AGENT_ACTIVITY_NIP17;
    event->kind = i ? 1009 : 1201;
    event->created_at = fixture->at + i;
    event->wire_seq = i + 1;
    event->version = i + 1;
    event->event_id = g_strdup_printf("%064x", i + 1);
    event->root_id = g_strdup_printf("%064x", 1);
    event->author = g_strdup(hex[2]);
    event->room_key = g_strdup(room);
    event->turn_id = g_strdup("turn");
    event->request_id = g_strdup("request");
    event->item_id = g_strdup("item");
    event->type = GH_AGENT_ACTIVITY_PLAN;
    event->title = g_strdup(i == 1 ? "Updated plan" : "Plan");
    event->content = g_strdup("Plan cleared");
    event->state = i == 2 ? GH_AGENT_ACTIVITY_CANCELLED : GH_AGENT_ACTIVITY_RUNNING;
    event->fields.entries = g_ptr_array_new_with_free_func((GDestroyNotify)gh_agent_activity_step_free);
    if (i < 2) {
      GhAgentActivityStep *step = g_new0(GhAgentActivityStep, 1);
      step->text = g_strdup(i ? "Second step" : "First step");
      step->state = i ? GH_AGENT_ACTIVITY_STEP_RUNNING : GH_AGENT_ACTIVITY_STEP_PENDING;
      g_ptr_array_add(event->fields.entries, step);
    }
    g_ptr_array_add(events, event);
  }
  return events;
}

static void
activity_splice(GListModel *model, guint position, guint removed, guint added, ActivityUi *fixture)
{
  (void)model; (void)position; (void)removed; (void)added;
  fixture->splices++;
}

static void
activity_message_committed(GhConversationStore *store, GhMessage *message, ActivityUi *fixture)
{
  (void)store; (void)message;
  fixture->committed++;
}

static GhTimelineRow *
bound_activity_row(GhConversationView *view, GhTimelineItem *item)
{
  GtkWidget *list = GTK_WIDGET(gh_conversation_view_get_message_list(view));
  for (GtkWidget *row = gtk_widget_get_first_child(list); row; row = gtk_widget_get_next_sibling(row)) {
    GtkWidget *child = gtk_widget_get_first_child(row);
    if (GH_IS_TIMELINE_ROW(child) && gh_timeline_row_get_item(GH_TIMELINE_ROW(child)) == item)
      return GH_TIMELINE_ROW(child);
  }
  return NULL;
}

static void
test_agent_activity_rows(Fixture *f, gconstpointer data)
{
  (void)data;
  const gint64 at = noon_today();
  GhMessage *before = add_dm(f->store, 1, 2, at, "Before");
  add_dm(f->store, 1, 2, at + 10, "After");
  GhConversation *room = room_of(f->store, before);
  gh_conversation_mark_read(room);
  ActivityUi activity = { .at = at + 5 };
  static const GhAgentActivityStorage storage = { .window = activity_window };
  GhAgentActivityModel *model = gh_conversation_store_get_activity(f->store);
  gh_agent_activity_model_bind(model, &storage, &activity);
  gh_conversation_view_set_conversation(f->view, room);
  gtk_window_set_default_size(f->window, 680, 680);
  gtk_window_present(f->window);
  spin_until(is_mapped, f);
  drain_idle();
  g_assert_cmpuint(timeline_length(f->view), ==, 3);
  GhTimelineItem *item = timeline_item(f->view, 1);
  g_assert_null(gh_timeline_item_get_message(item));
  g_assert_nonnull(gh_timeline_item_get_activity(item));
  g_assert_true(gh_timeline_item_get_run_start(timeline_item(f->view, 2)));
  GhTimelineRow *row = bound_activity_row(f->view, item);
  g_assert_nonnull(row);
  g_assert_nonnull(strstr(gh_timeline_row_get_summary(row), "Plan. "));
  GListModel *timeline = gh_conversation_view_get_timeline(f->view);
  g_signal_connect(timeline, "items-changed", G_CALLBACK(activity_splice), &activity);
  g_signal_connect(f->store, "message-committed", G_CALLBACK(activity_message_committed), &activity);

  activity.revision = 1;
  gh_agent_activity_model_invalidate(model, gh_conversation_get_room_id(room));
  g_assert_true(timeline_item(f->view, 1) == item);
  g_assert_true(bound_activity_row(f->view, item) == row);
  g_assert_nonnull(strstr(gh_timeline_row_get_summary(row), "Updated plan"));
  g_assert_null(strstr(gh_timeline_row_get_summary(row), "edited"));

  activity.revision = 2;
  gh_agent_activity_model_invalidate(model, gh_conversation_get_room_id(room));
  g_assert_cmpstr(gh_timeline_row_get_summary(row), ==, "Plan cleared");
  g_assert_cmpuint(activity.splices, ==, 0);
  g_assert_cmpuint(activity.committed, ==, 0);
  g_assert_cmpuint(gh_conversation_get_unread_count(room), ==, 0);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(room)), ==, 2);

  /* Recycle a bound row as chat, then change the old activity. No handler
   * from the old bind may overwrite the chat summary. */
  g_autoptr(GhTimelineRow) recycled = g_object_ref_sink(GH_TIMELINE_ROW(gh_timeline_row_new()));
  gh_timeline_row_set_item(recycled, item);
  g_assert_cmpstr(gh_timeline_row_get_summary(recycled), ==, "Plan cleared");
  gh_timeline_row_set_item(recycled, timeline_item(f->view, 0));
  g_autofree gchar *chat_summary = g_strdup(gh_timeline_row_get_summary(recycled));
  activity.revision = 1;
  gh_agent_activity_model_invalidate(model, gh_conversation_get_room_id(room));
  g_assert_cmpstr(gh_timeline_row_get_summary(recycled), ==, chat_summary);

  g_signal_handlers_disconnect_by_data(timeline, &activity);
  g_signal_handlers_disconnect_by_data(f->store, &activity);
  gh_agent_activity_model_bind(model, NULL, NULL);
}

/* ---- bubbles, runs and day separators ------------------------------------------------ */

static gboolean
two_headers(gpointer data)
{
  g_autoptr(GPtrArray) texts = header_texts(GH_CONVERSATION_VIEW(data));
  return texts->len == 2;
}

static void
test_bubbles_runs_and_days(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 noon = noon_today();
  gint64 yesterday = noon - 86400;
  GhMessage *m0 = add_dm(f->store, 2, 1, yesterday, "hi there");
  GhMessage *m1 = add_dm(f->store, 2, 1, yesterday + 120, "are you around?");
  GhMessage *m2 = add_dm(f->store, 1, 2, yesterday + 180,
                         "Yes! See https://example.com/a and <b>this</b> & more");
  GhMessage *m3 = add_dm(f->store, 1, 2, noon, "second day");
  GhMessage *m4 = add_dm(f->store, 1, 2, noon + 60, "same run");
  GhMessage *m5 = add_dm(f->store, 2, 1, noon + 400, "later, not the same run");
  gh_message_set_status(m3, GH_MESSAGE_STATUS_SENT);
  gh_message_set_status(m4, GH_MESSAGE_STATUS_SENDING);
  GhConversation *conversation = room_of(f->store, m0);
  gh_conversation_mark_read(conversation);
  show(f, conversation, 700, 700);

  /* Runs: one sender, one day, at most 5 minutes apart. */
  static const gboolean starts[] = { TRUE, FALSE, TRUE, TRUE, FALSE, TRUE };
  static const gboolean ends[] = { FALSE, TRUE, TRUE, FALSE, TRUE, TRUE };
  g_assert_cmpuint(timeline_length(f->view), ==, 6);
  for (guint i = 0; i < 6; i++) {
    GhTimelineItem *item = timeline_item(f->view, i);
    g_assert_cmpint(gh_timeline_item_get_run_start(item), ==, starts[i]);
    g_assert_cmpint(gh_timeline_item_get_run_end(item), ==, ends[i]);
    g_assert_false(gh_timeline_item_get_show_sender(item)); /* one-to-one */
    g_assert_cmpstr(gh_timeline_item_get_day_label(item), ==, i < 3 ? "Yesterday" : "Today");
  }

  /* One section, and one separator, per local day. */
  guint start = 0, end = 0;
  GtkSectionModel *sections = GTK_SECTION_MODEL(gh_conversation_view_get_timeline(f->view));
  gtk_section_model_get_section(sections, 1, &start, &end);
  g_assert_cmpuint(start, ==, 0);
  g_assert_cmpuint(end, ==, 3);
  gtk_section_model_get_section(sections, 4, &start, &end);
  g_assert_cmpuint(start, ==, 3);
  g_assert_cmpuint(end, ==, 6);
  gtk_section_model_get_section(sections, 6, &start, &end);
  g_assert_cmpuint(start, ==, 6);
  g_assert_cmpuint(end, ==, G_MAXUINT);
  spin_until(two_headers, f->view);
  g_autoptr(GPtrArray) headers = header_texts(f->view);
  g_assert_cmpstr(g_ptr_array_index(headers, 0), ==, "Yesterday");
  g_assert_cmpstr(g_ptr_array_index(headers, 1), ==, "Today");

  /* Others' bubbles at the start, yours at the end, each its colour. */
  GhMessageRow *incoming = row_for(f->view, m0);
  GtkWidget *bubble = row_child(incoming, "bubble");
  g_assert_true(gtk_widget_has_css_class(bubble, "message-bubble"));
  g_assert_true(gtk_widget_has_css_class(bubble, "incoming"));
  g_assert_cmpint(gtk_widget_get_halign(bubble), ==, GTK_ALIGN_START);
  g_assert_false(shown(row_child(incoming, "sender_label")));
  g_assert_false(shown(row_child(incoming, "meta_box"))); /* the run goes on */
  GhMessageRow *outgoing = row_for(f->view, m2);
  bubble = row_child(outgoing, "bubble");
  g_assert_true(gtk_widget_has_css_class(bubble, "outgoing"));
  g_assert_cmpint(gtk_widget_get_halign(bubble), ==, GTK_ALIGN_END);
  g_assert_cmpint(gtk_widget_get_halign(row_child(outgoing, "meta_box")), ==, GTK_ALIGN_END);

  /* PT-3: the text as typed; only the address is a link; selectable. */
  GtkLabel *body = row_child(outgoing, "body_label");
  g_assert_cmpstr(gtk_label_get_text(body), ==, gh_message_get_content(m2));
  g_assert_true(gtk_label_get_selectable(body));
  g_assert_true(gtk_label_get_wrap(body));
  const char *markup = gtk_label_get_label(body);
  g_assert_nonnull(strstr(markup, "<a href=\"https://example.com/a\">https://example.com/a</a>"));
  g_assert_nonnull(strstr(markup, "&lt;b&gt;this&lt;/b&gt; &amp; more"));

  /* The time ends a run; the delivery state shows where it says something. */
  GhMessageRow *end_of_run = row_for(f->view, m1);
  g_assert_true(shown(row_child(end_of_run, "meta_box")));
  g_autofree gchar *time = gh_conversation_row_format_time_of_day(gh_message_get_created_at(m1));
  g_assert_cmpstr(text_of(row_child(end_of_run, "time_label")), ==, time);
  g_assert_true(gtk_widget_has_css_class(GTK_WIDGET(end_of_run), "run-end"));
  g_assert_false(gtk_widget_has_css_class(GTK_WIDGET(end_of_run), "run-start"));
  GhMessageRow *sent = row_for(f->view, m3);   /* "Sent", mid-run: quiet */
  g_assert_false(shown(row_child(sent, "meta_box")));
  GhMessageRow *sending = row_for(f->view, m4);
  g_assert_true(shown(row_child(sending, "meta_box")));
  GhDeliveryIndicator *indicator = row_child(sending, "delivery");
  g_assert_true(shown(indicator));
  g_assert_cmpstr(text_of(indicator_child(indicator, "status_label")), ==, "Sending…");

  /* UX-3: the list and its items say who, when, what and the state. */
  GtkListView *list = gh_conversation_view_get_message_list(f->view);
  g_assert_cmpint(gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(list)), ==,
                  GTK_ACCESSIBLE_ROLE_LIST);
  gtk_test_accessible_assert_property(GTK_ACCESSIBLE(list), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      "Messages");
  g_assert_cmpint(gtk_list_view_get_tab_behavior(list), ==, GTK_LIST_TAB_ITEM);
  g_autoptr(GDateTime) now = g_date_time_new_now_local();
  GhMessage *const all[] = { m0, m1, m2, m3, m4, m5 };
  for (guint i = 0; i < G_N_ELEMENTS(all); i++) {
    GtkWidget *item = item_for(f->view, all[i]);
    g_assert_cmpint(gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(item)), ==,
                    GTK_ACCESSIBLE_ROLE_LIST_ITEM);
    g_autofree gchar *label = gh_message_row_compose_summary(all[i], now);
    gtk_test_accessible_assert_property(GTK_ACCESSIBLE(item), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                        label);
  }
  g_autofree gchar *theirs = gh_message_row_compose_summary(m0, now);
  g_assert_true(g_str_has_prefix(theirs, "npub1"));
  g_assert_nonnull(strstr(theirs, ", Yesterday "));
  g_assert_true(g_str_has_suffix(theirs, ": hi there"));
  g_autofree gchar *mine = gh_message_row_compose_summary(m3, now);
  g_assert_true(g_str_has_prefix(mine, "You, "));
  g_assert_true(g_str_has_suffix(mine, ": second day. Sent."));
  (void)m5;
}

static void
test_multi_party_senders(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 t = noon_today();
  const guint to_ac[] = { 1, 3, 0 }, to_ab[] = { 1, 2, 0 }, to_bc[] = { 2, 3, 0 };
  GhMessage *b0 = add_to(f->store, 2, to_ac, t, "Saturday?", "Weekend Hike");
  GhMessage *b1 = add_to(f->store, 2, to_ac, t + 60, "Weather looks good", NULL);
  GhMessage *c0 = add_to(f->store, 3, to_ab, t + 120, "I'm in", NULL);
  GhMessage *a0 = add_to(f->store, 1, to_bc, t + 180, "Me too", NULL);
  GhConversation *room = room_of(f->store, b0);
  g_assert_true(room_of(f->store, a0) == room);
  gh_conversation_mark_read(room);
  show(f, room, 700, 600);

  /* The first message of each run from someone else carries their name. */
  static const gboolean names[] = { TRUE, FALSE, TRUE, FALSE };
  for (guint i = 0; i < 4; i++)
    g_assert_cmpint(gh_timeline_item_get_show_sender(timeline_item(f->view, i)), ==, names[i]);
  g_autofree gchar *b_name = gh_message_row_display_name(hex[2]);
  g_autofree gchar *c_name = gh_message_row_display_name(hex[3]);
  g_assert_true(g_str_has_prefix(b_name, "npub1"));
  g_assert_nonnull(strstr(b_name, "…"));
  GhMessageRow *row = row_for(f->view, b0);
  g_assert_true(shown(row_child(row, "sender_label")));
  g_assert_cmpstr(text_of(row_child(row, "sender_label")), ==, b_name);
  g_assert_false(shown(row_child(row_for(f->view, b1), "sender_label")));
  row = row_for(f->view, c0);
  g_assert_true(shown(row_child(row, "sender_label")));
  g_assert_cmpstr(text_of(row_child(row, "sender_label")), ==, c_name);
  g_assert_false(shown(row_child(row_for(f->view, a0), "sender_label")));
}

/* ---- delivery indicator (UX-5) ------------------------------------------------------- */

static GhDeliveryReport *
fixture_report(GhMessage *message, gpointer data)
{
  (void)message;
  (void)data;
  GhDeliveryReport *report = gh_delivery_report_new();
  gh_delivery_report_add(report, hex[2], "wss://relay.one.example", TRUE,
                         "Accepted by this relay.");
  gh_delivery_report_add(report, hex[2], "wss://relay.two.example/inbox", FALSE,
                         "This relay blocked it.");
  gh_delivery_report_add(report, NULL, "wss://inbox.self.example", FALSE,
                         "Couldn't reach this relay.");
  report->next_attempt_at = now_seconds() + 600;
  report->self_copy_missing = TRUE;
  report->detail = g_strdup("Accepted for 0 of 1 recipients.");
  return report;
}

static gboolean
popover_mapped(gpointer data)
{
  return gtk_widget_get_mapped(GTK_WIDGET(data));
}

static gboolean
popover_unmapped(gpointer data)
{
  return !gtk_widget_get_mapped(GTK_WIDGET(data));
}

static void
test_delivery_indicator(Fixture *f, gconstpointer data)
{
  (void)data;
  /* UX-5 on the copy itself: every status but NONE has an icon, a label and a
   * description, and nothing claims delivery or reading. */
  g_autoptr(GRegex) claims = g_regex_new("\\b(delivered|read|seen)\\b", G_REGEX_CASELESS, 0,
                                         NULL);
  GEnumClass *statuses = g_type_class_ref(GH_TYPE_MESSAGE_STATUS);
  g_assert_null(g_enum_get_value_by_nick(statuses, "delivered"));
  g_assert_null(g_enum_get_value_by_nick(statuses, "read"));
  for (guint i = 0; i < statuses->n_values; i++) {
    GhMessageStatus status = statuses->values[i].value;
    if (status == GH_MESSAGE_STATUS_NONE) {
      g_assert_null(gh_message_status_get_label(status));
      g_assert_null(gh_delivery_indicator_status_text(status));
      continue;
    }
    const gchar *label = gh_message_status_get_label(status);
    const gchar *description = gh_message_status_get_accessible_description(status);
    g_assert_true(label && *label && description && *description);
    g_assert_true(gh_message_status_get_icon_name(status) != NULL);
    g_assert_false(g_regex_match(claims, label, 0, NULL));
    g_assert_false(g_regex_match(claims, description, 0, NULL));
    /* nostrc-lff5: a room's description never speaks of one recipient. */
    const gchar *room = gh_message_status_get_accessible_description_for(status, 3);
    g_assert_true(room && *room);
    g_assert_false(g_regex_match(claims, room, 0, NULL));
    g_assert_null(strstr(room, "The recipient"));
    g_assert_null(strstr(room, "the recipient's"));
    g_assert_cmpstr(gh_message_status_get_accessible_description_for(status, 1), ==, description);
  }
  g_assert_cmpstr(gh_message_status_get_accessible_description_for(
                    GH_MESSAGE_STATUS_CANNOT_SEND_NO_INBOX, 2), ==,
                  "Can't send. No one in this conversation has set up private messaging yet.");

  gint64 t = noon_today();
  GhMessage *theirs = add_dm(f->store, 2, 1, t, "hello");
  GhMessage *mine = add_dm(f->store, 1, 2, t + 600, "hi back");
  GhConversation *conversation = room_of(f->store, mine);
  gh_conversation_mark_read(conversation);
  show(f, conversation, 700, 600);
  GhDeliveryIndicator *their_indicator = row_child(row_for(f->view, theirs), "delivery");
  GhMessageRow *row = row_for(f->view, mine);
  GhDeliveryIndicator *indicator = row_child(row, "delivery");
  GtkWidget *retry = row_child(row, "retry_button");
  /* Incoming, and own with no outbox record (NONE): no indicator. */
  g_assert_false(shown(their_indicator));
  g_assert_false(shown(indicator));

  GtkWidget *item = item_for(f->view, mine);
  for (guint i = 0; i < statuses->n_values; i++) {
    GhMessageStatus status = statuses->values[i].value;
    if (status == GH_MESSAGE_STATUS_NONE)
      continue;
    gh_message_set_status(mine, status);
    g_assert_cmpint(gh_delivery_indicator_get_status(indicator), ==, status);
    g_assert_true(shown(indicator));
    const char *icon = gtk_image_get_icon_name(indicator_child(indicator, "status_icon"));
    g_assert_cmpstr(icon, ==, gh_message_status_get_icon_name(status));
    GtkWidget *status_label = indicator_child(indicator, "status_label");
    g_assert_cmpint(shown(status_label), ==, status != GH_MESSAGE_STATUS_SENT);
    if (status != GH_MESSAGE_STATUS_SENT)
      g_assert_cmpstr(text_of(status_label), ==, gh_message_status_get_label(status));
    gtk_test_accessible_assert_property(GTK_ACCESSIBLE(indicator_child(indicator, "button")),
                                        GTK_ACCESSIBLE_PROPERTY_LABEL,
                                        gh_message_status_get_label(status));
    g_assert_cmpint(shown(retry), ==, status == GH_MESSAGE_STATUS_NOT_SENT ||
                                      status == GH_MESSAGE_STATUS_PARTIALLY_SENT);
    g_autoptr(GDateTime) now = g_date_time_new_now_local();
    g_autofree gchar *label = gh_message_row_compose_summary(mine, now);
    gtk_test_accessible_assert_property(GTK_ACCESSIBLE(item), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                        label);
    g_assert_nonnull(strstr(label, gh_message_status_get_label(status)));
  }
  g_type_class_unref(statuses);

  /* "Not sent": an assertive announcement, and Try Again asks for a retry
   * (the outbox's to do) with this message; the button is focusable. */
  gh_message_set_status(mine, GH_MESSAGE_STATUS_SENDING);
  guint assertive = gh_conversation_view_get_announcements(
    f->view, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH);
  guint step = announced_if_active(f);
  gh_message_set_status(mine, GH_MESSAGE_STATUS_NOT_SENT);
  g_assert_cmpuint(gh_conversation_view_get_announcements(
                     f->view, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH), ==, assertive + step);
  if (step)
    g_assert_cmpstr(gh_conversation_view_get_last_announcement(f->view), ==, "Message not sent");
  gh_message_set_status(mine, GH_MESSAGE_STATUS_CANNOT_SEND_NO_INBOX);
  g_assert_cmpuint(gh_conversation_view_get_announcements(
                     f->view, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_HIGH), ==, assertive + 2 * step);
  if (step)
    g_assert_cmpstr(gh_conversation_view_get_last_announcement(f->view), ==,
                    gh_message_status_get_accessible_description(
                      GH_MESSAGE_STATUS_CANNOT_SEND_NO_INBOX));
  gh_message_set_status(mine, GH_MESSAGE_STATUS_NOT_SENT);
  g_assert_true(shown(retry));
  g_assert_true(gtk_widget_get_focusable(retry));
  click(retry);
  g_assert_cmpuint(f->retries, ==, 1);
  g_assert_true(f->retried == mine);
  g_assert_true(g_str_has_suffix(text_of(indicator_child(indicator, "status_label")), "Not sent"));
  g_assert_true(gtk_widget_has_css_class(indicator_child(indicator, "status_label"), "error"));

  /* Details with nothing known: said so, plus what acceptance means. */
  /* No row builds its details popover until they are opened. */
  g_assert_null(gtk_menu_button_get_popover(indicator_child(indicator, "button")));
  g_assert_null(gtk_menu_button_get_popover(indicator_child(their_indicator, "button")));
  gh_delivery_indicator_show_details(indicator);
  GtkWidget *details = indicator_child(indicator, "details");
  spin_until(popover_mapped, details);
  g_assert_cmpstr(text_of(indicator_child(indicator, "details_title")), ==, "Not sent");
  g_assert_cmpstr(text_of(indicator_child(indicator, "details_summary")), ==,
                  gh_message_status_get_accessible_description(GH_MESSAGE_STATUS_NOT_SENT));
  g_assert_true(shown(indicator_child(indicator, "details_unavailable")));
  g_assert_false(shown(indicator_child(indicator, "relay_list")));
  g_assert_nonnull(strstr(text_of(indicator_child(indicator, "details_honesty")),
                          "can't tell when anyone receives or reads it"));
  gh_delivery_indicator_hide_details(indicator);
  spin_until(popover_unmapped, details);
  /* A fresh popup surface for the next opening: GTK 4.22's macOS backend
   * thaws a re-shown popup surface it never froze again (a critical). */
  gtk_widget_unrealize(details);

  /* Details from the outbox: each receiver's relays and what each said. */
  gh_conversation_view_set_delivery_report_func(f->view, fixture_report, NULL, NULL);
  gh_delivery_indicator_show_details(indicator);
  spin_until(popover_mapped, details);
  GtkWidget *relays = indicator_child(indicator, "relay_list");
  g_assert_true(shown(relays));
  g_assert_false(shown(indicator_child(indicator, "details_unavailable")));
  static const char *hosts[] = { "relay.one.example", "relay.two.example", "inbox.self.example" };
  static const char *outcomes[] = { "Accepted by this relay.", "This relay blocked it.",
                                    "Couldn't reach this relay." };
  g_autofree gchar *b_name = gh_message_row_display_name(hex[2]);
  g_autofree gchar *b_header = g_strdup_printf("%s · 1 of 2 relays accepted", b_name);
  const char *headers[] = { b_header, NULL, "Your other devices · 0 of 1 relay accepted" };
  guint n = 0;
  for (GtkWidget *c = gtk_widget_get_first_child(relays); c; c = gtk_widget_get_next_sibling(c)) {
    if (!ADW_IS_ACTION_ROW(c))
      continue;
    g_assert_cmpuint(n, <, 3);
    g_assert_cmpstr(adw_preferences_row_get_title(ADW_PREFERENCES_ROW(c)), ==, hosts[n]);
    g_assert_cmpstr(adw_action_row_get_subtitle(ADW_ACTION_ROW(c)), ==, outcomes[n]);
    g_assert_false(adw_preferences_row_get_use_markup(ADW_PREFERENCES_ROW(c)));
    GtkWidget *header = gtk_list_box_row_get_header(GTK_LIST_BOX_ROW(c));
    if (headers[n])
      g_assert_cmpstr(text_of(header), ==, headers[n]);
    else
      g_assert_null(header);
    n++;
  }
  g_assert_cmpuint(n, ==, 3);
  /* The outbox's own sentence replaces the generic description. */
  g_assert_cmpstr(text_of(indicator_child(indicator, "details_summary")), ==,
                  "Accepted for 0 of 1 recipients.");
  g_assert_true(shown(indicator_child(indicator, "details_note")));
  g_assert_cmpstr(text_of(indicator_child(indicator, "details_note")), ==,
                  gh_message_status_get_self_copy_note());
  g_assert_true(shown(indicator_child(indicator, "details_retry")));
  g_assert_true(g_str_has_prefix(text_of(indicator_child(indicator, "details_retry")),
                                 "Groundhog will try again at "));
  gh_delivery_indicator_hide_details(indicator);
  spin_until(popover_unmapped, details);
}

/* ---- G21: a kind-15 file message (PT-2/AT-7 render side) ------------------------------ */

/* Until G22's card, a file message reads "Photo" or "File": its Blossom URL is
 * neither shown as a link nor a preview candidate, and nothing is fetched or
 * decoded, even with link previews on. */
static void
test_file_message(Fixture *f, gconstpointer data)
{
  (void)data;
  gh_conversation_view_set_link_preview_fetcher(f->view, fake_fetch, fake_finish, f, NULL);
  g_settings_set_boolean(f->settings, "link-previews", TRUE);
  GhNip17File file = { 0 };
  file.url = (gchar *)"https://blossom.example.com/7d865e959b2466918c9863afca942d0fb89d7c9ac0c99bafc3749504ded97730";
  file.file_type = (gchar *)"image/jpeg";
  file.nonce_size = GH_NIP17_FILE_NONCE_SIZE;
  g_strlcpy(file.x, "7d865e959b2466918c9863afca942d0fb89d7c9ac0c99bafc3749504ded97730",
            sizeof file.x);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *json = gh_nip17_file_rumor_new(hex[2], hex[1], &file, noon_today(), 0, NULL,
                                                   &error);
  g_assert_no_error(error);
  g_autoptr(GhMessage) m = gh_message_new_from_rumor(hex[1], json, &error);
  g_assert_no_error(error);
  g_assert_cmpint(gh_conversation_store_add_message(f->store, m, &error), ==,
                  GH_CONVERSATION_ADD_NEW);
  GhConversation *conversation = room_of(f->store, m);
  gh_conversation_mark_read(conversation);
  show(f, conversation, 700, 600);
  GhMessageRow *row = row_for(f->view, m);
  GtkLabel *body = row_child(row, "body_label");
  g_assert_cmpstr(gtk_label_get_text(body), ==, "Photo");
  g_assert_null(strstr(gtk_label_get_label(body), "href"));
  g_assert_null(strstr(gtk_label_get_label(body), "blossom.example.com"));
  g_assert_false(shown(row_child(row, "preview_box")));
  g_assert_cmpuint(f->fetches, ==, 0);
  g_assert_cmpuint(decoded_pictures(GTK_WIDGET(f->view)), ==, 0);
  /* G22: the card says what the file is in place of the body; with no
   * attachment service in this window it offers no Download. */
  g_assert_false(shown(GTK_WIDGET(body)));
  g_assert_true(shown(row_child(row, "attachment_slot")));
  GhAttachmentCard *card = row_child(row, "attachment_card");
  g_assert_nonnull(strstr(gh_attachment_card_get_summary(card), "Photo"));
  g_assert_null(gh_attachment_card_get_transfer(card));
  g_settings_reset(f->settings, "link-previews");
}

/* ---- links and previews (PT-2 render side, PT-3, D13) ---------------------------------- */

static void
test_markdown_copy_identity(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(),
                              "**Hello** [site](https://example.com/x)");
  GhConversation *conversation = room_of(f->store, message);
  show(f, conversation, 700, 600);
  GhMessageRow *row = row_for(f->view, message);
  GtkLabel *body = row_child(row, "body_label");
  g_assert_nonnull(strstr(gtk_label_get_label(body), "<b>Hello</b>"));
  g_assert_nonnull(strstr(gtk_label_get_text(body),
                          "site (https://example.com/x)"));
  g_assert_null(row_child(row, "copy_button"));
  copy_message(row);
  g_assert_cmpstr(f->copied, ==, gtk_label_get_text(body));
  g_free(f->copied);
  f->copied = NULL;
  g_autofree gchar *old_id = g_strdup(gh_message_get_rumor_id(message));
  gh_conversation_view_set_conversation(f->view, NULL);
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.copy-message", "s", old_id);
  g_assert_null(f->copied);
}

/* nostrc-8xfib.6: the shared GnNostrReferenceCard over a test resolver. */
#define REF_TEST_SK "7f7ff03d123792d6ac594bfa67bf6d0c0ab55b6b1fdb6249303fe861f1ccba9a"

static char *
signed_note(const char *content)
{
  NostrEvent *ev = nostr_event_new();
  nostr_event_set_kind(ev, 1);
  nostr_event_set_created_at(ev, 1700000000);
  nostr_event_set_content(ev, content);
  nostr_event_set_tags(ev, nostr_tags_new(0));
  g_assert_cmpint(nostr_event_sign(ev, REF_TEST_SK), ==, 0);
  char *json = nostr_event_serialize_compact(ev);
  nostr_event_free(ev);
  return json;
}

#define TEST_TYPE_RESOLVER (test_resolver_get_type())
G_DECLARE_FINAL_TYPE(TestResolver, test_resolver, TEST, RESOLVER, GObject)
struct _TestResolver {
  GObject parent_instance;
  gchar *local_json;
  guint fetches;
  GTask *pending;
};
static void test_resolver_iface_init(GnNostrReferenceResolverInterface *iface);
G_DEFINE_FINAL_TYPE_WITH_CODE(TestResolver, test_resolver, G_TYPE_OBJECT,
  G_IMPLEMENT_INTERFACE(GN_TYPE_NOSTR_REFERENCE_RESOLVER, test_resolver_iface_init))
static gchar *
test_resolver_lookup(GnNostrReferenceResolver *r, const GnNostrReference *reference)
{
  (void)reference;
  return g_strdup(TEST_RESOLVER(r)->local_json);
}
static gboolean
test_resolver_can_fetch(GnNostrReferenceResolver *r)
{
  (void)r;
  return TRUE;
}
static void
test_resolver_fetch_async(GnNostrReferenceResolver *r, const GnNostrReference *reference,
                          GCancellable *c, GAsyncReadyCallback cb, gpointer data)
{
  (void)reference;
  TestResolver *self = TEST_RESOLVER(r);
  self->fetches++;
  g_clear_object(&self->pending);
  self->pending = g_task_new(self, c, cb, data);
}
static gchar *
test_resolver_fetch_finish(GnNostrReferenceResolver *r, GAsyncResult *res, GError **error)
{
  (void)r;
  return g_task_propagate_pointer(G_TASK(res), error);
}
static void
test_resolver_iface_init(GnNostrReferenceResolverInterface *iface)
{
  iface->lookup_local = test_resolver_lookup;
  iface->can_fetch = test_resolver_can_fetch;
  iface->fetch_async = test_resolver_fetch_async;
  iface->fetch_finish = test_resolver_fetch_finish;
}
static void
test_resolver_finalize(GObject *o)
{
  g_free(TEST_RESOLVER(o)->local_json);
  g_clear_object(&TEST_RESOLVER(o)->pending);
  G_OBJECT_CLASS(test_resolver_parent_class)->finalize(o);
}
static void test_resolver_class_init(TestResolverClass *k) { G_OBJECT_CLASS(k)->finalize = test_resolver_finalize; }
static void test_resolver_init(TestResolver *self) { (void)self; }

static GtkWidget *
card_part(GhMessageRow *row, const char *name)
{
  GtkWidget *card = row_child(row, "reference_card");
  for (GtkWidget *c = gtk_widget_get_first_child(card); c; c = gtk_widget_get_next_sibling(c))
    if (g_strcmp0(gtk_widget_get_name(c), name) == 0) return c;
  g_error("no %s in the reference card", name);
}

static GnNostrReferenceCardState
card_state(GhMessageRow *row)
{
  return gn_nostr_reference_card_get_state(GN_NOSTR_REFERENCE_CARD(row_child(row, "reference_card")));
}

static void render_shot(Fixture *f, GtkPopover *popover, const gchar *name);

static void
record_public_original(GhConversationView *view G_GNUC_UNUSED,
                       const gchar *action, const gchar *uri G_GNUC_UNUSED,
                       const gchar *original, gpointer data)
{
  g_assert_cmpstr(action, ==, "repost");
  g_assert_nonnull(original);
  *(gchar **)data = g_strdup(original);
}

static void
test_reference_card(Fixture *f, gconstpointer data)
{
  (void)data;
  g_autofree char *original = signed_note("the original note");
  g_autoptr(GnNostrEventInfo) info = gn_nostr_event_parse(original, NULL);
  g_assert_nonnull(info);
  g_autofree gchar *uri = gn_nostr_reference_build_event(info->id, NULL, -1, NULL);
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), uri);
  g_autoptr(GnNostrReference) reference = gn_nostr_reference_parse(uri);
  g_assert_nonnull(reference);
  reference->kind = 1;
  g_autofree gchar *repost = gn_nostr_build_repost_template(reference, NULL);
  g_assert_nonnull(repost);
  GhMessage *repost_message = add_dm(f->store, 2, 1, noon_today() + 1, repost);
  g_assert_cmpstr(gh_message_get_content(repost_message), ==, repost);
  /* A repost body embedding the signed original. */
  g_autofree gchar *embedded = gn_nostr_build_repost_template(reference, original);
  GhMessage *embedded_message = add_dm(f->store, 2, 1, noon_today() + 2, embedded);
  GhConversation *conversation = room_of(f->store, message);
  show(f, conversation, 700, 600);

  GhMessageRow *row = row_for(f->view, message);
  const gchar *cached_uri = NULL;
  GnNostrReferenceCardRole role = GN_NOSTR_REFERENCE_CARD_ROLE_QUOTE;
  g_assert_nonnull(gh_conversation_view_get_reference_target(f->view, message, &cached_uri,
                                                             &role, NULL));
  g_assert_cmpstr(cached_uri, ==, uri);
  g_assert_cmpint(role, ==, GN_NOSTR_REFERENCE_CARD_ROLE_MENTION);
  g_assert_true(shown(row_child(row, "reference_box")));
  /* No resolver: an inert card (nostrc-1co3q): what it is, its address and
   * a muted note; nothing to find with, and none of the note's actions. */
  g_assert_cmpint(card_state(row), ==, GN_NOSTR_REFERENCE_CARD_INERT);
  g_assert_cmpstr(text_of(card_part(row, "reference-title")), ==, "Nostr note");
  g_assert_true(shown(card_part(row, "reference-address")));
  g_assert_true(g_str_has_prefix(text_of(card_part(row, "reference-address")), "note1"));
  g_assert_true(shown(card_part(row, "reference-status")));
  g_assert_cmpstr(text_of(card_part(row, "reference-status")), ==, "Not available on this device");
  g_assert_false(shown(card_part(row, "reference-find")));
  g_assert_false(shown(row_child(row, "reference_actions")));
  g_assert_false(gtk_widget_is_visible(row_child(row, "share_reference_button")));
  g_assert_false(shown(row_child(row, "public_actions")));

  GhMessageRow *repost_row = row_for(f->view, repost_message);
  g_assert_true(shown(row_child(repost_row, "reference_box")));
  /* nostrc-gofet.10: the icon-only and public actions have accessible text. */
  gtk_test_accessible_assert_property(GTK_ACCESSIBLE(row_child(repost_row, "reference_copy_button")),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL, "Copy Nostr address");
  for (guint i = 0; i < 2; i++) {
    const char *name = i ? "quote_reference_button" : "repost_reference_button";
    gtk_test_accessible_assert_property(GTK_ACCESSIBLE(row_child(repost_row, name)),
      GTK_ACCESSIBLE_PROPERTY_DESCRIPTION,
      "Opens a preview before anything is published publicly");
  }
  g_assert_cmpstr(text_of(card_part(repost_row, "reference-title")), ==, "Reposted Nostr note");
  /* The verified embedded original resolves without any resolver. */
  const gchar *verified = NULL;
  g_assert_nonnull(gh_conversation_view_get_reference_target(f->view, embedded_message, NULL,
                                                             &role, &verified));
  g_assert_cmpint(role, ==, GN_NOSTR_REFERENCE_CARD_ROLE_REPOST);
  g_assert_cmpstr(verified, ==, original);
  GhMessageRow *embedded_row = row_for(f->view, embedded_message);
  g_assert_cmpint(card_state(embedded_row), ==, GN_NOSTR_REFERENCE_CARD_RESOLVED);
  g_assert_cmpstr(text_of(card_part(embedded_row, "reference-content")), ==, "the original note");
  g_assert_true(shown(row_child(embedded_row, "reference_actions")));
  g_assert_true(shown(row_child(embedded_row, "share_reference_button")));
  g_assert_true(shown(row_child(embedded_row, "public_actions")));
  g_autofree gchar *acted_original = NULL;
  gulong handler = g_signal_connect(f->view, "public-reference-action",
                                    G_CALLBACK(record_public_original), &acted_original);
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.repost-reference",
    "s", gh_message_get_rumor_id(embedded_message)));
  g_assert_cmpstr(acted_original, ==, original);
  g_signal_handler_disconnect(f->view, handler);

  /* nostrc-boq9.5, nostrc-1co3q: the card is a repost's bubble's content,
   * which never shows its NIP-18 JSON: resolved, or saying it isn't
   * available. A mention's card sits under its bubble. */
  g_assert_false(shown(row_child(embedded_row, "body_label")));
  g_assert_true(gtk_widget_is_ancestor(row_child(embedded_row, "reference_box"),
                                       row_child(embedded_row, "bubble")));
  g_assert_false(gtk_widget_has_css_class(row_child(embedded_row, "reference_box"), "card"));
  g_assert_false(gtk_widget_is_ancestor(row_child(row, "reference_box"), row_child(row, "bubble")));
  g_assert_true(gtk_widget_has_css_class(row_child(row, "reference_box"), "card"));
  g_assert_null(strchr(text_of(row_child(embedded_row, "body_label")), '{'));
  g_assert_cmpint(card_state(repost_row), ==, GN_NOSTR_REFERENCE_CARD_INERT);
  g_assert_false(shown(row_child(repost_row, "body_label")));
  g_assert_true(gtk_widget_is_ancestor(row_child(repost_row, "reference_box"),
                                       row_child(repost_row, "bubble")));
  g_assert_cmpstr(text_of(card_part(repost_row, "reference-status")), ==,
                  "Not available on this device");
  /* A mention keeps its text. */
  g_assert_true(shown(row_child(row, "body_label")));
  g_assert_cmpstr(text_of(row_child(row, "body_label")), ==, uri);
  render_shot(f, NULL, "reference-inert");

  /* A resolver that can fetch offers Find on Relays; binding never fetches. */
  g_autoptr(TestResolver) resolver = g_object_new(TEST_TYPE_RESOLVER, NULL);
  gh_conversation_view_set_reference_resolver(f->view, GN_NOSTR_REFERENCE_RESOLVER(resolver));
  drain_idle();
  row = row_for(f->view, message);
  g_assert_true(shown(card_part(row, "reference-find")));
  g_assert_false(shown(card_part(row, "reference-status")));
  g_assert_false(shown(row_child(row, "reference_actions")));
  g_assert_cmpuint(resolver->fetches, ==, 0);
  render_shot(f, NULL, "reference-findable");
  g_signal_emit_by_name(card_part(row, "reference-find"), "clicked");
  g_assert_cmpuint(resolver->fetches, ==, 1);
  g_assert_cmpint(card_state(row), ==, GN_NOSTR_REFERENCE_CARD_FETCHING);
  /* The application caches what it found, then answers. */
  resolver->local_json = g_strdup(original);
  gh_conversation_view_references_changed(f->view);
  g_assert_cmpint(card_state(row), ==, GN_NOSTR_REFERENCE_CARD_FETCHING);
  g_autoptr(GTask) pending = g_steal_pointer(&resolver->pending);
  g_task_return_pointer(pending, g_strdup(original), g_free);
  drain_idle();
  g_assert_cmpint(card_state(row), ==, GN_NOSTR_REFERENCE_CARD_RESOLVED);
  g_assert_true(shown(row_child(row, "reference_actions")));
  g_assert_true(shown(row_child(row, "share_reference_button")));
  g_assert_true(shown(row_child(row, "public_actions")));
  g_assert_false(shown(card_part(row, "reference-address")));
  render_shot(f, NULL, "reference-resolved");
  /* The plain repost resolves from the cache too; its line goes. */
  repost_row = row_for(f->view, repost_message);
  g_assert_cmpint(card_state(repost_row), ==, GN_NOSTR_REFERENCE_CARD_RESOLVED);
  g_assert_false(shown(row_child(repost_row, "body_label")));
  g_assert_true(shown(row_child(row, "body_label")));
  /* Without the cache it is unresolved again; the card says so. */
  gh_conversation_view_set_reference_resolver(f->view, NULL);
  drain_idle();
  repost_row = row_for(f->view, repost_message);
  g_assert_cmpint(card_state(repost_row), ==, GN_NOSTR_REFERENCE_CARD_INERT);
  g_assert_false(shown(row_child(repost_row, "body_label")));
  g_assert_false(shown(row_child(repost_row, "reference_actions")));
  gh_conversation_view_set_reference_resolver(f->view, GN_NOSTR_REFERENCE_RESOLVER(resolver));
  drain_idle();
  g_assert_cmpuint(resolver->fetches, ==, 1);
  g_assert_cmpuint(f->fetches, ==, 0);
  gh_conversation_view_set_reference_resolver(f->view, NULL);
}

static void save_png_path(GtkWidget *window, GtkWidget *popover, const char *path);

/* Opt-in evidence (GROUNDHOG_MESSAGE_RENDER_SHOTS=<prefix>): the window,
 * with @popover where it sits, as <prefix>-<name>.png. */
static void
render_shot(Fixture *f, GtkPopover *popover, const gchar *name)
{
  const gchar *prefix = g_getenv("GROUNDHOG_MESSAGE_RENDER_SHOTS");
  if (!prefix)
    return;
  drain_idle();
  gtk_test_widget_wait_for_draw(GTK_WIDGET(f->window));
  g_autofree gchar *path = g_strdup_printf("%s-%s.png", prefix, name);
  save_png_path(GTK_WIDGET(f->window), popover ? GTK_WIDGET(popover) : NULL, path);
}

/* nostrc-tv98u: a NIP-18 quote shared into a chat shows the card and its
 * own text, never its JSON: rendered, before it is rendered, and in a row
 * with no view; Copy Message copies that text and the note's address, and
 * a repost's copies the address. */
static void
test_quote_body(Fixture *f, gconstpointer data)
{
  (void)data;
  g_autofree char *original = signed_note("the original note");
  g_autoptr(GnNostrEventInfo) info = gn_nostr_event_parse(original, NULL);
  g_autofree gchar *uri = gn_nostr_reference_build_event(info->id, NULL, -1, NULL);
  g_autoptr(GnNostrReference) reference = gn_nostr_reference_parse(uri);
  reference->kind = 1;
  g_autofree gchar *quote = gn_nostr_build_quote_template(reference, "Worth **reading**");
  g_assert_nonnull(quote);
  gint64 t = noon_today();
  GhMessage *quote_message = add_dm(f->store, 2, 1, t, quote);
  g_assert_cmpstr(gh_message_get_content(quote_message), ==, quote);
  /* Longer than the bind-time budget: rendered off the main thread. */
  GString *long_text = g_string_new(NULL);
  while (long_text->len < 6000)
    g_string_append(long_text, "A long comment on the note. ");
  g_autofree gchar *long_quote = gn_nostr_build_quote_template(reference, long_text->str);
  GhMessage *long_message = add_dm(f->store, 2, 1, t + 1, long_quote);
  g_autofree gchar *repost = gn_nostr_build_repost_template(reference, original);
  GhMessage *repost_message = add_dm(f->store, 2, 1, t + 2, repost);
  GhConversation *conversation = room_of(f->store, quote_message);
  gh_conversation_accept(conversation);

  /* Before any view renders it: the row alone shows the quote's text. */
  GhMessageRow *lone = GH_MESSAGE_ROW(g_object_ref_sink(gh_message_row_new()));
  gh_message_row_set_message(lone, quote_message);
  /* The card shows the quoted note: its reference leaves the text. */
  g_assert_cmpstr(text_of(row_child(lone, "body_label")), ==, "Worth **reading**");
  g_assert_nonnull(strstr(gh_message_row_get_summary(lone), ": Worth **reading**"));
  gh_message_row_set_message(lone, repost_message);
  g_assert_null(strchr(text_of(row_child(lone, "body_label")), '{'));
  g_assert_nonnull(strstr(gh_message_row_get_summary(lone), ": Reposted Nostr note"));
  g_object_unref(lone);

  show(f, conversation, 700, 600);
  GhMessageRow *row = row_for(f->view, quote_message);
  const gchar *cached_uri = NULL;
  GnNostrReferenceCardRole role = GN_NOSTR_REFERENCE_CARD_ROLE_MENTION;
  g_assert_nonnull(gh_conversation_view_get_reference_target(f->view, quote_message, &cached_uri,
                                                             &role, NULL));
  g_assert_cmpint(role, ==, GN_NOSTR_REFERENCE_CARD_ROLE_QUOTE);
  g_assert_true(g_str_has_prefix(cached_uri, "nostr:"));
  g_assert_true(shown(row_child(row, "reference_box")));
  g_assert_true(shown(row_child(row, "body_label")));
  g_assert_cmpstr(text_of(row_child(row, "body_label")), ==, "Worth reading");
  g_assert_nonnull(strstr(gtk_label_get_label(GTK_LABEL(row_child(row, "body_label"))),
                          "<b>reading</b>"));
  /* Its text names the note (NIP-18): copied as it is, the reference too. */
  char *content = NULL;
  g_assert_cmpint(nostr_json_get_string(quote, "content", &content), ==, 0);
  g_assert_true(g_str_has_prefix(content, "Worth **reading**\n\nnostr:"));
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.copy-message", "s",
                             gh_message_get_rumor_id(quote_message));
  g_assert_cmpstr(f->copied, ==, content);
  free(content);
  g_clear_pointer(&f->copied, g_free);
  /* A quote whose text does not name the note gets the note's address. */
  g_autofree gchar *bare = g_strdup_printf(
    "{\"kind\":1,\"content\":\"Bare words\",\"tags\":[[\"q\",\"%s\",\"\"]]}", info->id);
  g_autofree gchar *copy = gn_nostr_shared_note_dup_copy_text(bare);
  g_autofree gchar *expected = g_strconcat("Bare words\n", cached_uri, NULL);
  g_assert_cmpstr(copy, ==, expected);
  g_autofree gchar *plain = gn_nostr_shared_note_dup_copy_text("just {text}");
  g_assert_cmpstr(plain, ==, "just {text}");
  render_shot(f, NULL, "quote");

  /* The long one: its text from the first bind, rendered or not. */
  GhMessageRow *long_row = row_for(f->view, long_message);
  g_assert_null(strchr(text_of(row_child(long_row, "body_label")), '{'));
  g_assert_true(g_str_has_prefix(text_of(row_child(long_row, "body_label")), "A long comment"));
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.copy-message", "s",
                             gh_message_get_rumor_id(long_message));
  g_assert_true(g_str_has_prefix(f->copied, "A long comment"));
  g_assert_nonnull(strstr(f->copied, "\n\nnostr:nevent1"));
  g_assert_null(strchr(f->copied, '{'));
  g_clear_pointer(&f->copied, g_free);

  /* A repost copies the shared note's address (with its verified author). */
  const gchar *repost_uri = NULL;
  g_assert_true(gh_conversation_view_get_reference(f->view, repost_message, &repost_uri));
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.copy-message", "s",
                             gh_message_get_rumor_id(repost_message));
  g_assert_cmpstr(f->copied, ==, repost_uri);
  g_clear_pointer(&f->copied, g_free);
  g_string_free(long_text, TRUE);
}

static void
test_share_reference(Fixture *f, gconstpointer data)
{
  (void)data;
  const gchar *uri = "nostr:note1zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zygsglnzgl";
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), uri);
  GhConversation *conversation = room_of(f->store, message);
  GhWindow *window = gh_window_new(NULL);
  gh_conversation_list_attach(window, f->store, NULL);
  GhContentPage *content = gh_window_get_content(window);
  GhConversationView *view = GH_CONVERSATION_VIEW(gh_content_page_get_view(content));
  GhComposer *composer = gh_content_page_get_composer(content);
  g_assert_true(GH_IS_CONVERSATION_VIEW(view));
  gh_conversation_view_set_conversation(view, conversation);
  gh_composer_set_text(composer, "hello");
  gtk_widget_activate_action(GTK_WIDGET(view), "conversation.share-reference", "s",
                             gh_message_get_rumor_id(message));
  GtkTextBuffer *buffer = gtk_text_view_get_buffer(gh_composer_get_text_view(composer));
  GtkTextIter start, end;
  gtk_text_buffer_get_bounds(buffer, &start, &end);
  g_autofree gchar *draft = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
  g_autofree gchar *expected = g_strdup_printf("hello %s", uri);
  g_assert_cmpstr(draft, ==, expected);
  g_assert_true(GH_IS_CONVERSATION_VIEW(view));
  gh_conversation_view_set_conversation(view, NULL);
  gtk_widget_activate_action(GTK_WIDGET(view), "conversation.share-reference", "s",
                             gh_message_get_rumor_id(message));
  gtk_text_buffer_get_bounds(buffer, &start, &end);
  g_autofree gchar *unchanged = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
  g_assert_cmpstr(unchanged, ==, expected);
  gtk_window_destroy(GTK_WINDOW(window));
}

/* On screen: libadwaita 1.5 ignores a close before the dialog is mapped. */
static gboolean
dialog_presented(gpointer dialog)
{
  return gtk_widget_get_root(GTK_WIDGET(dialog)) != NULL &&
         gtk_widget_get_mapped(GTK_WIDGET(dialog));
}

/* Asks again until the dialog has left the window: libadwaita 1.5 drops a
 * close that comes too soon after presenting. */
static gboolean
dialog_gone(gpointer dialog)
{
  if (gtk_widget_get_root(GTK_WIDGET(dialog)) == NULL)
    return TRUE;
  adw_dialog_force_close(ADW_DIALOG(dialog));
  return FALSE;
}

static void
close_dialog(AdwDialog *dialog)
{
  spin_until(dialog_gone, dialog);
}

static void
test_links(Fixture *f, gconstpointer data)
{
  (void)data;
  gh_conversation_view_set_link_preview_fetcher(f->view, fake_fetch, fake_finish, f, NULL);
  g_autofree gchar *text = g_strdup_printf(
    "Photo https://img.example/cat.png, page https://example.com/a, me %s, "
    "and javascript:alert(1) data:text/html,x file:///etc/passwd", nprofile);
  GhMessage *m = add_dm(f->store, 2, 1, noon_today(), text);
  GhConversation *conversation = room_of(f->store, m);
  gh_conversation_mark_read(conversation);
  gh_conversation_accept(conversation);
  show(f, conversation, 700, 600);
  GhMessageRow *row = row_for(f->view, m);

  /* PT-2: rendering fetches nothing and decodes no image. */
  g_assert_cmpuint(f->fetches, ==, 0);
  g_assert_cmpuint(decoded_pictures(GTK_WIDGET(f->view)), ==, 0);
  g_assert_false(shown(row_child(row, "attachment_slot")));
  g_assert_true(shown(row_child(row, "preview_box")));

  /* PT-3: three links, each showing itself; the dangerous ones are text. */
  GtkLabel *body = row_child(row, "body_label");
  const char *markup = gtk_label_get_label(body);
  g_autoptr(GRegex) anchors = g_regex_new("<a href=", 0, 0, NULL);
  g_autoptr(GMatchInfo) match = NULL;
  guint count = 0;
  for (g_regex_match(anchors, markup, 0, &match); g_match_info_matches(match);
       g_match_info_next(match, NULL))
    count++;
  g_assert_cmpuint(count, ==, 3);
  g_assert_null(strstr(markup, "href=\"javascript"));
  g_assert_null(strstr(markup, "href=\"data"));
  g_assert_null(strstr(markup, "href=\"file"));

  /* A click on a plain https link goes through the policy (GTK's default,
   * which would open anything, never runs) and out through "open-uri". */
  gboolean handled = FALSE;
  g_signal_emit_by_name(body, "activate-link", "https://example.com/a", &handled);
  g_assert_true(handled);
  g_assert_cmpuint(f->opened, ==, 1);
  g_assert_cmpstr(f->opened_uri, ==, "https://example.com/a");

  /* http: confirmation first, showing the full address. */
  AdwAlertDialog *link_dialog = view_child(f->view, "link_dialog");
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.open-link", "s",
                                           "http://example.com/x"));
  g_assert_cmpuint(f->opened, ==, 1);
  spin_until(dialog_presented, link_dialog);
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(link_dialog), "http://example.com/x"));
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(link_dialog), "isn't secure"));
  g_signal_emit_by_name(link_dialog, "response", "link-open");
  g_assert_cmpuint(f->opened, ==, 2);
  g_assert_cmpstr(f->opened_uri, ==, "http://example.com/x");
  close_dialog(ADW_DIALOG(link_dialog));

  /* An IDN look-alike: confirmation shows punycode; cancelling opens nothing. */
  g_assert_true(gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.open-link", "s",
                                           "https://\xd0\xb0pple.com/login"));
  spin_until(dialog_presented, link_dialog);
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(link_dialog),
                          "https://xn--pple-43d.com/login"));
  g_signal_emit_by_name(link_dialog, "response", "link-cancel");
  g_assert_cmpuint(f->opened, ==, 2);
  close_dialog(ADW_DIALOG(link_dialog));

  /* In Tor mode a plain https link is confirmed as well: the browser does
   * not use Groundhog's Tor connection (W16 review #4). */
  g_settings_set_string(f->settings, "network-mode", "tor");
  g_signal_emit_by_name(body, "activate-link", "https://example.com/a", &handled);
  g_assert_true(handled);
  g_assert_cmpuint(f->opened, ==, 2);
  spin_until(dialog_presented, link_dialog);
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(link_dialog),
                          "doesn't use Groundhog's Tor connection"));
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(link_dialog), "https://example.com/a"));
  g_signal_emit_by_name(link_dialog, "response", "link-open");
  g_assert_cmpuint(f->opened, ==, 3);
  g_assert_cmpstr(f->opened_uri, ==, "https://example.com/a");
  close_dialog(ADW_DIALOG(link_dialog));
  g_settings_set_string(f->settings, "network-mode", "system");

  /* Refused outright: no dialog, nothing opened. */
  static const char *refused[] = { "javascript:alert(1)", "data:text/html,x",
                                   "file:///etc/passwd", "ftp://files.example/x" };
  for (guint i = 0; i < G_N_ELEMENTS(refused); i++) {
    g_assert_true(gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.open-link", "s",
                                             refused[i]));
    drain_idle();
    g_assert_false(dialog_presented(link_dialog));
  }
  g_assert_cmpuint(f->opened, ==, 3);

  /* A nostr: address is copied: never fetched, never handed to an app. */
  g_signal_emit_by_name(body, "activate-link", nprofile, &handled);
  g_assert_true(handled);
  g_assert_cmpstr(f->copied, ==, nprofile);
  g_assert_cmpuint(f->opened, ==, 3);
  g_assert_cmpuint(f->fetches, ==, 0);
}

static GhLinkPreviewState
preview_state(Fixture *f, GhMessage *message)
{
  return gh_conversation_view_get_link_preview(f->view, message, NULL, NULL);
}

static gboolean
not_loading(gpointer data)
{
  Fixture *f = data;
  return f->pending == NULL;
}

typedef struct {
  Fixture *f;
  GhMessage *message;
  GhLinkPreviewState state;
} StateWait;

static gboolean
state_is(gpointer data)
{
  StateWait *wait = data;
  return preview_state(wait->f, wait->message) == wait->state;
}

static void
test_link_previews(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 t = noon_today();
  GhMessage *news = add_dm(f->store, 2, 1, t, "read https://news.example/story please");
  GhMessage *plain = add_dm(f->store, 2, 1, t + 600, "only http://old.example here");
  GhMessage *second = add_dm(f->store, 2, 1, t + 1200, "and https://second.example/x");
  GhMessage *third = add_dm(f->store, 2, 1, t + 1800, "last https://third.example/y");
  GhConversation *conversation = room_of(f->store, news);
  gh_conversation_mark_read(conversation);
  gh_conversation_accept(conversation);
  show(f, conversation, 700, 700);
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  GtkCheckButton *dont_ask = view_child(f->view, "preview_dont_ask");
  g_assert_false(g_settings_get_boolean(f->settings, "link-previews"));

  /* No fetcher (this build): nothing is offered, and asking anyway neither
   * asks consent nor keeps any (W13b review, non-blocking #1). */
  GhMessageRow *row = row_for(f->view, news);
  GtkWidget *button = row_child(row, "preview_button");
  g_assert_null(button);
  g_assert_false(gh_conversation_view_get_previews_available(f->view));
  g_assert_false(shown(row_child(row, "preview_box")));
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.show-preview", "s",
                             gh_message_get_rumor_id(news));
  drain_idle();
  g_assert_false(dialog_presented(dialog));
  g_assert_cmpint(preview_state(f, news), ==, GH_LINK_PREVIEW_NONE);
  g_assert_false(g_settings_get_boolean(f->settings, "link-previews"));
  g_assert_cmpuint(f->fetches, ==, 0);

  /* With a fetcher: offered only for https, never loaded before asked. */
  gh_conversation_view_set_link_preview_fetcher(f->view, fake_fetch, fake_finish, f, NULL);
  g_assert_true(shown(row_child(row, "preview_box")));
  button = row_child(row, "preview_button");
  g_assert_true(shown(button));
  g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button)), ==, "Show Preview");
  g_assert_false(shown(row_child(row_for(f->view, plain), "preview_box")));
  g_assert_cmpint(preview_state(f, news), ==, GH_LINK_PREVIEW_NONE);

  /* D13: the tap asks first, naming the host and the network mode. */
  click(button);
  spin_until(dialog_presented, dialog);
  g_assert_cmpint(preview_state(f, news), ==, GH_LINK_PREVIEW_ASKING);
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(dialog), "news.example"));
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(dialog), "your IP address"));
  g_assert_true(shown(dont_ask));
  g_signal_emit_by_name(dialog, "response", "preview-cancel");
  close_dialog(ADW_DIALOG(dialog));
  g_assert_cmpint(preview_state(f, news), ==, GH_LINK_PREVIEW_NONE);
  g_assert_cmpuint(f->fetches, ==, 0);

  /* In Tor mode: "Don't ask again" turns the setting on. */
  g_settings_set_string(f->settings, "network-mode", "tor");
  row = row_for(f->view, second);
  button = row_child(row, "preview_button");
  click(button);
  spin_until(dialog_presented, dialog);
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(dialog), "second.example through Tor"));
  gtk_check_button_set_active(dont_ask, TRUE);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
  g_assert_true(g_settings_get_boolean(f->settings, "link-previews"));
  g_assert_cmpuint(f->fetches, ==, 1);
  g_assert_cmpstr(f->fetched_uri, ==, "https://second.example/x");
  g_assert_cmpint(preview_state(f, second), ==, GH_LINK_PREVIEW_LOADING);
  g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button)), ==, "Loading Preview…");
  g_assert_false(gtk_widget_get_sensitive(button));
  answer_fetch(f, "Second Story", "What happened next");
  StateWait loaded = { f, second, GH_LINK_PREVIEW_LOADED };
  spin_until(state_is, &loaded);
  GtkWidget *card = row_child(row, "og_card");
  g_assert_true(shown(card));
  g_assert_cmpstr(text_of(row_child(row, "og_title")), ==, "Second Story");
  g_assert_cmpstr(text_of(row_child(row, "og_description")), ==, "What happened next");
  g_assert_false(shown(button));

  /* Allowed now: a tap fetches without asking; a failure can be retried. */
  row = row_for(f->view, third);
  button = row_child(row, "preview_button");
  click(button);
  g_assert_false(dialog_presented(dialog));
  g_assert_cmpuint(f->fetches, ==, 2);
  answer_fetch(f, NULL, NULL);
  StateWait failed = { f, third, GH_LINK_PREVIEW_FAILED };
  spin_until(state_is, &failed);
  g_assert_cmpstr(text_of(row_child(row, "preview_text")), ==, "The preview couldn't be loaded.");
  g_assert_true(shown(button));
  g_assert_cmpstr(gtk_button_get_label(GTK_BUTTON(button)), ==, "Try Again");
  g_assert_true(gtk_widget_get_sensitive(button));
  spin_until(not_loading, f);
}

static void
test_sender_scoped_consent(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 t = noon_today();
  const guint to_ac[] = { 1, 3, 0 }, to_ab[] = { 1, 2, 0 };
  GhMessage *first = add_to(f->store, 2, to_ac, t,
                            "https://sender-two.example/one", "Weekend Hike");
  GhMessage *same_sender = add_to(f->store, 2, to_ac, t + 60,
                                  "https://sender-two.example/two", NULL);
  GhMessage *other_sender = add_to(f->store, 3, to_ab, t + 120,
                                   "https://sender-three.example/one", NULL);
  GhMessage *unasked = add_to(f->store, 2, to_ac, t + 240,
                              "https://sender-two.example/three", NULL);
  GhConversation *conversation = room_of(f->store, first);
  g_assert_true(room_of(f->store, other_sender) == conversation);
  gh_conversation_accept(conversation);
  show(f, conversation, 700, 700);
  gh_conversation_view_set_link_preview_fetcher(f->view, fake_fetch, fake_finish, f, NULL);
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  GtkCheckButton *dont_ask = view_child(f->view, "preview_dont_ask");

  click(row_child(row_for(f->view, first), "preview_button"));
  spin_until(dialog_presented, dialog);
  g_assert_cmpuint(f->fetches, ==, 0);
  gtk_check_button_set_active(dont_ask, TRUE);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
  g_assert_cmpuint(f->fetches, ==, 1);
  answer_fetch(f, "First", NULL);
  StateWait first_loaded = { f, first, GH_LINK_PREVIEW_LOADED };
  spin_until(state_is, &first_loaded);

  click(row_child(row_for(f->view, same_sender), "preview_button"));
  g_assert_false(dialog_presented(dialog));
  g_assert_cmpuint(f->fetches, ==, 2);
  answer_fetch(f, "Second", NULL);
  StateWait second_loaded = { f, same_sender, GH_LINK_PREVIEW_LOADED };
  spin_until(state_is, &second_loaded);

  /* A group member cannot inherit another member's permission. */
  click(row_child(row_for(f->view, other_sender), "preview_button"));
  spin_until(dialog_presented, dialog);
  g_assert_cmpuint(f->fetches, ==, 2);
  g_signal_emit_by_name(dialog, "response", "preview-cancel");
  close_dialog(ADW_DIALOG(dialog));

  /* A different conversation cannot inherit the first one's setting, even
   * though the global switch is now on. Returning keeps what was loaded
   * (owner report) but forgets "don't ask again": the sender's next link
   * asks afresh. */
  GhMessage *different = add_dm(f->store, 4, 1, t + 180,
                                "https://sender-four.example/one");
  GhConversation *different_room = room_of(f->store, different);
  gh_conversation_accept(different_room);
  gh_conversation_view_set_conversation(f->view, different_room);
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.show-preview", "s",
                             gh_message_get_rumor_id(different));
  spin_until(dialog_presented, dialog);
  g_assert_cmpuint(f->fetches, ==, 2);
  g_signal_emit_by_name(dialog, "response", "preview-cancel");
  close_dialog(ADW_DIALOG(dialog));
  gh_conversation_view_set_conversation(f->view, conversation);
  g_assert_cmpint(preview_state(f, same_sender), ==, GH_LINK_PREVIEW_LOADED);
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.show-preview", "s",
                             gh_message_get_rumor_id(unasked));
  spin_until(dialog_presented, dialog);
  g_assert_cmpuint(f->fetches, ==, 2);
  g_signal_emit_by_name(dialog, "response", "preview-cancel");
  close_dialog(ADW_DIALOG(dialog));
  g_settings_reset(f->settings, "link-previews");
}

typedef struct { GObject parent_instance; } TestPictureSource;
typedef struct { GObjectClass parent_class; } TestPictureSourceClass;
G_DEFINE_TYPE(TestPictureSource, test_picture_source, G_TYPE_OBJECT)
static void test_picture_source_class_init(TestPictureSourceClass *klass)
{
  g_signal_new("profile-changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0,
               NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
}
static void test_picture_source_init(TestPictureSource *self) { (void)self; }

/* Same local HTTP fixture as the attachment tests; the injected transport
 * changes only https to loopback http. Parsing, bounds, cancellation and the
 * real GhNetHttp request run normally. Production refuses private addresses. */
static void
web_local_get(gpointer data, const gchar *uri, gsize limit, GCancellable *cancel,
              GAsyncReadyCallback callback, gpointer user_data)
{
  g_assert_true(g_str_has_prefix(uri, "https://127.0.0.1:"));
  g_autofree gchar *local = g_strconcat("http://", uri + strlen("https://"), NULL);
  gh_net_http_get_accept_async(data, local, "*/*", limit, cancel, callback, user_data);
}
static GBytes *web_local_finish(gpointer data, GAsyncResult *result, GError **error)
{ return gh_net_http_get_finish(data, result, error); }
static gchar *web_picture_uri(const gchar *pubkey, gpointer data)
{
  /* Only the peer (key 2) has a picture; the account's own messages none. */
  if (g_strcmp0(pubkey, hex[2]) != 0)
    return NULL;
  return g_strdup(g_object_get_data(data, "picture"));
}
typedef struct { Fixture *f; GhMessage *message; GhWebKind kind; } WebWait;
static gboolean web_loaded(gpointer data)
{
  WebWait *wait = data;
  if (wait->kind == GH_WEB_PREVIEW)
    return preview_state(wait->f, wait->message) == GH_LINK_PREVIEW_LOADED;
  GhLinkPreviewState state;
  return gh_conversation_view_get_web_texture(wait->f->view, wait->message, wait->kind, &state) != NULL;
}
static gboolean web_held(gpointer data) { return blossom_fixture_held(data) > 0; }

static void
test_web_consent(Fixture *f, gconstpointer data)
{
  GhWebKind kind = GPOINTER_TO_UINT(data);
  const gchar *key = gh_web_content_setting(kind);
  g_settings_set_boolean(f->settings, key, FALSE);
  g_settings_set_string(f->settings, "network-mode", "none");
  BlossomFixture *server = blossom_fixture_new();
  g_autoptr(GBytes) body = NULL;
  if (kind == GH_WEB_PREVIEW) {
    const gchar *html = "<html><head><meta property='og:title' content='Local story'>"
      "<meta property='og:description' content='Only head text'>"
      "<meta property='og:image' content='https://127.0.0.1:1/not-fetched'></head>"
      "<body><img src='https://127.0.0.1:1/not-fetched'></body></html>";
    body = g_bytes_new(html, strlen(html));
  } else {
    guint8 pixel[] = { 255, 0, 0, 255 };
    g_autoptr(GBytes) pixels = g_bytes_new(pixel, sizeof pixel);
    g_autoptr(GdkTexture) texture = GDK_TEXTURE(gdk_memory_texture_new(1, 1, GDK_MEMORY_R8G8B8A8, pixels, 4));
    body = gdk_texture_save_to_png_bytes(texture);
  }
  g_autofree gchar *hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, body);
  blossom_fixture_put_blob(server, hash, body);
  g_autofree gchar *uri = g_strdup_printf("https://127.0.0.1:%u/%s%s", blossom_fixture_port(server), hash,
                                          kind == GH_WEB_IMAGE ? ".png" : "");
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), uri);
  GhConversation *conversation = room_of(f->store, message);
  show(f, conversation, 700, 700);
  g_autoptr(GhNetHttp) http = gh_net_http_new(f->settings);
  static const GhHttpTransport transport = { web_local_get, web_local_finish };
  gh_conversation_view_enable_web_content(f->view, &transport, http);
  g_autoptr(GObject) source = g_object_new(test_picture_source_get_type(), NULL);
  if (kind != GH_WEB_PICTURE)
    g_object_set_data_full(source, "picture", g_strdup(uri), g_free);
  gh_conversation_view_set_picture_source(f->view, web_picture_uri, source);
  g_autoptr(GhPreferencesDialog) prefs = g_object_ref_sink(gh_preferences_dialog_new(f->settings,
    GH_PREFERENCES_FEATURE_LINK_PREVIEWS | GH_PREFERENCES_FEATURE_REMOTE_IMAGES |
    GH_PREFERENCES_FEATURE_PROFILE_PICTURES));
  AdwSwitchRow *setting = ADW_SWITCH_ROW(gh_preferences_dialog_get_key_widget(prefs, key));
  g_assert_true(gtk_widget_get_sensitive(GTK_WIDGET(setting)));
  g_assert_false(adw_switch_row_get_active(setting));
  drain_idle();
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 0);
  const gchar *button_name = kind == GH_WEB_PREVIEW ? "preview_button"
    : kind == GH_WEB_IMAGE ? "image_button" : "picture_button";
  GtkWidget *button = row_child(row_for(f->view, message), button_name);
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  /* A Message Request offers no web action; even direct action activation
   * cannot trigger consent or traffic. Acceptance reveals the action. */
  g_assert_true(gh_conversation_get_is_request(conversation));
  g_assert_false(shown(kind == GH_WEB_PREVIEW
    ? row_child(row_for(f->view, message), "preview_box") : button));
  g_autofree gchar *request_id = g_strconcat(kind == GH_WEB_PREVIEW ? "" :
    kind == GH_WEB_IMAGE ? "image:" : "picture:", gh_message_get_rumor_id(message), NULL);
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.show-preview", "s", request_id);
  drain_idle();
  g_assert_false(dialog_presented(dialog));
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 0);
  gh_conversation_accept(conversation);
  if (kind == GH_WEB_PICTURE) {
    g_assert_false(shown(button));
    /* Kind-0 metadata can arrive after the row: expose the action then. */
    g_object_set_data_full(source, "picture", g_strdup(uri), g_free);
    g_signal_emit_by_name(source, "profile-changed", hex[2]);
  }
  button = row_child(row_for(f->view, message), button_name);
  g_assert_true(shown(button));
  click(button);
  spin_until(dialog_presented, dialog);
  g_assert_nonnull(strstr(adw_alert_dialog_get_body(dialog), "127.0.0.1"));
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 0);
  g_signal_emit_by_name(dialog, "response", "preview-cancel");
  close_dialog(ADW_DIALOG(dialog));
  drain_idle();
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 0);
  /* A global preference alone must never grant consent. */
  adw_switch_row_set_active(setting, TRUE);
  click(button);
  spin_until(dialog_presented, dialog);
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 0);
  gtk_check_button_set_active(view_child(f->view, "preview_dont_ask"), TRUE);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
  WebWait loaded = { f, message, kind };
  spin_until(web_loaded, &loaded);
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 1);
  if (kind == GH_WEB_PREVIEW) {
    const gchar *title = NULL;
    gh_conversation_view_get_link_preview(f->view, message, &title, NULL);
    g_assert_cmpstr(title, ==, "Local story");
    g_assert_cmpstr(gh_conversation_view_get_og_image_uri(f->view, message), ==,
                    "https://127.0.0.1:1/not-fetched");
    /* Metadata never fetches artwork; an explicit artwork action asks for
     * separate consent, and Cancel sends no second request. */
    GnOgPreviewCard *card = GN_OG_PREVIEW_CARD(
      row_child(row_for(f->view, message), "og_card"));
    g_assert_true(GN_IS_OG_PREVIEW_CARD(card));
    gn_og_preview_card_request_image(card);
    spin_until(dialog_presented, dialog);
    g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 1);
    g_signal_emit_by_name(dialog, "response", "preview-cancel");
    close_dialog(ADW_DIALOG(dialog));
  }
  /* Revocation clears results and consent. A pending request cannot restore
   * the old result after its callback arrives, even in the same room. */
  adw_switch_row_set_active(setting, FALSE);
  g_assert_false(web_loaded(&loaded));
  blossom_fixture_set_hold(server, TRUE);
  click(row_child(row_for(f->view, message), button_name));
  spin_until(dialog_presented, dialog);
  gtk_check_button_set_active(view_child(f->view, "preview_dont_ask"), TRUE);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
  spin_until(web_held, server);
  adw_switch_row_set_active(setting, FALSE);
  blossom_fixture_release_held(server);
  drain_idle();
  g_assert_false(web_loaded(&loaded));
  /* Returning to a room doesn't restore permission, even with the preference on. */
  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_set_conversation(f->view, conversation);
  adw_switch_row_set_active(setting, TRUE);
  g_autofree gchar *id = g_strconcat(kind == GH_WEB_PREVIEW ? "" : kind == GH_WEB_IMAGE ? "image:" : "picture:",
                                    gh_message_get_rumor_id(message), NULL);
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.show-preview", "s", id);
  spin_until(dialog_presented, dialog);
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 2);
  g_signal_emit_by_name(dialog, "response", "preview-cancel");
  close_dialog(ADW_DIALOG(dialog));
  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_enable_web_content(f->view, NULL, NULL);
  g_settings_reset(f->settings, key);
  blossom_fixture_free(server);
}

/* nostrc-p15n5.7: GitHub's page head (fixture captured from
 * https://github.com/chebizarro/nostrc/blob/3251ba6.../docs/proposals/55L.md).
 * The real page is ~385 KiB, past the 256 KiB preview cap, and every GitHub
 * preview failed with "larger than 262144 bytes". */
static GBytes *
github_page(gsize body_padding)
{
  g_autofree gchar *path = g_build_filename(GH_TEST_FIXTURES, "github-blob-og.html", NULL);
  gchar *head = NULL;
  gsize length = 0;
  g_assert_true(g_file_get_contents(path, &head, &length, NULL));
  GString *page = g_string_new_len(head, (gssize)length);
  g_free(head);
  for (gsize i = 0; i < body_padding / 64; i++)
    g_string_append(page, "<div class=\"blob-code\">padding padding padding padding</div>\n");
  return g_string_free_to_bytes(page);
}

static gboolean
link_policy_image(const char *url, gpointer data)
{
  (void)data;
  return gh_link_policy_can_preview(url);
}

/* Groundhog's preview parse: nostr-gtk's parser under the link policy. */
static GnOgMetadata *
parse_page(GBytes *page, GError **error)
{
  return gn_og_metadata_parse_html(page, "https://github.com/chebizarro/nostrc", link_policy_image,
                                   NULL, error);
}

static void
test_web_preview_github_fixture(void)
{
  g_autoptr(GBytes) page = github_page(0);
  g_autoptr(GError) error = NULL;
  g_autoptr(GnOgMetadata) result = parse_page(page, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(gn_og_metadata_get_title(result), ==, "nostrc/docs/proposals/55L.md at "
                  "3251ba66dfa1d994109269690a1839ae7a1fd712 \xc2\xb7 chebizarro/nostrc");
  g_assert_cmpstr(gn_og_metadata_get_description(result), ==, "A C library for the Nostr protocol. Contribute to "
                  "chebizarro/nostrc development by creating an account on GitHub.");
  g_assert_cmpstr(gn_og_metadata_get_site_name(result), ==, "GitHub");
  g_assert_true(g_str_has_prefix(gn_og_metadata_get_image_url(result), "https://opengraph.githubassets.com/"));
  /* Only the first 256 KiB of a long page are read: a page cut mid-body
   * still yields its head. */
  g_autoptr(GBytes) whole = github_page(400 * 1024);
  g_assert_cmpuint(g_bytes_get_size(whole), >, 256 * 1024);
  g_autoptr(GBytes) cut = g_bytes_new_from_bytes(whole, 0, 256 * 1024 - 7);
  g_autoptr(GnOgMetadata) partial = parse_page(cut, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(gn_og_metadata_get_site_name(partial), ==, "GitHub");
  g_assert_cmpstr(gn_og_metadata_get_title(partial), ==, gn_og_metadata_get_title(result));
  /* og: wins over twitter: and <title>, whatever the order. */
  const gchar *mixed = "<html><head><meta property='og:title' content='OG'>"
    "<title>Plain</title><meta name='twitter:title' content='TW'>"
    "<meta name='description' content='plain d'></head></html>";
  g_autoptr(GBytes) mixed_bytes = g_bytes_new_static(mixed, strlen(mixed));
  g_autoptr(GnOgMetadata) ranked = parse_page(mixed_bytes, &error);
  g_assert_no_error(error);
  g_assert_cmpstr(gn_og_metadata_get_title(ranked), ==, "OG");
  g_assert_cmpstr(gn_og_metadata_get_description(ranked), ==, "plain d");
  g_assert_null(gn_og_metadata_get_site_name(ranked));
}

typedef struct { gboolean done; GhWebResult *result; GError *error; } LiveLoad;
static void
on_live_loaded(GObject *source, GAsyncResult *answer, gpointer data)
{
  LiveLoad *load = data;
  load->result = gh_web_content_load_finish(GH_WEB_CONTENT(source), answer, &load->error);
  load->done = TRUE;
}

/* GhNetHttp's own timeout bounds each load. */
static GhWebResult *
live_load(GhWebContent *web, const gchar *uri, GhWebKind kind)
{
  LiveLoad load = { 0 };
  gh_web_content_load_async(web, uri, kind, NULL, on_live_loaded, &load);
  while (!load.done)
    g_main_context_iteration(NULL, TRUE);
  if (load.error)
    g_test_message("%s: %s", uri, load.error->message);
  g_assert_no_error(load.error);
  return load.result;
}

/* The owner's links, through the production path (GhWebContent on GhNetHttp:
 * public address check, redirects, the prefix read, the image decode). */
static void
test_web_preview_github_live(void)
{
  if (!g_getenv("GROUNDHOG_TEST_LIVE_NET")) {
    g_test_skip("GROUNDHOG_TEST_LIVE_NET is not set");
    return;
  }
  g_autoptr(GSettings) settings = g_settings_new("org.nostr.Groundhog");
  g_autoptr(GhWebContent) web = gh_web_content_new(settings, NULL, NULL);
  GhWebResult *result = live_load(web, "https://github.com/chebizarro/nostrc/blob/"
    "3251ba66dfa1d994109269690a1839ae7a1fd712/docs/proposals/55L.md", GH_WEB_PREVIEW);
  g_assert_true(g_str_has_prefix(result->title, "nostrc/docs/proposals/55L.md"));
  g_assert_cmpstr(result->site_name, ==, "GitHub");
  g_assert_nonnull(result->image_url);
  GhWebResult *art = live_load(web, result->image_url, GH_WEB_OG_IMAGE);
  g_assert_nonnull(art->texture);
  gh_web_result_free(art);
  gh_web_result_free(result);
  result = live_load(web, "https://www.govdeals.com/en/asset/4565/1084", GH_WEB_PREVIEW);
  g_assert_nonnull(result->title);
  gh_web_result_free(result);
}

static void
web_local_prefix_get(gpointer data, const gchar *uri, gsize limit, GCancellable *cancel,
                     GAsyncReadyCallback callback, gpointer user_data)
{
  g_assert_true(g_str_has_prefix(uri, "https://127.0.0.1:"));
  g_autofree gchar *local = g_strconcat("http://", uri + strlen("https://"), NULL);
  gh_net_http_get_accept_prefix_async(data, local, "text/html", limit, cancel, callback,
                                      user_data);
}

/* End to end: a GitHub-sized page through GhNetHttp shows a card with title,
 * description, site and "Load image"; "Show Preview" goes away once the card
 * is shown and stays away when the row is rebound (nostrc-p15n5.4). */
static void
test_web_preview_github_card(Fixture *f, G_GNUC_UNUSED gconstpointer data)
{
  g_settings_set_string(f->settings, "network-mode", "none");
  BlossomFixture *server = blossom_fixture_new();
  g_autoptr(GBytes) body = github_page(400 * 1024);
  g_autofree gchar *hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, body);
  blossom_fixture_put_blob(server, hash, body);
  g_autofree gchar *uri = g_strdup_printf("https://127.0.0.1:%u/%s", blossom_fixture_port(server),
                                          hash);
  g_autofree gchar *content = g_strdup_printf("see %s", uri);
  gint64 t = noon_today();
  GhMessage *message = add_dm(f->store, 2, 1, t, content);
  GhMessage *plain = add_dm(f->store, 2, 1, t + 60, "no link here");
  GhConversation *conversation = room_of(f->store, message);
  gh_conversation_accept(conversation);
  show(f, conversation, 700, 700);
  g_autoptr(GhNetHttp) http = gh_net_http_new(f->settings);
  static const GhHttpTransport transport = { web_local_prefix_get, web_local_finish };
  gh_conversation_view_enable_web_content(f->view, &transport, http);
  GhMessageRow *row = row_for(f->view, message);
  GtkWidget *button = row_child(row, "preview_button");
  g_assert_true(shown(button));
  click(button);
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  spin_until(dialog_presented, dialog);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
  StateWait settled = { f, message, GH_LINK_PREVIEW_LOADED };
  spin_until(state_is, &settled);
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 1);
  g_assert_true(shown(row_child(row, "og_card")));
  g_assert_true(g_str_has_prefix(text_of(row_child(row, "og_title")),
                                 "nostrc/docs/proposals/55L.md"));
  g_assert_true(g_str_has_prefix(text_of(row_child(row, "og_description")), "A C library"));
  g_assert_cmpstr(text_of(row_child(row, "og_site")), ==, "GitHub \xc2\xb7 127.0.0.1");
  g_assert_true(shown(row_child(row, "og_load_image")));
  g_assert_false(shown(row_child(row, "og_load")));
  g_assert_false(shown(row_child(row, "preview_button")));
  /* Recycled to another message and back (no unroot/root on the way). */
  gh_message_row_set_message(row, plain);
  g_assert_false(shown(row_child(row, "preview_box")));
  g_assert_false(shown(row_child(row, "preview_button")));
  gh_message_row_set_message(row, message);
  g_assert_true(shown(row_child(row, "og_card")));
  g_assert_false(shown(row_child(row, "preview_button")));
  g_assert_true(shown(row_child(row, "og_load_image")));
  /* A preview-changed for every row keeps it so as well. */
  g_signal_emit_by_name(f->view, "preview-changed", NULL);
  g_assert_false(shown(row_child(row, "preview_button")));
  g_assert_true(shown(row_child(row, "og_card")));
  /* A rebind whose body is not its text (withdrawn) has no link: it must not
   * keep the previous binding's and offer it again. */
  g_autofree gchar *inner = g_strdup_printf(
    "{\"kind\":9,\"pubkey\":\"%s\",\"created_at\":%" G_GINT64_FORMAT ","
    "\"tags\":[],\"content\":\"gone\"}", hex[2], now_seconds());
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) withdrawn = gh_message_new_from_mls(hex[1], "0123456789abcdef", inner,
                                                           &error);
  g_assert_no_error(error);
  gh_message_set_withdrawn(withdrawn, TRUE);
  gh_message_row_set_message(row, withdrawn);
  g_assert_false(shown(row_child(row, "preview_box")));
  g_assert_false(shown(row_child(row, "og_card")));
  gh_message_row_set_message(row, message);
  g_assert_true(shown(row_child(row, "og_card")));
  g_assert_false(shown(row_child(row, "preview_button")));
  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_enable_web_content(f->view, NULL, NULL);
  blossom_fixture_free(server);
}

/* nostrc-p15n5.6/.8: a linked image - here an animated GIF - in a NIP-17 DM
 * and in a NIP-29 group loads after consent, animates inline and opens the
 * media viewer (Enter on the picture) with the animation. */
static void
test_link_image_viewer(Fixture *f, gconstpointer data)
{
  (void)data;
  g_settings_set_boolean(f->settings, "load-remote-images", TRUE);
  g_settings_set_string(f->settings, "network-mode", "none");
  BlossomFixture *server = blossom_fixture_new();
  static const guint8 gif[] = {
    'G', 'I', 'F', '8', '9', 'a', 2, 0, 1, 0, 0x80, 0, 0,
    0xFF, 0, 0, 0, 0, 0xFF,
    0x21, 0xF9, 4, 0, 10, 0, 0, 0,
    0x2C, 0, 0, 0, 0, 2, 0, 1, 0, 0, 2, 2, 0x44, 0x0A, 0,
    0x21, 0xF9, 4, 0, 10, 0, 0, 0,
    0x2C, 0, 0, 0, 0, 2, 0, 1, 0, 0, 2, 2, 0x0C, 0x0A, 0,
    0x3B };
  g_autoptr(GBytes) body = g_bytes_new_static(gif, sizeof gif);
  g_autofree gchar *hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, body);
  blossom_fixture_put_blob(server, hash, body);
  g_autofree gchar *uri = g_strdup_printf("https://127.0.0.1:%u/%s.gif",
                                          blossom_fixture_port(server), hash);
  for (guint channel = 0; channel < 2; channel++) {
    GhMessage *message = NULL;
    g_autoptr(GhMessage) group_message = NULL;
    if (channel == 0) {
      message = add_dm(f->store, 2, 1, noon_today() - 60, uri);
    } else {
      NostrEvent *event = nostr_event_new();
      nostr_event_set_kind(event, 9);
      nostr_event_set_pubkey(event, hex[1]); /* unsigned: the account's own */
      nostr_event_set_created_at(event, noon_today() - 30);
      nostr_event_set_content(event, uri);
      nostr_event_set_tags(event, nostr_tags_new(1, nostr_tag_new("h", "gif-group", NULL)));
      event->id = nostr_event_get_id(event);
      g_autofree gchar *json = nostr_event_serialize_compact(event);
      nostr_event_free(event);
      g_autoptr(GError) error = NULL;
      group_message = gh_message_new_from_nip29_event(hex[1], "wss://relay.example.com", json,
                                                      &error);
      g_assert_no_error(error);
      gh_conversation_store_add_message(f->store, group_message, &error);
      g_assert_no_error(error);
      message = group_message;
    }
    GhConversation *conversation = room_of(f->store, message);
    gh_conversation_accept(conversation);
    show(f, conversation, 700, 700);
    g_autoptr(GhNetHttp) http = gh_net_http_new(f->settings);
    static const GhHttpTransport transport = { web_local_get, web_local_finish };
    gh_conversation_view_enable_web_content(f->view, &transport, http);
    drain_idle();
    g_autofree gchar *id = g_strconcat("image:", gh_message_get_rumor_id(message), NULL);
    gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.show-preview", "s", id);
    AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
    spin_until(dialog_presented, dialog);
    g_signal_emit_by_name(dialog, "response", "preview-show");
    close_dialog(ADW_DIALOG(dialog));
    WebWait loaded = { f, message, GH_WEB_IMAGE };
    spin_until(web_loaded, &loaded);
    drain_idle();
    GtkPicture *picture = row_child(row_for(f->view, message), "remote_image");
    g_assert_true(GTK_IS_PICTURE(picture));
    GdkPaintable *shown = gtk_picture_get_paintable(picture);
    g_assert_true(GN_IS_ANIMATED_IMAGE(shown));
    GListModel *controllers = gtk_widget_observe_controllers(GTK_WIDGET(picture));
    gboolean handled = FALSE;
    for (guint i = 0; i < g_list_model_get_n_items(controllers); i++) {
      g_autoptr(GObject) controller = g_list_model_get_item(controllers, i);
      if (GTK_IS_EVENT_CONTROLLER_KEY(controller))
        g_signal_emit_by_name(controller, "key-pressed", GDK_KEY_Return, 0, 0, &handled);
    }
    g_object_unref(controllers);
    g_assert_true(handled);
    GnMediaViewer *viewer = NULL;
    GListModel *toplevels = gtk_window_get_toplevels();
    for (guint i = 0; i < g_list_model_get_n_items(toplevels); i++) {
      g_autoptr(GObject) window = g_list_model_get_item(toplevels, i);
      if (GN_IS_MEDIA_VIEWER(window))
        viewer = GN_MEDIA_VIEWER(window);
    }
    g_assert_nonnull(viewer);
    g_assert_true(gn_media_viewer_get_paintable(viewer) == shown);
    gtk_window_destroy(GTK_WINDOW(viewer));
    gh_conversation_view_set_conversation(f->view, NULL);
    gh_conversation_view_enable_web_content(f->view, NULL, NULL);
  }
  g_settings_reset(f->settings, "load-remote-images");
  blossom_fixture_free(server);
}

/* An allow for one message's profile picture (owner report: it loaded for
 * that message only) loads the same picture under the sender's other
 * messages, with one fetch; a message by someone else keeps its button. */
static void
test_web_allow_covers_sender(Fixture *f, gconstpointer data)
{
  (void)data;
  g_settings_set_boolean(f->settings, "load-profile-pictures", FALSE);
  g_settings_set_string(f->settings, "network-mode", "none");
  BlossomFixture *server = blossom_fixture_new();
  guint8 pixel[] = { 0, 255, 0, 255 };
  g_autoptr(GBytes) pixels = g_bytes_new(pixel, sizeof pixel);
  g_autoptr(GdkTexture) texture = GDK_TEXTURE(gdk_memory_texture_new(1, 1, GDK_MEMORY_R8G8B8A8, pixels, 4));
  g_autoptr(GBytes) body = gdk_texture_save_to_png_bytes(texture);
  g_autofree gchar *hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, body);
  blossom_fixture_put_blob(server, hash, body);
  g_autofree gchar *uri = g_strdup_printf("https://127.0.0.1:%u/%s", blossom_fixture_port(server), hash);
  GhMessage *first = add_dm(f->store, 2, 1, noon_today() - 60, "first");
  GhMessage *second = add_dm(f->store, 2, 1, noon_today() - 30, "second");
  GhMessage *mine = add_dm(f->store, 1, 2, noon_today(), "mine");
  GhConversation *conversation = room_of(f->store, first);
  gh_conversation_accept(conversation);
  show(f, conversation, 700, 700);
  g_autoptr(GhNetHttp) http = gh_net_http_new(f->settings);
  static const GhHttpTransport transport = { web_local_get, web_local_finish };
  gh_conversation_view_enable_web_content(f->view, &transport, http);
  g_autoptr(GObject) source = g_object_new(test_picture_source_get_type(), NULL);
  g_object_set_data_full(source, "picture", g_strdup(uri), g_free);
  gh_conversation_view_set_picture_source(f->view, web_picture_uri, source);
  drain_idle();
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 0);
  /* No separate bubble button: only the visible run-end avatar offers the
   * action, and creating its menu must not fetch the picture. */
  g_assert_null(row_child(row_for(f->view, first), "picture_button"));
  GhMessageRow *avatar_row = row_for(f->view, second);
  gtk_widget_activate_action(GTK_WIDGET(avatar_row), "message.avatar-menu", NULL);
  GtkWidget *button = row_child(avatar_row, "picture_menu_button");
  g_assert_true(shown(button));
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 0);
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  click(button);
  spin_until(dialog_presented, dialog);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
  WebWait loaded = { f, first, GH_WEB_PICTURE };
  spin_until(web_loaded, &loaded);
  WebWait other = { f, second, GH_WEB_PICTURE };
  spin_until(web_loaded, &other);
  g_assert_cmpuint(blossom_fixture_count(server, "GET"), ==, 1); /* shared, not refetched */
  g_assert_null(row_child(row_for(f->view, first), "picture_button"));
  g_assert_null(row_child(row_for(f->view, second), "picture_button"));
  gtk_widget_activate_action(GTK_WIDGET(avatar_row), "message.avatar-menu", NULL);
  g_assert_false(shown(row_child(avatar_row, "avatar_menu")));
  WebWait own = { f, mine, GH_WEB_PICTURE };
  g_assert_false(web_loaded(&own)); /* another sender: nothing loaded for it */
  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_enable_web_content(f->view, NULL, NULL);
  g_settings_reset(f->settings, "load-profile-pictures");
  blossom_fixture_free(server);
}

typedef struct { Fixture *f; GhMessage *message; } PictureFailure;
static gboolean
picture_failed(gpointer data)
{
  PictureFailure *wait = data;
  GhLinkPreviewState state = GH_LINK_PREVIEW_NONE;
  gh_conversation_view_get_web_texture(wait->f->view, wait->message, GH_WEB_PICTURE, &state);
  return state == GH_LINK_PREVIEW_FAILED;
}

static void
test_failed_picture_has_no_row_error(Fixture *f, gconstpointer data)
{
  (void)data;
  g_settings_set_string(f->settings, "network-mode", "none");
  BlossomFixture *server = blossom_fixture_new();
  g_autofree gchar *uri = g_strdup_printf("https://127.0.0.1:%u/missing.png",
                                          blossom_fixture_port(server));
  GhMessage *first = add_dm(f->store, 2, 1, noon_today() - 60, "first");
  GhMessage *second = add_dm(f->store, 2, 1, noon_today() - 30, "second");
  GhConversation *conversation = room_of(f->store, first);
  gh_conversation_accept(conversation);
  show(f, conversation, 700, 700);
  g_autoptr(GhNetHttp) http = gh_net_http_new(f->settings);
  static const GhHttpTransport transport = { web_local_get, web_local_finish };
  gh_conversation_view_enable_web_content(f->view, &transport, http);
  g_autoptr(GObject) source = g_object_new(test_picture_source_get_type(), NULL);
  g_object_set_data_full(source, "picture", g_strdup(uri), g_free);
  gh_conversation_view_set_picture_source(f->view, web_picture_uri, source);
  GhMessageRow *avatar_row = row_for(f->view, second);
  gtk_widget_activate_action(GTK_WIDGET(avatar_row), "message.avatar-menu", NULL);
  GtkWidget *button = row_child(avatar_row, "picture_menu_button");
  g_assert_true(shown(button));
  click(button);
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  spin_until(dialog_presented, dialog);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
  PictureFailure failed = { f, second };
  spin_until(picture_failed, &failed);
  drain_idle();
  g_assert_false(shown(row_child(row_for(f->view, first), "web_error")));
  g_assert_false(shown(row_child(row_for(f->view, second), "web_error")));
  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_enable_web_content(f->view, NULL, NULL);
  blossom_fixture_free(server);
}

static GtkAdjustment *vadjustment(GhConversationView *view);

/* Opt-in diagnostic: mapped GhWindow, real sidebar selection, exact-size
 * A/B rooms. The endpoint is two stable post-paint observations, not a
 * compositor presentation acknowledgement. No fixture creation is timed. */
typedef struct {
  GhConversationView *view;
  GhConversationOpenProbe *probe;
  gboolean settled;
  gboolean expired;
  gboolean had_stable;
  gdouble value, upper, page;
  guint visible;
  guint64 identities;
} OpenFrameWait;

static gboolean
open_frame_stable(OpenFrameWait *wait)
{
  GtkWidget *scroller = view_child(wait->view, "scroller");
  GtkWidget *list = GTK_WIDGET(gh_conversation_view_get_message_list(wait->view));
  GtkAdjustment *adj = vadjustment(wait->view);
  if (gh_conversation_open_probe_scroll_pending(wait->view) ||
      gtk_widget_get_width(scroller) <= 0 || gtk_widget_get_height(scroller) <= 0 ||
      gtk_adjustment_get_page_size(adj) <= 0) {
    wait->had_stable = FALSE;
    return FALSE;
  }
  gdouble value = gtk_adjustment_get_value(adj);
  gdouble upper = gtk_adjustment_get_upper(adj);
  gdouble page = gtk_adjustment_get_page_size(adj);
  if (upper - page - value > 4.0) {
    wait->had_stable = FALSE;
    return FALSE;
  }
  guint visible = 0;
  guint64 identities = 0;
  for (GtkWidget *item = gtk_widget_get_first_child(list); item;
       item = gtk_widget_get_next_sibling(item)) {
    if (!gtk_widget_get_mapped(item))
      continue;
    graphene_rect_t bounds;
    if (!gtk_widget_compute_bounds(item, scroller, &bounds) ||
        bounds.origin.y + bounds.size.height <= 0 ||
        bounds.origin.y >= gtk_widget_get_height(scroller))
      continue;
    GtkWidget *child = gtk_widget_get_first_child(item);
    if (!GH_IS_TIMELINE_ROW(child)) {
      if (g_strcmp0(gtk_widget_get_css_name(item), "header") == 0)
        continue;
      wait->had_stable = FALSE;
      return FALSE;
    }
    GhTimelineItem *timeline_item = gh_timeline_row_get_item(GH_TIMELINE_ROW(child));
    if (!timeline_item) {
      wait->had_stable = FALSE;
      return FALSE;
    }
    GhMessage *message = gh_timeline_item_get_message(timeline_item);
    if (!message)
      continue;
    GhMessageRow *row = gh_timeline_row_get_message_row(GH_TIMELINE_ROW(child));
    if (gh_message_row_get_message(row) != message) {
      wait->had_stable = FALSE;
      return FALSE;
    }
    visible++;
    identities = identities * 1315423911u + (guintptr)message;
  }
  if (!visible) {
    wait->had_stable = FALSE;
    return FALSE;
  }
  gboolean stable = wait->had_stable && visible == wait->visible &&
    identities == wait->identities && ABS(value - wait->value) <= 1.0 &&
    ABS(upper - wait->upper) <= 1.0 && ABS(page - wait->page) <= 1.0;
  wait->value = value;
  wait->upper = upper;
  wait->page = page;
  wait->visible = visible;
  wait->identities = identities;
  wait->had_stable = TRUE;
  return stable;
}

static void
on_open_frame(GdkFrameClock *clock, OpenFrameWait *wait)
{
  (void)clock;
  if (!wait->probe->entry_us)
    return;
  gint64 now = g_get_monotonic_time();
  if (!wait->probe->first_paint_us)
    wait->probe->first_paint_us = now;
  if (!wait->probe->first_allocation_us &&
      gtk_adjustment_get_page_size(vadjustment(wait->view)) > 0)
    wait->probe->first_allocation_us = now;
  if (open_frame_stable(wait)) {
    wait->probe->settled_us = now;
    wait->settled = TRUE;
  } else {
    gtk_widget_queue_draw(GTK_WIDGET(wait->view));
  }
}

static gboolean
open_frame_timeout(gpointer data)
{
  ((OpenFrameWait *)data)->expired = TRUE;
  return G_SOURCE_REMOVE;
}

static void
wait_open_settled(GhConversationView *view, GhConversationOpenProbe *probe)
{
  OpenFrameWait wait = { .view = view, .probe = probe };
  GdkFrameClock *clock = gtk_widget_get_frame_clock(GTK_WIDGET(view));
  g_assert_nonnull(clock);
  gulong handler = g_signal_connect(clock, "after-paint", G_CALLBACK(on_open_frame), &wait);
  guint timeout = g_timeout_add_seconds(10, open_frame_timeout, &wait);
  gtk_widget_queue_draw(GTK_WIDGET(view));
  while (!wait.settled && !wait.expired)
    g_main_context_iteration(NULL, TRUE);
  g_signal_handler_disconnect(clock, handler);
  if (!wait.expired)
    g_source_remove(timeout);
  if (wait.expired) {
    GtkAdjustment *adj = vadjustment(view);
    g_error("open generation %" G_GUINT64_FORMAT " did not settle: pending=%d "
            "value=%.2f upper=%.2f page=%.2f visible=%u binds=%u",
            probe->generation, gh_conversation_open_probe_scroll_pending(view),
            gtk_adjustment_get_value(adj), gtk_adjustment_get_upper(adj),
            gtk_adjustment_get_page_size(adj), wait.visible, probe->bind_count);
  }
}

static guint
open_sample_count(const char *name, guint fallback)
{
  const char *value = g_getenv(name);
  if (!value || !*value)
    return fallback;
  char *end = NULL;
  unsigned long result = strtoul(value, &end, 10);
  g_assert_true(end != value && !*end && result > 0 && result <= 1000);
  return (guint)result;
}

static double
open_ms(gint64 end, gint64 start)
{
  return end && start && end >= start ? (end - start) / 1000.0 : -1.0;
}

static void
print_open_sample(FILE *csv, const char *session, guint size, const char *phase,
                  guint sample, gboolean warmup, gboolean active,
                  const GhConversationOpenProbe *p)
{
  g_assert_cmpint(p->settled_us, >, p->entry_us);
  g_autofree char *line = g_strdup_printf(
    "%s,%u,%s,%u,%u,%" G_GINT64_FORMAT ",%" G_GINT64_FORMAT
    ",%u,%u,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%u,%.3f,%.3f,%u,%u,%u,%u,%u",
    session, size, phase, sample, warmup, p->entry_us, p->settled_us,
    active, p->trace, open_ms(p->settled_us, p->entry_us),
    open_ms(p->cleanup_end_us, p->entry_us),
    open_ms(p->timeline_end_us, p->timeline_start_us),
    open_ms(p->attach_end_us, p->timeline_end_us),
    open_ms(p->return_us, p->entry_us),
    open_ms(p->first_bind_us, p->entry_us),
    open_ms(p->last_bind_us, p->entry_us),
    open_ms(p->first_allocation_us, p->entry_us),
    open_ms(p->first_paint_us, p->entry_us),
    open_ms(p->settled_us, p->last_scroll_us),
    p->bind_count, p->bind_wall_us / 1000.0, p->bind_wall_max_us / 1000.0,
    p->adjustment_changes, p->older_requests, p->timeline_items,
    p->open_scroll_count, p->pin_count);
  g_autofree char *extended = g_strdup_printf(
    "%s,%u,%.3f,%u,%.3f,%u,%u,%u,%u,%u,%u,%u", line,
    p->row_construct_count, p->row_construct_wall_us / 1000.0,
    p->row_dispose_count, p->row_dispose_wall_us / 1000.0,
    p->plain_row_widgets, p->optional_reactions, p->optional_attachments,
    p->optional_polls, p->optional_replies, p->optional_links, p->optional_audio);
  g_print("OPEN_CSV,%s\n", extended);
  if (csv) {
    fprintf(csv, "%s\n", extended);
    fflush(csv);
  }
}

/* GtkListView (GTK 4.24) keeps up to 200 rows bound around its anchor,
 * whatever the viewport (nostrc-p73qa). The conversation window keeps the
 * model, and so the rows created, below that: the opening window on open
 * and at most the window cap while it pages. */
#define GTK_LIST_ANCHOR_ROWS 200
G_STATIC_ASSERT(GH_CONVERSATION_WINDOW_MAX < GTK_LIST_ANCHOR_ROWS);

static void
assert_open_binds_window(const GhConversationOpenProbe *probe)
{
  g_assert_cmpuint(probe->bind_count, >, 0);
  g_assert_cmpuint(probe->bind_count, <=, probe->timeline_items);
  g_assert_cmpuint(probe->timeline_items, <=, GH_CONVERSATION_WINDOW_OPEN);
}

static void
test_open_timing(Fixture *f, gconstpointer data)
{
  (void)f;
  (void)data;
  if (!g_getenv("GROUNDHOG_TEST_TIMING")) {
    g_test_skip("GROUNDHOG_TEST_TIMING unset");
    return;
  }
  guint pairs = open_sample_count("GROUNDHOG_TEST_PAIRS", 30);
  guint warmups = open_sample_count("GROUNDHOG_TEST_WARMUPS", 5);
  gboolean trace = g_strcmp0(g_getenv("GROUNDHOG_TEST_TRACE"), "0") != 0;
  const char *session = g_getenv("GROUNDHOG_TEST_SESSION");
  if (!session || !*session)
    session = "session-1";
  const char *path = g_getenv("GROUNDHOG_TEST_TIMING_CSV");
  FILE *csv = path ? fopen(path, "w") : NULL;
  if (path)
    g_assert_nonnull(csv);
  const char *header = "session,size,phase,sample,warmup,start_us,settled_us,window_active,trace,settled_ms,cleanup_ms,timeline_ms,attach_ms,set_return_ms,first_bind_ms,last_bind_ms,first_allocation_ms,first_paint_ms,scroll_to_settle_ms,bind_count,bind_wall_ms,bind_wall_max_ms,adjustment_changes,older_requests,timeline_items,open_scroll_count,pin_count,row_construct_count,row_construct_wall_ms,row_dispose_count,row_dispose_wall_ms,plain_row_widgets,optional_reactions,optional_attachments,optional_polls,optional_replies,optional_links,optional_audio";
  g_print("OPEN_CSV_HEADER,%s\n", header);
  if (csv)
    fprintf(csv, "%s\n", header);
  const guint orders[][3] = {{50, 200, 1000}, {200, 1000, 50}, {1000, 50, 200}};
  const char *order_env = g_getenv("GROUNDHOG_TEST_ORDER");
  g_assert_true(!order_env || g_str_equal(order_env, "0") ||
                g_str_equal(order_env, "1") || g_str_equal(order_env, "2"));
  guint order = order_env ? (guint)atoi(order_env) : 0;
  gboolean reposts = g_strcmp0(g_getenv("GROUNDHOG_TEST_REPOSTS"), "1") == 0;
  /* GROUNDHOG_TEST_VERIFY_CACHE=0 empties the verification cache before
   * every open, as on a first open. */
  gboolean verify_cache = g_strcmp0(g_getenv("GROUNDHOG_TEST_VERIFY_CACHE"), "0") != 0;
  for (guint k = 0; k < G_N_ELEMENTS(orders[0]); k++) {
    guint size = orders[order][k];
    g_autoptr(GhConversationStore) store = gh_conversation_store_new();
    gh_conversation_store_set_account(store, hex[1], NULL, NULL, NULL);
    GhMessage *a_first = NULL, *b_first = NULL;
    gint64 base = noon_today() - 200000;
    for (guint i = 0; i < size; i++) {
      g_autoptr(GString) long_body = NULL;
      if (size == 1000 && i % 50 == 0) {
        long_body = g_string_sized_new(4300);
        while (long_body->len <= 4300)
          g_string_append(long_body, " a long message with ordinary words and punctuation.");
      }
      g_autofree char *a_text = g_strdup_printf("A message %u, **ordinary text** with a few words to wrap%s%s", i,
                                               i % 20 == 0 ? " https://example.com/a" : "",
                                               long_body ? long_body->str : "");
      g_autofree char *b_text = g_strdup_printf("B message %u, _ordinary text_ with a few words to wrap %s%s", i,
                                               i % 20 == 0 ? nprofile : "",
                                               long_body ? long_body->str : "");
      /* GROUNDHOG_TEST_REPOSTS=1 (nostrc-8xfib.6): every tenth A message is a
       * repost embedding a signed original, verified when it renders. */
      if (reposts && i % 10 == 5) {
        g_autofree gchar *original_text = g_strdup_printf("original note %u", i);
        g_autofree char *original = signed_note(original_text);
        g_autoptr(GnNostrEventInfo) original_info = gn_nostr_event_parse(original, NULL);
        g_autofree gchar *original_uri = gn_nostr_reference_build_event(original_info->id, NULL, -1, NULL);
        g_autoptr(GnNostrReference) target = gn_nostr_reference_parse(original_uri);
        target->kind = 1;
        g_free(a_text);
        a_text = gn_nostr_build_repost_template(target, original);
      }
      GhMessage *a = add_dm(store, i % 2 ? 2 : 1, i % 2 ? 1 : 2,
                            base + 10000 + i * 60, a_text);
      GhMessage *b = add_dm(store, i % 2 ? 3 : 1, i % 2 ? 1 : 3,
                            base + i * 60, b_text);
      if (!a_first) a_first = a;
      if (!b_first) b_first = b;
    }
    GhConversation *a = room_of(store, a_first);
    GhConversation *b = room_of(store, b_first);
    g_assert_true(a != b);
    gh_conversation_accept(a);
    gh_conversation_accept(b);
    gh_conversation_mark_read(a);
    gh_conversation_mark_read(b);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(a)), ==, size);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(b)), ==, size);
    /* The store-backed opener presents only its newest window, not all
     * seeded messages. The in-memory fixture enables that policy explicitly. */
    gh_conversation_window_enable(a);
    gh_conversation_window_enable(b);
    for (guint sample = 0; sample < warmups + pairs; sample++) {
      gboolean warmup = sample < warmups;
      if (!verify_cache)
        gn_nostr_event_verify_cache_clear();
      GhWindow *window = gh_window_new(NULL);
      GhSidebarPage *sidebar = gh_window_get_sidebar(window);
      gh_conversation_list_attach(window, store, NULL);
      GhConversationView *view = GH_CONVERSATION_VIEW(gh_content_page_get_view(gh_window_get_content(window)));
      g_assert_nonnull(view);
      GhStatus *status = gh_window_get_status(window);
      gh_status_set_account_active(status, TRUE);
      gh_status_set_signer(status, GH_STATUS_SIGNER_AVAILABLE);
      gh_status_set_inbox(status, GH_STATUS_INBOX_LIVE, NULL);
      gtk_window_set_default_size(GTK_WINDOW(window), 900, 700);
      gtk_window_present(GTK_WINDOW(window));
      while (!gtk_widget_get_mapped(GTK_WIDGET(window)))
        g_main_context_iteration(NULL, TRUE);
      gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
      drain_idle();
      GhConversationOpenProbe *probe = gh_conversation_open_probe_arm(view, trace);
      g_assert_true(gh_sidebar_page_select_relative(sidebar, 1));
      g_assert_true(gh_sidebar_page_get_selected(sidebar) == a);
      wait_open_settled(view, probe);
      GhConversationOpenProbe first = *probe;
      if (trace)
        assert_open_binds_window(&first);
      print_open_sample(csv, session, size, "first", sample, warmup,
                        gtk_window_is_active(GTK_WINDOW(window)), &first);
      probe = gh_conversation_open_probe_arm(view, FALSE);
      g_assert_true(gh_sidebar_page_select_relative(sidebar, 1));
      g_assert_true(gh_sidebar_page_get_selected(sidebar) == b);
      wait_open_settled(view, probe);
      probe = gh_conversation_open_probe_arm(view, trace);
      g_assert_true(gh_sidebar_page_select_relative(sidebar, -1));
      g_assert_true(gh_sidebar_page_get_selected(sidebar) == a);
      wait_open_settled(view, probe);
      GhConversationOpenProbe reopen = *probe;
      if (trace)
        assert_open_binds_window(&reopen);
      print_open_sample(csv, session, size, "reopen", sample, warmup,
                        gtk_window_is_active(GTK_WINDOW(window)), &reopen);
      gh_conversation_open_probe_disarm(view);
      gtk_window_destroy(GTK_WINDOW(window));
      drain_idle();
    }
  }
  if (csv)
    fclose(csv);
}

/* ---- expiry ---------------------------------------------------------------------------- */

static gboolean
timeline_has_two(gpointer data)
{
  return timeline_length(GH_CONVERSATION_VIEW(data)) == 2;
}

/* Expiry has one source of truth (charter §3.7, G07): the conversation. The
 * store never lists or admits an expired message and GhExpiry (tested in
 * groundhog-expiry) takes one out of the model when it expires; the view
 * shows exactly what the conversation holds and keeps no timer of its own. */
static void
test_expiry(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 now = now_seconds();
  GhMessage *first = add_dm(f->store, 2, 1, now - 100, "stays");
  GhMessage *later = add_dm(f->store, 2, 1, now - 50, "disappears in an hour");
  GhMessage *soon = add_dm(f->store, 2, 1, now - 10, "disappears in a moment");
  gh_message_set_expires_at(later, now + 3600);
  gh_message_set_expires_at(soon, now + 60);
  GhConversation *conversation = room_of(f->store, soon);
  gh_conversation_mark_read(conversation);
  show(f, conversation, 600, 500);

  /* Disappearing messages carry the timer icon and say so. */
  g_assert_cmpuint(timeline_length(f->view), ==, 3);
  GhMessageRow *row = row_for(f->view, later);
  g_assert_true(shown(row_child(row, "timer_icon")));
  g_assert_true(shown(row_child(row, "meta_box")));
  g_assert_nonnull(strstr(gh_message_row_get_summary(row), "Disappearing message."));
  g_assert_true(shown(row_child(row_for(f->view, soon), "timer_icon")));
  g_assert_false(shown(row_child(row_for(f->view, first), "timer_icon")));

  /* When it expires the purge takes it out of the conversation (as
   * gh_store_conversations_purge() does), and the view follows at once. */
  g_autofree gchar *soon_id = g_strdup(gh_message_get_rumor_id(soon));
  g_assert_true(gh_conversation_store_remove_message(f->store, soon_id));
  spin_until(timeline_has_two, f->view);
  g_assert_true(gh_timeline_item_get_message(timeline_item(f->view, 0)) == first);
  g_assert_true(gh_timeline_item_get_message(timeline_item(f->view, 1)) == later);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 2);
  g_assert_cmpstr(gh_conversation_get_preview(conversation), ==, "disappears in an hour");
}

/* ---- scrolling ---------------------------------------------------------------------------- */

static GtkAdjustment *
vadjustment(GhConversationView *view)
{
  return gtk_scrolled_window_get_vadjustment(view_child(view, "scroller"));
}

static gdouble
to_bottom(GhConversationView *view)
{
  GtkAdjustment *adj = vadjustment(view);
  return gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj) -
         gtk_adjustment_get_value(adj);
}

static gboolean
at_bottom(gpointer data)
{
  GhConversationView *view = data;
  GtkAdjustment *adj = vadjustment(view);
  return gtk_adjustment_get_upper(adj) > gtk_adjustment_get_page_size(adj) &&
         to_bottom(view) <= 4 && gh_conversation_view_get_at_latest(view);
}

static gboolean
scrolled_up(gpointer data)
{
  GhConversationView *view = data;
  return !gh_conversation_view_get_at_latest(view) &&
         shown(view_child(view, "jump_button"));
}

static void
fill(GhConversationStore *store, gint64 from, guint count)
{
  for (guint i = 0; i < count; i++) {
    g_autofree gchar *text = g_strdup_printf("message %u", i);
    if (i % 2)
      add_dm(store, 1, 2, from + i * 600, text);
    else
      add_dm(store, 2, 1, from + i * 600, text);
  }
}

static void
test_scrolling(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 start = noon_today() - 40 * 600;
  fill(f->store, start, 40);
  GhMessage *first = add_dm(f->store, 2, 1, start - 600, "first");
  GhConversation *conversation = room_of(f->store, first);
  gh_conversation_mark_read(conversation);
  show(f, conversation, 480, 360);

  /* Opens at the newest message and stays there. */
  spin_until(at_bottom, f->view);
  GtkWidget *jump = view_child(f->view, "jump_button");
  g_assert_false(shown(jump));

  /* Scrolled up: new messages below are counted on "Jump to Latest". */
  gtk_adjustment_set_value(vadjustment(f->view), 0);
  spin_until(scrolled_up, f->view);
  guint polite = gh_conversation_view_get_announcements(
    f->view, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
  GhTestActiveSpan span;
  gh_test_active_span_begin(&span, f->window);
  GhMessage *news = add_dm(f->store, 2, 1, noon_today() + 60, "something new");
  drain_idle();
  gboolean either = FALSE;
  guint step = gh_test_active_span_expect(&span, 1, &either);
  g_assert_false(gh_conversation_view_get_at_latest(f->view));
  g_assert_cmpuint(gh_conversation_view_get_new_below(f->view), ==, 1);
  GtkWidget *count = view_child(f->view, "jump_count");
  g_assert_true(shown(count));
  g_assert_cmpstr(text_of(count), ==, "1");
  gtk_test_accessible_assert_property(GTK_ACCESSIBLE(jump), GTK_ACCESSIBLE_PROPERTY_LABEL,
                                      "Jump to Latest, 1 new message");
  /* Announced politely, in full, if the window was active (nostrc-9g6e:
   * another test's window may have taken activation meanwhile). */
  guint made = gh_conversation_view_get_announcements(
    f->view, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM) - polite;
  if (either)
    g_assert_cmpuint(made, <=, 1);
  else
    g_assert_cmpuint(made, ==, step);
  g_autoptr(GDateTime) now = g_date_time_new_now_local();
  g_autofree gchar *announced = gh_message_row_compose_summary(news, now);
  if (made)
    g_assert_cmpstr(gh_conversation_view_get_last_announcement(f->view), ==, announced);

  /* Jump to Latest brings the newest into view and clears the count. */
  click(jump);
  spin_until(at_bottom, f->view);
  g_assert_cmpuint(gh_conversation_view_get_new_below(f->view), ==, 0);
  g_assert_false(shown(jump));

  /* At the bottom, new messages keep it there. */
  add_dm(f->store, 2, 1, noon_today() + 120, "and another");
  drain_idle();
  spin_until(at_bottom, f->view);
  g_assert_cmpuint(gh_conversation_view_get_new_below(f->view), ==, 0);

  /* Your own message (a local echo) always brings you to it. */
  gtk_adjustment_set_value(vadjustment(f->view), 0);
  spin_until(scrolled_up, f->view);
  add_dm(f->store, 1, 2, noon_today() + 180, "my reply");
  spin_until(at_bottom, f->view);
}

static gboolean
unread_below(gpointer data)
{
  GhConversationView *view = data;
  return shown(view_child(view, "jump_button")) &&
         gh_conversation_view_get_new_below(view) == 6 &&
         gtk_adjustment_get_upper(vadjustment(view)) > 0;
}

static void
test_opens_at_first_unread(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 start = noon_today() - 50 * 600;
  fill(f->store, start, 30);
  GhMessage *read = add_dm(f->store, 1, 2, start + 30 * 600, "read up to here");
  GhConversation *conversation = room_of(f->store, read);
  gh_conversation_mark_read(conversation);
  GhMessage *first_unread = NULL;
  for (guint i = 0; i < 6; i++) {
    g_autofree gchar *text = g_strdup_printf("unread %u", i);
    GhMessage *m = add_dm(f->store, 2, 1, start + (31 + i) * 600, text);
    if (!first_unread)
      first_unread = m;
  }
  g_assert_cmpuint(gh_conversation_get_unread_count(conversation), ==, 6);
  gtk_window_set_default_size(f->window, 480, 300);
  gtk_window_present(f->window);
  spin_until(is_mapped, f);
  gh_conversation_view_set_conversation(f->view, conversation);

  /* The first unread message is in view, the newer ones counted below. */
  spin_until(unread_below, f->view);
  drain_idle();
  GtkWidget *item = item_for(f->view, first_unread);
  g_assert_nonnull(item);
  graphene_point_t point;
  g_assert_true(gtk_widget_compute_point(item, view_child(f->view, "scroller"),
                                         &GRAPHENE_POINT_INIT(0, 0), &point));
  g_assert_cmpfloat(point.y, >=, -1);
  g_assert_cmpfloat(point.y, <, gtk_adjustment_get_page_size(vadjustment(f->view)));
  g_assert_false(gh_conversation_view_get_at_latest(f->view));
}

/* ---- older history ---------------------------------------------------------------------- */

static void
load_older(GhConversationView *view, GhConversation *conversation, gpointer data)
{
  Fixture *f = data;
  g_assert_true(gh_conversation_view_get_conversation(view) == conversation);
  f->loads++;
}

static gboolean
loading(gpointer data)
{
  Fixture *f = data;
  return f->loads == 1 && gh_conversation_view_get_loading_older(f->view);
}

static void
test_load_older(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 t = noon_today();
  const guint to_a[] = { 1, 0 }, to_b[] = { 2, 0 };
  g_autoptr(GPtrArray) older = g_ptr_array_new_with_free_func(g_object_unref);
  g_autoptr(GPtrArray) newest = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = 0; i < 3; i++) {
    g_autofree gchar *old_text = g_strdup_printf("older %u", i);
    g_autofree gchar *new_text = g_strdup_printf("newest %u", i);
    g_ptr_array_add(older, rumor(i % 2 ? 1 : 2, i % 2 ? to_b : to_a, t - 3600 + i * 60,
                                 old_text, NULL));
    g_ptr_array_add(newest, rumor(i % 2 ? 1 : 2, i % 2 ? to_b : to_a, t + i * 60, new_text,
                                  NULL));
  }
  GhMessage *floor = g_ptr_array_index(newest, 0);
  GhMessage *last = g_ptr_array_index(newest, 2);
  GhConversationState state = {
    .accepted = TRUE,
    .has_marker = TRUE,
    .marker_created_at = gh_message_get_created_at(last),
    .marker_id = gh_message_get_rumor_id(last),
    .has_older = TRUE,
    .floor_created_at = gh_message_get_created_at(floor),
    .floor_id = gh_message_get_rumor_id(floor),
  };
  const gchar *room_id = gh_message_get_room_id(floor);
  GhConversation *conversation = gh_conversation_store_restore(f->store, room_id, newest, &state);
  g_assert_nonnull(conversation);
  g_assert_true(gh_conversation_get_has_older(conversation));
  gh_conversation_view_set_history_loader(f->view, load_older, f, NULL);

  /* Near the top of a conversation with older history: one request, shown
   * as "Loading earlier messages" until the loader finishes. */
  show(f, conversation, 600, 600);
  spin_until(loading, f);
  g_assert_true(shown(view_child(f->view, "loading_box")));
  gtk_adjustment_set_value(vadjustment(f->view), 0);
  drain_idle();
  g_assert_cmpuint(f->loads, ==, 1);

  state.has_older = FALSE;
  g_assert_true(gh_conversation_store_restore(f->store, room_id, older, &state) == conversation);
  gh_conversation_view_finish_loading_older(f->view);
  g_assert_false(gh_conversation_view_get_loading_older(f->view));
  g_assert_false(shown(view_child(f->view, "loading_box")));
  g_assert_cmpuint(timeline_length(f->view), ==, 6);
  g_assert_true(gh_timeline_item_get_message(timeline_item(f->view, 0)) ==
                g_ptr_array_index(older, 0));
  drain_idle();
  gtk_adjustment_set_value(vadjustment(f->view), 0);
  drain_idle();
  /* Nothing older remains: no more requests. */
  g_assert_cmpuint(f->loads, ==, 1);
}

/* Frames drawn since a count was started: layout has run in between. */
static gboolean
count_tick(GtkWidget *widget, GdkFrameClock *clock, gpointer data)
{
  (void)widget;
  (void)clock;
  (*(guint *)data)++;
  return G_SOURCE_CONTINUE;
}

static gboolean
ticks_reached(gpointer data)
{
  return *(guint *)data >= 6;
}

static void
wait_frames(GtkWidget *widget)
{
  guint ticks = 0;
  guint id = gtk_widget_add_tick_callback(widget, count_tick, &ticks, NULL);
  spin_until(ticks_reached, &ticks);
  gtk_widget_remove_tick_callback(widget, id);
}

/* The topmost row of `messages` wholly on screen, and where it is. */
static GhMessage *
topmost_on_screen(GhConversationView *view, GPtrArray *messages, gdouble *y)
{
  GtkWidget *scroller = view_child(view, "scroller");
  for (guint i = 0; i < messages->len; i++) {
    GhMessage *message = g_ptr_array_index(messages, i);
    GtkWidget *item = item_for(view, message);
    GhMessageRow *row = item ? item_row(item) : NULL;
    graphene_rect_t bounds;
    if (row && gtk_widget_get_mapped(GTK_WIDGET(row)) &&
        gtk_widget_compute_bounds(GTK_WIDGET(row), scroller, &bounds) &&
        bounds.origin.y >= 0) {
      *y = bounds.origin.y;
      return message;
    }
  }
  return NULL;
}

static void
assert_window_bound(GListModel *model, guint position, guint removed, guint added,
                    gpointer data)
{
  (void)position;
  (void)removed;
  (void)added;
  (void)data;
  g_assert_cmpuint(g_list_model_get_n_items(model), <=, GH_CONVERSATION_WINDOW_MAX);
}

/* Laid out, the list holds rows for the window only, never GTK's anchor range. */
static void
assert_rows_bounded(GhConversationView *view)
{
  wait_frames(GTK_WIDGET(view));
  g_autoptr(GPtrArray) items = item_widgets(view);
  g_assert_cmpuint(items->len, >, 0);
  g_assert_cmpuint(items->len, <=, GH_CONVERSATION_WINDOW_MAX);
}

/* Traverse 1,000 stored messages in both directions without retaining the
 * whole history. The fixture array stands in for the encrypted store; the
 * view sees only the GhConversation window. */
static void
test_window_long_scroll(Fixture *f, gconstpointer data)
{
  (void)data;
  const guint to_a[] = { 1, 0 };
  gint64 base = noon_today() - 100000;
  g_autoptr(GPtrArray) all = g_ptr_array_new_with_free_func(g_object_unref);
  g_autoptr(GPtrArray) page = g_ptr_array_new_with_free_func(g_object_unref);
  gboolean seen_older[1000] = { FALSE };
  gboolean seen_newer[1000] = { FALSE };
  for (guint i = 0; i < 1000; i++) {
    g_autofree gchar *body = g_strdup_printf("stored window message %u", i);
    g_ptr_array_add(all, rumor(2, to_a, base + i * 60, body, NULL));
  }
  for (guint i = 970; i < 1000; i++) {
    g_ptr_array_add(page, g_object_ref(g_ptr_array_index(all, i)));
    seen_older[i] = TRUE;
  }
  GhMessage *floor = g_ptr_array_index(all, 970);
  const gchar *room_id = gh_message_get_room_id(floor);
  GhConversationState state = {
    .accepted = TRUE,
    .has_older = TRUE,
    .floor_created_at = gh_message_get_created_at(floor),
    .floor_id = gh_message_get_rumor_id(floor),
  };
  GhConversation *conversation = gh_conversation_store_restore(f->store, room_id, page, &state);
  gh_conversation_window_enable(conversation);
  g_signal_connect(conversation, "items-changed", G_CALLBACK(assert_window_bound), NULL);
  GhConversationOpenProbe *probe = gh_conversation_open_probe_arm(f->view, TRUE);
  show(f, conversation, 480, 300);
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==,
                   GH_CONVERSATION_WINDOW_OPEN);
  /* Opening a 1,000-message history creates rows for the opening window only. */
  assert_open_binds_window(probe);
  gh_conversation_open_probe_disarm(f->view);
  GtkAdjustment *adj = vadjustment(f->view);
  gtk_adjustment_set_value(adj, gtk_adjustment_get_page_size(adj) / 4);
  wait_frames(GTK_WIDGET(f->view));
  gdouble before_y = 0;
  GhMessage *anchor = topmost_on_screen(f->view, page, &before_y);
  g_assert_nonnull(anchor);
  for (guint end = 970; end > 0;) {
    guint start = end > GH_CONVERSATION_WINDOW_PAGE ? end - GH_CONVERSATION_WINDOW_PAGE : 0;
    g_ptr_array_set_size(page, 0);
    for (guint i = start; i < end; i++) {
      g_assert_false(seen_older[i]);
      seen_older[i] = TRUE;
      g_ptr_array_add(page, g_object_ref(g_ptr_array_index(all, i)));
    }
    floor = g_ptr_array_index(all, start);
    state.has_older = start > 0;
    state.floor_created_at = gh_message_get_created_at(floor);
    state.floor_id = gh_message_get_rumor_id(floor);
    g_assert_true(gh_conversation_store_restore(f->store, room_id, page, &state) == conversation);
    g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), <=,
                     GH_CONVERSATION_WINDOW_MAX);
    if (end == 970) {
      wait_frames(GTK_WIDGET(f->view));
      GhMessageRow *row = row_for(f->view, anchor);
      graphene_rect_t bounds;
      g_assert_nonnull(row);
      g_assert_true(gtk_widget_compute_bounds(GTK_WIDGET(row),
        view_child(f->view, "scroller"), &bounds));
      g_assert_cmpfloat(fabs(bounds.origin.y - before_y), <=, 1);
    }
    end = start;
  }
  for (guint i = 0; i < 1000; i++)
    g_assert_true(seen_older[i]);
  g_assert_true(gh_conversation_get_has_newer(conversation));
  assert_rows_bounded(f->view);
  /* The oldest window is contiguous. Every adjacent newer page advances
   * exactly once, including across each far-end trim. */
  guint cursor = 0;
  for (guint i = 0; i < g_list_model_get_n_items(G_LIST_MODEL(conversation)); i++) {
    g_autoptr(GhMessage) message = g_list_model_get_item(G_LIST_MODEL(conversation), i);
    guint index = (guint)((gh_message_get_created_at(message) - base) / 60);
    seen_newer[index] = TRUE;
    cursor = index;
  }
  gboolean checked_append_anchor = FALSE;
  while (cursor < 999) {
    guint start = cursor + 1;
    guint end = MIN(start + GH_CONVERSATION_WINDOW_PAGE, 1000);
    g_ptr_array_set_size(page, 0);
    for (guint i = start; i < end; i++) {
      g_assert_false(seen_newer[i]);
      seen_newer[i] = TRUE;
      g_ptr_array_add(page, g_object_ref(g_ptr_array_index(all, i)));
    }
    g_autoptr(GPtrArray) visible_before = NULL;
    GhMessage *append_anchor = NULL;
    gdouble append_y = 0;
    if (!checked_append_anchor &&
        g_list_model_get_n_items(G_LIST_MODEL(conversation)) + page->len >
          GH_CONVERSATION_WINDOW_MAX) {
      visible_before = g_ptr_array_new_with_free_func(g_object_unref);
      guint count = g_list_model_get_n_items(G_LIST_MODEL(conversation));
      for (guint i = 0; i < count; i++)
        g_ptr_array_add(visible_before,
          g_list_model_get_item(G_LIST_MODEL(conversation), i));
      wait_frames(GTK_WIDGET(f->view));
      gdouble view_page = gtk_adjustment_get_page_size(adj);
      gtk_adjustment_set_value(adj,
        MAX(0, gtk_adjustment_get_upper(adj) - view_page * 1.1));
      wait_frames(GTK_WIDGET(f->view));
      append_anchor = topmost_on_screen(f->view, visible_before, &append_y);
      g_assert_nonnull(append_anchor);
    }
    gh_conversation_window_add_newer(conversation, page, end < 1000);
    if (append_anchor) {
      wait_frames(GTK_WIDGET(f->view));
      GhMessageRow *row = row_for(f->view, append_anchor);
      graphene_rect_t bounds;
      g_assert_nonnull(row);
      g_assert_true(gtk_widget_compute_bounds(GTK_WIDGET(row),
        view_child(f->view, "scroller"), &bounds));
      g_assert_cmpfloat(fabs(bounds.origin.y - append_y), <=, 1);
      checked_append_anchor = TRUE;
    }
    guint n = g_list_model_get_n_items(G_LIST_MODEL(conversation));
    g_assert_cmpuint(n, <=, GH_CONVERSATION_WINDOW_MAX);
    if (append_anchor)
      assert_rows_bounded(f->view);
    for (guint i = 1; i < n; i++) {
      g_autoptr(GhMessage) left = g_list_model_get_item(G_LIST_MODEL(conversation), i - 1);
      g_autoptr(GhMessage) right = g_list_model_get_item(G_LIST_MODEL(conversation), i);
      g_assert_cmpint(gh_message_compare(left, right), <, 0);
    }
    cursor = end - 1;
  }
  for (guint i = 0; i < 1000; i++)
    g_assert_true(seen_newer[i]);
  g_assert_false(gh_conversation_get_has_newer(conversation));
  g_assert_true(checked_append_anchor);
  assert_rows_bounded(f->view);
}

/* Older history is listed only as the reader reaches the top of what is
 * listed: there is no "Earlier Messages" button or action (nostrc-p15n5.2).
 * Further down nothing is asked for; at the top the older page is listed
 * above while the messages on screen stay where they are. */
static GhConversation *
older_fixture(Fixture *f, GPtrArray *older, GPtrArray *newest, GhConversationState *state)
{
  gint64 t = noon_today();
  const guint to_a[] = { 1, 0 }, to_b[] = { 2, 0 };
  for (guint i = 0; i < 30; i++) {
    g_autofree gchar *text = g_strdup_printf("newest %u", i);
    g_ptr_array_add(newest, rumor(i % 2 ? 1 : 2, i % 2 ? to_b : to_a, t + i * 600, text, NULL));
  }
  for (guint i = 0; i < 10; i++) {
    g_autofree gchar *text = g_strdup_printf("older %u", i);
    g_ptr_array_add(older, rumor(2, to_a, t - 36000 + i * 60, text, NULL));
  }
  GhMessage *floor = g_ptr_array_index(newest, 0);
  *state = (GhConversationState){
    .accepted = TRUE,
    .has_older = TRUE,
    .floor_created_at = gh_message_get_created_at(floor),
    .floor_id = gh_message_get_rumor_id(floor),
  };
  return gh_conversation_store_restore(f->store, gh_message_get_room_id(floor), newest, state);
}

static void
test_older_on_reaching_top(Fixture *f, gconstpointer data)
{
  (void)data;
  g_autoptr(GPtrArray) older = g_ptr_array_new_with_free_func(g_object_unref);
  g_autoptr(GPtrArray) newest = g_ptr_array_new_with_free_func(g_object_unref);
  GhConversationState state;
  GhConversation *conversation = older_fixture(f, older, newest, &state);
  const gchar *room_id = gh_message_get_room_id(g_ptr_array_index(newest, 0));
  show(f, conversation, 480, 300);
  gh_conversation_view_scroll_to_latest(f->view);
  spin_until(at_bottom, f->view);
  wait_frames(GTK_WIDGET(f->view));
  gh_conversation_view_set_history_loader(f->view, load_older, f, NULL);
  /* The button and its action are gone. */
  g_assert_false(gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.load-older", NULL));
  GtkAdjustment *adj = vadjustment(f->view);
  gdouble page = gtk_adjustment_get_page_size(adj);
  g_assert_cmpfloat(gtk_adjustment_get_upper(adj), >, 3 * page);

  /* Within a page of the top but not at it: nothing asked yet. */
  gtk_adjustment_set_value(adj, page * 3 / 4);
  wait_frames(GTK_WIDGET(f->view));
  g_assert_cmpuint(f->loads, ==, 0);

  /* At the top: one request; the older page is listed above and the
   * reader's place holds. */
  gtk_adjustment_set_value(adj, page / 8);
  wait_frames(GTK_WIDGET(f->view));
  gdouble before_y = 0;
  GhMessage *anchor = topmost_on_screen(f->view, newest, &before_y);
  g_assert_nonnull(anchor);
  g_assert_cmpuint(f->loads, ==, 1);
  g_assert_true(shown(view_child(f->view, "loading_box")));
  state.has_older = FALSE;
  g_assert_true(gh_conversation_store_restore(f->store, room_id, older, &state) == conversation);
  gh_conversation_view_finish_loading_older(f->view);
  g_assert_false(shown(view_child(f->view, "loading_box")));
  wait_frames(GTK_WIDGET(f->view));
  g_assert_cmpuint(g_list_model_get_n_items(G_LIST_MODEL(conversation)), ==, 40);
  GhMessageRow *row = row_for(f->view, anchor);
  g_assert_nonnull(row);
  graphene_rect_t bounds;
  g_assert_true(gtk_widget_compute_bounds(GTK_WIDGET(row), view_child(f->view, "scroller"),
                                          &bounds));
  g_assert_cmpfloat(fabs(bounds.origin.y - before_y), <=, 1);
  /* Nothing older remains: not asked for at the top. */
  gtk_adjustment_set_value(adj, 0);
  wait_frames(GTK_WIDGET(f->view));
  g_assert_cmpuint(f->loads, ==, 1);
}

static void
fail_older(GhConversationView *view, GhConversation *conversation, gpointer data)
{
  Fixture *f = data;
  g_assert_true(gh_conversation_view_get_conversation(view) == conversation);
  f->loads++;
  gh_conversation_view_fail_loading_older(view);
}

/* A failure is not retried while the reader stays at the top (that would
 * spin); leaving the top and coming back asks again. */
static void
test_older_failure_retry(Fixture *f, gconstpointer data)
{
  (void)data;
  g_autoptr(GPtrArray) older = g_ptr_array_new_with_free_func(g_object_unref);
  g_autoptr(GPtrArray) newest = g_ptr_array_new_with_free_func(g_object_unref);
  GhConversationState state;
  GhConversation *conversation = older_fixture(f, older, newest, &state);
  show(f, conversation, 480, 300);
  gh_conversation_view_scroll_to_latest(f->view);
  spin_until(at_bottom, f->view);
  wait_frames(GTK_WIDGET(f->view));
  gh_conversation_view_set_history_loader(f->view, fail_older, f, NULL);
  GtkAdjustment *adj = vadjustment(f->view);
  gdouble page = gtk_adjustment_get_page_size(adj);

  gtk_adjustment_set_value(adj, 0);
  wait_frames(GTK_WIDGET(f->view));
  g_assert_cmpuint(f->loads, ==, 1);
  g_assert_true(gh_conversation_view_get_older_failed(f->view));
  g_assert_false(shown(view_child(f->view, "loading_box")));
  gtk_adjustment_set_value(adj, 1);
  drain_idle();
  gtk_adjustment_set_value(adj, 0);
  drain_idle();
  g_assert_cmpuint(f->loads, ==, 1);

  /* Leaving the top and coming back tries again. */
  gtk_adjustment_set_value(adj, page * 2);
  wait_frames(GTK_WIDGET(f->view));
  g_assert_cmpuint(f->loads, ==, 1);
  gtk_adjustment_set_value(adj, 0);
  wait_frames(GTK_WIDGET(f->view));
  g_assert_cmpuint(f->loads, ==, 2);

  /* Another conversation (or none) starts afresh. */
  gh_conversation_view_set_conversation(f->view, NULL);
  g_assert_false(gh_conversation_view_get_older_failed(f->view));
}

/* ---- charter §7.15 states 11-13, compact width, keyboard --------------------------------- */

static void
test_states(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *m = add_dm(f->store, 2, 1, noon_today(), "see https://example.com/z");
  GhConversation *conversation = room_of(f->store, m);
  gh_conversation_mark_read(conversation);
  show(f, conversation, 600, 500);

  /* 11: the recipient has no message inbox. */
  AdwBanner *banner = view_child(f->view, "banner");
  g_assert_false(adw_banner_get_revealed(banner));
  gh_conversation_view_set_recipient_without_inbox(f->view, "Alice");
  g_assert_true(adw_banner_get_revealed(banner));
  g_assert_cmpstr(adw_banner_get_title(banner), ==, "Alice hasn't set up private messaging yet");
  gh_conversation_view_set_recipient_without_inbox(f->view, NULL);
  g_assert_false(adw_banner_get_revealed(banner));
  /* nostrc-lff5: a room where nobody has one says so, over a name. */
  gh_conversation_view_set_room_without_inbox(f->view, TRUE);
  g_assert_true(adw_banner_get_revealed(banner));
  g_assert_cmpstr(adw_banner_get_title(banner), ==,
                  "No one in this conversation has set up private messaging yet");
  gh_conversation_view_set_recipient_without_inbox(f->view, "Alice");
  g_assert_cmpstr(adw_banner_get_title(banner), ==,
                  "No one in this conversation has set up private messaging yet");
  gh_conversation_view_set_room_without_inbox(f->view, FALSE);
  g_assert_true(adw_banner_get_revealed(banner));
  g_assert_cmpstr(adw_banner_get_title(banner), ==, "Alice hasn't set up private messaging yet");
  gh_conversation_view_set_recipient_without_inbox(f->view, NULL);
  g_assert_false(adw_banner_get_revealed(banner));

  /* 12: messages waiting for Grotto, with a focusable Unlock. */
  GtkWidget *locked = view_child(f->view, "locked_row");
  GtkWidget *unlock = view_child(f->view, "unlock_button");
  g_assert_false(shown(locked));
  gh_conversation_view_set_locked_messages(f->view, 12, TRUE);
  g_assert_true(shown(locked));
  g_assert_cmpstr(text_of(view_child(f->view, "locked_label")), ==,
                  "Waiting for Grotto to unlock 12 messages");
  g_assert_true(gtk_widget_get_focusable(unlock));
  click(unlock);
  g_assert_cmpuint(f->unlocks, ==, 1);
  gh_conversation_view_set_locked_messages(f->view, 1, TRUE);
  g_assert_cmpstr(text_of(view_child(f->view, "locked_label")), ==,
                  "Waiting for Grotto to unlock 1 message");
  /* Another signer (a remote signer): the copy never names Grotto. */
  gh_conversation_view_set_locked_messages(f->view, 3, FALSE);
  g_assert_true(shown(locked));
  g_assert_cmpstr(text_of(view_child(f->view, "locked_label")), ==,
                  "Your signer hasn’t unlocked 3 messages");
  gh_conversation_view_set_locked_messages(f->view, 0, FALSE);
  g_assert_false(shown(locked));

  /* 13: an encrypted-group message that cannot be decrypted yet. */
  GhMessageRow *row = GH_MESSAGE_ROW(g_object_ref_sink(gh_message_row_new()));
  gh_message_row_set_message(row, m);
  /* Outside a view there is no preview fetcher, so no preview either. */
  g_assert_false(shown(row_child(row, "preview_box")));
  gh_message_row_set_undecryptable(row, TRUE);
  g_assert_cmpstr(text_of(row_child(row, "body_label")), ==, "Unable to decrypt yet");
  g_assert_false(shown(row_child(row, "preview_box")));
  g_assert_nonnull(strstr(gh_message_row_get_summary(row), ": Unable to decrypt yet"));
  g_assert_null(strstr(gh_message_row_get_summary(row), "example.com"));
  g_object_unref(row);

  /* 14: an encrypted-group message the group withdrew when it resolved a
   * conflict (nostrc-xrza): marked, its text gone from the bubble and the
   * summary, no preview -- live, as the mark arrives. */
  g_autofree gchar *inner = g_strdup_printf(
    "{\"kind\":9,\"pubkey\":\"%s\",\"created_at\":%" G_GINT64_FORMAT ","
    "\"tags\":[],\"content\":\"see https://example.com/x\"}", hex[2], now_seconds());
  g_autoptr(GError) bad = NULL;
  g_autoptr(GhMessage) group_message =
    gh_message_new_from_mls(hex[1], "0123456789abcdef", inner, &bad);
  g_assert_no_error(bad);
  row = GH_MESSAGE_ROW(g_object_ref_sink(gh_message_row_new()));
  gh_message_row_set_message(row, group_message);
  g_assert_cmpstr(text_of(row_child(row, "body_label")), ==, "see https://example.com/x");
  gh_message_set_withdrawn(group_message, TRUE);
  g_assert_cmpstr(text_of(row_child(row, "body_label")), ==,
                  "This message was withdrawn when the group resolved a conflict");
  g_assert_true(gtk_widget_has_css_class(row_child(row, "body_label"), "groundhog-withdrawn"));
  g_assert_false(shown(row_child(row, "preview_box")));
  g_assert_nonnull(strstr(gh_message_row_get_summary(row),
                          ": This message was withdrawn when the group resolved a conflict"));
  g_assert_null(strstr(gh_message_row_get_summary(row), "example.com"));
  g_object_unref(row);
}

static gboolean
compact_is(gpointer data)
{
  Fixture *f = data;
  return gh_conversation_view_get_compact(f->view) ==
         GPOINTER_TO_INT(g_object_get_data(G_OBJECT(f->view), "want"));
}

static void
test_compact_and_keyboard(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *m = add_dm(f->store, 1, 2, noon_today(),
                        "A longer message that wraps over more than one line in a bubble");
  GhConversation *conversation = room_of(f->store, m);
  g_object_set_data(G_OBJECT(f->view), "want", GINT_TO_POINTER(TRUE));
  show(f, conversation, 400, 500);
  /* Below 480sp: narrower bubbles (charter §7.12). */
  spin_until(compact_is, f);
  GhMessageRow *row = row_for(f->view, m);
  g_assert_cmpint(gtk_label_get_max_width_chars(row_child(row, "body_label")), ==, 32);
  int min_width = 0, min_height = 0;
  gtk_widget_measure(GTK_WIDGET(f->view), GTK_ORIENTATION_HORIZONTAL, -1, &min_width, NULL, NULL,
                     NULL);
  gtk_widget_measure(GTK_WIDGET(f->view), GTK_ORIENTATION_VERTICAL, -1, &min_height, NULL, NULL,
                     NULL);
  g_assert_cmpint(min_width, <=, 300);
  g_assert_cmpint(min_height, <=, 150);

  /* Keyboard: focusing the view focuses the list; arrows move between
   * messages and Tab stays within one (tab-behavior item). The window's
   * focus, not the focus state flags: GTK clears those whenever the window
   * is not active, and another test's window can take activation at any
   * moment (nostrc-9g6e). */
  g_assert_true(gtk_widget_grab_focus(GTK_WIDGET(f->view)));
  GtkWidget *list = GTK_WIDGET(gh_conversation_view_get_message_list(f->view));
  GtkWidget *focus = gtk_root_get_focus(gtk_widget_get_root(list));
  g_assert_nonnull(focus);
  g_assert_true(focus == list || gtk_widget_is_ancestor(focus, list));
  g_assert_true(gtk_widget_get_focusable(item_for(f->view, m)));
}

static void
test_wide_is_not_compact(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *m = add_dm(f->store, 1, 2, noon_today(), "wide");
  g_object_set_data(G_OBJECT(f->view), "want", GINT_TO_POINTER(FALSE));
  show(f, room_of(f->store, m), 900, 500);
  spin_until(compact_is, f);
  g_assert_cmpint(gtk_label_get_max_width_chars(row_child(row_for(f->view, m), "body_label")), ==,
                  60);
}

static void
test_day_format(void)
{
  g_autoptr(GTimeZone) zone = g_time_zone_new_local();
  g_autoptr(GDateTime) now = g_date_time_new(zone, 2026, 9, 28, 9, 30, 0);
  g_autoptr(GDateTime) early = g_date_time_new(zone, 2026, 9, 28, 0, 5, 0);
  g_autofree gchar *today = gh_conversation_view_format_day(early, now);
  g_assert_cmpstr(today, ==, "Today");
  g_autoptr(GDateTime) late = g_date_time_new(zone, 2026, 9, 27, 23, 55, 0);
  g_autofree gchar *yesterday = gh_conversation_view_format_day(late, now);
  g_assert_cmpstr(yesterday, ==, "Yesterday");
  g_autoptr(GDateTime) three = g_date_time_add_days(now, -3);
  g_autofree gchar *weekday = g_date_time_format(three, "%A");
  g_autofree gchar *three_days = gh_conversation_view_format_day(three, now);
  g_assert_cmpstr(three_days, ==, weekday);
  g_autoptr(GDateTime) month = g_date_time_add_days(now, -30);
  g_autofree gchar *expected = g_date_time_format(month, "%A, %-d %B");
  g_autofree gchar *this_year = gh_conversation_view_format_day(month, now);
  g_assert_cmpstr(this_year, ==, expected);
  g_autoptr(GDateTime) last_year = g_date_time_add_years(now, -1);
  g_autofree gchar *expected_year = g_date_time_format(last_year, "%-d %B %Y");
  g_autofree gchar *other_year = gh_conversation_view_format_day(last_year, now);
  g_assert_cmpstr(other_year, ==, expected_year);
}


/* ---- screenshots (opt-in evidence) ------------------------------------------------------ */

static void
on_shot_contents(GdkPaintable *paintable, GskRenderNode **node)
{
  if (*node)
    return;
  GtkSnapshot *snapshot = gtk_snapshot_new();
  gdk_paintable_snapshot(paintable, snapshot,
                         gdk_paintable_get_intrinsic_width(paintable),
                         gdk_paintable_get_intrinsic_height(paintable));
  *node = gtk_snapshot_free_to_node(snapshot);
}

static gboolean
shot_node_ready(gpointer data)
{
  return *(GskRenderNode **)data != NULL;
}

/* A queued redraw clears GTK's cached node even on a mapped, allocated
 * widget. Observe the paintable before requesting a draw and capture its
 * nonempty contents on invalidation, not merely on a frame-clock tick.
 * Keep that node: a later redraw must not invalidate the screenshot. */
static GskRenderNode *
shot_node(GtkWidget *widget)
{
  g_assert_true(gtk_widget_get_mapped(widget));
  g_autoptr(GdkPaintable) paintable = gtk_widget_paintable_new(widget);
  GskRenderNode *node = NULL;
  gulong handler = g_signal_connect(paintable, "invalidate-contents",
                                    G_CALLBACK(on_shot_contents), &node);
  gtk_widget_queue_draw(widget);
  spin_until(shot_node_ready, &node);
  g_signal_handler_disconnect(paintable, handler);
  return node;
}

/* The window as drawn, plus an open popover (a surface of its own) where
 * it sits, like a screenshot of the screen. */
static void
save_png_path(GtkWidget *window, GtkWidget *popover, const char *path)
{
  g_autoptr(GskRenderNode) window_node = shot_node(window);
  g_autoptr(GskRenderNode) popover_node =
    popover && gtk_widget_get_mapped(popover) ? shot_node(popover) : NULL;
  GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(window));
  int width = gdk_surface_get_width(surface);
  int height = gdk_surface_get_height(surface);
  double wx = 0, wy = 0;
  gtk_native_get_surface_transform(GTK_NATIVE(window), &wx, &wy);
  GtkSnapshot *snapshot = gtk_snapshot_new();
  gtk_snapshot_save(snapshot);
  gtk_snapshot_translate(snapshot, &GRAPHENE_POINT_INIT(wx, wy));
  gtk_snapshot_append_node(snapshot, window_node);
  gtk_snapshot_restore(snapshot);
  if (popover_node) {
    GdkSurface *popup = gtk_native_get_surface(GTK_NATIVE(popover));
    double px = 0, py = 0;
    gtk_native_get_surface_transform(GTK_NATIVE(popover), &px, &py);
    gtk_snapshot_save(snapshot);
    gtk_snapshot_translate(snapshot,
                           &GRAPHENE_POINT_INIT(gdk_popup_get_position_x(GDK_POPUP(popup)) + px,
                                                gdk_popup_get_position_y(GDK_POPUP(popup)) + py));
    gtk_snapshot_append_node(snapshot, popover_node);
    gtk_snapshot_restore(snapshot);
  }
  g_autoptr(GskRenderNode) node = gtk_snapshot_free_to_node(snapshot);
  g_assert_nonnull(node);
  GskRenderer *renderer = gtk_native_get_renderer(GTK_NATIVE(window));
  g_autoptr(GdkTexture) texture =
    gsk_renderer_render_texture(renderer, node, &GRAPHENE_RECT_INIT(0, 0, width, height));
  g_assert_true(gdk_texture_save_to_png(texture, path));
  g_test_message("saved %s (%dx%d)", path, width, height);
}

static void
save_png(GtkWidget *window, GtkWidget *popover, const char *dir, const char *name)
{
  g_autofree char *path = g_strdup_printf("%s/groundhog-g12-%s.png", dir, name);
  save_png_path(window, popover, path);
}

/* nostrc-p15n5.1 (owner report): a bot's kind-14 DM with a GFM table, as
 * sent (padded cells, long delimiter runs, leading blank lines, a table
 * right after a line of text), through the real GhMessageRow. */
static const gchar *const bot_table_body =
  "\n\nAll cron jobs now on gpt-5.6-sol \xe2\x9c\x85\n"
  "\n"
  "| Job                 | Was (broken)              | Now                                                               |\n"
  "| ------------------- | ------------------------- | ----------------------------------------------------------------- |\n"
  "| LN Node Alert (2hr) | openai/gpt-5.4-mini (401) | gpt-5.6-sol \xe2\x80\x94 manually triggered run just succeeded and delivered |\n"
  "| LN Node Daily       | openai/gpt-5.4-mini       | gpt-5.6-sol                                                       |\n";

static const gchar *const bot_table_tight_body =
  "Summary:\r\n"
  "| Job | Was (broken) | Now |  \r\n"
  "| --- | --- | --- |\r\n"
  "| LN Node Daily | openai/gpt-5.4-mini | gpt-5.6-sol |\r\n";

static void
on_table_painted(GdkFrameClock *clock, gboolean *painted)
{
  (void)clock;
  *painted = TRUE;
}

static gboolean
is_true(gpointer data)
{
  return *(gboolean *)data;
}

static void
maybe_save_table_png(Fixture *f, const char *name)
{
  const char *dir = g_getenv("GROUNDHOG_TABLE_SCREENSHOTS");
  if (!dir) return;
  drain_idle();
  gboolean painted = FALSE;
  GdkFrameClock *clock = gtk_widget_get_frame_clock(GTK_WIDGET(f->window));
  gulong handler = g_signal_connect(clock, "after-paint", G_CALLBACK(on_table_painted), &painted);
  gtk_widget_queue_draw(GTK_WIDGET(f->window));
  spin_until(is_true, &painted);
  g_signal_handler_disconnect(clock, handler);
  save_png(GTK_WIDGET(f->window), NULL, dir, name);
}

static GtkWidget *
find_type(GtkWidget *root, GType type)
{
  if (G_TYPE_CHECK_INSTANCE_TYPE(root, type))
    return root;
  for (GtkWidget *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child)) {
    GtkWidget *found = find_type(child, type);
    if (found)
      return found;
  }
  return NULL;
}

static GListModel *
fixture_live_feed(GObject *source, const gchar *room)
{
  return g_strcmp0(g_object_get_data(source, "fixture-room"), room) == 0 ?
    G_LIST_MODEL(g_object_ref(source)) : NULL;
}

static GhAgentActivityPresentation *
live_presentation(gint64 at, const gchar *text)
{
  GhAgentActivityPresentation *p = g_new0(GhAgentActivityPresentation, 1);
  p->type = GH_AGENT_ACTIVITY_REASONING;
  p->created_at = at;
  p->anchor_id = g_strdup("reasoning-root");
  p->turn_id = g_strdup("test-turn");
  p->request_id = g_strdup("test-request");
  p->wire_seq = 1;
  p->live_deadline = g_get_real_time() + 60 * G_USEC_PER_SEC;
  p->fallback = g_strdup(text);
  return p;
}

static void
test_live_activity_row(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 at = noon_today();
  GhMessage *message = add_dm(f->store, 1, 2, at, "Hello");
  GhConversation *room = room_of(f->store, message);
  const gchar *room_id = gh_conversation_get_room_id(room);
  gh_conversation_mark_read(room);
  g_autoptr(GListStore) feed = g_list_store_new(GH_TYPE_AGENT_ACTIVITY_ITEM);
  g_object_set_data_full(G_OBJECT(feed), "fixture-room", g_strdup(room_id), g_free);
  g_autoptr(GhAgentActivityItem) item = gh_agent_activity_item_new(GH_AGENT_ACTIVITY_NIP17,
    room_id, gh_message_get_sender(message), "reasoning-root");
  gh_agent_activity_item_replace_presentation(item, live_presentation(at - 5, "https://example.invalid/"));
  g_list_store_append(feed, item);
  gh_conversation_view_set_live_feed_source(f->view, G_OBJECT(feed), fixture_live_feed);
  gh_conversation_view_set_conversation(f->view, room);
  gtk_window_set_default_size(f->window, 680, 680);
  gtk_window_present(f->window);
  spin_until(is_mapped, f);
  drain_idle();
  g_assert_cmpuint(timeline_length(f->view), ==, 2);
  GhTimelineItem *live = timeline_item(f->view, 1); /* no durable anchor: last slot */
  g_assert_true(gh_timeline_item_get_activity(live) == item);
  g_assert_null(gh_timeline_item_get_message(live));
  GhTimelineRow *row = bound_activity_row(f->view, live);
  g_assert_nonnull(row);
  g_assert_cmpstr(gh_timeline_row_get_summary(row), ==, "Thinking…");
  GtkExpander *expander = GTK_EXPANDER(find_type(GTK_WIDGET(row), GTK_TYPE_EXPANDER));
  g_assert_nonnull(expander);
  GtkLabel *label = GTK_LABEL(gtk_expander_get_child(expander));
  g_assert_false(gtk_expander_get_expanded(expander));
  g_assert_cmpstr(gtk_label_get_text(label), ==, "");
  gtk_expander_set_expanded(expander, TRUE);
  g_assert_cmpstr(gtk_label_get_text(label), ==, "https://example.invalid/");
  g_assert_false(gtk_label_get_selectable(label));
  g_assert_false(gtk_label_get_use_markup(label));
  gh_agent_activity_item_replace_presentation(item, live_presentation(at - 5, "New snapshot"));
  g_assert_true(timeline_item(f->view, 1) == live);
  g_assert_cmpstr(gtk_label_get_text(label), ==, "New snapshot");
  gtk_expander_set_expanded(expander, FALSE);
  g_assert_cmpstr(gtk_label_get_text(label), ==, "");
  g_assert_cmpuint(gh_conversation_get_unread_count(room), ==, 0);
  gh_agent_activity_item_replace_presentation(item, NULL);
  g_list_store_remove_all(feed);
  g_assert_cmpuint(timeline_length(f->view), ==, 1);
  gh_conversation_view_set_live_feed_source(f->view, NULL, NULL);
}

/* The row's table grid once rendered (the body is parsed off the bind path). */
static GtkGrid *
row_table(GhMessageRow *row)
{
  GtkWidget *blocks = find_named_widget(GTK_WIDGET(row), "body_blocks");
  if (!blocks || !gtk_widget_get_visible(blocks))
    return NULL;
  GtkWidget *grid = find_type(blocks, GTK_TYPE_GRID);
  return grid ? GTK_GRID(grid) : NULL;
}

static gboolean
row_has_table(gpointer data)
{
  return row_table(GH_MESSAGE_ROW(data)) != NULL;
}

static const gchar *
cell_text(GtkGrid *grid, int column, int row)
{
  GtkWidget *cell = gtk_grid_get_child_at(grid, column, row);
  g_assert_true(GTK_IS_LABEL(cell));
  return gtk_label_get_text(GTK_LABEL(cell));
}

/* No label of the body shows Markdown table syntax or a monospace grid. */
static void
assert_no_table_syntax(GtkWidget *root)
{
  if (GTK_IS_LABEL(root)) {
    const gchar *text = gtk_label_get_text(GTK_LABEL(root));
    g_assert_null(strstr(text, "|"));
    g_assert_null(strstr(text, "\xe2\x94\x82")); /* │ */
    g_assert_null(strstr(text, "---"));
    g_assert_null(strstr(text, "\xe2\x94\x80")); /* ─ */
  }
  for (GtkWidget *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child))
    assert_no_table_syntax(child);
}

static void
assert_bot_table(GhMessageRow *row, const gchar *intro)
{
  spin_until(row_has_table, row);
  GtkLabel *body = row_child(row, "body_label");
  g_assert_cmpstr(gtk_label_get_text(body), ==, intro);
  GtkGrid *grid = row_table(row);
  g_assert_cmpstr(cell_text(grid, 0, 0), ==, "Job");
  g_assert_cmpstr(cell_text(grid, 1, 0), ==, "Was (broken)");
  g_assert_cmpstr(cell_text(grid, 2, 0), ==, "Now");
  g_assert_true(gtk_widget_has_css_class(gtk_grid_get_child_at(grid, 0, 0), "header"));
  g_assert_null(gtk_grid_get_child_at(grid, 3, 0));
  g_assert_true(gtk_label_get_selectable(GTK_LABEL(gtk_grid_get_child_at(grid, 0, 1))));
  assert_no_table_syntax(GTK_WIDGET(row));
}

/* Every cell of a body row lies inside the bubble: nothing is cut off. */
static gboolean
table_mapped(gpointer data)
{
  GtkGrid *grid = row_table(GH_MESSAGE_ROW(data));
  return grid && gtk_widget_get_mapped(GTK_WIDGET(grid)) &&
         gtk_widget_get_width(GTK_WIDGET(grid)) > 0;
}

static void
assert_cells_inside_bubble(GhMessageRow *row, int table_row)
{
  spin_until(table_mapped, row);
  drain_idle();
  GtkGrid *grid = row_table(row);
  GtkWidget *bubble = row_child(row, "bubble");
  graphene_rect_t cell_bounds;
  for (int c = 0; c < 3; c++) {
    GtkWidget *cell = gtk_grid_get_child_at(grid, c, table_row);
    g_assert_true(gtk_widget_get_mapped(cell));
    g_assert_true(gtk_widget_compute_bounds(cell, bubble, &cell_bounds));
    g_assert_cmpfloat(cell_bounds.origin.x, >=, 0);
    g_assert_cmpfloat(cell_bounds.origin.x + cell_bounds.size.width, <=,
                      gtk_widget_get_width(bubble));
  }
  /* The bubble fits the view: the table never widens the conversation. */
  GtkWidget *view = gtk_widget_get_ancestor(bubble, GH_TYPE_CONVERSATION_VIEW);
  graphene_rect_t bubble_bounds;
  g_assert_true(gtk_widget_compute_bounds(bubble, view, &bubble_bounds));
  g_assert_cmpfloat(bubble_bounds.origin.x + bubble_bounds.size.width, <=,
                    gtk_widget_get_width(view));
  int view_min = 0;
  gtk_widget_measure(view, GTK_ORIENTATION_HORIZONTAL, -1, &view_min, NULL, NULL, NULL);
  g_assert_cmpint(view_min, <=, gtk_widget_get_width(view));
  /* The bubble is as tall as its content, not stretched by measuring. */
  g_assert_cmpint(gtk_widget_get_height(bubble), <, 600);
}

static gboolean
view_is_compact(gpointer data)
{
  return gh_conversation_view_get_compact(GH_CONVERSATION_VIEW(data));
}

static void
test_markdown_table_real(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), bot_table_body);
  show(f, room_of(f->store, message), 700, 600);
  GhMessageRow *row = row_for(f->view, message);
  assert_bot_table(row, "All cron jobs now on gpt-5.6-sol \xe2\x9c\x85");
  GtkGrid *grid = row_table(row);
  g_assert_cmpstr(cell_text(grid, 0, 1), ==, "LN Node Alert (2hr)");
  g_assert_cmpstr(cell_text(grid, 1, 1), ==, "openai/gpt-5.4-mini (401)");
  g_assert_cmpstr(cell_text(grid, 2, 1), ==,
                  "gpt-5.6-sol \xe2\x80\x94 manually triggered run just succeeded and delivered");
  g_assert_cmpstr(cell_text(grid, 0, 2), ==, "LN Node Daily");
  g_assert_cmpstr(cell_text(grid, 1, 2), ==, "openai/gpt-5.4-mini");
  g_assert_cmpstr(cell_text(grid, 2, 2), ==, "gpt-5.6-sol");
  g_assert_null(gtk_grid_get_child_at(grid, 0, 3));
  assert_cells_inside_bubble(row, 1);
  maybe_save_table_png(f, "after-700");
  /* Copy keeps the whole message as text. */
  copy_message(row);
  g_assert_nonnull(f->copied);
  g_assert_nonnull(strstr(f->copied, "All cron jobs now on gpt-5.6-sol"));
  g_assert_nonnull(strstr(f->copied, "LN Node Daily"));
  g_assert_nonnull(strstr(f->copied, "manually triggered run"));
}

/* Compact width: the cells wrap narrower; still a table, still inside. */
static void
test_markdown_table_compact(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), bot_table_body);
  show(f, room_of(f->store, message), 360, 600);
  spin_until(view_is_compact, f->view);
  GhMessageRow *row = row_for(f->view, message);
  assert_bot_table(row, "All cron jobs now on gpt-5.6-sol \xe2\x9c\x85");
  assert_cells_inside_bubble(row, 1);
  maybe_save_table_png(f, "after-compact");
}

/* CRLF lines, trailing spaces and a table straight after a line of text. */
static void
test_markdown_table_tight(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), bot_table_tight_body);
  show(f, room_of(f->store, message), 700, 600);
  GhMessageRow *row = row_for(f->view, message);
  assert_bot_table(row, "Summary:");
  GtkGrid *grid = row_table(row);
  g_assert_cmpstr(cell_text(grid, 0, 1), ==, "LN Node Daily");
  g_assert_null(gtk_grid_get_child_at(grid, 0, 2));
}

/* A body that starts with a table has no empty line above it, alignment
 * follows the delimiter row, and a row rebound to plain text has no table. */
static void
test_markdown_table_only(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *table = add_dm(f->store, 2, 1, noon_today(),
                            "| Job | Was (broken) | Now |\n| :-- | --: | :-: |\n"
                            "| LN Node Daily | openai/gpt-5.4-mini | gpt-5.6-sol |\n\nafter");
  GhMessage *plain = add_dm(f->store, 2, 1, noon_today() + 1, "plain | text");
  show(f, room_of(f->store, table), 700, 600);
  GhMessageRow *row = row_for(f->view, table);
  spin_until(row_has_table, row);
  GtkWidget *body = row_child(row, "body_label");
  g_assert_false(gtk_widget_get_child_visible(body));
  GtkGrid *grid = row_table(row);
  g_assert_cmpfloat(gtk_label_get_xalign(GTK_LABEL(gtk_grid_get_child_at(grid, 1, 1))), ==, 1.0);
  g_assert_cmpfloat(gtk_label_get_xalign(GTK_LABEL(gtk_grid_get_child_at(grid, 2, 1))), ==, 0.5);
  GtkWidget *blocks = find_named_widget(GTK_WIDGET(row), "body_blocks");
  GtkWidget *last = gtk_widget_get_last_child(blocks);
  g_assert_true(GTK_IS_LABEL(last));
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(last)), ==, "after");
  gh_message_row_set_message(row, plain);
  drain_idle();
  g_assert_true(gtk_widget_get_child_visible(body));
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(body)), ==, "plain | text");
  g_assert_false(gtk_widget_get_visible(blocks));
  g_assert_null(gtk_widget_get_first_child(blocks));
}

/* nostrc-p15n5.1, second report: the owner's bot table ("Final stack on dual
 * P40s"), whose row 4 is wider than the header, after a bold line and two
 * blank lines, with "~" in cells. eol is the line terminator. */
static gchar *
p40_body(const gchar *eol, const gchar *space)
{
  g_autoptr(GString) text = g_string_new(NULL);
  static const gchar *const lines[] = {
    "Both servers are up and humming:", "", "**Final stack on dual P40s:**", "", "",
    "| Port | Model                     | VRAM              | Speed      |",
    "| ---- | ------------------------- | ----------------- | ---------- |",
    "| 8080 | Gemma 4 26B A4B + DSpark  | ~35 GB            | 45.7 tok/s |",
    "| 8081 | Phi-4-reasoning-plus Q4_K_M | ~5 GB (20/40 layers GPU) | 7.3 tok/s  |",
    "", "~6 GB free headroom.", NULL,
  };
  for (guint i = 0; lines[i]; i++) {
    g_string_append(text, lines[i]);
    if (lines[i + 1])
      g_string_append(text, eol);
  }
  if (space)
    g_string_replace(text, "| ", space, 0);
  return g_string_free(g_steal_pointer(&text), FALSE);
}

static void
assert_p40_table(Fixture *f, GhMessage *message, const gchar *shot)
{
  GhMessageRow *row = row_for(f->view, message);
  spin_until(row_has_table, row);
  GtkLabel *body = row_child(row, "body_label");
  g_assert_cmpstr(gtk_label_get_text(body), ==,
                  "Both servers are up and humming:\n\nFinal stack on dual P40s:");
  GtkGrid *grid = row_table(row);
  static const gchar *const cells[3][4] = {
    { "Port", "Model", "VRAM", "Speed" },
    { "8080", "Gemma 4 26B A4B + DSpark", "~35 GB", "45.7 tok/s" },
    { "8081", "Phi-4-reasoning-plus Q4_K_M", "~5 GB (20/40 layers GPU)", "7.3 tok/s" },
  };
  for (int r = 0; r < 3; r++)
    for (int c = 0; c < 4; c++)
      g_assert_cmpstr(cell_text(grid, c, r), ==, cells[r][c]);
  g_assert_null(gtk_grid_get_child_at(grid, 4, 0));
  g_assert_null(gtk_grid_get_child_at(grid, 0, 3));
  GtkWidget *blocks = find_named_widget(GTK_WIDGET(row), "body_blocks");
  GtkWidget *after = gtk_widget_get_last_child(blocks);
  g_assert_true(GTK_IS_LABEL(after));
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(after)), ==, "~6 GB free headroom.");
  assert_no_table_syntax(GTK_WIDGET(row));
  assert_cells_inside_bubble(row, 2);
  maybe_save_table_png(f, shot);
  /* Copy gives the text as shown, the table as tab-separated rows. */
  g_clear_pointer(&f->copied, g_free);
  copy_message(row);
  g_assert_cmpstr(f->copied, ==,
                  "Both servers are up and humming:\n\nFinal stack on dual P40s:\n\n"
                  "Port\tModel\tVRAM\tSpeed\n"
                  "8080\tGemma 4 26B A4B + DSpark\t~35 GB\t45.7 tok/s\n"
                  "8081\tPhi-4-reasoning-plus Q4_K_M\t~5 GB (20/40 layers GPU)\t7.3 tok/s\n\n"
                  "~6 GB free headroom.");
}

/* Line terminators other than LF (CR, U+2028, U+2029, NEL), which Pango
 * shows as line breaks, end table lines too; so do CRLF and LF. */
static void
test_markdown_table_line_ends(Fixture *f, gconstpointer data)
{
  (void)data;
  static const struct { const gchar *eol, *shot; } ends[] = {
    { "\n", "p40-lf" }, { "\r\n", "p40-crlf" }, { "\r", "p40-cr" },
    { "\xe2\x80\xa8", "p40-u2028" }, { "\xe2\x80\xa9", "p40-u2029" }, { "\xc2\x85", "p40-nel" },
  };
  for (guint i = 0; i < G_N_ELEMENTS(ends); i++) {
    g_autofree gchar *body = p40_body(ends[i].eol, NULL);
    GhMessage *message = add_dm(f->store, 2, 1, noon_today() + i, body);
    if (i == 0)
      show(f, room_of(f->store, message), 700, 800);
    g_test_message("line end %s", ends[i].shot);
    assert_p40_table(f, message, ends[i].shot);
  }
}

/* No-break, narrow no-break and zero-width spaces and tabs around pipes. */
static void
test_markdown_table_blanks(Fixture *f, gconstpointer data)
{
  (void)data;
  static const gchar *const blanks[] = {
    "|\xc2\xa0", "|\xe2\x80\xaf", "|\t", "|\xe2\x80\x8b ", "|\xef\xbb\xbf ",
  };
  for (guint i = 0; i < G_N_ELEMENTS(blanks); i++) {
    g_autofree gchar *body = p40_body("\n", blanks[i]);
    GhMessage *message = add_dm(f->store, 2, 1, noon_today() + i, body);
    if (i == 0)
      show(f, room_of(f->store, message), 700, 800);
    assert_p40_table(f, message, i == 0 ? "p40-nbsp" : "p40-blank");
  }
}

static void
capture_table_debug(const gchar *domain, GLogLevelFlags level, const gchar *message,
                    gpointer data)
{
  if ((level & G_LOG_LEVEL_DEBUG) && g_str_has_prefix(message, "Groundhog found no Markdown table")) {
    g_free(*(gchar **)data);
    *(gchar **)data = g_strdup(message);
    return;
  }
  g_log_default_handler(domain, level, message, NULL);
}

static gboolean
string_set(gpointer data)
{
  return *(gchar **)data != NULL;
}

/* Pipe lines that are not a table say why in an opt-in debug log, by line,
 * cell count and code point, never with the message text. */
static void
test_markdown_table_explained(Fixture *f, gconstpointer data)
{
  (void)data;
  g_autofree gchar *logged = NULL;
  g_log_set_debug_enabled(TRUE);
  GLogFunc previous = g_log_set_default_handler(capture_table_debug, &logged);
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), "| Port | Speed |\n| === | --- |\n");
  show(f, room_of(f->store, message), 700, 600);
  GhMessageRow *row = row_for(f->view, message);
  spin_until(string_set, &logged);
  g_log_set_default_handler(previous, NULL);
  g_log_set_debug_enabled(FALSE);
  g_autofree gchar *expected = g_strdup_printf(
    "Groundhog found no Markdown table in message %.8s: line 1 has 2 cells but cell 1 of "
    "the next line has U+003D, not '-' or ':'", gh_message_get_rumor_id(message));
  g_assert_cmpstr(logged, ==, expected);
  g_assert_null(strstr(logged, "Port"));
  g_assert_null(row_table(row));
}

/* ---- fenced tables and code blocks ------------------------------------------------ */

/* The owner's bot message: its Markdown table inside a code fence. */
static const gchar *const fenced_bot_body =
  "**Muse Glimmer IQ3_M + dflash speculator** \xe2\x80\x94 loaded and running on port **8080**:\n"
  "\n"
  "```\n"
  "| Metric     | Value                          |\n"
  "| ---------- | ------------------------------ |\n"
  "| Gen speed  | 22.3 tok/s                     |\n"
  "| Prompt     | 28.3 tok/s                     |\n"
  "| VRAM       | 17.0 + 15.8 = ~33 GB           |\n"
  "| Speculator | dflash, n_max=3, block_size=16 |\n"
  "```\n"
  "\n"
  "Also a vision model \xe2\x80\x94 ...";

/* A wide five-column table with ragged widths, in a ~~~ fence with blank
 * lines around and inside it. */
static const gchar *const fenced_wide_body =
  "Relays I checked:\n"
  "\n"
  "\n"
  "~~~\n"
  "\n"
  "| # | Pubkey (short) | Operator | Location | Notes |\n"
  "|---|----------------|----------|----------|-------|\n"
  "| 1 | 3bf0c63fcb93\xe2\x80\xa6 | Damus | US-East (Virginia) | paid relay, fast, NIP-42 auth required for writes |\n"
  "| 2 | 82341f882b6e\xe2\x80\xa6 | nos.lol | Germany | free |\n"
  "| 3 | 32e1827635\xe2\x80\xa6 | Primal | US-West | caching service, read-heavy; rate-limits bursts above 30 req/s |\n"
  "\n"
  "~~~\n"
  "\n"
  "That's all three.";

#define LONG_CODE_LINE \
  "curl -sS --retry 5 --retry-delay 2 -H 'Accept: application/nostr+json' " \
  "https://relay.example.org/a/very/long/path/that/keeps/going/and/going?with=query&and=more&until=it&is=far&wider=than&any=bubble"

static const gchar *const code_body =
  "Run this:\n\n```sh\n" LONG_CODE_LINE "\n\n  ls -la   | grep  x\n```\nDone.";

static void
fenced_shot(Fixture *f, const char *name)
{
  const char *prefix = g_getenv("GROUNDHOG_FENCED_SCREENSHOTS");
  if (!prefix) return;
  drain_idle();
  gboolean painted = FALSE;
  GdkFrameClock *clock = gtk_widget_get_frame_clock(GTK_WIDGET(f->window));
  gulong handler = g_signal_connect(clock, "after-paint", G_CALLBACK(on_table_painted), &painted);
  gtk_widget_queue_draw(GTK_WIDGET(f->window));
  spin_until(is_true, &painted);
  g_signal_handler_disconnect(clock, handler);
  g_autofree char *path = g_strdup_printf("%s-%s.png", prefix, name);
  save_png_path(GTK_WIDGET(f->window), NULL, path);
}

static gboolean
body_rendered(gpointer data)
{
  GhMessageRow *row = data;
  GtkWidget *blocks = find_named_widget(GTK_WIDGET(row), "body_blocks");
  return *gtk_label_get_text(GTK_LABEL(row_child(row, "body_label"))) ||
         (blocks && gtk_widget_get_visible(blocks));
}

/* Shows @body at @width and returns its row once rendered and painted (and
 * saves a screenshot named @shot when asked). */
static GhMessageRow *
show_body(Fixture *f, const gchar *body, int width, const char *shot)
{
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), body);
  show(f, room_of(f->store, message), width, 600);
  if (width < 400)
    spin_until(view_is_compact, f->view);
  GhMessageRow *row = row_for(f->view, message);
  spin_until(body_rendered, row);
  fenced_shot(f, shot);
  return row;
}

static void
assert_fenced_bot(Fixture *f, int width, const char *shot)
{
  g_autofree gchar *logged = NULL;
  g_log_set_debug_enabled(TRUE);
  GLogFunc previous = g_log_set_default_handler(capture_table_debug, &logged);
  GhMessageRow *row = show_body(f, fenced_bot_body, width, shot);
  spin_until(row_has_table, row);
  g_log_set_default_handler(previous, NULL);
  g_log_set_debug_enabled(FALSE);
  /* The debug log no longer reports a fenced table. */
  g_assert_null(logged);
  g_assert_cmpstr(gtk_label_get_text(row_child(row, "body_label")), ==,
                  "Muse Glimmer IQ3_M + dflash speculator \xe2\x80\x94 loaded and running on port 8080:");
  GtkGrid *grid = row_table(row);
  static const gchar *const cells[5][2] = {
    { "Metric", "Value" }, { "Gen speed", "22.3 tok/s" }, { "Prompt", "28.3 tok/s" },
    { "VRAM", "17.0 + 15.8 = ~33 GB" }, { "Speculator", "dflash, n_max=3, block_size=16" },
  };
  for (int r = 0; r < 5; r++)
    for (int c = 0; c < 2; c++)
      g_assert_cmpstr(cell_text(grid, c, r), ==, cells[r][c]);
  g_assert_null(gtk_grid_get_child_at(grid, 2, 0));
  g_assert_null(gtk_grid_get_child_at(grid, 0, 5));
  g_assert_true(gtk_widget_has_css_class(gtk_grid_get_child_at(grid, 0, 0), "header"));
  GtkWidget *blocks = find_named_widget(GTK_WIDGET(row), "body_blocks");
  g_assert_null(find_type(blocks, GTK_TYPE_SCROLLED_WINDOW)); /* not code */
  GtkWidget *after = gtk_widget_get_last_child(blocks);
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(after)), ==, "Also a vision model \xe2\x80\x94 ...");
  assert_no_table_syntax(GTK_WIDGET(row));
  /* Copy gives the table as it was written. */
  g_clear_pointer(&f->copied, g_free);
  copy_message(row);
  g_assert_cmpstr(f->copied, ==,
                  "Muse Glimmer IQ3_M + dflash speculator \xe2\x80\x94 loaded and running on port 8080:\n\n"
                  "| Metric     | Value                          |\n"
                  "| ---------- | ------------------------------ |\n"
                  "| Gen speed  | 22.3 tok/s                     |\n"
                  "| Prompt     | 28.3 tok/s                     |\n"
                  "| VRAM       | 17.0 + 15.8 = ~33 GB           |\n"
                  "| Speculator | dflash, n_max=3, block_size=16 |\n\n"
                  "Also a vision model \xe2\x80\x94 ...");
  spin_until(table_mapped, row);
  drain_idle();
  graphene_rect_t bounds;
  GtkWidget *bubble = row_child(row, "bubble");
  for (int r = 0; r < 5; r++)
    for (int c = 0; c < 2; c++) {
      g_assert_true(gtk_widget_compute_bounds(gtk_grid_get_child_at(grid, c, r), bubble, &bounds));
      g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, gtk_widget_get_width(bubble));
    }
  g_assert_cmpint(gtk_widget_get_height(bubble), <, 600);
}

static void
test_fenced_table(Fixture *f, gconstpointer data)
{
  (void)data;
  assert_fenced_bot(f, 700, "bot-700");
}

static void
test_fenced_table_compact(Fixture *f, gconstpointer data)
{
  (void)data;
  assert_fenced_bot(f, 360, "bot-compact");
}

static void
assert_fenced_wide(Fixture *f, int width, const char *shot)
{
  GhMessageRow *row = show_body(f, fenced_wide_body, width, shot);
  spin_until(row_has_table, row);
  g_assert_cmpstr(gtk_label_get_text(row_child(row, "body_label")), ==, "Relays I checked:");
  GtkGrid *grid = row_table(row);
  static const gchar *const header[] = { "#", "Pubkey (short)", "Operator", "Location", "Notes" };
  for (int c = 0; c < 5; c++)
    g_assert_cmpstr(cell_text(grid, c, 0), ==, header[c]);
  g_assert_cmpstr(cell_text(grid, 3, 1), ==, "US-East (Virginia)");
  g_assert_cmpstr(cell_text(grid, 4, 3),
                  ==, "caching service, read-heavy; rate-limits bursts above 30 req/s");
  g_assert_null(gtk_grid_get_child_at(grid, 0, 4));
  assert_no_table_syntax(GTK_WIDGET(row));
  spin_until(table_mapped, row);
  drain_idle();
  GtkWidget *bubble = row_child(row, "bubble");
  graphene_rect_t bounds;
  for (int r = 0; r < 4; r++)
    for (int c = 0; c < 5; c++) {
      g_assert_true(gtk_widget_compute_bounds(gtk_grid_get_child_at(grid, c, r), bubble, &bounds));
      g_assert_cmpfloat(bounds.origin.x, >=, 0);
      g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, gtk_widget_get_width(bubble));
    }
  GtkWidget *view = gtk_widget_get_ancestor(bubble, GH_TYPE_CONVERSATION_VIEW);
  g_assert_true(gtk_widget_compute_bounds(bubble, view, &bounds));
  g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, gtk_widget_get_width(view));
  /* As tall as its wrapped cells (five narrow columns wrap a lot when
   * compact), not stretched by measuring. */
  g_assert_cmpint(gtk_widget_get_height(bubble), <, width < 400 ? 1200 : 600);
}

static void
test_fenced_table_wide(Fixture *f, gconstpointer data)
{
  (void)data;
  assert_fenced_wide(f, 700, "wide-700");
}

static void
test_fenced_table_wide_compact(Fixture *f, gconstpointer data)
{
  (void)data;
  assert_fenced_wide(f, 360, "wide-compact");
}

static GtkScrolledWindow *
row_code(GhMessageRow *row)
{
  GtkWidget *blocks = find_named_widget(GTK_WIDGET(row), "body_blocks");
  if (!blocks || !gtk_widget_get_visible(blocks))
    return NULL;
  GtkWidget *scroller = find_type(blocks, GTK_TYPE_SCROLLED_WINDOW);
  return scroller ? GTK_SCROLLED_WINDOW(scroller) : NULL;
}

static gboolean
code_mapped(gpointer data)
{
  GtkScrolledWindow *scroller = row_code(GH_MESSAGE_ROW(data));
  return scroller && gtk_widget_get_mapped(GTK_WIDGET(scroller)) &&
         gtk_widget_get_width(GTK_WIDGET(scroller)) > 0 &&
         gtk_adjustment_get_page_size(gtk_scrolled_window_get_hadjustment(scroller)) > 0;
}

/* Fenced code does not wrap: one monospace label, as written, that scrolls
 * sideways inside the bubble and is no taller than its lines. */
static void
assert_code_block(Fixture *f, int width, const char *shot)
{
  GhMessageRow *row = show_body(f, code_body, width, shot);
  spin_until(code_mapped, row);
  drain_idle();
  GtkScrolledWindow *scroller = row_code(row);
  GtkWidget *label = find_type(GTK_WIDGET(scroller), GTK_TYPE_LABEL);
  g_assert_nonnull(label);
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(label)), ==,
                  LONG_CODE_LINE "\n\n  ls -la   | grep  x");
  g_assert_false(gtk_label_get_wrap(GTK_LABEL(label)));
  g_assert_true(gtk_label_get_selectable(GTK_LABEL(label)));
  g_assert_true(gtk_widget_has_css_class(label, "monospace"));
  GtkPolicyType hpolicy, vpolicy;
  gtk_scrolled_window_get_policy(scroller, &hpolicy, &vpolicy);
  g_assert_cmpint(hpolicy, ==, GTK_POLICY_AUTOMATIC);
  g_assert_cmpint(vpolicy, ==, GTK_POLICY_NEVER);
  /* The text around the code wraps as usual. */
  g_assert_cmpstr(gtk_label_get_text(row_child(row, "body_label")), ==, "Run this:");
  GtkWidget *blocks = find_named_widget(GTK_WIDGET(row), "body_blocks");
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(gtk_widget_get_last_child(blocks))), ==, "Done.");
  /* Bounded to the bubble; the long line scrolls instead. */
  GtkWidget *bubble = row_child(row, "bubble");
  graphene_rect_t bounds;
  g_assert_true(gtk_widget_compute_bounds(GTK_WIDGET(scroller), bubble, &bounds));
  g_assert_cmpfloat(bounds.origin.x, >=, 0);
  g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, gtk_widget_get_width(bubble));
  GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(scroller);
  g_assert_cmpfloat(gtk_adjustment_get_upper(h), >, gtk_adjustment_get_page_size(h));
  g_assert_cmpint(gtk_widget_get_width(label), >, gtk_widget_get_width(GTK_WIDGET(scroller)));
  GtkWidget *view = gtk_widget_get_ancestor(bubble, GH_TYPE_CONVERSATION_VIEW);
  g_assert_true(gtk_widget_compute_bounds(bubble, view, &bounds));
  g_assert_cmpfloat(bounds.origin.x + bounds.size.width, <=, gtk_widget_get_width(view));
  /* Not stretched: as tall as its three lines (plus a scrollbar at most). */
  int line_min = 0, line_nat = 0;
  gtk_widget_measure(label, GTK_ORIENTATION_VERTICAL, -1, &line_min, &line_nat, NULL, NULL);
  g_assert_cmpint(gtk_widget_get_height(GTK_WIDGET(scroller)), >=, line_min);
  g_assert_cmpint(gtk_widget_get_height(GTK_WIDGET(scroller)), <=, line_nat + 24);
  g_assert_cmpint(gtk_widget_get_height(bubble), <, 300);
  /* Copy gives the code as written. */
  g_clear_pointer(&f->copied, g_free);
  copy_message(row);
  g_assert_cmpstr(f->copied, ==, "Run this:\n\n" LONG_CODE_LINE "\n\n  ls -la   | grep  x\n\nDone.");
}

static void
test_code_block(Fixture *f, gconstpointer data)
{
  (void)data;
  assert_code_block(f, 700, "code-700");
}

static void
test_code_block_compact(Fixture *f, gconstpointer data)
{
  (void)data;
  assert_code_block(f, 360, "code-compact");
}

/* Short code needs no scrolling; a recycled row drops and rebuilds its
 * code block. */
static void
test_code_block_short_and_recycled(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *code = add_dm(f->store, 2, 1, noon_today(), "```\nls -la\n```");
  GhMessage *plain = add_dm(f->store, 2, 1, noon_today() + 1, "plain text");
  show(f, room_of(f->store, code), 700, 600);
  GhMessageRow *row = row_for(f->view, code);
  spin_until(code_mapped, row);
  drain_idle();
  GtkScrolledWindow *scroller = row_code(row);
  GtkAdjustment *h = gtk_scrolled_window_get_hadjustment(scroller);
  g_assert_cmpfloat(gtk_adjustment_get_upper(h), <=, gtk_adjustment_get_page_size(h));
  g_assert_false(gtk_widget_get_child_visible(row_child(row, "body_label")));
  gh_message_row_set_message(row, plain);
  drain_idle();
  g_assert_null(row_code(row));
  g_assert_cmpstr(gtk_label_get_text(row_child(row, "body_label")), ==, "plain text");
  gh_message_row_set_message(row, code);
  drain_idle();
  g_assert_nonnull(row_code(row));
  GtkWidget *label = find_type(GTK_WIDGET(row_code(row)), GTK_TYPE_LABEL);
  g_assert_cmpstr(gtk_label_get_text(GTK_LABEL(label)), ==, "ls -la");
}

typedef struct {
  GhConversationStore *store;
  GhConversation *dm;      /* B: days, runs, a link, statuses */
  GhConversation *group;   /* A, B, C: "Weekend Hike" */
  GhConversation *failed;  /* D: a message that was not sent */
  GhMessage *failed_message;
} Scenes;

static void
scenes_build(Scenes *s)
{
  s->store = gh_conversation_store_new();
  gh_conversation_store_set_account(s->store, hex[1], NULL, NULL, NULL);
  gint64 noon = noon_today();
  gint64 yesterday = noon - 86400 - 3 * 3600;
  add_dm(s->store, 2, 1, yesterday, "Hey! Are we still on for coffee tomorrow?");
  add_dm(s->store, 2, 1, yesterday + 40, "I found a new place near the station");
  GhMessage *y = add_dm(s->store, 1, 2, yesterday + 300, "Yes, looking forward to it ☕");
  gh_message_set_status(y, GH_MESSAGE_STATUS_SENT);
  add_dm(s->store, 2, 1, noon - 1800, "Here's the menu: https://cafe.example/menu");
  add_dm(s->store, 2, 1, noon - 1780, "They open at 9. <b>Tags</b> show as typed.");
  GhMessage *a = add_dm(s->store, 1, 2, noon - 900, "Perfect, see you at 9:30");
  gh_message_set_status(a, GH_MESSAGE_STATUS_SENT);
  GhMessage *b = add_dm(s->store, 1, 2, noon - 880, "I'll grab a table by the window");
  gh_message_set_status(b, GH_MESSAGE_STATUS_SENDING);
  s->dm = room_of(s->store, a);
  gh_conversation_mark_read(s->dm);

  const guint to_ac[] = { 1, 3, 0 }, to_ab[] = { 1, 2, 0 }, to_bc[] = { 2, 3, 0 };
  add_to(s->store, 2, to_ac, noon - 7200, "Hike on Saturday? Forecast is sunny", "Weekend Hike");
  add_to(s->store, 2, to_ac, noon - 7150, "Trailhead at 8, about 12 km", NULL);
  add_to(s->store, 3, to_ab, noon - 6900, "Count me in! I'll bring snacks", NULL);
  GhMessage *g = add_to(s->store, 1, to_bc, noon - 6600, "Me too. I can drive two people", NULL);
  gh_message_set_status(g, GH_MESSAGE_STATUS_SENT);
  add_to(s->store, 3, to_ab, noon - 6500, "Great, thanks!", NULL);
  s->group = room_of(s->store, g);
  gh_conversation_mark_read(s->group);

  add_dm(s->store, 4, 1, noon - 5400, "Can you send me the address?");
  s->failed_message = add_dm(s->store, 1, 4, noon - 5000, "Sure: 12 Market Street, 2nd floor");
  gh_message_set_status(s->failed_message, GH_MESSAGE_STATUS_NOT_SENT);
  s->failed = room_of(s->store, s->failed_message);
  gh_conversation_mark_read(s->failed);
}

static GhDeliveryReport *
failed_report(GhMessage *message, gpointer data)
{
  (void)message;
  (void)data;
  GhDeliveryReport *report = gh_delivery_report_new();
  gh_delivery_report_add(report, hex[4], "wss://inbox.relay.example", FALSE,
                         "This relay only accepts messages from signed-in users.");
  gh_delivery_report_add(report, hex[4], "wss://relay.backup.example", FALSE,
                         "Couldn't reach this relay.");
  gh_delivery_report_add(report, NULL, "wss://my.inbox.example", TRUE,
                         "Accepted by this relay.");
  report->detail = g_strdup("None of the recipient's message relays accepted it. "
                            "One needs you to sign in; the other couldn't be reached.");
  return report;
}

typedef struct {
  GhWindow *window;
  GhConversationView *view;
  GtkWidget *popover;
} Shot;

static gboolean
shot_ready(gpointer data)
{
  Shot *shot = data;
  if (!gtk_widget_get_mapped(GTK_WIDGET(shot->window)))
    return FALSE;
  if (shot->popover && !gtk_widget_get_mapped(shot->popover))
    return FALSE;
  g_autoptr(GPtrArray) items = item_widgets(shot->view);
  return items->len > 0 && gtk_widget_get_mapped(GTK_WIDGET(shot->view)) &&
         gh_conversation_view_get_at_latest(shot->view) && to_bottom(shot->view) <= 4;
}

static void
take_shot(Scenes *s, const char *dir, GhConversation *conversation, int width, int height,
          gboolean details, const char *name)
{
  Shot shot = { gh_window_new(NULL), NULL, NULL };
  GhSidebarPage *sidebar = gh_window_get_sidebar(shot.window);
  GtkWidget *account = gtk_menu_button_new();
  gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(account), "avatar-default-symbolic");
  adw_header_bar_pack_start(gh_sidebar_page_get_header(sidebar), account);
  GhContentPage *content = gh_window_get_content(shot.window);
  gh_conversation_list_attach(shot.window, s->store, NULL);
  GhStatus *status = gh_window_get_status(shot.window);
  gh_status_set_account_active(status, TRUE);
  gh_status_set_signer(status, GH_STATUS_SIGNER_AVAILABLE);
  gh_status_set_inbox(status, GH_STATUS_INBOX_LIVE, NULL);
  gh_sidebar_page_set_show_previews(sidebar, TRUE);
  shot.view = GH_CONVERSATION_VIEW(gh_content_page_get_view(content));
  gh_conversation_view_set_delivery_report_func(shot.view, failed_report, NULL, NULL);
  gtk_window_set_default_size(GTK_WINDOW(shot.window), width, height);
  gtk_window_present(GTK_WINDOW(shot.window));
  while (gh_sidebar_page_get_selected(sidebar) != conversation)
    g_assert_true(gtk_widget_activate_action(GTK_WIDGET(shot.window), "win.next-conversation",
                                             NULL));
  if (details) {
    Shot wait = shot;
    spin_until(shot_ready, &wait);
    GhDeliveryIndicator *indicator = row_child(row_for(shot.view, s->failed_message), "delivery");
    gh_delivery_indicator_show_details(indicator);
    shot.popover = indicator_child(indicator, "details");
  }
  spin_until(shot_ready, &shot);
  drain_idle();
  gtk_test_widget_wait_for_draw(GTK_WIDGET(shot.window));
  if (shot.popover)
    gtk_test_widget_wait_for_draw(shot.popover);
  save_png(GTK_WIDGET(shot.window), shot.popover, dir, name);
  gtk_window_destroy(GTK_WINDOW(shot.window));
  drain_idle();
}

static void
test_screenshots(void)
{
  const char *dir = g_getenv("GROUNDHOG_TEST_SCREENSHOTS");
  if (!dir || !*dir) {
    g_test_skip("GROUNDHOG_TEST_SCREENSHOTS is not set");
    return;
  }
  /* Re-parsing the theme on a scheme switch can warn on some GTK builds;
   * criticals stay fatal. */
  GLogLevelFlags fatal = g_log_set_always_fatal(G_LOG_FATAL_MASK | G_LOG_LEVEL_CRITICAL);
  Scenes s = { 0 };
  scenes_build(&s);
  AdwStyleManager *style = adw_style_manager_get_default();
  static const struct {
    AdwColorScheme scheme;
    const char *name;
  } schemes[] = {
    { ADW_COLOR_SCHEME_FORCE_LIGHT, "light" },
    { ADW_COLOR_SCHEME_FORCE_DARK, "dark" },
  };
  for (guint i = 0; i < G_N_ELEMENTS(schemes); i++) {
    adw_style_manager_set_color_scheme(style, schemes[i].scheme);
    g_autofree char *wide = g_strdup_printf("wide-%s", schemes[i].name);
    g_autofree char *narrow = g_strdup_printf("narrow-%s", schemes[i].name);
    take_shot(&s, dir, s.dm, 960, 680, FALSE, wide);
    take_shot(&s, dir, s.dm, 360, 640, FALSE, narrow);
  }
  adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_FORCE_LIGHT);
  take_shot(&s, dir, s.group, 960, 680, FALSE, "group-light");
  take_shot(&s, dir, s.failed, 960, 680, TRUE, "failed-details-light");
  adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_FORCE_DARK);
  take_shot(&s, dir, s.failed, 960, 680, TRUE, "failed-details-dark");
  adw_style_manager_set_color_scheme(style, ADW_COLOR_SCHEME_DEFAULT);
  g_object_unref(s.store);
  g_log_set_always_fatal(fatal);
}

/* The visible children of the meta line, in order. */
static GPtrArray *
meta_children(GtkWidget *meta)
{
  GPtrArray *children = g_ptr_array_new();
  for (GtkWidget *child = gtk_widget_get_first_child(meta); child;
       child = gtk_widget_get_next_sibling(child))
    if (gtk_widget_get_visible(child))
      g_ptr_array_add(children, child);
  return children;
}

static graphene_rect_t
bounds_in(GtkWidget *widget, GtkWidget *target)
{
  graphene_rect_t bounds;
  g_assert_true(gtk_widget_compute_bounds(widget, target, &bounds));
  return bounds;
}

static gboolean
row_laid_out(gpointer data)
{
  GhMessageRow *row = data;
  GtkWidget *meta = row_child(row, "meta_box");
  return gtk_widget_get_mapped(meta) && gtk_widget_get_width(meta) > 0;
}

static guint
chip_count(GtkWidget *bar)
{
  g_autoptr(GPtrArray) chips = g_ptr_array_new();
  collect(bar, GTK_TYPE_BUTTON, chips);
  return chips->len;
}

/* One meta line for both sides, mirrored (nostrc-l1kn6.5): the status
 * (time, and on your own messages the receipt) at the bubble's edge, the
 * reaction chips next to it, React outermost; no gaps, and the same with no,
 * one or several reactions:
 *   incoming  [time][chips…][React]
 *   own       [React][chips…][time][receipt]
 * The chips are created only once there are reactions, and go again. */
static void
test_reaction_meta_layout(void)
{
  static const gchar *const emojis[] = { "👍", "❤️", "😂" };
  static const guint reactors[] = { 2, 3, 1 };
  const guint counts[] = { 0, 1, 3 };
  for (guint author = 1; author <= 2; author++) {
    gboolean own = author == 1;
    for (guint c = 0; c < G_N_ELEMENTS(counts); c++) {
      guint n = counts[c];
      g_autoptr(GhReactionStore) reactions = gh_reaction_store_new();
      gh_reaction_store_set_account(reactions, hex[1], NULL, NULL, NULL);
      g_autoptr(GhMessage) message = rumor(author, own ? (const guint[]){ 2, 0 }
                                                       : (const guint[]){ 1, 0 },
                                           now_seconds(), "reacted message", NULL);
      if (own)
        gh_message_set_status(message, GH_MESSAGE_STATUS_SENT);
      GtkWindow *window = GTK_WINDOW(gtk_window_new());
      gtk_window_set_default_size(window, 640, 300);
      GhMessageRow *row = GH_MESSAGE_ROW(gh_message_row_new());
      gtk_window_set_child(window, GTK_WIDGET(row));
      gh_message_row_set_message(row, message);
      gh_message_row_set_run(row, TRUE, FALSE);
      GtkWidget *meta = row_child(row, "meta_box");
      GtkWidget *status = row_child(row, "status_box");
      GtkWidget *react = row_child(row, "react_button");
      GtkWidget *bubble = row_child(row, "bubble");
      /* Mid-run, plainly sent, unreacted: no meta line at all. */
      g_assert_false(gtk_widget_get_visible(meta));
      g_assert_null(row_child(row, "reaction_bar"));

      for (guint i = 0; i < n; i++) {
        g_autofree gchar *reaction_id = g_strdup_printf("reaction-%u-%u-%u", author, n, i);
        g_autoptr(GhReaction) reaction = gh_reaction_new(gh_message_get_rumor_id(message),
          reaction_id, hex[reactors[i]], emojis[i], now_seconds(),
          gh_message_get_room_id(message));
        g_assert_true(gh_reaction_store_admit(reactions, reaction, NULL));
      }
      gh_message_row_set_reaction_summary(row,
        gh_reaction_store_lookup(reactions, gh_message_get_rumor_id(message)));
      GtkWidget *bar = row_child(row, "reaction_bar");
      if (n == 0) {
        g_assert_null(bar);
        g_assert_false(gtk_widget_get_visible(meta));
        gh_message_row_set_run(row, TRUE, TRUE); /* the end of a run shows it */
      } else {
        g_assert_nonnull(bar);
        g_assert_true(gtk_widget_get_visible(bar));
        g_assert_cmpuint(chip_count(bar), ==, n);
      }
      g_assert_true(gtk_widget_get_visible(meta));
      g_assert_true(gtk_widget_get_visible(status));
      g_assert_true(gtk_widget_get_visible(react));
      g_assert_false(shown(row_child(row, "retry_button")));
      g_assert_cmpint(gtk_widget_get_halign(meta), ==, own ? GTK_ALIGN_END : GTK_ALIGN_START);

      /* The order, outward from the bubble's edge. */
      g_autoptr(GPtrArray) order = meta_children(meta);
      g_assert_cmpuint(order->len, ==, n ? 3 : 2);
      GtkWidget *edge = g_ptr_array_index(order, own ? order->len - 1 : 0);
      GtkWidget *outer = g_ptr_array_index(order, own ? 0 : order->len - 1);
      g_assert_true(edge == status);
      g_assert_true(outer == react);
      if (n)
        g_assert_true(g_ptr_array_index(order, 1) == bar);
      /* The status reads the same on both sides: time, then any receipt. */
      GtkWidget *time = row_child(row, "time_label");
      GtkWidget *receipt = row_child(row, "delivery");
      g_assert_true(gtk_widget_get_parent(time) == status);
      g_assert_cmpint(gtk_widget_get_visible(receipt), ==, own);

      /* Laid out: flush to the bubble's edge, nothing between the parts. */
      gtk_window_present(window);
      spin_until(row_laid_out, row);
      wait_frames(GTK_WIDGET(row));
      GtkWidget *target = GTK_WIDGET(row);
      graphene_rect_t bubble_box = bounds_in(bubble, target);
      graphene_rect_t edge_box = bounds_in(edge, target);
      if (own)
        g_assert_cmpfloat(fabs(edge_box.origin.x + edge_box.size.width -
                               (bubble_box.origin.x + bubble_box.size.width)), <=, 1);
      else
        g_assert_cmpfloat(fabs(edge_box.origin.x - bubble_box.origin.x), <=, 1);
      for (guint i = 1; i < order->len; i++) {
        graphene_rect_t left = bounds_in(g_ptr_array_index(order, i - 1), target);
        graphene_rect_t right = bounds_in(g_ptr_array_index(order, i), target);
        gdouble gap = right.origin.x - (left.origin.x + left.size.width);
        g_assert_cmpfloat(fabs(gap - 4), <=, 1);
      }
      graphene_rect_t time_box = bounds_in(time, target);
      if (own) {
        graphene_rect_t receipt_box = bounds_in(receipt, target);
        g_assert_cmpfloat(time_box.origin.x + time_box.size.width, <=, receipt_box.origin.x);
        g_assert_cmpfloat(fabs(receipt_box.origin.x + receipt_box.size.width -
                               (edge_box.origin.x + edge_box.size.width)), <=, 1);
      } else {
        g_assert_cmpfloat(fabs(time_box.origin.x - edge_box.origin.x), <=, 1);
      }
      /* The chips sit on the meta line, below the bubble. */
      g_assert_cmpfloat(edge_box.origin.y, >=, bubble_box.origin.y + bubble_box.size.height);
      /* The chips fill the bar, in one line, spaced like the rest: no
       * room is kept beside them. */
      if (bar) {
        g_autoptr(GPtrArray) chips = g_ptr_array_new();
        collect(bar, GTK_TYPE_BUTTON, chips);
        graphene_rect_t bar_box = bounds_in(bar, target);
        graphene_rect_t first = bounds_in(g_ptr_array_index(chips, 0), target);
        graphene_rect_t last = bounds_in(g_ptr_array_index(chips, chips->len - 1), target);
        g_assert_cmpfloat(fabs(first.origin.x - bar_box.origin.x), <=, 1);
        g_assert_cmpfloat(fabs(last.origin.x + last.size.width -
                               (bar_box.origin.x + bar_box.size.width)), <=, 1);
        /* Not stretched to the line's height (the receipt's is taller):
         * as tall as the tallest chip (your own has a border). */
        int line_height = 0;
        for (guint i = 0; i < chips->len; i++) {
          int chip_height = 0;
          gtk_widget_measure(g_ptr_array_index(chips, i), GTK_ORIENTATION_VERTICAL, -1, NULL,
                             &chip_height, NULL, NULL);
          line_height = MAX(line_height, chip_height);
        }
        g_assert_cmpfloat(fabs(bar_box.size.height - line_height), <=, 1);
        graphene_rect_t status_box = bounds_in(status, target);
        g_assert_cmpfloat(fabs(first.origin.y + first.size.height / 2 -
                               (status_box.origin.y + status_box.size.height / 2)), <=, 1);
        for (guint i = 1; i < chips->len; i++) {
          graphene_rect_t left = bounds_in(g_ptr_array_index(chips, i - 1), target);
          graphene_rect_t right = bounds_in(g_ptr_array_index(chips, i), target);
          g_assert_cmpfloat(fabs(right.origin.y - left.origin.y), <=, 1);
          g_assert_cmpfloat(fabs(right.origin.x - (left.origin.x + left.size.width) - 4), <=, 1);
        }
      }
      const char *dir = g_getenv("GROUNDHOG_TEST_SCREENSHOTS");
      if (dir) {
        gtk_test_widget_wait_for_draw(GTK_WIDGET(window));
        g_autofree gchar *name = g_strdup_printf("meta-%s-%u-reactions",
                                                 own ? "own" : "incoming", n);
        save_png(GTK_WIDGET(window), NULL, dir, name);
      }

      /* Reactions gone: the chips go too. */
      for (guint i = 0; i < n; i++) {
        g_autofree gchar *reaction_id = g_strdup_printf("reaction-%u-%u-%u", author, n, i);
        g_assert_true(gh_reaction_store_remove(reactions, reaction_id, NULL));
      }
      g_assert_null(row_child(row, "reaction_bar"));
      gtk_window_destroy(window);
    }
  }
}

typedef struct {
  guint calls;
  GhMessage *target;
  gchar *emoji;
  gboolean add;
} ReactCall;

static void
capture_react(GhConversation *conversation, GhMessage *target, const gchar *emoji,
              gboolean add, GPtrArray *emoji_tags, gpointer data)
{
  (void)emoji_tags;
  ReactCall *call = data;
  g_assert_cmpstr(gh_conversation_get_room_id(conversation), ==,
                  gh_message_get_room_id(target));
  call->calls++;
  call->target = target;
  g_free(call->emoji);
  call->emoji = g_strdup(emoji);
  call->add = add;
}

static void
test_reaction_view_binding(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *target = add_dm(f->store, 2, 1, noon_today(), "react here");
  GhConversation *conversation = room_of(f->store, target);
  g_autoptr(GhReactionStore) reactions = gh_reaction_store_new();
  gh_reaction_store_set_account(reactions, hex[1], NULL, NULL, NULL);
  g_autoptr(GhReaction) reaction = gh_reaction_new(gh_message_get_rumor_id(target),
    "view-reaction", hex[2], "👍", now_seconds(), gh_message_get_room_id(target));
  g_assert_true(gh_reaction_store_admit(reactions, reaction, NULL));
  gh_conversation_view_set_reaction_store(f->view, reactions);
  ReactCall call = { 0 };
  gh_conversation_view_set_reaction_func(f->view, capture_react, &call, NULL);
  show(f, conversation, 640, 360);
  GhMessageRow *row = row_for(f->view, target);

  /* A known reaction must survive the initial message + summary bindings. */
  GtkWidget *bar = row_child(row, "reaction_bar");
  g_assert_nonnull(bar);
  g_assert_true(shown(bar));
  g_assert_true(shown(row_child(row, "meta_box")));
  g_assert_cmpuint(chip_count(bar), ==, 1);

  /* The button-to-picker-to-view action must preserve target and emoji. */
  click(row_child(row, "react_button"));
  g_autoptr(GPtrArray) pickers = g_ptr_array_new();
  collect(GTK_WIDGET(row), GH_TYPE_REACTION_PICKER, pickers);
  g_assert_cmpuint(pickers->len, ==, 1);
  g_assert_true(gtk_widget_get_mapped(g_ptr_array_index(pickers, 0)));
  g_signal_emit_by_name(g_ptr_array_index(pickers, 0), "emoji-picked", "❤️");
  g_assert_cmpuint(call.calls, ==, 1);
  g_assert_true(call.target == target);
  g_assert_cmpstr(call.emoji, ==, "❤️");
  g_assert_true(call.add);

  g_assert_true(gh_reaction_store_remove(reactions, "view-reaction", NULL));
  g_assert_null(row_child(row, "reaction_bar"));
  g_autoptr(GhReaction) later = gh_reaction_new(gh_message_get_rumor_id(target),
    "view-reaction-later", hex[2], "👍", now_seconds(), gh_message_get_room_id(target));
  g_assert_true(gh_reaction_store_admit(reactions, later, NULL));
  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_set_conversation(f->view, conversation);
  spin_until(rows_bound, f);
  drain_idle();
  row = row_for(f->view, target);
  g_assert_cmpuint(chip_count(row_child(row, "reaction_bar")), ==, 1);
  gh_conversation_view_set_reaction_store(f->view, NULL);
  g_assert_null(row_child(row, "reaction_bar"));
  gh_conversation_view_set_reaction_store(f->view, reactions);
  g_assert_cmpuint(chip_count(row_child(row, "reaction_bar")), ==, 1);
  g_clear_pointer(&call.emoji, g_free);
}

static guint
widget_tree_count(GtkWidget *root)
{
  guint count = 1;
  for (GtkWidget *child = gtk_widget_get_first_child(root); child;
       child = gtk_widget_get_next_sibling(child))
    count += widget_tree_count(child);
  return count;
}

static GhMessage *
recycle_reply_message(void)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 9);
  nostr_event_set_pubkey(event, hex[1]);
  nostr_event_set_created_at(event, noon_today());
  nostr_event_set_content(event, "reply B");
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", "recycle-group", NULL));
  nostr_tags_append(tags, nostr_tag_new("e",
    "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef", "", "reply", NULL));
  nostr_event_set_tags(event, tags);
  event->id = nostr_event_get_id(event);
  g_autofree gchar *json = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  g_autoptr(GError) error = NULL;
  GhMessage *message = gh_message_new_from_nip29_event(hex[1],
    "wss://relay.example.com", json, &error);
  g_assert_no_error(error);
  g_assert_nonnull(gh_message_get_reply_to_id(message));
  return message;
}

static void
test_recycled_scroll_directions(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 start = noon_today() - 300 * 60;
  GhNip17File file = { 0 };
  file.url = (gchar *)"https://blossom.example.com/7d865e959b2466918c9863afca942d0fb89d7c9ac0c99bafc3749504ded97730";
  file.file_type = (gchar *)"image/jpeg";
  file.nonce_size = GH_NIP17_FILE_NONCE_SIZE;
  g_strlcpy(file.x, "7d865e959b2466918c9863afca942d0fb89d7c9ac0c99bafc3749504ded97730",
            sizeof file.x);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *json = gh_nip17_file_rumor_new(hex[2], hex[1], &file,
    start, 0, NULL, &error);
  g_assert_no_error(error);
  g_autoptr(GhMessage) first = gh_message_new_from_rumor(hex[1], json, &error);
  g_assert_no_error(error);
  g_assert_cmpint(gh_conversation_store_add_message(f->store, first, &error), ==,
                  GH_CONVERSATION_ADD_NEW);
  g_assert_no_error(error);
  fill(f->store, start + 60, 300);
  GhMessage *last = add_dm(f->store, 2, 1, start + 301 * 600, "last plain row");
  GhConversation *conversation = room_of(f->store, first);
  gh_conversation_mark_read(conversation);
  show(f, conversation, 480, 360);
  VisibleRowWait first_visible = { f->view, first };
  VisibleRowWait last_visible = { f->view, last };
  guint last_position = timeline_length(f->view) - 1;
  gtk_list_view_scroll_to(gh_conversation_view_get_message_list(f->view),
                          last_position, GTK_LIST_SCROLL_NONE, NULL);
  spin_until(at_bottom, f->view);
  spin_until(row_visible, &last_visible);
  guint plain_widgets = widget_tree_count(GTK_WIDGET(row_for(f->view, last)));
  for (guint pass = 0; pass < 3; pass++) {
    gtk_list_view_scroll_to(gh_conversation_view_get_message_list(f->view),
                            0, GTK_LIST_SCROLL_NONE, NULL);
    gtk_adjustment_set_value(vadjustment(f->view), 0);
    spin_until(scrolled_up, f->view);
    spin_until(row_visible, &first_visible);
    drain_idle();
    g_assert_nonnull(row_child(row_for(f->view, first), "attachment_card"));
    gtk_list_view_scroll_to(gh_conversation_view_get_message_list(f->view),
                            last_position, GTK_LIST_SCROLL_NONE, NULL);
    gtk_adjustment_set_value(vadjustment(f->view),
                             gtk_adjustment_get_upper(vadjustment(f->view)));
    spin_until(at_bottom, f->view);
    spin_until(row_visible, &last_visible);
    drain_idle();
    GhMessageRow *row = row_for(f->view, last);
    g_assert_null(row_child(row, "attachment_card"));
    g_assert_cmpstr(text_of(row_child(row, "body_label")), ==, "last plain row");
    g_assert_cmpuint(widget_tree_count(GTK_WIDGET(row)), ==, plain_widgets);
  }
}

static void
test_recycled_optional_subtrees(void)
{
  const guint to[] = { 1, 0 };
  g_autoptr(GhMessage) a = rumor(2, to, noon_today(), "plain A", NULL);
  g_autoptr(GhMessage) b = recycle_reply_message();
  GhNip17File file = { 0 };
  file.url = (gchar *)"https://blossom.example.com/7d865e959b2466918c9863afca942d0fb89d7c9ac0c99bafc3749504ded97730";
  file.file_type = (gchar *)"image/jpeg";
  file.nonce_size = GH_NIP17_FILE_NONCE_SIZE;
  g_strlcpy(file.x, "7d865e959b2466918c9863afca942d0fb89d7c9ac0c99bafc3749504ded97730",
            sizeof file.x);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *file_json = gh_nip17_file_rumor_new(hex[2], hex[1], &file,
    noon_today(), 0, NULL, &error);
  g_assert_no_error(error);
  g_autoptr(GhMessage) attachment = gh_message_new_from_rumor(hex[1], file_json, &error);
  g_assert_no_error(error);
  GhMessageRow *row = GH_MESSAGE_ROW(g_object_ref_sink(gh_message_row_new()));
  gh_message_row_set_message(row, a);
  guint plain_widgets = widget_tree_count(GTK_WIDGET(row));
  g_assert_null(row_child(row, "reply_button"));
  g_assert_null(row_child(row, "attachment_card"));
  g_assert_null(row_child(row, "reaction_bar"));
  g_assert_null(row_child(row, "preview_button"));
  g_assert_cmpstr(text_of(row_child(row, "body_label")), ==, "plain A");
  /* nostrc-boq9.5: opening a conversation builds a screenful of rows, so a
   * plain row stays small. The reference card and the delivery details are
   * made only when needed (they were 37 of a plain row's 71 widgets). */
  g_assert_null(row_child(row, "reference_box"));
  g_assert_null(gtk_menu_button_get_popover(
    template_child(row_child(row, "delivery"), GH_TYPE_DELIVERY_INDICATOR, "button")));
  g_assert_cmpuint(plain_widgets, <=, 36);

  for (guint pass = 0; pass < 3; pass++) {
    /* Forward/backward recycling: A→reply→A→file→A→poll→A. */
    gh_message_row_set_message(row, b);
    g_assert_nonnull(row_child(row, "reply_button"));
    g_assert_nonnull(strstr(gh_message_row_get_summary(row), "In reply"));
    gh_message_set_expires_at(b, now_seconds() + 3600);
    g_assert_true(shown(row_child(row, "timer_icon")));
    gh_message_row_set_message(row, a);
    g_assert_null(row_child(row, "reply_button"));
    g_assert_false(shown(row_child(row, "timer_icon")));
    g_assert_null(strstr(gh_message_row_get_summary(row), "In reply"));
    g_assert_cmpuint(widget_tree_count(GTK_WIDGET(row)), ==, plain_widgets);

    gh_message_row_set_message(row, attachment);
    g_assert_nonnull(row_child(row, "attachment_card"));
    gh_message_row_set_message(row, a);
    g_assert_null(row_child(row, "attachment_card"));
    g_assert_cmpuint(widget_tree_count(GTK_WIDGET(row)), ==, plain_widgets);

    gh_message_row_set_message(row, b);
    gh_message_row_set_poll_widget(row, gtk_label_new("poll options"));
    g_assert_true(shown(row_child(row, "poll_slot")));
    gh_message_row_set_message(row, a);
    g_assert_false(shown(row_child(row, "poll_slot")));
    g_assert_cmpuint(widget_tree_count(GTK_WIDGET(row)), ==, plain_widgets);
  }
  g_autoptr(GhReactionStore) reactions = gh_reaction_store_new();
  gh_reaction_store_set_account(reactions, hex[1], NULL, NULL, NULL);
  g_autoptr(GhReaction) reaction = gh_reaction_new(gh_message_get_rumor_id(a),
    "recycle-reaction", hex[2], "👍", now_seconds(), gh_message_get_room_id(a));
  g_assert_true(gh_reaction_store_admit(reactions, reaction, NULL));
  gh_message_row_set_reaction_summary(row,
    gh_reaction_store_lookup(reactions, gh_message_get_rumor_id(a)));
  g_assert_nonnull(row_child(row, "reaction_bar"));
  gh_message_row_set_message(row, b);
  g_assert_null(row_child(row, "reaction_bar"));
  gh_message_row_set_message(row, a);
  g_assert_cmpuint(widget_tree_count(GTK_WIDGET(row)), ==, plain_widgets);

  g_autofree gchar *inner = g_strdup_printf(
    "{\"kind\":9,\"pubkey\":\"%s\",\"created_at\":%" G_GINT64_FORMAT ","
    "\"tags\":[],\"content\":\"withdrawn B\"}", hex[2], now_seconds());
  g_autoptr(GhMessage) withdrawn = gh_message_new_from_mls(hex[1],
    "0123456789abcdef", inner, &error);
  g_assert_no_error(error);
  gh_message_row_set_message(row, withdrawn);
  gh_message_set_withdrawn(withdrawn, TRUE);
  g_assert_null(row_child(row, "reply_button"));
  g_assert_nonnull(strstr(gh_message_row_get_summary(row), gh_message_withdrawn_text()));
  gh_message_row_set_message(row, a);
  g_assert_cmpstr(text_of(row_child(row, "body_label")), ==, "plain A");
  g_assert_null(strstr(gh_message_row_get_summary(row), "reply B"));
  g_assert_cmpuint(widget_tree_count(GTK_WIDGET(row)), ==, plain_widgets);
  g_object_unref(row);
}

/* nostrc-gofet.10: forced-RTL smoke. Under an RTL UI an incoming bubble sits
 * at the right (start) edge, and the body label takes its own text's
 * direction, falling back to the UI's for neutral text. */
static gboolean
row_mapped(gpointer row)
{
  return gtk_widget_get_mapped(GTK_WIDGET(row));
}

static void
test_rtl_message_row(void)
{
  const guint to[] = { 1, 0 };
  GtkTextDirection saved = gtk_widget_get_default_direction();
  gtk_widget_set_default_direction(GTK_TEXT_DIR_RTL);
  g_autoptr(GhMessage) arabic = rumor(2, to, noon_today(), "مرحبا بالعالم", NULL);
  g_autoptr(GhMessage) latin = rumor(2, to, noon_today(), "hello **world**", NULL);
  g_autoptr(GhMessage) neutral = rumor(2, to, noon_today(), "12345 🙂", NULL);
  GtkWindow *window = GTK_WINDOW(gtk_window_new());
  gtk_window_set_default_size(window, 640, 240);
  GhMessageRow *row = GH_MESSAGE_ROW(gh_message_row_new());
  gtk_window_set_child(window, GTK_WIDGET(row));
  GtkWidget *body = row_child(row, "body_label");

  gh_message_row_set_message(row, arabic);
  g_assert_cmpint(gtk_widget_get_direction(body), ==, GTK_TEXT_DIR_RTL);
  gh_message_row_set_message(row, latin);
  g_assert_cmpint(gtk_widget_get_direction(body), ==, GTK_TEXT_DIR_LTR);
  gh_message_row_set_message(row, neutral);
  g_assert_cmpint(gtk_widget_get_direction(body), ==, GTK_TEXT_DIR_RTL);
  g_assert_cmpint(gtk_widget_get_direction(row_child(row, "sender_label")), !=, GTK_TEXT_DIR_NONE);

  gh_message_row_set_message(row, arabic);
  gtk_window_present(window);
  spin_until(row_mapped, row);
  drain_idle();
  graphene_rect_t bubble, whole;
  g_assert_true(gtk_widget_compute_bounds(row_child(row, "bubble"), GTK_WIDGET(window), &bubble));
  g_assert_true(gtk_widget_compute_bounds(GTK_WIDGET(row), GTK_WIDGET(window), &whole));
  /* Start edge is the right edge under RTL. */
  g_assert_cmpfloat(bubble.origin.x + bubble.size.width, >, whole.origin.x + whole.size.width / 2);
  gtk_window_destroy(window);
  gtk_widget_set_default_direction(saved);
}

static void
test_workflow_output_row(void)
{
  g_autofree gchar *account = g_compute_checksum_for_string(G_CHECKSUM_SHA256, "workflow owner", -1);
  g_autofree gchar *pin = nostr_key_get_public(REF_TEST_SK);
  const gchar *literal = "<b>plain workflow output</b>";
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 9);
  nostr_event_set_created_at(event, noon_today());
  nostr_event_set_content(event, literal);
  NostrTags *tags = nostr_tags_new(0);
  nostr_tags_append(tags, nostr_tag_new("h", "workflow-test", NULL));
  nostr_tags_append(tags, nostr_tag_new("buzz:workflow", "true", NULL));
  nostr_tags_append(tags, nostr_tag_new("buzz:workflow-owner", account, NULL));
  nostr_event_set_tags(event, tags);
  g_assert_cmpint(nostr_event_sign(event, REF_TEST_SK), ==, 0);
  g_autofree gchar *wire = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  g_autoptr(GhMessage) workflow = gh_message_new_from_managed_buzz_event(account,
    "wss://nos.lol", wire, pin, NULL);
  g_autoptr(GhMessage) ordinary = gh_message_new_from_buzz_event(account, "wss://nos.lol", wire, NULL);
  g_assert_nonnull(workflow);
  g_assert_nonnull(ordinary);

  GhMessageRow *row = GH_MESSAGE_ROW(g_object_ref_sink(gh_message_row_new()));
  gh_message_row_set_message(row, workflow);
  GtkWidget *sender = row_child(row, "sender_label");
  g_assert_true(gtk_widget_get_visible(sender));
  g_assert_true(g_str_has_prefix(gtk_label_get_text(GTK_LABEL(sender)), "Workflow · run for "));
  GtkLabel *body = GTK_LABEL(row_child(row, "body_label"));
  g_assert_cmpstr(gtk_label_get_text(body), ==, literal);
  g_assert_false(gtk_label_get_use_markup(body));
  gh_message_row_set_message(row, ordinary);
  g_assert_false(g_str_has_prefix(gtk_label_get_text(GTK_LABEL(sender)), "Workflow · run for "));
  g_object_unref(row);
}

/* nostrc-gofet.10: icon-only and new alpha-6 actions have accessible names. */
static void
test_message_action_accessibility(void)
{
  const guint to[] = { 1, 0 };
  g_autoptr(GhMessage) message = rumor(2, to, noon_today(), "plain", NULL);
  GhMessageRow *row = GH_MESSAGE_ROW(g_object_ref_sink(gh_message_row_new()));
  gh_message_row_set_message(row, message);
  /* Copy Message lives in the bubble's menu now, not on a button. */
  g_assert_null(row_child(row, "copy_button"));
  gtk_test_accessible_assert_property(GTK_ACCESSIBLE(row_child(row, "react_button")),
                                      GTK_ACCESSIBLE_PROPERTY_LABEL, "Add Reaction");
  /* The reference actions' names are checked with test_reference_card: a
   * plain message's row never builds them (nostrc-boq9.5). */
  g_assert_null(row_child(row, "reference_box"));
  GtkWidget *avatar = row_child(row, "avatar");
  g_assert_true(gtk_test_accessible_has_property(GTK_ACCESSIBLE(avatar),
                                                 GTK_ACCESSIBLE_PROPERTY_LABEL));
  g_assert_true(gtk_test_accessible_has_property(GTK_ACCESSIBLE(avatar),
                                                 GTK_ACCESSIBLE_PROPERTY_DESCRIPTION));
  g_object_unref(row);

  GtkWidget *agent = g_object_ref_sink(GTK_WIDGET(gh_agent_event_row_new()));
  g_assert_cmpint(gtk_accessible_get_accessible_role(GTK_ACCESSIBLE(agent)), ==,
                  GTK_ACCESSIBLE_ROLE_GROUP);
  g_assert_cmpint(gtk_accessible_get_accessible_role(
                    GTK_ACCESSIBLE(gtk_widget_get_first_child(agent))), ==,
                  GTK_ACCESSIBLE_ROLE_PRESENTATION);
  g_object_unref(agent);
}

/* ---- owner report: link previews in a real DM (nostrc-p15n5.4/.7, 8xfib.3) ---------- */

/* Every https address a test names is served by the local fixture: the
 * host picks the blob. The request itself is the production prefix GET
 * through GhNetHttp (only https becomes loopback http). */
typedef struct {
  GhNetHttp *http;
  BlossomFixture *server;
  GHashTable *hosts; /* host -> sha256 */
  GPtrArray *asked;  /* every address fetched, in order */
} OwnerWeb;

static void
owner_web_get(gpointer data, const gchar *uri, gsize limit, GCancellable *cancel,
              GAsyncReadyCallback callback, gpointer user_data)
{
  OwnerWeb *web = data;
  g_ptr_array_add(web->asked, g_strdup(uri));
  g_autofree gchar *host = gh_link_policy_dup_host(uri);
  const gchar *hash = g_hash_table_lookup(web->hosts, host);
  g_assert_nonnull(hash);
  g_autofree gchar *local = g_strdup_printf("http://127.0.0.1:%u/%s",
                                            blossom_fixture_port(web->server), hash);
  gh_net_http_get_accept_prefix_async(web->http, local, "*/*", limit, cancel, callback,
                                      user_data);
}
static GBytes *owner_web_finish(gpointer data, GAsyncResult *result, GError **error)
{ return gh_net_http_get_finish(((OwnerWeb *)data)->http, result, error); }

static void
owner_serve(OwnerWeb *web, const gchar *host, GBytes *body)
{
  gchar *hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, body);
  blossom_fixture_put_blob(web->server, hash, body);
  g_hash_table_insert(web->hosts, g_strdup(host), hash);
}

static GBytes *
fixture_bytes(const gchar *name)
{
  g_autofree gchar *path = g_build_filename(GH_TEST_FIXTURES, name, NULL);
  gchar *data = NULL;
  gsize length = 0;
  g_assert_true(g_file_get_contents(path, &data, &length, NULL));
  return g_bytes_new_take(data, length);
}

static void
owner_allow(Fixture *f)
{
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  spin_until(dialog_presented, dialog);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
}

typedef struct { Fixture *f; GhMessage *message; } OgWait;
static gboolean
og_image_loaded(gpointer data)
{
  OgWait *wait = data;
  GhLinkPreviewState state = GH_LINK_PREVIEW_NONE;
  gh_conversation_view_get_web_texture(wait->f->view, wait->message, GH_WEB_OG_IMAGE, &state);
  return state == GH_LINK_PREVIEW_LOADED || state == GH_LINK_PREVIEW_FAILED;
}

static void
owner_screenshot(Fixture *f, const gchar *stage)
{
  const gchar *prefix = g_getenv("GROUNDHOG_LINK_PREVIEW_SHOTS");
  if (!prefix)
    return;
  drain_idle();
  gtk_test_widget_wait_for_draw(GTK_WIDGET(f->window));
  g_autofree gchar *path = g_strdup_printf("%s-%s.png", prefix, stage);
  save_png_path(GTK_WIDGET(f->window), NULL, path);
}

#define OWNER_GITHUB "https://github.com/chebizarro/nostrc/blob/" \
  "3251ba66dfa1d994109269690a1839ae7a1fd712/docs/proposals/55L.md"
#define OWNER_GITHUB_OG "https://opengraph.githubassets.com/" \
  "c1717a7e4551fcfb8cc27d27af67a11025da56a7e77a235deff67bee07798a37/chebizarro/nostrc"

/* The owner's DM, through GhConversationView and GhMessageRow: a GitHub
 * permalink alone, several GovDeals listings, and a real image link. Only the
 * image link offers "Load Linked Image"; each page's card shows its title,
 * description and site, and after a second consent its og:image. */
static void
test_owner_link_previews(Fixture *f, G_GNUC_UNUSED gconstpointer data)
{
  g_settings_set_string(f->settings, "network-mode", "none");
  OwnerWeb web = { gh_net_http_new(f->settings), blossom_fixture_new(),
                   g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free),
                   g_ptr_array_new_with_free_func(g_free) };
  g_autoptr(GBytes) github = github_page(400 * 1024);
  g_autoptr(GBytes) github_art = fixture_bytes("github-og-image.png");
  g_autoptr(GBytes) govdeals = fixture_bytes("govdeals-asset.html");
  owner_serve(&web, "github.com", github);
  owner_serve(&web, "opengraph.githubassets.com", github_art);
  owner_serve(&web, "www.govdeals.com", govdeals);
  owner_serve(&web, "image.nostr.build", github_art);
  gint64 t = noon_today();
  GhMessage *permalink = add_dm(f->store, 2, 1, t, OWNER_GITHUB);
  GhMessage *listings = add_dm(f->store, 2, 1, t + 60,
    "Look at these:\nhttps://www.govdeals.com/en/asset/4565/1084\n"
    "https://www.govdeals.com/en/asset/4565/1085\nhttps://www.govdeals.com/en/asset/4565/1086");
  G_GNUC_UNUSED GhMessage *picture = add_dm(f->store, 2, 1, t + 120, "https://image.nostr.build/ab12cd.png");
  GhConversation *conversation = room_of(f->store, permalink);
  gh_conversation_accept(conversation);
  show(f, conversation, 640, 1100);
  static const GhHttpTransport transport = { owner_web_get, owner_web_finish };
  gh_conversation_view_enable_web_content(f->view, &transport, &web);
  drain_idle();
  owner_screenshot(f, "1-offered");

  /* (a) Only an image link is a linked image. */
  GhMessageRow *row = row_for(f->view, permalink);
  g_assert_false(shown(row_child(row, "image_button")));
  g_assert_false(shown(row_child(row, "web_error")));
  g_assert_false(shown(row_child(row_for(f->view, listings), "image_button")));
  g_assert_true(shown(row_child(row_for(f->view, picture), "image_button")));
  g_assert_false(shown(row_child(row_for(f->view, picture), "preview_button")));

  /* The GitHub page: consent, one GET, a full card. */
  click(row_child(row, "preview_button"));
  owner_allow(f);
  StateWait loaded = { f, permalink, GH_LINK_PREVIEW_LOADED };
  spin_until(state_is, &loaded);
  row = row_for(f->view, permalink);
  g_assert_cmpuint(web.asked->len, ==, 1);
  g_assert_cmpstr(g_ptr_array_index(web.asked, 0), ==, OWNER_GITHUB);
  g_assert_true(shown(row_child(row, "og_card")));
  g_assert_true(g_str_has_prefix(text_of(row_child(row, "og_title")),
                                 "nostrc/docs/proposals/55L.md"));
  g_assert_true(g_str_has_prefix(text_of(row_child(row, "og_description")), "A C library"));
  g_assert_cmpstr(text_of(row_child(row, "og_site")), ==, "GitHub \xc2\xb7 github.com");
  g_assert_false(shown(row_child(row, "preview_text")));
  /* Its artwork: a second consent, then fetched through the transport. */
  g_assert_true(shown(row_child(row, "og_load_image")));
  click(row_child(row, "og_load_image"));
  owner_allow(f);
  OgWait art = { f, permalink };
  spin_until(og_image_loaded, &art);
  row = row_for(f->view, permalink);
  g_assert_cmpuint(web.asked->len, ==, 2);
  g_assert_cmpstr(g_ptr_array_index(web.asked, 1), ==, OWNER_GITHUB_OG);
  g_assert_true(shown(row_child(row, "og_image")));
  g_assert_false(shown(row_child(row, "og_load_image")));

  /* (b) GovDeals: the first listing is the card's; its page names only a
   * <title>, so the card is that title and the site. */
  row = row_for(f->view, listings);
  click(row_child(row, "preview_button"));
  owner_allow(f);
  StateWait listed = { f, listings, GH_LINK_PREVIEW_LOADED };
  spin_until(state_is, &listed);
  row = row_for(f->view, listings);
  g_assert_cmpuint(web.asked->len, ==, 3);
  g_assert_cmpstr(g_ptr_array_index(web.asked, 2), ==,
                  "https://www.govdeals.com/en/asset/4565/1084");
  g_assert_true(shown(row_child(row, "og_card")));
  g_assert_false(shown(row_child(row, "image_button")));
  g_assert_false(shown(row_child(row, "web_error")));
  owner_screenshot(f, "2-loaded");

  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_enable_web_content(f->view, NULL, NULL);
  drain_idle();
  g_object_unref(web.http);
  blossom_fixture_free(web.server);
  g_hash_table_unref(web.hosts);
  g_ptr_array_unref(web.asked);
}

static gboolean
item_gone(gpointer data)
{
  VisibleRowWait *wait = data;
  return item_for(wait->view, wait->message) == NULL;
}

/* The latest rows, where the web messages are (the view's own opening
 * position is not what these tests are about). */
static void
owner_to_latest(Fixture *f, GhMessage *message)
{
  GtkListView *list = gh_conversation_view_get_message_list(f->view);
  gtk_list_view_scroll_to(list, timeline_length(f->view) - 1, GTK_LIST_SCROLL_NONE, NULL);
  gtk_adjustment_set_value(vadjustment(f->view), gtk_adjustment_get_upper(vadjustment(f->view)));
  spin_until(at_bottom, f->view);
  VisibleRowWait visible = { f->view, message };
  spin_until(row_visible, &visible);
}

static void
owner_click(Fixture *f, GhMessage *message, const gchar *name)
{
  GtkWidget *widget = row_child(row_for(f->view, message), name);
  if (!widget)
    g_error("no %s under \"%s\"", name, gh_message_get_content(message));
  click(widget);
}

typedef struct { Fixture *f; GhMessage *page; GhMessage *image; } OwnerLoadedWait;

static gboolean
owner_loaded_rows(gpointer data)
{
  OwnerLoadedWait *wait = data;
  GtkWidget *page = item_for(wait->f->view, wait->page);
  GtkWidget *image = item_for(wait->f->view, wait->image);
  return page && image &&
    !gh_conversation_open_probe_scroll_pending(wait->f->view) &&
    shown(row_child(item_row(page), "og_card")) &&
    shown(row_child(item_row(page), "og_image")) &&
    shown(row_child(item_row(image), "remote_image"));
}

static void
owner_shows_loaded(Fixture *f, GhMessage *page, GhMessage *image, guint asked, OwnerWeb *web)
{
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  drain_idle();
  /* Cached consent/content survives a conversation switch, but GTK can
   * still be rebinding rows and the render worker rediscovering their URLs.
   * Wait for queued positioning too, before the next explicit scroll.
   * An idle drain (or an earlier row_visible check) is not that boundary. */
  OwnerLoadedWait ready = { f, page, image };
  spin_until(owner_loaded_rows, &ready);
  g_assert_false(dialog_presented(dialog));
  g_assert_cmpuint(web->asked->len, ==, asked);
  GhMessageRow *row = row_for(f->view, page);
  g_assert_true(shown(row_child(row, "og_card")));
  g_assert_true(shown(row_child(row, "og_image")));
  g_assert_false(shown(row_child(row, "preview_button")));
  g_assert_false(shown(row_child(row, "og_load_image")));
  row = row_for(f->view, image);
  g_assert_true(shown(row_child(row, "remote_image")));
  g_assert_false(shown(row_child(row, "image_button")));
}

/* Owner report (groundhog/remember-consent): "the app doesn't remember when
 * you've approved to show images/content if you change messages". Through
 * the real view, rows and GhNetHttp: a page card, its artwork and a linked
 * image are allowed once; leaving the conversation (for another one, or for
 * none), coming back and scrolling the rows out and in again shows them all
 * with no second question and no second request. An allowed load that was
 * still running when the conversation was left loads on its next tap
 * without asking. Charter §2.1: "don't ask again" still ends with the
 * conversation, and turning Web Content off forgets everything. */
static void
test_owner_remembered_consent(Fixture *f, G_GNUC_UNUSED gconstpointer data)
{
  g_settings_set_string(f->settings, "network-mode", "none");
  OwnerWeb web = { gh_net_http_new(f->settings), blossom_fixture_new(),
                   g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free),
                   g_ptr_array_new_with_free_func(g_free) };
  g_autoptr(GBytes) github = github_page(64 * 1024);
  g_autoptr(GBytes) art = fixture_bytes("github-og-image.png");
  owner_serve(&web, "github.com", github);
  owner_serve(&web, "opengraph.githubassets.com", art);
  owner_serve(&web, "image.nostr.build", art);
  owner_serve(&web, "slow.example", art);
  gint64 t = noon_today() - 400 * 600;
  fill(f->store, t, 300);
  GhMessage *page = add_dm(f->store, 2, 1, t + 300 * 600, OWNER_GITHUB);
  GhMessage *image = add_dm(f->store, 2, 1, t + 301 * 600, "https://image.nostr.build/ab12cd.png");
  GhMessage *slow = add_dm(f->store, 2, 1, t + 302 * 600, "https://slow.example/later.png");
  GhConversation *conversation = room_of(f->store, page);
  gh_conversation_accept(conversation);
  gh_conversation_mark_read(conversation);
  GhMessage *elsewhere = add_dm(f->store, 3, 1, t, "https://image.nostr.build/ab12cd.png");
  GhConversation *other = room_of(f->store, elsewhere);
  gh_conversation_accept(other);
  show(f, conversation, 640, 1100);
  static const GhHttpTransport transport = { owner_web_get, owner_web_finish };
  gh_conversation_view_enable_web_content(f->view, &transport, &web);
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  VisibleRowWait page_visible = { f->view, page };
  owner_to_latest(f, page);

  owner_click(f, page, "preview_button");
  owner_allow(f);
  StateWait loaded = { f, page, GH_LINK_PREVIEW_LOADED };
  spin_until(state_is, &loaded);
  owner_click(f, page, "og_load_image");
  owner_allow(f);
  OgWait art_wait = { f, page };
  spin_until(og_image_loaded, &art_wait);
  owner_click(f, image, "image_button");
  owner_allow(f);
  WebWait image_wait = { f, image, GH_WEB_IMAGE };
  spin_until(web_loaded, &image_wait);
  g_assert_cmpuint(web.asked->len, ==, 3);
  owner_shows_loaded(f, page, image, 3, &web);
  owner_screenshot(f, "1-allowed");

  /* The slow image: allowed, and left before it arrived. */
  blossom_fixture_set_hold(web.server, TRUE);
  owner_click(f, slow, "image_button");
  owner_allow(f);
  spin_until(web_held, web.server);
  g_assert_cmpuint(web.asked->len, ==, 4);

  /* Another conversation: the same image URL there is its own question. */
  gh_conversation_view_set_conversation(f->view, other);
  blossom_fixture_release_held(web.server);
  blossom_fixture_set_hold(web.server, FALSE);
  drain_idle();
  owner_click(f, elsewhere, "image_button");
  spin_until(dialog_presented, dialog);
  g_signal_emit_by_name(dialog, "response", "preview-cancel");
  close_dialog(ADW_DIALOG(dialog));
  owner_screenshot(f, "2-other-conversation");

  /* Back: everything allowed is shown again, nothing asked or fetched. */
  gh_conversation_view_set_conversation(f->view, conversation);
  owner_to_latest(f, page);
  owner_shows_loaded(f, page, image, 4, &web);
  owner_screenshot(f, "3-back");

  /* Through no conversation (a Message Request opened in between). */
  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_set_conversation(f->view, conversation);
  owner_to_latest(f, page);
  owner_shows_loaded(f, page, image, 4, &web);

  /* Recycled: scrolled far up (the rows go to other messages) and back.
   * Leave sticky-bottom before requesting GTK's new list anchor. */
  GtkListView *list = gh_conversation_view_get_message_list(f->view);
  gtk_adjustment_set_value(vadjustment(f->view), 0);
  gtk_list_view_scroll_to(list, 0, GTK_LIST_SCROLL_NONE, NULL);
  spin_until(scrolled_up, f->view);
  spin_until(item_gone, &page_visible);
  owner_to_latest(f, page);
  owner_shows_loaded(f, page, image, 4, &web);

  /* The slow image's next tap loads it, without a second question. */
  GtkWidget *button = row_child(row_for(f->view, slow), "image_button");
  g_assert_true(shown(button));
  click(button);
  drain_idle();
  g_assert_false(dialog_presented(dialog));
  WebWait slow_wait = { f, slow, GH_WEB_IMAGE };
  spin_until(web_loaded, &slow_wait);
  g_assert_cmpuint(web.asked->len, ==, 5);
  owner_screenshot(f, "4-recycled");

  /* Turning Web Content off still forgets all of it (charter §2.1). */
  g_settings_set_boolean(f->settings, "load-remote-images", TRUE);
  g_settings_set_boolean(f->settings, "load-remote-images", FALSE);
  drain_idle();
  g_assert_false(web_loaded(&image_wait));
  owner_click(f, image, "image_button");
  spin_until(dialog_presented, dialog);
  g_signal_emit_by_name(dialog, "response", "preview-cancel");
  close_dialog(ADW_DIALOG(dialog));
  g_assert_cmpuint(web.asked->len, ==, 5);

  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_enable_web_content(f->view, NULL, NULL);
  g_settings_reset(f->settings, "load-remote-images");
  drain_idle();
  g_object_unref(web.http);
  blossom_fixture_free(web.server);
  g_hash_table_unref(web.hosts);
  g_ptr_array_unref(web.asked);
}

/* A PNG of @width x @height opaque pixels. */
static GBytes *
png_of_size(int width, int height)
{
  gsize stride = (gsize)width * 4;
  guchar *pixels = g_malloc((gsize)height * stride);
  for (gsize i = 0; i < (gsize)height * stride; i++)
    pixels[i] = (guchar)(i % 4 == 3 ? 0xff : i * 7);
  g_autoptr(GBytes) data = g_bytes_new_take(pixels, (gsize)height * stride);
  g_autoptr(GdkTexture) texture =
    gdk_memory_texture_new(width, height, GDK_MEMORY_R8G8B8A8, data, stride);
  return gdk_texture_save_to_png_bytes(texture);
}

static void
budget_load(Fixture *f, GhMessage *message, gboolean ask)
{
  GtkWidget *button = row_child(row_for(f->view, message), "image_button");
  g_assert_true(shown(button));
  click(button);
  if (ask)
    owner_allow(f);
  else
    g_assert_false(dialog_presented(view_child(f->view, "preview_dialog")));
  WebWait wait = { f, message, GH_WEB_IMAGE };
  spin_until(web_loaded, &wait);
}

static gboolean
image_kept(Fixture *f, GhMessage *message)
{
  GhLinkPreviewState state;
  return gh_conversation_view_get_web_texture(f->view, message, GH_WEB_IMAGE, &state) != NULL;
}

/* nostrc-bgjcp: what the session keeps loaded (groundhog/remember-consent)
 * has a memory budget, through the real view, rows and GhNetHttp. Past it
 * the least recently viewed image is given up: its row offers it again,
 * and the kept allow loads it without asking; one image shown under many
 * messages counts once. */
static void
test_web_texture_budget(Fixture *f, G_GNUC_UNUSED gconstpointer data)
{
  g_settings_set_string(f->settings, "network-mode", "none");
  OwnerWeb web = { gh_net_http_new(f->settings), blossom_fixture_new(),
                   g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free),
                   g_ptr_array_new_with_free_func(g_free) };
  g_autoptr(GBytes) small = png_of_size(64, 48);
  g_autoptr(GBytes) middle = png_of_size(80, 60);
  g_autoptr(GBytes) large = png_of_size(56, 42);
  owner_serve(&web, "one.example", small);
  owner_serve(&web, "two.example", middle);
  owner_serve(&web, "three.example", large);
  const gsize one_bytes = 64 * 48 * 4, two_bytes = 80 * 60 * 4, three_bytes = 56 * 42 * 4;
  gint64 t = noon_today();
  GhMessage *one = add_dm(f->store, 2, 1, t, "https://one.example/a.png");
  GhMessage *two = add_dm(f->store, 2, 1, t + 60, "https://two.example/b.png");
  GhMessage *again = add_dm(f->store, 2, 1, t + 120, "https://one.example/a.png");
  GhConversation *conversation = room_of(f->store, one);
  gh_conversation_accept(conversation);
  GhMessage *three = add_dm(f->store, 3, 1, t, "https://three.example/c.png");
  GhConversation *other = room_of(f->store, three);
  gh_conversation_accept(other);
  show(f, conversation, 640, 700);
  static const GhHttpTransport transport = { owner_web_get, owner_web_finish };
  gh_conversation_view_enable_web_content(f->view, &transport, &web);
  /* Room for the first two, not the third. */
  gh_conversation_view_set_web_texture_budget(f->view, one_bytes + two_bytes + 16);

  budget_load(f, one, TRUE);
  g_assert_cmpuint(gh_conversation_view_get_web_texture_bytes(f->view), ==, one_bytes);
  /* The same address again in this conversation: no request, counted once. */
  WebWait again_wait = { f, again, GH_WEB_IMAGE };
  gh_conversation_view_auto_load(f->view, again, GH_WEB_IMAGE);
  spin_until(web_loaded, &again_wait);
  g_assert_cmpuint(web.asked->len, ==, 1);
  g_assert_cmpuint(gh_conversation_view_get_web_texture_bytes(f->view), ==, one_bytes);
  budget_load(f, two, TRUE);
  g_assert_cmpuint(web.asked->len, ==, 2);
  g_assert_cmpuint(gh_conversation_view_get_web_texture_bytes(f->view), ==,
                   one_bytes + two_bytes);
  /* The first image is viewed last (as a row showing it does). */
  g_assert_true(image_kept(f, one));
  g_assert_true(image_kept(f, again));

  /* Another conversation's image does not fit: the least recently viewed
   * (the second) is given up, the rest kept. */
  gh_conversation_view_set_conversation(f->view, other);
  drain_idle();
  budget_load(f, three, TRUE);
  g_assert_cmpuint(web.asked->len, ==, 3);
  g_assert_cmpuint(gh_conversation_view_get_web_texture_bytes(f->view), ==,
                   one_bytes + three_bytes);
  g_assert_cmpuint(gh_conversation_view_get_web_texture_bytes(f->view), <=,
                   one_bytes + two_bytes + 16);
  g_assert_true(image_kept(f, three));
  g_assert_false(image_kept(f, two));
  g_assert_true(image_kept(f, one));
  render_shot(f, NULL, "budget-other");

  /* Back: the given-up image offers itself again and loads without being
   * asked about (the allow is kept); now the third is the oldest. */
  gh_conversation_view_set_conversation(f->view, conversation);
  drain_idle();
  GhMessageRow *row = row_for(f->view, two);
  g_assert_true(shown(row_child(row, "image_button")));
  g_assert_false(shown(row_child(row, "remote_image")));
  render_shot(f, NULL, "budget-evicted");
  budget_load(f, two, FALSE);
  g_assert_cmpuint(web.asked->len, ==, 4);
  g_assert_false(image_kept(f, three));
  g_assert_cmpuint(gh_conversation_view_get_web_texture_bytes(f->view), ==,
                   one_bytes + two_bytes);
  g_assert_true(shown(row_child(row_for(f->view, two), "remote_image")));
  render_shot(f, NULL, "budget-reloaded");

  gh_conversation_view_set_conversation(f->view, NULL);
  gh_conversation_view_enable_web_content(f->view, NULL, NULL);
  drain_idle();
  g_assert_cmpuint(gh_conversation_view_get_web_texture_bytes(f->view), ==, 0);
  g_object_unref(web.http);
  blossom_fixture_free(web.server);
  g_hash_table_unref(web.hosts);
  g_ptr_array_unref(web.asked);
}

/* ---- bubble padding (owner request, groundhog/bubble-menu) ------------------------- */

/* The space between a bubble's edge and its content, per side (start, top,
 * end, bottom), from the bounds of its visible children. */
static void
bubble_insets(GhMessageRow *row, double insets[4])
{
  /* In the bubble line's coordinates: the bubble's own bounds include its
   * padding and border, which its coordinate system starts inside. */
  GtkWidget *bubble = row_child(row, "bubble");
  GtkWidget *line = gtk_widget_get_parent(bubble);
  graphene_rect_t outer;
  g_assert_true(gtk_widget_compute_bounds(bubble, line, &outer));
  double left = G_MAXDOUBLE, top = G_MAXDOUBLE, right = 0, bottom = 0;
  for (GtkWidget *c = gtk_widget_get_first_child(bubble); c; c = gtk_widget_get_next_sibling(c)) {
    if (!gtk_widget_get_visible(c) || !gtk_widget_get_child_visible(c) || GTK_IS_POPOVER(c) ||
        gtk_widget_get_height(c) == 0)
      continue;
    graphene_rect_t b;
    g_assert_true(gtk_widget_compute_bounds(c, line, &b));
    left = MIN(left, b.origin.x);
    top = MIN(top, b.origin.y);
    right = MAX(right, b.origin.x + b.size.width);
    bottom = MAX(bottom, b.origin.y + b.size.height);
  }
  insets[0] = left - outer.origin.x;
  insets[1] = top - outer.origin.y;
  insets[2] = outer.origin.x + outer.size.width - right;
  insets[3] = outer.origin.y + outer.size.height - bottom;
}

static gboolean
bubbles_laid_out(gpointer data)
{
  GPtrArray *rows = data;
  for (guint i = 0; i < rows->len; i++) {
    GtkWidget *bubble = row_child(g_ptr_array_index(rows, i), "bubble");
    if (!gtk_widget_get_mapped(bubble) || gtk_widget_get_height(bubble) == 0)
      return FALSE;
  }
  return TRUE;
}

static void
maybe_save_bubble_png(Fixture *f, GtkWidget *popover, const char *stage)
{
  const char *prefix = g_getenv("GROUNDHOG_BUBBLE_SHOTS");
  if (!prefix)
    return;
  drain_idle();
  gboolean painted = FALSE;
  GdkFrameClock *clock = gtk_widget_get_frame_clock(GTK_WIDGET(f->window));
  gulong handler = g_signal_connect(clock, "after-paint", G_CALLBACK(on_table_painted), &painted);
  gtk_widget_queue_draw(GTK_WIDGET(f->window));
  spin_until(is_true, &painted);
  g_signal_handler_disconnect(clock, handler);
  if (popover)
    gtk_test_widget_wait_for_draw(popover);
  g_autofree gchar *path = g_strdup_printf("%s-%s.png", prefix, stage);
  save_png_path(GTK_WIDGET(f->window), popover, path);
}

static gboolean
refuse_delete(GhConversation *conversation, GhMessage *message, gboolean for_everyone,
              gpointer data, GError **error)
{
  (void)conversation; (void)message; (void)for_everyone; (void)data;
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "refused");
  return FALSE;
}

/* Text, a table, a code block, a link, own and others' bubbles, with a
 * reaction: the same padding on all four sides of every bubble, wide and
 * compact. */
static void
test_bubble_padding(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 t = noon_today();
  GhMessage *text = add_dm(f->store, 2, 1, t, "Hi! Are you around later?");
  GhMessage *table = add_dm(f->store, 2, 1, t + 60, bot_table_body);
  GhMessage *own = add_dm(f->store, 1, 2, t + 120, "Yes, after five.");
  GhMessage *code = add_dm(f->store, 1, 2, t + 180,
                           "Run this:\n\n```sh\nls -la | grep x\n```\nDone.");
  GhMessage *link = add_dm(f->store, 2, 1, t + 240, "See https://example.com/a");
  GhConversation *conversation = room_of(f->store, text);
  gh_conversation_accept(conversation);
  g_autoptr(GhReactionStore) reactions = gh_reaction_store_new();
  gh_reaction_store_set_account(reactions, hex[1], NULL, NULL, NULL);
  g_autoptr(GhReaction) reaction = gh_reaction_new(gh_message_get_rumor_id(own),
    "padding-reaction", hex[2], "\xf0\x9f\x91\x8d", now_seconds(), gh_message_get_room_id(own));
  g_assert_true(gh_reaction_store_admit(reactions, reaction, NULL));
  gh_conversation_view_set_reaction_store(f->view, reactions);
  static const int widths[] = { 760, 360 };
  for (guint w = 0; w < G_N_ELEMENTS(widths); w++) {
    show(f, conversation, widths[w], 900);
    GhMessage *messages[] = { text, table, own, code, link };
    g_autoptr(GPtrArray) rows = g_ptr_array_new();
    for (guint i = 0; i < G_N_ELEMENTS(messages); i++)
      g_ptr_array_add(rows, row_for(f->view, messages[i]));
    spin_until(row_has_table, g_ptr_array_index(rows, 1));
    spin_until(bubbles_laid_out, rows);
    drain_idle();
    maybe_save_bubble_png(f, NULL, w == 0 ? "wide" : "compact");
    for (guint i = 0; i < rows->len; i++) {
      double insets[4];
      bubble_insets(g_ptr_array_index(rows, i), insets);
      g_test_message("row %u insets %.1f %.1f %.1f %.1f", i, insets[0], insets[1], insets[2],
                     insets[3]);
      for (guint side = 0; side < 4; side++)
        g_assert_cmpfloat_with_epsilon(insets[side], 10, 0.5);
    }
  }
  /* The bubble's menu, with a selection and Delete offered (evidence). */
  if (g_getenv("GROUNDHOG_BUBBLE_SHOTS")) {
    show(f, conversation, 760, 900);
    gh_conversation_view_set_delete_func(f->view, refuse_delete, NULL, NULL);
    GhMessageRow *row = row_for(f->view, own);
    g_autoptr(GPtrArray) shown_rows = g_ptr_array_new();
    g_ptr_array_add(shown_rows, row);
    spin_until(bubbles_laid_out, shown_rows);
    gtk_label_select_region(GTK_LABEL(row_child(row, "body_label")), 0, 4);
    GtkPopover *menu = open_menu(row);
    maybe_save_bubble_png(f, GTK_WIDGET(menu), "menu");
    close_popover(menu);
    gh_conversation_view_set_delete_func(f->view, NULL, NULL, NULL);
  }
  gh_conversation_view_set_reaction_store(f->view, NULL);
}

/* The bubble's own menu: no Cut, Paste, Delete or Insert Emoji; Copy only
 * with a selection (the selected text), Copy Message (the whole message),
 * Add Reaction; opened by right-click and by Menu / Shift+F10. */
static GtkEventController *
find_controller(GtkWidget *widget, GType type, GtkPropagationPhase phase)
{
  g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(widget);
  for (guint i = 0; i < g_list_model_get_n_items(controllers); i++) {
    g_autoptr(GtkEventController) controller = g_list_model_get_item(controllers, i);
    if (G_TYPE_CHECK_INSTANCE_TYPE(controller, type) &&
        gtk_event_controller_get_propagation_phase(controller) == phase &&
        (!GTK_IS_GESTURE_CLICK(controller) ||
         gtk_gesture_single_get_button(GTK_GESTURE_SINGLE(controller)) == GDK_BUTTON_SECONDARY))
      return controller;
  }
  return NULL;
}

static void
take_copied(Fixture *f, const gchar *expected)
{
  g_assert_cmpstr(f->copied, ==, expected);
  g_clear_pointer(&f->copied, g_free);
}

static gboolean
press_menu_key(Fixture *f, guint keyval, GdkModifierType state)
{
  GtkWidget *list = GTK_WIDGET(gh_conversation_view_get_message_list(f->view));
  GtkEventController *keys = find_controller(list, GTK_TYPE_EVENT_CONTROLLER_KEY,
                                             GTK_PHASE_CAPTURE);
  g_assert_nonnull(keys);
  gboolean handled = FALSE;
  g_signal_emit_by_name(keys, "key-pressed", keyval, 0, state, &handled);
  return handled;
}

/* Right-clicks @area as a pointer would: its capture-phase gesture, ahead
 * of any label's own; returns the row's menu, shown. */
static GtkPopover *
right_click(GhMessageRow *row, GtkWidget *area)
{
  GtkEventController *click = find_controller(area, GTK_TYPE_GESTURE_CLICK, GTK_PHASE_CAPTURE);
  g_assert_nonnull(click);
  g_assert_nonnull(find_controller(area, GTK_TYPE_GESTURE_LONG_PRESS, GTK_PHASE_CAPTURE));
  g_signal_emit_by_name(click, "pressed", 1, 4.0, 4.0);
  GtkPopover *menu = gh_message_row_get_menu(row);
  g_assert_true(GTK_IS_POPOVER_MENU(menu));
  spin_until(popover_mapped, menu);
  gtk_test_widget_wait_for_draw(GTK_WIDGET(menu));
  return menu;
}

/* nostrc-yloj8: the selectable text outside the bubble (a link preview's
 * title and text) and the shared note's card have the row's own menu, not
 * GTK's label menu: Copy with a selection, Copy Link for the address, and
 * nothing that edits text. */
static void
test_area_menus(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 t = noon_today();
  const gchar *link = "https://news.example/story";
  g_autofree gchar *text = g_strdup_printf("Read %s", link);
  GhMessage *message = add_dm(f->store, 2, 1, t, text);
  const gchar *note = "nostr:note1zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zyg3zygsglnzgl";
  GhMessage *mention = add_dm(f->store, 2, 1, t + 60, note);
  GhConversation *conversation = room_of(f->store, message);
  gh_conversation_accept(conversation);
  gh_conversation_view_set_link_preview_fetcher(f->view, fake_fetch, fake_finish, f, NULL);
  show(f, conversation, 700, 600);

  GhMessageRow *row = row_for(f->view, message);
  click(row_child(row, "preview_button"));
  AdwAlertDialog *dialog = view_child(f->view, "preview_dialog");
  spin_until(dialog_presented, dialog);
  g_signal_emit_by_name(dialog, "response", "preview-show");
  close_dialog(ADW_DIALOG(dialog));
  answer_fetch(f, NULL, NULL);
  StateWait failed = { f, message, GH_LINK_PREVIEW_FAILED };
  spin_until(state_is, &failed);
  row = row_for(f->view, message);
  GtkLabel *preview_text = row_child(row, "preview_text");
  g_assert_true(shown(preview_text));
  g_assert_true(gtk_label_get_selectable(preview_text));
  g_assert_cmpstr(text_of(preview_text), ==, "The preview couldn't be loaded.");

  /* Nothing selected: Copy Link only. */
  GtkWidget *preview_box = row_child(row, "preview_box");
  GtkPopover *menu = right_click(row, preview_box);
  g_autofree gchar *plain = menu_labels(menu);
  g_assert_cmpstr(plain, ==, "Copy _Link");
  choose_clipboard_item(menu, "Copy _Link");
  take_copied(f, link);

  /* A selection there: Copy copies it. */
  gtk_label_select_region(preview_text, 4, 11);
  menu = right_click(row, preview_box);
  g_autofree gchar *selected = menu_labels(menu);
  g_assert_cmpstr(selected, ==, "_Copy|Copy _Link");
  render_shot(f, menu, "preview-menu");
  menu_choose(menu, "_Copy");
  take_copied(f, "preview");

  /* Menu with the preview's text focused: its menu, not the bubble's. */
  gtk_widget_grab_focus(GTK_WIDGET(preview_text));
  g_assert_true(press_menu_key(f, GDK_KEY_Menu, 0));
  menu = gh_message_row_get_menu(row);
  spin_until(popover_mapped, menu);
  gtk_test_widget_wait_for_draw(GTK_WIDGET(menu));
  g_autofree gchar *keyed = menu_labels(menu);
  g_assert_true(g_str_has_suffix(keyed, "Copy _Link"));
  g_assert_null(strstr(keyed, "Message"));
  close_popover(menu);

  /* The shared note's card: Copy Link copies its nostr: address. */
  GhMessageRow *mention_row = row_for(f->view, mention);
  GtkWidget *reference_box = row_child(mention_row, "reference_box");
  g_assert_true(shown(reference_box));
  menu = right_click(mention_row, reference_box);
  g_autofree gchar *card = menu_labels(menu);
  g_assert_cmpstr(card, ==, "Copy _Link");
  render_shot(f, menu, "card-menu");
  menu_choose(menu, "Copy _Link");
  const gchar *address = NULL;
  g_assert_true(gh_conversation_view_get_reference(f->view, mention, &address));
  g_assert_true(g_str_has_prefix(address, "nostr:"));
  take_copied(f, address);
  gh_conversation_view_set_link_preview_fetcher(f->view, NULL, NULL, NULL, NULL);
  spin_until(not_loading, f);
}

static void
test_bubble_menu(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 t = noon_today();
  GhMessage *incoming = add_dm(f->store, 2, 1, t, "Incoming words");
  GhMessage *own = add_dm(f->store, 1, 2, t + 60, "Hello there, friend");
  GhConversation *conversation = room_of(f->store, own);
  gh_conversation_accept(conversation);
  show(f, conversation, 700, 600);
  GhMessageRow *row = row_for(f->view, own);
  GtkLabel *body = row_child(row, "body_label");

  /* No selection: no Copy; nothing that edits text. */
  GtkPopover *menu = open_menu(row);
  g_autofree gchar *plain = menu_labels(menu);
  g_assert_cmpstr(plain, ==, "Copy _Message|Add _Reaction…");
  choose_clipboard_item(menu, "Copy _Message");
  take_copied(f, "Hello there, friend");

  /* A selection: Copy copies just it; Copy Message still the whole. */
  gtk_label_select_region(body, 6, 11);
  menu = open_menu(row);
  g_autofree gchar *selected = menu_labels(menu);
  g_assert_cmpstr(selected, ==, "_Copy|Copy _Message|Add _Reaction…");
  menu_choose(menu, "_Copy");
  take_copied(f, "there");
  gtk_label_select_region(body, 6, 11);
  menu_choose(open_menu(row), "Copy _Message");
  take_copied(f, "Hello there, friend");

  /* Right-click on the bubble, caught before the label's own gesture. */
  GtkWidget *bubble = row_child(row, "bubble");
  GtkEventController *click = find_controller(bubble, GTK_TYPE_GESTURE_CLICK, GTK_PHASE_CAPTURE);
  g_assert_nonnull(click);
  g_signal_emit_by_name(click, "pressed", 1, 4.0, 4.0);
  menu = gh_message_row_get_menu(row);
  spin_until(popover_mapped, menu);
  gtk_test_widget_wait_for_draw(GTK_WIDGET(menu));
  close_popover(menu);
  g_assert_nonnull(find_controller(bubble, GTK_TYPE_GESTURE_LONG_PRESS, GTK_PHASE_CAPTURE));

  /* Shift+F10 and Menu with the text focused, and on the list item. */
  gtk_widget_grab_focus(GTK_WIDGET(body));
  g_assert_true(press_menu_key(f, GDK_KEY_F10, GDK_SHIFT_MASK));
  menu = gh_message_row_get_menu(row);
  spin_until(popover_mapped, menu);
  gtk_test_widget_wait_for_draw(GTK_WIDGET(menu));
  close_popover(menu);
  g_assert_false(press_menu_key(f, GDK_KEY_F10, 0));
  GtkWidget *item = item_for(f->view, incoming);
  gtk_widget_grab_focus(item);
  /* The window's focus, not gtk_widget_has_focus(): that also needs the
   * window to be the desktop's active one, which a parallel test or the
   * desktop can take at any time (nostrc-9g6e). */
  g_assert_true(gtk_root_get_focus(gtk_widget_get_root(item)) == item);
  g_assert_true(press_menu_key(f, GDK_KEY_Menu, 0));
  GhMessageRow *incoming_row = row_for(f->view, incoming);
  GtkPopover *incoming_menu = gh_message_row_get_menu(incoming_row);
  g_assert_nonnull(incoming_menu);
  spin_until(popover_mapped, incoming_menu);
  gtk_test_widget_wait_for_draw(GTK_WIDGET(incoming_menu));

  /* Add Reaction opens the picker. */
  menu_choose(incoming_menu, "Add _Reaction…");
  g_autoptr(GPtrArray) pickers = g_ptr_array_new();
  collect(GTK_WIDGET(incoming_row), GH_TYPE_REACTION_PICKER, pickers);
  g_assert_cmpuint(pickers->len, ==, 1);
  spin_until(popover_mapped, g_ptr_array_index(pickers, 0));
  close_popover(g_ptr_array_index(pickers, 0));
}

typedef struct {
  GhConversationStore *store;
  guint calls;
  gchar *rumor_id;
  gboolean for_everyone;
  gboolean refuse;
} DeleteCall;

static gboolean
capture_delete(GhConversation *conversation, GhMessage *message, gboolean for_everyone,
               gpointer data, GError **error)
{
  DeleteCall *call = data;
  g_assert_cmpstr(gh_conversation_get_room_id(conversation), ==,
                  gh_message_get_room_id(message));
  call->calls++;
  g_free(call->rumor_id);
  call->rumor_id = g_strdup(gh_message_get_rumor_id(message));
  call->for_everyone = for_everyone;
  if (call->refuse) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "refused");
    return FALSE;
  }
  /* As gh_store_conversations_delete_message() does to the model. */
  g_assert_true(gh_conversation_store_remove_message(call->store, call->rumor_id));
  return TRUE;
}

/* Closing a focused menu and recycling its row in the same frame must not
 * leave GTK's deferred focus move retaining an unrealized popover. */
static void
test_bubble_menu_close_lifetime(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *message = add_dm(f->store, 2, 1, noon_today(), "Close this menu");
  GhConversation *conversation = room_of(f->store, message);
  gh_conversation_accept(conversation);
  show(f, conversation, 640, 360);
  GtkPopover *menu = open_menu(row_for(f->view, message));
  g_assert_true(gtk_widget_child_focus(GTK_WIDGET(menu), GTK_DIR_TAB_FORWARD));
  GtkRoot *root = GTK_ROOT(f->window);
  GtkWidget *focus = gtk_root_get_focus(root);
  g_assert_nonnull(focus);
  g_assert_true(focus == GTK_WIDGET(menu) || gtk_widget_is_ancestor(focus, GTK_WIDGET(menu)));
  gpointer weak = menu;
  g_object_add_weak_pointer(G_OBJECT(menu), &weak);

  /* No frame or drain between popdown and row removal. This also covers
   * GTK's own menu dismissal, not just product-initiated popdown calls. */
  gtk_popover_popdown(menu);
  focus = gtk_root_get_focus(root);
  g_assert_true(!focus || (focus != GTK_WIDGET(menu) &&
                           !gtk_widget_is_ancestor(focus, GTK_WIDGET(menu))));
  gh_conversation_view_set_conversation(f->view, NULL);
  spin_until(is_null, &weak);
}

static gboolean
row_gone(gpointer data)
{
  gpointer *args = data;
  return item_for(args[0], args[1]) == NULL;
}

static void
confirm_delete(Fixture *f, GhMessageRow *row, const gchar *label, const gchar *heading,
               const gchar *response)
{
  menu_choose(open_menu(row), label);
  AdwAlertDialog *dialog = view_child(f->view, "delete_dialog");
  spin_until(dialog_presented, dialog);
  g_assert_cmpstr(adw_alert_dialog_get_heading(dialog), ==, heading);
  g_assert_cmpint(adw_alert_dialog_get_response_appearance(dialog, "delete-confirm"), ==,
                  ADW_RESPONSE_DESTRUCTIVE);
  g_signal_emit_by_name(dialog, "response", response);
  close_dialog(ADW_DIALOG(dialog));
}

static void
test_bubble_delete(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 t = noon_today();
  GhMessage *incoming = add_dm(f->store, 2, 1, t, "Incoming words");
  GhMessage *own = add_dm(f->store, 1, 2, t + 60, "Mine to take back");
  GhMessage *keep = add_dm(f->store, 2, 1, t + 120, "Keep this one");
  GhConversation *conversation = room_of(f->store, own);
  gh_conversation_accept(conversation);
  DeleteCall call = { .store = f->store };
  gh_conversation_view_set_delete_func(f->view, capture_delete, &call, NULL);
  show(f, conversation, 700, 600);
  g_autofree gchar *own_id = g_strdup(gh_message_get_rumor_id(own));
  g_autofree gchar *incoming_id = g_strdup(gh_message_get_rumor_id(incoming));

  /* Own messages offer both delete choices but no Hide/Report actions (§3.10).
   * Incoming messages keep account actions alongside Delete for Me (§3.13). */
  GtkPopover *menu = open_menu(row_for(f->view, own));
  g_autofree gchar *own_labels = menu_labels(menu);
  g_assert_cmpstr(own_labels, ==,
                  "Copy _Message|Add _Reaction…|_Delete for Me…|Delete for _Everyone…");
  close_popover(menu);
  menu = open_menu(row_for(f->view, incoming));
  g_autofree gchar *incoming_labels = menu_labels(menu);
  g_assert_cmpstr(incoming_labels, ==,
                  "Copy _Message|Add _Reaction…|_Delete for Me…"
#if GROUNDHOG_HAVE_SOCIAL_LISTS
                  "|_Hide Account…|_Report Account…"
#endif
  );
  close_popover(menu);
  g_assert_true(gh_conversation_view_can_delete_message(f->view, own, TRUE));
  g_assert_false(gh_conversation_view_can_delete_message(f->view, incoming, TRUE));

  /* Cancel deletes nothing. */
  confirm_delete(f, row_for(f->view, own), "Delete for _Everyone…", "Delete for Everyone?",
                 "delete-cancel");
  g_assert_cmpuint(call.calls, ==, 0);

  /* A failure leaves the message. */
  call.refuse = TRUE;
  confirm_delete(f, row_for(f->view, incoming), "_Delete for Me…", "Delete for Me?",
                 "delete-confirm");
  g_assert_cmpuint(call.calls, ==, 1);
  g_assert_nonnull(item_for(f->view, incoming));
  call.refuse = FALSE;

  /* Confirmed: the callback gets the message and the choice; it leaves. */
  confirm_delete(f, row_for(f->view, own), "Delete for _Everyone…", "Delete for Everyone?",
                 "delete-confirm");
  g_assert_cmpuint(call.calls, ==, 2);
  g_assert_cmpstr(call.rumor_id, ==, own_id);
  g_assert_true(call.for_everyone);
  gpointer own_args[] = { f->view, own };
  spin_until(row_gone, own_args);
  confirm_delete(f, row_for(f->view, incoming), "_Delete for Me…", "Delete for Me?",
                 "delete-confirm");
  g_assert_cmpuint(call.calls, ==, 3);
  g_assert_cmpstr(call.rumor_id, ==, incoming_id);
  g_assert_false(call.for_everyone);
  gpointer incoming_args[] = { f->view, incoming };
  spin_until(row_gone, incoming_args);
  g_assert_nonnull(item_for(f->view, keep));

  /* A stale request (the message went meanwhile) does nothing. */
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.delete-message", "(sb)",
                             own_id, FALSE);
  g_assert_false(dialog_presented(view_child(f->view, "delete_dialog")));

  /* Without a delete callback, Hide/Report remain available on incoming messages. */
  gh_conversation_view_set_delete_func(f->view, NULL, NULL, NULL);
  menu = open_menu(row_for(f->view, keep));
  g_autofree gchar *none = menu_labels(menu);
  g_assert_cmpstr(none, ==,
                  "Copy _Message|Add _Reaction…"
#if GROUNDHOG_HAVE_SOCIAL_LISTS
                  "|_Hide Account…|_Report Account…"
#endif
  );
  close_popover(menu);
  g_free(call.rumor_id);
}

/* ---- Delete in groups (groundhog/deletion) --------------------------------------------- */

/* A kind-9 group message by key index @author: an MLS inner event of group
 * "0123456789abcdef" (@mls) or a NIP-29 event of group "delete-group",
 * admitted to the model as the services do. Borrowed. */
static GhMessage *
add_group_message(GhConversationStore *store, gboolean mls, guint author, gint64 created_at,
                  const gchar *content)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, 9);
  nostr_event_set_pubkey(event, hex[author]);
  nostr_event_set_created_at(event, created_at);
  nostr_event_set_content(event, content);
  if (!mls)
    nostr_event_set_tags(event, nostr_tags_new(1, nostr_tag_new("h", "delete-group", NULL)));
  else
    nostr_event_set_tags(event, nostr_tags_new(0));
  /* A member's NIP-29 event is signed; the account's own echo is not. */
  if (!mls && author != 1)
    g_assert_cmpint(nostr_event_sign(event, secrets[author]), ==, 0);
  else
    event->id = nostr_event_get_id(event);
  g_autofree gchar *json = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) message = mls
    ? gh_message_new_from_mls(hex[1], "0123456789abcdef", json, &error)
    : gh_message_new_from_nip29_event(hex[1], "wss://relay.example.com", json, &error);
  g_assert_no_error(error);
  g_assert_cmpint(gh_conversation_store_add_message(store, message, &error), ==,
                  GH_CONVERSATION_ADD_NEW);
  g_assert_no_error(error);
  return message;
}

static GhMessage *
add_stream_anchor(Fixture *f, guint author, gint kind, gint64 at, const gchar *body,
                  NostrTags *tags)
{
  NostrEvent *event = nostr_event_new();
  nostr_event_set_kind(event, kind);
  nostr_event_set_pubkey(event, hex[author]);
  nostr_event_set_created_at(event, at);
  nostr_event_set_content(event, body);
  nostr_event_set_tags(event, tags);
  event->id = nostr_event_get_id(event);
  g_autofree gchar *wire = nostr_event_serialize_compact(event);
  nostr_event_free(event);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhMessage) message = gh_message_new_from_mls(hex[1], "0123456789abcdef", wire, &error);
  g_assert_no_error(error);
  g_assert_cmpint(gh_conversation_store_admit(f->store, message, NULL, &error), ==,
                  GH_CONVERSATION_ADD_NEW);
  g_assert_no_error(error);
  return message;
}

static NostrTags *
stream_start_tags(const gchar *stream, const gchar *expires)
{
  NostrTags *tags = nostr_tags_new(4, nostr_tag_new("stream", stream, NULL),
    nostr_tag_new("stream-type", "text", NULL), nostr_tag_new("final-kind", "9", NULL),
    nostr_tag_new("route", "quic", NULL));
  if (expires)
    nostr_tags_append(tags, nostr_tag_new("expiration", expires, NULL));
  return tags;
}

static gboolean
timeline_dropped_expired_stream(gpointer data)
{
  return timeline_length(GH_CONVERSATION_VIEW(data)) == 2;
}

static void
test_stream_pending(Fixture *f, gconstpointer data)
{
  (void)data;
  gint64 now = now_seconds();
  const gchar *stream = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
  GhMessage *start = add_stream_anchor(f, 2, 1200, now, "{}", stream_start_tags(stream, NULL));
  GhConversation *room = room_of(f->store, start);
  gh_conversation_view_set_conversation(f->view, room);
  g_assert_cmpuint(timeline_length(f->view), ==, 1);
  g_assert_cmpstr(gh_timeline_item_get_event_text(timeline_item(f->view, 0)), ==, "Agent is writing…");
  const gchar *start_id = gh_message_get_rumor_id(start);

  /* A different member cannot dismiss the pending stream. */
  add_stream_anchor(f, 3, 9, now, "Other member",
    nostr_tags_new(2, nostr_tag_new("stream", stream, NULL),
                      nostr_tag_new("stream-start", start_id, NULL)));
  g_assert_cmpuint(timeline_length(f->view), ==, 2);
  add_stream_anchor(f, 2, 9, now, "Durable answer",
    nostr_tags_new(2, nostr_tag_new("stream", stream, NULL),
                      nostr_tag_new("stream-start", start_id, NULL)));
  g_assert_cmpuint(timeline_length(f->view), ==, 2);
  for (guint i = 0; i < 2; ++i)
    g_assert_nonnull(gh_timeline_item_get_message(timeline_item(f->view, i)));

  add_stream_anchor(f, 2, 1200, now - 120, "{}", stream_start_tags(stream, NULL));
  g_assert_cmpuint(timeline_length(f->view), ==, 2);
  g_autofree gchar *expires = g_strdup_printf("%" G_GINT64_FORMAT, now_seconds() + 2);
  add_stream_anchor(f, 2, 1200, now_seconds(), "{}", stream_start_tags(stream, expires));
  g_assert_cmpuint(timeline_length(f->view), ==, 3);
  spin_until(timeline_dropped_expired_stream, f->view);
}

static gboolean
can_ask_group(GhConversation *conversation, gpointer data)
{
  g_assert_cmpint(gh_conversation_get_backend(conversation), ==, GH_CONVERSATION_BACKEND_MLS);
  return *(gboolean *)data;
}

/* nostrc-vsrnf: history and chips remain readable in a left group, but
 * neither the button, menu, a stale picker nor a chip can send a reaction. */
static void
test_left_group_reactions(Fixture *f, gconstpointer data)
{
  (void)data;
  GhMessage *target = add_group_message(f->store, TRUE, 2, now_seconds(), "react here");
  GhConversation *conversation = room_of(f->store, target);
  g_autoptr(GhReactionStore) reactions = gh_reaction_store_new();
  gh_reaction_store_set_account(reactions, hex[1], NULL, NULL, NULL);
  g_autoptr(GhReaction) reaction = gh_reaction_new(gh_message_get_rumor_id(target),
    "left-group-reaction", hex[2], "👍", now_seconds(), gh_message_get_room_id(target));
  g_assert_true(gh_reaction_store_admit(reactions, reaction, NULL));
  gh_conversation_view_set_reaction_store(f->view, reactions);
  ReactCall call = { 0 };
  gh_conversation_view_set_reaction_func(f->view, capture_react, &call, NULL);
  gboolean active = TRUE;
  gh_conversation_view_set_can_ask_func(f->view, can_ask_group, &active, NULL);
  show(f, conversation, 640, 360);
  GhMessageRow *row = row_for(f->view, target);
  GtkWidget *bar = row_child(row, "reaction_bar");
  g_assert_nonnull(bar);
  g_assert_true(gtk_widget_is_sensitive(bar));
  g_assert_true(shown(row_child(row, "react_button")));
  click(row_child(row, "react_button"));
  g_autoptr(GPtrArray) pickers = g_ptr_array_new();
  collect(GTK_WIDGET(row), GH_TYPE_REACTION_PICKER, pickers);
  g_assert_cmpuint(pickers->len, ==, 1);

  active = FALSE;
  gh_conversation_view_set_can_ask_func(f->view, can_ask_group, &active, NULL);
  g_assert_false(gtk_widget_get_visible(row_child(row, "react_button")));
  g_assert_false(gtk_widget_is_sensitive(bar));
  g_assert_cmpuint(chip_count(bar), ==, 1);
  g_assert_false(gtk_widget_get_visible(g_ptr_array_index(pickers, 0)));
  g_autofree gchar *labels = menu_labels(open_menu(row));
  g_assert_null(strstr(labels, "Reaction"));
  close_popover(gh_message_row_get_menu(row));
  g_signal_emit_by_name(bar, "reaction-toggled", "👍", TRUE);
  g_signal_emit_by_name(g_ptr_array_index(pickers, 0), "emoji-picked", "❤️");
  gtk_widget_activate_action(GTK_WIDGET(f->view), "conversation.react", "(ssb)",
                            gh_message_get_rumor_id(target), "👍", FALSE);
  g_assert_cmpuint(call.calls, ==, 0);

  active = TRUE;
  gh_conversation_view_set_can_ask_func(f->view, can_ask_group, &active, NULL);
  g_assert_true(gtk_widget_get_visible(row_child(row, "react_button")));
  g_assert_true(gtk_widget_is_sensitive(bar));
  g_signal_emit_by_name(bar, "reaction-toggled", "👍", TRUE);
  g_assert_cmpuint(call.calls, ==, 1);
  g_free(call.emoji);
}

/* Opt-in evidence: GROUNDHOG_DELETION_SCREENSHOTS=<dir> saves
 * <dir>/groundhog-deletion-<name>.png with the app stylesheet. */
static void
maybe_save_deletion_png(Fixture *f, GtkWidget *popover, const gchar *name)
{
  const char *dir = g_getenv("GROUNDHOG_DELETION_SCREENSHOTS");
  if (!dir)
    return;
  drain_idle();
  gboolean painted = FALSE;
  GdkFrameClock *clock = gtk_widget_get_frame_clock(GTK_WIDGET(f->window));
  gulong handler = g_signal_connect(clock, "after-paint", G_CALLBACK(on_table_painted), &painted);
  gtk_widget_queue_draw(GTK_WIDGET(f->window));
  spin_until(is_true, &painted);
  g_signal_handler_disconnect(clock, handler);
  g_autofree gchar *path = g_strdup_printf("%s/groundhog-deletion-%s.png", dir, name);
  save_png_path(GTK_WIDGET(f->window), popover, path);
}

/* The dialog of a menu item, its body checked, then cancelled or confirmed. */
static void
group_delete_dialog(Fixture *f, GhMessageRow *row, const gchar *label, const gchar *heading,
                    const gchar *body, const gchar *shot, const gchar *response)
{
  menu_choose(open_menu(row), label);
  AdwAlertDialog *dialog = view_child(f->view, "delete_dialog");
  spin_until(dialog_presented, dialog);
  g_assert_cmpstr(adw_alert_dialog_get_heading(dialog), ==, heading);
  g_assert_cmpstr(adw_alert_dialog_get_body(dialog), ==, body);
  if (shot)
    maybe_save_deletion_png(f, NULL, shot);
  g_signal_emit_by_name(dialog, "response", response);
  close_dialog(ADW_DIALOG(dialog));
}

static void
test_group_delete(Fixture *f, gconstpointer data)
{
  const gboolean mls = GPOINTER_TO_INT(data);
  /* Keep all three historical messages at or before now, even before noon. */
  gint64 t = now_seconds() - 120;
  GhMessage *incoming = add_group_message(f->store, mls, 2, t, "Pizza at eight?");
  GhMessage *own = add_group_message(f->store, mls, 1, t + 60, "Wrong group, sorry");
  GhMessage *keep = add_group_message(f->store, mls, 2, t + 120, "See you there");
  GhConversation *conversation = room_of(f->store, own);
  g_assert_cmpint(gh_conversation_get_backend(conversation), ==,
                  mls ? GH_CONVERSATION_BACKEND_MLS : GH_CONVERSATION_BACKEND_NIP29);
  DeleteCall call = { .store = f->store };
  gh_conversation_view_set_delete_func(f->view, capture_delete, &call, NULL);
  show(f, conversation, 700, 600);
  g_autofree gchar *own_id = g_strdup(gh_message_get_rumor_id(own));
  g_autofree gchar *incoming_id = g_strdup(gh_message_get_rumor_id(incoming));

  /* In a group too: own messages for me or for everyone, others' for me. */
  GtkPopover *menu = open_menu(row_for(f->view, own));
  g_autofree gchar *own_labels = menu_labels(menu);
  g_assert_nonnull(strstr(own_labels, "|_Delete for Me…|Delete for _Everyone…"));
  g_assert_null(strstr(own_labels, "_Hide Account"));
  g_assert_null(strstr(own_labels, "_Report Account"));
  g_assert_null(strstr(own_labels, "_Report Message"));
  maybe_save_deletion_png(f, GTK_WIDGET(menu), mls ? "mls-menu" : "nip29-menu");
  close_popover(menu);
  menu = open_menu(row_for(f->view, incoming));
  g_autofree gchar *incoming_labels = menu_labels(menu);
  g_assert_true(g_str_has_suffix(incoming_labels,
    "|_Delete for Me…"
#if GROUNDHOG_HAVE_SOCIAL_LISTS
    "|_Hide Account…|_Report Account…"
#endif
  ));
  close_popover(menu);
  g_assert_true(gh_conversation_view_can_delete_message(f->view, own, TRUE));
  g_assert_false(gh_conversation_view_can_delete_message(f->view, incoming, TRUE));
  /* A message the group withdrew never reached anyone to ask. */
  if (mls) {
    gh_message_set_withdrawn(keep, TRUE);
    g_assert_false(gh_conversation_view_can_delete_message(f->view, keep, TRUE));
    g_assert_true(gh_conversation_view_can_delete_message(f->view, keep, FALSE));
    gh_message_set_withdrawn(keep, FALSE);
  }

  /* The copy says what a group does with each. */
  const gchar *everyone_body = mls
    ? "The message is deleted from this device, and everyone in the group is asked to "
      "delete it too. Their apps may ignore the request, and they may already have read "
      "or saved it."
    : "The message is deleted from this device, and the group’s relay and everyone in "
      "the group are asked to delete it too. The relay or their apps may ignore the "
      "request, and they may already have read or saved it.";
  const gchar *me_body = mls
    ? "The message is deleted from this device only. Everyone else in the group keeps "
      "their copy."
    : "The message is deleted from this device only. The group’s relay and everyone "
      "else in the group keep their copies.";
  group_delete_dialog(f, row_for(f->view, own), "Delete for _Everyone…", "Delete for Everyone?",
                      everyone_body, mls ? "mls-everyone" : "nip29-everyone", "delete-cancel");
  g_assert_cmpuint(call.calls, ==, 0);
  group_delete_dialog(f, row_for(f->view, own), "Delete for _Everyone…", "Delete for Everyone?",
                      everyone_body, NULL, "delete-confirm");
  g_assert_cmpuint(call.calls, ==, 1);
  g_assert_cmpstr(call.rumor_id, ==, own_id);
  g_assert_true(call.for_everyone);
  gpointer own_args[] = { f->view, own };
  spin_until(row_gone, own_args);
  group_delete_dialog(f, row_for(f->view, incoming), "_Delete for Me…", "Delete for Me?",
                      me_body, mls ? "mls-me" : "nip29-me", "delete-confirm");
  g_assert_cmpuint(call.calls, ==, 2);
  g_assert_cmpstr(call.rumor_id, ==, incoming_id);
  g_assert_false(call.for_everyone);
  gpointer incoming_args[] = { f->view, incoming };
  spin_until(row_gone, incoming_args);
  g_assert_nonnull(item_for(f->view, keep));
  g_free(call.rumor_id);
}

int
main(int argc, char **argv)
{
  if (!gtk_init_check()) {
    g_printerr("groundhog-conversation-view test skipped: no graphical display\n");
    return 77;
  }
  adw_init();
  groundhog_register_resource();
  /* The application's stylesheet, as main.c loads it, so sizes include it. */
  g_autoptr(GtkCssProvider) css = gtk_css_provider_new();
  gtk_css_provider_load_from_resource(css, "/org/nostr/Groundhog/style.css");
  gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
                                             GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
  /* 96 dpi makes 1sp one pixel everywhere; no animations. */
  g_object_set(gtk_settings_get_default(), "gtk-xft-dpi", 96 * 1024,
               "gtk-enable-animations", FALSE, "gtk-decoration-layout", "appmenu:close", NULL);
  init_keys();

  g_test_init(&argc, &argv, NULL);
  nostrc_test_tolerate_gdk_frame_warning();
#define ADD(path, func) \
  g_test_add("/groundhog/conversation-view/" path, Fixture, NULL, fixture_setup, func, \
             fixture_teardown)
  ADD("agent-activity-rows", test_agent_activity_rows);
  ADD("stream-pending", test_stream_pending);
  ADD("live-activity-row", test_live_activity_row);
  ADD("bubbles-runs-and-days", test_bubbles_runs_and_days);
  ADD("multi-party-senders", test_multi_party_senders);
  ADD("delivery-indicator", test_delivery_indicator);
  ADD("links", test_links);
  ADD("markdown-copy-identity", test_markdown_copy_identity);
  ADD("bubble-padding", test_bubble_padding);
  ADD("bubble-menu", test_bubble_menu);
  ADD("bubble-menu-close-lifetime", test_bubble_menu_close_lifetime);
  ADD("area-menus", test_area_menus);
  ADD("bubble-delete", test_bubble_delete);
  g_test_add("/groundhog/conversation-view/group-delete-mls", Fixture, GINT_TO_POINTER(TRUE),
             fixture_setup, test_group_delete, fixture_teardown);
  g_test_add("/groundhog/conversation-view/group-delete-nip29", Fixture, GINT_TO_POINTER(FALSE),
             fixture_setup, test_group_delete, fixture_teardown);
  ADD("markdown-table-real", test_markdown_table_real);
  ADD("markdown-table-compact", test_markdown_table_compact);
  ADD("markdown-table-tight", test_markdown_table_tight);
  ADD("markdown-table-only", test_markdown_table_only);
  ADD("markdown-table-line-ends", test_markdown_table_line_ends);
  ADD("markdown-table-blanks", test_markdown_table_blanks);
  ADD("markdown-table-explained", test_markdown_table_explained);
  ADD("fenced-table", test_fenced_table);
  ADD("fenced-table-compact", test_fenced_table_compact);
  ADD("fenced-table-wide", test_fenced_table_wide);
  ADD("fenced-table-wide-compact", test_fenced_table_wide_compact);
  ADD("code-block", test_code_block);
  ADD("code-block-compact", test_code_block_compact);
  ADD("code-block-short-and-recycled", test_code_block_short_and_recycled);
  ADD("reference-card", test_reference_card);
  ADD("quote-body", test_quote_body);
  ADD("share-reference", test_share_reference);
  ADD("link-previews", test_link_previews);
  ADD("sender-scoped-consent", test_sender_scoped_consent);
  ADD("file-message", test_file_message);
  ADD("expiry", test_expiry);
  ADD("scrolling", test_scrolling);
  ADD("opens-at-first-unread", test_opens_at_first_unread);
  ADD("load-older", test_load_older);
  ADD("older-on-reaching-top", test_older_on_reaching_top);
  ADD("window-long-scroll", test_window_long_scroll);
  ADD("older-failure-retry", test_older_failure_retry);
  ADD("states-11-13", test_states);
  ADD("compact-and-keyboard", test_compact_and_keyboard);
  ADD("wide-is-not-compact", test_wide_is_not_compact);
  for (guint kind = 0; kind <= GH_WEB_IMAGE; kind++) {
    g_autofree gchar *path = g_strdup_printf("/groundhog/conversation-view/web-consent/%u-%s", kind,
                                         gh_web_content_setting(kind));
    g_test_add(path, Fixture, GUINT_TO_POINTER(kind), fixture_setup, test_web_consent, fixture_teardown);
  }
  ADD("web-allow-covers-sender", test_web_allow_covers_sender);
  ADD("web-preview-github-card", test_web_preview_github_card);
  ADD("owner-link-previews", test_owner_link_previews);
  ADD("owner-remembered-consent", test_owner_remembered_consent);
  ADD("web-texture-budget", test_web_texture_budget);
  g_test_add_func("/groundhog/conversation-view/web-preview-github-fixture",
                  test_web_preview_github_fixture);
  g_test_add_func("/groundhog/conversation-view/web-preview-github-live",
                  test_web_preview_github_live);
  ADD("link-image-viewer", test_link_image_viewer);
  ADD("failed-picture-has-no-row-error", test_failed_picture_has_no_row_error);
  ADD("open-timing", test_open_timing);
  ADD("recycled-scroll-directions", test_recycled_scroll_directions);
  ADD("reaction-view-binding", test_reaction_view_binding);
  ADD("left-group-reactions", test_left_group_reactions);
#undef ADD
  g_test_add_func("/groundhog/conversation-view/recycled-optional-subtrees", test_recycled_optional_subtrees);
  g_test_add_func("/groundhog/conversation-view/rtl-message-row", test_rtl_message_row);
  g_test_add_func("/groundhog/conversation-view/action-accessibility", test_message_action_accessibility);
  g_test_add_func("/groundhog/conversation-view/workflow-output-row", test_workflow_output_row);
  g_test_add_func("/groundhog/conversation-view/reaction-meta-layout", test_reaction_meta_layout);
  g_test_add_func("/groundhog/conversation-view/day-format", test_day_format);
  g_test_add_func("/groundhog/conversation-view/screenshots", test_screenshots);
  int status = g_test_run();
  for (guint key = 1; key < KEYS; key++)
    g_free(hex[key]);
  return status;
}
