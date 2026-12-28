/* SPDX-License-Identifier: MIT
 *
 * policy_store.c - Policy storage backends (Phase 4: file-backed).
 */

#include "signet/policy_store.h"
#include "signet/audit_logger.h"
#include "signet/capability.h"

#include <errno.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>
#include <json-glib/json-glib.h>

/* NIP-19 bech32 decode */
#include <nostr/nip19/nip19.h>

typedef enum {
  SIGNET_POLICY_STORE_BACKEND_NONE = 0,
  SIGNET_POLICY_STORE_BACKEND_FILE,
  /* SIGNET_POLICY_STORE_BACKEND_SQLCIPHER -- future */
} SignetPolicyStoreBackend;

typedef struct {
  gboolean default_allow;

  GPtrArray *allow_clients; /* gchar* canonical ("*" or 64 hex lower-case) */
  GPtrArray *deny_clients;  /* gchar* canonical ("*" or 64 hex lower-case) */

  GPtrArray *allow_methods; /* gchar* (may include "*") */
  GPtrArray *deny_methods;  /* gchar* (may include "*") */

  GArray *allow_kinds;      /* gint64 */
  GArray *deny_kinds;       /* gint64 */
  gboolean allow_kinds_any; /* wildcard */
  gboolean deny_kinds_any;  /* wildcard */

  /* connect_perms = "pairing": the permissions a client names in its
   * first, secret-bearing NIP-46 connect are added to the allow lists. */
  gboolean grant_connect_perms;

  guint32 ttl_seconds; /* if >0: reload TTL for this identity policy */
  int64_t loaded_at;   /* unix seconds; when parsed */

  /* Some entry could not be read. It is kept as a never-matching
   * placeholder — the raw text in a string list, SIGNET_POLICY_UNREADABLE_KIND
   * in a kind list — so its list still counts as configured and matches only
   * its readable entries (fail closed: an allow list of nothing but typos
   * allows no one), and a write-back preserves it. Such a policy never counts
   * as an exact delivery grant. */
  gboolean lossy;
} SignetIdentityPolicy;

struct SignetPolicyStore {
  SignetPolicyStoreBackend backend;

  char *file_path;

  /* Parsed policies: identity string -> SignetIdentityPolicy* */
  GHashTable *identities;

  int64_t file_loaded_at;

  /* SIGHUP-driven reload request */
  gboolean reload_requested;

  /* Last load error (for operator logs); may be NULL. */
  char *last_error;


  GMutex mu;
};

/* ------------------------- SIGHUP support (reload) ------------------------- */

/* We install ONE handler globally and reference-count it across stores.
 * The handler:
 * - requests audit logger reopen (async-signal-safe)
 * - flips a sig_atomic_t that stores will observe and reload on next access
 *
 * This design intentionally allows a single SIGHUP to drive both log rotation
 * and policy reload without a REST control plane.
 */

static volatile sig_atomic_t g_signet_policy_sighup_requested = 0;

static struct sigaction g_signet_prev_sighup;
static gboolean g_signet_prev_sighup_valid = FALSE;

static gint g_signet_sighup_refcount = 0;
static GMutex g_signet_sighup_mu;

static void signet_policy_sighup_handler(int signo) {
  (void)signo;
  g_signet_policy_sighup_requested = 1;
  /* Ensure audit logger reopen still works even if this handler is installed. */
  signet_audit_logger_request_reopen();

  /* Chain previous handler (best-effort). */
  if (g_signet_prev_sighup_valid) {
    if (g_signet_prev_sighup.sa_handler != SIG_DFL &&
        g_signet_prev_sighup.sa_handler != SIG_IGN &&
        g_signet_prev_sighup.sa_handler != NULL &&
        g_signet_prev_sighup.sa_handler != signet_policy_sighup_handler) {
      g_signet_prev_sighup.sa_handler(signo);
    }
  }
}

static void signet_policy_sighup_install_ref(void) {
  g_mutex_lock(&g_signet_sighup_mu);

  if (g_signet_sighup_refcount == 0) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signet_policy_sighup_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    struct sigaction prev;
    memset(&prev, 0, sizeof(prev));

    if (sigaction(SIGHUP, &sa, &prev) == 0) {
      g_signet_prev_sighup = prev;
      g_signet_prev_sighup_valid = TRUE;
    } else {
      g_signet_prev_sighup_valid = FALSE;
    }
  }

  g_signet_sighup_refcount++;
  g_mutex_unlock(&g_signet_sighup_mu);
}

static void signet_policy_sighup_uninstall_unref(void) {
  g_mutex_lock(&g_signet_sighup_mu);

  if (g_signet_sighup_refcount > 0) g_signet_sighup_refcount--;

  if (g_signet_sighup_refcount == 0) {
    if (g_signet_prev_sighup_valid) {
      (void)sigaction(SIGHUP, &g_signet_prev_sighup, NULL);
      g_signet_prev_sighup_valid = FALSE;
    }
  }

  g_mutex_unlock(&g_signet_sighup_mu);
}

/* ------------------------------ util helpers ------------------------------ */

static char *signet_strdup0(const char *s) {
  if (!s || s[0] == '\0') return NULL;
  return strdup(s);
}

static char *signet_strip_quotes_dup(const char *s) {
  if (!s) return NULL;

  g_autofree char *tmp = g_strdup(s);
  if (!tmp) return NULL;

  g_strstrip(tmp);
  size_t n = strlen(tmp);

  if (n >= 2 && ((tmp[0] == '\"' && tmp[n - 1] == '\"') || (tmp[0] == '\'' && tmp[n - 1] == '\''))) {
    tmp[n - 1] = '\0';
    /* Copy the interior without shifting the owning pointer. */
    return g_strdup(tmp + 1);
  }

  return g_strdup(tmp);
}

static gboolean signet_is_hex_64(const char *s) {
  if (!s) return FALSE;
  if (strlen(s) != 64) return FALSE;
  for (size_t i = 0; i < 64; i++) {
    char c = s[i];
    gboolean ok = ((c >= '0' && c <= '9') ||
                   (c >= 'a' && c <= 'f') ||
                   (c >= 'A' && c <= 'F'));
    if (!ok) return FALSE;
  }
  return TRUE;
}

static char *signet_hex_encode_lower(const guint8 *in, gsize in_len) {
  static const char *hex = "0123456789abcdef";
  if (!in || in_len == 0) return NULL;

  gsize out_len = in_len * 2;
  char *out = g_malloc(out_len + 1);
  if (!out) return NULL;

  for (gsize i = 0; i < in_len; i++) {
    out[i * 2] = hex[(in[i] >> 4) & 0xF];
    out[i * 2 + 1] = hex[in[i] & 0xF];
  }
  out[out_len] = '\0';
  return out;
}

/* Normalize pubkey strings to 64 hex lower-case when possible.
 * - "*" remains "*"
 * - "npub1..." decodes to 32 bytes and is hex-encoded
 * - 64-char hex is lower-cased
 * - otherwise lower-case the input (best-effort)
 */
/* Stands in for a kind-list entry that could not be read; no event kind is
 * negative, so it never matches. */
#define SIGNET_POLICY_UNREADABLE_KIND ((gint64)-1)

static char *signet_pubkey_canon_dup(const char *s) {
  if (!s || s[0] == '\0') return NULL;
  if (strcmp(s, "*") == 0) return g_strdup("*");

  if (g_ascii_strncasecmp(s, "npub1", 5) == 0) {
    uint8_t pk[32];
    if (nostr_nip19_decode_npub(s, pk) != 0) return NULL;
    char *hex = signet_hex_encode_lower(pk, 32);
    memset(pk, 0, sizeof(pk));
    return hex;
  }

  if (signet_is_hex_64(s)) return g_ascii_strdown(s, -1);

  /* Not a pubkey: no client could ever match it. */
  return NULL;
}

/* A client-list entry as stored: canonical when readable, else the raw
 * text, kept as a never-matching placeholder (*lossy is set). A client
 * pubkey is canonicalized to 64 lower-case hex before matching, so raw text
 * that is not exactly that can never equal it. */
static char *signet_client_entry_dup(const char *s, gboolean *lossy) {
  char *canon = signet_pubkey_canon_dup(s);
  if (canon) return canon;
  *lossy = TRUE;
  return g_strdup(s ? s : "");
}

static void signet_identity_policy_free(SignetIdentityPolicy *p) {
  if (!p) return;

  if (p->allow_clients) g_ptr_array_free(p->allow_clients, TRUE);
  if (p->deny_clients) g_ptr_array_free(p->deny_clients, TRUE);

  if (p->allow_methods) g_ptr_array_free(p->allow_methods, TRUE);
  if (p->deny_methods) g_ptr_array_free(p->deny_methods, TRUE);

  if (p->allow_kinds) g_array_free(p->allow_kinds, TRUE);
  if (p->deny_kinds) g_array_free(p->deny_kinds, TRUE);

  g_free(p);
}

static gboolean signet_list_has_any_strings(GPtrArray *a) {
  return a && a->len > 0;
}

static gboolean signet_list_match_string(GPtrArray *a, const char *value) {
  if (!a || !value) return FALSE;
  for (guint i = 0; i < a->len; i++) {
    const char *it = (const char *)g_ptr_array_index(a, i);
    if (!it) continue;
    if (strcmp(it, "*") == 0) return TRUE;
    if (strcmp(it, value) == 0) return TRUE;
  }
  return FALSE;
}

static gboolean signet_kinds_has_any(const SignetIdentityPolicy *p, gboolean allow) {
  if (!p) return FALSE;
  if (allow) return p->allow_kinds_any || (p->allow_kinds && p->allow_kinds->len > 0);
  return p->deny_kinds_any || (p->deny_kinds && p->deny_kinds->len > 0);
}

static gboolean signet_kinds_match(const SignetIdentityPolicy *p, gboolean allow, gint64 kind) {
  if (!p) return FALSE;

  if (allow && p->allow_kinds_any) return TRUE;
  if (!allow && p->deny_kinds_any) return TRUE;

  GArray *arr = allow ? p->allow_kinds : p->deny_kinds;
  if (!arr) return FALSE;

  for (guint i = 0; i < arr->len; i++) {
    gint64 v = g_array_index(arr, gint64, i);
    if (v == kind) return TRUE;
  }
  return FALSE;
}

/* Parse a JSON array string (preferred) or a loose CSV/semicolon-separated list. */
/* *lossy is set when an entry is skipped or the list does not parse. */
static GPtrArray *signet_parse_string_list(const char *raw, gboolean *lossy) {
  if (!raw) return NULL;

  g_autofree char *s = signet_strip_quotes_dup(raw);
  if (!s) { *lossy = TRUE; return NULL; }
  g_strstrip(s);
  if (s[0] == '\0') return NULL;

  GPtrArray *out = g_ptr_array_new_with_free_func(g_free);
  if (!out) { *lossy = TRUE; return NULL; }

  if (s[0] == '[') {
    JsonParser *p = json_parser_new();
    if (!p) {
      g_ptr_array_free(out, TRUE);
      *lossy = TRUE;
      return NULL;
    }

    JsonNode *root = json_parser_load_from_data(p, s, -1, NULL)
                         ? json_parser_get_root(p) : NULL;
    if (!root || !JSON_NODE_HOLDS_ARRAY(root)) {
      /* Unreadable list: keep the whole text as one never-matching entry so
       * the list still counts as configured. */
      g_object_unref(p);
      g_ptr_array_add(out, g_strdup(s));
      *lossy = TRUE;
      return out;
    }

    JsonArray *a = json_node_get_array(root);
    guint n = json_array_get_length(a);
    for (guint i = 0; i < n; i++) {
      JsonNode *en = json_array_get_element(a, i);
      const char *v = (en && JSON_NODE_HOLDS_VALUE(en) &&
                       json_node_get_value_type(en) == G_TYPE_STRING)
                          ? json_node_get_string(en) : NULL;
      g_autofree char *sv = v ? signet_strip_quotes_dup(v) : NULL;
      if (sv) g_strstrip(sv);
      if (!sv || sv[0] == '\0') {
        /* Not a usable string: keep its JSON text as a never-matching
         * placeholder (an empty entry stays an empty entry). */
        *lossy = TRUE;
        g_ptr_array_add(out, (en && !v) ? json_to_string(en, FALSE)
                                        : g_strdup(""));
        continue;
      }
      g_ptr_array_add(out, g_strdup(sv));
    }

    g_object_unref(p);
    return out;
  }

  /* Loose parsing: split on comma/semicolon */
  gchar **parts = g_strsplit_set(s, ",;", -1);
  if (!parts) return out;

  for (gint i = 0; parts[i]; i++) {
    g_strstrip(parts[i]);
    if (parts[i][0] == '\0') continue;
    g_ptr_array_add(out, g_strdup(parts[i]));
  }

  g_strfreev(parts);
  return out;
}

/* Unreadable entries (and an unreadable list) become
 * SIGNET_POLICY_UNREADABLE_KIND and set *lossy, so the list stays configured
 * and fails closed. */
static gboolean signet_parse_int_list(const char *raw, GArray **out_arr,
                                      gboolean *out_any, gboolean *lossy) {
  if (out_arr) *out_arr = NULL;
  if (out_any) *out_any = FALSE;
  if (!raw) return TRUE;

  g_autofree char *s0 = signet_strip_quotes_dup(raw);
  if (!s0) return FALSE;
  g_strstrip(s0);
  if (s0[0] == '\0') return TRUE;

  GArray *arr = g_array_new(FALSE, FALSE, sizeof(gint64));
  if (!arr) return FALSE;

  gboolean any = FALSE;

  if (s0[0] == '[') {
    JsonParser *p = json_parser_new();
    if (!p) {
      g_array_free(arr, TRUE);
      return FALSE;
    }

    JsonNode *root = json_parser_load_from_data(p, s0, -1, NULL)
                         ? json_parser_get_root(p) : NULL;
    if (!root || !JSON_NODE_HOLDS_ARRAY(root)) {
      g_object_unref(p);
      gint64 unreadable = SIGNET_POLICY_UNREADABLE_KIND;
      g_array_append_val(arr, unreadable);
      *lossy = TRUE;
      if (out_arr) *out_arr = arr; else g_array_free(arr, TRUE);
      return TRUE;
    }

    JsonArray *a = json_node_get_array(root);
    guint n = json_array_get_length(a);
    for (guint i = 0; i < n; i++) {
      JsonNode *en = json_array_get_element(a, i);
      GType t = (en && JSON_NODE_HOLDS_VALUE(en)) ? json_node_get_value_type(en)
                                                  : G_TYPE_INVALID;
      const char *sv = t == G_TYPE_STRING ? json_node_get_string(en) : NULL;
      if (t == G_TYPE_INT64) {
        gint64 v = json_node_get_int(en);
        g_array_append_val(arr, v);
      } else if (sv && strcmp(sv, "*") == 0) {
        any = TRUE;
      } else {
        gint64 unreadable = SIGNET_POLICY_UNREADABLE_KIND;
        g_array_append_val(arr, unreadable);
        *lossy = TRUE;
      }
    }

    g_object_unref(p);

    if (out_any) *out_any = any;
    if (out_arr) *out_arr = arr;
    return TRUE;
  }

  /* Loose parsing: split on comma/semicolon */
  gchar **parts = g_strsplit_set(s0, ",;", -1);
  if (!parts) {
    if (out_any) *out_any = any;
    if (out_arr) *out_arr = arr;
    return TRUE;
  }

  for (gint i = 0; parts[i]; i++) {
    g_strstrip(parts[i]);
    if (parts[i][0] == '\0') continue;
    if (strcmp(parts[i], "*") == 0) {
      any = TRUE;
      continue;
    }

    char *end = NULL;
    errno = 0;
    long long v = strtoll(parts[i], &end, 10);
    gint64 vv = (gint64)v;
    if (errno != 0 || !end || *end != '\0') {
      vv = SIGNET_POLICY_UNREADABLE_KIND;
      *lossy = TRUE;
    }
    g_array_append_val(arr, vv);
  }

  g_strfreev(parts);

  if (out_any) *out_any = any;
  if (out_arr) *out_arr = arr;
  return TRUE;
}

static gboolean signet_policy_store_load_file_locked(SignetPolicyStore *ps, int64_t now) {
  if (!ps || ps->backend != SIGNET_POLICY_STORE_BACKEND_FILE) return FALSE;

  g_clear_pointer(&ps->last_error, g_free);

  /* Missing file => empty policies (default-deny at engine level). */
  if (!ps->file_path || ps->file_path[0] == '\0') {
    if (ps->identities) g_hash_table_remove_all(ps->identities);
    ps->file_loaded_at = now;
    ps->reload_requested = FALSE;
    g_message("[signetd] policy store: no policy file configured");
    return TRUE;
  }

  GKeyFile *kf = g_key_file_new();
  if (!kf) {
    ps->last_error = g_strdup("OOM creating GKeyFile");
    return FALSE;
  }

  GError *err = NULL;
  if (!g_key_file_load_from_file(kf, ps->file_path, G_KEY_FILE_NONE, &err)) {
    if (ps->identities) g_hash_table_remove_all(ps->identities);
    ps->file_loaded_at = now;
    ps->reload_requested = FALSE;

    if (err) {
      ps->last_error = g_strdup(err->message ? err->message : "failed to load policy file");
      g_error_free(err);
    } else {
      ps->last_error = g_strdup("failed to load policy file");
    }

    g_warning("[signetd] policy store: failed to load '%s': %s",
              ps->file_path,
              ps->last_error ? ps->last_error : "unknown error");

    g_key_file_free(kf);
    return TRUE;
  }

  /* Build a new identities table and swap atomically under the mutex. */
  GHashTable *new_ids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)signet_identity_policy_free);
  if (!new_ids) {
    ps->last_error = g_strdup("OOM creating policy table");
    g_key_file_free(kf);
    return FALSE;
  }

  gsize ngroups = 0;
  gchar **groups = g_key_file_get_groups(kf, &ngroups);
  guint loaded_identities = 0;

  for (gsize gi = 0; gi < ngroups; gi++) {
    const char *grp = groups[gi];
    if (!grp) continue;

    if (!g_str_has_prefix(grp, "identity.")) continue;

    const char *identity = grp + strlen("identity.");
    if (!identity || identity[0] == '\0') continue;

    SignetIdentityPolicy *p = g_new0(SignetIdentityPolicy, 1);
    if (!p) continue;

    p->default_allow = FALSE; /* safe default */
    p->loaded_at = now;

    /* default = "allow"|"deny" */
    g_autofree gchar *defv_raw = g_key_file_get_string(kf, grp, "default", NULL);
    if (defv_raw) {
      g_autofree char *defv = signet_strip_quotes_dup(defv_raw);
      if (defv) {
        g_strstrip(defv);
        if (g_ascii_strcasecmp(defv, "allow") == 0) p->default_allow = TRUE;
        if (g_ascii_strcasecmp(defv, "deny") == 0) p->default_allow = FALSE;
      }
    }

    /* ttl_seconds */
    g_autofree gchar *ttl_raw = g_key_file_get_string(kf, grp, "ttl_seconds", NULL);
    if (ttl_raw) {
      g_autofree char *ttls = signet_strip_quotes_dup(ttl_raw);
      if (ttls) {
        g_strstrip(ttls);
        if (ttls[0] != '\0') {
          char *end = NULL;
          errno = 0;
          long long v = strtoll(ttls, &end, 10);
          if (errno == 0 && end && *end == '\0' && v >= 0 && v <= G_MAXUINT32) p->ttl_seconds = (guint32)v;
        }
      }
    }

    /* connect_perms: only the literal "pairing" grants; anything else is off. */
    g_autofree gchar *connect_perms_raw = g_key_file_get_string(kf, grp, "connect_perms", NULL);
    if (connect_perms_raw) {
      g_autofree char *connect_perms = signet_strip_quotes_dup(connect_perms_raw);
      if (connect_perms) {
        g_strstrip(connect_perms);
        p->grant_connect_perms = strcmp(connect_perms, "pairing") == 0;
      }
    }

    /* allow/deny clients */
    g_autofree gchar *allow_clients_raw = g_key_file_get_string(kf, grp, "allow_clients", NULL);
    GPtrArray *allow_clients = signet_parse_string_list(allow_clients_raw, &p->lossy);
    if (allow_clients) {
      p->allow_clients = g_ptr_array_new_with_free_func(g_free);
      for (guint i = 0; i < allow_clients->len; i++) {
        const char *v = (const char *)g_ptr_array_index(allow_clients, i);
        if (!v) continue;
        if (strcmp(v, "*") == 0) {
          g_ptr_array_add(p->allow_clients, g_strdup("*"));
          continue;
        }
        g_ptr_array_add(p->allow_clients, signet_client_entry_dup(v, &p->lossy));
      }
      g_ptr_array_free(allow_clients, TRUE);
      if (p->allow_clients && p->allow_clients->len == 0) g_clear_pointer(&p->allow_clients, g_ptr_array_unref);
    }

    g_autofree gchar *deny_clients_raw = g_key_file_get_string(kf, grp, "deny_clients", NULL);
    GPtrArray *deny_clients = signet_parse_string_list(deny_clients_raw, &p->lossy);
    if (deny_clients) {
      p->deny_clients = g_ptr_array_new_with_free_func(g_free);
      for (guint i = 0; i < deny_clients->len; i++) {
        const char *v = (const char *)g_ptr_array_index(deny_clients, i);
        if (!v) continue;
        if (strcmp(v, "*") == 0) {
          g_ptr_array_add(p->deny_clients, g_strdup("*"));
          continue;
        }
        g_ptr_array_add(p->deny_clients, signet_client_entry_dup(v, &p->lossy));
      }
      g_ptr_array_free(deny_clients, TRUE);
      if (p->deny_clients && p->deny_clients->len == 0) g_clear_pointer(&p->deny_clients, g_ptr_array_unref);
    }

    /* allow/deny methods */
    g_autofree gchar *allow_methods_raw = g_key_file_get_string(kf, grp, "allow_methods", NULL);
    p->allow_methods = signet_parse_string_list(allow_methods_raw, &p->lossy);
    if (p->allow_methods && p->allow_methods->len == 0) g_clear_pointer(&p->allow_methods, g_ptr_array_unref);

    g_autofree gchar *deny_methods_raw = g_key_file_get_string(kf, grp, "deny_methods", NULL);
    p->deny_methods = signet_parse_string_list(deny_methods_raw, &p->lossy);
    if (p->deny_methods && p->deny_methods->len == 0) g_clear_pointer(&p->deny_methods, g_ptr_array_unref);

    /* allow/deny kinds */
    g_autofree gchar *allow_kinds_raw = g_key_file_get_string(kf, grp, "allow_kinds", NULL);
    if (!signet_parse_int_list(allow_kinds_raw, &p->allow_kinds,
                               &p->allow_kinds_any, &p->lossy)) {
      gint64 unreadable = SIGNET_POLICY_UNREADABLE_KIND;
      if (!p->allow_kinds) p->allow_kinds = g_array_new(FALSE, FALSE, sizeof(gint64));
      g_array_append_val(p->allow_kinds, unreadable);
      p->lossy = TRUE;
    }

    g_autofree gchar *deny_kinds_raw = g_key_file_get_string(kf, grp, "deny_kinds", NULL);
    if (!signet_parse_int_list(deny_kinds_raw, &p->deny_kinds,
                               &p->deny_kinds_any, &p->lossy)) {
      gint64 unreadable = SIGNET_POLICY_UNREADABLE_KIND;
      if (!p->deny_kinds) p->deny_kinds = g_array_new(FALSE, FALSE, sizeof(gint64));
      g_array_append_val(p->deny_kinds, unreadable);
      p->lossy = TRUE;
    }

    g_hash_table_replace(new_ids, g_strdup(identity), p);
    loaded_identities++;
  }

  if (groups) g_strfreev(groups);
  g_key_file_free(kf);

  if (!ps->identities) {
    ps->identities = new_ids;
  } else {
    g_hash_table_destroy(ps->identities);
    ps->identities = new_ids;
  }

  ps->file_loaded_at = now;
  ps->reload_requested = FALSE;
  g_message("[signetd] policy store: loaded %u identities from %s",
            loaded_identities,
            ps->file_path);
  return TRUE;
}

static void signet_policy_store_maybe_reload_locked(SignetPolicyStore *ps, int64_t now) {
  if (!ps || ps->backend != SIGNET_POLICY_STORE_BACKEND_FILE) return;

  if (g_signet_policy_sighup_requested) {
    g_signet_policy_sighup_requested = 0;
    ps->reload_requested = TRUE;
  }

  if (ps->reload_requested) {
    (void)signet_policy_store_load_file_locked(ps, now);
    return;
  }

  /* TTL-driven reload: if any identity policy has ttl_seconds and the file is stale, reload. */
  if (!ps->identities || g_hash_table_size(ps->identities) == 0) return;
  if (ps->file_loaded_at <= 0) return;

  /* Find the smallest non-zero TTL among identities. */
  GHashTableIter it;
  gpointer k = NULL;
  gpointer v = NULL;
  guint32 min_ttl = 0;

  g_hash_table_iter_init(&it, ps->identities);
  while (g_hash_table_iter_next(&it, &k, &v)) {
    SignetIdentityPolicy *p = (SignetIdentityPolicy *)v;
    if (!p) continue;
    if (p->ttl_seconds == 0) continue;
    if (min_ttl == 0 || p->ttl_seconds < min_ttl) min_ttl = p->ttl_seconds;
  }

  if (min_ttl == 0) return;

  if (now >= (ps->file_loaded_at + (int64_t)min_ttl)) {
    ps->reload_requested = TRUE;
    (void)signet_policy_store_load_file_locked(ps, now);
  }
}

/* ------------------------------ public API -------------------------------- */

int signet_policy_store_reload(SignetPolicyStore *ps, int64_t now) {
  if (!ps) return -1;
  if (ps->backend != SIGNET_POLICY_STORE_BACKEND_FILE) return -1;

  g_mutex_lock(&ps->mu);
  /* Consume any pending lazy SIGHUP flag so the eager reload we are about to
   * perform is not repeated on the next policy lookup. */
  g_signet_policy_sighup_requested = 0;
  ps->reload_requested = TRUE;
  gboolean ok = signet_policy_store_load_file_locked(ps, now);
  g_mutex_unlock(&ps->mu);

  return ok ? 0 : -1;
}

int signet_policy_store_get(SignetPolicyStore *ps,
                            const SignetPolicyKeyView *key,
                            int64_t now,
                            SignetPolicyValue *out_val) {
  if (!ps || !key || !out_val || !key->identity || !key->method || !key->client_pubkey_hex) return -1;

  out_val->decision = SIGNET_POLICY_RULE_DENY;
  out_val->expires_at = 0;
  out_val->reason_code = "policy.error";

  if (ps->backend != SIGNET_POLICY_STORE_BACKEND_FILE) {
    /* Phase 4 only implements file backend. */
    out_val->reason_code = "policy.backend_unimplemented";
    return -1;
  }

  g_mutex_lock(&ps->mu);
  signet_policy_store_maybe_reload_locked(ps, now);

  if (!ps->identities) {
    g_mutex_unlock(&ps->mu);
    return 1;
  }

  SignetIdentityPolicy *p = (SignetIdentityPolicy *)g_hash_table_lookup(ps->identities, key->identity);
  if (!p) {
    g_mutex_unlock(&ps->mu);
    out_val->reason_code = "policy.identity_missing";
    return 1;
  }

  g_autofree char *client_canon = signet_pubkey_canon_dup(key->client_pubkey_hex);
  if (!client_canon) client_canon = g_ascii_strdown(key->client_pubkey_hex, -1);

  const gboolean is_sign_event = (strcmp(key->method, "sign_event") == 0);
  const gboolean kind_applicable = is_sign_event && (key->event_kind >= 0);

  /* Deny takes precedence (any matching deny dimension denies). */
  if (signet_list_has_any_strings(p->deny_clients) && signet_list_match_string(p->deny_clients, client_canon)) {
    out_val->decision = SIGNET_POLICY_RULE_DENY;
    out_val->reason_code = "policy.deny.client";
  } else if (signet_list_has_any_strings(p->deny_methods) && signet_list_match_string(p->deny_methods, key->method)) {
    out_val->decision = SIGNET_POLICY_RULE_DENY;
    out_val->reason_code = "policy.deny.method";
  } else if (kind_applicable && signet_kinds_has_any(p, FALSE) && signet_kinds_match(p, FALSE, (gint64)key->event_kind)) {
    out_val->decision = SIGNET_POLICY_RULE_DENY;
    out_val->reason_code = "policy.deny.kind";
  } else {
    /* Explicit allow requires matching all configured allow dimensions. */
    const gboolean has_allow_rule =
        signet_list_has_any_strings(p->allow_clients) ||
        signet_list_has_any_strings(p->allow_methods) ||
        (kind_applicable && signet_kinds_has_any(p, TRUE));

    gboolean allow_match = TRUE;

    if (signet_list_has_any_strings(p->allow_clients)) {
      allow_match = allow_match && signet_list_match_string(p->allow_clients, client_canon);
    }
    if (signet_list_has_any_strings(p->allow_methods)) {
      allow_match = allow_match && signet_list_match_string(p->allow_methods, key->method);
    }
    if (kind_applicable && signet_kinds_has_any(p, TRUE)) {
      allow_match = allow_match && signet_kinds_match(p, TRUE, (gint64)key->event_kind);
    }

    if (has_allow_rule && allow_match) {
      out_val->decision = SIGNET_POLICY_RULE_ALLOW;
      out_val->reason_code = "policy.allow.match";
    } else {
      out_val->decision = p->default_allow ? SIGNET_POLICY_RULE_ALLOW : SIGNET_POLICY_RULE_DENY;
      out_val->reason_code = p->default_allow ? "policy.default_allow" : "policy.default_deny";
    }
  }

  /* TTL semantics: treat as policy evaluation freshness hint for callers. */
  if (p->ttl_seconds > 0 && ps->file_loaded_at > 0) out_val->expires_at = ps->file_loaded_at + (int64_t)p->ttl_seconds;

  g_mutex_unlock(&ps->mu);
  return 0;
}

bool signet_policy_store_has_exact_delivery_grant(
    SignetPolicyStore *ps, const char *identity,
    const char *requester_pubkey_hex, int64_t now) {
  if (!ps || !identity || !identity[0] || !requester_pubkey_hex ||
      !requester_pubkey_hex[0] ||
      ps->backend != SIGNET_POLICY_STORE_BACKEND_FILE)
    return false;

  g_autofree char *requester = signet_pubkey_canon_dup(requester_pubkey_hex);
  if (!requester || strcmp(requester, "*") == 0) return false;

  g_mutex_lock(&ps->mu);
  signet_policy_store_maybe_reload_locked(ps, now);

  SignetIdentityPolicy *p = ps->identities
      ? (SignetIdentityPolicy *)g_hash_table_lookup(ps->identities, identity)
      : NULL;
  /* Exactly {default deny, allow_clients [requester], allow_methods
   * ["credential.deliver"]} (ttl_seconds aside): any other field — kinds,
   * any deny list — or any entry that was dropped while parsing voids it. */
  bool allowed = p && !p->lossy && !p->default_allow &&
      p->allow_clients && p->allow_clients->len == 1 &&
      p->allow_methods && p->allow_methods->len == 1 &&
      strcmp((const char *)g_ptr_array_index(p->allow_clients, 0), requester) == 0 &&
      strcmp((const char *)g_ptr_array_index(p->allow_methods, 0),
             SIGNET_CAP_CREDENTIAL_DELIVER) == 0 &&
      !p->deny_clients && !p->deny_methods &&
      !p->allow_kinds_any && !p->deny_kinds_any &&
      (!p->allow_kinds || p->allow_kinds->len == 0) &&
      (!p->deny_kinds || p->deny_kinds->len == 0);

  g_mutex_unlock(&ps->mu);
  return allowed;
}

bool signet_policy_store_has_exact_method_grant(
    SignetPolicyStore *ps, const char *identity, const char *client_pubkey_hex,
    const char *method, int64_t now) {
  if (!ps || ps->backend != SIGNET_POLICY_STORE_BACKEND_FILE ||
      !identity || !identity[0] || strcmp(identity, "*") == 0 ||
      !client_pubkey_hex || !method || !method[0] || strcmp(method, "*") == 0)
    return false;

  g_autofree char *client = signet_pubkey_canon_dup(client_pubkey_hex);
  if (!client || strcmp(client, "*") == 0) return false;

  g_mutex_lock(&ps->mu);
  signet_policy_store_maybe_reload_locked(ps, now);
  SignetIdentityPolicy *p = ps->identities
      ? g_hash_table_lookup(ps->identities, identity) : NULL;
  bool allowed = false;
  if (p && !p->lossy && p->allow_methods &&
      !signet_list_match_string(p->deny_clients, client) &&
      !signet_list_match_string(p->deny_methods, method) &&
      (!signet_list_has_any_strings(p->allow_clients) ||
       signet_list_match_string(p->allow_clients, client))) {
    for (guint i = 0; i < p->allow_methods->len; i++) {
      if (strcmp(g_ptr_array_index(p->allow_methods, i), method) == 0) {
        allowed = true;
        break;
      }
    }
  }
  g_mutex_unlock(&ps->mu);
  return allowed;
}

/* ---- set_identity_json: parse JSON → SignetIdentityPolicy, persist ---- */

/* Helper: serialize an identity policy back to GKeyFile under [identity.<id>]. */
static void signet_policy_identity_to_keyfile(GKeyFile *kf,
                                              const char *identity,
                                              const SignetIdentityPolicy *p) {
  g_autofree char *grp = g_strdup_printf("identity.%s", identity);

  g_key_file_set_string(kf, grp, "default", p->default_allow ? "allow" : "deny");

  if (p->ttl_seconds > 0) {
    g_autofree char *ttl = g_strdup_printf("%u", p->ttl_seconds);
    g_key_file_set_string(kf, grp, "ttl_seconds", ttl);
  }

  if (p->grant_connect_perms) g_key_file_set_string(kf, grp, "connect_perms", "pairing");

  /* Serialize string list as JSON array. */
  /* JSON-escaped, so a kept placeholder (any text) reads back unchanged. */
  #define WRITE_STR_LIST(field, key_name)                                         \
    if (p->field && p->field->len > 0) {                                          \
      JsonArray *_a = json_array_new();                                           \
      for (guint _i = 0; _i < p->field->len; _i++)                               \
        json_array_add_string_element(                                            \
            _a, (const char *)g_ptr_array_index(p->field, _i));                   \
      JsonNode *_n = json_node_new(JSON_NODE_ARRAY);                              \
      json_node_take_array(_n, _a);                                               \
      g_autofree char *_s = json_to_string(_n, FALSE);                            \
      json_node_unref(_n);                                                        \
      g_key_file_set_string(kf, grp, key_name, _s);                               \
    }

  WRITE_STR_LIST(allow_clients, "allow_clients")
  WRITE_STR_LIST(deny_clients,  "deny_clients")
  WRITE_STR_LIST(allow_methods, "allow_methods")
  WRITE_STR_LIST(deny_methods,  "deny_methods")
  #undef WRITE_STR_LIST

  /* Serialize kind lists. */
  #define WRITE_KIND_LIST(arr_field, any_field, key_name)                          \
    if (p->any_field) {                                                            \
      g_key_file_set_string(kf, grp, key_name, "[\"*\"]");                        \
    } else if (p->arr_field && p->arr_field->len > 0) {                           \
      GString *buf = g_string_new("[");                                           \
      for (guint _i = 0; _i < p->arr_field->len; _i++) {                         \
        if (_i > 0) g_string_append_c(buf, ',');                                  \
        g_string_append_printf(buf, "%" G_GINT64_FORMAT,                          \
            g_array_index(p->arr_field, gint64, _i));                             \
      }                                                                            \
      g_string_append_c(buf, ']');                                                \
      g_key_file_set_string(kf, grp, key_name, buf->str);                         \
      g_string_free(buf, TRUE);                                                   \
    }

  WRITE_KIND_LIST(allow_kinds, allow_kinds_any, "allow_kinds")
  WRITE_KIND_LIST(deny_kinds,  deny_kinds_any,  "deny_kinds")
  #undef WRITE_KIND_LIST
}

/* Write every in-memory identity policy to the backing file. Caller holds
 * ps->mu. Returns NULL on success or when not file-backed, else a heap error
 * string (g_free). */
static char *signet_policy_store_persist_locked(SignetPolicyStore *ps) {
  if (ps->backend != SIGNET_POLICY_STORE_BACKEND_FILE || !ps->file_path) return NULL;

  GKeyFile *kf = g_key_file_new();
  GHashTableIter it;
  gpointer k, v;
  g_hash_table_iter_init(&it, ps->identities);
  while (g_hash_table_iter_next(&it, &k, &v)) {
    signet_policy_identity_to_keyfile(kf, (const char *)k, (const SignetIdentityPolicy *)v);
  }

  gsize len = 0;
  g_autofree gchar *data = g_key_file_to_data(kf, &len, NULL);
  g_key_file_free(kf);
  if (!data) return NULL;

  GError *err = NULL;
  if (!g_file_set_contents(ps->file_path, data, (gssize)len, &err)) {
    char *msg = g_strdup_printf("policy applied in memory but failed to persist: %s",
                                err ? err->message : "unknown error");
    if (err) g_error_free(err);
    return msg;
  }
  return NULL;
}

/* Parse a JSON string list member into a canonicalized GPtrArray. */
/* *dropped is set when the member is not an array of non-empty strings
 * (pubkeys, when canonicalize_pubkeys) — the caller rejects the policy. */
static GPtrArray *signet_parse_json_string_array(JsonObject *o,
                                                 const char *member,
                                                 gboolean canonicalize_pubkeys,
                                                 gboolean *dropped) {
  if (!json_object_has_member(o, member)) return NULL;

  JsonNode *n = json_object_get_member(o, member);
  if (!n || !JSON_NODE_HOLDS_ARRAY(n)) { *dropped = TRUE; return NULL; }

  JsonArray *a = json_node_get_array(n);
  guint len = json_array_get_length(a);
  if (len == 0) return NULL;

  GPtrArray *out = g_ptr_array_new_with_free_func(g_free);

  for (guint i = 0; i < len; i++) {
    JsonNode *en = json_array_get_element(a, i);
    const char *v = (en && JSON_NODE_HOLDS_VALUE(en) &&
                     json_node_get_value_type(en) == G_TYPE_STRING)
                        ? json_node_get_string(en) : NULL;
    if (!v || v[0] == '\0') { *dropped = TRUE; continue; }

    if (canonicalize_pubkeys) {
      char *canon = signet_pubkey_canon_dup(v);
      if (canon) g_ptr_array_add(out, canon);
      else *dropped = TRUE;
    } else {
      g_ptr_array_add(out, g_strdup(v));
    }
  }

  if (out->len == 0) { g_ptr_array_free(out, TRUE); return NULL; }
  return out;
}

/* Parse a JSON int/string array for kind lists. */
static gboolean signet_parse_json_kind_array(JsonObject *o,
                                             const char *member,
                                             GArray **out_arr,
                                             gboolean *out_any) {
  *out_arr = NULL;
  *out_any = FALSE;

  if (!json_object_has_member(o, member)) return TRUE;

  JsonNode *n = json_object_get_member(o, member);
  if (!n || !JSON_NODE_HOLDS_ARRAY(n)) return FALSE;

  JsonArray *a = json_node_get_array(n);
  guint len = json_array_get_length(a);
  if (len == 0) return TRUE;

  GArray *arr = g_array_new(FALSE, FALSE, sizeof(gint64));

  for (guint i = 0; i < len; i++) {
    JsonNode *en = json_array_get_element(a, i);
    GType t = (en && JSON_NODE_HOLDS_VALUE(en)) ? json_node_get_value_type(en)
                                                : G_TYPE_INVALID;
    const char *sv = t == G_TYPE_STRING ? json_node_get_string(en) : NULL;
    if (t == G_TYPE_INT64 && json_node_get_int(en) >= 0) {
      gint64 v = json_node_get_int(en);
      g_array_append_val(arr, v);
    } else if (sv && strcmp(sv, "*") == 0) {
      *out_any = TRUE;
    } else {
      /* An entry that would be dropped is refused: nothing is stored
       * differently from how it was written. */
      g_array_free(arr, TRUE);
      *out_any = FALSE;
      return FALSE;
    }
  }

  if (arr->len == 0 && !*out_any) { g_array_free(arr, TRUE); return TRUE; }
  *out_arr = arr;
  return TRUE;
}

int signet_policy_store_set_identity_json(SignetPolicyStore *ps,
                                          const char *identity,
                                          const char *policy_json,
                                          int64_t now,
                                          char **out_error) {
  if (!ps || !identity || !identity[0] || !policy_json || !policy_json[0]) {
    if (out_error) *out_error = g_strdup("invalid arguments");
    return -1;
  }

  /* Parse policy JSON. */
  g_autoptr(JsonParser) parser = json_parser_new();
  if (!json_parser_load_from_data(parser, policy_json, -1, NULL)) {
    if (out_error) *out_error = g_strdup("invalid policy JSON");
    return -1;
  }

  JsonNode *root = json_parser_get_root(parser);
  if (!root || !JSON_NODE_HOLDS_OBJECT(root)) {
    if (out_error) *out_error = g_strdup("policy must be a JSON object");
    return -1;
  }

  JsonObject *o = json_node_get_object(root);

  /* Build SignetIdentityPolicy from the JSON. */
  SignetIdentityPolicy *p = g_new0(SignetIdentityPolicy, 1);
  p->loaded_at = now;
  p->default_allow = FALSE; /* safe default */

  /* "default": "allow"|"deny" */
  if (json_object_has_member(o, "default")) {
    const char *defv = json_object_get_string_member(o, "default");
    if (defv && g_ascii_strcasecmp(defv, "allow") == 0) p->default_allow = TRUE;
  }

  /* "ttl_seconds": <int> */
  if (json_object_has_member(o, "ttl_seconds")) {
    gint64 ttl = json_object_get_int_member(o, "ttl_seconds");
    if (ttl > 0 && ttl <= G_MAXUINT32) p->ttl_seconds = (guint32)ttl;
  }

  /* "connect_perms": "pairing"|"ignore" */
  if (json_object_has_member(o, "connect_perms")) {
    JsonNode *cpn = json_object_get_member(o, "connect_perms");
    const char *cpv = (cpn && JSON_NODE_HOLDS_VALUE(cpn) &&
                       json_node_get_value_type(cpn) == G_TYPE_STRING)
                          ? json_node_get_string(cpn) : NULL;
    if (cpv && strcmp(cpv, "pairing") == 0) {
      p->grant_connect_perms = TRUE;
    } else if (!cpv || strcmp(cpv, "ignore") != 0) {
      signet_identity_policy_free(p);
      if (out_error) *out_error = g_strdup("connect_perms must be \"pairing\" or \"ignore\"");
      return -1;
    }
  }

  /* Client lists (canonicalize pubkeys). */
  gboolean dropped = FALSE;
  p->allow_clients = signet_parse_json_string_array(o, "allow_clients", TRUE, &dropped);
  p->deny_clients  = signet_parse_json_string_array(o, "deny_clients",  TRUE, &dropped);

  /* Method lists. */
  p->allow_methods = signet_parse_json_string_array(o, "allow_methods", FALSE, &dropped);
  p->deny_methods  = signet_parse_json_string_array(o, "deny_methods",  FALSE, &dropped);

  /* Nothing is silently dropped: a policy is stored as written or not at
   * all. */
  if (dropped) {
    signet_identity_policy_free(p);
    if (out_error)
      *out_error = g_strdup("client and method lists must be arrays of "
                            "non-empty strings; clients must be \"*\", npub "
                            "or 64-hex pubkeys");
    return -1;
  }

  /* Kind lists. */
  if (!signet_parse_json_kind_array(o, "allow_kinds", &p->allow_kinds, &p->allow_kinds_any)) {
    signet_identity_policy_free(p);
    if (out_error) *out_error = g_strdup("invalid allow_kinds array");
    return -1;
  }
  if (!signet_parse_json_kind_array(o, "deny_kinds", &p->deny_kinds, &p->deny_kinds_any)) {
    signet_identity_policy_free(p);
    if (out_error) *out_error = g_strdup("invalid deny_kinds array");
    return -1;
  }

  /* Update in-memory table. */
  g_mutex_lock(&ps->mu);

  if (!ps->identities) {
    ps->identities = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
                                           (GDestroyNotify)signet_identity_policy_free);
  }

  g_hash_table_replace(ps->identities, g_strdup(identity), p);
  /* p is now owned by the hash table. */

  /* Persist to file if file-backed. The in-memory update has succeeded;
   * persistence is best-effort and reported through out_error. */
  char *persist_error = signet_policy_store_persist_locked(ps);
  if (persist_error) {
    g_mutex_unlock(&ps->mu);
    if (out_error) *out_error = persist_error; else g_free(persist_error);
    return 0;
  }

  g_mutex_unlock(&ps->mu);
  return 0;
}

/* A method token in a connect permission list: lower-case letters, digits
 * and "_". Any such name parses; whether it can be granted is separate. */
static gboolean signet_connect_perm_method_wellformed(const char *m) {
  gsize n = m ? strlen(m) : 0;
  if (n == 0 || n > 64) return FALSE;
  for (gsize i = 0; i < n; i++) {
    if (!((m[i] >= 'a' && m[i] <= 'z') || (m[i] >= '0' && m[i] <= '9') || m[i] == '_')) return FALSE;
  }
  return TRUE;
}

/* Methods a connect may be granted. Management, credential and WebAuthn
 * methods, and anything unknown, are never granted this way. */
static gboolean signet_connect_perm_method_grantable(const char *m) {
  static const char *const ok[] = {
    "sign_event", "get_public_key", "ping", "nip04_encrypt", "nip04_decrypt",
    "nip44_encrypt", "nip44_decrypt", "nip44_encrypt_b64", "nip44_decrypt_b64",
    "get_relays", "switch_relays",
  };
  for (gsize i = 0; i < G_N_ELEMENTS(ok); i++) {
    if (strcmp(m, ok[i]) == 0) return TRUE;
  }
  return FALSE;
}

void signet_connect_perms_clear(SignetConnectPerms *perms) {
  if (!perms) return;
  g_clear_pointer(&perms->methods, g_ptr_array_unref);
  g_clear_pointer(&perms->kinds, g_array_unref);
  perms->sign_any_kind = false;
}

bool signet_connect_perms_parse(const char *raw, SignetConnectPerms *out) {
  if (!out) return false;
  out->methods = g_ptr_array_new_with_free_func(g_free);
  out->kinds = g_array_new(FALSE, FALSE, sizeof(gint64));
  out->sign_any_kind = false;
  if (!raw || !raw[0]) return true;
  if (strlen(raw) > 4096) {
    signet_connect_perms_clear(out);
    return false;
  }

  g_auto(GStrv) parts = g_strsplit(raw, ",", -1);
  guint n = g_strv_length(parts);
  if (n > SIGNET_CONNECT_PERMS_MAX) goto fail;
  for (guint i = 0; i < n; i++) {
    const char *entry = parts[i];
    const char *colon = strchr(entry, ':');
    g_autofree char *method = colon ? g_strndup(entry, (gsize)(colon - entry)) : g_strdup(entry);
    if (!signet_connect_perm_method_wellformed(method)) goto fail;
    if (colon) {
      /* Only sign_event takes a parameter, and it is one kind number. */
      if (strcmp(method, "sign_event") != 0) goto fail;
      const char *digits = colon + 1;
      gsize dl = strlen(digits);
      if (dl == 0 || dl > 5) goto fail;
      gint64 kind = 0;
      for (gsize j = 0; j < dl; j++) {
        if (digits[j] < '0' || digits[j] > '9') goto fail;
        kind = kind * 10 + (digits[j] - '0');
      }
      if (kind > 65535) goto fail;
      gboolean seen = FALSE;
      for (guint j = 0; j < out->kinds->len; j++) {
        if (g_array_index(out->kinds, gint64, j) == kind) seen = TRUE;
      }
      if (!seen) g_array_append_val(out->kinds, kind);
    } else if (strcmp(method, "sign_event") == 0) {
      out->sign_any_kind = true;
    }
    gboolean have = FALSE;
    for (guint j = 0; j < out->methods->len; j++) {
      if (strcmp(g_ptr_array_index(out->methods, j), method) == 0) have = TRUE;
    }
    if (!have) g_ptr_array_add(out->methods, g_steal_pointer(&method));
  }
  return true;

fail:
  signet_connect_perms_clear(out);
  return false;
}

char *signet_policy_store_connect_perms_missing(SignetPolicyStore *ps,
                                                const char *identity,
                                                const char *client_pubkey_hex,
                                                const SignetConnectPerms *perms,
                                                int64_t now) {
  if (!ps || !identity || !client_pubkey_hex || !perms) return NULL;

  /* Each entry is put to the same decision a request would get, so the
   * report cannot disagree with what the signer will actually refuse. */
  GString *missing = g_string_new(NULL);
  for (guint i = 0; perms->methods && i < perms->methods->len; i++) {
    const char *m = g_ptr_array_index(perms->methods, i);
    if (strcmp(m, "sign_event") == 0) continue; /* reported with its kinds */
    SignetPolicyKeyView key = {
      .identity = identity, .client_pubkey_hex = client_pubkey_hex,
      .method = m, .event_kind = -1,
    };
    SignetPolicyValue v = {0};
    if (signet_policy_store_get(ps, &key, now, &v) == 0 &&
        v.decision == SIGNET_POLICY_RULE_ALLOW) continue;
    g_string_append_printf(missing, "%s%s", missing->len ? "," : "", m);
  }
  if (perms->sign_any_kind) {
    /* Every kind: allowed only if signing is, with no kind allow list to
     * confine it and no kind deny list to cut into it. */
    SignetPolicyKeyView key = {
      .identity = identity, .client_pubkey_hex = client_pubkey_hex,
      .method = "sign_event", .event_kind = -1,
    };
    SignetPolicyValue v = {0};
    gboolean method_ok = signet_policy_store_get(ps, &key, now, &v) == 0 &&
                         v.decision == SIGNET_POLICY_RULE_ALLOW;
    g_mutex_lock(&ps->mu);
    const SignetIdentityPolicy *p =
        ps->identities ? g_hash_table_lookup(ps->identities, identity) : NULL;
    gboolean every_kind = p && !signet_kinds_has_any(p, FALSE) &&
        (p->allow_kinds_any || !signet_kinds_has_any(p, TRUE));
    g_mutex_unlock(&ps->mu);
    if (!method_ok || !every_kind) {
      g_string_append_printf(missing, "%ssign_event", missing->len ? "," : "");
    }
  }
  for (guint i = 0; perms->kinds && i < perms->kinds->len; i++) {
    gint64 kind = g_array_index(perms->kinds, gint64, i);
    SignetPolicyKeyView key = {
      .identity = identity, .client_pubkey_hex = client_pubkey_hex,
      .method = "sign_event", .event_kind = (int)kind,
    };
    SignetPolicyValue v = {0};
    if (signet_policy_store_get(ps, &key, now, &v) == 0 &&
        v.decision == SIGNET_POLICY_RULE_ALLOW) continue;
    g_string_append_printf(missing, "%ssign_event:%" G_GINT64_FORMAT,
                           missing->len ? "," : "", kind);
  }
  if (missing->len == 0) {
    g_string_free(missing, TRUE);
    return NULL;
  }
  return g_string_free(missing, FALSE);
}

bool signet_policy_store_grants_connect_perms(SignetPolicyStore *ps, const char *identity) {
  if (!ps || !identity) return false;
  g_mutex_lock(&ps->mu);
  const SignetIdentityPolicy *p =
      ps->identities ? g_hash_table_lookup(ps->identities, identity) : NULL;
  bool on = p && p->grant_connect_perms && !p->lossy;
  g_mutex_unlock(&ps->mu);
  return on;
}

int signet_policy_store_grant_connect_perms(SignetPolicyStore *ps,
                                            const char *identity,
                                            const SignetConnectPerms *perms,
                                            char **out_error) {
  if (out_error) *out_error = NULL;
  if (!ps || !identity || !perms) return -1;

  g_mutex_lock(&ps->mu);
  SignetIdentityPolicy *p =
      ps->identities ? g_hash_table_lookup(ps->identities, identity) : NULL;
  /* Grant only where the operator said so, and never into a policy that
   * could not be read in full: a write-back must not launder a typo. */
  if (!p || !p->grant_connect_perms || p->lossy) {
    g_mutex_unlock(&ps->mu);
    return 0;
  }
  /* The allow dimensions are conjunctive and an unconfigured one is
   * unrestricted, so the first entry of a list can narrow a policy. Grants
   * are therefore made only into the shape provisioning produces: default
   * deny with a method allow list. Then appending a method only adds; and
   * under default allow everything not denied is allowed already. */
  if (p->default_allow || !signet_list_has_any_strings(p->allow_methods)) {
    g_mutex_unlock(&ps->mu);
    return 0;
  }

  /* Everything below is appended, so a failed write is undone by length. */
  const gboolean had_methods = p->allow_methods != NULL;
  const gboolean had_kinds = p->allow_kinds != NULL;
  const guint methods_before = had_methods ? p->allow_methods->len : 0;
  const guint kinds_before = had_kinds ? p->allow_kinds->len : 0;

  /* sign_event is the one method whose reach depends on the kind list: with
   * no kind allow list it signs every kind. Where the policy does not allow
   * it yet, it is added only if signing then reaches the requested kinds and
   * nothing else: no kind wildcard, at least one requested kind that is not
   * denied, and no kind already listed that the client did not name. A bare
   * "sign_event" (every kind) is never granted. */
  const gboolean sign_denied = signet_list_match_string(p->deny_methods, "sign_event");
  const gboolean sign_allowed =
      !sign_denied && signet_list_match_string(p->allow_methods, "sign_event");
  const gboolean kinds_listed = signet_kinds_has_any(p, TRUE) && !p->allow_kinds_any;
  gboolean sign_grantable = FALSE;
  if (!sign_allowed && !sign_denied && !p->allow_kinds_any) {
    gboolean any_requested = FALSE;
    for (guint i = 0; perms->kinds && i < perms->kinds->len; i++) {
      if (!signet_kinds_match(p, FALSE, g_array_index(perms->kinds, gint64, i))) any_requested = TRUE;
    }
    gboolean existing_all_requested = TRUE;
    for (guint i = 0; p->allow_kinds && i < p->allow_kinds->len; i++) {
      gint64 have = g_array_index(p->allow_kinds, gint64, i);
      gboolean requested = FALSE;
      for (guint j = 0; perms->kinds && j < perms->kinds->len; j++) {
        if (g_array_index(perms->kinds, gint64, j) == have) requested = TRUE;
      }
      if (!requested) existing_all_requested = FALSE;
    }
    sign_grantable = any_requested && existing_all_requested;
  }
  /* Kinds are appended where signing is newly granted (the list is created
   * if need be: signing was not allowed, so nothing is narrowed), or where it
   * is already allowed AND already confined to a kind list. Already allowed
   * with no kind list means every kind: a first entry would narrow it. */
  const gboolean add_kinds = sign_grantable || (sign_allowed && kinds_listed);

  int added = 0;
  for (guint i = 0; perms->methods && i < perms->methods->len; i++) {
    const char *m = g_ptr_array_index(perms->methods, i);
    if (!signet_connect_perm_method_grantable(m)) continue;
    if (strcmp(m, "sign_event") == 0 && !sign_grantable) continue;
    if (signet_list_match_string(p->deny_methods, m)) continue;
    if (signet_list_match_string(p->allow_methods, m)) continue;
    g_ptr_array_add(p->allow_methods, g_strdup(m));
    added++;
  }
  for (guint i = 0; add_kinds && perms->kinds && i < perms->kinds->len; i++) {
    gint64 kind = g_array_index(perms->kinds, gint64, i);
    if (signet_kinds_match(p, FALSE, kind)) continue;
    if (signet_kinds_match(p, TRUE, kind)) continue;
    if (!p->allow_kinds) p->allow_kinds = g_array_new(FALSE, FALSE, sizeof(gint64));
    g_array_append_val(p->allow_kinds, kind);
    added++;
  }

  if (added > 0) {
    char *persist_error = signet_policy_store_persist_locked(ps);
    if (persist_error) {
      /* A grant that is not on disk would vanish at the next reload while
       * being enforced until then: take it back and report none. */
      if (p->allow_methods) {
        g_ptr_array_set_size(p->allow_methods, (gint)methods_before);
        if (!had_methods) g_clear_pointer(&p->allow_methods, g_ptr_array_unref);
      }
      if (p->allow_kinds) {
        g_array_set_size(p->allow_kinds, kinds_before);
        if (!had_kinds) g_clear_pointer(&p->allow_kinds, g_array_unref);
      }
      added = 0;
      if (out_error) *out_error = persist_error; else g_free(persist_error);
    }
  }
  g_mutex_unlock(&ps->mu);
  return added;
}

void signet_policy_store_free(SignetPolicyStore *ps) {
  if (!ps) return;

  /* Only file backend installs SIGHUP hook in Phase 4. */
  if (ps->backend == SIGNET_POLICY_STORE_BACKEND_FILE) {
    signet_policy_sighup_uninstall_unref();
  }

  g_mutex_lock(&ps->mu);

  if (ps->identities) {
    g_hash_table_destroy(ps->identities);
    ps->identities = NULL;
  }

  g_clear_pointer(&ps->file_path, free);
  g_clear_pointer(&ps->last_error, g_free);


  g_mutex_unlock(&ps->mu);
  g_mutex_clear(&ps->mu);

  free(ps);
}

SignetPolicyStore *signet_policy_store_file_new(const char *path) {
  SignetPolicyStore *ps = (SignetPolicyStore *)calloc(1, sizeof(*ps));
  if (!ps) return NULL;

  ps->backend = SIGNET_POLICY_STORE_BACKEND_FILE;
  ps->file_path = signet_strdup0(path);

  g_mutex_init(&ps->mu);

  ps->identities = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)signet_identity_policy_free);
  if (!ps->identities) {
    signet_policy_store_free(ps);
    return NULL;
  }

  /* Install SIGHUP reload hook (ref-counted). */
  signet_policy_sighup_install_ref();

  /* Initial load (best-effort). */
  const int64_t now = (int64_t)time(NULL);
  g_mutex_lock(&ps->mu);
  (void)signet_policy_store_load_file_locked(ps, now);
  g_mutex_unlock(&ps->mu);

  return ps;
}

/* SQLCipher-backed policy store will be implemented in a future task. */
