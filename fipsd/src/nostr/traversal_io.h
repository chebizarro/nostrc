#ifndef FIPSD_NOSTR_TRAVERSAL_IO_H
#define FIPSD_NOSTR_TRAVERSAL_IO_H
#include "nostr/driver.h"
typedef struct fipsd_traversal_io fipsd_traversal_io;
#define FIPSD_TRAVERSAL_TARGET_MAX 8u
typedef struct { int family; uint8_t ip[16], mask[16]; } fipsd_traversal_prefix;
/* Plan the bounded target set from this UDP path and the verified signal.
 * routed_index is SIZE_MAX unless one off-link private fallback was selected. */
size_t fipsd_traversal_targets(const fips_transport_addr *bound, bool loopback,
    const fipsd_traversal_prefix *prefixes, size_t prefix_count,
    const fipsd_nostr_traversal *local, const fipsd_nostr_traversal *remote,
    bool admitted, fips_transport_addr out[FIPSD_TRAVERSAL_TARGET_MAX], size_t *routed_index);
unsigned fipsd_traversal_source_rank(const fips_transport_addr *targets, size_t count,
    size_t routed_index, const fips_transport_addr *source);
bool fipsd_traversal_routed_send_due(uint64_t *next, uint64_t now);
struct fipsd_nostr_runtime;
/* Owned by the rendezvous subsystem. Register classifiers before node start;
 * destroy only after the host runtime and all UDP drains have joined. */
fipsd_traversal_io *fipsd_traversal_io_create(const fipsd_config *, fipsd_nostr_node_driver *, struct fipsd_nostr_runtime *);
int fipsd_traversal_io_start(fipsd_traversal_io *, fipsd_runtime *, const fips_identity *);
void fipsd_traversal_io_stop(fipsd_traversal_io *);
void fipsd_traversal_io_destroy(fipsd_traversal_io *);
/* Queue a local traversal toward key (hex x-only). event_id: the held advert
 * it came from, or NULL (an open-discovery advert, which the peering overlay
 * answers). With an event id the actor answers it through
 * fipsd_nostr_runtime_overlay_result: accepted once a traversal is under way;
 * declined otherwise. When declined for a pending IK leg, or when the
 * accepted traversal's own handed-off IK leg fails, the advert is
 * reconsidered (fipsd_nostr_runtime_reconsider) once that leg ends unlinked.
 * True only means queued, not that the advert was delivered. */
bool fipsd_traversal_io_connect(fipsd_traversal_io *, const char *key, bool open_advert, const char *event_id);
bool fipsd_traversal_io_signal(fipsd_traversal_io *, const fipsd_nostr_traversal *);
void fipsd_traversal_io_published(fipsd_traversal_io *, const char *, bool accepted, bool repair);
/* A UDP transport's advert observations: false until its bound socket has
 * finished the STUN advert round (mapped or every server exhausted). The
 * reflexive IP is upstream learn_public_udp_addr's, taken on the transport's
 * own socket; the advert pairs it with the bound port. */
bool fipsd_traversal_io_udp_observed(fipsd_traversal_io *, const fipsd_transport *, char reflexive[65], bool *has_reflexive);
#endif
