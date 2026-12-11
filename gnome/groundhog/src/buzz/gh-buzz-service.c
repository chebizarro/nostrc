#include "gh-buzz-service.h"

#include "gh-buzz-workspace-private.h"
#include "gh-relay-deny-policy.h"
#include "gh-net-session.h"

struct _GhBuzzService {
  GObject parent_instance;
  GhStore *store;
  GhAccountController *accounts;
  GhNip29Service *groups;
  GhNetHttp *http;
  GNetworkMonitor *network;
  GPtrArray *workspaces;
  GHashTable *by_url;
  gulong account_handler, network_handler, refused_handler, membership_handler, deny_handler;
  gulong live_read_handler;
  guint64 generation;
};

static void list_iface(GListModelInterface *iface);
G_DEFINE_FINAL_TYPE_WITH_CODE(GhBuzzService, gh_buzz_service, G_TYPE_OBJECT,
                              G_IMPLEMENT_INTERFACE(G_TYPE_LIST_MODEL, list_iface))

static GType
item_type(GListModel *model)
{
  (void)model;
  return GH_TYPE_BUZZ_WORKSPACE;
}

static guint
n_items(GListModel *model)
{
  return GH_BUZZ_SERVICE(model)->workspaces->len;
}

static gpointer
get_item(GListModel *model, guint position)
{
  GhBuzzService *self = GH_BUZZ_SERVICE(model);
  return position < self->workspaces->len ?
    g_object_ref(g_ptr_array_index(self->workspaces, position)) : NULL;
}

static void
list_iface(GListModelInterface *iface)
{
  iface->get_item_type = item_type;
  iface->get_n_items = n_items;
  iface->get_item = get_item;
}

static GhBuzzWorkspace *
insert_workspace(GhBuzzService *self, const GhStoreBuzzWorkspace *row)
{
  GhBuzzWorkspace *workspace = gh_buzz_workspace_new(row, self->store, self->accounts,
                                                     self->groups, self->http);
  g_ptr_array_add(self->workspaces, workspace);
  g_hash_table_insert(self->by_url, g_strdup(row->relay_url), workspace);
  gh_nip29_service_register_managed(self->groups, row->relay_url);
  g_list_model_items_changed(G_LIST_MODEL(self), self->workspaces->len - 1, 0, 1);
  gh_buzz_workspace_retry(workspace);
  return workspace;
}

static void
account_changed(GhAccountController *accounts, gpointer data)
{
  GhBuzzService *self = data;
  guint64 generation = gh_account_controller_get_generation(accounts);
  if (gh_account_controller_get_state(accounts) != GH_ACCOUNT_STATE_ACTIVE)
    generation = 0;
  if (generation == self->generation)
    return;
  self->generation = generation;
  for (guint i = 0; i < self->workspaces->len; i++) {
    GhBuzzWorkspace *workspace = g_ptr_array_index(self->workspaces, i);
    gh_buzz_workspace_suspend(workspace);
    gh_buzz_workspace_retry(workspace);
  }
}

static void
network_changed(GNetworkMonitor *monitor, gboolean available, gpointer data)
{
  (void)monitor;
  GhBuzzService *self = data;
  for (guint i = 0; i < self->workspaces->len; i++) {
    GhBuzzWorkspace *workspace = g_ptr_array_index(self->workspaces, i);
    if (available && gh_buzz_workspace_get_state(workspace) == GH_BUZZ_OFFLINE)
      gh_buzz_workspace_retry(workspace);
  }
}

static void
denials_changed(GhRelayDenyPolicy *policy, gpointer data)
{
  (void)policy;
  GhBuzzService *self = data;
  for (guint i = 0; i < self->workspaces->len; i++) {
    GhBuzzWorkspace *workspace = g_ptr_array_index(self->workspaces, i);
    if (!gh_relay_deny_policy_check(self->generation, gh_buzz_workspace_get_relay_url(workspace),
                                     FALSE, NULL))
      gh_buzz_workspace_suspend(workspace);
    else if (gh_buzz_workspace_get_state(workspace) == GH_BUZZ_OFFLINE)
      gh_buzz_workspace_retry(workspace);
  }
}

static void
auth_refused(GhNip29Service *groups, const gchar *url, const gchar *detail, gpointer data)
{
  (void)groups;
  GhBuzzService *self = data;
  GhBuzzWorkspace *workspace = g_hash_table_lookup(self->by_url, url);
  if (workspace)
    gh_buzz_workspace_auth_refused(workspace, detail);
}

static void
membership_changed(GhNip29Service *groups, const gchar *url, const gchar *id,
                   gboolean left, gpointer data)
{
  (void)groups;
  GhBuzzService *self = data;
  GhBuzzWorkspace *workspace = g_hash_table_lookup(self->by_url, url);
  if (workspace)
    gh_buzz_workspace_membership_changed(workspace, id, left);
}

static void
live_read_message(GhNip29Service *groups, const gchar *url, const gchar *id, guint kind,
                  GhBuzzService *self)
{
  (void)groups;
  GhBuzzWorkspace *workspace = g_hash_table_lookup(self->by_url, url);
  if (workspace)
    gh_buzz_workspace_read_live(workspace, id, kind);
}

GhBuzzService *
gh_buzz_service_new(GhStore *store, GhAccountController *accounts, GhNip29Service *groups,
                    GhNetHttp *http, GError **error)
{
  g_autoptr(GhNetSession) session = gh_net_session_dup_default();
  if (!session) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
                        "Workspace connections need the network policy dispatcher");
    return NULL;
  }
  g_autoptr(GPtrArray) rows = gh_store_buzz_list_workspaces(store, error);
  if (!rows)
    return NULL;
  GhBuzzService *self = g_object_new(GH_TYPE_BUZZ_SERVICE, NULL);
  self->store = store;
  self->accounts = accounts;
  self->groups = groups;
  self->http = g_object_ref(http);
  self->network = g_object_ref(g_network_monitor_get_default());
  self->generation = gh_account_controller_get_generation(accounts);
  self->account_handler = g_signal_connect(accounts, "changed", G_CALLBACK(account_changed), self);
  self->network_handler = g_signal_connect(self->network, "network-changed",
                                            G_CALLBACK(network_changed), self);
  self->deny_handler = g_signal_connect(gh_relay_deny_policy_get_default(), "changed",
                                         G_CALLBACK(denials_changed), self);
  self->membership_handler = g_signal_connect(groups, "managed-membership-changed",
                                               G_CALLBACK(membership_changed), self);
  self->live_read_handler = g_signal_connect(groups, "managed-live-message",
                                             G_CALLBACK(live_read_message), self);
  self->refused_handler = g_signal_connect(groups, "managed-auth-refused",
                                            G_CALLBACK(auth_refused), self);
  for (guint i = 0; i < rows->len; i++)
    insert_workspace(self, g_ptr_array_index(rows, i));
  return self;
}

GhBuzzWorkspace *
gh_buzz_service_lookup_workspace(GhBuzzService *self, const gchar *input)
{
  g_autofree gchar *url = gh_buzz_http_relay_url(input, NULL);
  GhBuzzWorkspace *workspace = url ? g_hash_table_lookup(self->by_url, url) : NULL;
  return workspace ? g_object_ref(workspace) : NULL;
}

GhBuzzWorkspace *
gh_buzz_service_add_workspace(GhBuzzService *self, const gchar *input, GError **error)
{
  if (!self->store || gh_account_controller_get_state(self->accounts) != GH_ACCOUNT_STATE_ACTIVE) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        "Open this account before adding a Workspace");
    return NULL;
  }
  g_autofree gchar *url = gh_buzz_http_relay_url(input, error);
  if (!url)
    return NULL;
  GhBuzzWorkspace *existing = g_hash_table_lookup(self->by_url, url);
  if (existing)
    return g_object_ref(existing);
  GSettingsSchemaSource *source = g_settings_schema_source_get_default();
  g_autoptr(GSettingsSchema) schema = source
    ? g_settings_schema_source_lookup(source, "org.nostr.Groundhog", TRUE) : NULL;
  g_autoptr(GSettings) settings = schema ? g_settings_new_full(schema, NULL, NULL) : NULL;
  GhStoreBuzzWorkspace row = {
    .share_presence = settings && g_settings_get_boolean(settings, "buzz-share-presence-default"),
    .share_typing = settings && g_settings_get_boolean(settings, "buzz-share-typing-default"),
    .relay_url = url,
    .created_at = g_get_real_time() / G_USEC_PER_SEC,
    .sync_read_state = TRUE,
  };
  if (!gh_store_buzz_add_workspace(self->store, &row, error))
    return NULL;
  return g_object_ref(insert_workspace(self, &row));
}

gboolean
gh_buzz_service_remove_workspace(GhBuzzService *self, GhBuzzWorkspace *workspace, GError **error)
{
  guint position;
  if (!self->store || !g_ptr_array_find(self->workspaces, workspace, &position)) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Workspace is not registered");
    return FALSE;
  }
  const gchar *url = gh_buzz_workspace_get_relay_url(workspace);
  gh_buzz_workspace_suspend(workspace);
  if (!gh_store_buzz_remove_workspace(self->store, url, error))
    return FALSE;
  gh_nip29_service_drop_managed_rooms(self->groups, url);
  gh_buzz_workspace_detach(workspace);
  g_hash_table_remove(self->by_url, url);
  g_ptr_array_remove_index(self->workspaces, position);
  g_list_model_items_changed(G_LIST_MODEL(self), position, 1, 0);
  return TRUE;
}

static void
gh_buzz_service_dispose(GObject *object)
{
  GhBuzzService *self = GH_BUZZ_SERVICE(object);
  if (self->store) {
    g_clear_signal_handler(&self->account_handler, self->accounts);
    g_clear_signal_handler(&self->network_handler, self->network);
    g_clear_signal_handler(&self->deny_handler, gh_relay_deny_policy_get_default());
    g_clear_signal_handler(&self->refused_handler, self->groups);
    g_clear_signal_handler(&self->membership_handler, self->groups);
    g_clear_signal_handler(&self->live_read_handler, self->groups);
    for (guint i = 0; i < self->workspaces->len; i++)
      gh_buzz_workspace_detach(g_ptr_array_index(self->workspaces, i));
    self->store = NULL;
    self->accounts = NULL;
    self->groups = NULL;
  }
  g_clear_object(&self->network);
  g_clear_object(&self->http);
  G_OBJECT_CLASS(gh_buzz_service_parent_class)->dispose(object);
}

static void
gh_buzz_service_finalize(GObject *object)
{
  GhBuzzService *self = GH_BUZZ_SERVICE(object);
  g_hash_table_unref(self->by_url);
  g_ptr_array_unref(self->workspaces);
  G_OBJECT_CLASS(gh_buzz_service_parent_class)->finalize(object);
}

static void
gh_buzz_service_class_init(GhBuzzServiceClass *klass)
{
  G_OBJECT_CLASS(klass)->dispose = gh_buzz_service_dispose;
  G_OBJECT_CLASS(klass)->finalize = gh_buzz_service_finalize;
}

static void
gh_buzz_service_init(GhBuzzService *self)
{
  self->by_url = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
  self->workspaces = g_ptr_array_new_with_free_func(g_object_unref);
}
