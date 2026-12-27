#include <nostr/nip82/nip82.h>
#include <nostr-kinds.h>

#include <limits.h>
#include <string.h>

static bool text_selector(const char *s)
{
    if (!s) return false;
    while (*s && strchr(" \t\r\n\v\f", *s)) s++;
    return *s != 0;
}

static bool full_hex(const char *s)
{
    return s && strlen(s) == 64 && strspn(s, "0123456789abcdef") == 64;
}

static NostrFilter *filter_new(int kind, const char *author, int limit)
{
    if (limit <= 0 || (author && !full_hex(author))) return NULL;
    NostrFilter *f = nostr_filter_new();
    if (!f) return NULL;
    nostr_filter_set_kinds(f, &kind, 1);
    if (author) nostr_filter_set_authors(f, &author, 1);
    nostr_filter_set_limit(f, limit);
    if (nostr_filter_kinds_len(f) == 1 && (!author || nostr_filter_authors_len(f) == 1))
        return f;
    nostr_filter_free(f);
    return NULL;
}

static bool add_tag(NostrFilter *f, const char *key, const char *value)
{
    if (!value) return true;
    if (!text_selector(value)) return false;
    size_t before = nostr_filter_tags_len(f);
    nostr_filter_tags_append(f, key, value, NULL);
    return nostr_filter_tags_len(f) > before;
}

NostrFilter *nostr_nip82_app_filter(const char *author, const char *d,
                                   const char *platform, const char *search, int limit)
{
    if ((!author && !d && !platform && !search) || (search && !text_selector(search))) return NULL;
    NostrFilter *f = filter_new(NOSTR_KIND_SOFTWARE_APPLICATION, author, limit);
    if (!f) return NULL;
    if (search) nostr_filter_set_search(f, search);
    if (add_tag(f, "d", d) && add_tag(f, "f", platform) && (!search || nostr_filter_get_search(f)))
        return f;
    nostr_filter_free(f);
    return NULL;
}

NostrFilter *nostr_nip82_release_filter(const char *author, const char *app_id,
                                       const char *channel, int limit)
{
    if (!author && !app_id) return NULL;
    NostrFilter *f = filter_new(NOSTR_KIND_SOFTWARE_RELEASE, author, limit);
    if (!f) return NULL;
    if (add_tag(f, "i", app_id) && add_tag(f, "c", channel)) return f;
    nostr_filter_free(f);
    return NULL;
}

NostrFilter *nostr_nip82_asset_filter(const char *author, const char *const *ids,
                                     size_t count, bool legacy)
{
    if (!author || !ids || !count || count > INT_MAX) return NULL;
    for (size_t i = 0; i < count; i++)
        if (!full_hex(ids[i])) return NULL;
    int kind = legacy ? NOSTR_KIND_FILE_METADATA : NOSTR_KIND_SOFTWARE_ASSET;
    NostrFilter *f = filter_new(kind, author, (int)count);
    if (!f) return NULL;
    nostr_filter_set_ids(f, ids, count);
    if (nostr_filter_ids_len(f) == count) return f;
    nostr_filter_free(f);
    return NULL;
}
