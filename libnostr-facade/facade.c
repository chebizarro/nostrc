#include "internal.h"

#include <nostr/nip11/nip11.h>
#include <nostr/nip17/nip17.h>
#include <nostr/nip44/nip44.h>
#include <nostr/nip46/nip46_client.h>
#include <nostr/nip46/nip46_uri.h>
#include <nostr/nip46/nip46_types.h>
#include <nostr/nip59/nip59.h>

#include "json.h"
#include "nostr-event.h"
#include "nostr-tag.h"
#include "nip17-private.h"
#include "nostr-keys.h"
#include "nostr-utils.h"
#include "secure_buf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static _Thread_local char last_error[256];

int32_t nf_status(int32_t status, const char *text) {
    snprintf(last_error, sizeof(last_error), "%s", text ? text : "");
    return status;
}

uint32_t NOSTR_FACADE_CALL nf_abi_version(void) { return NF_ABI_VERSION; }
const char *NOSTR_FACADE_CALL nf_last_error(void) { return last_error; }
void NOSTR_FACADE_CALL nf_free(void *p) { free(p); }

struct NfUri {
    uint32_t kind;
    union { NostrNip46BunkerURI bunker; NostrNip46ConnectURI connect; } value;
};

void NOSTR_FACADE_CALL nf_uri_free(NfUri *uri) {
    if (!uri) return;
    if (uri->kind == NF_URI_BUNKER) {
        char *secret = uri->value.bunker.secret;
        if (secret) secure_wipe(secret, strlen(secret));
        nostr_nip46_uri_bunker_free(&uri->value.bunker);
    } else if (uri->kind == NF_URI_NOSTRCONNECT) {
        char *secret = uri->value.connect.secret;
        if (secret) secure_wipe(secret, strlen(secret));
        nostr_nip46_uri_connect_free(&uri->value.connect);
    }
    free(uri);
}

int32_t NOSTR_FACADE_CALL nf_uri_parse(const char *text, NfUri **out) {
    if (out) *out = NULL;
    if (!text || !out) return nf_status(NF_INVALID, "Expected URI and output");
    NfUri *uri = calloc(1, sizeof(*uri));
    if (!uri) return nf_status(NF_NO_MEMORY, "Allocation failed");
    if (!strncmp(text, "bunker://", 9) && !nostr_nip46_uri_parse_bunker(text, &uri->value.bunker))
        uri->kind = NF_URI_BUNKER;
    else if (!strncmp(text, "nostrconnect://", 15) && !nostr_nip46_uri_parse_connect(text, &uri->value.connect))
        uri->kind = NF_URI_NOSTRCONNECT;
    if (!uri->kind) {
        free(uri);
        return nf_status(NF_INVALID, "Invalid pairing URI");
    }
    *out = uri;
    return nf_status(NF_OK, NULL);
}

uint32_t NOSTR_FACADE_CALL nf_uri_kind(const NfUri *uri) {
    return uri ? uri->kind : 0;
}

uint32_t NOSTR_FACADE_CALL nf_uri_relay_count(const NfUri *uri) {
    if (!uri) return 0;
    return (uint32_t)(uri->kind == NF_URI_BUNKER ?
        uri->value.bunker.n_relays : uri->value.connect.n_relays);
}

int32_t NOSTR_FACADE_CALL nf_uri_get(const NfUri *uri, uint32_t field, uint32_t index, char **out) {
    if (out) *out = NULL;
    if (!out || !uri || field < NF_URI_PUBKEY || field > NF_URI_IMAGE ||
        (field == NF_URI_RELAY ? index >= nf_uri_relay_count(uri) : index != 0))
        return nf_status(NF_INVALID, "Invalid pairing URI field or index");
    const char *value = NULL;
    if (uri->kind == NF_URI_BUNKER) {
        const NostrNip46BunkerURI *u = &uri->value.bunker;
        if (field == NF_URI_PUBKEY) value = u->remote_signer_pubkey_hex;
        if (field == NF_URI_SECRET) value = u->secret;
        if (field == NF_URI_RELAY) value = u->relays[index];
    } else {
        const NostrNip46ConnectURI *u = &uri->value.connect;
        switch (field) {
        case NF_URI_PUBKEY: value = u->client_pubkey_hex; break;
        case NF_URI_RELAY: value = u->relays[index]; break;
        case NF_URI_SECRET: value = u->secret; break;
        case NF_URI_PERMS: value = u->perms_csv; break;
        case NF_URI_NAME: value = u->name; break;
        case NF_URI_URL: value = u->url; break;
        case NF_URI_IMAGE: value = u->image; break;
        }
    }
    if (value && !(*out = strdup(value))) return nf_status(NF_NO_MEMORY, "Allocation failed");
    return nf_status(NF_OK, NULL);
}

struct NfSigner {
    NostrNip46Session *session;
    uint32_t mode;
    bool paired;
    char *invite_uri;
};

static NfSigner *new_signer(uint32_t mode) {
    NfSigner *s = calloc(1, sizeof(*s));
    if (!s) return NULL;
    s->session = nostr_nip46_client_new();
    if (!s->session) { free(s); return NULL; }
    s->mode = mode;
    return s;
}

void NOSTR_FACADE_CALL nf_signer_free(NfSigner *s) {
    if (!s) return;
    nostr_nip46_session_free(s->session);
    if (s->invite_uri) secure_wipe(s->invite_uri, strlen(s->invite_uri));
    free(s->invite_uri);
    free(s);
}

int32_t NOSTR_FACADE_CALL nf_signer_bunker(const char *uri, const char *sk, uint32_t timeout, NfSigner **out) {
    if (out) *out = NULL;
    if (!out || !uri || strncmp(uri, "bunker://", 9))
        return nf_status(NF_INVALID, "Expected bunker URI and output");
    NfSigner *s = new_signer(NF_URI_BUNKER);
    if (!s) return nf_status(NF_NO_MEMORY, "Allocation failed");
    if ((sk && nostr_nip46_client_set_secret(s->session, sk)) ||
        nostr_nip46_client_connect(s->session, uri, NULL)) {
        nf_signer_free(s);
        return nf_status(NF_INVALID, "Invalid bunker URI or transport key");
    }
    if (timeout) nostr_nip46_client_set_timeout(s->session, timeout);
    *out = s;
    return nf_status(NF_OK, NULL);
}

bool nf_relay_url(const char *url) {
    return url && ((!strncmp(url, "ws://", 5) && url[5]) ||
                   (!strncmp(url, "wss://", 6) && url[6]));
}

int32_t NOSTR_FACADE_CALL nf_signer_invite(const char *const *relays, uint32_t count,
                                          const char *perms, const char *name,
                                          NfSigner **out, char **uri) {
    if (out) *out = NULL;
    if (uri) *uri = NULL;
    if (!out || !uri || !relays || !count)
        return nf_status(NF_INVALID, "Expected relay list and outputs");
    for (uint32_t i = 0; i < count; i++)
        if (!nf_relay_url(relays[i])) return nf_status(NF_INVALID, "Invalid relay URL");
    NfSigner *s = new_signer(NF_URI_NOSTRCONNECT);
    if (!s) return nf_status(NF_NO_MEMORY, "Allocation failed");
    if (nostr_nip46_client_new_qr_session(s->session, relays, count, perms, name, uri)) {
        nf_signer_free(s);
        return nf_status(NF_FAILED, "Could not create signer invite");
    }
    s->invite_uri = strdup(*uri);
    if (!s->invite_uri) {
        secure_wipe(*uri, strlen(*uri));
        free(*uri);
        *uri = NULL;
        nf_signer_free(s);
        return nf_status(NF_NO_MEMORY, "Allocation failed");
    }
    *out = s;
    return nf_status(NF_OK, NULL);
}

int32_t NOSTR_FACADE_CALL nf_signer_connect(NfSigner *s, const char *perms, char **out) {
    if (out) *out = NULL;
    if (!s || s->mode != NF_URI_BUNKER || s->paired || !out)
        return nf_status(NF_INVALID, "Expected an unpaired bunker session and output");
    if (nostr_nip46_client_connect_rpc(s->session, NULL, perms, out))
        return nf_status(NF_TRANSPORT, "Bunker connect RPC failed");
    s->paired = true;
    return nf_status(NF_OK, NULL);
}

int32_t NOSTR_FACADE_CALL nf_signer_await(NfSigner *s, uint32_t timeout, char **out) {
    if (out) *out = NULL;
    if (!s || s->mode != NF_URI_NOSTRCONNECT || s->paired || !out || !timeout)
        return nf_status(NF_INVALID, "Expected an unpaired invite, timeout and output");
    if (nostr_nip46_client_start(s->session))
        return nf_status(NF_TRANSPORT, "Could not start signer transport");
    /* Keep the invite token in native memory. */
    char *token = NULL;
    if (nostr_nip46_session_get_connect_token(s->session, &token) || !token)
        return nf_status(NF_FAILED, "No pairing token available");
    int rc = nostr_nip46_client_await_connect(s->session, token, timeout, out);
    secure_wipe(token, strlen(token));
    free(token);
    if (rc) return nf_status(NF_TRANSPORT, "Signer did not complete invite");
    s->paired = true;
    return nf_status(NF_OK, NULL);
}

int32_t NOSTR_FACADE_CALL nf_signer_get_public_key(NfSigner *s, char **out) {
    if (out) *out = NULL;
    if (!s || !s->paired || !out) return nf_status(NF_INVALID, "Expected paired signer and output");
    NostrNip46IdentityDiagnostic diag;
    if (!nostr_nip46_client_get_public_key_rpc_diagnostic(s->session, NULL, out, &diag))
        return nf_status(NF_OK, NULL);
    for (size_t i = 0; i < diag.relay_count; i++)
        if (diag.relays[i].reason[0]) return nf_status(NF_TRANSPORT, diag.relays[i].reason);
    return nf_status(NF_TRANSPORT, "Signer identity RPC failed");
}

int32_t NOSTR_FACADE_CALL nf_signer_sign(NfSigner *s, const char *json, char **out) {
    if (out) *out = NULL;
    if (!s || !s->paired || !json || !out)
        return nf_status(NF_INVALID, "Expected paired signer, unsigned JSON and output");
    return nostr_nip46_client_sign_event(s->session, json, out)
        ? nf_status(NF_TRANSPORT, "Signer sign RPC failed") : nf_status(NF_OK, NULL);
}

int32_t NOSTR_FACADE_CALL nf_signer_nip44_encrypt(NfSigner *s, const char *peer, const char *text, char **out) {
    if (out) *out = NULL;
    if (!s || !s->paired || !peer || !text || !out)
        return nf_status(NF_INVALID, "Expected paired signer, peer, plaintext and output");
    return nostr_nip46_client_nip44_encrypt_rpc(s->session, peer, text, out)
        ? nf_status(NF_TRANSPORT, "Signer encrypt RPC failed") : nf_status(NF_OK, NULL);
}

int32_t NOSTR_FACADE_CALL nf_signer_nip44_decrypt(NfSigner *s, const char *peer, const char *cipher, char **out) {
    if (out) *out = NULL;
    if (!s || !s->paired || !peer || !cipher || !out)
        return nf_status(NF_INVALID, "Expected paired signer, peer, ciphertext and output");
    return nostr_nip46_client_nip44_decrypt_rpc(s->session, peer, cipher, out)
        ? nf_status(NF_TRANSPORT, "Signer decrypt RPC failed") : nf_status(NF_OK, NULL);
}

static bool key32(const char *hex, uint8_t out[32]) {
    return hex && strlen(hex) == 64 && nostr_hex2bin(out, hex, 32);
}

int32_t NOSTR_FACADE_CALL nf_nip44_encrypt(const char *sk, const char *pk, const uint8_t *plain,
                                          uint32_t len, char **out) {
    if (out) *out = NULL;
    if (!plain || !len || !out) return nf_status(NF_INVALID, "Expected plaintext and output");
    uint8_t secret[32], peer[32];
    bool valid = key32(sk, secret) && key32(pk, peer);
    int rc = valid ? nostr_nip44_encrypt_v2(secret, peer, plain, len, out) : -1;
    secure_wipe(secret, sizeof(secret));
    if (!valid) return nf_status(NF_INVALID, "Expected hex keys");
    return rc ? nf_status(NF_FAILED, "NIP-44 encryption failed") : nf_status(NF_OK, NULL);
}

int32_t NOSTR_FACADE_CALL nf_nip44_decrypt(const char *sk, const char *pk, const char *cipher,
                                          uint8_t **out, uint32_t *len) {
    if (out) *out = NULL;
    if (len) *len = 0;
    if (!cipher || !out || !len) return nf_status(NF_INVALID, "Expected ciphertext and outputs");
    uint8_t secret[32], peer[32];
    size_t size = 0;
    bool valid = key32(sk, secret) && key32(pk, peer);
    int rc = valid ? nostr_nip44_decrypt_v2(secret, peer, cipher, out, &size) : -1;
    secure_wipe(secret, sizeof(secret));
    if (!valid) return nf_status(NF_INVALID, "Expected hex keys");
    if (rc) return nf_status(NF_FAILED, "NIP-44 decryption failed");
    *len = (uint32_t)size; /* NIP-44 v2 decoder limits plaintext to 65535 bytes. */
    return nf_status(NF_OK, NULL);
}

NostrEvent *nf_parse_event(const char *json, bool require_signed) {
    if (!json) return NULL;
    NostrEvent *event = nostr_event_new();
    if (!event) return NULL;
    bool signed_event = require_signed || nostr_json_has_key(json, "sig");
    NostrEventValidationStatus rc = signed_event
        ? nostr_event_deserialize_signed(event, json, NULL)
        : nostr_event_deserialize_unsigned(event, json, NULL);
    if (rc != NOSTR_EVENT_VALIDATION_OK ||
        (signed_event && nostr_event_validate(event, NULL) != NOSTR_EVENT_VALIDATION_OK)) {
        nostr_event_free(event);
        return NULL;
    }
    return event;
}

void NOSTR_FACADE_CALL nf_secret_free(void *p, uint32_t len) {
    if (p) secure_wipe(p, len);
    free(p);
}

/* Encoding v1: magic/version, client secret hex, remote signer hex (all
 * NUL bytes for an unpaired invite), then NUL-terminated nostrconnect URI. */
static const uint8_t invite_magic[] = {'N', 'F', 'I', 1};
enum { INVITE_KEY = sizeof(invite_magic), INVITE_REMOTE = INVITE_KEY + 64,
       INVITE_URI = INVITE_REMOTE + 64 };

int32_t NOSTR_FACADE_CALL nf_signer_invite_export(const NfSigner *s, uint8_t **out, uint32_t *len) {
    if (out) *out = NULL;
    if (len) *len = 0;
    if (!s || s->mode != NF_URI_NOSTRCONNECT || !out || !len)
        return nf_status(NF_INVALID, "Expected invite session and outputs");

    /* ABI 1 invite creation could emit a URI the native parser rejects
     * (e.g. duplicate relays). Do not emit an unrestorable blob for it. */
    const char *uri = s->invite_uri;
    NfUri *parsed = NULL;
    if (nf_uri_parse(uri, &parsed) != NF_OK)
        return nf_status(NF_INVALID, "Invite URI cannot be restored");
    nf_uri_free(parsed);

    char *sk = NULL, *remote = NULL;
    int32_t rc = NF_FAILED;
    if (nostr_nip46_session_get_secret(s->session, &sk) || !sk || strlen(sk) != 64 ||
        (s->paired && (nostr_nip46_session_get_remote_pubkey(s->session, &remote) ||
                       !remote || strlen(remote) != 64)))
        goto done;

    size_t uri_len = strlen(uri);
    if (uri_len >= UINT32_MAX - INVITE_URI) goto done;
    uint32_t size = INVITE_URI + (uint32_t)uri_len + 1;
    uint8_t *blob = calloc(1, size);
    if (!blob) { rc = NF_NO_MEMORY; goto done; }
    memcpy(blob, invite_magic, sizeof(invite_magic));
    memcpy(blob + INVITE_KEY, sk, 64);
    if (remote) memcpy(blob + INVITE_REMOTE, remote, 64);
    memcpy(blob + INVITE_URI, uri, uri_len + 1);
    *out = blob;
    *len = size;
    rc = NF_OK;

done:
    if (sk) secure_wipe(sk, strlen(sk));
    free(sk);
    free(remote);
    return nf_status(rc, rc == NF_OK ? NULL : "Could not export signer invite");
}

int32_t NOSTR_FACADE_CALL nf_signer_invite_import(const uint8_t *blob, uint32_t len,
                                                 NfSigner **out, char **out_uri) {
    if (out) *out = NULL;
    if (out_uri) *out_uri = NULL;
    if (!out || !out_uri || !blob || len <= INVITE_URI ||
        memcmp(blob, invite_magic, sizeof(invite_magic)) ||
        memchr(blob + INVITE_URI, 0, len - INVITE_URI) != blob + len - 1)
        return nf_status(NF_INVALID, "Invalid signer invite blob");

    const char *uri = (const char *)blob + INVITE_URI;
    char sk[65] = {0}, remote[65] = {0};
    memcpy(sk, blob + INVITE_KEY, 64);
    memcpy(remote, blob + INVITE_REMOTE, 64);
    bool paired = memcmp(remote, (char[64]){0}, 64) != 0;
    char *pk = strspn(sk, "0123456789abcdef") == 64 ? nostr_key_get_public(sk) : NULL;
    NfUri *parsed = NULL;
    NfSigner *s = NULL;
    int32_t rc = NF_INVALID;
    if (!pk || (paired && strspn(remote, "0123456789abcdef") != 64) ||
        nf_uri_parse(uri, &parsed) || parsed->kind != NF_URI_NOSTRCONNECT)
        goto done;
    const NostrNip46ConnectURI *u = &parsed->value.connect;
    if (!u->client_pubkey_hex || strcmp(pk, u->client_pubkey_hex) ||
        !u->secret || strspn(u->secret, "0123456789abcdef") != 32 ||
        strlen(u->secret) != 32 || !u->n_relays)
        goto done;
    for (size_t i = 0; i < u->n_relays; i++)
        if (!nf_relay_url(u->relays[i])) goto done;

    s = new_signer(NF_URI_NOSTRCONNECT);
    if (!s) { rc = NF_NO_MEMORY; goto done; }
    rc = NF_FAILED;
    if (nostr_nip46_client_set_secret(s->session, sk) ||
        nostr_nip46_client_connect(s->session, uri, NULL) ||
        (paired && nostr_nip46_client_set_signer_pubkey(s->session, remote)))
        goto done;
    s->invite_uri = strdup(uri);
    if (!s->invite_uri || !(*out_uri = strdup(uri))) { rc = NF_NO_MEMORY; goto done; }
    s->paired = paired;
    *out = s;
    s = NULL;
    rc = NF_OK;

done:
    secure_wipe(sk, sizeof(sk));
    free(pk);
    nf_uri_free(parsed);
    nf_signer_free(s);
    return nf_status(rc, rc == NF_OK ? NULL : "Could not import signer invite");
}

static int32_t serialize_owned_event(NostrEvent *event, char **out) {
    if (!event) return nf_status(NF_FAILED, "Could not process gift wrap");
    *out = nostr_event_serialize_compact(event);
    nostr_event_free(event);
    return *out ? nf_status(NF_OK, NULL) : nf_status(NF_FAILED, "Could not serialize event");
}

int32_t NOSTR_FACADE_CALL nf_nip59_wrap(const char *json, const char *pk, char **out) {
    if (out) *out = NULL;
    if (!json || !pk || !out) return nf_status(NF_INVALID, "Expected event, recipient and output");
    NostrEvent *inner = nf_parse_event(json, false);
    if (!inner) return nf_status(NF_INVALID, "Invalid inner event");
    NostrEvent *wrap = nostr_nip59_wrap(inner, pk, NULL);
    nostr_event_free(inner);
    return serialize_owned_event(wrap, out);
}

int32_t NOSTR_FACADE_CALL nf_nip59_unwrap(const char *json, const char *sk, char **out) {
    if (out) *out = NULL;
    if (!json || !sk || !out) return nf_status(NF_INVALID, "Expected wrap, key and output");
    NostrEvent *wrap = nf_parse_event(json, true);
    if (!wrap) return nf_status(NF_INVALID, "Invalid gift wrap event");
    NostrEvent *inner = nostr_nip59_unwrap(wrap, sk);
    nostr_event_free(wrap);
    return serialize_owned_event(inner, out);
}

int32_t NOSTR_FACADE_CALL nf_nip17_wrap(const char *sk, const char *pk, const char *text, char **out) {
    if (out) *out = NULL;
    if (!sk || !pk || !text || !out) return nf_status(NF_INVALID, "Expected keys, message and output");
    return serialize_owned_event(nostr_nip17_wrap_dm(sk, pk, text), out);
}

int32_t NOSTR_FACADE_CALL nf_nip17_unwrap(const char *json, const char *sk, char **text, char **sender) {
    if (text) *text = NULL;
    if (sender) *sender = NULL;
    if (!json || !sk || !text || text == sender)
        return nf_status(NF_INVALID, "Expected wrap, key and distinct outputs");
    NostrEvent *wrap = nf_parse_event(json, true);
    if (!wrap) return nf_status(NF_INVALID, "Invalid gift wrap event");
    int rc = nostr_nip17_decrypt_dm(wrap, sk, text, sender);
    nostr_event_free(wrap);
    return rc ? nf_status(NF_FAILED, "NIP-17 unwrap failed") : nf_status(NF_OK, NULL);
}

static NostrEvent *parse_remote_seal(const char *json) {
    NostrEvent *seal = nostr_nip17_parse_seal_plaintext(json);
    if (seal && nostr_tags_size(nostr_event_get_tags(seal)) != 0) {
        nostr_event_free(seal);
        return NULL;
    }
    return seal;
}

static bool recipient_key(const char *key) {
    return key && strspn(key, "0123456789abcdef") == 64 && key[64] == '\0';
}

int32_t NOSTR_FACADE_CALL nf_nip59_verify_seal(const char *wrap_json, const char *recipient,
                                              const char *seal_json, char **out) {
    if (out) *out = NULL;
    if (!wrap_json || !recipient_key(recipient) || !seal_json || !out)
        return nf_status(NF_INVALID, "Expected gift wrap, recipient, seal and output");
    NostrEvent *wrap = nostr_event_new();
    if (!wrap) return nf_status(NF_NO_MEMORY, "Allocation failed");
    bool valid = nostr_event_deserialize_signed(wrap, wrap_json, NULL) == NOSTR_EVENT_VALIDATION_OK &&
        nostr_nip17_validate_gift_wrap(wrap) && nostr_nip17_names_recipient(wrap, recipient);
    nostr_event_free(wrap);
    if (!valid) return nf_status(NF_INVALID, "Invalid gift wrap for recipient");
    NostrEvent *seal = parse_remote_seal(seal_json);
    if (!seal) return nf_status(NF_INVALID, "Invalid decrypted seal");
    return serialize_owned_event(seal, out);
}

int32_t NOSTR_FACADE_CALL nf_nip59_verify_rumor(const char *seal_json, const char *recipient,
                                               uint32_t expected_kind, const char *rumor_json,
                                               char **out) {
    if (out) *out = NULL;
    if (!seal_json || !recipient_key(recipient) || expected_kind > UINT16_MAX || !rumor_json || !out)
        return nf_status(NF_INVALID, "Expected seal, recipient, rumor kind, rumor and output");
    NostrEvent *seal = parse_remote_seal(seal_json);
    if (!seal) return nf_status(NF_INVALID, "Invalid decrypted seal");
    NostrEvent *rumor = nostr_nip17_parse_rumor_plaintext(rumor_json);
    bool valid = rumor && (uint32_t)nostr_event_get_kind(rumor) == expected_kind &&
        nostr_nip17_rumor_matches(rumor, seal, recipient);
    nostr_event_free(seal);
    if (!valid) {
        nostr_event_free(rumor);
        return nf_status(NF_INVALID, "Invalid decrypted rumor for recipient and seal");
    }
    return serialize_owned_event(rumor, out);
}

int32_t NOSTR_FACADE_CALL nf_nip11_fetch(const char *url, char **out) {
    if (out) *out = NULL;
    if (!nf_relay_url(url) || !out) return nf_status(NF_INVALID, "Expected WebSocket URL and output");
    bool secure = !strncmp(url, "wss://", 6);
    const char *scheme = secure ? "https" : "http";
    const char *authority = url + (secure ? 3 : 2);
    size_t size = strlen(scheme) + strlen(authority) + 1;
    char *http = malloc(size);
    if (!http) return nf_status(NF_NO_MEMORY, "Allocation failed");
    snprintf(http, size, "%s%s", scheme, authority);
    RelayInformationDocument *info = nostr_nip11_fetch_info(http);
    free(http);
    if (!info) return nf_status(NF_TRANSPORT, "NIP-11 document unavailable");
    *out = nostr_nip11_build_info_json(info);
    nostr_nip11_free_info(info);
    return *out ? nf_status(NF_OK, NULL) : nf_status(NF_FAILED, "Could not serialize NIP-11 document");
}
