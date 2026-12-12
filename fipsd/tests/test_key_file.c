/* Persistent identity from fips.key beside the loaded config (nostrc-z5fxs,
 * upstream bbf9f1e5 config/tests/removed_nsec.rs, ephemeral_refusal.rs).
 * A loaded file (and each layer of a search-path load) setting
 * node.identity.nsec is refused, naming the key path and never the key; a
 * parsed (embedding host) configuration keeps nsec. persistent: true
 * generates fips.key (0600, exclusive) and fips.pub once, then reuses the
 * key across restarts; ephemeral starts write only fips.pub and are refused
 * beside a key, a dangling symlink included. Fail-closed key loading: group
 * or other access, a directory, a FIFO (without blocking), an oversized,
 * empty, NUL-holding or invalid file, and an unwritable directory for a generated key.
 * A symlinked 0600 key is used (warned); a fips.pub symlink is not written
 * through. No log line carries key material. */
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "config/key_file.h"
#include "host_os.h"
#include "log.h"
#include "test_tmpdir.h"
#include <fips/identity/encoding.h>
#include <fips/identity/mod.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define HEX_A "a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebfc0"
#define HEX_B "1111111111111111111111111111111111111111111111111111111111111111"
static const char *root;
static fips_secp *secp;
static char logged[1 << 16]; static size_t logged_len;
static int log_line(void *ctx, const char *line, size_t len)
{
    (void)ctx;
    if (logged_len + len < sizeof logged) { memcpy(logged + logged_len, line, len); logged_len += len; logged[logged_len] = 0; }
    return 0;
}
static char *path_in(const char *dir, const char *name)
{
    size_t n = strlen(dir) + strlen(name) + 2; char *p = malloc(n); assert(p);
    snprintf(p, n, "%s/%s", dir, name); return p;
}
static char *fresh_dir(const char *name)
{
    char *d = path_in(root, name); assert(mkdir(d, 0700) == 0); return d;
}
static void put(const char *path, const char *text, mode_t mode)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600); assert(fd >= 0);
    assert(write(fd, text, strlen(text)) == (ssize_t)strlen(text)); close(fd);
    assert(chmod(path, mode) == 0);
}
static char *slurp(const char *path)
{
    static char buf[8192]; FILE *f = fopen(path, "rb"); if (!f) return NULL;
    size_t n = fread(buf, 1, sizeof buf - 1, f); fclose(f); buf[n] = 0; return buf;
}
static fipsd_config *load_yaml(const char *dir, const char *identity)
{
    char *cfg = path_in(dir, "fips.yaml"), text[512];
    snprintf(text, sizeof text, "node: {identity: {%s}}\ntransports: {udp: {bind_addr: '127.0.0.1:0'}}\n", identity);
    put(cfg, text, 0600);
    fipsd_config_log log = {0};
    fipsd_config *c = fipsd_config_load(cfg, &log);
    if (!c) snprintf(logged + logged_len, sizeof logged - logged_len, "%s\n", log.error), logged_len = strlen(logged);
    fipsd_config_log_clear(&log); free(cfg);
    return c;
}
/* Resolve once; returns the npub (static) or NULL on refusal. */
static const char *resolve(const fipsd_config *c, fipsd_identity_source *src)
{
    static char npub[FIPS_NIP19_CAPACITY]; fips_identity *id = NULL;
    if (fipsd_identity_resolve(c, secp, fipsd_host_os_entropy(), &id, src) != 0) { assert(!id); return NULL; }
    assert(id && fips_identity_npub(id, npub, sizeof npub) == FIPS_IDENTITY_OK);
    fips_identity_destroy(id); return npub;
}
static void removed_nsec(void)
{
    char *d = fresh_dir("removed");
    size_t before = logged_len;
    assert(!load_yaml(d, "nsec: '" HEX_A "', persistent: true"));
    char *key = path_in(d, "fips.key");
    assert(strstr(logged + before, "sets node.identity.nsec, which is no longer read") && strstr(logged + before, key));
    assert(access(key, F_OK) != 0); /* nothing written or moved */
    fipsd_config *c = load_yaml(d, "nsec: null, persistent: false"); assert(c); fipsd_config_free(c);
    /* A search-path layer that sets it is refused too, naming that layer. */
    char *low = path_in(d, "low.yaml"), *high = path_in(d, "high.yaml");
    put(low, "transports: {udp: {bind_addr: '127.0.0.1:0'}}\n", 0600);
    put(high, "node: {identity: {nsec: '" HEX_A "'}}\n", 0600);
    const char *paths[] = {low, high}; fipsd_config_log log = {0};
    assert(!fipsd_config_load_paths(paths, 2, &log) && strstr(log.error, high) && !strstr(log.error, HEX_A));
    fipsd_config_log_clear(&log);
    /* Parsed from memory: the embedding host's key, kept. */
    static const char yaml[] = "node: {identity: {nsec: '" HEX_B "', persistent: true}}";
    c = fipsd_config_parse(yaml, strlen(yaml), NULL); assert(c && !fipsd_config_source(c));
    fipsd_identity_source src; const char *a = resolve(c, &src); assert(a && src == FIPSD_IDENTITY_EMBEDDED);
    char first[FIPS_NIP19_CAPACITY]; strcpy(first, a);
    assert(!strcmp(resolve(c, &src), first)); fipsd_config_free(c);
    static const char bare[] = "node: {identity: {persistent: true}}";
    c = fipsd_config_parse(bare, strlen(bare), NULL); assert(c && !resolve(c, &src)); fipsd_config_free(c);
    free(low); free(high); free(key); free(d);
    puts("removed nsec: loaded files (each layer) refused naming fips.key, parsed configurations keep the host's key: ok");
}
static void persistent(void)
{
    char *d = fresh_dir("persistent"), *key = path_in(d, "fips.key"), *pub = path_in(d, "fips.pub");
    fipsd_config *c = load_yaml(d, "persistent: true"); assert(c && fipsd_config_source(c));
    fipsd_identity_source src; const char *n = resolve(c, &src); assert(n && src == FIPSD_IDENTITY_GENERATED);
    char npub[FIPS_NIP19_CAPACITY]; strcpy(npub, n);
    struct stat st; assert(lstat(key, &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 07777) == 0600);
    assert(!strncmp(slurp(key), "nsec1", 5));
    assert(lstat(pub, &st) == 0 && (st.st_mode & 07777) == 0644);
    char line[80]; snprintf(line, sizeof line, "%s\n", npub); assert(!strcmp(slurp(pub), line));
    /* A restart reuses the key; the reported persistence is the config's. */
    n = resolve(c, &src); assert(n && src == FIPSD_IDENTITY_KEY_FILE && !strcmp(n, npub));
    fipsd_config_free(c);
    c = load_yaml(d, "persistent: true"); assert(!strcmp(resolve(c, &src), npub)); fipsd_config_free(c);
    /* A hex key with surrounding whitespace is a key too. */
    put(key, "  " HEX_B "\n\n", 0600);
    c = load_yaml(d, "persistent: true"); n = resolve(c, &src); assert(n && src == FIPSD_IDENTITY_KEY_FILE && strcmp(n, npub));
    fipsd_config_free(c);
    free(key); free(pub); free(d);
    puts("persistent: generated once (key 0600, pub 0644), reused across restarts, hex keys trimmed: ok");
}
static void ephemeral(void)
{
    char *d = fresh_dir("ephemeral"), *key = path_in(d, "fips.key"), *pub = path_in(d, "fips.pub");
    fipsd_config *c = load_yaml(d, "persistent: false");
    fipsd_identity_source src; const char *n = resolve(c, &src); assert(n && src == FIPSD_IDENTITY_EPHEMERAL);
    char first[FIPS_NIP19_CAPACITY]; strcpy(first, n);
    assert(access(key, F_OK) != 0 && strstr(slurp(pub), first));
    assert(strcmp(resolve(c, &src), first)); /* fresh every start */
    /* Beside a key, or a dangling symlink at the key path, the start is refused. */
    put(key, HEX_A "\n", 0600);
    size_t before = logged_len;
    assert(!resolve(c, &src) && strstr(logged + before, "node.identity.persistent is off"));
    assert(!strcmp(slurp(key), HEX_A "\n")); /* left where it is */
    assert(unlink(key) == 0 && symlink("/nonexistent/fips.key", key) == 0);
    assert(!resolve(c, &src));
    fipsd_config_free(c); free(key); free(pub); free(d);
    puts("ephemeral: fresh each start, only fips.pub written, refused beside a key or a dangling symlink: ok");
}
static void fail_closed(void)
{
    char *d = fresh_dir("closed"), *key = path_in(d, "fips.key");
    fipsd_config *c = load_yaml(d, "persistent: true"); fipsd_identity_source src;
    static const mode_t loose[] = {0640, 0604, 0620, 0602, 0660, 0644};
    for (size_t i = 0; i < sizeof loose / sizeof loose[0]; ++i) {
        put(key, HEX_A "\n", loose[i]);
        size_t before = logged_len;
        assert(!resolve(c, &src) && strstr(logged + before, "accessible beyond its owner"));
    }
    put(key, HEX_A "\n", 0400); assert(resolve(c, &src)); /* read-only to its owner is fine */
    assert(unlink(key) == 0 && mkdir(key, 0700) == 0); assert(!resolve(c, &src)); assert(rmdir(key) == 0);
    assert(mkfifo(key, 0600) == 0); assert(!resolve(c, &src)); assert(unlink(key) == 0); /* never blocks */
    char *big = malloc(5000); assert(big); memset(big, 'a', 4999); big[4999] = 0;
    put(key, big, 0600); assert(!resolve(c, &src)); free(big);
    put(key, " \n\t\n", 0600); assert(!resolve(c, &src));
    put(key, "nsec1notakeyatall\n", 0600); assert(!resolve(c, &src));
    { static const char nul[] = HEX_A "\0" HEX_B "\n"; int fd = open(key, O_WRONLY | O_TRUNC); assert(fd >= 0);
      assert(write(fd, nul, sizeof nul - 1) == (ssize_t)(sizeof nul - 1)); close(fd); }
    assert(!resolve(c, &src)); /* an embedded NUL is not a key */
    /* A symlink to a private key is used, with a warning. */
    char *real = path_in(d, "real.key"); put(real, HEX_A "\n", 0600);
    assert(unlink(key) == 0 && symlink(real, key) == 0);
    size_t before = logged_len;
    assert(resolve(c, &src) && src == FIPSD_IDENTITY_KEY_FILE && strstr(logged + before, "is a symlink"));
    fipsd_config_free(c);
    /* A generated key that cannot be written refuses the start. */
    if (geteuid() != 0) {
        char *ro = fresh_dir("readonly"); fipsd_config *r = load_yaml(ro, "persistent: true");
        assert(chmod(ro, 0500) == 0);
        before = logged_len;
        assert(!resolve(r, &src) && strstr(logged + before, "start is refused"));
        assert(chmod(ro, 0700) == 0); fipsd_config_free(r); free(ro);
    }
    /* fips.pub is never written through a symlink. */
    char *pd = fresh_dir("pubsym"), *pub = path_in(pd, "fips.pub"), *victim = path_in(pd, "victim");
    put(victim, "untouched\n", 0644); assert(symlink(victim, pub) == 0);
    c = load_yaml(pd, "persistent: true"); assert(resolve(c, &src) && src == FIPSD_IDENTITY_GENERATED);
    assert(!strcmp(slurp(victim), "untouched\n")); fipsd_config_free(c);
    free(pd); free(pub); free(victim); free(real); free(key); free(d);
    puts("fail-closed: group/other access, directory, FIFO, oversized, empty, invalid keys and unwritable key dirs refused; symlinked key used, pub symlink not followed: ok");
}
int main(void)
{
    root = fipsd_test_tmpdir(NULL);
    fipsd_log_sink sink = {.write = log_line};
    fipsd_log *logger = fipsd_log_create(FIPSD_LOG_DEBUG, &sink); assert(logger);
    fipsd_log_set_default(logger);
    assert(fips_identity_init_secp(fipsd_host_os_entropy(), &secp) == FIPS_IDENTITY_OK);
    removed_nsec(); persistent(); ephemeral(); fail_closed();
    /* No log line or error carried key material. */
    assert(logged_len && !strstr(logged, HEX_A) && !strstr(logged, HEX_B) && !strstr(logged, "nsec1"));
    puts("logs: no key material: ok");
    fips_identity_destroy_secp(secp);
    fipsd_log_set_default(NULL); fipsd_log_destroy(logger);
    return 0;
}
