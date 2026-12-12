#ifndef FIPSD_NOSTR_INTERNAL_H
#define FIPSD_NOSTR_INTERNAL_H
#include "nostr/advert.h"
#include <jansson.h>
/* Fixed token budget, depth 8, max 64 children per container; no heap. */
#define FN_TOKENS 1024
typedef struct { size_t start, len; unsigned next, count; char type; } fn_token;
typedef struct { const char *text; size_t len, pos; unsigned used; fn_token t[FN_TOKENS]; } fn_json;
bool fn_parse(fn_json *j, const char *text, size_t len, size_t max);
bool fn_event_shape(const fn_json *j, bool signed_event);
unsigned fn_field(const fn_json *j, unsigned obj, const char *name);
bool fn_string(const fn_json *j, unsigned tok, char *out, size_t cap);
bool fn_eq(const fn_json *j, unsigned tok, const char *s);
bool fn_u64(const fn_json *j, unsigned tok, uint64_t *out);
bool fn_bool(const fn_json *j, unsigned tok, bool *out);
bool fn_null(const fn_json *j, unsigned tok);
const char *fn_tag(const NostrEvent *e, const char *key);
bool fn_tags_bounded(const NostrEvent *e);
fipsd_nostr_status fn_advert_screen(const NostrEvent *, const char *app);
/* Requires a successfully screened and verified event. */
fipsd_nostr_status fn_advert_decode(const NostrEvent *, uint64_t now, uint64_t max_age,
    fipsd_nostr_advert *, uint64_t *until);
void fn_secret(const fips_identity *id, char hex[65]);
fipsd_nostr_status fn_sign(NostrEvent *event, const fips_identity *id);
uint64_t fn_add(uint64_t a, uint64_t b);
uint64_t fn_mul1000(uint64_t a);
/* EOSE owns the arm edge. Wall time is for advert age, never this delay. */
typedef struct { uint64_t due; bool armed, done; } fn_sweep;
static inline void fn_sweep_eose(fn_sweep *s, uint64_t mono_now, uint64_t delay)
{
    if (!s->armed && !s->done) { s->due = fn_add(mono_now, delay); s->armed = true; }
}
static inline bool fn_sweep_take(fn_sweep *s, uint64_t mono_now)
{
    if (!s->armed || mono_now < s->due) return false;
    s->armed = false; s->done = true; return true;
}
/* Checked fixed-capacity JSON writer: strings escaped by Jansson; numbers keep
 * the full upstream u64 domain rather than rounding through double/int64. */
typedef struct { char data[FIPSD_NOSTR_BODY_MAX + 1]; size_t len; bool ok; } fn_writer;
void fn_raw(fn_writer *w, const char *s);
void fn_quote(fn_writer *w, const char *s, size_t cap);
void fn_uint(fn_writer *w, uint64_t n);
char *fn_finish(fn_writer *w);
bool fn_relay(const char *s);
bool fn_relay_normalize(const char *s, char out[FIPSD_NOSTR_URL_MAX + 1]);
#endif
