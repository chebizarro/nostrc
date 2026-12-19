#ifndef GROTTO_BUNKER_FIPS_H
#define GROTTO_BUNKER_FIPS_H

#include <glib.h>
#include <nostr/nip46/nip46_fips.h>
#include <nostr/nip46/nip46_uri.h>

typedef struct GrottoBunkerFips GrottoBunkerFips;

/* Owner context only. The daemon snapshots environment paths before starting
 * the bunker. The first run loads them and starts the process node off-owner. */
GrottoBunkerFips *grotto_bunker_fips_new(GMainContext *context);
void grotto_bunker_fips_start(GrottoBunkerFips *fips, NostrNip46Session *session);
void grotto_bunker_fips_stop(GrottoBunkerFips *fips);
void grotto_bunker_fips_free(GrottoBunkerFips *fips);
gboolean grotto_bunker_fips_endpoint(GrottoBunkerFips *fips, NostrNip46FipsEndpoint *endpoint);

#endif
