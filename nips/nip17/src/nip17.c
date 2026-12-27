/**
 * NIP-17: Private Direct Messages
 *
 * Three-layer encryption: Rumor -> Seal -> Gift Wrap
 */

#include "nostr/nip17/nip17.h"
#include "nostr/nip44/nip44.h"
#include "nostr-event.h"
#include "nostr-tag.h"
#include "nostr-kinds.h"
#include "nostr-keys.h"
#include "nostr-utils.h"
#include "secure_buf.h"

#include <openssl/rand.h>

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Max randomization window for gift wrap timestamp (2 days in seconds) */
#define GW_TIME_WINDOW (2 * 24 * 60 * 60)

/**
 * Get current unix timestamp
 */
static int64_t get_current_time(void) {
    return (int64_t)time(NULL);
}

/* free() for a string that held secret material. */
static void free_wiped(char *s) {
    if (!s) return;
    secure_wipe(s, strlen(s));
    free(s);
}

/**
 * A created_at uniformly within the two days before now, strictly in the
 * past, from OpenSSL's CSPRNG (rejection sampling: no modulo bias).
 * Returns -1 when randomness is unavailable: there is no fallback, since the
 * real time is what the seal and the wrap hide.
 */
static int get_randomized_time(int64_t *out) {
    int64_t now = get_current_time();
    if (now < GW_TIME_WINDOW) return -1;
    const uint64_t span = UINT64_C(1) << 32;
    const uint64_t limit = span - (span % GW_TIME_WINDOW);
    for (int attempt = 0; attempt < 64; attempt++) {
        unsigned char b[4];
        if (RAND_bytes(b, (int)sizeof(b)) != 1) return -1;
        uint32_t r = ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) |
                     ((uint32_t)b[2] << 8) | (uint32_t)b[3];
        if ((uint64_t)r < limit) {
            *out = now - 1 - (int64_t)(r % GW_TIME_WINDOW);
            return 0;
        }
    }
    return -1;
}

NostrEvent *nostr_nip17_create_rumor(const char *sender_pubkey_hex,
                                      const char *recipient_pubkey_hex,
                                      const char *content,
                                      int64_t created_at) {
    if (!sender_pubkey_hex || !recipient_pubkey_hex || !content) {
        return NULL;
    }

    NostrEvent *rumor = nostr_event_new();
    if (!rumor) return NULL;

    nostr_event_set_kind(rumor, NOSTR_KIND_DIRECT_MESSAGE);
    nostr_event_set_pubkey(rumor, sender_pubkey_hex);
    nostr_event_set_content(rumor, content);
    nostr_event_set_created_at(rumor, created_at ? created_at : get_current_time());

    /* Add p-tag for recipient */
    NostrTag *ptag = nostr_tag_new("p", recipient_pubkey_hex, NULL);
    if (!ptag) {
        nostr_event_free(rumor);
        return NULL;
    }

    NostrTags *tags = nostr_tags_new(1, ptag);
    if (!tags) {
        nostr_tag_free(ptag);
        nostr_event_free(rumor);
        return NULL;
    }

    nostr_event_set_tags(rumor, tags);

    /* The caller may still add tags before assigning its id. create_seal()
     * supplies the canonical wire id without mutating this unsigned template. */
    return rumor;
}

NostrEvent *nostr_nip17_create_seal(NostrEvent *rumor,
                                     const char *sender_sk_hex,
                                     const char *recipient_pubkey_hex) {
    if (!rumor || !sender_sk_hex || !recipient_pubkey_hex) {
        return NULL;
    }

    int64_t seal_at = 0;
    if (get_randomized_time(&seal_at) != 0) return NULL;

    /* Accept an unsigned in-memory template, but never emit an id-less rumor
     * or silently replace a mismatched declared id. Borrow the canonical id
     * for serialization without mutating the caller's event/ownership. */
    char canonical_id[65];
    if (rumor->sig || (rumor->id
            ? nostr_event_validate_id(rumor, canonical_id)
            : nostr_event_compute_id(rumor, canonical_id)) != NOSTR_EVENT_VALIDATION_OK)
        return NULL;
    NostrEvent wire_rumor = *rumor;
    wire_rumor.id = canonical_id;
    char *rumor_json = nostr_event_serialize_compact(&wire_rumor);
    if (!rumor_json) return NULL;

    /* Convert keys to binary for NIP-44 */
    unsigned char sender_sk[32];
    unsigned char recipient_pk[32];

    if (!nostr_hex2bin(sender_sk, sender_sk_hex, 32)) {
        free(rumor_json);
        return NULL;
    }

    if (!nostr_hex2bin(recipient_pk, recipient_pubkey_hex, 32)) {
        secure_wipe(sender_sk, sizeof(sender_sk));
        free(rumor_json);
        return NULL;
    }

    /* Encrypt rumor JSON with NIP-44 */
    char *encrypted = NULL;
    int rc = nostr_nip44_encrypt_v2(sender_sk, recipient_pk,
                                     (const uint8_t *)rumor_json,
                                     strlen(rumor_json),
                                     &encrypted);

    secure_wipe(sender_sk, sizeof(sender_sk));
    free_wiped(rumor_json);

    if (rc != 0 || !encrypted) {
        return NULL;
    }

    /* Create seal event */
    NostrEvent *seal = nostr_event_new();
    if (!seal) {
        free(encrypted);
        return NULL;
    }

    /* Get sender pubkey from secret key */
    char *sender_pubkey = nostr_key_get_public(sender_sk_hex);
    if (!sender_pubkey) {
        free(encrypted);
        nostr_event_free(seal);
        return NULL;
    }

    nostr_event_set_kind(seal, NOSTR_KIND_SEAL);
    nostr_event_set_pubkey(seal, sender_pubkey);
    nostr_event_set_content(seal, encrypted);
    nostr_event_set_created_at(seal, seal_at);

    free(sender_pubkey);
    free(encrypted);

    /* Sign the seal with sender's key */
    if (nostr_event_sign(seal, sender_sk_hex) != 0) {
        nostr_event_free(seal);
        return NULL;
    }

    return seal;
}

NostrEvent *nostr_nip17_create_gift_wrap(NostrEvent *seal,
                                          const char *recipient_pubkey_hex) {
    if (!seal || !recipient_pubkey_hex) {
        return NULL;
    }

    int64_t wrap_at = 0;
    if (get_randomized_time(&wrap_at) != 0) return NULL;

    /* Generate ephemeral keypair */
    char *ephemeral_sk = nostr_key_generate_private();
    if (!ephemeral_sk) return NULL;

    char *ephemeral_pk = nostr_key_get_public(ephemeral_sk);
    if (!ephemeral_pk) {
        free_wiped(ephemeral_sk);
        return NULL;
    }

    /* Serialize seal to JSON */
    char *seal_json = nostr_event_serialize_compact(seal);
    if (!seal_json) {
        free_wiped(ephemeral_sk);
        free(ephemeral_pk);
        return NULL;
    }

    /* Convert keys to binary for NIP-44 */
    unsigned char eph_sk[32];
    unsigned char recipient_pk[32];

    if (!nostr_hex2bin(eph_sk, ephemeral_sk, 32)) {
        secure_wipe(eph_sk, sizeof(eph_sk));
        free_wiped(ephemeral_sk);
        free(ephemeral_pk);
        free(seal_json);
        return NULL;
    }

    if (!nostr_hex2bin(recipient_pk, recipient_pubkey_hex, 32)) {
        secure_wipe(eph_sk, sizeof(eph_sk));
        free_wiped(ephemeral_sk);
        free(ephemeral_pk);
        free(seal_json);
        return NULL;
    }

    /* Encrypt seal JSON with NIP-44 using ephemeral key */
    char *encrypted = NULL;
    int rc = nostr_nip44_encrypt_v2(eph_sk, recipient_pk,
                                     (const uint8_t *)seal_json,
                                     strlen(seal_json),
                                     &encrypted);

    secure_wipe(eph_sk, sizeof(eph_sk));
    free(seal_json);

    if (rc != 0 || !encrypted) {
        free_wiped(ephemeral_sk);
        free(ephemeral_pk);
        return NULL;
    }

    /* Create gift wrap event */
    NostrEvent *gift_wrap = nostr_event_new();
    if (!gift_wrap) {
        free_wiped(ephemeral_sk);
        free(ephemeral_pk);
        free(encrypted);
        return NULL;
    }

    nostr_event_set_kind(gift_wrap, NOSTR_KIND_GIFT_WRAP);
    nostr_event_set_pubkey(gift_wrap, ephemeral_pk);
    nostr_event_set_content(gift_wrap, encrypted);
    nostr_event_set_created_at(gift_wrap, wrap_at);

    free(encrypted);

    /* Add p-tag for recipient */
    NostrTag *ptag = nostr_tag_new("p", recipient_pubkey_hex, NULL);
    if (!ptag) {
        free_wiped(ephemeral_sk);
        free(ephemeral_pk);
        nostr_event_free(gift_wrap);
        return NULL;
    }

    NostrTags *tags = nostr_tags_new(1, ptag);
    if (!tags) {
        nostr_tag_free(ptag);
        free_wiped(ephemeral_sk);
        free(ephemeral_pk);
        nostr_event_free(gift_wrap);
        return NULL;
    }

    nostr_event_set_tags(gift_wrap, tags);

    /* Sign with ephemeral key */
    if (nostr_event_sign(gift_wrap, ephemeral_sk) != 0) {
        free_wiped(ephemeral_sk);
        free(ephemeral_pk);
        nostr_event_free(gift_wrap);
        return NULL;
    }

    free_wiped(ephemeral_sk);
    free(ephemeral_pk);

    return gift_wrap;
}

NostrEvent *nostr_nip17_wrap_dm(const char *sender_sk_hex,
                                 const char *recipient_pubkey_hex,
                                 const char *content) {
    if (!sender_sk_hex || !recipient_pubkey_hex || !content) {
        return NULL;
    }

    /* Get sender pubkey */
    char *sender_pubkey = nostr_key_get_public(sender_sk_hex);
    if (!sender_pubkey) return NULL;

    /* Create rumor */
    NostrEvent *rumor = nostr_nip17_create_rumor(sender_pubkey, recipient_pubkey_hex,
                                                  content, 0);
    free(sender_pubkey);
    if (!rumor) return NULL;

    /* Create seal */
    NostrEvent *seal = nostr_nip17_create_seal(rumor, sender_sk_hex, recipient_pubkey_hex);
    nostr_event_free(rumor);
    if (!seal) return NULL;

    /* Create gift wrap */
    NostrEvent *gift_wrap = nostr_nip17_create_gift_wrap(seal, recipient_pubkey_hex);
    nostr_event_free(seal);

    return gift_wrap;
}

NostrEvent *nostr_nip17_unwrap_gift_wrap(NostrEvent *gift_wrap,
                                          const char *recipient_sk_hex) {
    if (!gift_wrap || !recipient_sk_hex) {
        return NULL;
    }

    if (!nostr_nip17_validate_gift_wrap(gift_wrap)) {
        return NULL;
    }

    const char *encrypted = nostr_event_get_content(gift_wrap);
    const char *sender_pk_hex = nostr_event_get_pubkey(gift_wrap);

    if (!encrypted || !sender_pk_hex) {
        return NULL;
    }

    /* Convert keys to binary */
    unsigned char recipient_sk[32];
    unsigned char sender_pk[32];

    if (!nostr_hex2bin(recipient_sk, recipient_sk_hex, 32)) {
        return NULL;
    }

    if (!nostr_hex2bin(sender_pk, sender_pk_hex, 32)) {
        secure_wipe(recipient_sk, sizeof recipient_sk); /* LN-10 */
        return NULL;
    }

    /* Decrypt with NIP-44 */
    uint8_t *decrypted = NULL;
    size_t decrypted_len = 0;

    int rc = nostr_nip44_decrypt_v2(recipient_sk, sender_pk,
                                     encrypted, &decrypted, &decrypted_len);

    secure_wipe(recipient_sk, sizeof recipient_sk); /* LN-10: non-elidable */

    if (rc != 0 || !decrypted) {
        return NULL;
    }

    /* Parse seal event from JSON */
    NostrEvent *seal = nostr_event_new();
    if (!seal) {
        free(decrypted);
        return NULL;
    }

    /* Null-terminate the decrypted content */
    char *json = malloc(decrypted_len + 1);
    if (!json) {
        free(decrypted);
        nostr_event_free(seal);
        return NULL;
    }
    memcpy(json, decrypted, decrypted_len);
    json[decrypted_len] = '\0';
    free(decrypted);

    NostrEventValidationStatus status =
        nostr_event_deserialize_signed(seal, json, NULL);
    free(json);
    if (status != NOSTR_EVENT_VALIDATION_OK ||
        nostr_event_get_kind(seal) != NOSTR_KIND_SEAL ||
        nostr_event_validate(seal, NULL) != NOSTR_EVENT_VALIDATION_OK) {
        nostr_event_free(seal);
        return NULL;
    }

    return seal;
}

NostrEvent *nostr_nip17_unwrap_seal(NostrEvent *seal,
                                     const char *recipient_sk_hex) {
    if (!seal || !recipient_sk_hex) {
        return NULL;
    }

    if (nostr_event_get_kind(seal) != NOSTR_KIND_SEAL ||
        nostr_event_validate(seal, NULL) != NOSTR_EVENT_VALIDATION_OK) {
        return NULL;
    }

    const char *encrypted = nostr_event_get_content(seal);
    const char *sender_pk_hex = nostr_event_get_pubkey(seal);

    if (!encrypted || !sender_pk_hex) {
        return NULL;
    }

    /* Convert keys to binary */
    unsigned char recipient_sk[32];
    unsigned char sender_pk[32];

    if (!nostr_hex2bin(recipient_sk, recipient_sk_hex, 32)) {
        return NULL;
    }

    if (!nostr_hex2bin(sender_pk, sender_pk_hex, 32)) {
        secure_wipe(recipient_sk, sizeof recipient_sk); /* LN-10 */
        return NULL;
    }

    /* Decrypt with NIP-44 */
    uint8_t *decrypted = NULL;
    size_t decrypted_len = 0;

    int rc = nostr_nip44_decrypt_v2(recipient_sk, sender_pk,
                                     encrypted, &decrypted, &decrypted_len);

    secure_wipe(recipient_sk, sizeof recipient_sk); /* LN-10: non-elidable */

    if (rc != 0 || !decrypted) {
        return NULL;
    }

    /* Parse rumor event from JSON */
    NostrEvent *rumor = nostr_event_new();
    if (!rumor) {
        secure_wipe(decrypted, decrypted_len); /* LN-10: plaintext DM */
        free(decrypted);
        return NULL;
    }

    /* Null-terminate the decrypted content */
    char *json = malloc(decrypted_len + 1);
    if (!json) {
        secure_wipe(decrypted, decrypted_len);
        free(decrypted);
        nostr_event_free(rumor);
        return NULL;
    }
    memcpy(json, decrypted, decrypted_len);
    json[decrypted_len] = '\0';
    secure_wipe(decrypted, decrypted_len);
    free(decrypted);

    if (nostr_event_deserialize_unsigned(rumor, json, NULL) !=
        NOSTR_EVENT_VALIDATION_OK) {
        secure_wipe(json, decrypted_len);
        free(json);
        nostr_event_free(rumor);
        return NULL;
    }
    secure_wipe(json, decrypted_len);
    free(json);

    /* A wire rumor must declare its canonical identity. Computing an absent
     * id locally would hide malformed output from independent peers. */
    NostrEventValidationStatus status = nostr_event_validate_id(rumor, NULL);
    if (status != NOSTR_EVENT_VALIDATION_OK) {
        nostr_event_free(rumor);
        return NULL;
    }

    return rumor;
}

/* A group rumor may name several recipients. The key opening the envelope
 * must be one of them; successful decryption alone does not bind the tag. */
static bool rumor_names_recipient(NostrEvent *rumor, const char *recipient_sk_hex) {
    char *pubkey = nostr_key_get_public(recipient_sk_hex);
    if (!pubkey) return false;
    NostrTags *tags = nostr_event_get_tags(rumor);
    bool found = false;
    for (size_t i = 0; tags && i < nostr_tags_size(tags); i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        const char *key = nostr_tag_get(tag, 0);
        const char *value = nostr_tag_get(tag, 1);
        if (key && value && !strcmp(key, "p") && !strcmp(value, pubkey)) {
            found = true;
            break;
        }
    }
    free(pubkey);
    return found;
}

int nostr_nip17_decrypt_dm(NostrEvent *gift_wrap,
                            const char *recipient_sk_hex,
                            char **content_out,
                            char **sender_pubkey_out) {
    return nostr_nip17_decrypt_dm_ex(gift_wrap, recipient_sk_hex, content_out,
                                     sender_pubkey_out, NULL);
}

int nostr_nip17_decrypt_dm_ex(NostrEvent *gift_wrap,
                               const char *recipient_sk_hex,
                               char **content_out,
                               char **sender_pubkey_out,
                               int64_t *rumor_created_at_out) {
    if (!gift_wrap || !recipient_sk_hex || !content_out) {
        return -EINVAL;
    }

    *content_out = NULL;
    if (sender_pubkey_out) *sender_pubkey_out = NULL;
    if (rumor_created_at_out) *rumor_created_at_out = 0;

    /* Unwrap gift wrap to get seal */
    NostrEvent *seal = nostr_nip17_unwrap_gift_wrap(gift_wrap, recipient_sk_hex);
    if (!seal) {
        return -EINVAL;
    }

    /* Validate seal signature */
    if (!nostr_event_check_signature(seal)) {
        nostr_event_free(seal);
        return -EINVAL;
    }

    /* Unwrap seal to get rumor */
    NostrEvent *rumor = nostr_nip17_unwrap_seal(seal, recipient_sk_hex);
    if (!rumor) {
        nostr_event_free(seal);
        return -EINVAL;
    }

    /* Validate: seal pubkey must match rumor pubkey (prevents sender spoofing) */
    const char *seal_pk = nostr_event_get_pubkey(seal);
    const char *rumor_pk = nostr_event_get_pubkey(rumor);

    if (!seal_pk || !rumor_pk || strcmp(seal_pk, rumor_pk) != 0 ||
        !rumor_names_recipient(rumor, recipient_sk_hex)) {
        nostr_event_free(seal);
        nostr_event_free(rumor);
        return -EINVAL;
    }

    /* Extract content */
    const char *content = nostr_event_get_content(rumor);
    if (!content) {
        nostr_event_free(seal);
        nostr_event_free(rumor);
        return -EINVAL;
    }

    *content_out = strdup(content);
    if (!*content_out) {
        nostr_event_free(seal);
        nostr_event_free(rumor);
        return -ENOMEM;
    }

    if (sender_pubkey_out) {
        *sender_pubkey_out = strdup(rumor_pk);
    }
    if (rumor_created_at_out) {
        *rumor_created_at_out = nostr_event_get_created_at(rumor);
    }

    nostr_event_free(seal);
    nostr_event_free(rumor);

    return 0;
}

bool nostr_nip17_validate_gift_wrap(NostrEvent *gift_wrap) {
    if (!gift_wrap) return false;

    /* Check kind */
    if (nostr_event_get_kind(gift_wrap) != NOSTR_KIND_GIFT_WRAP) {
        return false;
    }

    /* Bind the declared id and verify the signature in one pass. */
    if (nostr_event_validate(gift_wrap, NULL) != NOSTR_EVENT_VALIDATION_OK) {
        return false;
    }

    /* Check for p-tag */
    NostrTags *tags = nostr_event_get_tags(gift_wrap);
    if (!tags || nostr_tags_size(tags) == 0) {
        return false;
    }

    NostrTag *prefix = nostr_tag_new("p", NULL);
    NostrTag *ptag = nostr_tags_get_first(tags, prefix);
    nostr_tag_free(prefix);

    if (!ptag) {
        return false;
    }

    return true;
}

bool nostr_nip17_validate_seal(NostrEvent *seal, NostrEvent *rumor) {
    if (!seal) return false;

    /* Check kind */
    if (nostr_event_get_kind(seal) != NOSTR_KIND_SEAL) {
        return false;
    }

    /* Bind the declared id and verify the signature in one pass. */
    if (nostr_event_validate(seal, NULL) != NOSTR_EVENT_VALIDATION_OK) {
        return false;
    }

    /* If rumor provided, validate pubkey consistency */
    if (rumor) {
        const char *seal_pk = nostr_event_get_pubkey(seal);
        const char *rumor_pk = nostr_event_get_pubkey(rumor);

        if (!seal_pk || !rumor_pk || strcmp(seal_pk, rumor_pk) != 0) {
            return false;
        }
    }

    return true;
}

/* ---- DM Relay Preferences (Kind 10050) ---- */

NostrEvent *nostr_nip17_build_dm_relay_list_unsigned(const char **relays,
                                                     const char *author,
                                                     int64_t created_at) {
    if (!relays || !relays[0] || !author || strlen(author) != 64 ||
        strspn(author, "0123456789abcdef") != 64 || created_at < 0) {
        errno = EINVAL;
        return NULL;
    }
    NostrEvent *event = nostr_event_new();
    if (!event) { errno = ENOMEM; return NULL; }
    nostr_event_set_kind(event, NOSTR_KIND_DM_RELAY_LIST);
    nostr_event_set_pubkey(event, author);
    nostr_event_set_content(event, "");
    nostr_event_set_created_at(event, created_at);
    if (!nostr_event_get_pubkey(event) || !nostr_event_get_content(event) ||
        strcmp(nostr_event_get_pubkey(event), author)) goto no_memory;

    NostrTags *tags = nostr_event_get_tags(event);
    if (!tags) goto no_memory;
    for (size_t i = 0; relays[i]; i++) {
        if (!*relays[i]) {
            nostr_event_free(event);
            errno = EINVAL;
            return NULL;
        }
        NostrTag *tag = nostr_tag_new("relay", relays[i], NULL);
        if (!tag) goto no_memory;
        if (nostr_tag_size(tag) != 2 || !nostr_tag_get(tag, 0) ||
            !nostr_tag_get(tag, 1) || strcmp(nostr_tag_get(tag, 0), "relay") ||
            strcmp(nostr_tag_get(tag, 1), relays[i])) {
            nostr_tag_free(tag);
            goto no_memory;
        }
        nostr_tags_append(tags, tag);
        if (nostr_tags_size(tags) != i + 1) {
            nostr_tag_free(tag);
            goto no_memory;
        }
    }
    return event;
no_memory:
    nostr_event_free(event);
    errno = ENOMEM;
    return NULL;
}

NostrEvent *nostr_nip17_create_dm_relay_list(const char **relays,
                                           const char *sk_hex) {
    if (!sk_hex) { errno = EINVAL; return NULL; }
    char *pubkey = nostr_key_get_public(sk_hex);
    if (!pubkey) return NULL;
    NostrEvent *event = nostr_nip17_build_dm_relay_list_unsigned(
        relays, pubkey, get_current_time());
    free(pubkey);
    if (event && nostr_event_sign(event, sk_hex) != 0) {
        nostr_event_free(event);
        return NULL;
    }
    return event;
}

NostrDmRelayList *nostr_nip17_parse_dm_relay_list(NostrEvent *event) {
    if (!event) return NULL;

    /* Verify kind */
    if (nostr_event_get_kind(event) != NOSTR_KIND_DM_RELAY_LIST) {
        return NULL;
    }

    NostrTags *tags = nostr_event_get_tags(event);
    if (!tags) return NULL;

    /* Count relay tags */
    size_t count = 0;
    size_t total_tags = nostr_tags_size(tags);

    for (size_t i = 0; i < total_tags; i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        if (tag && nostr_tag_size(tag) >= 2) {
            const char *key = nostr_tag_get(tag, 0);
            if (key && strcmp(key, "relay") == 0) {
                count++;
            }
        }
    }

    if (count == 0) return NULL;

    /* Allocate result */
    NostrDmRelayList *list = malloc(sizeof(NostrDmRelayList));
    if (!list) return NULL;

    list->relays = calloc(count + 1, sizeof(char *));
    if (!list->relays) {
        free(list);
        return NULL;
    }

    list->count = 0;

    /* Extract relay URLs */
    for (size_t i = 0; i < total_tags; i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        if (tag && nostr_tag_size(tag) >= 2) {
            const char *key = nostr_tag_get(tag, 0);
            if (key && strcmp(key, "relay") == 0) {
                const char *url = nostr_tag_get(tag, 1);
                if (url) {
                    list->relays[list->count] = strdup(url);
                    if (list->relays[list->count]) {
                        list->count++;
                    }
                }
            }
        }
    }

    list->relays[list->count] = NULL;  /* NULL terminate */

    return list;
}

void nostr_nip17_free_dm_relay_list(NostrDmRelayList *list) {
    if (!list) return;

    if (list->relays) {
        for (size_t i = 0; i < list->count; i++) {
            free(list->relays[i]);
        }
        free(list->relays);
    }

    free(list);
}

NostrDmRelayList *nostr_nip17_get_dm_relays_from_event(NostrEvent *event,
                                                        const char **default_relays) {
    /* Try to parse from event first */
    if (event) {
        NostrDmRelayList *list = nostr_nip17_parse_dm_relay_list(event);
        if (list && list->count > 0) {
            return list;
        }
        nostr_nip17_free_dm_relay_list(list);
    }

    /* Fall back to defaults */
    if (!default_relays || !default_relays[0]) {
        return NULL;
    }

    /* Count defaults */
    size_t count = 0;
    while (default_relays[count]) count++;

    NostrDmRelayList *list = malloc(sizeof(NostrDmRelayList));
    if (!list) return NULL;

    list->relays = calloc(count + 1, sizeof(char *));
    if (!list->relays) {
        free(list);
        return NULL;
    }

    list->count = 0;
    for (size_t i = 0; i < count; i++) {
        list->relays[i] = strdup(default_relays[i]);
        if (list->relays[i]) {
            list->count++;
        }
    }
    list->relays[list->count] = NULL;

    return list;
}
