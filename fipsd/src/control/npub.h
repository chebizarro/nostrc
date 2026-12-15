#ifndef FIPSD_CONTROL_NPUB_H
#define FIPSD_CONTROL_NPUB_H
#include <fips/identity/peer.h>
#include <stdbool.h>
#include <stddef.h>

/* An npub as upstream 6e44e88b's control commands read it
 * (PeerIdentity::from_npub on the ASCII case folded text, bech32 0.12 with
 * its std feature, as the daemon links it), all `len` bytes of it: a NUL
 * is a character like any other, which no npub has. true: *out is the peer. false:
 * *out is untouched and `reason` holds upstream's IdentityError Display, the
 * text after "invalid npub '<npub>': " in its replies (truncated to
 * `capacity`; FIPSD_CONTROL_NPUB_REASON always fits). */
#define FIPSD_CONTROL_NPUB_REASON 160u
bool fipsd_control_npub_parse(const fips_secp *secp, const char *npub, size_t len, fips_peer_identity *out,
                              char *reason, size_t capacity);
#endif
