#ifndef FIPSD_NOSTR_TRAVERSAL_IO_H
#define FIPSD_NOSTR_TRAVERSAL_IO_H
#include "nostr/driver.h"
typedef struct fipsd_traversal_io fipsd_traversal_io;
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
