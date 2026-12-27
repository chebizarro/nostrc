#ifndef NOSTR_FACADE_H
#define NOSTR_FACADE_H

#include <stdint.h>
#include <nostr/facade/export.h>

#ifdef _WIN32
# define NOSTR_FACADE_CALL __cdecl
#else
# define NOSTR_FACADE_CALL
#endif
#define NF_API NOSTR_FACADE_API

#ifdef __cplusplus
extern "C" {
#endif

#define NF_ABI_VERSION UINT32_C(2)
#define NF_OK           0
#define NF_INVALID     -1
#define NF_FAILED      -2
#define NF_NO_MEMORY   -3
#define NF_TRANSPORT   -4

typedef struct NfUri NfUri;
typedef struct NfSigner NfSigner;
typedef struct NfRelay NfRelay;

/* All char* input is NUL-terminated UTF-8 (keys are 64 hex digits).
 * Successful char** output is allocated UTF-8; release it with nf_free,
 * never with the caller's CRT. Output pointers are NULL on failure.
 * All handle operations must be serialized by the caller per handle.
 * Separate handles may be used concurrently. */
NF_API uint32_t NOSTR_FACADE_CALL nf_abi_version(void);
/* Borrowed UTF-8 for this thread only, until its next status-returning call.
 * Empty after success. Copy it before leaving the calling thread. */
NF_API const char *NOSTR_FACADE_CALL nf_last_error(void);
NF_API void NOSTR_FACADE_CALL nf_free(void *p);

#define NF_URI_BUNKER       1
#define NF_URI_NOSTRCONNECT 2
#define NF_URI_PUBKEY       1
#define NF_URI_RELAY        2
#define NF_URI_SECRET       3
#define NF_URI_PERMS        4
#define NF_URI_NAME         5
#define NF_URI_URL          6
#define NF_URI_IMAGE        7

NF_API int32_t NOSTR_FACADE_CALL nf_uri_parse(const char *, NfUri **out);
NF_API uint32_t NOSTR_FACADE_CALL nf_uri_kind(const NfUri *);
NF_API uint32_t NOSTR_FACADE_CALL nf_uri_relay_count(const NfUri *);
/* Index is zero except for NF_URI_RELAY. An absent optional value succeeds
 * with NULL. NF_URI_SECRET output is sensitive, as is the input URI. */
NF_API int32_t NOSTR_FACADE_CALL nf_uri_get(const NfUri *, uint32_t field,
                                          uint32_t index, char **out);
NF_API void NOSTR_FACADE_CALL nf_uri_free(NfUri *);

/* Blocking I/O: run signer operations off the UI thread. A signer handle is
 * configured once, via bunker or invite. The transport key for bunker may be
 * NULL (generate an ephemeral one). An invite owns a fresh ephemeral key.
 * Do not display the invite until ready to await the signer; peers that
 * answer before the native waiter is armed may need a new invite. Free only
 * after in-flight calls return. No managed callbacks on signer operations. */
NF_API int32_t NOSTR_FACADE_CALL nf_signer_bunker(const char *uri, const char *transport_sk,
                                                 uint32_t timeout_ms, NfSigner **out);
NF_API int32_t NOSTR_FACADE_CALL nf_signer_invite(const char *const *relays, uint32_t count,
                                                 const char *perms, const char *name,
                                                 NfSigner **out, char **out_uri);
NF_API int32_t NOSTR_FACADE_CALL nf_signer_connect(NfSigner *, const char *perms, char **out);
NF_API int32_t NOSTR_FACADE_CALL nf_signer_await(NfSigner *, uint32_t timeout_ms, char **out_signer_pk);
NF_API int32_t NOSTR_FACADE_CALL nf_signer_get_public_key(NfSigner *, char **out_user_pk);
NF_API int32_t NOSTR_FACADE_CALL nf_signer_sign(NfSigner *, const char *unsigned_json, char **out);
NF_API int32_t NOSTR_FACADE_CALL nf_signer_nip44_encrypt(NfSigner *, const char *peer, const char *text, char **out);
NF_API int32_t NOSTR_FACADE_CALL nf_signer_nip44_decrypt(NfSigner *, const char *peer, const char *cipher, char **out);
NF_API void NOSTR_FACADE_CALL nf_signer_free(NfSigner *);

/* NIP-44 plaintext is bytes, not a C string. Free output with nf_free. */
NF_API int32_t NOSTR_FACADE_CALL nf_nip44_encrypt(const char *sk, const char *pk,
                                                 const uint8_t *, uint32_t len, char **out);
NF_API int32_t NOSTR_FACADE_CALL nf_nip44_decrypt(const char *sk, const char *pk, const char *cipher,
                                                 uint8_t **out, uint32_t *out_len);
/* NIP-59 returns the inner event, not an authenticated DM identity. Use
 * NIP-17 unwrap for DM author and recipient binding. */
NF_API int32_t NOSTR_FACADE_CALL nf_nip59_wrap(const char *event_json, const char *recipient, char **out);
NF_API int32_t NOSTR_FACADE_CALL nf_nip59_unwrap(const char *wrap_json, const char *sk, char **out);
NF_API int32_t NOSTR_FACADE_CALL nf_nip17_wrap(const char *sk, const char *recipient, const char *text, char **out);
NF_API int32_t NOSTR_FACADE_CALL nf_nip17_unwrap(const char *wrap_json, const char *sk,
                                                char **out_text, char **out_sender);
NF_API int32_t NOSTR_FACADE_CALL nf_nip11_fetch(const char *relay_url, char **out_json);

/* ABI 2: invite state is secret, unencrypted and unauthenticated. Store it
 * only with authenticated protection (e.g. per-user DPAPI); never log it or
 * import it from a peer. Release exported blobs with nf_secret_free and wipe
 * caller copies after use. Pass the original byte length to nf_secret_free.
 * Import does not access relays. For pending invites, await as usual;
 * completed pairings can issue RPCs without another await. Import returns the
 * original invite URI and does not replay a missed connect reply.
 * The URI is also secret; wipe and free it with nf_secret_free(uri, strlen(uri)). */
NF_API int32_t NOSTR_FACADE_CALL nf_signer_invite_export(const NfSigner *, uint8_t **out_blob,
                                                        uint32_t *out_len);
NF_API int32_t NOSTR_FACADE_CALL nf_signer_invite_import(const uint8_t *blob, uint32_t len,
                                                        NfSigner **out, char **out_uri);
NF_API void NOSTR_FACADE_CALL nf_secret_free(void *, uint32_t len);

/* ABI 2: validate plaintext from a trusted external NIP-44 decryptor.
 * Check the signed kind-1059 wrap and its recipient, then the signed kind-13
 * seal with empty tags. Use the canonical seal output for the second decrypt
 * and pass that seal back when verifying the resulting unsigned rumor. The
 * rumor must declare its canonical ID, have the selected kind, match the seal
 * author and include a p tag for recipient. These functions do not decrypt or
 * prove that plaintext came from a particular ciphertext; callers must feed
 * the matching decrypt results and enforce their application author, tag,
 * timestamp and payload policy. Output is compact event JSON, freed by nf_free. */
NF_API int32_t NOSTR_FACADE_CALL nf_nip59_verify_seal(const char *wrap_json, const char *recipient,
                                                     const char *seal_json, char **out);
NF_API int32_t NOSTR_FACADE_CALL nf_nip59_verify_rumor(const char *seal_json, const char *recipient,
                                                      uint32_t expected_kind, const char *rumor_json,
                                                      char **out);

#define NF_EVENT  1 /* text = verified event JSON */
#define NF_EOSE   2 /* text and id = NULL */
#define NF_CLOSED 3 /* text = reason */
#define NF_OK_FRAME 4 /* id = event id; accepted = 0 or 1; text = reason */
#define NF_AUTH   5 /* text = challenge; generation identifies the challenge */

/* Relay callbacks run on native worker threads, serialized per handle,
 * possibly before a call other than new() returns. Strings are borrowed only
 * during the callback. Copy/enqueue to your dispatcher and return promptly.
 * Never call a relay handle API or wait for transport work from a callback.
 * Do not let managed exceptions cross the ABI. Root the callback and context
 * until nf_relay_free returns; free disables delivery and drains in-flight
 * callbacks before returning. There is no cross-frame ordering guarantee
 * between the subscription worker and relay-level OK/AUTH worker. */
typedef void (NOSTR_FACADE_CALL *NfRelayCallback)(void *context, uint32_t frame,
    const char *id, uint32_t accepted, const char *text, uint64_t generation);

NF_API int32_t NOSTR_FACADE_CALL nf_relay_new(const char *relay_url, NfRelayCallback,
                                            void *context, NfRelay **out);
NF_API int32_t NOSTR_FACADE_CALL nf_relay_connect(NfRelay *, uint32_t timeout_ms);
/* One active subscription per handle; replace it with unsubscribe/subscribe.
 * filter_json is one NIP-01 filter object, requiring a kind and a selector
 * (ids, authors, or a tag). Reconnect/backfill and dedup are owned by the pool. */
NF_API int32_t NOSTR_FACADE_CALL nf_relay_subscribe(NfRelay *, const char *filter_json);
NF_API void NOSTR_FACADE_CALL nf_relay_unsubscribe(NfRelay *);
/* Publish returns success only on a positive relay OK. AUTH success means
 * queued, not accepted; await its correlated OK before reissuing a REQ. */
NF_API int32_t NOSTR_FACADE_CALL nf_relay_publish(NfRelay *, const char *signed_json, uint32_t timeout_ms);
NF_API int32_t NOSTR_FACADE_CALL nf_relay_auth(NfRelay *, const char *signed_json, uint64_t generation);
NF_API void NOSTR_FACADE_CALL nf_relay_free(NfRelay *);

#ifdef __cplusplus
}
#endif
#undef NF_API
#endif
