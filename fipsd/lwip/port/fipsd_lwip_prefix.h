#ifndef FIPSD_LWIP_PREFIX_H
#define FIPSD_LWIP_PREFIX_H
/* Renames every external lwIP symbol to fipsd_lwip_<name> (nostrc-n64iq.2):
 * lwIP exports ~240 unprefixed globals (tcp_bind, tcp_write, netif_add,
 * mem_init, ...) that would collide with fipsd_lib and with host programs that
 * embed the node. Included first from fipsd_lwipopts.h, which lwIP's opt.h
 * reads before any declaration, so lwIP's sources and their consumers agree.
 *
 * Most names are object-like macros (fipsd_lwip_symbols.h, generated). The
 * helpers def.h guards with `#ifndef lwip_xxx` (a port may #define them) cannot
 * be macros without suppressing their declaration and definition, so they keep
 * their source names and get the prefixed symbol through an asm label. */
#include <stddef.h>
#include <stdint.h>

#define FIPSD_LWIP_STR_(x) #x
#define FIPSD_LWIP_STR(x) FIPSD_LWIP_STR_(x)
#define FIPSD_LWIP_ASM(name) __asm__(FIPSD_LWIP_STR(__USER_LABEL_PREFIX__) "fipsd_lwip_" #name)
uint16_t lwip_htons(uint16_t x) FIPSD_LWIP_ASM(lwip_htons);
uint32_t lwip_htonl(uint32_t x) FIPSD_LWIP_ASM(lwip_htonl);
void lwip_itoa(char *result, size_t bufsize, int number) FIPSD_LWIP_ASM(lwip_itoa);
int lwip_strnicmp(const char *str1, const char *str2, size_t len) FIPSD_LWIP_ASM(lwip_strnicmp);
int lwip_stricmp(const char *str1, const char *str2) FIPSD_LWIP_ASM(lwip_stricmp);
char *lwip_strnstr(const char *buffer, const char *token, size_t n) FIPSD_LWIP_ASM(lwip_strnstr);
char *lwip_strnistr(const char *buffer, const char *token, size_t n) FIPSD_LWIP_ASM(lwip_strnistr);
int lwip_memcmp_consttime(const void *s1, const void *s2, size_t len) FIPSD_LWIP_ASM(lwip_memcmp_consttime);

#include "fipsd_lwip_symbols.h"
#endif
