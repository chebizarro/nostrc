#include "gh-nip11.h"
#include "gh-net-session.h"

#include <json-glib/json-glib.h>
#include <string.h>

G_DEFINE_QUARK(gh-nip11-error-quark, gh_nip11_error)

/* GhNetHttp's own rule: plain http only to a loopback address. */
static gboolean
loopback_host(const gchar *host)
{
  g_autoptr(GInetAddress) address = g_inet_address_new_from_string(host);
  return address && g_inet_address_get_is_loopback(address);
}

gchar *
gh_nip11_document_url(const gchar *relay_url, GError **error)
{
  g_autoptr(GUri) uri = relay_url ? g_uri_parse(relay_url, G_URI_FLAGS_ENCODED, NULL) : NULL;
  const gchar *scheme = uri ? g_uri_get_scheme(uri) : NULL;
  const gchar *host = uri ? g_uri_get_host(uri) : NULL;
  gboolean secure = g_strcmp0(scheme, "wss") == 0;
  if (!uri || (!secure && g_strcmp0(scheme, "ws") != 0) || !host || !*host ||
      g_uri_get_userinfo(uri)) {
    g_set_error_literal(error, GH_NIP11_ERROR, GH_NIP11_ERROR_INVALID_URL,
                        "Not a relay address with a host");
    return NULL;
  }
  /* An onion service is authenticated by its address (GhNetHttp fetches it
   * only in Tor mode). */
  if (!secure && !loopback_host(host) && !gh_net_host_is_onion(host)) {
    g_set_error_literal(error, GH_NIP11_ERROR, GH_NIP11_ERROR_PLAINTEXT,
                        "The relay does not use TLS, so its information is not fetched");
    return NULL;
  }
  const gchar *path = g_uri_get_path(uri);
  return g_uri_join(G_URI_FLAGS_ENCODED, secure ? "https" : "http", NULL, host,
                    g_uri_get_port(uri), path && *path ? path : "/",
                    g_uri_get_query(uri), NULL);
}

static gboolean
hex_key(const gchar *value)
{
  if (!value || strlen(value) != 64)
    return FALSE;
  for (const gchar *p = value; *p; p++)
    if (!g_ascii_isxdigit(*p))
      return FALSE;
  return TRUE;
}

struct _GhNip11Document {
  gchar *self, *name, *software, *icon;
  GArray *nips;
  gchar **extensions;
  gboolean auth_required, restricted_writes, federated_identity, requires_nip_fi;
  guint max_limit;
  GhNip11BuzzV1 buzz_v1;
};

void
gh_nip11_document_free(GhNip11Document *document)
{
  if (!document)
    return;
  g_free(document->self);
  g_free(document->name);
  g_free(document->software);
  g_free(document->icon);
  g_array_unref(document->nips);
  g_strfreev(document->extensions);
  g_free((gpointer)document->buzz_v1.base_path);
  g_free((gpointer)document->buzz_v1.eligible_kinds);
  g_free(document);
}

static JsonNode *
member(JsonObject *object, const gchar *key)
{
  return object ? json_object_get_member(object, key) : NULL;
}

static GType
value_type(JsonNode *node)
{
  return node && JSON_NODE_HOLDS_VALUE(node) ? json_node_get_value_type(node) : G_TYPE_INVALID;
}

static const gchar *
string_value(JsonNode *node)
{
  return value_type(node) == G_TYPE_STRING ? json_node_get_string(node) : NULL;
}

static gboolean
uint_value(JsonNode *node, guint *out)
{
  if (value_type(node) != G_TYPE_INT64)
    return FALSE;
  gint64 value = json_node_get_int(node);
  if (value < 0 || value > G_MAXUINT)
    return FALSE;
  *out = (guint)value;
  return TRUE;
}

static gboolean
boolean_value(JsonNode *node)
{
  return value_type(node) == G_TYPE_BOOLEAN && json_node_get_boolean(node);
}

static JsonObject *
object_value(JsonNode *node)
{
  return node && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static JsonArray *
array_value(JsonNode *node)
{
  return node && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

static GArray *
uint_array(JsonArray *array, gboolean strict)
{
  GArray *values = g_array_new(FALSE, FALSE, sizeof(guint));
  for (guint i = 0; array && i < json_array_get_length(array); i++) {
    guint value;
    if (uint_value(json_array_get_element(array, i), &value))
      g_array_append_val(values, value);
    else if (strict) {
      g_array_unref(values);
      return NULL;
    }
  }
  return values;
}

static void
parse_buzz_v1(JsonObject *object, GhNip11BuzzV1 *out)
{
  GhNip11BuzzV1 v = { 0 };
  const gchar *path = string_value(member(object, "base_path"));
  JsonArray *kinds = array_value(member(object, "eligible_kinds"));
  if (!object || json_object_get_size(object) != 6 || !path || !*path || !kinds ||
      !uint_value(member(object, "version"), &v.version) || v.version != 1 ||
      !uint_value(member(object, "retention_seconds"), &v.retention_seconds) ||
      !uint_value(member(object, "max_channels"), &v.max_channels) ||
      !uint_value(member(object, "max_intents"), &v.max_intents))
    return;
  g_autoptr(GArray) eligible = uint_array(kinds, TRUE);
  if (!eligible || !eligible->len)
    return;
  v.base_path = g_strdup(path);
  v.n_eligible_kinds = eligible->len;
  v.eligible_kinds = (guint *)g_array_free(g_steal_pointer(&eligible), FALSE);
  *out = v;
}

GhNip11Document *
gh_nip11_parse_document(const gchar *document, gssize length, GError **error)
{
  g_autoptr(JsonParser) parser = json_parser_new();
  g_autoptr(GError) parse_error = NULL;
  if (!document || !json_parser_load_from_data(parser, document, length, &parse_error) ||
      !JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser))) {
    g_set_error(error, GH_NIP11_ERROR, GH_NIP11_ERROR_MALFORMED,
                "The relay information document is not a JSON object%s%s",
                parse_error ? ": " : "", parse_error ? parse_error->message : "");
    return NULL;
  }
  JsonObject *object = json_node_get_object(json_parser_get_root(parser));
  /* "self" only: "pubkey" is the administrator's contact key (NIP-11), and
   * pinning it would let that person speak for every group on the relay
   * while the relay's real 39000-39003 were held as foreign (W15 review
   * non-blocking #4). Without "self" the relay key is unavailable. */
  const gchar *value = string_value(member(object, "self"));
  GhNip11Document *doc = g_new0(GhNip11Document, 1);
  doc->self = hex_key(value) ? g_ascii_strdown(value, -1) : NULL;
  doc->name = g_strdup(string_value(member(object, "name")));
  doc->software = g_strdup(string_value(member(object, "software")));
  doc->icon = g_strdup(string_value(member(object, "icon")));
  doc->nips = uint_array(array_value(member(object, "supported_nips")), FALSE);
  JsonArray *extensions = array_value(member(object, "supported_extensions"));
  g_autoptr(GPtrArray) strings = g_ptr_array_new_with_free_func(g_free);
  for (guint i = 0; extensions && i < json_array_get_length(extensions); i++) {
    const gchar *extension = string_value(json_array_get_element(extensions, i));
    if (extension && *extension)
      g_ptr_array_add(strings, g_strdup(extension));
  }
  g_ptr_array_add(strings, NULL);
  doc->extensions = (gchar **)g_ptr_array_free(g_steal_pointer(&strings), FALSE);
  JsonObject *limitation = object_value(member(object, "limitation"));
  doc->auth_required = boolean_value(member(limitation, "auth_required"));
  doc->restricted_writes = boolean_value(member(limitation, "restricted_writes"));
  uint_value(member(limitation, "max_limit"), &doc->max_limit);
  doc->federated_identity = object_value(member(object, "federated_identity")) != NULL;
  JsonNode *required = member(object, "requires_nip_fi");
  /* Unknown requirement types cannot safely be read as optional. */
  doc->requires_nip_fi = required &&
    (value_type(required) != G_TYPE_BOOLEAN || boolean_value(required));
  parse_buzz_v1(object_value(member(object, "buzz_v1")), &doc->buzz_v1);
  return doc;
}

const gchar *gh_nip11_document_get_self(const GhNip11Document *doc) { return doc->self; }
const gchar *gh_nip11_document_get_name(const GhNip11Document *doc) { return doc->name; }
const gchar *gh_nip11_document_get_software(const GhNip11Document *doc) { return doc->software; }
const gchar *gh_nip11_document_get_icon(const GhNip11Document *doc) { return doc->icon; }
const gchar * const *
gh_nip11_document_get_supported_extensions(const GhNip11Document *doc)
{
  return (const gchar * const *)doc->extensions;
}

const guint *
gh_nip11_document_get_supported_nips(const GhNip11Document *doc, gsize *length)
{
  if (length)
    *length = doc->nips->len;
  return (const guint *)doc->nips->data;
}

gboolean gh_nip11_document_get_auth_required(const GhNip11Document *doc) { return doc->auth_required; }
gboolean gh_nip11_document_get_restricted_writes(const GhNip11Document *doc) { return doc->restricted_writes; }
guint gh_nip11_document_get_max_limit(const GhNip11Document *doc) { return doc->max_limit; }
gboolean gh_nip11_document_has_federated_identity(const GhNip11Document *doc) { return doc->federated_identity; }
gboolean gh_nip11_document_get_requires_nip_fi(const GhNip11Document *doc) { return doc->requires_nip_fi; }
const GhNip11BuzzV1 *
gh_nip11_document_get_buzz_v1(const GhNip11Document *doc)
{
  return doc->buzz_v1.base_path ? &doc->buzz_v1 : NULL;
}

gchar *
gh_nip11_parse_relay_key(const gchar *document, gssize length, GError **error)
{
  g_autoptr(GhNip11Document) doc = gh_nip11_parse_document(document, length, error);
  if (!doc)
    return NULL;
  if (doc->self)
    return g_steal_pointer(&doc->self);
  g_set_error_literal(error, GH_NIP11_ERROR, GH_NIP11_ERROR_NO_KEY,
                      "The relay does not publish its key (NIP-11 self)");
  return NULL;
}

/* ---- Fetch ---------------------------------------------------------------------- */

static void
on_document(GObject *source, GAsyncResult *result, gpointer data)
{
  g_autoptr(GTask) task = data;
  GError *error = NULL;
  g_autoptr(GBytes) body = gh_net_http_get_finish(GH_NET_HTTP(source), result, &error);
  if (!body) {
    g_task_return_error(task, error);
    return;
  }
  gsize length = 0;
  const gchar *document = g_bytes_get_data(body, &length);
  if (g_task_get_source_tag(task) == gh_nip11_fetch_document_async) {
    GhNip11Document *doc = gh_nip11_parse_document(length ? document : "", length, &error);
    if (doc)
      g_task_return_pointer(task, doc, (GDestroyNotify)gh_nip11_document_free);
  } else {
    /* The key fetch keeps the whole document; only one with a key succeeds. */
    GhNip11Document *doc = gh_nip11_parse_document(length ? document : "", length, &error);
    if (doc && !doc->self) {
      gh_nip11_document_free(g_steal_pointer(&doc));
      g_set_error_literal(&error, GH_NIP11_ERROR, GH_NIP11_ERROR_NO_KEY,
                          "The relay does not publish its key (NIP-11 self)");
    }
    if (doc)
      g_task_return_pointer(task, doc, (GDestroyNotify)gh_nip11_document_free);
  }
  if (error)
    g_task_return_error(task, error);
}

static void
fetch_async(GhNetHttp *http, const gchar *relay_url, gboolean full,
            GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
  g_return_if_fail(GH_IS_NET_HTTP(http));
  g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
  g_task_set_source_tag(task, full ? (gpointer)gh_nip11_fetch_document_async
                                   : (gpointer)gh_nip11_fetch_relay_key_async);
  GError *error = NULL;
  g_autofree gchar *url = gh_nip11_document_url(relay_url, &error);
  if (!url) {
    g_task_return_error(task, error);
    return;
  }
  if (full)
    gh_net_http_get_checked_async(http, url, "application/nostr+json", GH_NIP11_MAX_RESPONSE,
                                  cancellable, on_document, g_steal_pointer(&task));
  else
    gh_net_http_get_accept_async(http, url, "application/nostr+json", GH_NIP11_MAX_RESPONSE,
                                 cancellable, on_document, g_steal_pointer(&task));
}

void
gh_nip11_fetch_relay_key_async(GhNetHttp *http, const gchar *relay_url,
                               GCancellable *cancellable, GAsyncReadyCallback callback,
                               gpointer user_data)
{
  fetch_async(http, relay_url, FALSE, cancellable, callback, user_data);
}

void
gh_nip11_fetch_document_async(GhNetHttp *http, const gchar *relay_url,
                              GCancellable *cancellable, GAsyncReadyCallback callback,
                              gpointer user_data)
{
  fetch_async(http, relay_url, TRUE, cancellable, callback, user_data);
}

GhNip11Document *
gh_nip11_fetch_document_finish(GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_async_result_is_tagged(result, gh_nip11_fetch_document_async), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

GhNip11Document *
gh_nip11_fetch_relay_key_document_finish(GAsyncResult *result, GError **error)
{
  g_return_val_if_fail(g_task_is_valid(result, NULL), NULL);
  g_return_val_if_fail(g_async_result_is_tagged(result, gh_nip11_fetch_relay_key_async), NULL);
  return g_task_propagate_pointer(G_TASK(result), error);
}

gchar *
gh_nip11_fetch_relay_key_finish(GAsyncResult *result, GError **error)
{
  g_autoptr(GhNip11Document) doc = gh_nip11_fetch_relay_key_document_finish(result, error);
  return doc ? g_steal_pointer(&doc->self) : NULL;
}
