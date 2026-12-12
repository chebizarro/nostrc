#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE 1
#include "config/key_file.h"
#include "log.h"
#include "compat/posix_open.h"
#include <fips/identity/encoding.h>
#include <errno.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#define MODULE "identity"
#define KEY_FILE_LIMIT 4096 /* a key is under 100 bytes; anything far larger is not one */
/* <directory of source>/<name>, "./<name>" for a bare file name. */
static char *beside(const char *source, const char *name)
{
    size_t n = strlen(source);
    while (n && source[n - 1] != '/'
#if defined(_WIN32)
        && source[n - 1] != '\\' && source[n - 1] != ':'
#endif
        ) --n;
    size_t len = (n ? n : 2) + strlen(name) + 1;
    char *out = malloc(len);
    if (out) snprintf(out, len, "%.*s%s", (int)(n ? n : 2), n ? source : "./", name);
    return out;
}
/* 1 present (a dangling symlink included), 0 genuinely absent, -1 the
 * lookup itself failed: that is not evidence that no key is there. */
static int key_present(const char *path)
{
#if defined(_WIN32)
    if (GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES) return 1;
    DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return 0;
    errno = e == ERROR_ACCESS_DENIED ? EACCES : EIO;
    return -1;
#else
    struct stat st;
    if (lstat(path, &st) == 0) return 1;
    return errno == ENOENT ? 0 : -1;
#endif
}
/* Read and check the key file; 0 with the trimmed text in out[0..*len). */
static int read_key(const char *path, char out[KEY_FILE_LIMIT + 1], size_t *len)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) { FIPSD_ERROR(MODULE, "cannot read the identity key file %s: %s", path, strerror(errno)); return -1; }
    struct stat st; int rc = -1; size_t n = 0;
    if (fstat(fd, &st) != 0) { FIPSD_ERROR(MODULE, "cannot examine the identity key file %s: %s", path, strerror(errno)); goto done; }
    if (!S_ISREG(st.st_mode)) { FIPSD_ERROR(MODULE, "identity key file %s is not a regular file", path); goto done; }
#if !defined(_WIN32)
    if (st.st_mode & 0077) {
        FIPSD_ERROR(MODULE, "identity key file %s is accessible beyond its owner (mode %04o); refusing it: chmod 600 %s",
            path, (unsigned)(st.st_mode & 07777), path);
        goto done;
    }
    if (st.st_uid != geteuid() && st.st_uid != 0) {
        FIPSD_ERROR(MODULE, "identity key file %s belongs to uid %u, neither this daemon's user (%u) nor root; refusing it",
            path, (unsigned)st.st_uid, (unsigned)geteuid());
        goto done;
    }
    struct stat link;
    if (lstat(path, &link) == 0 && S_ISLNK(link.st_mode))
        FIPSD_WARN(MODULE, "identity key file %s is a symlink; the daemon does not manage its target", path);
#endif
    for (;;) {
        ssize_t k = read(fd, out + n, KEY_FILE_LIMIT + 1 - n);
        if (k < 0 && errno == EINTR) continue;
        if (k < 0) { FIPSD_ERROR(MODULE, "cannot read the identity key file %s: %s", path, strerror(errno)); goto done; }
        if (!k) break;
        n += (size_t)k;
        if (n > KEY_FILE_LIMIT) { FIPSD_ERROR(MODULE, "identity key file %s is larger than %d bytes; not a key", path, KEY_FILE_LIMIT); goto done; }
    }
    size_t start = 0;
    while (start < n && strchr(" \t\r\n", out[start]) && out[start]) ++start;
    while (n > start && strchr(" \t\r\n", out[n - 1]) && out[n - 1]) --n;
    if (n == start) { FIPSD_ERROR(MODULE, "identity key file %s is empty", path); goto done; }
    memmove(out, out + start, n - start); *len = n - start; out[*len] = 0;
    rc = 0;
done:
    if (rc) sodium_memzero(out, KEY_FILE_LIMIT + 1);
    close(fd);
    return rc;
}
/* text plus a newline to a file opened without following a symlink. The key
 * is created exclusively at exactly 0600 (fchmod past the umask); the public
 * key is created 0644 and keeps an operator-tightened mode. */
static int write_line(const char *path, const char *text, bool key)
{
    int flags = O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC | (key ? O_EXCL : O_TRUNC);
    int fd = open(path, flags, key ? 0600 : 0644);
    if (fd < 0) return -1;
#if !defined(_WIN32)
    if (key && fchmod(fd, 0600) != 0) { int e = errno; close(fd); (void)unlink(path); errno = e; return -1; }
#endif
    size_t len = strlen(text), done = 0; int rc = 0;
    while (rc == 0 && done <= len) {
        const char *p = done < len ? text + done : "\n";
        size_t want = done < len ? len - done : 1;
        ssize_t k = write(fd, p, (unsigned)want);
        if (k < 0 && errno == EINTR) continue;
        if (k <= 0) { rc = -1; break; }
        done += (size_t)k;
    }
    int e = errno;
    if (close(fd) != 0 && rc == 0) { rc = -1; e = errno; }
    if (rc && key) (void)unlink(path); /* never leave a partial key behind */
    errno = e;
    return rc;
}
static void write_pub(const char *path, const fips_identity *id)
{
    char npub[FIPS_NIP19_CAPACITY];
    if (fips_identity_npub(id, npub, sizeof npub) != FIPS_IDENTITY_OK) return;
    if (write_line(path, npub, false) != 0)
        FIPSD_WARN(MODULE, "failed to write the public key file %s: %s", path, strerror(errno));
}
static void report(const char *what, const char *path, const fips_identity *id)
{
    char npub[FIPS_NIP19_CAPACITY];
    if (fips_identity_npub(id, npub, sizeof npub) != FIPS_IDENTITY_OK) npub[0] = 0;
    FIPSD_INFO(MODULE, "%s%s%s (%s)", what, path ? " " : "", path ? path : "", npub);
}
static int from_text(const fips_secp *secp, fips_entropy entropy, const char *text, size_t len,
    const char *where, fips_identity **out)
{
    fips_identity_status s = memchr(text, 0, len) ? FIPS_IDENTITY_InvalidSecretKey :
        fips_identity_from_secret_str(secp, entropy, text, len, out);
    if (s == FIPS_IDENTITY_OK) return 0;
    FIPSD_ERROR(MODULE, "%s does not hold a valid identity key (%s)", where, fips_identity_error_name(s));
    return -1;
}
static int generate_persistent(const fips_secp *secp, fips_entropy entropy, const char *key_path,
    const char *pub_path, fips_identity **out)
{
    fips_identity *id = NULL;
    if (fips_identity_generate(secp, entropy, &id) != FIPS_IDENTITY_OK) { FIPSD_ERROR(MODULE, "cannot generate an identity"); return -1; }
    uint8_t secret[32]; char nsec[FIPS_NIP19_CAPACITY];
    fips_identity_export_secret(id, secret);
    int rc = fips_encode_nsec(secp, secret, nsec, sizeof nsec) == FIPS_IDENTITY_OK ? 0 : -1;
    sodium_memzero(secret, sizeof secret);
    if (rc) FIPSD_ERROR(MODULE, "cannot encode the generated identity");
    else if (write_line(key_path, nsec, true) != 0) {
        FIPSD_ERROR(MODULE, "cannot write the identity key file %s: %s; node.identity.persistent is set, so this "
            "start is refused rather than run as an identity that changes every start", key_path, strerror(errno));
        rc = -1;
    }
    sodium_memzero(nsec, sizeof nsec);
    if (rc) { fips_identity_destroy(id); return -1; }
    write_pub(pub_path, id);
    report("generated a persistent identity; key written to", key_path, id);
    *out = id;
    return 0;
}
int fipsd_identity_resolve(const fipsd_config *config, const fips_secp *secp, fips_entropy entropy,
    fips_identity **out, fipsd_identity_source *source)
{
    *out = NULL;
    const char *where = fipsd_config_source(config);
    bool persistent = fipsd_config_bool(fipsd_config_get(config, "node.identity.persistent"));
    const char *nsec = fipsd_config_string(fipsd_config_get(config, "node.identity.nsec"));
    fipsd_identity_source got = FIPSD_IDENTITY_EPHEMERAL;
    char *key_path = NULL, *pub_path = NULL;
    int rc = -1;
    if (!where) { /* parsed from memory: the embedding host's key, if any */
        if (nsec) { rc = from_text(secp, entropy, nsec, strlen(nsec), "node.identity.nsec", out); got = FIPSD_IDENTITY_EMBEDDED; }
        else if (persistent) FIPSD_ERROR(MODULE, "node.identity.persistent needs a key file: load the configuration "
            "from a file (its key is fips.key beside it) or supply node.identity.nsec from the embedding host");
        else rc = fips_identity_generate(secp, entropy, out) == FIPS_IDENTITY_OK ? 0 : -1;
        goto done;
    }
    if (nsec) { FIPSD_ERROR(MODULE, "%s sets node.identity.nsec, which is no longer read", where); goto done; }
    key_path = beside(where, "fips.key"); pub_path = beside(where, "fips.pub");
    if (!key_path || !pub_path) { FIPSD_ERROR(MODULE, "out of memory"); goto done; }
    int present = key_present(key_path);
    if (present < 0) {
        FIPSD_ERROR(MODULE, "cannot determine whether the identity key file %s exists: %s", key_path, strerror(errno));
        goto done;
    }
    if (persistent && present) {
        char *text = malloc(KEY_FILE_LIMIT + 1); size_t len = 0;
        if (!text) { FIPSD_ERROR(MODULE, "out of memory"); goto done; }
        if (read_key(key_path, text, &len) == 0) rc = from_text(secp, entropy, text, len, key_path, out);
        sodium_memzero(text, KEY_FILE_LIMIT + 1); free(text);
        if (rc == 0) { got = FIPSD_IDENTITY_KEY_FILE; write_pub(pub_path, *out); report("identity loaded from", key_path, *out); }
    } else if (persistent) {
        rc = generate_persistent(secp, entropy, key_path, pub_path, out);
        got = FIPSD_IDENTITY_GENERATED;
    } else if (present) {
        FIPSD_ERROR(MODULE, "an identity key file is at %s, but node.identity.persistent is off, so this start would "
            "run as a new identity: set node.identity.persistent: true to use the key, or move the file away to "
            "start with an ephemeral identity", key_path);
    } else if (fips_identity_generate(secp, entropy, out) == FIPS_IDENTITY_OK) {
        rc = 0; write_pub(pub_path, *out); report("ephemeral identity", NULL, *out);
    }
done:
    free(key_path); free(pub_path);
    if (rc == 0 && source) *source = got;
    if (rc != 0 && *out) { fips_identity_destroy(*out); *out = NULL; }
    return rc;
}
