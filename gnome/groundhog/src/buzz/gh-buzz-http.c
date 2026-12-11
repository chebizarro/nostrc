#include "gh-buzz-http.h"
#include "gh-buzz-admin.h"
#include <glib/gi18n.h>
#include "gh-buzz-edit.h"
#include "gh-nip29-template.h"

#include <jansson.h>
#include <nostr/nip98/nip98.h>

#include "gh-nip11.h"
#include "gh-nip29-group.h"
#include "gh-relay-deny-policy.h"

#define RESPONSE_LIMIT (64 * 1024)
#define INVITE_PREFIX "/invite/"

G_DEFINE_QUARK(gh-buzz-http-error, gh_buzz_http_error)

static gboolean
valid_code(const gchar *code)
{
  if (!code || !g_str_has_prefix(code, "v2.") || !code[3] || strlen(code) > 4096)
    return FALSE;
  for (const gchar *p = code + 3; *p; p++)
    if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-' && *p != '.')
      return FALSE;
  return TRUE;
}

static GUri *
parse_input(const gchar *input)
{
  g_autofree gchar *trimmed = input ? g_strstrip(g_strdup(input)) : NULL;
  /* Do not accept URL path normalization turning a non-root into a root. */
  g_autoptr(GUri) uri = trimmed ? g_uri_parse(trimmed, G_URI_FLAGS_ENCODED, NULL) : NULL;
  if (!uri || !g_uri_get_host(uri) || !*g_uri_get_host(uri) ||
      g_uri_get_userinfo(uri) || g_uri_get_query(uri) || g_uri_get_fragment(uri))
    return NULL;
  const gchar *authority = strstr(trimmed, "://");
  const gchar *raw_path = authority ? strchr(authority + 3, '/') : NULL;
  if (!authority || g_strcmp0(raw_path ? raw_path : "", g_uri_get_path(uri)) != 0)
    return NULL;
  return g_steal_pointer(&uri);
}

static gchar *
relay_origin(GUri *uri, GError **error)
{
  const gchar *scheme = g_uri_get_scheme(uri);
  if (g_str_equal(scheme, "https"))
    scheme = "wss";
  g_autofree gchar *origin = g_uri_join(G_URI_FLAGS_ENCODED, scheme, NULL,
                                        g_uri_get_host(uri), g_uri_get_port(uri), "", NULL, NULL);
  return gh_nip29_normalize_relay_url(origin, error);
}

gchar *
gh_buzz_http_relay_url(const gchar *input, GError **error)
{
  g_autoptr(GUri) uri = parse_input(input);
  const gchar *path = uri ? g_uri_get_path(uri) : NULL;
  if (path && (!*path || g_str_equal(path, "/") ||
      (g_str_equal(g_uri_get_scheme(uri), "https") &&
       g_str_has_prefix(path, INVITE_PREFIX) && valid_code(path + strlen(INVITE_PREFIX)))))
    return relay_origin(uri, error);
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                      "Enter a Workspace relay origin or a valid Workspace invite");
  return NULL;
}

gchar *
gh_buzz_http_invite_code(const gchar *url, const gchar *invite, GError **error)
{
  if (valid_code(invite))
    return g_strdup(invite);
  g_autoptr(GUri) uri = parse_input(invite);
  const gchar *path = uri ? g_uri_get_path(uri) : NULL;
  if (path && g_str_equal(g_uri_get_scheme(uri), "https") &&
      g_str_has_prefix(path, INVITE_PREFIX) && valid_code(path + strlen(INVITE_PREFIX))) {
    g_autofree gchar *origin = relay_origin(uri, NULL);
    if (g_strcmp0(origin, url) == 0)
      return g_strdup(path + strlen(INVITE_PREFIX));
  }
  g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                      "This invite does not match the selected Workspace");
  return NULL;
}

static gchar *
endpoint(const gchar *relay, const gchar *path, GError **error)
{
  g_autofree gchar *origin = gh_nip11_document_url(relay, error);
  if (!origin)
    return NULL;
  g_autoptr(GUri) uri = g_uri_parse(origin, G_URI_FLAGS_ENCODED, error);
  return uri ? g_uri_join(G_URI_FLAGS_ENCODED, g_uri_get_scheme(uri), NULL,
                          g_uri_get_host(uri), g_uri_get_port(uri), path, NULL, NULL) : NULL;
}

void
gh_buzz_http_policy_free(GhBuzzPolicy *policy)
{
  if (policy) {
    gh_buzz_policy_clear(policy);
    g_free(policy);
  }
}

static gchar *
json_body(GBytes *bytes)
{
  gsize size;
  const gchar *data = g_bytes_get_data(bytes, &size);
  return size && !memchr(data, 0, size) ? g_strndup(data, size) : NULL;
}

static void
policy_received(GObject *source, GAsyncResult *result, gpointer user_data)
{
  g_autoptr(GTask) task = user_data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GBytes) bytes = gh_net_http_get_finish(GH_NET_HTTP(source), result, &error);
  if (!bytes) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  g_autofree gchar *body = json_body(bytes);
  g_autoptr(GhBuzzPolicy) policy = g_new0(GhBuzzPolicy, 1);
  if (!body || !gh_buzz_wire_join_policy(body, policy)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "This Workspace's policy cannot be accepted in this client");
    return;
  }
  g_task_return_pointer(task, g_steal_pointer(&policy), (GDestroyNotify)gh_buzz_http_policy_free);
}

void
gh_buzz_http_policy_async(GhNetHttp *http, const gchar *url, guint64 generation,
                         GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(http, cancel, callback, data);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *api = endpoint(url, "/api/join-policy", &error);
  if (!api || !gh_relay_deny_policy_check(generation, url, FALSE, &error)) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  gh_net_http_get_checked_async(http, api, "application/json", RESPONSE_LIMIT, cancel,
                                policy_received, g_object_ref(task));
}

GhBuzzPolicy *
gh_buzz_http_policy_finish(GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer(G_TASK(result), error);
}

typedef struct {
  GhAccountController *accounts;
  gchar *account, *relay, *code, *version, *url, *hash;
  gchar expected_id[65];
  gchar *edit_channel, *edit_target;
  GBytes *bytes;
  guint64 generation;
  gboolean age;
  GAsyncReadyCallback received;
  gsize response_limit;
  gboolean get;
  GhBuzzWorkspace *workspace;
  guint64 epoch;
  GhBuzzJsonShape invite_shape;
  gchar *revoke_id;
  GCancellable *workspace_cancel;
  gulong workspace_cancel_id, caller_cancel_id;
  GCancellable *caller_cancel;
} Claim;

static void
claim_free(gpointer data)
{
  Claim *c = data;
  if (c->workspace_cancel_id)
    g_cancellable_disconnect(c->workspace_cancel, c->workspace_cancel_id);
  if (c->caller_cancel_id)
    g_cancellable_disconnect(c->caller_cancel, c->caller_cancel_id);
  g_clear_object(&c->workspace_cancel);
  g_clear_object(&c->caller_cancel);
  g_clear_object(&c->workspace);
  g_free(c->revoke_id);
  g_object_unref(c->accounts);
  g_free(c->account);
  g_free(c->relay);
  g_free(c->code);
  g_free(c->version);
  g_free(c->url);
  g_free(c->hash);
  g_free(c->edit_channel);
  g_free(c->edit_target);
  g_clear_pointer(&c->bytes, g_bytes_unref);
  g_free(c);
}

static gboolean
claim_current(GTask *task)
{
  Claim *c = g_task_get_task_data(task);
  if (g_task_return_error_if_cancelled(task))
    return FALSE;
  if (gh_account_controller_get_generation(c->accounts) != c->generation ||
      gh_account_controller_get_state(c->accounts) != GH_ACCOUNT_STATE_ACTIVE) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_CANCELLED, "The account changed");
    return FALSE;
  }
  if (c->workspace) {
    GhBuzzCommunityContext ctx;
    if (!gh_buzz_workspace_community_context(c->workspace, &ctx) || ctx.epoch != c->epoch ||
        !gh_buzz_admin_can_manage_workspace(c->workspace)) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "%s",
                              _("You can’t manage invites in this workspace"));
      return FALSE;
    }
  }
  g_autoptr(GError) error = NULL;
  if (!gh_relay_deny_policy_check(c->generation, c->relay, FALSE, &error)) {
    g_task_return_error(task, g_steal_pointer(&error));
    return FALSE;
  }
  return TRUE;
}

static void
post_error(GTask *task, GhNetHttpResponse *response, const gchar *body)
{
  json_t *root = body ? json_loads(body, JSON_REJECT_DUPLICATES, NULL) : NULL;
  const gchar *code = json_string_value(json_object_get(root, "error"));
  GhBuzzHttpError refusal = GH_BUZZ_HTTP_ERROR_REFUSED;
  if (response->status == 429)
    refusal = GH_BUZZ_HTTP_ERROR_RATE_LIMITED;
  else if (g_strcmp0(code, "join_policy_not_configured") == 0 ||
           g_strcmp0(code, "join_policy_not_accepted") == 0)
    refusal = GH_BUZZ_HTTP_ERROR_POLICY_CHANGED;
  else if (g_strcmp0(code, "invite_expired") == 0)
    refusal = GH_BUZZ_HTTP_ERROR_INVITE_EXPIRED;
  else if (g_strcmp0(code, "invite_exhausted") == 0)
    refusal = GH_BUZZ_HTTP_ERROR_INVITE_EXHAUSTED;
  else if (g_strcmp0(code, "invite_restricted") == 0 || g_strcmp0(code, "invite_owner_mismatch") == 0)
    refusal = GH_BUZZ_HTTP_ERROR_INVITE_RESTRICTED;
  g_task_return_new_error(task, GH_BUZZ_HTTP_ERROR, refusal, "The Workspace did not accept the invite request");
  json_decref(root);
}

static void
claim_received(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNetHttpResponse) response =
    gh_net_http_post_json_finish(GH_NET_HTTP(source), result, &error);
  if (!claim_current(task))
    return;
  if (!response) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  g_autofree gchar *body = json_body(response->body);
  if (response->status >= 200 && response->status < 300 && body &&
      gh_buzz_wire_claim_result(body, NULL))
    g_task_return_boolean(task, TRUE);
  else
    post_error(task, response, body);
}

static void
post_signed(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  Claim *c = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autofree gchar *wire = gh_account_controller_sign_finish(result, &error);
  if (!claim_current(task))
    return;
  if (!wire) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  NostrEvent *event = nostr_event_new();
  NostrNip98ValidateOptions validation = { .expected_payload_hash = c->hash };
  gchar id[65] = {0};
  gchar *header = NULL;
  if (nostr_event_deserialize_signed(event, wire, NULL) == NOSTR_EVENT_VALIDATION_OK &&
      g_strcmp0(nostr_event_get_pubkey(event), c->account) == 0 &&
      nostr_event_compute_id(event, id) == NOSTR_EVENT_VALIDATION_OK &&
      g_str_equal(id, c->expected_id) &&
      nostr_nip98_validate_auth_event(event, c->url, c->get ? "GET" : "POST", &validation) == NOSTR_NIP98_OK)
    header = nostr_nip98_create_auth_header(event);
  nostr_event_free(event);
  if (!header) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "The signer did not authorize this Workspace request");
    return;
  }
  if (c->get)
    gh_net_http_get_json_authorized_async(g_task_get_source_object(task), c->url, header,
      c->response_limit, g_task_get_cancellable(task), c->received, g_object_ref(task));
  else
    gh_net_http_post_json_async(g_task_get_source_object(task), c->url, c->bytes, header,
      c->response_limit, g_task_get_cancellable(task), c->received, g_object_ref(task));
  free(header);
}

static void
sign_request(GTask *task, const gchar *path, const gchar *query, gchar *body)
{
  g_autofree gchar *owned_body = body;
  Claim *c = g_task_get_task_data(task);
  if (!claim_current(task))
    return;
  g_autoptr(GError) error = NULL;
  c->url = endpoint(c->relay, path, &error);
  if (!c->url) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  if (query) {
    gchar *url = g_strconcat(c->url, "?", query, NULL);
    g_free(c->url);
    c->url = url;
  }
  if (!c->get) {
    if (!body) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid Workspace request");
      return;
    }
    c->bytes = g_bytes_new_take(g_steal_pointer(&owned_body), strlen(body));
    c->hash = g_compute_checksum_for_bytes(G_CHECKSUM_SHA256, c->bytes);
  }
  NostrEvent *event = nostr_nip98_create_auth_event(c->url, c->get ? "GET" : "POST", c->hash);
  gchar *wire = NULL;
  if (event) {
    nostr_event_set_pubkey(event, c->account);
    /* Distinct event IDs even on an explicit retry in the same second. */
    g_autofree gchar *nonce = g_uuid_string_random();
    nostr_tags_append(nostr_event_get_tags(event), nostr_tag_new("nonce", nonce, NULL));
    if (nostr_event_compute_id(event, c->expected_id) == NOSTR_EVENT_VALIDATION_OK)
      wire = nostr_event_serialize_compact(event);
    nostr_event_free(event);
  }
  if (!wire) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_FAILED,
                            "Could not prepare the Workspace request signature");
    return;
  }
  gh_account_controller_sign_with_cancellable_async(c->accounts, wire,
    g_task_get_cancellable(task), post_signed, g_object_ref(task));
  free(wire);
}

static void
invite_row_free(gpointer data)
{
  GhBuzzInviteRow *row = data;
  g_free(row->id);
  g_free(row);
}

void
gh_buzz_invites_free(GhBuzzInvites *invites)
{
  if (!invites)
    return;
  g_free(invites->link);
  g_clear_pointer(&invites->rows, g_ptr_array_unref);
  g_free(invites->next_before);
  g_free(invites);
}

static gboolean
valid_invite_cursor(const gchar *cursor)
{
  if (!cursor)
    return TRUE;
  const gchar *p = cursor + (*cursor == '-');
  gsize digits = strspn(p, "0123456789");
  return digits > 0 && digits <= 19 && p[digits] == '_' && g_uuid_string_is_valid(p + digits + 1);
}

/* A v2 mint emits 32 bytes in canonical unpadded base64url. The final
 * sextet carries only four bits of data, so its bottom two bits are zero. */
static gboolean
valid_minted_code(const gchar *code)
{
  return code && g_str_has_prefix(code, "v2.") && strlen(code) == 46 &&
    strspn(code + 3, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_") == 43 &&
    strchr("AEIMQUYcgkosw048", code[45]);
}

static void
invites_received(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  Claim *c = g_task_get_task_data(task);
  g_autoptr(GhNetHttpResponse) response = c->get ?
    gh_net_http_get_json_authorized_finish(GH_NET_HTTP(source), result, NULL) :
    gh_net_http_post_json_finish(GH_NET_HTTP(source), result, NULL);
  if (!claim_current(task))
    return;
  if (response && (response->status == 401 || response->status == 403)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "%s",
                            _("You can’t manage invites in this workspace"));
    return;
  }
  if (response && response->status == 429) {
    g_task_return_new_error(task, GH_BUZZ_HTTP_ERROR, GH_BUZZ_HTTP_ERROR_RATE_LIMITED, "%s",
                            _("The relay is limiting invite requests"));
    return;
  }
  if (response && response->status >= 200 && response->status < 300) {
    g_autofree gchar *body = json_body(response->body);
    if (body && gh_buzz_wire_json_shape(c->invite_shape, body)) {
      json_auto_t *root = json_loads(body, JSON_REJECT_DUPLICATES, NULL);
      g_autoptr(GhBuzzInvites) invites = g_new0(GhBuzzInvites, 1);
      if (c->invite_shape == GH_BUZZ_JSON_INVITE_MINT) {
        const gchar *code = json_string_value(json_object_get(root, "code"));
        const gchar *url = json_string_value(json_object_get(root, "url"));
        if (!valid_minted_code(code))
          goto unconfirmed;
        g_autofree gchar *path = g_strconcat("/invite/", code, NULL);
        g_autofree gchar *expected = endpoint(c->relay, path, NULL);
        if (!expected || g_strcmp0(url, expected) != 0)
          goto unconfirmed;
        invites->link = g_steal_pointer(&expected);
      } else if (c->invite_shape == GH_BUZZ_JSON_INVITE_LIST) {
        const gchar *cursor = json_string_value(json_object_get(root, "next_before"));
        json_t *list = json_object_get(root, "invites");
        if (!valid_invite_cursor(cursor) || json_array_size(list) > 50)
          goto unconfirmed;
        invites->next_before = g_strdup(cursor);
        invites->rows = g_ptr_array_new_with_free_func(invite_row_free);
        size_t i;
        json_t *item;
        json_array_foreach(list, i, item) {
          GhBuzzInviteRow *row = g_new0(GhBuzzInviteRow, 1);
          row->id = g_strdup(json_string_value(json_object_get(item, "id")));
          row->created_at = json_integer_value(json_object_get(item, "created_at"));
          row->expires_at = json_integer_value(json_object_get(item, "expires_at"));
          row->max_uses = json_integer_value(json_object_get(item, "max_uses"));
          row->use_count = json_integer_value(json_object_get(item, "use_count"));
          row->revoked = !json_is_null(json_object_get(item, "revoked_at"));
          g_ptr_array_add(invites->rows, row);
        }
      } else if (g_strcmp0(c->revoke_id, json_string_value(json_object_get(root, "id"))) != 0) {
        goto unconfirmed;
      }
      g_task_return_pointer(task, g_steal_pointer(&invites), (GDestroyNotify)gh_buzz_invites_free);
      return;
    }
  }
unconfirmed:
  /* A malformed response, including a success response, may contain a code. */
  g_task_return_new_error(task, GH_BUZZ_HTTP_ERROR, GH_BUZZ_HTTP_ERROR_REFUSED, "%s",
                          _("The relay did not confirm the invite request"));
}

static void
invite_cancel_forward(GCancellable *source, gpointer data)
{
  (void)source;
  g_cancellable_cancel(data);
}

static void
invite_request(GhBuzzWorkspace *workspace, GhBuzzJsonShape shape, gchar *body, const gchar *selector,
               GCancellable *caller, GAsyncReadyCallback callback, gpointer data)
{
  g_autofree gchar *payload = body;
  GhBuzzCommunityContext ctx;
  gboolean allowed = gh_buzz_workspace_community_context(workspace, &ctx) &&
    gh_buzz_admin_can_manage_workspace(workspace);
  g_autoptr(GCancellable) cancel = g_cancellable_new();
  g_autoptr(GTask) task = g_task_new(allowed ? ctx.http : NULL, cancel, callback, data);
  if (!allowed) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "%s",
                            _("You can’t manage invites in this workspace"));
    return;
  }
  gboolean list = shape == GH_BUZZ_JSON_INVITE_LIST;
  gboolean revoke = shape == GH_BUZZ_JSON_INVITE_REVOKE;
  if ((!list && !payload) || (list && !valid_invite_cursor(selector))) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "%s", _("Invalid invite request"));
    return;
  }
  Claim *c = g_new0(Claim, 1);
  c->accounts = g_object_ref(ctx.accounts);
  c->workspace = g_object_ref(workspace);
  c->generation = ctx.generation;
  c->epoch = ctx.epoch;
  c->account = g_strdup(gh_buzz_workspace_get_account(workspace));
  c->relay = g_strdup(gh_buzz_workspace_get_relay_url(workspace));
  c->get = list;
  c->invite_shape = shape;
  c->revoke_id = revoke ? g_strdup(selector) : NULL;
  c->received = invites_received;
  c->response_limit = list ? 64 * 1024 : 4096;
  c->workspace_cancel = g_object_ref(ctx.cancel);
  c->workspace_cancel_id = g_cancellable_connect(ctx.cancel, G_CALLBACK(invite_cancel_forward),
                                                 g_object_ref(cancel), g_object_unref);
  if (caller) {
    c->caller_cancel = g_object_ref(caller);
    c->caller_cancel_id = g_cancellable_connect(caller, G_CALLBACK(invite_cancel_forward),
                                                g_object_ref(cancel), g_object_unref);
  }
  g_task_set_task_data(task, c, claim_free);
  g_autofree gchar *query = list && selector ? g_strconcat("before=", selector, NULL) : NULL;
  sign_request(task, revoke ? "/api/invites/revoke" : "/api/invites", query, g_steal_pointer(&payload));
}

void
gh_buzz_http_invite_mint_async(GhBuzzWorkspace *workspace, guint ttl, guint max_uses,
    gboolean never, gboolean confirmed, GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  gchar *body = NULL;
  if (max_uses <= 10000 && (never ? confirmed && !ttl : !confirmed && ttl >= 60 && ttl <= 2592000)) {
    json_auto_t *obj = never ? json_pack("{s:b,s:b}", "never_expires", 1, "confirm_never_expires", 1) :
                              json_pack("{s:i}", "ttl_secs", (int)ttl);
    if (max_uses)
      json_object_set_new(obj, "max_uses", json_integer(max_uses));
    body = json_dumps(obj, JSON_COMPACT);
  }
  invite_request(workspace, GH_BUZZ_JSON_INVITE_MINT, body, NULL, cancel, callback, data);
}

void
gh_buzz_http_invite_list_async(GhBuzzWorkspace *workspace, const gchar *before,
    GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  invite_request(workspace, GH_BUZZ_JSON_INVITE_LIST, NULL, before, cancel, callback, data);
}

void
gh_buzz_http_invite_revoke_async(GhBuzzWorkspace *workspace, const gchar *id,
    GCancellable *cancel, GAsyncReadyCallback callback, gpointer data)
{
  json_auto_t *obj = id && g_uuid_string_is_valid(id) ? json_pack("{s:s}", "id", id) : NULL;
  invite_request(workspace, GH_BUZZ_JSON_INVITE_REVOKE, obj ? json_dumps(obj, JSON_COMPACT) : NULL,
                 id, cancel, callback, data);
}

GhBuzzInvites *
gh_buzz_http_invites_finish(GAsyncResult *result, GError **error)
{
  g_autoptr(GhBuzzInvites) invites = g_task_propagate_pointer(G_TASK(result), error);
  if (!invites)
    return NULL;
  Claim *c = g_task_get_task_data(G_TASK(result));
  GhBuzzCommunityContext ctx;
  if (!gh_buzz_admin_can_manage_workspace(c->workspace) ||
      !gh_buzz_workspace_community_context(c->workspace, &ctx) || ctx.epoch != c->epoch) {
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                        _("You can’t manage invites in this workspace"));
    return NULL;
  }
  return g_steal_pointer(&invites);
}

static void
sign_post(GTask *task, const gchar *path, gchar *body)
{
  sign_request(task, path, NULL, body);
}

static void
sign_claim(GTask *task, const gchar *receipt)
{
  Claim *c = g_task_get_task_data(task);
  c->received = claim_received;
  c->response_limit = RESPONSE_LIMIT;
  sign_post(task, "/api/invites/claim", gh_buzz_wire_claim(c->code, receipt));
}

static void
receipt_received(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNetHttpResponse) response =
    gh_net_http_post_json_finish(GH_NET_HTTP(source), result, &error);
  if (!claim_current(task))
    return;
  if (!response) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  g_autofree gchar *body = json_body(response->body);
  g_autofree gchar *receipt = body ? gh_buzz_wire_policy_receipt(body) : NULL;
  if (response->status >= 200 && response->status < 300 && receipt)
    sign_claim(task, receipt);
  else
    post_error(task, response, body);
}

static void
claim_policy_received(GObject *source, GAsyncResult *result, gpointer data)
{
  (void)source;
  g_autoptr(GTask) task = data;
  Claim *c = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhBuzzPolicy) policy = gh_buzz_http_policy_finish(result, &error);
  if (!claim_current(task))
    return;
  if (!policy) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  if (g_strcmp0(policy->version, c->version) != 0 || (policy->age_required && !c->age)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                            "Review and accept the Workspace policy first");
    return;
  }
  if (!policy->version) {
    sign_claim(task, NULL);
    return;
  }
  g_autofree gchar *url = endpoint(c->relay, "/api/invites/accept-policy", &error);
  if (!url) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  g_autofree gchar *body = gh_buzz_wire_accept_policy(c->code, c->version, c->age);
  if (!body) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid policy acceptance");
    return;
  }
  g_autoptr(GBytes) bytes = g_bytes_new(body, strlen(body));
  gh_net_http_post_json_async(g_task_get_source_object(task), url, bytes, NULL, RESPONSE_LIMIT,
                              g_task_get_cancellable(task), receipt_received,
                              g_object_ref(task));
}

void
gh_buzz_http_claim_async(GhNetHttp *http, GhAccountController *accounts, const gchar *account,
                       guint64 generation, const gchar *url, const gchar *code,
                       const gchar *version, gboolean age, GCancellable *cancel,
                       GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(http, cancel, callback, data);
  Claim *c = g_new0(Claim, 1);
  c->accounts = g_object_ref(accounts);
  c->account = g_strdup(account);
  c->generation = generation;
  c->relay = g_strdup(url);
  c->code = g_strdup(code);
  c->version = g_strdup(version);
  c->age = age;
  g_task_set_task_data(task, c, claim_free);
  if (claim_current(task))
    gh_buzz_http_policy_async(http, url, generation, cancel, claim_policy_received,
                              g_object_ref(task));
}

gboolean
gh_buzz_http_claim_finish(GAsyncResult *result, GError **error)
{
  return g_task_propagate_boolean(G_TASK(result), error);
}

static void
presence_received(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNetHttpResponse) response =
    gh_net_http_post_json_finish(GH_NET_HTTP(source), result, &error);
  if (!claim_current(task))
    return;
  if (!response) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  g_autofree gchar *body = json_body(response->body);
  json_auto_t *root = response->status == 200 && body
    ? json_loads(body, JSON_REJECT_DUPLICATES, NULL) : NULL;
  if (!json_is_array(root) || json_array_size(root) > GH_BUZZ_PRESENCE_BATCH) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "Invalid Workspace presence response");
    return;
  }
  g_autoptr(GPtrArray) rows = g_ptr_array_new_with_free_func(free);
  for (gsize i = 0; i < json_array_size(root); i++) {
    gchar *wire = json_dumps(json_array_get(root, i), JSON_COMPACT);
    if (!wire) {
      g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                              "Invalid Workspace presence row");
      return;
    }
    g_ptr_array_add(rows, wire);
  }
  g_task_return_pointer(task, g_steal_pointer(&rows), (GDestroyNotify)g_ptr_array_unref);
}

void
gh_buzz_http_presence_async(GhNetHttp *http, GhAccountController *accounts,
                           const gchar *account, guint64 generation, const gchar *relay,
                           const gchar *const *authors, guint n, GCancellable *cancel,
                           GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(http, cancel, callback, data);
  if (!n || n > GH_BUZZ_PRESENCE_BATCH) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                            "Invalid Workspace presence batch");
    return;
  }
  Claim *c = g_new0(Claim, 1);
  c->accounts = g_object_ref(accounts);
  c->account = g_strdup(account);
  c->generation = generation;
  c->relay = g_strdup(relay);
  c->received = presence_received;
  c->response_limit = 128 * 1024;
  g_task_set_task_data(task, c, claim_free);
  json_auto_t *filters = json_pack("[{s:[i],s:[],s:i}]", "kinds", GH_BUZZ_KIND_PRESENCE_SNAPSHOT,
                                   "authors", "limit", (int)n);
  json_t *filter = json_array_get(filters, 0);
  for (guint i = 0; i < n; i++)
    json_array_append_new(json_object_get(filter, "authors"), json_string(authors[i]));
  gchar *wire = json_dumps(filters, JSON_COMPACT);
  sign_post(task, "/query", g_strdup(wire));
  free(wire);
}

GPtrArray *
gh_buzz_http_presence_finish(GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer(G_TASK(result), error);
}

void
gh_buzz_edit_head_free(GhBuzzEditHead *head)
{
  if (!head)
    return;
  free(head->original);
  free(head->edit);
  g_free(head);
}

static void
edit_head_received(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNetHttpResponse) response = gh_net_http_post_json_finish(GH_NET_HTTP(source), result, &error);
  if (!claim_current(task))
    return;
  if (!response) {
    g_task_return_error(task, g_steal_pointer(&error));
    return;
  }
  Claim *c = g_task_get_task_data(task);
  g_autofree gchar *body = json_body(response->body);
  json_auto_t *root = response->status == 200 && body ? json_loads(body, JSON_REJECT_DUPLICATES, NULL) : NULL;
  g_autoptr(GhBuzzEditHead) head = g_new0(GhBuzzEditHead, 1);
  json_t *original = json_object_get(root, "original"), *edit = json_object_get(root, "edit");
  head->original = json_dumps(original, JSON_COMPACT);
  if (json_is_object(edit))
    head->edit = json_dumps(edit, JSON_COMPACT);
  NostrEvent *target = nostr_event_new(), *replacement = nostr_event_new();
  GhBuzzEdit decoded;
  gchar target_id[65];
  gboolean valid = json_is_integer(json_object_get(root, "effective_edit")) &&
    json_integer_value(json_object_get(root, "effective_edit")) == 1 && head->original &&
    nostr_event_deserialize_signed(target, head->original, NULL) == NOSTR_EVENT_VALIDATION_OK &&
    nostr_event_compute_id(target, target_id) == NOSTR_EVENT_VALIDATION_OK &&
    g_strcmp0(target_id, c->edit_target) == 0 &&
    gh_buzz_edit_governs(nostr_event_get_kind(target)) &&
    gh_buzz_edit_channel_matches(target, c->edit_channel, FALSE) &&
    (json_is_null(edit) || (head->edit &&
      nostr_event_deserialize_signed(replacement, head->edit, NULL) == NOSTR_EVENT_VALIDATION_OK &&
      gh_buzz_wire_edit(replacement, &decoded) && g_strcmp0(decoded.channel, c->edit_channel) == 0 &&
      g_strcmp0(decoded.target, c->edit_target) == 0));
  nostr_event_free(target);
  nostr_event_free(replacement);
  if (valid)
    g_task_return_pointer(task, g_steal_pointer(&head), (GDestroyNotify)gh_buzz_edit_head_free);
  else
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "Workspace did not return a verified effective edit");
}

void
gh_buzz_http_edit_head_async(GhNetHttp *http, GhAccountController *accounts, const gchar *account,
                            guint64 generation, const gchar *relay, const gchar *channel,
                            const gchar *target, GCancellable *cancel, GAsyncReadyCallback callback,
                            gpointer data)
{
  g_autoptr(GTask) task = g_task_new(http, cancel, callback, data);
  if (!channel || !g_uuid_string_is_valid(channel) || !gh_nip29_is_hex64(target)) {
    g_task_return_new_error(task, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid edit target");
    return;
  }
  Claim *c = g_new0(Claim, 1);
  c->accounts = g_object_ref(accounts);
  c->account = g_strdup(account);
  c->generation = generation;
  c->relay = g_strdup(relay);
  c->edit_channel = g_strdup(channel);
  c->edit_target = g_strdup(target);
  c->received = edit_head_received;
  c->response_limit = GH_NET_HTTP_MAX_JSON_POST;
  g_task_set_task_data(task, c, claim_free);
  json_auto_t *filter = json_pack("[{s:[i,i,i,i,i],s:[s],s:[s],s:i,s:s}]",
    "kinds", 9, GH_BUZZ_KIND_RICH, GH_BUZZ_KIND_DIFF, GH_BUZZ_KIND_FORUM_POST,
    GH_BUZZ_KIND_FORUM_COMMENT, "ids", target, "#h", channel,
    "effective_edit", 1, "consistency", "strong");
  gchar *wire = json_dumps(filter, JSON_COMPACT);
  sign_post(task, "/query", g_strdup(wire));
  free(wire);
}

GhBuzzEditHead *
gh_buzz_http_edit_head_finish(GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer(G_TASK(result), error);
}

static void
read_state_received(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  Claim *c = g_task_get_task_data(task);
  g_autoptr(GError) error = NULL;
  g_autoptr(GhNetHttpResponse) response = c->get
    ? gh_net_http_get_json_authorized_finish(GH_NET_HTTP(source), result, &error)
    : gh_net_http_post_json_finish(GH_NET_HTTP(source), result, &error);
  if (!claim_current(task))
    return;
  if (response)
    g_task_return_pointer(task, g_steal_pointer(&response), (GDestroyNotify)gh_net_http_response_free);
  else
    g_task_return_error(task, g_steal_pointer(&error));
}

void
gh_buzz_http_read_state_async(GhNetHttp *http, GhAccountController *accounts,
                             const gchar *account, guint64 generation, const gchar *relay,
                             const gchar *query, const gchar *body, GCancellable *cancel,
                             GAsyncReadyCallback callback, gpointer data)
{
  g_autoptr(GTask) task = g_task_new(http, cancel, callback, data);
  Claim *c = g_new0(Claim, 1);
  c->accounts = g_object_ref(accounts);
  c->account = g_strdup(account);
  c->generation = generation;
  c->relay = g_strdup(relay);
  c->get = query != NULL;
  c->received = read_state_received;
  c->response_limit = 1024 * 1024;
  g_task_set_task_data(task, c, claim_free);
  sign_request(task, c->get ? "/buzz/v1/me/sidebar" : "/buzz/v1/me/read-state", query, g_strdup(body));
}

GhNetHttpResponse *
gh_buzz_http_read_state_finish(GAsyncResult *result, GError **error)
{
  return g_task_propagate_pointer(G_TASK(result), error);
}
