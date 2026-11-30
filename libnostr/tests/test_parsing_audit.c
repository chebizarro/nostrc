/* Regression tests for Item A libnostr parsing/serialization audit fixes.
 *
 * Covers:
 *   nostrc-s1d  compact event/envelope parsers reject malformed/truncated input
 *   nostrc-d12  event and relay response serializers JSON-escape string fields
 *   nostrc-0wd  filter compact parser/serializer handles JSON escapes safely
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nostr-event.h"
#include "nostr-envelope.h"
#include "nostr-filter.h"
#include "nostr-json-parse.h"
#include "nostr-relay-core.h"
#include "security_limits_runtime.h"

static const char *full_event_json(void) {
    return "{\"id\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\","
           "\"pubkey\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
           "\"created_at\":1,\"kind\":1,\"tags\":[],\"content\":\"ok\","
           "\"sig\":\"cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc"
                    "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc\"}";
}

static void test_filter_escape_roundtrip(void) {
    const char *expect_search = "line\ncol\t" "\xE2\x98\x83" " " "\xF0\x9F\x98\x80";
    const char *expect_tag = "tag\n" "\xE2\x98\x83";
    const char *json = "{\"search\":\"line\\ncol\\t\\u2603 \\uD83D\\uDE00\","
                       "\"#e\":[\"tag\\n\\u2603\"],\"kinds\":[1,2]}";

    NostrFilter *f = nostr_filter_new();
    assert(f != NULL);
    assert(nostr_filter_deserialize_compact(f, json, NULL) == 1);
    assert(f->search != NULL);
    assert(strcmp(f->search, expect_search) == 0);
    assert(nostr_filter_tags_len(f) == 1);
    assert(strcmp(nostr_filter_tag_get(f, 0, 1), expect_tag) == 0);

    char *out = nostr_filter_serialize_compact(f);
    assert(out != NULL);
    assert(strchr(out, '\n') == NULL);
    assert(strchr(out, '\t') == NULL);
    assert(strstr(out, "\\n") != NULL);
    assert(strstr(out, "\\t") != NULL);

    NostrFilter *round = nostr_filter_new();
    assert(round != NULL);
    assert(nostr_filter_deserialize_compact(round, out, NULL) == 1);
    assert(round->search != NULL);
    assert(strcmp(round->search, expect_search) == 0);
    assert(nostr_filter_tags_len(round) == 1);
    assert(strcmp(nostr_filter_tag_get(round, 0, 1), expect_tag) == 0);

    NostrFilter *bad = nostr_filter_new();
    assert(bad != NULL);
    assert(nostr_filter_deserialize_compact(bad, "{\"kinds\":[2147483648]}", NULL) == 0);
    assert(nostr_filter_deserialize_compact(bad, "{\"kinds\":[-2147483649]}", NULL) == 0);
    assert(nostr_filter_deserialize_compact(bad, "{\"kinds\":[+1]}", NULL) == 0);
    assert(nostr_filter_deserialize_compact(bad, "{\"kinds\":[01]}", NULL) == 0);

    nostr_filter_free(bad);
    nostr_filter_free(round);
    free(out);
    nostr_filter_free(f);
    printf("  [ok] filter escape round-trip and kind bounds\n");
}

static void test_event_parser_rejects_malformed(void) {
    NostrEvent *ev = nostr_event_new();
    assert(ev != NULL);
    /* Empty/garbage objects (no kind) are rejected. */
    assert(nostr_event_deserialize_compact(ev, "{}", NULL) == 0);
    assert(nostr_event_deserialize_compact(ev, "{\"content\":\"hi\"}", NULL) == 0);

    /* UNSIGNED event templates (no id/pubkey/sig — and possibly no
     * created_at/tags/content) MUST be accepted: the NIP-46 / NIP-55L signer
     * flows deserialize exactly these before signing. Requiring the full signed
     * field set here is wrong and previously broke those flows. */
    assert(nostr_event_deserialize_compact(ev, "{\"kind\":1}", NULL) == 1);
    assert(nostr_event_deserialize_compact(ev, "{\"kind\":1,\"content\":\"hi\"}", NULL) == 1);
    assert(nostr_event_deserialize_compact(ev, "{\"kind\":1,\"created_at\":1}", NULL) == 1);
    assert(nostr_event_deserialize_compact(ev,
        "{\"pubkey\":\"b\",\"created_at\":1,\"kind\":1,\"tags\":[],\"content\":\"ok\"}", NULL) == 1);

    /* Structural corruption is still rejected regardless of which fields exist. */
    assert(nostr_event_deserialize_compact(ev,
        "{\"id\":\"a\",\"pubkey\":\"b\",\"created_at\":1,\"kind\":1,\"tags\":[],\"content\":\"ok\",\"sig\":\"c\",}", NULL) == 0);
    /* kind out of range is rejected. */
    assert(nostr_event_deserialize_compact(ev, "{\"kind\":99999}", NULL) == 0);

    char valid_with_trailing[1024];
    snprintf(valid_with_trailing, sizeof valid_with_trailing, "%s junk", full_event_json());
    assert(nostr_event_deserialize_compact(ev, valid_with_trailing, NULL) == 0);

    char truncated[1024];
    snprintf(truncated, sizeof truncated, "%s", full_event_json());
    truncated[strlen(truncated) - 1] = '\0';
    assert(nostr_event_deserialize_compact(ev, truncated, NULL) == 0);

    assert(nostr_event_deserialize_compact(ev, full_event_json(), NULL) == 1);
    nostr_event_free(ev);
    printf("  [ok] event compact parser: accepts unsigned templates, rejects garbage/trailing/truncated\n");
}

static NostrEnvelope *alloc_envelope(NostrEnvelopeType type) {
    NostrEnvelope *env = NULL;
    switch (type) {
    case NOSTR_ENVELOPE_EVENT:  env = calloc(1, sizeof(NostrEventEnvelope)); break;
    case NOSTR_ENVELOPE_REQ:    env = calloc(1, sizeof(NostrReqEnvelope)); break;
    case NOSTR_ENVELOPE_COUNT:  env = calloc(1, sizeof(NostrCountEnvelope)); break;
    case NOSTR_ENVELOPE_NOTICE: env = calloc(1, sizeof(NostrNoticeEnvelope)); break;
    case NOSTR_ENVELOPE_EOSE:   env = calloc(1, sizeof(NostrEOSEEnvelope)); break;
    case NOSTR_ENVELOPE_CLOSE:  env = calloc(1, sizeof(NostrCloseEnvelope)); break;
    case NOSTR_ENVELOPE_CLOSED: env = calloc(1, sizeof(NostrClosedEnvelope)); break;
    case NOSTR_ENVELOPE_OK:     env = calloc(1, sizeof(NostrOKEnvelope)); break;
    case NOSTR_ENVELOPE_AUTH:   env = calloc(1, sizeof(NostrAuthEnvelope)); break;
    default: break;
    }
    assert(env != NULL);
    env->type = type;
    return env;
}

static void assert_envelope_rejects(NostrEnvelopeType type, const char *json) {
    NostrEnvelope *env = alloc_envelope(type);
    assert(nostr_envelope_deserialize_compact(env, json, NULL) == 0);
    nostr_envelope_free(env);
}

static void test_envelope_parser_rejects_malformed(void) {
    char event_missing_close[1200];
    snprintf(event_missing_close, sizeof event_missing_close, "[\"EVENT\",\"sub\",%s", full_event_json());

    assert_envelope_rejects(NOSTR_ENVELOPE_EVENT, event_missing_close);
    assert_envelope_rejects(NOSTR_ENVELOPE_REQ, "[\"REQ\",\"sub\",{},BROKEN");
    assert_envelope_rejects(NOSTR_ENVELOPE_REQ, "[\"REQ\",\"sub\",]");
    assert_envelope_rejects(NOSTR_ENVELOPE_COUNT, "[\"COUNT\",\"sub\",{\"count\":1},JUNK");
    assert_envelope_rejects(NOSTR_ENVELOPE_COUNT, "[\"COUNT\",\"sub\",]");
    assert_envelope_rejects(NOSTR_ENVELOPE_OK, "[\"OK\",\"id\"]");
    assert_envelope_rejects(NOSTR_ENVELOPE_OK, "[\"OK\",\"id\",true,\"\",JUNK");
    assert_envelope_rejects(NOSTR_ENVELOPE_NOTICE, "[\"NOTICE\",\"msg\",JUNK");
    assert_envelope_rejects(NOSTR_ENVELOPE_EOSE, "[\"EOSE\",\"sub\"");
    assert_envelope_rejects(NOSTR_ENVELOPE_CLOSE, "[\"CLOSE\",\"sub\",");
    assert_envelope_rejects(NOSTR_ENVELOPE_CLOSED, "[\"CLOSED\",\"sub\",\"reason\",JUNK");
    assert_envelope_rejects(NOSTR_ENVELOPE_AUTH, "[\"AUTH\",\"challenge\",]");

    NostrEnvelope *ok = alloc_envelope(NOSTR_ENVELOPE_OK);
    assert(nostr_envelope_deserialize_compact(ok, "[\"OK\",\"id\",true,\"fine\"]", NULL) == 1);
    nostr_envelope_free(ok);
    printf("  [ok] envelope compact parser rejects malformed frames\n");
}

static void test_serializers_escape_json_strings(void) {
    NostrEvent *ev = nostr_event_new();
    assert(ev != NULL);
    ev->id = strdup("id\"x");
    ev->pubkey = strdup("pk\\y");
    ev->sig = strdup("sig\nz");
    ev->created_at = 123;
    ev->kind = 1;
    ev->content = strdup("content");
    assert(ev->id && ev->pubkey && ev->sig && ev->content);

    char *event_json = nostr_event_serialize_compact(ev);
    assert(event_json != NULL);
    assert(strstr(event_json, "id\\\"x") != NULL);
    assert(strstr(event_json, "pk\\\\y") != NULL);
    assert(strstr(event_json, "sig\\nz") != NULL);
    assert(strchr(event_json, '\n') == NULL);

    NostrEvent *parsed = nostr_event_new();
    assert(parsed != NULL);
    assert(nostr_event_deserialize_compact(parsed, event_json, NULL) == 1);
    assert(strcmp(parsed->id, "id\"x") == 0);
    assert(strcmp(parsed->pubkey, "pk\\y") == 0);
    assert(strcmp(parsed->sig, "sig\nz") == 0);

    char *ok_json = nostr_ok_build_json("id\"x", 0, "blocked \"bad\"\nreason");
    assert(ok_json != NULL);
    assert(strstr(ok_json, "id\\\"x") != NULL);
    assert(strstr(ok_json, "blocked \\\"bad\\\"\\nreason") != NULL);
    NostrEnvelope *ok = alloc_envelope(NOSTR_ENVELOPE_OK);
    assert(nostr_envelope_deserialize_compact(ok, ok_json, NULL) == 1);
    assert(strcmp(((NostrOKEnvelope *)ok)->event_id, "id\"x") == 0);
    assert(strcmp(((NostrOKEnvelope *)ok)->reason, "blocked \"bad\"\nreason") == 0);

    char *closed_json = nostr_closed_build_json("sub\"1", "closed\nwhy");
    assert(closed_json != NULL);
    NostrEnvelope *closed = alloc_envelope(NOSTR_ENVELOPE_CLOSED);
    assert(nostr_envelope_deserialize_compact(closed, closed_json, NULL) == 1);
    assert(strcmp(((NostrClosedEnvelope *)closed)->subscription_id, "sub\"1") == 0);
    assert(strcmp(((NostrClosedEnvelope *)closed)->reason, "closed\nwhy") == 0);

    char *eose_json = nostr_eose_build_json("sub\"2");
    assert(eose_json != NULL);
    NostrEnvelope *eose = alloc_envelope(NOSTR_ENVELOPE_EOSE);
    assert(nostr_envelope_deserialize_compact(eose, eose_json, NULL) == 1);
    assert(strcmp(((NostrEOSEEnvelope *)eose)->message, "sub\"2") == 0);

    nostr_envelope_free(eose);
    free(eose_json);
    nostr_envelope_free(closed);
    free(closed_json);
    nostr_envelope_free(ok);
    free(ok_json);
    nostr_event_free(parsed);
    free(event_json);
    nostr_event_free(ev);
    printf("  [ok] event and relay response serializers escape JSON strings\n");
}

/* nostrc-c8vr2: receive-path security fixes (2026-11-29 review). */

static void test_json_string_rejects_decoded_nul(void) {
    /* LN-02: \u0000 is unrepresentable in a C string and would silently
     * truncate the value downstream (canonical serialization authenticates
     * only the prefix). The parser must reject it. */
    const char *p = "\"abc\\u0000def\"";
    assert(nostr_json_parse_string(&p) == NULL);

    /* Other decoded control bytes remain representable and are accepted. */
    p = "\"abc\\u0001def\"";
    char *s = nostr_json_parse_string(&p);
    assert(s != NULL);
    assert(memcmp(s, "abc\x01" "def", 8) == 0);
    free(s);

    /* Surrogate pairs still decode. */
    p = "\"\\uD83D\\uDE00\"";
    s = nostr_json_parse_string(&p);
    assert(s != NULL);
    assert(strcmp(s, "\xF0\x9F\x98\x80") == 0);
    free(s);

    /* Event level: content with a decoded NUL now fails deserialization. */
    NostrEvent *ev = nostr_event_new();
    assert(ev != NULL);
    assert(nostr_event_deserialize_compact(ev,
        "{\"kind\":1,\"content\":\"abc\\u0000def\"}", NULL) == 0);
    assert(nostr_event_deserialize_compact(ev,
        "{\"kind\":1,\"content\":\"abc\\u0001def\"}", NULL) == 1);
    nostr_event_free(ev);
}

static void test_tag_serializers_indexed_output(void) {
    /* LN-04/LN-12: serializers were rewritten with indexed writes, checked
     * arithmetic and NULL propagation; pin exact output. */
    NostrTag *tag = nostr_tag_new(NULL, NULL);
    assert(tag != NULL);
    nostr_tag_append(tag, "e");
    nostr_tag_append(tag, "line\nbreak");
    nostr_tag_append(tag, "quote\"inside");
    char *j = nostr_tag_to_json(tag);
    assert(j != NULL);
    assert(strcmp(j, "[\"e\",\"line\\nbreak\",\"quote\\\"inside\"]") == 0);
    free(j);
    nostr_tag_free(tag);

    /* Empty tag and empty collection serialize as [] */
    NostrTag *empty = nostr_tag_new(NULL, NULL);
    assert(empty != NULL);
    j = nostr_tag_to_json(empty);
    assert(j != NULL && strcmp(j, "[]") == 0);
    free(j);
    nostr_tag_free(empty);
    j = nostr_tags_to_json(NULL);
    assert(j != NULL && strcmp(j, "[]") == 0);
    free(j);

    /* Two tags: comma placement. */
    NostrTags *tags = nostr_tags_new(0);
    assert(tags != NULL);
    NostrTag *t1 = nostr_tag_new(NULL, NULL);
    nostr_tag_append(t1, "e");
    nostr_tag_append(t1, "x");
    NostrTag *t2 = nostr_tag_new(NULL, NULL);
    nostr_tag_append(t2, "a");
    nostr_tag_append(t2, "y");
    nostr_tags_append(tags, t1);
    nostr_tags_append(tags, t2);
    j = nostr_tags_to_json(tags);
    assert(j != NULL && strcmp(j, "[[\"e\",\"x\"],[\"a\",\"y\"]]") == 0);
    free(j);
    nostr_tags_free(tags);

    /* Many-elements smoke: exact length (catches growth-math regressions). */
    NostrTag *big = nostr_tag_new(NULL, NULL);
    assert(big != NULL);
    nostr_tag_append(big, "e");
    for (int i = 0; i < 5000; i++) nostr_tag_append(big, "");
    j = nostr_tag_to_json(big);
    assert(j != NULL);
    assert(strlen(j) == 4u + 5000u * 3u + 1u); /* ["e" + 5000x ,"" + ] */
    free(j);
    nostr_tag_free(big);
}

static char *make_event_with_tag_elements(int64_t elems) {
    static const char head[] = "{\"kind\":1,\"tags\":[[\"e\"";
    static const char tail[] = "]],\"content\":\"ok\"}";
    size_t cap = strlen(head) + (size_t)elems * 3 + strlen(tail) + 1;
    char *json = malloc(cap);
    assert(json != NULL);
    memcpy(json, head, strlen(head));
    size_t n = strlen(head);
    for (int64_t i = 0; i < elems; i++) {
        memcpy(json + n, ",\"\"", 3);
        n += 3;
    }
    memcpy(json + n, tail, strlen(tail) + 1);
    return json;
}

static void test_event_tag_element_limit(void) {
    /* LN-12: tag count was limited but element count was not; a tag with
     * more than NOSTR_MAX_TAG_ELEMENTS strings must be rejected. */
    int64_t lim = nostr_limit_max_tag_elements();
    assert(lim > 0 && lim < (1 << 20));

    NostrEvent *ev = nostr_event_new();
    assert(ev != NULL);

    /* The generated tag holds "e" plus (elems) empty strings. */
    char *ok = make_event_with_tag_elements(lim - 1); /* exactly lim total */
    assert(nostr_event_deserialize_compact(ev, ok, NULL) == 1);
    free(ok);

    char *over = make_event_with_tag_elements(lim); /* lim + 1 total */
    assert(nostr_event_deserialize_compact(ev, over, NULL) == 0);
    free(over);

    nostr_event_free(ev);
}

static void test_tags_filter_collections_own_copies(void) {
    /* nostrc-tjlmf / LN-13: nostr_tags_get_all / nostr_tags_filter_out return
     * collections of deep copies; both must survive the source being freed
     * first (they used to alias the source's NostrTag pointers). */
    NostrTags *tags = nostr_tags_new(0);
    assert(tags != NULL);
    NostrTag *t1 = nostr_tag_new(NULL, NULL);
    nostr_tag_append(t1, "e");
    nostr_tag_append(t1, "a");
    NostrTag *t2 = nostr_tag_new(NULL, NULL);
    nostr_tag_append(t2, "p");
    nostr_tag_append(t2, "b");
    nostr_tags_append(tags, t1);
    nostr_tags_append(tags, t2);

    /* A two-element prefix ["e", ""] matches tags whose first element is "e"
     * (nostr_tag_starts_with compares prefix_len - 1 elements). */
    NostrTag *prefix = nostr_tag_new(NULL, NULL);
    nostr_tag_append(prefix, "e");
    nostr_tag_append(prefix, "");

    NostrTags *all = nostr_tags_get_all(tags, prefix);
    NostrTags *rest = nostr_tags_filter_out(tags, prefix);
    assert(all != NULL && rest != NULL);
    assert(nostr_tags_size(all) == 1);
    assert(nostr_tags_size(rest) == 1);

    /* Free the source first; the copies must remain valid and independent. */
    nostr_tags_free(tags);
    assert(strcmp(nostr_tag_get(nostr_tags_get(all, 0), 1), "a") == 0);
    assert(strcmp(nostr_tag_get(nostr_tags_get(rest, 0), 1), "b") == 0);

    /* Freeing both collections must not double-free anything (ASan-checked). */
    nostr_tags_free(all);
    nostr_tags_free(rest);
    nostr_tag_free(prefix);
}

int main(void) {
    printf("libnostr parsing audit regression tests:\n");
    test_filter_escape_roundtrip();
    test_event_parser_rejects_malformed();
    test_envelope_parser_rejects_malformed();
    test_serializers_escape_json_strings();
    test_json_string_rejects_decoded_nul();
    test_tag_serializers_indexed_output();
    test_event_tag_element_limit();
    test_tags_filter_collections_own_copies();
    printf("All libnostr parsing audit tests passed.\n");
    return 0;
}
