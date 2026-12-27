#include <nostr/nip82/nip82.h>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

const char *nostr_nip82_host_platform(void)
{
#if defined(__ANDROID__)
# if defined(__aarch64__)
    return "android-arm64-v8a";
# elif defined(__arm__) && __ARM_ARCH >= 7
    return "android-armeabi-v7a";
# elif defined(__x86_64__)
    return "android-x86_64";
# elif defined(__i386__)
    return "android-x86";
# endif
#elif defined(__APPLE__)
# if TARGET_OS_OSX && defined(__aarch64__)
    return "darwin-arm64";
# elif TARGET_OS_OSX && defined(__x86_64__)
    return "darwin-x86_64";
# elif TARGET_OS_IOS && !TARGET_OS_SIMULATOR && defined(__aarch64__)
    return "ios-arm64";
# endif
#elif defined(__linux__)
# if defined(__x86_64__)
    return "linux-x86_64";
# elif defined(__aarch64__)
    return "linux-aarch64";
# elif defined(__ARM_ARCH_7A__) && defined(__ARMEL__)
    return "linux-armv7l";
# elif defined(__riscv) && __riscv_xlen == 64
    return "linux-riscv64";
# endif
#elif defined(_WIN32)
# if defined(_M_ARM64) || defined(__aarch64__)
    return "windows-aarch64";
# elif defined(_M_X64) || defined(__x86_64__)
    return "windows-x86_64";
# endif
#elif defined(__FreeBSD__)
# if defined(__aarch64__)
    return "freebsd-aarch64";
# elif defined(__x86_64__)
    return "freebsd-x86_64";
# endif
#elif defined(__wasm32__)
# if defined(__wasi__)
    return "wasi-wasm32";
# else
    return "wasm32";
# endif
#elif defined(__wasm64__)
# if defined(__wasi__)
    return "wasi-wasm64";
# else
    return "wasm64";
# endif
#endif
    return NULL;
}
