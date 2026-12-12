#ifndef FIPS_PROTO_FMP_SILENT_H
#define FIPS_PROTO_FMP_SILENT_H
#include <fips/proto/fmp/types.h>
#include <fips/proto/fmp/limits.h>
#ifdef __cplusplus
extern "C" {
#endif
#define FIPS_FMP_SILENT_SESSION_LIMIT 3
#define FIPS_FMP_COUNTED_SETUP_RECORD 8

typedef struct fips_fmp_silent_record {
    fips_node_addr peer;
    fips_fmp_epoch epoch;
    uint32_t silent, refused;
    uint64_t last_end_ms, until_ms;
    bool has_until;
    fips_fmp_ephemeral_digest counted[FIPS_FMP_COUNTED_SETUP_RECORD];
    size_t counted_len;
} fips_fmp_silent_record;
/* Legacy storage still initialized by the fipsd host. Settlement owns
 * admission and silent-session decisions. */
typedef struct fips_fmp_silent_sessions {
    fips_fmp_silent_record *records;
    size_t len, capacity;
    fips_instant origin;
} fips_fmp_silent_sessions;
FIPS_CORE_API void fips_fmp_silent_sessions_init(fips_fmp_silent_sessions *s, fips_fmp_silent_record *storage, size_t capacity, fips_instant origin);
#ifdef __cplusplus
}
#endif
#endif
