#include "nostr-tag.h"
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nostr-utils.h"

NostrTag *nostr_tag_new(const char *key, ...) {
    va_list args;
    const char *str;
    NostrTag *tag = NULL;
    size_t count = 0;

    va_start(args, key);

    // First pass: count the number of strings
    str = key;
    while (str != NULL) {
        count++;
        str = va_arg(args, const char *);
    }

    // End the first traversal before reusing the va_list
    va_end(args);

    tag = new_string_array(count);

    if (tag == NULL) {
        return NULL;
    }

    // Re-initialize the variable argument list for the second pass
    va_start(args, key);
    str = key;
    for (size_t i = 0; i < count; i++) {
        string_array_add(tag, str);
        // advance to next argument for subsequent iterations
        str = va_arg(args, const char *);
    }
    // Clean up the variable argument list
    va_end(args);

    return tag;
}

void nostr_tag_free(NostrTag *tag) {
    if (!tag) return;
    string_array_free(tag); /* frees data + strings, not the struct */
    free(tag);              /* nostr_tag_new heap-allocated it via new_string_array */
}

bool nostr_tag_starts_with(NostrTag *tag, NostrTag *prefix) {
    if (!tag || !prefix)
        return false;

    size_t prefix_len = nostr_tag_size(prefix);
    if (prefix_len == 0 || prefix_len > nostr_tag_size(tag)) {
        return false;
    }

    for (size_t i = 0; i < prefix_len - 1; i++) {
        if (strcmp(prefix->data[i], tag->data[i]) != 0) {
            return false;
        }
    }

    return strncmp(tag->data[prefix_len - 1], prefix->data[prefix_len - 1], strlen(prefix->data[prefix_len - 1])) == 0;
}

const char *nostr_tag_get_key(const NostrTag *tag) {
    if (tag && nostr_tag_size(tag) > 0) {
        return nostr_tag_get(tag, 0);
    }
    return NULL;
}

const char *nostr_tag_get_value(const NostrTag *tag) {
    if (tag && nostr_tag_size(tag) > 1) {
        return nostr_tag_get(tag, 1);
    }
    return NULL;
}

const char *nostr_tag_get_relay(const NostrTag *tag) {
    if (tag && nostr_tag_size(tag) > 2 && (strcmp(nostr_tag_get(tag, 0), "e") == 0 || strcmp(nostr_tag_get(tag, 0), "p") == 0)) {
        return nostr_tag_get(tag, 2);
    }
    return NULL;
}

NostrTags *nostr_tags_new(size_t count, ...) {
    va_list args;
    
    // Determine initial capacity (ensure non-zero so append works)
    size_t capacity = count > 0 ? count : 4;
    // Allocate memory for array of Tag pointers with capacity
    NostrTag **new_tags = (NostrTag **)malloc(capacity * sizeof(NostrTag *));
    if (!new_tags)
        return NULL; // Handle memory allocation failure

    // Initialize the variable argument list
    va_start(args, count);

    // Loop through the arguments and assign them to the new_tags array
    for (size_t i = 0; i < count; i++) {
        new_tags[i] = va_arg(args, NostrTag *);
    }

    // Clean up the variable argument list
    va_end(args);

    // Allocate memory for Tags struct
    NostrTags *tags = (NostrTags *)malloc(sizeof(NostrTags));
    if (!tags) {
        free(new_tags); // Free new_tags if Tags allocation fails
        return NULL;
    }

    // Assign the newly created tag array and count
    tags->data = new_tags;
    tags->count = count;
    tags->capacity = capacity;

    return tags;
}

void nostr_tags_free(NostrTags *tags) {
    if (tags) {
        for (size_t i = 0; i < tags->count; i++) {
            nostr_tag_free(tags->data[i]);
        }
        free(tags->data);
        free(tags);
    }
}

const char *nostr_tags_get_d(NostrTags *tags) {
    if (!tags)
        return NULL;

    for (size_t i = 0; i < tags->count; i++) {
        NostrTag *t = tags->data[i];
        if (!t) continue;
        const char *key = nostr_tag_get_key(t);
        if (key && strcmp(key, "d") == 0) {
            /* Return the value (index 1) if present */
            return nostr_tag_get(t, 1);
        }
    }
    return NULL;
}

NostrTag *nostr_tags_get_first(NostrTags *tags, NostrTag *prefix) {
    if (!tags || !prefix)
        return NULL;

    for (size_t i = 0; i < tags->count; i++) {
        if (nostr_tag_starts_with(tags->data[i], prefix)) {
            return tags->data[i];
        }
    }
    return NULL;
}

NostrTag *nostr_tags_get_last(NostrTags *tags, NostrTag *prefix) {
    if (!tags || !prefix)
        return NULL;

    for (size_t i = tags->count; i > 0; i--) {
        if (nostr_tag_starts_with(tags->data[i - 1], prefix)) {
            return tags->data[i - 1];
        }
    }
    return NULL;
}

/* Marshal a single Tag to a JSON array.
 * Security review 2026-11-29 (LN-04/LN-12): indexed writes instead of strcat
 * (strcat rescans the growing buffer per element: quadratic on adversarial
 * tags reached pre-authentication during canonical serialization), checked
 * size arithmetic, and no realloc into the sole live pointer. */
char *nostr_tag_to_json(const NostrTag *tag) {
    if (!tag)
        return NULL;

    size_t capacity = 128;
    char *buffer = malloc(capacity);
    if (!buffer)
        return NULL;

    buffer[0] = '[';
    size_t len = 1;

    for (size_t i = 0; i < tag->size; i++) {
        char *escaped = nostr_escape_string(tag->data[i]);
        if (!escaped) {
            free(buffer);
            return NULL;
        }
        size_t escaped_len = strlen(escaped);

        /* Room for: optional ',' + '"' + escaped + '"' + ']' + NUL. */
        if (escaped_len > SIZE_MAX - len - 5) {
            free(escaped);
            free(buffer);
            return NULL;
        }
        size_t need = len + (i > 0 ? 1 : 0) + escaped_len + 4;
        if (need > capacity) {
            size_t next = capacity;
            while (next < need) {
                if (next > SIZE_MAX / 2) { next = need; break; }
                next *= 2;
            }
            char *tmp = realloc(buffer, next);
            if (!tmp) {
                free(escaped);
                free(buffer);
                return NULL;
            }
            buffer = tmp;
            capacity = next;
        }

        if (i > 0)
            buffer[len++] = ',';
        buffer[len++] = '"';
        memcpy(buffer + len, escaped, escaped_len);
        len += escaped_len;
        buffer[len++] = '"';

        free(escaped);
    }

    buffer[len++] = ']';
    buffer[len] = '\0';
    return buffer;
}

/* Deep-copy a tag, including every element string. */
static NostrTag *tag_copy_deep(const NostrTag *tag) {
    if (!tag)
        return NULL;
    NostrTag *copy = nostr_tag_new(NULL, NULL);
    if (!copy)
        return NULL;
    for (size_t i = 0; i < tag->size; i++) {
        size_t before = copy->size;
        nostr_tag_append(copy, tag->data[i] ? tag->data[i] : "");
        if (copy->size != before + 1) { /* silent append OOM */
            nostr_tag_free(copy);
            return NULL;
        }
    }
    return copy;
}

/* Verified-grow append for owned collections. */
static int tags_append_checked(NostrTags *tags, NostrTag *tag) {
    size_t before = nostr_tags_size(tags);
    nostr_tags_append(tags, tag);
    return nostr_tags_size(tags) == before + 1 ? 0 : -1;
}

NostrTags *nostr_tags_get_all(NostrTags *tags, NostrTag *prefix) {
    if (!tags || !prefix)
        return NULL;

    /* LN-13 (security review 2026-11-29): deep-copy matches. The old shallow
     * copies aliased the source's NostrTag pointers, so freeing both
     * collections double-freed every shared tag (and freeing only the source
     * left this result dangling). */
    NostrTags *result = nostr_tags_new(0);
    if (!result)
        return NULL;

    for (size_t i = 0; i < nostr_tags_size(tags); i++) {
        if (nostr_tag_starts_with(tags->data[i], prefix)) {
            NostrTag *copy = tag_copy_deep(tags->data[i]);
            if (!copy || tags_append_checked(result, copy) != 0) {
                nostr_tag_free(copy);
                nostr_tags_free(result);
                return NULL;
            }
        }
    }

    return result;
}

NostrTags *nostr_tags_filter_out(NostrTags *tags, NostrTag *prefix) {
    if (!tags || !prefix)
        return NULL;

    NostrTags *filtered = nostr_tags_new(0);
    if (!filtered)
        return NULL;

    for (size_t i = 0; i < nostr_tags_size(tags); i++) {
        if (!nostr_tag_starts_with(tags->data[i], prefix)) {
            NostrTag *copy = tag_copy_deep(tags->data[i]);
            if (!copy || tags_append_checked(filtered, copy) != 0) {
                nostr_tag_free(copy);
                nostr_tags_free(filtered);
                return NULL;
            }
        }
    }

    return filtered;
}

NostrTags *nostr_tags_append_unique(NostrTags *tags, NostrTag *tag) {
    if (!tags || !tag)
        return NULL;

    for (size_t i = 0; i < nostr_tags_size(tags); i++) {
        if (nostr_tag_starts_with(tags->data[i], tag)) {
            return tags;
        }
    }

    // grow in place
    size_t new_count = nostr_tags_size(tags) + 1;
    NostrTag **new_data = (NostrTag **)realloc(tags->data, new_count * sizeof(NostrTag *));
    if (!new_data) {
        return NULL;
    }
    tags->data = new_data;
    tags->data[tags->count] = tag;
    tags->count = new_count;
    tags->capacity = new_count;
    return tags;
}

bool nostr_tags_contains_any(NostrTags *tags, const char *tag_name, char **values, size_t values_count) {
    if (!tags || !tag_name || !values)
        return false;

    for (size_t i = 0; i < nostr_tags_size(tags); i++) {
        NostrTag *tag = nostr_tags_get(tags, i);
        if (nostr_tag_size(tag) < 2)
            continue;

        if (strcmp(nostr_tag_get(tag, 0), tag_name) != 0)
            continue;

        for (size_t j = 0; j < values_count; j++) {
            if (strcmp(nostr_tag_get(tag, 1), values[j]) == 0) {
                return true;
            }
        }
    }

    return false;
}

/* Marshal multiple Tags (array of Tag) to a JSON array of arrays.
 * Same LN-04/LN-12 treatment as nostr_tag_to_json: linear indexed writes,
 * NULL propagation from the inner serializer, checked arithmetic. */
char *nostr_tags_to_json(NostrTags *tags) {
    size_t capacity = 256;
    char *buffer = malloc(capacity);
    if (!buffer)
        return NULL;

    buffer[0] = '[';
    size_t len = 1;

    for (size_t i = 0; i < nostr_tags_size(tags); i++) {
        char *tag_json = nostr_tag_to_json(nostr_tags_get(tags, i));
        if (!tag_json) {
            free(buffer);
            return NULL;
        }
        size_t tag_len = strlen(tag_json);

        /* Room for: optional ',' + tag_json + ']' + NUL. */
        if (tag_len > SIZE_MAX - len - 3) {
            free(tag_json);
            free(buffer);
            return NULL;
        }
        size_t need = len + (i > 0 ? 1 : 0) + tag_len + 2;
        if (need > capacity) {
            size_t next = capacity;
            while (next < need) {
                if (next > SIZE_MAX / 2) { next = need; break; }
                next *= 2;
            }
            char *tmp = realloc(buffer, next);
            if (!tmp) {
                free(tag_json);
                free(buffer);
                return NULL;
            }
            buffer = tmp;
            capacity = next;
        }

        if (i > 0)
            buffer[len++] = ',';
        memcpy(buffer + len, tag_json, tag_len);
        len += tag_len;

        free(tag_json);
    }

    buffer[len++] = ']';
    buffer[len] = '\0';
    return buffer;
}

size_t nostr_tags_size(const NostrTags *tags) {
    return tags ? tags->count : 0;
}

NostrTag *nostr_tags_get(const NostrTags *tags, size_t index) {
    return tags ? tags->data[index] : NULL;
}

void nostr_tags_set(NostrTags *tags, size_t index, NostrTag *tag) {
    if (!tags) return;
    tags->data[index] = tag;
}

void nostr_tags_append(NostrTags *tags, NostrTag *tag) {
    if (!tags) return;
    if (tags->count >= tags->capacity) {
        size_t new_capacity = tags->capacity ? tags->capacity * 2 : 4;
        NostrTag **new_data = (NostrTag **)realloc(tags->data, new_capacity * sizeof(NostrTag *));
        if (!new_data) {
            // Allocation failed; do not modify state
            return;
        }
        tags->data = new_data;
        tags->capacity = new_capacity;
    }
    tags->data[tags->count++] = tag;
}

size_t nostr_tag_size(const NostrTag *tag) {
    return tag ? string_array_size((StringArray *)tag) : 0;
}

const char *nostr_tag_get(const NostrTag *tag, size_t index) {
    return tag ? string_array_get((StringArray *)tag, index) : NULL;
}

void nostr_tag_set(NostrTag *tag, size_t index, const char *value) {
    if (!tag) return;
    string_array_set((StringArray *)tag, index, value);
}

void nostr_tag_append(NostrTag *tag, const char *value) {
    if (!tag) return;
    string_array_add((StringArray *)tag, value);
}

void nostr_tag_add(NostrTag *tag, const char *value) {
    if (!tag) return;
    string_array_add((StringArray *)tag, value);
}

void nostr_tag_reserve(NostrTag *tag, size_t capacity) {
    if (!tag) return;
    if (tag->capacity >= capacity) return;
    char **new_data = (char **)realloc(tag->data, capacity * sizeof(char *));
    if (!new_data) return; /* leave unchanged on alloc failure */
    tag->data = new_data;
    tag->capacity = capacity;
}

void nostr_tags_reserve(NostrTags *tags, size_t capacity) {
    if (!tags) return;
    if (tags->capacity >= capacity) return;
    NostrTag **new_data = (NostrTag **)realloc(tags->data, capacity * sizeof(NostrTag *));
    if (!new_data) return; /* leave unchanged on alloc failure */
    tags->data = new_data;
    tags->capacity = capacity;
}
