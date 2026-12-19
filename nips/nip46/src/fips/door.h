#ifndef NIP46_FIPS_DOOR_H
#define NIP46_FIPS_DOOR_H

#include "ws_codec.h"
#include "door_json.h"
#include <nostr/nip46/nip46_fips.h>
#include <stdbool.h>

#define DOOR_INBOUND 131072u
#define DOOR_WRITE_MS 5000
#define DOOR_EVENT_MAX (NIP46_WS_SERVER_SEND_MAX - DOOR_SUB_MAX * 6u - 16u)

typedef struct { int rd, wr; } DoorWake;
int door_set_nonblocking(int fd);
int door_wake_open(DoorWake *);
void door_wake_close(DoorWake *);
void door_wake_signal(const DoorWake *);
void door_wake_drain(const DoorWake *);
int64_t door_now(void);
struct timespec door_until(int64_t ms);
int door_wait_ms(int64_t now, int64_t deadline);

typedef struct {
    uint8_t *bytes;
    size_t len, off;
    int64_t deadline;
} DoorFrame;
int door_frame(DoorFrame *, Nip46Ws *, Nip46WsEvent, const void *, size_t, int64_t);
int door_text(DoorFrame *, Nip46Ws *, json_t *owned, int64_t);
void door_frame_clear(DoorFrame *);

/* Tests can reduce bounds but cannot enlarge fixed storage. Clock hooks must
 * be thread-safe. Wake the listener after manually advancing its clock. */
typedef struct {
    unsigned connections, reserved, per_peer, pairing, subs, inflight, held;
    int64_t prove_ms, reserve_prove_ms, grace_ms, hold_ms, request_ms;
    int64_t (*now)(void *);
    time_t (*wall)(void *);
    void *clock_data;
} DoorLimits;
extern const DoorLimits door_default_limits;
int door_listener_start(fips_node *, uint16_t, NostrNip46FipsIngress, void *,
    const DoorLimits *, NostrNip46FipsListener **, uint16_t *actual_port);
void door_listener_wake(NostrNip46FipsListener *);
/* Shared accept/admission boundary; consumes fd even when refused. */
void door_admit_fd(NostrNip46FipsListener *, int fd, const char *authenticated_npub);

/* Test seam for cancellation at the return boundary of the blocking dial. */
typedef int (*DoorDial)(void *, fips_node *, const char *, uint16_t, unsigned, int *);
int door_client_attach(NostrNip46Session *, fips_node *, DoorDial, void *);
#endif
