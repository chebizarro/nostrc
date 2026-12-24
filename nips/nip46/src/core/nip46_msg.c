#include "nip46_msg_internal.h"
#include <jansson.h>
#include <secure_buf.h>
#include <openssl/rand.h>
#include <stdlib.h>
#include <string.h>

#define MESSAGE_MAX (64u * 1024u)
#define ID_MAX 256u
#define METHOD_MAX 128u
#define PARAM_MAX 64u

/* Wipe values while their owning allocator still owns the tree; decref must
 * remain Jansson's, including when an embedding application sets allocators.
 * Only use at final use, not when dropping a temporary shared reference. */
static void wipe_json(json_t *value) {
    if (json_is_string(value)) {
        secure_wipe((void *)json_string_value(value), json_string_length(value));
    } else if (json_is_array(value)) {
        size_t i; json_t *item;
        json_array_foreach(value, i, item) wipe_json(item);
    } else if (json_is_object(value)) {
        /* Final-use teardown can remove each wiped member. Avoid the exported
         * json_object_iter_next name shared by Jansson and JSON-GLib. */
        void *iter;
        while ((iter = json_object_iter(value)) != NULL) {
            const char *key = json_object_iter_key(iter);
            wipe_json(json_object_iter_value(iter));
            json_object_del(value, key);
        }
    }
}
static void secure_json_decref(json_t *value) {
    wipe_json(value);
    json_decref(value);
}
static void wipe_free(char *text) {
    if (text) secure_wipe(text, strlen(text));
    free(text);
}

/* Jansson strings may contain a decoded U+0000 even though this API returns
 * C strings. Never let strdup/strlen silently turn an authenticated request
 * or response into a different prefix value. */
static int c_string_safe(json_t *value, size_t max, int require_nonempty) {
    if (!json_is_string(value)) return 0;
    size_t len = json_string_length(value);
    const char *bytes = json_string_value(value);
    return bytes && len <= max && (!require_nonempty || len > 0) &&
           memchr(bytes, '\0', len) == NULL;
}

static json_t *load_object(const char *text) {
    if (!text || strlen(text) > MESSAGE_MAX) return NULL;
    json_error_t error;
    json_t *root = json_loads(text, JSON_REJECT_DUPLICATES, &error);
    if (!root || !json_is_object(root)) {
        secure_json_decref(root);
        return NULL;
    }
    return root;
}

static char *dump_compact(json_t *value) {
    char *encoded = json_dumps(value, JSON_COMPACT | JSON_ENSURE_ASCII | JSON_ENCODE_ANY);
    if (!encoded) return NULL;
    size_t len = strlen(encoded);
    char *text = len <= MESSAGE_MAX ? malloc(len + 1) : NULL;
    if (text) memcpy(text, encoded, len + 1);
    /* The public API owns malloc strings. Jansson's temporary dump may come
     * from a custom allocator, so wipe and release it with that allocator. */
    json_free_t release;
    json_get_alloc_funcs(NULL, &release);
    secure_wipe(encoded, len);
    release(encoded);
    return text;
}

char *nostr_nip46_request_id_generate(void) {
    unsigned char random[32];
    static const char hex[] = "0123456789abcdef";
    if (RAND_bytes(random, sizeof(random)) != 1) return NULL;
    char *id = malloc(65u);
    if (!id) { memset(random, 0, sizeof(random)); return NULL; }
    for (size_t i = 0; i < sizeof(random); i++) {
        id[i * 2u] = hex[random[i] >> 4];
        id[i * 2u + 1u] = hex[random[i] & 0x0fu];
    }
    id[64] = '\0';
    memset(random, 0, sizeof(random));
    return id;
}

char *nostr_nip46_request_build(const char *id, const char *method,
                                const char *const *params, size_t n_params) {
    if (!id || !*id || strlen(id) > ID_MAX || !method || !*method ||
        strlen(method) > METHOD_MAX || n_params > PARAM_MAX ||
        (n_params && !params)) return NULL;
    json_t *root = json_object();
    json_t *array = json_array();
    if (!root || !array || json_object_set_new(root, "id", json_string(id)) ||
        json_object_set_new(root, "method", json_string(method))) goto fail;
    for (size_t i = 0; i < n_params; i++) {
        if (!params[i] || strlen(params[i]) > MESSAGE_MAX ||
            json_array_append_new(array, json_string(params[i]))) goto fail;
    }
    if (json_object_set(root, "params", array)) goto fail;
    json_decref(array); /* root retains the live array until serialization */
    array = NULL;
    char *text = dump_compact(root);
    secure_json_decref(root);
    return text;
fail:
    secure_json_decref(array);
    secure_json_decref(root);
    return NULL;
}

static int request_parse(const char *text, NostrNip46Request *out, int deferred) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    json_t *root = load_object(text);
    if (!root) return -1;
    json_t *id = json_object_get(root, "id");
    json_t *method = json_object_get(root, "method");
    json_t *params = json_object_get(root, "params");
    if (!c_string_safe(id, deferred ? 128 : ID_MAX, 1)) goto fail;
    /* A response is not a malformed request. Do not answer it with another response. */
    if (deferred && !c_string_safe(method, 64, 1) &&
        (json_object_get(root, "result") || json_object_get(root, "error"))) goto fail;
    out->id = strdup(json_string_value(id));
    if (!out->id) goto fail;
    if (!c_string_safe(method, deferred ? 64 : METHOD_MAX, 1)) goto malformed;
    const char *name = json_string_value(method);
    /* Some clients send explicit null for these parameterless methods. */
    int empty = deferred && json_is_null(params) &&
        (!strcmp(name, "get_public_key") || !strcmp(name, "get_relays") || !strcmp(name, "ping"));
    if ((!empty && !json_is_array(params)) ||
        json_array_size(params) > (deferred ? 16 : PARAM_MAX)) goto malformed;
    out->method = strdup(name);
    out->n_params = json_array_size(params);
    if (!out->method) goto fail;
    if (out->n_params) {
        out->params = calloc(out->n_params, sizeof(*out->params));
        if (!out->params) goto fail;
    }
    for (size_t i = 0; i < out->n_params; i++) {
        json_t *item = json_array_get(params, i);
        if ((deferred || json_is_string(item)) && !c_string_safe(item, MESSAGE_MAX, 0))
            goto malformed;
        out->params[i] = json_is_string(item)
            ? strdup(json_string_value(item)) : dump_compact(item);
        if (!out->params[i]) goto fail;
    }
    secure_json_decref(root);
    return 0;
malformed:
    if (deferred) {
        char *reply_id = out->id;
        out->id = NULL;
        nostr_nip46_request_free(out);
        out->id = reply_id;
        secure_json_decref(root);
        return 1;
    }
fail:
    secure_json_decref(root);
    nostr_nip46_request_free(out);
    return -1;
}

int nostr_nip46_request_parse(const char *text, NostrNip46Request *out) {
    return request_parse(text, out, 0);
}

int nip46_request_parse_deferred(const char *text, NostrNip46Request *out) {
    return request_parse(text, out, 1);
}

void nostr_nip46_request_free(NostrNip46Request *req) {
    if (!req) return;
    wipe_free(req->id); wipe_free(req->method);
    if (req->params)
        for (size_t i = 0; i < req->n_params; i++) wipe_free(req->params[i]);
    if (req->params) secure_wipe(req->params, req->n_params * sizeof(*req->params));
    free(req->params);
    memset(req, 0, sizeof(*req));
}

char *nostr_nip46_response_build_ok(const char *id, const char *result_json) {
    if (!id || !*id || strlen(id) > ID_MAX || !result_json ||
        strlen(result_json) > MESSAGE_MAX) return NULL;
    json_error_t error;
    json_t *result = json_loads(result_json, JSON_REJECT_DUPLICATES | JSON_DECODE_ANY, &error);
    json_t *root = json_object();
    if (!result || !root || json_object_set_new(root, "id", json_string(id)) ||
        json_object_set(root, "result", result)) {
        secure_json_decref(result); secure_json_decref(root); return NULL;
    }
    json_decref(result); /* root retains the live result until serialization */
    char *text = dump_compact(root);
    secure_json_decref(root);
    return text;
}

char *nostr_nip46_response_build_err(const char *id, const char *error_msg) {
    if (!id || !*id || strlen(id) > ID_MAX || !error_msg ||
        strlen(error_msg) > MESSAGE_MAX) return NULL;
    json_t *root = json_object();
    if (!root || json_object_set_new(root, "id", json_string(id)) ||
        json_object_set_new(root, "error", json_string(error_msg))) {
        secure_json_decref(root); return NULL;
    }
    char *text = dump_compact(root);
    secure_json_decref(root);
    return text;
}

int nostr_nip46_response_parse(const char *text, NostrNip46Response *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    json_t *root = load_object(text);
    if (!root) return -1;
    json_t *id = json_object_get(root, "id");
    json_t *result = json_object_get(root, "result");
    json_t *error = json_object_get(root, "error");
    if (!c_string_safe(id, ID_MAX, 1) || (!result && !error) ||
        (json_is_string(result) && !c_string_safe(result, MESSAGE_MAX, 0)) ||
        (error && !c_string_safe(error, MESSAGE_MAX, 0))) goto fail;
    out->id = strdup(json_string_value(id));
    if (result) out->result = json_is_string(result)
        ? strdup(json_string_value(result)) : dump_compact(result);
    if (error) out->error = strdup(json_string_value(error));
    if (!out->id || (result && !out->result) || (error && !out->error)) goto fail;
    secure_json_decref(root);
    return 0;
fail:
    secure_json_decref(root);
    nostr_nip46_response_free(out);
    return -1;
}

void nostr_nip46_response_free(NostrNip46Response *res) {
    if (!res) return;
    wipe_free(res->id); wipe_free(res->result); wipe_free(res->error);
    memset(res, 0, sizeof(*res));
}

NostrNip46ErrorClass nostr_nip46_error_classify(const char *err) {
    if (!err || !*err) return NOSTR_NIP46_ERROR_CLASS_DENIED;
    char buf[128];
    size_t n = 0;
    for (; err[n] && n + 1 < sizeof buf; n++) {
        unsigned char c = (unsigned char)err[n];
        buf[n] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : (char)c;
    }
    buf[n] = '\0';
    /* Protocol-shape errors: malformed request or method not implemented. */
    if (strstr(buf, "invalid") || strstr(buf, "malformed") ||
        strstr(buf, "method not found") || strstr(buf, "unknown method") ||
        strstr(buf, "not implemented") || strstr(buf, "bad request") ||
        strstr(buf, "syntax") || strstr(buf, "unsupported"))
        return NOSTR_NIP46_ERROR_CLASS_PROTOCOL;
    /* Policy refusals ("restrict", "denied", "permission", "reject",
     * "policy", ...) and unknown text are both DENIED. */
    return NOSTR_NIP46_ERROR_CLASS_DENIED;
}
