#ifndef NOSTRC_TEST_ENV_H
#define NOSTRC_TEST_ENV_H

#include <stdlib.h>

/* Use the CRT environment on Windows: the code under test reads getenv(). */
#ifdef _WIN32
static inline int nostrc_test_setenv(const char *name, const char *value)
{
    return _putenv_s(name, value);
}

static inline int nostrc_test_unsetenv(const char *name)
{
    return _putenv_s(name, "");
}
#else
static inline int nostrc_test_setenv(const char *name, const char *value)
{
    return setenv(name, value, 1);
}

static inline int nostrc_test_unsetenv(const char *name)
{
    return unsetenv(name);
}
#endif

#endif
