/*
 * libmarmot - MLS Key Schedule implementation (RFC 9420 §8, §9)
 *
 * Derives epoch secrets from:
 *   init_secret[n-1] + commit_secret --> joiner_secret --> epoch_secret
 *       --> sender_data, encryption, exporter, external, confirmation,
 *           membership, resumption, epoch_authenticator, init[n]
 *
 * Secret tree: derives per-sender message keys from encryption_secret.
 *
 * SPDX-License-Identifier: MIT
 */

#include "mls_key_schedule.h"
#include "mls_tree.h"
#include <stdlib.h>
#include <string.h>
#include <sodium.h>

/* ══════════════════════════════════════════════════════════════════════════
 * Key Schedule (RFC 9420 §8)
 *
 * init_secret[n-1]
 *      |
 *      V
 * commit_secret --> KDF.Extract
 *      |
 *      V
 * ExpandWithLabel(., "joiner", GroupContext[n], KDF.Nh)
 *      |
 *      V
 * joiner_secret
 *      |
 *      V
 * psk_secret (or 0) --> KDF.Extract
 *      |
 *      +-> DeriveSecret(., "welcome") = welcome_secret
 *      |
 *      V
 * ExpandWithLabel(., "epoch", GroupContext[n], KDF.Nh)
 *      |
 *      V
 * epoch_secret
 *      |
 *      +-> DeriveSecret(., "sender data")    = sender_data_secret
 *      +-> DeriveSecret(., "encryption")     = encryption_secret
 *      +-> DeriveSecret(., "exporter")       = exporter_secret
 *      +-> DeriveSecret(., "external")       = external_secret
 *      +-> DeriveSecret(., "confirm")        = confirmation_key
 *      +-> DeriveSecret(., "membership")     = membership_key
 *      +-> DeriveSecret(., "resumption")     = resumption_psk
 *      +-> DeriveSecret(., "authentication") = epoch_authenticator
 *      |
 *      V
 * DeriveSecret(., "init") = init_secret[n]
 *
 * ══════════════════════════════════════════════════════════════════════════ */

int
mls_key_schedule_derive(const uint8_t *init_secret_prev,
                         const uint8_t commit_secret[MLS_HASH_LEN],
                         const uint8_t *group_context, size_t group_context_len,
                         const uint8_t *psk_secret,
                         MlsEpochSecrets *out)
{
    if (!commit_secret || !group_context || !out) return -1;
    memset(out, 0, sizeof(*out));

    uint8_t zero[MLS_HASH_LEN] = {0};
    uint8_t extracted[MLS_HASH_LEN] = {0};
    uint8_t member_secret[MLS_HASH_LEN] = {0};
    uint8_t epoch_secret[MLS_HASH_LEN] = {0};
    int rc = -1;

    /* Use zero init_secret for epoch 0 if not provided */
    const uint8_t *init_prev = init_secret_prev ? init_secret_prev : zero;

    /* Step 1: KDF.Extract(init_secret_prev, commit_secret)
     * salt = init_secret_prev, ikm = commit_secret */
    if (mls_crypto_hkdf_extract(extracted, init_prev, MLS_HASH_LEN,
                                 commit_secret, MLS_HASH_LEN) != 0)
        goto cleanup;

    /* Step 2: joiner_secret = ExpandWithLabel(extracted, "joiner", GroupContext, Nh) */
    if (mls_crypto_expand_with_label(out->joiner_secret, MLS_HASH_LEN,
                                      extracted, "joiner",
                                      group_context, group_context_len) != 0)
        goto cleanup;

    /* Step 3: KDF.Extract(psk_secret || 0, joiner_secret)
     * salt = joiner_secret, ikm = psk_secret */
    const uint8_t *psk = psk_secret ? psk_secret : zero;
    if (mls_crypto_hkdf_extract(member_secret, out->joiner_secret, MLS_HASH_LEN,
                                 psk, MLS_HASH_LEN) != 0)
        goto cleanup;

    /* Step 3a: welcome_secret = DeriveSecret(member_secret, "welcome") */
    if (mls_crypto_derive_secret(out->welcome_secret, member_secret, "welcome") != 0)
        goto cleanup;

    /* Step 4: epoch_secret = ExpandWithLabel(member_secret, "epoch", GroupContext, Nh) */
    if (mls_crypto_expand_with_label(epoch_secret, MLS_HASH_LEN,
                                      member_secret, "epoch",
                                      group_context, group_context_len) != 0)
        goto cleanup;

    /* Step 5: Derive all epoch secrets */
    if (mls_crypto_derive_secret(out->sender_data_secret, epoch_secret, "sender data") != 0)
        goto cleanup;
    if (mls_crypto_derive_secret(out->encryption_secret, epoch_secret, "encryption") != 0)
        goto cleanup;
    if (mls_crypto_derive_secret(out->exporter_secret, epoch_secret, "exporter") != 0)
        goto cleanup;
    if (mls_crypto_derive_secret(out->external_secret, epoch_secret, "external") != 0)
        goto cleanup;
    if (mls_crypto_derive_secret(out->confirmation_key, epoch_secret, "confirm") != 0)
        goto cleanup;
    if (mls_crypto_derive_secret(out->membership_key, epoch_secret, "membership") != 0)
        goto cleanup;
    if (mls_crypto_derive_secret(out->resumption_psk, epoch_secret, "resumption") != 0)
        goto cleanup;
    if (mls_crypto_derive_secret(out->epoch_authenticator, epoch_secret, "authentication") != 0)
        goto cleanup;

    /* Step 6: init_secret[n] = DeriveSecret(epoch_secret, "init") */
    if (mls_crypto_derive_secret(out->init_secret, epoch_secret, "init") != 0)
        goto cleanup;

    rc = 0;

cleanup:
    /* Always zero intermediate secrets on all exit paths */
    sodium_memzero(extracted, sizeof(extracted));
    sodium_memzero(member_secret, sizeof(member_secret));
    sodium_memzero(epoch_secret, sizeof(epoch_secret));
    return rc;
}

/* ══════════════════════════════════════════════════════════════════════════
 * PSK Secret (RFC 9420 §8.4)
 * ══════════════════════════════════════════════════════════════════════════ */

static int
serialize_psk_label(MlsTlsBuf *buf, const MlsPskInput *psk,
                    uint16_t index, uint16_t count)
{
    if (!buf || !psk || !psk->psk_nonce) return -1;

    /* PreSharedKeyID:
     *   external:   PSKType external(1) || opaque psk_id<V>
     *   resumption: PSKType resumption(2) || usage || opaque group_id<V> ||
     *               uint64 epoch
     *   followed by opaque psk_nonce<V>
     * PSKLabel:
     *   PreSharedKeyID id || uint16 index || uint16 count
     */
    if (psk->psk_type == 2) {
        if (!psk->resumption_group_id) return -1;
        if (mls_tls_write_u8(buf, 2) != 0) return -1;
        if (mls_tls_write_u8(buf, psk->resumption_usage) != 0) return -1;
        if (mls_tls_write_opaque16(buf, psk->resumption_group_id,
                                   psk->resumption_group_id_len) != 0)
            return -1;
        if (mls_tls_write_u64(buf, psk->resumption_epoch) != 0) return -1;
    } else {
        if (!psk->psk_id) return -1;
        if (mls_tls_write_u8(buf, 1) != 0) return -1;
        if (mls_tls_write_opaque16(buf, psk->psk_id, psk->psk_id_len) != 0) return -1;
    }
    if (mls_tls_write_opaque16(buf, psk->psk_nonce, psk->psk_nonce_len) != 0) return -1;
    if (mls_tls_write_u16(buf, index) != 0) return -1;
    if (mls_tls_write_u16(buf, count) != 0) return -1;
    return 0;
}

int
mls_psk_secret_compute(const MlsPskInput *psks, size_t psk_count,
                       uint8_t out[MLS_HASH_LEN])
{
    if (!out) return -1;
    if (psk_count > 0 && !psks) return -1;
    if (psk_count > UINT16_MAX) return -1;

    uint8_t zero[MLS_HASH_LEN] = {0};
    uint8_t current[MLS_HASH_LEN] = {0};
    uint8_t psk_extracted[MLS_HASH_LEN] = {0};
    uint8_t psk_input[MLS_HASH_LEN] = {0};
    uint8_t next[MLS_HASH_LEN] = {0};
    int rc = -1;

    for (size_t i = 0; i < psk_count; i++) {
        if (!psks[i].psk || psks[i].psk_len == 0 || !psks[i].psk_nonce)
            goto cleanup;
        if (psks[i].psk_type == 2) {
            if (!psks[i].resumption_group_id)
                goto cleanup;
        } else if (!psks[i].psk_id) {
            goto cleanup;
        }

        /* psk_extracted_[i] = KDF.Extract(0, psk_[i]) */
        if (mls_crypto_hkdf_extract(psk_extracted, zero, MLS_HASH_LEN,
                                    psks[i].psk, psks[i].psk_len) != 0)
            goto cleanup;

        MlsTlsBuf label;
        if (mls_tls_buf_init(&label, psks[i].psk_id_len + psks[i].psk_nonce_len + 16) != 0)
            goto cleanup;
        if (serialize_psk_label(&label, &psks[i], (uint16_t)i, (uint16_t)psk_count) != 0) {
            mls_tls_buf_free(&label);
            goto cleanup;
        }

        /* psk_input_[i] = ExpandWithLabel(psk_extracted_[i], "derived psk", PSKLabel, KDF.Nh) */
        int expand_rc = mls_crypto_expand_with_label(psk_input, MLS_HASH_LEN,
                                                     psk_extracted, "derived psk",
                                                     label.data, label.len);
        mls_tls_buf_free(&label);
        if (expand_rc != 0) goto cleanup;

        /* psk_secret_[i+1] = KDF.Extract(psk_input_[i], psk_secret_[i]) */
        if (mls_crypto_hkdf_extract(next, psk_input, MLS_HASH_LEN,
                                    current, MLS_HASH_LEN) != 0)
            goto cleanup;
        memcpy(current, next, MLS_HASH_LEN);
        sodium_memzero(next, sizeof(next));
    }

    memcpy(out, current, MLS_HASH_LEN);
    rc = 0;

cleanup:
    sodium_memzero(current, sizeof(current));
    sodium_memzero(psk_extracted, sizeof(psk_extracted));
    sodium_memzero(psk_input, sizeof(psk_input));
    sodium_memzero(next, sizeof(next));
    return rc;
}

/* ══════════════════════════════════════════════════════════════════════════
 * Secret Tree (RFC 9420 §9)
 *
 * The tree has the same shape as the ratchet tree. The root holds the
 * encryption_secret. Left children derive with "left", right with "right".
 *
 * Leaf secrets split into handshake and application ratchets.
 * Each ratchet generates (key, nonce, secret) triplets per generation.
 *
 *          encryption_secret
 *             /       \
 *          left       right
 *         /    \     /    \
 *        ...   ... ...    ...
 *        |                  |
 *   leaf_secret[0]     leaf_secret[n-1]
 *     /      \
 *  handshake  application
 * ══════════════════════════════════════════════════════════════════════════ */

/** Derive left child secret: ExpandWithLabel(secret, "tree", "left", Nh) */
static int
derive_tree_left(uint8_t out[MLS_HASH_LEN], const uint8_t secret[MLS_HASH_LEN])
{
    const uint8_t ctx[] = "left";
    return mls_crypto_expand_with_label(out, MLS_HASH_LEN, secret, "tree",
                                         ctx, sizeof(ctx) - 1);
}

/** Derive right child secret: ExpandWithLabel(secret, "tree", "right", Nh) */
static int
derive_tree_right(uint8_t out[MLS_HASH_LEN], const uint8_t secret[MLS_HASH_LEN])
{
    const uint8_t ctx[] = "right";
    return mls_crypto_expand_with_label(out, MLS_HASH_LEN, secret, "tree",
                                         ctx, sizeof(ctx) - 1);
}

/** Recursively populate the secret tree from a node downward. */
static int
populate_tree(uint8_t (*secrets)[MLS_HASH_LEN], uint32_t node_idx,
              uint32_t n_leaves, const uint8_t parent_secret[MLS_HASH_LEN])
{
    uint32_t n_nodes = mls_tree_node_width(n_leaves);
    if (node_idx >= n_nodes) return 0;

    if (mls_tree_is_leaf(node_idx)) {
        /* Retain only leaf secrets, and only until that sender ratchet is
         * first initialized.  Internal/node secrets are never persisted after
         * their children have been derived. */
        memcpy(secrets[node_idx], parent_secret, MLS_HASH_LEN);
        return 0;
    }

    uint32_t l = mls_tree_left(node_idx);
    uint32_t r = mls_tree_right(node_idx);

    uint8_t left_secret[MLS_HASH_LEN] = {0};
    uint8_t right_secret[MLS_HASH_LEN] = {0};
    if (derive_tree_left(left_secret, parent_secret) != 0) {
        sodium_memzero(left_secret, sizeof(left_secret));
        sodium_memzero(right_secret, sizeof(right_secret));
        return -1;
    }
    if (derive_tree_right(right_secret, parent_secret) != 0) {
        sodium_memzero(left_secret, sizeof(left_secret));
        sodium_memzero(right_secret, sizeof(right_secret));
        return -1;
    }

    int rc = 0;
    if (populate_tree(secrets, l, n_leaves, left_secret) != 0)
        rc = -1;
    if (rc == 0 && populate_tree(secrets, r, n_leaves, right_secret) != 0)
        rc = -1;

    sodium_memzero(left_secret, sizeof(left_secret));
    sodium_memzero(right_secret, sizeof(right_secret));
    sodium_memzero(secrets[node_idx], MLS_HASH_LEN);
    return rc;
}

/* An empty tree of `n_leaves` (all secrets zero, no ratchet started). */
static int
secret_tree_alloc(MlsSecretTree *st, uint32_t n_leaves)
{
    memset(st, 0, sizeof(*st));
    st->n_leaves = n_leaves;
    st->out_of_order_window = MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS;
    uint32_t n_nodes = mls_tree_node_width(n_leaves);

    st->tree_secrets = calloc(n_nodes, MLS_HASH_LEN);
    st->senders = calloc(n_leaves, sizeof(MlsSenderRatchet));
    st->sender_initialized = calloc(n_leaves, sizeof(bool));
    if (!st->tree_secrets || !st->senders || !st->sender_initialized) {
        mls_secret_tree_free(st);
        return -1;
    }
    return 0;
}

int
mls_secret_tree_init(MlsSecretTree *st,
                      const uint8_t encryption_secret[MLS_HASH_LEN],
                      uint32_t n_leaves)
{
    if (!st || !encryption_secret || n_leaves == 0) return -1;
    if (secret_tree_alloc(st, n_leaves) != 0) return -1;

    /* Populate the tree from the root */
    uint32_t root = mls_tree_root(n_leaves);
    if (populate_tree(st->tree_secrets, root, n_leaves, encryption_secret) != 0) {
        mls_secret_tree_free(st);
        return -1;
    }
    return 0;
}

void
mls_secret_tree_free(MlsSecretTree *st)
{
    if (!st) return;
    if (st->tree_secrets) {
        uint32_t n_nodes = mls_tree_node_width(st->n_leaves);
        sodium_memzero(st->tree_secrets, n_nodes * MLS_HASH_LEN);
        free(st->tree_secrets);
    }
    if (st->senders) {
        sodium_memzero(st->senders, st->n_leaves * sizeof(MlsSenderRatchet));
        free(st->senders);
    }
    free(st->sender_initialized);
    memset(st, 0, sizeof(*st));
}

/**
 * Initialize a sender's ratchet from the leaf secret.
 *
 * handshake_secret = ExpandWithLabel(leaf_secret, "handshake", "", Nh)
 * application_secret = ExpandWithLabel(leaf_secret, "application", "", Nh)
 *
 * NOTE: This function is NOT thread-safe. The secret tree must be protected
 * by external synchronization if used in a multi-threaded environment.
 */
static int
init_sender_ratchet(MlsSecretTree *st, uint32_t leaf_index)
{
    if (leaf_index >= st->n_leaves) return -1;
    /* Check-then-act pattern - not thread-safe without external locking */
    if (st->sender_initialized[leaf_index]) return 0;

    uint32_t node_idx = mls_tree_leaf_to_node(leaf_index);
    const uint8_t *leaf_secret = st->tree_secrets[node_idx];

    MlsSenderRatchet *ratchet = &st->senders[leaf_index];
    if (mls_crypto_expand_with_label(ratchet->handshake_secret, MLS_HASH_LEN,
                                      leaf_secret, "handshake", NULL, 0) != 0)
        return -1;
    if (mls_crypto_expand_with_label(ratchet->application_secret, MLS_HASH_LEN,
                                      leaf_secret, "application", NULL, 0) != 0) {
        sodium_memzero(ratchet->handshake_secret, MLS_HASH_LEN);
        return -1;
    }
    sodium_memzero(st->tree_secrets[node_idx], MLS_HASH_LEN);
    ratchet->handshake_generation = 0;
    ratchet->application_generation = 0;
    st->sender_initialized[leaf_index] = true;
    return 0;
}

/* A chain whose next generation is past MLS_RATCHET_GENERATION_MAX is
 * exhausted: the counter never wraps, so no generation is given out twice. */
static bool
ratchet_exhausted(uint32_t generation)
{
    return generation > MLS_RATCHET_GENERATION_MAX;
}

/**
 * Advance the ratchet one generation, deleting secret[n]:
 * secret[n+1] = DeriveTreeSecret(secret[n], "secret", generation, Nh)
 */
static int
ratchet_step(uint8_t secret[MLS_HASH_LEN], uint32_t *generation)
{
    if (ratchet_exhausted(*generation)) return -1;
    uint8_t next_secret[MLS_HASH_LEN];
    if (mls_crypto_derive_tree_secret(next_secret, MLS_HASH_LEN,
                                       secret, "secret", *generation) != 0) {
        sodium_memzero(next_secret, sizeof(next_secret));
        return -1;
    }
    memcpy(secret, next_secret, MLS_HASH_LEN);
    sodium_memzero(next_secret, sizeof(next_secret));
    (*generation)++;
    return 0;
}

/**
 * Derive message keys from a ratchet secret and advance the ratchet.
 *
 * key = DeriveTreeSecret(secret[n], "key", generation, key_length)
 * nonce = DeriveTreeSecret(secret[n], "nonce", generation, nonce_length)
 * secret[n+1] = DeriveTreeSecret(secret[n], "secret", generation, Nh)
 */
static int
ratchet_derive_keys(uint8_t secret[MLS_HASH_LEN], uint32_t *generation,
                    MlsMessageKeys *out)
{
    if (ratchet_exhausted(*generation)) return -1;
    out->generation = *generation;
    if (mls_crypto_derive_tree_secret(out->key, MLS_AEAD_KEY_LEN,
                                       secret, "key", *generation) != 0 ||
        mls_crypto_derive_tree_secret(out->nonce, MLS_AEAD_NONCE_LEN,
                                       secret, "nonce", *generation) != 0 ||
        ratchet_step(secret, generation) != 0) {
        sodium_memzero(out, sizeof(*out));
        return -1;
    }
    return 0;
}

int
mls_secret_tree_derive_keys(MlsSecretTree *st, uint32_t leaf_index,
                             bool is_handshake, MlsMessageKeys *out)
{
    if (!st || !out) return -1;
    if (leaf_index >= st->n_leaves) return -1;

    if (init_sender_ratchet(st, leaf_index) != 0) return -1;

    MlsSenderRatchet *ratchet = &st->senders[leaf_index];
    if (is_handshake) {
        return ratchet_derive_keys(ratchet->handshake_secret,
                                   &ratchet->handshake_generation, out);
    } else {
        return ratchet_derive_keys(ratchet->application_secret,
                                   &ratchet->application_generation, out);
    }
}

static MlsSkippedMessageKey *
ratchet_skipped_cache(MlsSenderRatchet *ratchet, bool is_handshake)
{
    return is_handshake ? ratchet->handshake_skipped
                        : ratchet->application_skipped;
}

/* The tree's out-of-order window, capped by the cache. */
static uint32_t
skipped_window(const MlsSecretTree *st)
{
    return st->out_of_order_window < MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS
               ? st->out_of_order_window : MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS;
}

/* The lowest generation a chain whose next generation is `next` still keeps
 * a skipped key for: the `window` generations below the newest one read
 * (next - 1), i.e. [floor, next - 1). */
static uint32_t
skipped_window_floor(uint32_t next, uint32_t window)
{
    return next > window + 1 ? next - 1 - window : 0;
}

static uint8_t
skipped_cache_valid_count(const MlsSkippedMessageKey *cache)
{
    uint8_t count = 0;
    for (uint32_t i = 0; i < MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS; i++)
        if (cache[i].valid) count++;
    return count;
}

/* Delete the cached keys below `floor` (they left the window). */
static void
skipped_cache_prune(MlsSkippedMessageKey *cache, uint32_t floor)
{
    for (uint32_t i = 0; i < MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS; i++) {
        if (cache[i].valid && cache[i].keys.generation < floor)
            sodium_memzero(&cache[i], sizeof(cache[i]));
    }
}

static int
skipped_cache_take(MlsSkippedMessageKey *cache, uint32_t generation,
                   MlsMessageKeys *out)
{
    for (uint32_t i = 0; i < MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS; i++) {
        if (cache[i].valid && cache[i].keys.generation == generation) {
            memcpy(out, &cache[i].keys, sizeof(*out));
            sodium_memzero(&cache[i], sizeof(cache[i]));
            return 0;
        }
    }
    return MARMOT_ERR_MESSAGE;
}

static int
skipped_cache_add(MlsSkippedMessageKey *cache, const MlsMessageKeys *keys)
{
    for (uint32_t i = 0; i < MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS; i++) {
        if (!cache[i].valid) {
            memcpy(&cache[i].keys, keys, sizeof(cache[i].keys));
            cache[i].valid = true;
            return 0;
        }
    }
    return MARMOT_ERR_MESSAGE;
}

int
mls_secret_tree_get_keys_for_generation(MlsSecretTree *st, uint32_t leaf_index,
                                         bool is_handshake, uint32_t generation,
                                         uint32_t max_forward_distance,
                                         MlsMessageKeys *out)
{
    if (!st || !out) return -1;
    if (leaf_index >= st->n_leaves) return -1;

    if (init_sender_ratchet(st, leaf_index) != 0) return -1;

    MlsSenderRatchet *ratchet = &st->senders[leaf_index];
    uint8_t *secret = is_handshake
                       ? ratchet->handshake_secret
                       : ratchet->application_secret;
    uint32_t *gen = is_handshake
                     ? &ratchet->handshake_generation
                     : &ratchet->application_generation;
    MlsSkippedMessageKey *cache = ratchet_skipped_cache(ratchet, is_handshake);

    /* Past generations are only accepted if they were retained as skipped
     * keys.  Taking a cached key wipes it, so replaying that generation fails;
     * so does one that left the out-of-order window. */
    uint32_t window = skipped_window(st);
    if (generation < *gen) {
        /* A window narrowed since the key was kept (a group loaded with
         * another configuration) does not reach back to it any more. */
        if (generation < skipped_window_floor(*gen, window)) return MARMOT_ERR_MESSAGE;
        return skipped_cache_take(cache, generation, out);
    }

    /* Forward: bounded work (RFC 9420 §15.3), checked before any change. */
    uint32_t distance = generation - *gen;
    if (distance > max_forward_distance || ratchet_exhausted(generation))
        return MARMOT_ERR_MESSAGE;

    /* The window after this message is [floor, generation): cached keys
     * below it are deleted, skipped generations below it are passed without
     * deriving a key, the others are cached (at most
     * MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS generations lie in
     * [floor, generation), so the cache never overflows). */
    uint32_t floor = skipped_window_floor(generation + 1, window);
    skipped_cache_prune(cache, floor);
    while (*gen < generation) {
        if (*gen < floor) {
            if (ratchet_step(secret, gen) != 0)
                return -1;
            continue;
        }
        MlsMessageKeys skipped;
        if (ratchet_derive_keys(secret, gen, &skipped) != 0)
            return -1;
        int rc = skipped_cache_add(cache, &skipped);
        sodium_memzero(&skipped, sizeof(skipped));
        if (rc != 0)
            return rc;
    }

    return ratchet_derive_keys(secret, gen, out);
}

int
mls_secret_tree_skip(MlsSecretTree *st, uint32_t leaf_index, uint32_t generations)
{
    if (!st || leaf_index >= st->n_leaves) return -1;
    if (init_sender_ratchet(st, leaf_index) != 0) return -1;
    MlsSenderRatchet *r = &st->senders[leaf_index];
    for (uint32_t i = 0; i < generations; i++) {
        if (ratchet_step(r->handshake_secret, &r->handshake_generation) != 0 ||
            ratchet_step(r->application_secret, &r->application_generation) != 0)
            return -1;
    }
    /* Nothing below the new heads may be read back either. */
    skipped_cache_prune(r->handshake_skipped, r->handshake_generation);
    skipped_cache_prune(r->application_skipped, r->application_generation);
    return 0;
}

/* ── Undoing a failed decryption ─────────────────────────────────────────────── */

int
mls_secret_tree_sender_save(const MlsSecretTree *st, uint32_t leaf_index,
                            MlsSenderSnapshot *out)
{
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    if (!st || !st->tree_secrets || !st->senders || !st->sender_initialized ||
        leaf_index >= st->n_leaves)
        return -1;
    out->leaf_index = leaf_index;
    out->initialized = st->sender_initialized[leaf_index];
    memcpy(out->leaf_secret, st->tree_secrets[mls_tree_leaf_to_node(leaf_index)],
           MLS_HASH_LEN);
    memcpy(&out->ratchet, &st->senders[leaf_index], sizeof(out->ratchet));
    return 0;
}

void
mls_secret_tree_sender_restore(MlsSecretTree *st, MlsSenderSnapshot *snap)
{
    if (st && snap && st->tree_secrets && st->senders && st->sender_initialized &&
        snap->leaf_index < st->n_leaves) {
        uint32_t leaf = snap->leaf_index;
        memcpy(st->tree_secrets[mls_tree_leaf_to_node(leaf)], snap->leaf_secret,
               MLS_HASH_LEN);
        memcpy(&st->senders[leaf], &snap->ratchet, sizeof(snap->ratchet));
        st->sender_initialized[leaf] = snap->initialized;
    }
    mls_secret_tree_sender_discard(snap);
}

void
mls_secret_tree_sender_discard(MlsSenderSnapshot *snap)
{
    if (snap) sodium_memzero(snap, sizeof(*snap));
}

/* ── Persistence (nostrc-ai04) ──────────────────────────────────────────────────────── */

#define SECRET_TREE_LEAF_UNSTARTED 0
#define SECRET_TREE_LEAF_STARTED   1

static int
chain_serialize(MlsTlsBuf *buf, const uint8_t secret[MLS_HASH_LEN], uint32_t next,
                const MlsSkippedMessageKey *cache)
{
    uint8_t count = skipped_cache_valid_count(cache);
    if (mls_tls_write_u32(buf, next) != 0 ||
        mls_tls_buf_append(buf, secret, MLS_HASH_LEN) != 0 ||
        mls_tls_write_u8(buf, count) != 0)
        return -1;
    for (uint32_t i = 0; i < MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS; i++) {
        if (!cache[i].valid) continue;
        if (mls_tls_write_u32(buf, cache[i].keys.generation) != 0 ||
            mls_tls_buf_append(buf, cache[i].keys.key, MLS_AEAD_KEY_LEN) != 0 ||
            mls_tls_buf_append(buf, cache[i].keys.nonce, MLS_AEAD_NONCE_LEN) != 0)
            return -1;
    }
    return 0;
}

int
mls_secret_tree_serialize(const MlsSecretTree *st, MlsTlsBuf *buf)
{
    if (!st || !buf || !st->tree_secrets || !st->senders || !st->sender_initialized ||
        st->n_leaves == 0)
        return -1;
    if (mls_tls_write_u32(buf, st->n_leaves) != 0) return -1;
    for (uint32_t leaf = 0; leaf < st->n_leaves; leaf++) {
        if (!st->sender_initialized[leaf]) {
            if (mls_tls_write_u8(buf, SECRET_TREE_LEAF_UNSTARTED) != 0 ||
                mls_tls_buf_append(buf, st->tree_secrets[mls_tree_leaf_to_node(leaf)],
                                   MLS_HASH_LEN) != 0)
                return -1;
            continue;
        }
        const MlsSenderRatchet *r = &st->senders[leaf];
        if (mls_tls_write_u8(buf, SECRET_TREE_LEAF_STARTED) != 0 ||
            chain_serialize(buf, r->handshake_secret, r->handshake_generation,
                            r->handshake_skipped) != 0 ||
            chain_serialize(buf, r->application_secret, r->application_generation,
                            r->application_skipped) != 0)
            return -1;
    }
    return 0;
}

static int
chain_deserialize(MlsTlsReader *r, uint8_t secret[MLS_HASH_LEN], uint32_t *next,
                  MlsSkippedMessageKey *cache)
{
    uint8_t count = 0;
    if (mls_tls_read_u32(r, next) != 0 ||
        mls_tls_read_fixed(r, secret, MLS_HASH_LEN) != 0 ||
        mls_tls_read_u8(r, &count) != 0 ||
        count > MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS)
        return -1;
    /* Any window a state may have been saved with (the cap). */
    uint32_t floor = skipped_window_floor(*next, MLS_SECRET_TREE_MAX_SKIPPED_MESSAGE_KEYS);
    for (uint8_t i = 0; i < count; i++) {
        MlsMessageKeys *k = &cache[i].keys;
        if (mls_tls_read_u32(r, &k->generation) != 0 ||
            mls_tls_read_fixed(r, k->key, MLS_AEAD_KEY_LEN) != 0 ||
            mls_tls_read_fixed(r, k->nonce, MLS_AEAD_NONCE_LEN) != 0)
            return -1;
        cache[i].valid = true;
        /* Only a skipped generation of the window, once. */
        if (k->generation >= *next || k->generation < floor) return -1;
        for (uint8_t j = 0; j < i; j++)
            if (cache[j].keys.generation == k->generation) return -1;
    }
    return 0;
}

int
mls_secret_tree_deserialize(MlsTlsReader *reader, uint32_t n_leaves, MlsSecretTree *st)
{
    if (!reader || !st || n_leaves == 0) return -1;
    memset(st, 0, sizeof(*st));
    uint32_t count = 0;
    if (mls_tls_read_u32(reader, &count) != 0 || count != n_leaves) return -1;
    if (secret_tree_alloc(st, n_leaves) != 0) return -1;
    for (uint32_t leaf = 0; leaf < n_leaves; leaf++) {
        uint8_t kind = 0;
        if (mls_tls_read_u8(reader, &kind) != 0) goto fail;
        if (kind == SECRET_TREE_LEAF_UNSTARTED) {
            if (mls_tls_read_fixed(reader, st->tree_secrets[mls_tree_leaf_to_node(leaf)],
                                   MLS_HASH_LEN) != 0)
                goto fail;
        } else if (kind == SECRET_TREE_LEAF_STARTED) {
            MlsSenderRatchet *r = &st->senders[leaf];
            if (chain_deserialize(reader, r->handshake_secret, &r->handshake_generation,
                                  r->handshake_skipped) != 0 ||
                chain_deserialize(reader, r->application_secret, &r->application_generation,
                                  r->application_skipped) != 0)
                goto fail;
            st->sender_initialized[leaf] = true;
        } else {
            goto fail;
        }
    }
    return 0;
fail:
    mls_secret_tree_free(st);
    return -1;
}

/* ══════════════════════════════════════════════════════════════════════════
 * MLS Exporter (RFC 9420 §8.5)
 *
 * MLS-Exporter(label, context, length) =
 *   ExpandWithLabel(DeriveSecret(exporter_secret, label),
 *                   "exported", Hash(context), length)
 * ══════════════════════════════════════════════════════════════════════════ */

int
mls_exporter(const uint8_t exporter_secret[MLS_HASH_LEN],
             const char *label,
             const uint8_t *context, size_t context_len,
             uint8_t *out, size_t out_len)
{
    if (!exporter_secret || !out) return -1;

    /* Step 1: derived_secret = DeriveSecret(exporter_secret, label) */
    uint8_t derived[MLS_HASH_LEN];
    if (mls_crypto_derive_secret(derived, exporter_secret, label) != 0)
        return -1;

    /* Step 2: context_hash = Hash(context) */
    uint8_t context_hash[MLS_HASH_LEN];
    if (context && context_len > 0) {
        if (mls_crypto_hash(context_hash, context, context_len) != 0)
            return -1;
    } else {
        /* Hash("") */
        if (mls_crypto_hash(context_hash, (const uint8_t *)"", 0) != 0)
            return -1;
    }

    /* Step 3: ExpandWithLabel(derived_secret, "exported", context_hash, length) */
    int rc = mls_crypto_expand_with_label(out, out_len, derived, "exported",
                                           context_hash, MLS_HASH_LEN);

    sodium_memzero(derived, sizeof(derived));
    return rc;
}

int
mls_exporter_raw(const uint8_t exporter_secret[MLS_HASH_LEN],
                  const uint8_t *label, size_t label_len,
                  const uint8_t *context, size_t context_len,
                  uint8_t *out, size_t out_len)
{
    if (!exporter_secret || !out) return -1;

    /* Step 1: derived_secret = DeriveSecret(exporter_secret, label) */
    uint8_t derived[MLS_HASH_LEN];
    if (mls_crypto_derive_secret_raw(derived, exporter_secret, label, label_len) != 0)
        return -1;

    /* Step 2: context_hash = Hash(context) */
    uint8_t context_hash[MLS_HASH_LEN];
    if (context && context_len > 0) {
        if (mls_crypto_hash(context_hash, context, context_len) != 0)
            return -1;
    } else {
        if (mls_crypto_hash(context_hash, (const uint8_t *)"", 0) != 0)
            return -1;
    }

    /* Step 3: ExpandWithLabel(derived, "exported", context_hash, length) */
    int rc = mls_crypto_expand_with_label(out, out_len, derived, "exported",
                                           context_hash, MLS_HASH_LEN);
    sodium_memzero(derived, sizeof(derived));
    return rc;
}

/* ══════════════════════════════════════════════════════════════════════════
 * GroupContext serialization (RFC 9420 §8.1)
 *
 * struct {
 *   ProtocolVersion version = mls10;    // uint16 = 1
 *   CipherSuite cipher_suite;           // uint16 = 0x0001
 *   opaque group_id<V>;
 *   uint64 epoch;
 *   opaque tree_hash<V>;
 *   opaque confirmed_transcript_hash<V>;
 *   Extension extensions<V>;
 * } GroupContext;
 * ══════════════════════════════════════════════════════════════════════════ */

int
mls_group_context_serialize(const uint8_t *group_id, size_t group_id_len,
                             uint64_t epoch,
                             const uint8_t tree_hash[MLS_HASH_LEN],
                             const uint8_t confirmed_transcript_hash[MLS_HASH_LEN],
                             const uint8_t *extensions_data, size_t extensions_len,
                             uint8_t **out_data, size_t *out_len)
{
    if (!group_id || !tree_hash || !confirmed_transcript_hash || !out_data || !out_len)
        return -1;

    MlsTlsBuf buf;
    if (mls_tls_buf_init(&buf, 256) != 0) return -1;

    /* version: uint16 = mls10 = 1 */
    if (mls_tls_write_u16(&buf, 1) != 0) goto fail;
    /* cipher_suite: uint16 = 0x0001 */
    if (mls_tls_write_u16(&buf, MARMOT_CIPHERSUITE) != 0) goto fail;
    /* group_id: opaque<V> */
    if (mls_tls_write_opaque8(&buf, group_id, group_id_len) != 0) goto fail;
    /* epoch: uint64 */
    if (mls_tls_write_u64(&buf, epoch) != 0) goto fail;
    /* tree_hash: opaque<V> */
    if (mls_tls_write_opaque8(&buf, tree_hash, MLS_HASH_LEN) != 0) goto fail;
    /* confirmed_transcript_hash: opaque<V> */
    if (mls_tls_write_opaque8(&buf, confirmed_transcript_hash, MLS_HASH_LEN) != 0) goto fail;
    /* extensions: opaque<V> */
    if (extensions_data && extensions_len > 0) {
        if (mls_tls_write_opaque32(&buf, extensions_data, extensions_len) != 0) goto fail;
    } else {
        if (mls_tls_write_opaque32(&buf, NULL, 0) != 0) goto fail;
    }

    *out_data = buf.data;
    *out_len = buf.len;
    /* Don't free buf.data — ownership transferred to caller */
    return 0;

fail:
    mls_tls_buf_free(&buf);
    return -1;
}
