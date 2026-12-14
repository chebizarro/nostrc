#ifndef LIBNOSTR_TEST_MODE_ENV_H
#define LIBNOSTR_TEST_MODE_ENV_H

#include <stdbool.h>
#include <stdlib.h>

/* NULL removes the variable. These fixtures only set nonempty values. */
static inline int test_env_set(const char *name, const char *value)
{
#ifdef _WIN32
    return _putenv_s(name, value ? value : "");
#else
    return value ? setenv(name, value, 1) : unsetenv(name);
#endif
}

static inline int test_mode_set(bool enabled)
{
    return test_env_set("NOSTR_TEST_MODE", enabled ? "1" : NULL);
}

#endif
