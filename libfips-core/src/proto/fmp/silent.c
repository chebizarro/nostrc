#include <fips/proto/fmp/silent.h>
void fips_fmp_silent_sessions_init(fips_fmp_silent_sessions *s, fips_fmp_silent_record *storage, size_t capacity, fips_instant origin)
{ *s = (fips_fmp_silent_sessions){storage, 0, capacity, origin}; }
