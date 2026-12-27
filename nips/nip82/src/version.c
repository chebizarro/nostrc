#include <nostr/nip82/nip82.h>

#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *ptr;
    size_t len;
} Span;

typedef struct {
    Span core[3];
    const char *pre;
    size_t pre_len;
} SemVer;

static bool digit(char c) { return c >= '0' && c <= '9'; }
static char lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c + ('a' - 'A')) : c; }
static bool identifier(char c)
{
    return digit(c) || (lower(c) >= 'a' && lower(c) <= 'z') || c == '-';
}

static bool numeric(Span s)
{
    if (!s.len) return false;
    for (size_t i = 0; i < s.len; i++)
        if (!digit(s.ptr[i])) return false;
    return true;
}

static int size_compare(size_t a, size_t b) { return (a > b) - (a < b); }

static int number_compare(Span a, Span b)
{
    while (a.len && *a.ptr == '0') { a.ptr++; a.len--; }
    while (b.len && *b.ptr == '0') { b.ptr++; b.len--; }
    if (a.len != b.len) return size_compare(a.len, b.len);
    int cmp = memcmp(a.ptr, b.ptr, a.len);
    return (cmp > 0) - (cmp < 0);
}

static int segment_compare(Span a, Span b, bool fold)
{
    bool an = numeric(a), bn = numeric(b);
    if (an != bn) return an ? -1 : 1;
    if (an) return number_compare(a, b);
    for (size_t i = 0; i < a.len && i < b.len; i++) {
        unsigned char ac = (unsigned char)(fold ? lower(a.ptr[i]) : a.ptr[i]);
        unsigned char bc = (unsigned char)(fold ? lower(b.ptr[i]) : b.ptr[i]);
        if (ac != bc) return ac < bc ? -1 : 1;
    }
    return size_compare(a.len, b.len);
}

static const char *parse_identifiers(const char *s, bool prerelease)
{
    for (;;) {
        const char *start = s;
        while (identifier(*s)) s++;
        Span part = {start, (size_t)(s - start)};
        if (!part.len || (prerelease && part.len > 1 && *start == '0' && numeric(part))) return NULL;
        if (*s != '.') return s;
        s++;
    }
}

static bool semver(const char *s, SemVer *out)
{
    *out = (SemVer){0};
    for (size_t i = 0; i < 3; i++) {
        const char *start = s;
        while (digit(*s)) s++;
        if (s == start || (s - start > 1 && *start == '0')) return false;
        out->core[i] = (Span){start, (size_t)(s - start)};
        if (i < 2 && *s++ != '.') return false;
    }
    if (*s == '-') {
        out->pre = ++s;
        s = parse_identifiers(s, true);
        if (!s) return false;
        out->pre_len = (size_t)(s - out->pre);
    }
    if (*s == '+') s = parse_identifiers(s + 1, false);
    return s && !*s;
}

static int compare_segments(const char *a, size_t al, const char *b, size_t bl,
                            const char *delims, bool fold)
{
    if (!al || !bl) return size_compare(!!al, !!bl);
    for (;;) {
        size_t an = 0, bn = 0;
        while (an < al && !strchr(delims, a[an])) an++;
        while (bn < bl && !strchr(delims, b[bn])) bn++;
        int cmp = segment_compare((Span){a, an}, (Span){b, bn}, fold);
        if (cmp) return cmp;
        if (an == al || bn == bl) return size_compare(an < al, bn < bl);
        a += an + 1; al -= an + 1;
        b += bn + 1; bl -= bn + 1;
    }
}

int nostr_nip82_version_compare(const char *a, const char *b)
{
    if (!a) a = "";
    if (!b) b = "";
    SemVer av, bv;
    if (!semver(a, &av) || !semver(b, &bv))
        return compare_segments(a, strlen(a), b, strlen(b), ".-_", true);
    for (size_t i = 0; i < 3; i++) {
        int cmp = number_compare(av.core[i], bv.core[i]);
        if (cmp) return cmp;
    }
    if (!av.pre || !bv.pre) return size_compare(!av.pre, !bv.pre);
    return compare_segments(av.pre, av.pre_len, bv.pre, bv.pre_len, ".", false);
}

char *nostr_nip82_version_to_dpkg(const char *version)
{
    SemVer v;
    if (!version || !semver(version, &v)) return NULL;
    size_t core = (size_t)(v.core[2].ptr - version) + v.core[2].len;
    if (v.pre_len > (SIZE_MAX - core - 2) / 3) return NULL;
    char *out = malloc(core + 3 * v.pre_len + 2);
    if (!out) return NULL;
    memcpy(out, version, core);
    char *dst = out + core;
    if (v.pre) {
        *dst++ = '~'; /* prerelease sorts before the corresponding stable */
        for (size_t offset = 0; offset < v.pre_len;) {
            size_t n = strcspn(v.pre + offset, ".+");
            Span part = {v.pre + offset, n};
            if (offset) *dst++ = 'a'; /* below all encoded character pairs */
            if (numeric(part)) {
                *dst++ = 'b'; /* numeric < alphanumeric, with dpkg numeric runs */
                memcpy(dst, part.ptr, n);
                dst += n;
            } else {
                *dst++ = 'c';
                for (size_t i = 0; i < n; i++) {
                    unsigned char c = (unsigned char)part.ptr[i];
                    *dst++ = (char)('b' + c / 26);
                    *dst++ = (char)('b' + c % 26);
                }
            }
            offset += n + 1;
        }
    }
    *dst = 0;
    return out;
}
