#ifndef NIP46_FIPS_DOOR_JSON_H
#define NIP46_FIPS_DOOR_JSON_H

/* Pure NIP-01 subset parsing, shared with the frame fuzzer. */
#include <jansson.h>
#include <stdint.h>
#include <string.h>

#define DOOR_SUB_MAX 64

static inline int door_hex(const char *s, size_t n)
{
    return s && strlen(s) == n && strspn(s, "0123456789abcdef") == n;
}

static inline json_t *door_parse(const void *bytes, size_t len)
{
    return json_loadb(bytes ? bytes : "", len, JSON_REJECT_DUPLICATES, NULL);
}

static inline const char *door_string(json_t *v)
{
    const char *s = json_string_value(v);
    return s && json_string_length(v) == strlen(s) ? s : NULL;
}

static inline int door_subscription(json_t *msg, int remove, const char **sub,
    const char **author, int64_t *since)
{
    *sub = door_string(json_array_get(msg, 1));
    if (!*sub || !**sub || strlen(*sub) > DOOR_SUB_MAX ||
        json_array_size(msg) != (remove ? 2u : 3u)) return 0;
    if (remove) return 1;
    json_t *filter = json_array_get(msg, 2);
    json_t *kinds = json_object_get(filter, "kinds"), *p = json_object_get(filter, "#p");
    json_t *stamp = json_object_get(filter, "since");
    *author = door_string(json_array_get(p, 0));
    *since = json_integer_value(stamp);
    return json_array_size(kinds) == 1 && json_integer_value(json_array_get(kinds, 0)) == 24133 &&
        json_array_size(p) == 1 && door_hex(*author, 64) && (!stamp || (json_is_integer(stamp) && *since >= 0));
}

#endif
