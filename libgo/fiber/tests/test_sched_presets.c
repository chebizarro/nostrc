/* gof_set_nworkers()/gof_set_npollers() size the scheduler at its first
 * initialization, ahead of GOF_NWORKERS/GOF_NPOLLERS, and are refused after
 * it (nostrc-u3hqy: gof_sched_init() cleared both presets before reading
 * them, so every scheduler ran the environment's sizes). */
#define _POSIX_C_SOURCE 200809L /* setenv */
#include "libgo/fiber.h"

#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); return 1; \
} } while (0)

static int set_env(const char *name, const char *value)
{
#if defined(_WIN32)
    return _putenv_s(name, value);
#else
    return setenv(name, value, 1);
#endif
}

int main(void)
{
    /* The environment asks for one of each: only applied presets give 3/2. */
    CHECK(set_env("GOF_NWORKERS", "1") == 0 && set_env("GOF_NPOLLERS", "1") == 0);
    CHECK(gof_set_nworkers(0) == -1 && gof_set_nworkers(65) == -1);
    CHECK(gof_set_nworkers(3) == 0);
    CHECK(gof_set_npollers(2) == 0);
    CHECK(gof_get_npollers() == 2);

    gof_sched_stats st;
    gof_get_stats(&st); /* initializes the scheduler */
    CHECK(st.nworkers == 3);
    CHECK(gof_get_npollers() == 2);

    /* Sized once: later presets are refused and change nothing. */
    CHECK(gof_set_nworkers(4) == -1 && gof_set_npollers(1) == -1);
    gof_get_stats(&st);
    CHECK(st.nworkers == 3 && gof_get_npollers() == 2);
    return 0;
}
