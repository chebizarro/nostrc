#include "gh-new-message-page.h"
#include "gh-announce.h"
#include "gh-conversation-list.h"
#include "gh-contact-directory.h"
#include "gh-net-session.h"

#include "gh-recipient.h"

#include <glib/gi18n.h>
#include <string.h>

#define MAX_CONTACT_ROWS 50

/* ---- GhNewMessageItem ------------------------------------------------------- */

struct _GhNewMessageItem {
  GObject parent_instance;
  GhNewMessageItemKind kind;
  gchar *title;
  gchar *subtitle;
  gchar *avatar_text;   /* NULL: no avatar */
  GdkPaintable *picture; /* consented profile picture, or NULL */
  gboolean show_initials;
  gchar *icon_name;     /* NULL: no icon */
  gboolean busy;
  gchar *status;
  gboolean enabled;
  gchar *pubkey;        /* CONTACT, PUBKEY, RECIPIENT, PERSON */
  gchar *address;       /* NIP-05 address or relay search query */
  GStrv destinations;   /* relay search: exact URLs disclosed in the subtitle */
};

enum {
  ITEM_PROP_0,
  ITEM_PROP_TITLE,
  ITEM_PROP_SUBTITLE,
  ITEM_PROP_AVATAR_TEXT,
  ITEM_PROP_SHOW_AVATAR,
  ITEM_PROP_SHOW_INITIALS,
  ITEM_PROP_PICTURE,
  ITEM_PROP_ICON_NAME,
  ITEM_PROP_SHOW_ICON,
  ITEM_PROP_BUSY,
  ITEM_PROP_STATUS,
  ITEM_PROP_HAS_STATUS,
  ITEM_PROP_ENABLED,
  ITEM_N_PROPS
};
static GParamSpec *item_props[ITEM_N_PROPS];

G_DEFINE_FINAL_TYPE(GhNewMessageItem, gh_new_message_item, G_TYPE_OBJECT)

static GhNewMessageItem *
item_new(GhNewMessageItemKind kind, const gchar *title, const gchar *subtitle)
{
  GhNewMessageItem *self = g_object_new(GH_TYPE_NEW_MESSAGE_ITEM, NULL);
  self->kind = kind;
  self->title = g_strdup(title);
  self->subtitle = g_strdup(subtitle);
  self->enabled = TRUE;
  return self;
}

static void
item_set_string(GhNewMessageItem *self, gchar **field, const gchar *value, guint prop,
                guint derived)
{
  if (g_strcmp0(*field, value) == 0)
    return;
  g_free(*field);
  *field = g_strdup(value);
  g_object_notify_by_pspec(G_OBJECT(self), item_props[prop]);
  if (derived)
    g_object_notify_by_pspec(G_OBJECT(self), item_props[derived]);
}

static void
item_set_subtitle(GhNewMessageItem *self, const gchar *subtitle)
{
  item_set_string(self, &self->subtitle, subtitle, ITEM_PROP_SUBTITLE, 0);
}

static void
item_set_status(GhNewMessageItem *self, const gchar *status)
{
  item_set_string(self, &self->status, status, ITEM_PROP_STATUS, ITEM_PROP_HAS_STATUS);
}

static void
item_set_busy(GhNewMessageItem *self, gboolean busy)
{
  if (self->busy == busy)
    return;
  self->busy = busy;
  g_object_notify_by_pspec(G_OBJECT(self), item_props[ITEM_PROP_BUSY]);
}

static void
item_set_picture(GhNewMessageItem *self, GdkPaintable *picture)
{
  if (g_set_object(&self->picture, picture))
    g_object_notify_by_pspec(G_OBJECT(self), item_props[ITEM_PROP_PICTURE]);
}

static void
item_set_enabled(GhNewMessageItem *self, gboolean enabled)
{
  if (self->enabled == enabled)
    return;
  self->enabled = enabled;
  g_object_notify_by_pspec(G_OBJECT(self), item_props[ITEM_PROP_ENABLED]);
}

GhNewMessageItemKind
gh_new_message_item_get_kind(GhNewMessageItem *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_ITEM(self), GH_NEW_MESSAGE_ITEM_CONTACT);
  return self->kind;
}

const gchar *
gh_new_message_item_get_title(GhNewMessageItem *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_ITEM(self), NULL);
  return self->title;
}

const gchar *
gh_new_message_item_get_subtitle(GhNewMessageItem *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_ITEM(self), NULL);
  return self->subtitle;
}

const gchar *
gh_new_message_item_get_status(GhNewMessageItem *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_ITEM(self), NULL);
  return self->status;
}

const gchar *
gh_new_message_item_get_pubkey(GhNewMessageItem *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_ITEM(self), NULL);
  return self->pubkey;
}

gboolean
gh_new_message_item_get_busy(GhNewMessageItem *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_ITEM(self), FALSE);
  return self->busy;
}

gboolean
gh_new_message_item_get_enabled(GhNewMessageItem *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_ITEM(self), FALSE);
  return self->enabled;
}

static void
gh_new_message_item_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  GhNewMessageItem *self = GH_NEW_MESSAGE_ITEM(object);
  switch (id) {
  case ITEM_PROP_TITLE:
    g_value_set_string(value, self->title);
    break;
  case ITEM_PROP_SUBTITLE:
    g_value_set_string(value, self->subtitle);
    break;
  case ITEM_PROP_AVATAR_TEXT:
    g_value_set_string(value, self->avatar_text);
    break;
  case ITEM_PROP_SHOW_AVATAR:
    g_value_set_boolean(value, self->avatar_text != NULL);
    break;
  case ITEM_PROP_SHOW_INITIALS:
    g_value_set_boolean(value, self->show_initials);
    break;
  case ITEM_PROP_PICTURE:
    g_value_set_object(value, self->picture);
    break;
  case ITEM_PROP_ICON_NAME:
    g_value_set_string(value, self->icon_name);
    break;
  case ITEM_PROP_SHOW_ICON:
    g_value_set_boolean(value, self->icon_name != NULL);
    break;
  case ITEM_PROP_BUSY:
    g_value_set_boolean(value, self->busy);
    break;
  case ITEM_PROP_STATUS:
    g_value_set_string(value, self->status);
    break;
  case ITEM_PROP_HAS_STATUS:
    g_value_set_boolean(value, self->status && *self->status);
    break;
  case ITEM_PROP_ENABLED:
    g_value_set_boolean(value, self->enabled);
    break;
  default:
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
  }
}

static void
gh_new_message_item_finalize(GObject *object)
{
  GhNewMessageItem *self = GH_NEW_MESSAGE_ITEM(object);
  g_free(self->title);
  g_free(self->subtitle);
  g_free(self->avatar_text);
  g_clear_object(&self->picture);
  g_free(self->icon_name);
  g_free(self->status);
  g_free(self->pubkey);
  g_free(self->address);
  g_strfreev(self->destinations);
  G_OBJECT_CLASS(gh_new_message_item_parent_class)->finalize(object);
}

static void
gh_new_message_item_class_init(GhNewMessageItemClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  const GParamFlags ro = G_PARAM_READABLE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS;
  object_class->get_property = gh_new_message_item_get_property;
  object_class->finalize = gh_new_message_item_finalize;
  item_props[ITEM_PROP_TITLE] = g_param_spec_string("title", NULL, NULL, NULL, ro);
  item_props[ITEM_PROP_SUBTITLE] = g_param_spec_string("subtitle", NULL, NULL, NULL, ro);
  item_props[ITEM_PROP_AVATAR_TEXT] = g_param_spec_string("avatar-text", NULL, NULL, NULL, ro);
  item_props[ITEM_PROP_SHOW_AVATAR] = g_param_spec_boolean("show-avatar", NULL, NULL, FALSE, ro);
  item_props[ITEM_PROP_SHOW_INITIALS] =
    g_param_spec_boolean("show-initials", NULL, NULL, FALSE, ro);
  item_props[ITEM_PROP_PICTURE] =
    g_param_spec_object("picture", NULL, NULL, GDK_TYPE_PAINTABLE, ro);
  item_props[ITEM_PROP_ICON_NAME] = g_param_spec_string("icon-name", NULL, NULL, NULL, ro);
  item_props[ITEM_PROP_SHOW_ICON] = g_param_spec_boolean("show-icon", NULL, NULL, FALSE, ro);
  item_props[ITEM_PROP_BUSY] = g_param_spec_boolean("busy", NULL, NULL, FALSE, ro);
  item_props[ITEM_PROP_STATUS] = g_param_spec_string("status", NULL, NULL, NULL, ro);
  item_props[ITEM_PROP_HAS_STATUS] = g_param_spec_boolean("has-status", NULL, NULL, FALSE, ro);
  item_props[ITEM_PROP_ENABLED] = g_param_spec_boolean("enabled", NULL, NULL, TRUE, ro);
  g_object_class_install_properties(object_class, ITEM_N_PROPS, item_props);
}

static void
gh_new_message_item_init(GhNewMessageItem *self)
{
  self->enabled = TRUE;
}

/* ---- GhNewMessageRow (data/ui/gh-new-message-row.blp) ------------------------- */

#define GH_TYPE_NEW_MESSAGE_ROW (gh_new_message_row_get_type())
G_DECLARE_FINAL_TYPE(GhNewMessageRow, gh_new_message_row, GH, NEW_MESSAGE_ROW, AdwActionRow)

struct _GhNewMessageRow {
  AdwActionRow parent_instance;
  GhNewMessageItem *item;
};

enum { ROW_PROP_0, ROW_PROP_ITEM, ROW_N_PROPS };
static GParamSpec *row_props[ROW_N_PROPS];

G_DEFINE_FINAL_TYPE(GhNewMessageRow, gh_new_message_row, ADW_TYPE_ACTION_ROW)

/* The suffix status and busy state are part of what the row says. */
static void
row_update_description(GhNewMessageRow *self)
{
  GhNewMessageItem *item = self->item;
  if (!item)
    return;
  g_autofree gchar *description =
    item->busy ? g_strdup(_("Working…"))
               : g_strdup(item->status && *item->status ? item->status : "");
  if (item->subtitle && *item->subtitle) {
    g_autofree gchar *both = *description ? g_strdup_printf("%s. %s", item->subtitle, description)
                                          : g_strdup(item->subtitle);
    g_free(description);
    description = g_steal_pointer(&both);
  }
  gtk_accessible_update_property(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_PROPERTY_DESCRIPTION,
                                 description, -1);
}

static void
gh_new_message_row_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  if (id == ROW_PROP_ITEM)
    g_value_set_object(value, GH_NEW_MESSAGE_ROW(object)->item);
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
gh_new_message_row_set_property(GObject *object, guint id, const GValue *value,
                                GParamSpec *pspec)
{
  GhNewMessageRow *self = GH_NEW_MESSAGE_ROW(object);
  if (id != ROW_PROP_ITEM) {
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
    return;
  }
  self->item = g_value_dup_object(value);
  if (!self->item)
    return;
  static const gchar *const watched[] = { "notify::subtitle", "notify::status", "notify::busy" };
  for (guint i = 0; i < G_N_ELEMENTS(watched); i++)
    g_signal_connect_object(self->item, watched[i], G_CALLBACK(row_update_description), self,
                            G_CONNECT_SWAPPED | G_CONNECT_AFTER);
  row_update_description(self);
}

static void
gh_new_message_row_dispose(GObject *object)
{
  gtk_widget_dispose_template(GTK_WIDGET(object), GH_TYPE_NEW_MESSAGE_ROW);
  g_clear_object(&GH_NEW_MESSAGE_ROW(object)->item);
  G_OBJECT_CLASS(gh_new_message_row_parent_class)->dispose(object);
}

static void
gh_new_message_row_class_init(GhNewMessageRowClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  object_class->get_property = gh_new_message_row_get_property;
  object_class->set_property = gh_new_message_row_set_property;
  object_class->dispose = gh_new_message_row_dispose;
  row_props[ROW_PROP_ITEM] = g_param_spec_object("item", NULL, NULL, GH_TYPE_NEW_MESSAGE_ITEM,
    G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);
  g_object_class_install_properties(object_class, ROW_N_PROPS, row_props);
  g_type_ensure(GH_TYPE_NEW_MESSAGE_ITEM);
  gtk_widget_class_set_template_from_resource(GTK_WIDGET_CLASS(klass),
                                              "/org/nostr/Groundhog/ui/gh-new-message-row.ui");
}

static void
gh_new_message_row_init(GhNewMessageRow *self)
{
  gtk_widget_init_template(GTK_WIDGET(self));
}

static GtkWidget *
create_suggestion_row(gpointer item, gpointer data)
{
  (void)data;
  return g_object_new(GH_TYPE_NEW_MESSAGE_ROW, "item", item, "activatable", TRUE, NULL);
}

static GtkWidget *
create_person_row(gpointer item, gpointer data)
{
  (void)data;
  GtkWidget *row = g_object_new(GH_TYPE_NEW_MESSAGE_ROW, "item", item, "activatable", FALSE,
                                NULL);
  /* The npub subtitle is read in groups of four: keep its columns. */
  gtk_widget_add_css_class(row, "groundhog-npub-row");
  return row;
}

/* ---- GhRecipientChip (data/ui/gh-recipient-chip.blp) ------------------------ */

#define GH_TYPE_RECIPIENT_CHIP (gh_recipient_chip_get_type())
G_DECLARE_FINAL_TYPE(GhRecipientChip, gh_recipient_chip, GH, RECIPIENT_CHIP, GtkBox)

struct _GhRecipientChip {
  GtkBox parent_instance;
  GtkButton *remove_button;
  GhNewMessageItem *item;
};

G_DEFINE_FINAL_TYPE(GhRecipientChip, gh_recipient_chip, GTK_TYPE_BOX)

static void
gh_recipient_chip_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
  if (id == ROW_PROP_ITEM)
    g_value_set_object(value, GH_RECIPIENT_CHIP(object)->item);
  else
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
gh_recipient_chip_set_property(GObject *object, guint id, const GValue *value,
                               GParamSpec *pspec)
{
  GhRecipientChip *self = GH_RECIPIENT_CHIP(object);
  if (id != ROW_PROP_ITEM) {
    G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
    return;
  }
  self->item = g_value_dup_object(value);
  if (!self->item)
    return;
  gtk_actionable_set_action_target(GTK_ACTIONABLE(self->remove_button), "s", self->item->pubkey);
  gtk_actionable_set_action_name(GTK_ACTIONABLE(self->remove_button), "new-message.remove");
  g_autofree gchar *label = g_strdup_printf(_("Remove %s"), self->item->title);
  gtk_accessible_update_property(GTK_ACCESSIBLE(self->remove_button),
                                 GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
}

static void
gh_recipient_chip_dispose(GObject *object)
{
  gtk_widget_dispose_template(GTK_WIDGET(object), GH_TYPE_RECIPIENT_CHIP);
  g_clear_object(&GH_RECIPIENT_CHIP(object)->item);
  G_OBJECT_CLASS(gh_recipient_chip_parent_class)->dispose(object);
}

static void
gh_recipient_chip_class_init(GhRecipientChipClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);
  object_class->get_property = gh_recipient_chip_get_property;
  object_class->set_property = gh_recipient_chip_set_property;
  object_class->dispose = gh_recipient_chip_dispose;
  g_object_class_install_property(object_class, ROW_PROP_ITEM,
    g_param_spec_object("item", NULL, NULL, GH_TYPE_NEW_MESSAGE_ITEM,
                        G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS));
  g_type_ensure(GH_TYPE_NEW_MESSAGE_ITEM);
  gtk_widget_class_set_template_from_resource(widget_class,
                                              "/org/nostr/Groundhog/ui/gh-recipient-chip.ui");
  gtk_widget_class_bind_template_child(widget_class, GhRecipientChip, remove_button);
}

static void
gh_recipient_chip_init(GhRecipientChip *self)
{
  gtk_widget_init_template(GTK_WIDGET(self));
}

static GtkWidget *
create_chip(gpointer item, gpointer data)
{
  (void)data;
  return g_object_new(GH_TYPE_RECIPIENT_CHIP, "item", item, NULL);
}

/* ---- GhNewMessagePage ------------------------------------------------------- */

struct _GhNewMessagePage {
  AdwNavigationPage parent_instance;
  AdwNavigationView *navigation;
  AdwNavigationPage *confirm_page;
  GtkSearchEntry *entry;
  GtkWidget *next_button;
  GtkFlowBox *chips;
  GtkLabel *limit_label;
  GtkLabel *input_error;
  GtkListBox *actions;
  AdwActionRow *new_group_row;
  AdwActionRow *join_group_row;
  AdwActionRow *add_contact_row;
  GtkWidget *contacts_box;
  GtkWidget *contacts_heading;
  GtkListBox *results;
  GtkListBox *people;
  AdwActionRow *check_row;
  AdwActionRow *add_people_row;
  GtkSpinner *check_spinner;
  GtkLabel *start_note;

  GhNewMessageConfig config;
  GListStore *suggestions;
  GListStore *recipients;
  GListStore *people_items;
  GCancellable *cancellable; /* lookups and checks; cancelled on close */
  guint checks_pending;
  gboolean checking_block, opening_dm;
  guint check_round; /* reset_cancellable() starts a new one */
  GActionGroup *window_actions; /* the root's, while rooted (not ref'd) */
};

enum { SIGNAL_STARTED, N_SIGNALS };
static guint signals[N_SIGNALS];

G_DEFINE_FINAL_TYPE(GhNewMessagePage, gh_new_message_page, ADW_TYPE_NAVIGATION_PAGE)

static const gchar *
account_of(GhNewMessagePage *self)
{
  return gh_conversation_store_get_account(self->config.conversations);
}

static const gchar *
name_of(GhNewMessagePage *self, const gchar *pubkey)
{
  const gchar *name = self->config.display_name
                        ? self->config.display_name(self->config.names_data, pubkey) : NULL;
  return name && *name ? name : NULL;
}

static const gchar *
claimed_nip05_of(GhNewMessagePage *self, const gchar *pubkey)
{
  const gchar *nip05 = self->config.claimed_nip05
                         ? self->config.claimed_nip05(self->config.names_data, pubkey) : NULL;
  return nip05 && *nip05 ? nip05 : NULL;
}

static gchar *
settings_string(GSettings *settings, const gchar *key, const gchar *fallback)
{
  if (!settings)
    return g_strdup(fallback);
  g_autoptr(GSettingsSchema) schema = NULL;
  g_object_get(settings, "settings-schema", &schema, NULL);
  if (!schema || !g_settings_schema_has_key(schema, key))
    return g_strdup(fallback);
  return g_settings_get_string(settings, key);
}

/* Whether the user's default protocol for new DMs is Marmot (MLS).
 * Falls back to TRUE (Marmot) when the setting is absent or unrecognised,
 * matching the schema default. The caller still falls back to NIP-17 when
 * the peer has no usable KeyPackage. */
static gboolean
default_dm_is_marmot(GhNewMessagePage *self)
{
  g_autofree gchar *protocol = settings_string(self->config.settings,
                                                "default-dm-protocol", "marmot");
  return g_strcmp0(protocol, "nip17") != 0;
}

/* The host names of the configured discovery relays, ", "-joined; NULL
 * when there are none. */
static gchar *
discovery_hosts(GhNewMessagePage *self)
{
  GSettings *settings = self->config.settings;
  if (!settings)
    return NULL;
  g_autoptr(GSettingsSchema) schema = NULL;
  g_object_get(settings, "settings-schema", &schema, NULL);
  if (!schema || !g_settings_schema_has_key(schema, "discovery-relays"))
    return NULL;
  g_auto(GStrv) relays = g_settings_get_strv(settings, "discovery-relays");
  g_autoptr(GPtrArray) hosts = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; relays && relays[i]; i++) {
    g_autoptr(GUri) uri = g_uri_parse(relays[i], G_URI_FLAGS_NONE, NULL);
    const gchar *host = uri ? g_uri_get_host(uri) : NULL;
    if (host && *host && !g_ptr_array_find_with_equal_func(hosts, host, g_str_equal, NULL))
      g_ptr_array_add(hosts, g_strdup(host));
  }
  if (!hosts->len)
    return NULL;
  g_ptr_array_add(hosts, NULL);
  return g_strjoinv(", ", (gchar **)hosts->pdata);
}

static gboolean
is_recipient(GhNewMessagePage *self, const gchar *pubkey)
{
  guint n = g_list_model_get_n_items(G_LIST_MODEL(self->recipients));
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhNewMessageItem) item = g_list_model_get_item(G_LIST_MODEL(self->recipients), i);
    if (g_strcmp0(item->pubkey, pubkey) == 0)
      return TRUE;
  }
  return FALSE;
}

static gboolean
recipients_full(GhNewMessagePage *self)
{
  return g_list_model_get_n_items(G_LIST_MODEL(self->recipients)) >= GH_CONVERSATION_MAX_PEERS;
}

static void
show_error(GhNewMessagePage *self, const gchar *message)
{
  gtk_label_set_text(self->input_error, message ? message : "");
  gtk_widget_set_visible(GTK_WIDGET(self->input_error), message != NULL);
  if (message)
    gh_accessible_announce(GTK_ACCESSIBLE(self), message,
                           GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
}

/* A person row: their cached name if any, else the short npub; the avatar
 * shows initials of a name only (never of an npub). */
static GhNewMessageItem *
person_item(GhNewMessagePage *self, GhNewMessageItemKind kind, const gchar *pubkey,
            const gchar *label)
{
  const gchar *name = name_of(self, pubkey);
  g_autofree gchar *short_npub = gh_recipient_npub_short(pubkey);
  const gchar *title = label ? label : name ? name : short_npub;
  GhNewMessageItem *item = item_new(kind, title, NULL);
  item->pubkey = g_strdup(pubkey);
  item->avatar_text = g_strdup(name ? name : title);
  item->show_initials = name != NULL;
  /* W32: a picture only with the contact's consent (the cache decides). */
  if (self->config.picture)
    item->picture = self->config.picture(self->config.picture_data, pubkey);
  if (item->picture)
    g_object_ref(item->picture);
  return item;
}

/* ---- suggestions ------------------------------------------------------------ */

/* Peers of accepted private conversations, newest first. Relay-group
 * rosters (including Workspace channels) never seed these suggestions. */
static GPtrArray *
contacts(GhNewMessagePage *self)
{
  GPtrArray *found = g_ptr_array_new_with_free_func(g_free);
  GListModel *rooms = G_LIST_MODEL(self->config.conversations);
  guint n = g_list_model_get_n_items(rooms);
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhConversation) room = g_list_model_get_item(rooms, i);
    if (gh_conversation_get_backend(room) != GH_CONVERSATION_BACKEND_NIP17 ||
        gh_conversation_get_is_request(room))
      continue;
    for (const gchar *const *peer = gh_conversation_get_peers(room); peer && *peer; peer++)
      if (!g_ptr_array_find_with_equal_func(found, *peer, g_str_equal, NULL))
        g_ptr_array_add(found, g_strdup(*peer));
  }
  return found;
}

static gboolean
contact_matches(GhNewMessagePage *self, const gchar *pubkey, const gchar *needle)
{
  if (!needle || !*needle)
    return TRUE;
  g_autofree gchar *npub = gh_recipient_npub(pubkey);
  const gchar *haystacks[] = { name_of(self, pubkey), claimed_nip05_of(self, pubkey), npub };
  g_autofree gchar *folded_needle = g_utf8_casefold(needle, -1);
  for (guint i = 0; i < G_N_ELEMENTS(haystacks); i++) {
    if (!haystacks[i])
      continue;
    g_autofree gchar *folded = g_utf8_casefold(haystacks[i], -1);
    if (strstr(folded, folded_needle))
      return TRUE;
  }
  return FALSE;
}

static void
add_contact_rows(GhNewMessagePage *self, GPtrArray *rows, const gchar *needle,
                 const gchar *exact_nip05)
{
  g_autoptr(GPtrArray) people = contacts(self);
  const gboolean full = recipients_full(self);
  guint added = 0;
  for (guint i = 0; i < people->len && added < MAX_CONTACT_ROWS; i++) {
    const gchar *pubkey = g_ptr_array_index(people, i);
    if (is_recipient(self, pubkey))
      continue;
    const gchar *claimed = claimed_nip05_of(self, pubkey);
    gboolean match = exact_nip05 ? claimed && g_ascii_strcasecmp(claimed, exact_nip05) == 0
                                 : contact_matches(self, pubkey, needle);
    if (!match)
      continue;
    GhNewMessageItem *item = person_item(self, GH_NEW_MESSAGE_ITEM_CONTACT, pubkey, NULL);
    g_autofree gchar *short_npub = gh_recipient_npub_short(pubkey);
    /* A claimed address is what the profile says, not verified (PD-2); a
     * contact without a cached name is already titled by its npub. */
    g_autofree gchar *unverified = claimed ? g_strdup_printf(_("%s (not verified)"), claimed)
                                           : NULL;
    item_set_subtitle(item, claimed ? unverified : name_of(self, pubkey) ? short_npub : NULL);
    item_set_enabled(item, !full);
    g_ptr_array_add(rows, item);
    added++;
  }
}

static GhNewMessageItem *
note_to_self_item(void)
{
  GhNewMessageItem *item = item_new(GH_NEW_MESSAGE_ITEM_NOTE_TO_SELF, _("Note to Self"),
                                    _("A private conversation with only you in it"));
  item->icon_name = g_strdup("user-bookmarks-symbolic");
  return item;
}

static GhNewMessageItem *
lookup_item(GhNewMessagePage *self, const GhRecipientInput *input)
{
  g_autofree gchar *title = g_strdup_printf(_("Look up %s"), input->nip05);
  GhNewMessageItem *item = item_new(GH_NEW_MESSAGE_ITEM_LOOKUP, title, NULL);
  item->address = g_strdup(input->nip05);
  item->icon_name = g_strdup("system-search-symbolic");
  g_autofree gchar *mode = settings_string(self->config.settings, "network-mode", "system");
  g_autoptr(GhNetSession) session = gh_net_session_dup_default();
  gboolean tor = (session ? gh_net_session_get_mode(session) : gh_net_mode_from_string(mode)) ==
    GH_NET_MODE_TOR;
  g_autofree gchar *subtitle = NULL;
  if (!self->config.nip05) {
    subtitle = g_strdup(_("Looking up addresses isn't available in this version"));
    item->enabled = FALSE;
  } else if (!tor && gh_net_host_is_onion(input->nip05_domain)) {
    subtitle = g_strdup(_(".onion addresses can only be reached through Tor"));
    item->enabled = FALSE;
  } else if (tor) {
    /* G09: the lookup goes through Tor (GhNetHttp in Tor mode). */
    /* TRANSLATORS: both %s are the same domain. */
    subtitle = g_strdup_printf(_("Connects to %s through Tor. %s learns whom you looked up, "
                                 "not your IP address"), input->nip05_domain, input->nip05_domain);
  } else {
    /* PD-2: the row names who learns what before anything is contacted. */
    subtitle = g_strdup_printf(_("Connects to %s, which learns your IP address and whom you "
                                 "looked up"), input->nip05_domain);
  }
  item_set_subtitle(item, subtitle);
  if (recipients_full(self))
    item->enabled = FALSE;
  return item;
}

static GhNewMessageItem *
relay_search_item(GhNewMessagePage *self, const gchar *query)
{
  if (!self->config.search_relays || !self->config.inboxes || !self->config.settings ||
      !query || !*query || strlen(query) > GH_DIRECTORY_SEARCH_MAX_BYTES)
    return NULL;
  g_auto(GStrv) configured = g_settings_get_strv(self->config.settings, "discovery-relays");
  GPtrArray *urls = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; configured[i] && urls->len < GH_DIRECTORY_SEARCH_MAX_RELAYS; i++)
    if (gh_relay_url_validate(configured[i], NULL) &&
        !g_ptr_array_find_with_equal_func(urls, configured[i], g_str_equal, NULL))
      g_ptr_array_add(urls, g_strdup(configured[i]));
  if (!urls->len) {
    g_ptr_array_unref(urls);
    return NULL;
  }
  g_ptr_array_add(urls, NULL);
  g_autofree gchar *destinations = g_strjoinv(", ", (GStrv)urls->pdata);
  g_autofree gchar *title = g_strdup_printf(_("Search relays for “%s”"), query);
  g_autofree gchar *subtitle = g_strdup_printf(_("Shares this search with %s"), destinations);
  GhNewMessageItem *item = item_new(GH_NEW_MESSAGE_ITEM_RELAY_SEARCH, title, subtitle);
  item->icon_name = g_strdup("system-search-symbolic");
  item->address = g_strdup(query);
  item->destinations = (GStrv)g_ptr_array_free(urls, FALSE);
  item->enabled = !recipients_full(self);
  return item;
}

static void
rebuild_suggestions(GhNewMessagePage *self)
{
  g_autoptr(GhRecipientInput) input =
    gh_recipient_input_parse(gtk_editable_get_text(GTK_EDITABLE(self->entry)));
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(g_object_unref);
  const gboolean full = recipients_full(self);
  const gboolean alone = g_list_model_get_n_items(G_LIST_MODEL(self->recipients)) == 0;
  const gchar *error = NULL;
  switch (input->kind) {
  case GH_RECIPIENT_INPUT_EMPTY:
    if (alone)
      g_ptr_array_add(rows, note_to_self_item());
    add_contact_rows(self, rows, NULL, NULL);
    break;
  case GH_RECIPIENT_INPUT_PUBKEY:
    if (g_strcmp0(input->pubkey, account_of(self)) == 0) {
      if (alone)
        g_ptr_array_add(rows, note_to_self_item());
      else
        error = _("That's your own npub: you are always in your conversations.");
    } else if (is_recipient(self, input->pubkey)) {
      error = _("Already added.");
    } else {
      GhNewMessageItem *item = person_item(self, GH_NEW_MESSAGE_ITEM_PUBKEY, input->pubkey, NULL);
      g_autofree gchar *short_npub = gh_recipient_npub_short(input->pubkey);
      item_set_subtitle(item, name_of(self, input->pubkey) ? short_npub
                                                           : _("Add to the conversation"));
      item_set_enabled(item, !full);
      g_ptr_array_add(rows, item);
    }
    break;
  case GH_RECIPIENT_INPUT_NIP05:
    /* People you talk to whose profile claims the address: no network. */
    add_contact_rows(self, rows, NULL, input->nip05);
    g_ptr_array_add(rows, lookup_item(self, input));
    break;
  case GH_RECIPIENT_INPUT_SECRET:
    error = _("That's a secret key. Keep it private: Groundhog never needs it. Ask for their npub "
              "instead.");
    break;
  case GH_RECIPIENT_INPUT_OTHER_ENTITY:
    error = _("That points to a note or an event, not a person. Paste an npub or nprofile, or "
              "enter an address like name@example.com.");
    break;
  case GH_RECIPIENT_INPUT_INVALID:
    error = _("That npub or nostr: address isn't valid. Check that all of it was copied.");
    break;
  case GH_RECIPIENT_INPUT_TEXT: {
    add_contact_rows(self, rows, input->text, NULL);
    GhNewMessageItem *search = relay_search_item(self, input->text);
    if (search)
      g_ptr_array_add(rows, search);
    break;
  }
  }
  /* An emptied entry keeps the message that explains why it was emptied. */
  if (input->kind != GH_RECIPIENT_INPUT_EMPTY || error)
    show_error(self, error);
  g_list_store_splice(self->suggestions, 0,
                      g_list_model_get_n_items(G_LIST_MODEL(self->suggestions)),
                      rows->pdata, rows->len);
  /* Like Signal's New chat: the actions while not searching, then the
   * contacts; a search shows only what matches. */
  const gboolean searching = input->kind != GH_RECIPIENT_INPUT_EMPTY;
  const gboolean any_action = gtk_widget_get_visible(GTK_WIDGET(self->new_group_row)) ||
                              gtk_widget_get_visible(GTK_WIDGET(self->join_group_row)) ||
                              gtk_widget_get_visible(GTK_WIDGET(self->add_contact_row));
  gtk_widget_set_visible(GTK_WIDGET(self->actions), !searching && any_action);
  gtk_widget_set_visible(self->contacts_heading, !searching);
  gtk_widget_set_visible(self->contacts_box, rows->len > 0);
  /* Never keep a secret key in the entry, or on screen (this rebuilds the
   * suggestions for the empty entry). */
  if (input->kind == GH_RECIPIENT_INPUT_SECRET)
    gtk_editable_set_text(GTK_EDITABLE(self->entry), "");
}

static void
update_recipients(GhNewMessagePage *self)
{
  guint n = g_list_model_get_n_items(G_LIST_MODEL(self->recipients));
  gtk_widget_set_visible(GTK_WIDGET(self->chips), n > 0);
  gtk_widget_set_visible(GTK_WIDGET(self->limit_label), n >= GH_CONVERSATION_MAX_PEERS);
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "new-message.next", n > 0);
  gtk_widget_set_visible(self->next_button, n > 0);
  rebuild_suggestions(self);
}

/* FALSE when the limit or a duplicate refuses it. */
static gboolean
add_recipient(GhNewMessagePage *self, const gchar *pubkey, const gchar *label)
{
  if (!gh_recipient_is_pubkey(pubkey) || g_strcmp0(pubkey, account_of(self)) == 0 ||
      is_recipient(self, pubkey))
    return FALSE;
  if (recipients_full(self)) {
    gtk_widget_set_visible(GTK_WIDGET(self->limit_label), TRUE);
    gh_accessible_announce(GTK_ACCESSIBLE(self), gtk_label_get_text(self->limit_label),
                           GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
    return FALSE;
  }
  g_autoptr(GhNewMessageItem) item = person_item(self, GH_NEW_MESSAGE_ITEM_RECIPIENT, pubkey,
                                                  label);
  g_list_store_append(self->recipients, item);
  g_autofree gchar *added = g_strdup_printf(_("Added %s"), item->title);
  gh_accessible_announce(GTK_ACCESSIBLE(self), added,
                         GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
  gtk_editable_set_text(GTK_EDITABLE(self->entry), "");
  update_recipients(self);
  return TRUE;
}

/* One-click start (nostrc-puwx4, as Signal's "New chat"): the user picked
 * someone with nobody else chosen, so the confirm page comes at once, with
 * the blocked warning and the inbox check as after Next; Add People there
 * (or Back) returns to the picker with the chip kept, for more people. */
static gboolean
pick_recipient(GhNewMessagePage *self, const gchar *pubkey, const gchar *label)
{
  gboolean first = g_list_model_get_n_items(G_LIST_MODEL(self->recipients)) == 0;
  if (!add_recipient(self, pubkey, label))
    return FALSE;
  if (first)
    gtk_widget_activate_action(GTK_WIDGET(self), "new-message.next", NULL);
  return TRUE;
}

/* ---- starting ---------------------------------------------------------------- */

/* Complete a conversation start: emit the signal and close. */
static void
finish_start(GhNewMessagePage *self, GhConversation *room)
{
  g_autoptr(GhNewMessagePage) keep = g_object_ref(self);
  g_autoptr(GhConversation) started = g_object_ref(room);
  g_cancellable_cancel(self->cancellable);
  g_signal_emit(self, signals[SIGNAL_STARTED], 0, started);
  gh_new_message_page_close(self);
}

static void
nip17_opened(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GhNewMessagePage) self = data;
  self->opening_dm = FALSE;
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "new-message.start", !self->checking_block);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhConversation) room = gh_conversation_store_open_room_finish(
    GH_CONVERSATION_STORE(source), result, &error);
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  if (!room) {
    g_message("Groundhog could not start a conversation: %s", error->message);
    show_error(self, g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED)
                       ? _("The conversation couldn't be started. Choose an account first.")
                       : _("The conversation couldn't be started."));
    adw_navigation_view_pop_to_tag(self->navigation, "pick");
    return;
  }
  finish_start(self, room);
}

static void
start_nip17(GhNewMessagePage *self, GStrv peers)
{
  self->opening_dm = TRUE;
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "new-message.start", FALSE);
  gh_conversation_store_open_room_async(self->config.conversations, (const gchar *const *)peers,
                                        self->cancellable, nip17_opened, g_object_ref(self));
}

static void
marmot_dm_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  GhNewMessagePage *self = GH_NEW_MESSAGE_PAGE(data);
  /* The conversation was created by the MLS service; the result is a
   * GhConversation for the new Marmot DM. On failure (no KeyPackage,
   * mixed profile, cancelled, etc.) fall back to NIP-17. */
  GhConversation *room = g_task_propagate_pointer(G_TASK(result), NULL);
  if (room) {
    finish_start(self, room);
    g_object_unref(room);
  } else {
    /* Fallback: create a NIP-17 room for the same peer. Rebuild the
     * peer list from the recipients model (one person). */
    guint n = g_list_model_get_n_items(G_LIST_MODEL(self->recipients));
    g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
    for (guint i = 0; i < n; i++) {
      g_autoptr(GhNewMessageItem) item = g_list_model_get_item(G_LIST_MODEL(self->recipients), i);
      g_strv_builder_add(builder, item->pubkey);
    }
    g_auto(GStrv) peers = g_strv_builder_end(builder);
    /* L1: honest copy when falling back (brief + nostrc-txnu review).
     * The same gettext strings live in gh_mls_fallback_note() for testing. */
    const gchar *peer_name = peers[0] ? name_of(self, peers[0]) : NULL;
    const gchar *who = peer_name ? peer_name : peers[0];
    g_autofree gchar *note = who && *who
      /* Translators: %s is a person's name or npub. */
      ? g_strdup_printf(_("%s’s app doesn’t support encrypted-group "
                          "messages yet, so this chat uses NIP-17."), who)
      : g_strdup(_("This chat uses NIP-17 because encrypted-group "
                    "messaging is not available for this contact."));
    GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));
    if (root && GH_IS_WINDOW(root)) {
      AdwToast *toast = adw_toast_new(note);
      adw_toast_set_timeout(toast, 5);
      adw_toast_overlay_add_toast(gh_window_get_toasts(GH_WINDOW(root)), toast);
    }
    g_debug("Marmot DM creation failed; falling back to NIP-17 for %s",
            peers[0] ? peers[0] : "(no peer)");
    start_nip17(self, peers);
  }
  g_object_unref(self);
}

static void
start(GhNewMessagePage *self, gboolean note_to_self)
{
  if (self->opening_dm || (!note_to_self && self->checking_block))
    return;
  g_autoptr(GStrvBuilder) builder = g_strv_builder_new();
  guint n = note_to_self ? 0 : g_list_model_get_n_items(G_LIST_MODEL(self->recipients));
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhNewMessageItem) item = g_list_model_get_item(G_LIST_MODEL(self->recipients), i);
    g_strv_builder_add(builder, item->pubkey);
  }
  g_auto(GStrv) peers = g_strv_builder_end(builder);
  /* A one-to-one conversation: the configured protocol decides whether to
   * create a Marmot (MLS) DM or a NIP-17 room. When the peer has no usable
   * KeyPackage, the Marmot path falls back to NIP-17. */
  gboolean want_marmot = !note_to_self && g_strv_length(peers) == 1
                         && default_dm_is_marmot(self)
                         && self->config.create_marmot_dm;
  if (want_marmot) {
    /* The Marmot DM creation is async (KeyPackage lookup + group creation).
     * If this build has encrypted groups and the callback is set, try it
     * first; on failure, marmot_dm_done() falls back to NIP-17. */
    self->config.create_marmot_dm(peers[0], self->cancellable,
                                  marmot_dm_done, g_object_ref(self),
                                  self->config.create_dm_data);
    return;
  }
  start_nip17(self, peers);
}

/* ---- NIP-05 lookup (consent row) -------------------------------------------- */

typedef struct {
  GhNewMessagePage *self;
  GhNewMessageItem *item;
  guint round; /* the check round it belongs to */
} Pending;

static Pending *
pending_new(GhNewMessagePage *self, GhNewMessageItem *item)
{
  Pending *pending = g_new0(Pending, 1);
  pending->self = g_object_ref(self);
  pending->item = g_object_ref(item);
  pending->round = self->check_round;
  return pending;
}

static void
pending_free(Pending *pending)
{
  g_object_unref(pending->self);
  g_object_unref(pending->item);
  g_free(pending);
}

static gchar *
lookup_failure(GhNewMessageItem *item, const GError *error)
{
  g_autofree gchar *local = NULL, *domain = NULL;
  gh_recipient_parse_nip05(item->address, &local, &domain);
  if (g_error_matches(error, GH_NIP05_ERROR, GH_NIP05_ERROR_NOT_FOUND) ||
      g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
    return g_strdup_printf(_("%s doesn't list %s"), domain, item->address);
  if (g_error_matches(error, GH_NIP05_ERROR, GH_NIP05_ERROR_RESPONSE))
    return g_strdup_printf(_("%s gave an answer Groundhog can't use"), domain);
  if (error->domain == GH_NIP05_ERROR)
    return g_strdup(error->message);
  return g_strdup_printf(_("Couldn't reach %s"), domain);
}

static void
on_looked_up(GObject *source, GAsyncResult *result, gpointer data)
{
  Pending *pending = data;
  g_autoptr(GError) error = NULL;
  g_autofree gchar *pubkey = gh_nip05_lookup_finish(GH_NIP05(source), result, &error);
  if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    pending_free(pending);
    return;
  }
  GhNewMessagePage *self = pending->self;
  GhNewMessageItem *item = pending->item;
  item_set_busy(item, FALSE);
  if (!pubkey) {
    g_autofree gchar *why = lookup_failure(item, error);
    item_set_subtitle(item, why);
    gh_accessible_announce(GTK_ACCESSIBLE(self), why, GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
  } else if (g_strcmp0(pubkey, account_of(self)) == 0) {
    item_set_subtitle(item, _("That's your own address"));
  } else if (!pick_recipient(self, pubkey, item->address)) {
    item_set_subtitle(item, is_recipient(self, pubkey) ? _("Already added") : NULL);
  }
  pending_free(pending);
}

static void
look_up(GhNewMessagePage *self, GhNewMessageItem *item)
{
  if (item->busy || !item->enabled || !self->config.nip05)
    return;
  g_autofree gchar *local = NULL, *domain = NULL;
  if (!gh_recipient_parse_nip05(item->address, &local, &domain))
    return;
  item_set_busy(item, TRUE);
  g_autofree gchar *asking = g_strdup_printf(_("Asking %s…"), domain);
  item_set_subtitle(item, asking);
  gh_nip05_lookup_async(self->config.nip05, item->address, self->cancellable, on_looked_up,
                        pending_new(self, item));
}

static void
on_relay_search_done(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  Pending *pending = data;
  GhNewMessagePage *self = pending->self;
  GhNewMessageItem *item = pending->item;
  g_autoptr(GError) error = NULL;
  g_autoptr(GHashTable) names = g_task_propagate_pointer(G_TASK(result), &error);
  if (pending->round != self->check_round ||
      !g_list_store_find(self->suggestions, item, NULL) ||
      g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    pending_free(pending);
    return;
  }
  item_set_busy(item, FALSE);
  if (!names) {
    item_set_status(item, _("Couldn't search these relays"));
  } else {
    g_autoptr(GList) keys = g_list_sort(g_hash_table_get_keys(names), (GCompareFunc)g_strcmp0);
    guint added = 0;
    for (GList *l = keys; l; l = l->next) {
      const gchar *pubkey = l->data;
      if (is_recipient(self, pubkey) || g_strcmp0(pubkey, account_of(self)) == 0)
        continue;
      gboolean present = FALSE;
      for (guint i = 0; !present && i < g_list_model_get_n_items(G_LIST_MODEL(self->suggestions)); i++) {
        g_autoptr(GhNewMessageItem) row = g_list_model_get_item(G_LIST_MODEL(self->suggestions), i);
        present = g_strcmp0(row->pubkey, pubkey) == 0;
      }
      if (present)
        continue;
      g_autofree gchar *npub = gh_recipient_npub_short(pubkey);
      const gchar *name = g_hash_table_lookup(names, pubkey);
      GhNewMessageItem *row = item_new(GH_NEW_MESSAGE_ITEM_PUBKEY, name ? name : npub,
                                       name ? npub : NULL);
      row->pubkey = g_strdup(pubkey);
      item_set_enabled(row, !recipients_full(self));
      g_list_store_append(self->suggestions, row);
      g_object_unref(row);
      added++;
    }
    item_set_status(item, added ? _("Relay results below") : _("No new people found"));
  }
  if (item->status)
    gh_accessible_announce(GTK_ACCESSIBLE(self), item->status,
                           GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
  pending_free(pending);
}

static void
search_relays(GhNewMessagePage *self, GhNewMessageItem *item)
{
  g_autoptr(GhRecipientInput) input =
    gh_recipient_input_parse(gtk_editable_get_text(GTK_EDITABLE(self->entry)));
  if (item->busy || !self->config.search_relays || !self->cancellable ||
      input->kind != GH_RECIPIENT_INPUT_TEXT || g_strcmp0(input->text, item->address) != 0)
    return;
  item_set_busy(item, TRUE);
  self->config.search_relays(self->config.inboxes, item->address,
                            (const gchar *const *)item->destinations, self->cancellable,
                            on_relay_search_done, pending_new(self, item));
}

/* ---- the confirm page and the inbox check (consent row) ---------------------- */

static void
update_check_row(GhNewMessagePage *self, gboolean done)
{
  g_autofree gchar *hosts = discovery_hosts(self);
  g_autofree gchar *subtitle = NULL;
  gboolean possible = self->config.inboxes && hosts;
  if (!self->config.inboxes)
    subtitle = g_strdup(_("Checking isn't available in this version"));
  else if (!hosts)
    subtitle = g_strdup(_("Add a discovery relay in Preferences to check this"));
  else if (done)
    subtitle = g_strdup_printf(_("Checked with %s. Choose to check again."), hosts);
  else
    subtitle = g_strdup_printf(_("Asks your discovery relays (%s) for their message relays. "
                                 "Those relays learn whom you asked about."), hosts);
  adw_action_row_set_subtitle(self->check_row, subtitle);
  gtk_widget_set_sensitive(GTK_WIDGET(self->check_row), possible && !self->checks_pending);
  gtk_widget_set_visible(GTK_WIDGET(self->check_spinner), self->checks_pending > 0);
  gtk_spinner_set_spinning(self->check_spinner, self->checks_pending > 0);
}

static const gchar *
inbox_status_text(const GhInboxResult *result)
{
  switch (result->status) {
  case GH_INBOX_FOUND:
    return _("Can receive private messages");
  case GH_INBOX_EMPTY:
  case GH_INBOX_NOT_FOUND:
    return _("Hasn't set up private messaging yet");
  case GH_INBOX_UNREACHABLE:
    return _("Couldn't reach your discovery relays");
  case GH_INBOX_NO_SOURCES:
  default:
    return _("No discovery relays to ask");
  }
}

static gchar *
inbox_status_with_skipped(GhNewMessagePage *self, const GhInboxResult *inbox)
{
  GhNetMode mode = gh_net_relay_list_mode(self->config.settings);
  guint allowed = 0;
  g_autoptr(GString) notes = g_string_new(NULL);
  for (guint i = 0; inbox->relays && inbox->relays[i]; i++) {
    const gchar *reason = gh_net_relay_skip_reason(mode, self->config.tor_available,
                                                  inbox->relays[i]);
    if (!reason) {
      allowed++;
      continue;
    }
    g_string_append_printf(notes, "\n%s — %s", inbox->relays[i], reason);
  }
  const gchar *status = notes->len && !allowed ? _("No message relays can be used in this network mode")
                                              : inbox_status_text(inbox);
  return g_strconcat(status, notes->str, NULL);
}

static void
on_checked(GObject *source, GAsyncResult *result, gpointer data)
{
  Pending *pending = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhInboxResult) inbox =
    gh_inbox_resolver_resolve_finish(GH_INBOX_RESOLVER(source), result, &error);
  GhNewMessagePage *self = pending->self;
  GhNewMessageItem *item = pending->item;
  /* A cancelled round's late answer counts for nothing: the count is the
   * current round's (reset_cancellable() zeroed it for the next one). */
  if (pending->round == self->check_round &&
      !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
    if (self->checks_pending)
      self->checks_pending--;
    item_set_busy(item, FALSE);
    g_autofree gchar *status = inbox ? inbox_status_with_skipped(self, inbox) : NULL;
    item_set_status(item, status ? status : _("Couldn't check"));
    if (!self->checks_pending) {
      update_check_row(self, TRUE);
      gh_accessible_announce(GTK_ACCESSIBLE(self), _("Check finished"),
                             GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
    }
  }
  pending_free(pending);
}

static void
on_check_activated(GhNewMessagePage *self)
{
  if (!self->config.inboxes || self->checks_pending)
    return;
  g_autofree gchar *hosts = discovery_hosts(self);
  if (!hosts)
    return;
  guint n = g_list_model_get_n_items(G_LIST_MODEL(self->people_items));
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhNewMessageItem) item = g_list_model_get_item(G_LIST_MODEL(self->people_items), i);
    item_set_busy(item, TRUE);
    item_set_status(item, _("Checking…"));
    self->checks_pending++;
  }
  update_check_row(self, FALSE);
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhNewMessageItem) item = g_list_model_get_item(G_LIST_MODEL(self->people_items), i);
    gh_inbox_resolver_resolve_async(self->config.inboxes, item->pubkey, self->cancellable,
                                    on_checked, pending_new(self, item));
  }
}

static void
reset_cancellable(GhNewMessagePage *self)
{
  g_cancellable_cancel(self->cancellable);
  g_clear_object(&self->cancellable);
  self->cancellable = g_cancellable_new();
  self->checks_pending = 0;
  self->check_round++;
}

typedef struct {
  GhNewMessagePage *self;
  gchar *note;
  guint round;
} BlockNote;

static void
block_checked(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autofree BlockNote *pending = data;
  g_autoptr(GhNewMessagePage) self = pending->self;
  g_autofree gchar *note = pending->note;
  g_autoptr(GError) error = NULL;
  gboolean blocked = gh_conversation_store_is_blocked_finish(
    GH_CONVERSATION_STORE(source), result, &error);
  if (pending->round != self->check_round ||
      g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
    return;
  self->checking_block = FALSE;
  if (error) {
    show_error(self, _("The conversation couldn't be started."));
    adw_navigation_view_pop_to_tag(self->navigation, "pick");
  } else if (blocked) {
    g_autofree gchar *text = g_strconcat(
      _("You blocked this conversation. Starting it unblocks it: their new "
        "messages show and notify again. Messages they sent while it was blocked "
        "aren't shown."), "\n\n", note, NULL);
    gtk_label_set_text(self->start_note, text);
  }
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "new-message.start", !self->opening_dm);
}

static void
on_next(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  GhNewMessagePage *self = GH_NEW_MESSAGE_PAGE(widget);
  (void)action;
  (void)parameter;
  guint n = g_list_model_get_n_items(G_LIST_MODEL(self->recipients));
  if (!n)
    return;
  /* A check made for other recipients no longer applies. */
  reset_cancellable(self);
  g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_object_unref);
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhNewMessageItem) chosen = g_list_model_get_item(G_LIST_MODEL(self->recipients), i);
    GhNewMessageItem *item = person_item(self, GH_NEW_MESSAGE_ITEM_PERSON, chosen->pubkey,
                                         chosen->title);
    g_autofree gchar *grouped = gh_recipient_npub_grouped(chosen->pubkey);
    item_set_subtitle(item, grouped);
    item_set_status(item, _("Not checked"));
    g_ptr_array_add(items, item);
  }
  g_list_store_splice(self->people_items, 0,
                      g_list_model_get_n_items(G_LIST_MODEL(self->people_items)),
                      items->pdata, items->len);
  update_check_row(self, FALSE);
  /* A conversation the user blocked is unblocked by starting it (G18,
   * gh_conversation_store_open_room()): said before, not after. */
  g_autoptr(GStrvBuilder) chosen_keys = g_strv_builder_new();
  for (guint i = 0; i < items->len; i++)
    g_strv_builder_add(chosen_keys, ((GhNewMessageItem *)g_ptr_array_index(items, i))->pubkey);
  g_auto(GStrv) peers = g_strv_builder_end(chosen_keys);
  /* Honest state (P4, W17): a room message is encrypted separately for each
   * person, and each of them sees who else is in the conversation (the
   * rumor names everyone). */
  const gchar *note = n > 1
    ? _("Nothing is sent until you write a message. Each message is encrypted separately "
        "for each person, and everyone in the conversation can see who else is in it.")
    : _("Nothing is sent until you write a message.");
  gtk_label_set_text(self->start_note, note);
  self->checking_block = TRUE;
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "new-message.start", FALSE);
  BlockNote *pending = g_new0(BlockNote, 1);
  pending->self = g_object_ref(self);
  pending->note = g_strdup(note);
  pending->round = self->check_round;
  gh_conversation_store_is_blocked_async(self->config.conversations, (const gchar *const *)peers,
                                         self->cancellable, block_checked, pending);
  gtk_widget_set_visible(GTK_WIDGET(self->add_people_row), !recipients_full(self));
  if (adw_navigation_view_get_visible_page(self->navigation) != self->confirm_page)
    adw_navigation_view_push(self->navigation, self->confirm_page);
}

/* Add People: back to the picker, the chosen people kept as chips. */
static void
on_add_people(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  GhNewMessagePage *self = GH_NEW_MESSAGE_PAGE(widget);
  (void)action;
  (void)parameter;
  reset_cancellable(self);
  self->checking_block = FALSE;
  adw_navigation_view_pop_to_tag(self->navigation, "pick");
  gtk_widget_grab_focus(GTK_WIDGET(self->entry));
}

static void
on_start(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  (void)action;
  (void)parameter;
  start(GH_NEW_MESSAGE_PAGE(widget), FALSE);
}

static void
on_remove(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  GhNewMessagePage *self = GH_NEW_MESSAGE_PAGE(widget);
  (void)action;
  const gchar *pubkey = g_variant_get_string(parameter, NULL);
  guint n = g_list_model_get_n_items(G_LIST_MODEL(self->recipients));
  for (guint i = 0; i < n; i++) {
    g_autoptr(GhNewMessageItem) item = g_list_model_get_item(G_LIST_MODEL(self->recipients), i);
    if (g_strcmp0(item->pubkey, pubkey) != 0)
      continue;
    g_autofree gchar *removed = g_strdup_printf(_("Removed %s"), item->title);
    g_list_store_remove(self->recipients, i);
    gh_accessible_announce(GTK_ACCESSIBLE(self), removed,
                           GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
    update_recipients(self);
    gtk_widget_grab_focus(GTK_WIDGET(self->entry));
    return;
  }
}

/* Only explicit lookup rows contact anything. Entry activation skips them. */
static void
activate_item(GhNewMessagePage *self, GhNewMessageItem *item)
{
  if (!item->enabled)
    return;
  switch (item->kind) {
  case GH_NEW_MESSAGE_ITEM_NOTE_TO_SELF:
    start(self, TRUE);
    break;
  case GH_NEW_MESSAGE_ITEM_CONTACT:
  case GH_NEW_MESSAGE_ITEM_PUBKEY:
    if (pick_recipient(self, item->pubkey, NULL) &&
        adw_navigation_view_get_visible_page(self->navigation) != self->confirm_page)
      gtk_widget_grab_focus(GTK_WIDGET(self->entry));
    break;
  case GH_NEW_MESSAGE_ITEM_LOOKUP:
    look_up(self, item);
    break;
  case GH_NEW_MESSAGE_ITEM_RELAY_SEARCH:
    search_relays(self, item);
    break;
  default:
    break;
  }
}

static void
on_row_activated(GhNewMessagePage *self, GtkListBoxRow *row)
{
  gint index = gtk_list_box_row_get_index(row);
  if (index < 0)
    return;
  g_autoptr(GhNewMessageItem) item =
    g_list_model_get_item(G_LIST_MODEL(self->suggestions), (guint)index);
  if (item)
    activate_item(self, item);
}

/* Enter adds an exact or a local match; it never looks anything up. */
static void
on_entry_activate(GhNewMessagePage *self)
{
  if (!*gtk_editable_get_text(GTK_EDITABLE(self->entry))) {
    /* With people chosen, Enter goes on to the confirm page. */
    if (g_list_model_get_n_items(G_LIST_MODEL(self->recipients)))
      gtk_widget_activate_action(GTK_WIDGET(self), "new-message.next", NULL);
    return;
  }
  g_autoptr(GhNewMessageItem) first = g_list_model_get_item(G_LIST_MODEL(self->suggestions), 0);
  if (first && (first->kind == GH_NEW_MESSAGE_ITEM_PUBKEY ||
                first->kind == GH_NEW_MESSAGE_ITEM_CONTACT))
    activate_item(self, first);
}

/* ---- the panel: back, Escape and the actions ------------------------------- */

/* The navigation view the panel was pushed onto (the sidebar's), or NULL. */
static AdwNavigationView *
outer_navigation(GhNewMessagePage *self)
{
  GtkWidget *parent = gtk_widget_get_parent(GTK_WIDGET(self));
  return parent ? ADW_NAVIGATION_VIEW(gtk_widget_get_ancestor(parent, ADW_TYPE_NAVIGATION_VIEW))
                : NULL;
}

void
gh_new_message_page_close(GhNewMessagePage *self)
{
  g_return_if_fail(GH_IS_NEW_MESSAGE_PAGE(self));
  g_cancellable_cancel(self->cancellable);
  AdwNavigationView *outer = outer_navigation(self);
  if (!outer)
    return;
  /* Whatever is pushed over the panel goes with it. */
  AdwNavigationPage *previous = adw_navigation_view_get_previous_page(outer,
                                                                      ADW_NAVIGATION_PAGE(self));
  if (previous)
    adw_navigation_view_pop_to_page(outer, previous);
}

/* Back: from the confirm page to "pick", else out of the panel. */
static void
go_back(GhNewMessagePage *self)
{
  AdwNavigationPage *visible = adw_navigation_view_get_visible_page(self->navigation);
  if (visible == self->confirm_page) {
    reset_cancellable(self);
    self->checking_block = FALSE;
    adw_navigation_view_pop(self->navigation);
  } else
    gh_new_message_page_close(self);
}

static void
on_close(GtkWidget *widget, const gchar *action, GVariant *parameter)
{
  (void)action;
  (void)parameter;
  gh_new_message_page_close(GH_NEW_MESSAGE_PAGE(widget));
}

static gboolean
on_escape(GtkWidget *widget, GVariant *args, gpointer data)
{
  (void)args;
  (void)data;
  go_back(GH_NEW_MESSAGE_PAGE(widget));
  return TRUE;
}

/* The window action each action row runs (its flow slides in over the
 * panel); a row shows only while its action exists. */
static const struct {
  const gchar *action;
  gsize row_offset;
} action_rows[] = {
  { "new-group", G_STRUCT_OFFSET(GhNewMessagePage, new_group_row) },
  { "join-group", G_STRUCT_OFFSET(GhNewMessagePage, join_group_row) },
  { "add-contact", G_STRUCT_OFFSET(GhNewMessagePage, add_contact_row) },
};

static GtkWidget *
action_row(GhNewMessagePage *self, guint i)
{
  return GTK_WIDGET(G_STRUCT_MEMBER(AdwActionRow *, self, action_rows[i].row_offset));
}

static void
sync_action_rows(GhNewMessagePage *self)
{
  gboolean any = FALSE;
  for (guint i = 0; i < G_N_ELEMENTS(action_rows); i++) {
    GActionGroup *group = self->window_actions;
    gboolean has = group && g_action_group_has_action(group, action_rows[i].action);
    gtk_widget_set_visible(action_row(self, i), has);
    gtk_widget_set_sensitive(action_row(self, i),
                             has && g_action_group_get_action_enabled(group,
                                                                       action_rows[i].action));
    any |= has;
  }
  /* Nothing to offer: no empty boxed list. */
  gtk_widget_set_visible(GTK_WIDGET(self->actions),
                         any && !*gtk_editable_get_text(GTK_EDITABLE(self->entry)));
}

static void
on_window_action_changed(GhNewMessagePage *self)
{
  sync_action_rows(self);
}

/* Runs the action on the window: its flow (gh_window_push_flow()) slides
 * in over this panel, and Back returns here. */
static void
on_action_row_activated(GhNewMessagePage *self, AdwActionRow *row)
{
  for (guint i = 0; i < G_N_ELEMENTS(action_rows); i++) {
    if (action_row(self, i) != GTK_WIDGET(row) || !self->window_actions)
      continue;
    const gchar *action = action_rows[i].action;
    if (g_action_group_get_action_enabled(self->window_actions, action))
      g_action_group_activate_action(self->window_actions, action, NULL);
    return;
  }
}

static void
gh_new_message_page_root(GtkWidget *widget)
{
  GhNewMessagePage *self = GH_NEW_MESSAGE_PAGE(widget);
  GTK_WIDGET_CLASS(gh_new_message_page_parent_class)->root(widget);
  GtkRoot *root = gtk_widget_get_root(widget);
  self->window_actions = G_IS_ACTION_GROUP(root) ? G_ACTION_GROUP(root) : NULL;
  if (self->window_actions) {
    static const gchar *const changes[] = { "action-added", "action-removed",
                                            "action-enabled-changed" };
    for (guint i = 0; i < G_N_ELEMENTS(changes); i++)
      g_signal_connect_object(self->window_actions, changes[i],
                              G_CALLBACK(on_window_action_changed), self, G_CONNECT_SWAPPED);
  }
  sync_action_rows(self);
}

/* Taken out of the window (Back, Escape, started, or the window closed):
 * nothing asked for continues. */
static void
gh_new_message_page_unroot(GtkWidget *widget)
{
  GhNewMessagePage *self = GH_NEW_MESSAGE_PAGE(widget);
  if (self->window_actions)
    g_signal_handlers_disconnect_by_data(self->window_actions, self);
  self->window_actions = NULL;
  if (self->cancellable)
    g_cancellable_cancel(self->cancellable);
  GTK_WIDGET_CLASS(gh_new_message_page_parent_class)->unroot(widget);
}

void
gh_new_message_page_focus_entry(GhNewMessagePage *self)
{
  g_return_if_fail(GH_IS_NEW_MESSAGE_PAGE(self));
  if (adw_navigation_view_get_visible_page(self->navigation) != self->confirm_page)
    gtk_widget_grab_focus(GTK_WIDGET(self->entry));
}

static void
gh_new_message_page_shown(AdwNavigationPage *page)
{
  gh_new_message_page_focus_entry(GH_NEW_MESSAGE_PAGE(page));
  if (ADW_NAVIGATION_PAGE_CLASS(gh_new_message_page_parent_class)->shown)
    ADW_NAVIGATION_PAGE_CLASS(gh_new_message_page_parent_class)->shown(page);
}

gboolean
gh_new_message_page_add_recipient(GhNewMessagePage *self, const gchar *pubkey)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_PAGE(self), FALSE);
  return add_recipient(self, pubkey, NULL);
}

void
gh_new_message_page_update_picture(GhNewMessagePage *self, const gchar *pubkey)
{
  g_return_if_fail(GH_IS_NEW_MESSAGE_PAGE(self));
  if (!self->config.picture || !pubkey)
    return;
  GListStore *stores[] = { self->suggestions, self->recipients, self->people_items };
  for (guint s = 0; s < G_N_ELEMENTS(stores); s++) {
    guint n = g_list_model_get_n_items(G_LIST_MODEL(stores[s]));
    for (guint i = 0; i < n; i++) {
      g_autoptr(GhNewMessageItem) item = g_list_model_get_item(G_LIST_MODEL(stores[s]), i);
      if (g_strcmp0(item->pubkey, pubkey) == 0)
        item_set_picture(item, self->config.picture(self->config.picture_data, pubkey));
    }
  }
}

/* The cache's policy changed (the master switch, the follow list): every
 * row asks for its picture again. */
static void
on_pictures_policy_changed(GObject *cache, GhNewMessagePage *self)
{
  (void)cache;
  if (!self->config.picture)
    return;
  GListStore *stores[] = { self->suggestions, self->recipients, self->people_items };
  for (guint s = 0; s < G_N_ELEMENTS(stores); s++) {
    guint n = g_list_model_get_n_items(G_LIST_MODEL(stores[s]));
    for (guint i = 0; i < n; i++) {
      g_autoptr(GhNewMessageItem) item = g_list_model_get_item(G_LIST_MODEL(stores[s]), i);
      item_set_picture(item, self->config.picture(self->config.picture_data, item->pubkey));
    }
  }
}

GListModel *
gh_new_message_page_get_suggestions(GhNewMessagePage *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_PAGE(self), NULL);
  return G_LIST_MODEL(self->suggestions);
}

GListModel *
gh_new_message_page_get_recipients(GhNewMessagePage *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_PAGE(self), NULL);
  return G_LIST_MODEL(self->recipients);
}

GListModel *
gh_new_message_page_get_people(GhNewMessagePage *self)
{
  g_return_val_if_fail(GH_IS_NEW_MESSAGE_PAGE(self), NULL);
  return G_LIST_MODEL(self->people_items);
}

GhNewMessagePage *
gh_new_message_page_new(const GhNewMessageConfig *config)
{
  g_return_val_if_fail(config != NULL, NULL);
  g_return_val_if_fail(GH_IS_CONVERSATION_STORE(config->conversations), NULL);
  g_return_val_if_fail(!config->inboxes || GH_IS_INBOX_RESOLVER(config->inboxes), NULL);
  g_return_val_if_fail(!config->nip05 || GH_IS_NIP05(config->nip05), NULL);
  g_return_val_if_fail(!config->settings || G_IS_SETTINGS(config->settings), NULL);
  GhNewMessagePage *self = g_object_new(GH_TYPE_NEW_MESSAGE_PAGE, NULL);
  self->config = *config;
  g_object_ref(config->conversations);
  if (config->inboxes)
    g_object_ref(config->inboxes);
  if (config->nip05)
    g_object_ref(config->nip05);
  if (config->settings)
    g_object_ref(config->settings);
  /* The template says larger groups aren't available; only a build that
   * creates encrypted groups points to them (charter §7.9, P4). */
  if (config->encrypted_groups)
    gtk_label_set_text(self->limit_label,
                       _("A private conversation can include up to 10 people. "
                         "For larger groups, create an encrypted group."));
  update_recipients(self);
  return self;
}

static void
gh_new_message_page_dispose(GObject *object)
{
  GhNewMessagePage *self = GH_NEW_MESSAGE_PAGE(object);
  if (self->cancellable)
    g_cancellable_cancel(self->cancellable);
  if (self->results) {
    gtk_list_box_bind_model(self->results, NULL, NULL, NULL, NULL);
    gtk_list_box_bind_model(self->people, NULL, NULL, NULL, NULL);
    gtk_flow_box_bind_model(self->chips, NULL, NULL, NULL, NULL);
  }
  /* navigation is both the page's child and a bound template child. */
  adw_navigation_page_set_child(ADW_NAVIGATION_PAGE(self), NULL);
  gtk_widget_dispose_template(GTK_WIDGET(object), GH_TYPE_NEW_MESSAGE_PAGE);
  g_clear_object(&self->config.conversations);
  g_clear_object(&self->config.inboxes);
  g_clear_object(&self->config.nip05);
  g_clear_object(&self->config.settings);
  g_clear_object(&self->suggestions);
  g_clear_object(&self->recipients);
  g_clear_object(&self->people_items);
  g_clear_object(&self->cancellable);
  G_OBJECT_CLASS(gh_new_message_page_parent_class)->dispose(object);
}

static void
gh_new_message_page_class_init(GhNewMessagePageClass *klass)
{
  GObjectClass *object_class = G_OBJECT_CLASS(klass);
  GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);
  object_class->dispose = gh_new_message_page_dispose;
  widget_class->root = gh_new_message_page_root;
  widget_class->unroot = gh_new_message_page_unroot;
  ADW_NAVIGATION_PAGE_CLASS(klass)->shown = gh_new_message_page_shown;
  signals[SIGNAL_STARTED] =
    g_signal_new("conversation-started", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL,
                 NULL, NULL, G_TYPE_NONE, 1, GH_TYPE_CONVERSATION);
  g_type_ensure(GH_TYPE_NEW_MESSAGE_ITEM);
  gtk_widget_class_set_template_from_resource(widget_class,
                                              "/org/nostr/Groundhog/ui/gh-new-message-page.ui");
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, navigation);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, confirm_page);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, entry);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, next_button);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, chips);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, limit_label);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, input_error);
  /* Bound so tests and assistive checks can reach it by name. */
  gtk_widget_class_bind_template_child_full(widget_class, "back_button", FALSE, 0);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, actions);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, new_group_row);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, join_group_row);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, add_contact_row);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, contacts_box);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, contacts_heading);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, results);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, people);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, check_row);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, check_spinner);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, start_note);
  gtk_widget_class_bind_template_child(widget_class, GhNewMessagePage, add_people_row);
  gtk_widget_class_install_action(widget_class, "new-message.add-people", NULL, on_add_people);
  gtk_widget_class_install_action(widget_class, "new-message.next", NULL, on_next);
  gtk_widget_class_install_action(widget_class, "new-message.start", NULL, on_start);
  gtk_widget_class_install_action(widget_class, "new-message.remove", "s", on_remove);
  gtk_widget_class_install_action(widget_class, "new-message.close", NULL, on_close);
  /* Escape goes back (a focused search entry turns it into stop-search). */
  gtk_widget_class_add_binding(widget_class, GDK_KEY_Escape, 0, on_escape, NULL);
}

static void
gh_new_message_page_init(GhNewMessagePage *self)
{
  gtk_widget_init_template(GTK_WIDGET(self));
  self->suggestions = g_list_store_new(GH_TYPE_NEW_MESSAGE_ITEM);
  self->recipients = g_list_store_new(GH_TYPE_NEW_MESSAGE_ITEM);
  self->people_items = g_list_store_new(GH_TYPE_NEW_MESSAGE_ITEM);
  self->cancellable = g_cancellable_new();
  gtk_list_box_bind_model(self->results, G_LIST_MODEL(self->suggestions), create_suggestion_row,
                          NULL, NULL);
  gtk_list_box_bind_model(self->people, G_LIST_MODEL(self->people_items), create_person_row,
                          NULL, NULL);
  gtk_flow_box_bind_model(self->chips, G_LIST_MODEL(self->recipients), create_chip, NULL, NULL);
  g_signal_connect_object(self->results, "row-activated", G_CALLBACK(on_row_activated), self,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(self->entry, "search-changed", G_CALLBACK(rebuild_suggestions), self,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(self->entry, "activate", G_CALLBACK(on_entry_activate), self,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(self->check_row, "activated", G_CALLBACK(on_check_activated), self,
                          G_CONNECT_SWAPPED);
  g_signal_connect_object(self->entry, "stop-search", G_CALLBACK(go_back), self,
                          G_CONNECT_SWAPPED);
  for (guint i = 0; i < G_N_ELEMENTS(action_rows); i++)
    g_signal_connect_object(action_row(self, i), "activated",
                            G_CALLBACK(on_action_row_activated), self, G_CONNECT_SWAPPED);
  gtk_widget_action_set_enabled(GTK_WIDGET(self), "new-message.next", FALSE);
}

/* ---- window glue ---------------------------------------------------------------- */

typedef struct {
  GhNewMessageConfig config;
  GhWindow *window;        /* the attachment is the window's data */
  GWeakRef started;        /* the conversation the open panel started */
  guint focus_idle;
  AdwNavigationView *navigation; /* the sidebar's (weak) */
  gulong popped_id;
} Attachment;

static void
attachment_free(gpointer data)
{
  Attachment *attachment = data;
  g_clear_handle_id(&attachment->focus_idle, g_source_remove);
  if (attachment->navigation) {
    g_clear_signal_handler(&attachment->popped_id, attachment->navigation);
    g_object_remove_weak_pointer(G_OBJECT(attachment->navigation),
                                 (gpointer *)&attachment->navigation);
  }
  g_weak_ref_clear(&attachment->started);
  g_clear_object(&attachment->config.conversations);
  g_clear_object(&attachment->config.inboxes);
  g_clear_object(&attachment->config.nip05);
  g_clear_object(&attachment->config.settings);
  g_free(attachment);
}

/* The started conversation is on screen: focus its composer when sending is
 * possible (charter §7.14), else the conversation. */
static gboolean
focus_started(gpointer data)
{
  Attachment *attachment = data;
  attachment->focus_idle = 0;
  g_autoptr(GhConversation) started = g_weak_ref_get(&attachment->started);
  g_weak_ref_set(&attachment->started, NULL);
  GhContentPage *content = gh_window_get_content(attachment->window);
  if (started && gh_content_page_get_conversation_shown(content))
    gh_content_page_focus_conversation(content);
  return G_SOURCE_REMOVE;
}

static void
on_started(GhNewMessagePage *page, GhConversation *conversation, Attachment *attachment)
{
  (void)page;
  if (gh_window_open_item(attachment->window, conversation))
    g_weak_ref_set(&attachment->started, conversation);
}

/* After the panel slid away (focus left with it), move focus into the
 * started conversation. */
static void
on_popped(AdwNavigationView *navigation, AdwNavigationPage *page, Attachment *attachment)
{
  (void)navigation;
  if (!GH_IS_NEW_MESSAGE_PAGE(page))
    return;
  g_autoptr(GhConversation) started = g_weak_ref_get(&attachment->started);
  if (started && !attachment->focus_idle)
    attachment->focus_idle = g_idle_add(focus_started, attachment);
}

/* The consented picture the conversation list's cache has (W32). */
static GdkPaintable *
window_picture(gpointer data, const gchar *pubkey)
{
  GdkTexture *texture = gh_conversation_list_get_picture(GH_WINDOW(data), pubkey);
  return texture ? GDK_PAINTABLE(texture) : NULL;
}

/* Slides the sidebar to a new New Message panel, with recipient (hex,
 * nullable) chosen; the list leaves the screen in the collapsed layout too. */
static GhNewMessagePage *
open_panel(Attachment *attachment, const GhNewMessageConfig *config, const gchar *recipient)
{
  GhWindow *window = attachment->window;
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  AdwNavigationSplitView *split = gh_window_get_split(window);
  if (adw_navigation_split_view_get_collapsed(split))
    adw_navigation_split_view_set_show_content(split, FALSE);
  GhNewMessageConfig with_pictures = *config;
  if (!with_pictures.picture) {
    with_pictures.picture = window_picture;
    with_pictures.picture_data = window;
  }
  GhNewMessagePage *page = gh_new_message_page_new(&with_pictures);
  if (recipient)
    gh_new_message_page_add_recipient(page, recipient);
  g_signal_connect(page, "conversation-started", G_CALLBACK(on_started), attachment);
  GhPictureCache *pictures = gh_conversation_list_get_picture_cache(window);
  if (pictures) {
    g_signal_connect_object(pictures, "picture-changed",
                            G_CALLBACK(gh_new_message_page_update_picture), page,
                            G_CONNECT_SWAPPED);
    g_signal_connect_object(pictures, "policy-changed",
                            G_CALLBACK(on_pictures_policy_changed), page, 0);
  }
  gh_sidebar_page_push_panel(sidebar, ADW_NAVIGATION_PAGE(page));
  gh_new_message_page_focus_entry(page);
  return page;
}

static void
present_panel(GhWindow *window, gpointer data)
{
  Attachment *attachment = data;
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  AdwNavigationView *navigation = gh_sidebar_page_get_navigation(sidebar);
  AdwNavigationPage *panel = adw_navigation_view_find_page(navigation, "new-message");
  /* Already open (maybe under a flow it started): bring it to the screen
   * and its entry. */
  if (GH_IS_NEW_MESSAGE_PAGE(panel)) {
    AdwNavigationSplitView *split = gh_window_get_split(window);
    if (adw_navigation_split_view_get_collapsed(split))
      adw_navigation_split_view_set_show_content(split, FALSE);
    if (adw_navigation_view_get_visible_page(navigation) != panel)
      adw_navigation_view_pop_to_page(navigation, panel);
    gh_new_message_page_focus_entry(GH_NEW_MESSAGE_PAGE(panel));
    return;
  }
  open_panel(attachment, &attachment->config, NULL);
}

static void
open_uri(GSimpleAction *action, GVariant *parameter, gpointer data)
{
  (void)action;
  Attachment *attachment = data;
  const char *uri = g_variant_get_string(parameter, NULL);
  g_autoptr(GhRecipientInput) input = gh_recipient_input_parse(uri);
  const char *account = gh_conversation_store_get_account(attachment->config.conversations);
  const char *problem = NULL;
  if (!account)
    problem = _("Select an account, then open this link again.");
  else if (g_ascii_strncasecmp(uri, "nostr:", 6) != 0 ||
           input->kind != GH_RECIPIENT_INPUT_PUBKEY)
    problem = _("This link is not an npub or nprofile for a person.");
  else if (g_strcmp0(input->pubkey, account) == 0)
    problem = _("This is your own key. Use Note to Self in New Message.");
  if (problem) {
    AdwDialog *notice = adw_alert_dialog_new(_("Cannot Open Message Link"), problem);
    adw_alert_dialog_add_response(ADW_ALERT_DIALOG(notice), "close", _("Close"));
    adw_dialog_present(notice, GTK_WIDGET(attachment->window));
    return;
  }
  GhNewMessageConfig config = attachment->config;
  /* A nostr: person link explicitly starts NIP-17, regardless of the user's
   * preferred protocol. No KeyPackage lookup or contact acceptance on open. */
  config.create_marmot_dm = NULL;
  open_panel(attachment, &config, input->pubkey);
}

static void
sync_enabled(GhWindow *window, GParamSpec *pspec, GhConversationStore *conversations)
{
  (void)pspec;
  gboolean enabled = gh_conversation_store_get_account(conversations) != NULL;
  gh_window_set_new_message_enabled(window, enabled);
  /* A panel opened for the account that left goes with it, and the flows
   * it started over it. */
  GhSidebarPage *sidebar = gh_window_get_sidebar(window);
  if (!enabled && adw_navigation_view_find_page(gh_sidebar_page_get_navigation(sidebar),
                                                "new-message"))
    gh_sidebar_page_close_panel(sidebar);
}

void
gh_new_message_attach(GhWindow *window, const GhNewMessageConfig *config)
{
  g_return_if_fail(GH_IS_WINDOW(window));
  g_return_if_fail(config != NULL && GH_IS_CONVERSATION_STORE(config->conversations));
  Attachment *attachment = g_new0(Attachment, 1);
  attachment->config = *config;
  attachment->window = window;
  g_weak_ref_init(&attachment->started, NULL);
  g_object_ref(config->conversations);
  if (config->inboxes)
    g_object_ref(config->inboxes);
  if (config->nip05)
    g_object_ref(config->nip05);
  if (config->settings)
    g_object_ref(config->settings);
  gh_window_set_new_message_handler(window, present_panel, attachment, attachment_free);
  g_signal_connect_object(config->conversations, "notify::account", G_CALLBACK(sync_enabled),
                          window, G_CONNECT_SWAPPED);
  sync_enabled(window, NULL, config->conversations);
  attachment->navigation = gh_sidebar_page_get_navigation(gh_window_get_sidebar(window));
  g_object_add_weak_pointer(G_OBJECT(attachment->navigation), (gpointer *)&attachment->navigation);
  attachment->popped_id = g_signal_connect(attachment->navigation, "popped",
                                           G_CALLBACK(on_popped), attachment);
  g_autoptr(GSimpleAction) uri_action = g_simple_action_new("message-uri", G_VARIANT_TYPE_STRING);
  g_signal_connect(uri_action, "activate", G_CALLBACK(open_uri), attachment);
  g_action_map_add_action(G_ACTION_MAP(window), G_ACTION(uri_action));
}
