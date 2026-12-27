#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <nostr/nip82/nip82.h>
#include <nostr-kinds.h>
#include <nostr-tag.h>

#define KEY1 "0000000000000000000000000000000000000000000000000000000000000001"
#define KEY2 "0000000000000000000000000000000000000000000000000000000000000002"

static NostrEvent *fixture(const char *dir, const char *file)
{
    char path[4096];
    int len = snprintf(path, sizeof(path), "%s/%s.json", dir, file);
    assert(len > 0 && (size_t)len < sizeof(path));
    FILE *f = fopen(path, "rb");
    assert(f);
    char json[32768];
    size_t n = fread(json, 1, sizeof(json), f);
    assert(!ferror(f) && feof(f) && n > 0 && n < sizeof(json));
    fclose(f);
    json[n] = 0;
    NostrEvent *e = nostr_event_new();
    assert(e && nostr_event_deserialize_signed(e, json, NULL) == NOSTR_EVENT_VALIDATION_OK);
    assert(nostr_event_validate(e, NULL) == NOSTR_EVENT_VALIDATION_OK);
    return e;
}

static void fixture_tests(const char *dir)
{
    NostrEvent *app = fixture(dir, "armada-app");
    NostrEvent *release = fixture(dir, "armada-release");
    NostrEvent *asset = fixture(dir, "armada-asset-0");
    NostrEvent *previous_release = fixture(dir, "armada-previous-release");
    NostrEvent *previous_asset = fixture(dir, "armada-previous-asset");
    NostrEvent *legacy = fixture(dir, "legacy-asset");
    assert(nostr_nip82_validate_chain(app, release, asset));
    assert(nostr_nip82_validate_chain(app, previous_release, previous_asset));
    assert(!nostr_nip82_validate_chain(app, release, previous_asset));
    assert(!nostr_nip82_validate_chain(app, release, legacy));

    NostrNip82App *a = nostr_nip82_app_parse(app);
    assert(a && !strcmp(a->d, "buzz.armada.app") && !strcmp(a->name, "Armada"));
    NostrNip82Release *r = nostr_nip82_release_parse(release);
    assert(r && !strcmp(r->i, a->d) && !strcmp(r->channel, "main"));
    NostrNip82Asset *s = nostr_nip82_asset_parse(asset);
    assert(s && (s->conformance & NOSTR_NIP82_UNKNOWN_TAG));
    assert(s->filename && s->version_code && nostr_tags_size(s->certificates) == 1);
    assert(nostr_nip82_asset_matches_platform(s, "android-arm64-v8a"));
    assert(!nostr_nip82_asset_matches_platform(s, "android-x86_64"));
    assert(!nostr_nip82_asset_matches_platform(s, "linux-x86_64"));
    NostrNip82Asset *l = nostr_nip82_asset_parse(legacy);
    assert(l && (l->conformance & NOSTR_NIP82_LEGACY_1063) && !l->i);
    assert(nostr_tags_size(l->urls) == 2 && nostr_tags_size(l->certificates) == 1);
    assert(!nostr_nip82_asset_build(l, 1));

    nostr_event_set_content(asset, "tampered");
    assert(!nostr_nip82_validate_chain(app, release, asset));

    nostr_nip82_app_free(a);
    nostr_nip82_release_free(r);
    nostr_nip82_asset_free(s);
    nostr_nip82_asset_free(l);
    nostr_event_free(app);
    nostr_event_free(release);
    nostr_event_free(asset);
    nostr_event_free(previous_release);
    nostr_event_free(previous_asset);
    nostr_event_free(legacy);
}

static void add(NostrEvent *event, const char *key, const char *value)
{
    nostr_tags_append(nostr_event_get_tags(event), nostr_tag_new(key, value, NULL));
}

static void builders_and_negative_cases(void)
{
    NostrTags *platforms = nostr_tags_new(1, nostr_tag_new("f", "linux-x86_64", NULL));
    NostrNip82App a = {.d = "test.app", .name = "Test app", .platforms = platforms};
    NostrEvent *app = nostr_nip82_app_build(&a, 100);
    assert(app && nostr_event_get_kind(app) == NOSTR_KIND_SOFTWARE_APPLICATION);
    assert(!nostr_event_get_sig(app) || !*nostr_event_get_sig(app));
    assert(!nostr_event_sign(app, KEY1));

    NostrNip82Asset s = {
        .i = a.d, .version = "1.2.3+asset", .sha256 = KEY1,
        .mime = "application/vnd.flatpak", .platforms = platforms, .size = "42"
    };
    NostrEvent *asset = nostr_nip82_asset_build(&s, 100);
    assert(asset && nostr_event_get_kind(asset) == NOSTR_KIND_SOFTWARE_ASSET);
    assert(!nostr_event_sign(asset, KEY1));
    char *id = nostr_event_get_id(asset);
    NostrTags *refs = nostr_tags_new(1, nostr_tag_new("e", id, "wss://example.org", NULL));
    NostrNip82Release r = {.i = a.d, .version = "1.2.3", .assets = refs, .notes = "notes"};
    NostrEvent *release = nostr_nip82_release_build(&r, 100);
    assert(release && nostr_event_get_created_at(release) == 100);
    NostrNip82Release *parsed = nostr_nip82_release_parse(release);
    assert(parsed && !strcmp(parsed->d, "test.app@1.2.3") && !strcmp(parsed->channel, "main"));
    assert(!strcmp(nostr_tag_get(nostr_tags_get(parsed->assets, 0), 2), "wss://example.org"));
    nostr_nip82_release_free(parsed);
    assert(!nostr_event_sign(release, KEY1));
    assert(nostr_nip82_validate_chain(app, release, asset));

    /* Attribution names the right key but the app is validly signed by a
     * different key. The release and asset still have valid signed links. */
    NostrEvent *other_app = nostr_nip82_app_build(&a, 100);
    assert(other_app);
    add(other_app, "p", nostr_event_get_pubkey(app));
    add(other_app, "zap", nostr_event_get_pubkey(app));
    assert(!nostr_event_sign(other_app, KEY2));
    assert(!nostr_nip82_validate_chain(other_app, release, asset));
    nostr_event_free(other_app);

    NostrEvent *bad = nostr_event_copy(app);
    add(bad, "name", "duplicate");
    assert(!nostr_nip82_app_parse(bad));
    nostr_event_free(bad);

    bad = nostr_event_copy(app);
    NostrTags *tags = nostr_tags_new(3, nostr_tag_new("d", "a", NULL),
        nostr_tag_new("summary", "", NULL), nostr_tag_new("summary", "second", NULL));
    nostr_event_set_tags(bad, tags);
    add(bad, "name", "Name");
    assert(!nostr_nip82_app_parse(bad)); /* empty first value is still a duplicate */
    nostr_event_set_tags(bad, nostr_tags_new(1, nostr_tag_new("d", "a", NULL)));
    assert(!nostr_nip82_app_parse(bad)); /* missing name */
    add(bad, "name", "Name");
    NostrNip82App *without_platform = nostr_nip82_app_parse(bad);
    assert(without_platform && without_platform->conformance == NOSTR_NIP82_MISSING_RECOMMENDED);
    assert(!nostr_nip82_app_build(without_platform, 100));
    nostr_nip82_app_free(without_platform);
    nostr_tags_append(nostr_event_get_tags(bad), nostr_tag_new("f", NULL));
    assert(!nostr_nip82_app_parse(bad)); /* short known tag is invalid, not a crash */
    nostr_event_free(bad);

    r.d = "test.app@bad";
    assert(!nostr_nip82_release_build(&r, 100));
    r.d = NULL;
    r.assets = NULL;
    assert(!nostr_nip82_release_build(&r, 100));

    bad = nostr_event_copy(asset);
    nostr_event_set_tags(bad, nostr_tags_new(0));
    add(bad, "i", a.d);
    add(bad, "version", "1.2.3");
    add(bad, "x", KEY1);
    add(bad, "f", "linux-x86_64");
    add(bad, "m", "application/gzip");
    add(bad, "filename", "test.tar.gz");
    add(bad, "executable", "bin/test");
    add(bad, "variant", "cli");
    add(bad, "h", KEY2);
    NostrNip82Asset *compat = nostr_nip82_asset_parse(bad);
    assert(compat && compat->conformance == (NOSTR_NIP82_OUT_OF_SPEC_MIME | NOSTR_NIP82_UNKNOWN_TAG));
    assert(compat->filename && compat->variant && nostr_tags_size(compat->executables) == 1);
    assert(!nostr_nip82_asset_build(compat, 100));
    nostr_nip82_asset_free(compat);
    add(bad, "m", "application/vnd.flatpak");
    assert(!nostr_nip82_asset_parse(bad));
    nostr_event_free(bad);

    s.sha256 = "not-a-sha256";
    assert(!nostr_nip82_asset_build(&s, 100));
    s.sha256 = KEY1;
    s.mime = "application/vnd.debian.binary-package";
    assert(nostr_nip82_install_method(s.mime) == NOSTR_NIP82_DEB);
    assert(!nostr_nip82_asset_build(&s, 100));
    s.mime = "application/x-apple-diskimage";
    assert(!nostr_nip82_asset_matches_platform(&s, "linux-x86_64"));
    assert(!nostr_nip82_asset_build(&s, 100));
    s.platforms = NULL;
    assert(nostr_nip82_asset_matches_platform(&s, "darwin-arm64"));
    assert(!nostr_nip82_asset_matches_platform(&s, "linux-x86_64"));
    assert(nostr_nip82_install_method("application/octet-stream") == NOSTR_NIP82_UNSUPPORTED);

    nostr_tags_free(platforms);
    nostr_tags_free(refs);
    nostr_event_free(app);
    nostr_event_free(release);
    nostr_event_free(asset);
    free(id);
}

static void filters(void)
{
    NostrFilter *f = nostr_nip82_app_filter(NULL, NULL, "linux-x86_64", NULL, 10);
    assert(f && nostr_filter_get_limit(f) == 10);
    char *json = nostr_filter_serialize_compact(f);
    assert(json && strstr(json, "\"kinds\":[32267]") && strstr(json, "\"#f\":[\"linux-x86_64\"]"));
    free(json);
    nostr_filter_free(f);
    f = nostr_nip82_app_filter(NULL, NULL, NULL, "Armada", 5);
    assert(f && !strcmp(nostr_filter_get_search(f), "Armada"));
    nostr_filter_free(f);
    assert(!nostr_nip82_app_filter(NULL, NULL, NULL, NULL, 10));
    assert(!nostr_nip82_app_filter(NULL, NULL, NULL, " \t", 10));
    assert(!nostr_nip82_app_filter("bad", NULL, NULL, NULL, 10));
    assert(!nostr_nip82_app_filter(NULL, NULL, "linux-x86_64", NULL, 0));

    f = nostr_nip82_release_filter(KEY1, "test.app", "main", 8);
    assert(f && nostr_filter_authors_len(f) == 1);
    json = nostr_filter_serialize_compact(f);
    assert(json && strstr(json, "\"kinds\":[30063]") && strstr(json, "\"#i\":[\"test.app\"]"));
    assert(strstr(json, "\"#c\":[\"main\"]"));
    free(json);
    nostr_filter_free(f);
    assert(!nostr_nip82_release_filter(NULL, NULL, "main", 8));

    const char *ids[] = {KEY2};
    f = nostr_nip82_asset_filter(KEY1, ids, 1, false);
    assert(f && nostr_filter_kinds_get(f, 0) == NOSTR_KIND_SOFTWARE_ASSET);
    assert(!strcmp(nostr_filter_ids_get(f, 0), KEY2));
    nostr_filter_free(f);
    f = nostr_nip82_asset_filter(KEY1, ids, 1, true);
    assert(f && nostr_filter_kinds_get(f, 0) == NOSTR_KIND_FILE_METADATA);
    nostr_filter_free(f);
    assert(!nostr_nip82_asset_filter(NULL, ids, 1, true));
    assert(!nostr_nip82_asset_filter(KEY1, ids, 0, false));
}

static void identifiers(void)
{
    char *a = nostr_nip82_package_name(KEY1, "org.Example/desktop");
    char *b = nostr_nip82_package_name(KEY2, "org.Example/desktop");
    char *c = nostr_nip82_package_name(KEY1, "org.example/desktop");
    assert(a && b && c && strcmp(a, b) && strcmp(a, c));
    assert(strstr(a, KEY1) && strspn(a, "abcdefghijklmnopqrstuvwxyz0123456789+.-") == strlen(a));
    free(a); free(b); free(c);
    a = nostr_nip82_appstream_id(KEY1, "../");
    assert(a && !strcmp(a, "org.nostr.nip82.p" KEY1 ".a2e2e2f"));
    free(a);
    assert(!nostr_nip82_package_name("123", "test.app"));
    assert(!nostr_nip82_package_name(KEY1, ""));
    assert(!nostr_nip82_package_name(KEY1, "a\nb"));
    char long_id[82];
    memset(long_id, 'x', sizeof(long_id) - 1);
    long_id[sizeof(long_id) - 1] = 0;
    assert(!nostr_nip82_package_name(KEY1, long_id));
}

static const char *const ordered[] = {
    "0.9.8", "1.0.0-2", "1.0.0-10", "1.0.0-99999999999999999999999",
    "1.0.0--", "1.0.0-01A", "1.0.0-A", "1.0.0-Z", "1.0.0-a",
    "1.0.0-a.2", "1.0.0-a.10", "1.0.0-a.10.alpha", "1.0.0-a.11.alpha",
    "1.0.0-a.alpha", "1.0.0-a-", "1.0.0-a0", "1.0.0-alpha",
    "1.0.0-alpha.1", "1.0.0-alpha.beta", "1.0.0-beta", "1.0.0-beta.2",
    "1.0.0-beta.11", "1.0.0-rc.1", "1.0.0", "1.0.1-rc1", "1.0.1",
    "1.0.9", "1.0.10-pre", "1.1.0", "2.0.0", "10.0.0-1", "10.0.0", "10.0.1"
};

static void versions(bool emit)
{
    for (size_t i = 0; i < sizeof(ordered) / sizeof(*ordered); i++) {
        char decorated[128];
        snprintf(decorated, sizeof(decorated), "%s+z.0001", ordered[i]);
        char *left = nostr_nip82_version_to_dpkg(ordered[i]);
        char *right = nostr_nip82_version_to_dpkg(decorated);
        assert(left && right && !strcmp(left, right));
        assert(!nostr_nip82_version_compare(ordered[i], decorated));
        if (emit) printf("%s\n", left);
        free(left); free(right);
        for (size_t j = 0; j < i; j++) {
            assert(nostr_nip82_version_compare(ordered[j], ordered[i]) < 0);
            assert(nostr_nip82_version_compare(ordered[i], ordered[j]) > 0);
        }
    }
    assert(nostr_nip82_version_compare("9", "10") < 0);
    assert(nostr_nip82_version_compare("0009", "9") == 0);
    assert(nostr_nip82_version_compare("1.0", "1.0.0") < 0);
    assert(nostr_nip82_version_compare("V1_Alpha", "v1-alpha") == 0);
    assert(nostr_nip82_version_compare("1.0", "1.0-") < 0);
    assert(nostr_nip82_version_compare("1.0-2", "1.0-alpha") < 0);
    assert(!nostr_nip82_version_to_dpkg("v1.0.0"));
    assert(!nostr_nip82_version_to_dpkg("1.0.0-01"));
    assert(!nostr_nip82_version_to_dpkg("1.0.0+"));
    assert(!nostr_nip82_version_to_dpkg("1.0.0:bad"));
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    if (!strcmp(argv[1], "--dpkg-vectors")) {
        versions(true);
        return 0;
    }
    versions(false);
    filters();
    identifiers();
    builders_and_negative_cases();
    fixture_tests(argv[1]);
    return 0;
}
