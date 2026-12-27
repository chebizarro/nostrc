#include <nostr/nip82/nip82.h>
#include <nostr-kinds.h>
#include <nostr-tag.h>

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *name;
    size_t offset;
    bool repeat;
    bool extension;
} Field;

#define FIELD(type, key, member) {key, offsetof(NostrNip82##type, member), false, false}
#define LIST(type, key, member) {key, offsetof(NostrNip82##type, member), true, false}
#define EXT(type, key, member, repeat) {key, offsetof(NostrNip82##type, member), repeat, true}

static const Field app_fields[] = {
    FIELD(App, "d", d), FIELD(App, "name", name), FIELD(App, "summary", summary),
    FIELD(App, "icon", icon), FIELD(App, "url", url), FIELD(App, "repository", repository),
    FIELD(App, "license", license), LIST(App, "image", images), LIST(App, "t", topics),
    LIST(App, "f", platforms), LIST(App, "a", repositories), {0}
};

static const Field release_fields[] = {
    FIELD(Release, "d", d), FIELD(Release, "i", i), FIELD(Release, "version", version),
    FIELD(Release, "c", channel), LIST(Release, "e", assets), {0}
};

static const Field asset_fields[] = {
    FIELD(Asset, "i", i), FIELD(Asset, "version", version), FIELD(Asset, "m", mime),
    FIELD(Asset, "x", sha256), FIELD(Asset, "size", size), LIST(Asset, "url", urls),
    LIST(Asset, "f", platforms), LIST(Asset, "supported_nip", supported_nips),
    FIELD(Asset, "min_platform_version", min_platform_version),
    FIELD(Asset, "target_platform_version", target_platform_version),
    FIELD(Asset, "min_allowed_version", min_allowed_version),
    FIELD(Asset, "version_code", version_code),
    FIELD(Asset, "min_allowed_version_code", min_allowed_version_code),
    LIST(Asset, "apk_certificate_hash", certificates),
    FIELD(Asset, "commit", commit), EXT(Asset, "variant", variant, false),
    EXT(Asset, "filename", filename, false), EXT(Asset, "executable", executables, true),
    {0}
};

static const Field legacy_aliases[] = {
    LIST(Asset, "apk_signature_hash", certificates),
    FIELD(Asset, "min_sdk_version", min_platform_version),
    FIELD(Asset, "target_sdk_version", target_platform_version), {0}
};

static bool nonempty(const char *s) { return s && *s; }
static bool eq(const char *a, const char *b) { return a && b && strcmp(a, b) == 0; }

static bool hex64(const char *s, bool lowercase)
{
    if (!s || strlen(s) != 64) return false;
    for (; *s; s++)
        if (!(*s >= '0' && *s <= '9') && !(*s >= 'a' && *s <= 'f') &&
            (lowercase || !(*s >= 'A' && *s <= 'F'))) return false;
    return true;
}

static bool decimal(const char *s)
{
    if (!nonempty(s)) return false;
    for (; *s; s++) if (*s < '0' || *s > '9') return false;
    return true;
}

static const Field *find_field(const Field *fields, const char *key)
{
    for (; fields->name; fields++)
        if (eq(fields->name, key)) return fields;
    return NULL;
}

static const char *tag_item(const NostrTag *tag, size_t i)
{
    return i < nostr_tag_size(tag) ? nostr_tag_get(tag, i) : NULL;
}

static bool append_copy(NostrTags *dst, const NostrTag *src)
{
    NostrTag *tag = nostr_tag_new(NULL);
    if (!tag) return false;
    for (size_t i = 0; i < nostr_tag_size(src); i++) {
        const char *value = nostr_tag_get(src, i);
        if (!value) { nostr_tag_free(tag); return false; }
        nostr_tag_append(tag, value);
    }
    if (nostr_tag_size(tag) != nostr_tag_size(src)) {
        nostr_tag_free(tag);
        return false;
    }
    size_t before = nostr_tags_size(dst);
    nostr_tags_append(dst, tag);
    if (nostr_tags_size(dst) > before) return true;
    nostr_tag_free(tag);
    return false;
}

static bool read_fields(const NostrEvent *event, void *out, const Field *fields,
                        bool legacy, unsigned *flags)
{
    NostrTags *tags = nostr_event_get_tags(event);
    for (size_t i = 0; i < nostr_tags_size(tags); i++) {
        const NostrTag *tag = nostr_tags_get(tags, i);
        const char *key = tag_item(tag, 0);
        const char *value = tag_item(tag, 1);
        const Field *field = find_field(fields, key);
        if (!field && legacy) field = find_field(legacy_aliases, key);
        if (!field) {
            if (!eq(key, "p") && !eq(key, "zap"))
                *flags |= NOSTR_NIP82_UNKNOWN_TAG;
            continue;
        }
        if (!value) return false;
        if (field->extension) *flags |= NOSTR_NIP82_UNKNOWN_TAG;
        char *slot = (char *)out + field->offset;
        if (field->repeat) {
            NostrTags **list = (NostrTags **)slot;
            if ((!*list && !(*list = nostr_tags_new(0))) ||
                !append_copy(*list, tag)) return false;
        } else {
            char **str = (char **)slot;
            if (*str || !(*str = strdup(value))) return false;
        }
    }
    return true;
}

static void clear_fields(void *out, const Field *fields)
{
    for (; fields->name; fields++) {
        char *slot = (char *)out + fields->offset;
        if (fields->repeat) nostr_tags_free(*(NostrTags **)slot);
        else free(*(char **)slot);
    }
}

#define FREE(type, name, content_cleanup) \
    void nostr_nip82_##name##_free(NostrNip82##type *obj) { \
        if (!obj) return; \
        clear_fields(obj, name##_fields); \
        content_cleanup; \
        free(obj); \
    }
FREE(App, app, free(obj->description))
FREE(Release, release, free(obj->notes))
FREE(Asset, asset, (void)0)
#undef FREE

static const char *tag_value(NostrTags *tags, size_t i)
{
    return tag_item(nostr_tags_get(tags, i), 1);
}

static const char *const platforms[] = {
    "android-arm64-v8a", "android-armeabi-v7a", "android-x86", "android-x86_64",
    "darwin-arm64", "darwin-x86_64", "linux-aarch64", "linux-x86_64", "linux-armv7l",
    "linux-riscv64", "windows-aarch64", "windows-x86_64", "ios-arm64",
    "freebsd-x86_64", "freebsd-aarch64", "wasm32", "wasm64", "wasi-wasm32",
    "wasi-wasm64", "web", NULL
};

static bool platform_known(const char *value)
{
    for (size_t i = 0; platforms[i]; i++)
        if (eq(platforms[i], value)) return true;
    return false;
}

static unsigned platform_flags(NostrTags *tags)
{
    bool known = false;
    unsigned flags = 0;
    for (size_t i = 0; i < nostr_tags_size(tags); i++) {
        if (platform_known(tag_value(tags, i))) known = true;
        else flags |= NOSTR_NIP82_UNKNOWN_TAG;
    }
    return flags | (known ? 0 : NOSTR_NIP82_MISSING_RECOMMENDED);
}

static char *copy_content(const NostrEvent *event)
{
    const char *content = nostr_event_get_content(event);
    return strdup(content ? content : "");
}

NostrNip82App *nostr_nip82_app_parse(const NostrEvent *event)
{
    if (!event || nostr_event_get_kind(event) != NOSTR_KIND_SOFTWARE_APPLICATION) return NULL;
    NostrNip82App *app = calloc(1, sizeof(*app));
    if (!app) return NULL;
    if (!read_fields(event, app, app_fields, false, &app->conformance) ||
        !nonempty(app->d) || !nonempty(app->name) || !(app->description = copy_content(event))) {
        nostr_nip82_app_free(app);
        return NULL;
    }
    app->conformance |= platform_flags(app->platforms);
    return app;
}

static bool release_d_matches(const char *d, const char *i, const char *version)
{
    if (!d || !nonempty(i) || !nonempty(version)) return false;
    size_t n = strlen(i);
    return strncmp(d, i, n) == 0 && d[n] == '@' && eq(d + n + 1, version);
}

NostrNip82Release *nostr_nip82_release_parse(const NostrEvent *event)
{
    if (!event || nostr_event_get_kind(event) != NOSTR_KIND_SOFTWARE_RELEASE) return NULL;
    NostrNip82Release *release = calloc(1, sizeof(*release));
    if (!release) return NULL;
    if (!read_fields(event, release, release_fields, false, &release->conformance) ||
        !release_d_matches(release->d, release->i, release->version) ||
        !nostr_tags_size(release->assets) || !(release->notes = copy_content(event))) goto invalid;
    for (size_t i = 0; i < nostr_tags_size(release->assets); i++)
        if (!hex64(tag_value(release->assets, i), true)) goto invalid;
    if (!nonempty(release->channel)) {
        free(release->channel);
        release->channel = strdup("main");
        if (!release->channel) goto invalid;
        release->conformance |= NOSTR_NIP82_MISSING_RECOMMENDED;
    }
    return release;
invalid:
    nostr_nip82_release_free(release);
    return NULL;
}

typedef struct {
    const char *mime;
    NostrNip82InstallMethod method;
    const char *platform_prefix;
} Mime;

#define MIME(mime, method, platform) {mime, NOSTR_NIP82_##method, platform}
static const Mime mimes[] = {
    MIME("application/vnd.android.package-archive", APK, "android-"),
    MIME("application/vnd.apple.ipa", IPA, "ios-"),
    MIME("application/x-apple-diskimage", DMG, "darwin-"),
    MIME("application/vnd.apple.installer+xml", PKG, "darwin-"),
    MIME("application/x-msi", MSI, "windows-"),
    MIME("application/vnd.appimage", APPIMAGE, "linux-"),
    MIME("application/vnd.flatpak", FLATPAK_BUNDLE, "linux-"),
    MIME("application/vnd.oci.image.manifest.v1+json", OCI, NULL),
    MIME("application/x-executable", ELF, "linux-"),
    MIME("application/x-mach-binary", MACH_O, "darwin-"),
    MIME("application/vnd.microsoft.portable-executable", PE, "windows-"),
    MIME("application/vsix", VSIX, NULL),
    MIME("application/x-chrome-extension", CRX, NULL),
    MIME("application/x-xpinstall", XPI, NULL),
    MIME("application/wasm", WASM, NULL),
    MIME("application/webbundle", WEB_BUNDLE, NULL),
    MIME("application/vnd.debian.binary-package", DEB, "linux-"),
    MIME("application/x-deb", DEB, "linux-"),
    MIME("application/x-debian-package", DEB, "linux-"),
    MIME("application/gzip", ARCHIVE, NULL),
    MIME("application/x-gzip", ARCHIVE, NULL),
    MIME("application/zip", ARCHIVE, NULL),
    MIME("application/x-tar", ARCHIVE, NULL),
    {0}
};
#undef MIME

static const Mime *find_mime(const char *mime)
{
    for (const Mime *m = mimes; m->mime; m++)
        if (eq(mime, m->mime)) return m;
    return NULL;
}

NostrNip82InstallMethod nostr_nip82_install_method(const char *mime)
{
    const Mime *m = find_mime(mime);
    return m ? m->method : NOSTR_NIP82_UNSUPPORTED;
}

static bool starts_with(const char *s, const char *prefix)
{
    return s && strncmp(s, prefix, strlen(prefix)) == 0;
}

NostrNip82Asset *nostr_nip82_asset_parse(const NostrEvent *event)
{
    if (!event) return NULL;
    int kind = nostr_event_get_kind(event);
    bool legacy = kind == NOSTR_KIND_FILE_METADATA;
    if (!legacy && kind != NOSTR_KIND_SOFTWARE_ASSET) return NULL;
    NostrNip82Asset *asset = calloc(1, sizeof(*asset));
    if (!asset) return NULL;
    if (!read_fields(event, asset, asset_fields, legacy, &asset->conformance) ||
        (!legacy && !nonempty(asset->i)) || !hex64(asset->sha256, false) ||
        !nonempty(asset->version) ||
        (asset->size && !decimal(asset->size)) ||
        (asset->version_code && !decimal(asset->version_code)) ||
        (asset->min_allowed_version_code && !decimal(asset->min_allowed_version_code))) goto invalid;
    asset->conformance |= platform_flags(asset->platforms);
    if (legacy) {
        if (!nonempty(asset->mime) || !nostr_tags_size(asset->urls) ||
            (asset->conformance & NOSTR_NIP82_MISSING_RECOMMENDED)) goto invalid;
        asset->conformance |= NOSTR_NIP82_LEGACY_1063;
    }
    NostrNip82InstallMethod method = nostr_nip82_install_method(asset->mime);
    if (method == NOSTR_NIP82_UNSUPPORTED || method == NOSTR_NIP82_DEB ||
        method == NOSTR_NIP82_ARCHIVE) asset->conformance |= NOSTR_NIP82_OUT_OF_SPEC_MIME;
    bool android = method == NOSTR_NIP82_APK;
    for (size_t i = 0; i < nostr_tags_size(asset->platforms); i++)
        android |= starts_with(tag_value(asset->platforms, i), "android-");
    if (android && (!asset->version_code || !nostr_tags_size(asset->certificates))) goto invalid;
    for (size_t i = 0; i < nostr_tags_size(asset->certificates); i++)
        if (!hex64(tag_value(asset->certificates, i), false)) goto invalid;
    if (!legacy && nonempty(nostr_event_get_content(event)))
        asset->conformance |= NOSTR_NIP82_UNKNOWN_TAG;
    return asset;
invalid:
    nostr_nip82_asset_free(asset);
    return NULL;
}

bool nostr_nip82_validate_chain(const NostrEvent *app_event, const NostrEvent *release_event,
                                const NostrEvent *asset_event)
{
    char asset_id[65];
    if (!app_event || !release_event || !asset_event ||
        nostr_event_get_kind(asset_event) != NOSTR_KIND_SOFTWARE_ASSET ||
        !eq(nostr_event_get_pubkey(app_event), nostr_event_get_pubkey(release_event)) ||
        !eq(nostr_event_get_pubkey(app_event), nostr_event_get_pubkey(asset_event))) return false;
    NostrNip82App *app = nostr_nip82_app_parse(app_event);
    NostrNip82Release *release = nostr_nip82_release_parse(release_event);
    NostrNip82Asset *asset = nostr_nip82_asset_parse(asset_event);
    bool linked = false;
    if (app && release && asset && eq(app->d, release->i) && eq(release->i, asset->i) &&
        nostr_event_validate(asset_event, asset_id) == NOSTR_EVENT_VALIDATION_OK) {
        for (size_t i = 0; i < nostr_tags_size(release->assets); i++) {
            if (eq(asset_id, tag_value(release->assets, i))) {
                linked = nostr_event_validate(app_event, NULL) == NOSTR_EVENT_VALIDATION_OK &&
                         nostr_event_validate(release_event, NULL) == NOSTR_EVENT_VALIDATION_OK;
                break;
            }
        }
    }
    nostr_nip82_app_free(app);
    nostr_nip82_release_free(release);
    nostr_nip82_asset_free(asset);
    return linked;
}

static NostrEvent *build_event(int kind, int64_t ts, const char *content,
                               const void *data, const Field *fields)
{
    if (!data || ts <= 0) return NULL;
    NostrEvent *event = nostr_event_new();
    NostrTags *tags = nostr_tags_new(0);
    if (!event || !tags) goto invalid;
    for (; fields->name; fields++) {
        const char *slot = (const char *)data + fields->offset;
        if (fields->repeat) {
            NostrTags *list = *(NostrTags *const *)slot;
            if (fields->extension && nostr_tags_size(list)) goto invalid;
            for (size_t i = 0; i < nostr_tags_size(list); i++) {
                const NostrTag *tag = nostr_tags_get(list, i);
                if (!eq(tag_item(tag, 0), fields->name) ||
                    !nonempty(tag_item(tag, 1)) || !append_copy(tags, tag)) goto invalid;
            }
        } else {
            const char *value = *(char *const *)slot;
            if (!value) continue;
            if (fields->extension || !nonempty(value)) goto invalid;
            NostrTag *tag = nostr_tag_new(fields->name, value, NULL);
            if (nostr_tag_size(tag) != 2) {
                nostr_tag_free(tag);
                goto invalid;
            }
            size_t before = nostr_tags_size(tags);
            nostr_tags_append(tags, tag);
            if (nostr_tags_size(tags) == before) {
                nostr_tag_free(tag);
                goto invalid;
            }
        }
    }
    nostr_event_set_kind(event, kind);
    nostr_event_set_created_at(event, ts);
    nostr_event_set_content(event, content ? content : "");
    if (!nostr_event_get_content(event)) goto invalid;
    nostr_event_set_tags(event, tags);
    return event;
invalid:
    nostr_tags_free(tags);
    nostr_event_free(event);
    return NULL;
}

NostrEvent *nostr_nip82_app_build(const NostrNip82App *app, int64_t ts)
{
    if (!app) return NULL;
    NostrEvent *event = build_event(NOSTR_KIND_SOFTWARE_APPLICATION, ts, app->description, app, app_fields);
    NostrNip82App *parsed = nostr_nip82_app_parse(event);
    bool ok = parsed && !parsed->conformance;
    nostr_nip82_app_free(parsed);
    if (ok) return event;
    nostr_event_free(event);
    return NULL;
}

NostrEvent *nostr_nip82_release_build(const NostrNip82Release *release, int64_t ts)
{
    if (!release || !nonempty(release->i) || !nonempty(release->version)) return NULL;
    size_t i = strlen(release->i), v = strlen(release->version);
    if (v > SIZE_MAX - i - 2) return NULL;
    char *d = malloc(i + v + 2);
    if (!d) return NULL;
    memcpy(d, release->i, i);
    d[i] = '@';
    memcpy(d + i + 1, release->version, v + 1);
    NostrNip82Release copy = *release;
    copy.d = release->d ? release->d : d;
    copy.channel = release->channel ? release->channel : "main";
    NostrEvent *event = build_event(NOSTR_KIND_SOFTWARE_RELEASE, ts, copy.notes, &copy, release_fields);
    free(d);
    NostrNip82Release *parsed = nostr_nip82_release_parse(event);
    if (parsed) {
        nostr_nip82_release_free(parsed);
        return event;
    }
    nostr_event_free(event);
    return NULL;
}

NostrEvent *nostr_nip82_asset_build(const NostrNip82Asset *asset, int64_t ts)
{
    if (!asset || (asset->conformance & NOSTR_NIP82_LEGACY_1063)) return NULL;
    NostrEvent *event = build_event(NOSTR_KIND_SOFTWARE_ASSET, ts, "", asset, asset_fields);
    NostrNip82Asset *parsed = nostr_nip82_asset_parse(event);
    bool ok = parsed && !parsed->conformance;
    for (size_t i = 0; ok && i < nostr_tags_size(parsed->platforms); i++)
        ok = nostr_nip82_asset_matches_platform(parsed, tag_value(parsed->platforms, i));
    nostr_nip82_asset_free(parsed);
    if (ok) return event;
    nostr_event_free(event);
    return NULL;
}

bool nostr_nip82_asset_matches_platform(const NostrNip82Asset *asset, const char *platform)
{
    if (!asset || !platform_known(platform)) return false;
    const Mime *m = find_mime(asset->mime);
    if (!m || (m->platform_prefix && !starts_with(platform, m->platform_prefix))) return false;
    size_t n = nostr_tags_size(asset->platforms);
    if (!n) return true;
    for (size_t i = 0; i < n; i++)
        if (eq(platform, tag_value(asset->platforms, i))) return true;
    return false;
}

static char *encode_id(const char *prefix, const char *separator, const char *pubkey, const char *d)
{
    static const char hex[] = "0123456789abcdef";
    if (!hex64(pubkey, true) || !nonempty(d)) return NULL;
    size_t n = strlen(d);
    if (n > 80) return NULL;
    for (size_t i = 0; i < n; i++)
        if ((unsigned char)d[i] < 32 || d[i] == 127) return NULL;

    size_t p = strlen(prefix), s = strlen(separator);
    char *out = malloc(p + 64 + s + 2 * n + 1);
    if (!out) return NULL;
    memcpy(out, prefix, p);
    memcpy(out + p, pubkey, 64);
    memcpy(out + p + 64, separator, s);
    char *dst = out + p + 64 + s;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)d[i];
        *dst++ = hex[c >> 4];
        *dst++ = hex[c & 15];
    }
    *dst = 0;
    return out;
}

char *nostr_nip82_package_name(const char *pubkey, const char *d)
{
    return encode_id("nip82-", "-", pubkey, d);
}

char *nostr_nip82_appstream_id(const char *pubkey, const char *d)
{
    return encode_id("org.nostr.nip82.p", ".a", pubkey, d);
}
