#ifndef FIPSD_CONFIG_KEY_FILE_H
#define FIPSD_CONFIG_KEY_FILE_H
/* The node's identity from its key file (nostrc-z5fxs, upstream bbf9f1e5
 * resolve_identity). For a configuration loaded from a file the key lives
 * only in fips.key beside that file (fipsd_config_source); the loader
 * refuses a file that still sets node.identity.nsec.
 *
 *   persistent: true   fips.key is read, or generated and written (0600,
 *                      created exclusively, never through a symlink) when
 *                      genuinely absent. A key that exists but cannot be
 *                      examined or read, is not a regular file, is larger
 *                      than 4 KiB, holds no valid key, or (POSIX) grants
 *                      any group/other access or belongs to neither the
 *                      daemon's user nor root, refuses the start. A key
 *                      that cannot be written refuses it too: a persistent
 *                      node never silently runs as a new ephemeral identity.
 *   persistent: false  a fresh identity every start; a fips.key at the path
 *                      (a dangling symlink included) refuses the start.
 *
 * fips.pub (0644 at creation, never through a symlink) names the running
 * npub; failing to write it only warns. A configuration parsed from memory
 * has no key file: its identity is node.identity.nsec as the embedding host
 * supplied it, or a fresh ephemeral one. Key material never reaches a log or
 * an error; every buffer that held it is wiped. Windows: files take their
 * directory's ACL (upstream), so no mode or owner check there. */
#include "config/config.h"
#include <fips/identity/local.h>
typedef enum fipsd_identity_source {
    FIPSD_IDENTITY_EPHEMERAL,  /* fresh this start */
    FIPSD_IDENTITY_KEY_FILE,   /* read from fips.key */
    FIPSD_IDENTITY_GENERATED,  /* generated and written to fips.key */
    FIPSD_IDENTITY_EMBEDDED,   /* node.identity.nsec of a configuration parsed from memory */
} fipsd_identity_source;
/* 0 with *out (the caller's to destroy) or -1 after logging why. Blocking
 * file I/O: call off the dispatcher (the node runs it on the blocking pool). */
int fipsd_identity_resolve(const fipsd_config *config, const fips_secp *secp, fips_entropy entropy,
    fips_identity **out, fipsd_identity_source *source);
#endif
