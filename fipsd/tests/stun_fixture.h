#ifndef FIPSD_STUN_FIXTURE_H
#define FIPSD_STUN_FIXTURE_H
#include "rendezvous_test_socket.h"
#include <channel.h>
#include <fips/transport/types.h>
#include <pthread.h>
#include <stdbool.h>
typedef struct {
    fixture_socket fd;
#if !defined(_WIN32)
    int stop[2];
#endif
    pthread_t thread; unsigned drop; bool blackhole;
    char url[80]; fips_transport_addr address; GoChannel *requests, *hairpin;
} stun_fixture;
typedef struct { fips_transport_addr source; uint8_t request[20]; } stun_request;
void stun_fixture_start(stun_fixture *, unsigned drop, bool blackhole);
/* Both senders map to the fixture socket, which consumes, never forwards,
 * hairpin probes. A successful link must use a real local candidate. */
void stun_fixture_start_shared_nat(stun_fixture *);
void stun_fixture_stop(stun_fixture *);
#endif
