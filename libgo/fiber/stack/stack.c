#define _GNU_SOURCE
#include "stack.h"
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#if !defined(_WIN32)
#include <sys/mman.h>
#include <unistd.h>
#endif

/* The paint and the scan touch a stack another fiber may be running on, below
 * its frames and across their redzones: neither is a program access. */
#if defined(__clang__) || (defined(__GNUC__) && __GNUC__ >= 8)
#define GOF_STACK_UNSANITIZED __attribute__((no_sanitize("address", "thread")))
#else
#define GOF_STACK_UNSANITIZED
#endif
#define GOF_STACK_PAINT_WORD UINT64_C(0xa5c3a5c3a5c3a5c3)
static atomic_int gof_stack_paint_on;
void gof_stack_set_paint(int enable) { atomic_store(&gof_stack_paint_on, enable != 0); }
#if !defined(_WIN32)
GOF_STACK_UNSANITIZED static void paint(void *base, size_t size)
{
  volatile uint64_t *w = (volatile uint64_t *)base;
  for (size_t i = 0; i < size / sizeof(uint64_t); ++i) w[i] = GOF_STACK_PAINT_WORD;
}
#endif
/* Stacks grow down from the top: the first word above the base that no
 * longer holds the paint is as deep as the stack has been used. */
GOF_STACK_UNSANITIZED size_t gof_stack_used(const gof_stack *st)
{
  if (!st || !st->painted || !st->base) return 0;
  const volatile uint64_t *w = (const volatile uint64_t *)st->base;
  size_t words = st->size / sizeof(uint64_t), i = 0;
  while (i < words && w[i] == GOF_STACK_PAINT_WORD) ++i;
  return st->size - i * sizeof(uint64_t);
}

int gof_stack_alloc(gof_stack *out, size_t size) {
  if (!out) return -1;
#if defined(_WIN32)
  /* GOF_CONTEXT_OWNS_STACK: CreateFiberEx reserves the stack (and maintains
   * its guard page), so only the size is recorded here. Reservations are
   * made in allocation-granularity (64 KiB) units. */
  const size_t min_stack = 64 * 1024;
  if (size < min_stack) size = min_stack;
  size = (size + min_stack - 1) & ~(min_stack - 1);
  out->guard = NULL;
  out->base = NULL;
  out->size = size;
  out->painted = 0; /* the fiber's own reservation: not painted here */
  return 0;
#else
  long pagesz = sysconf(_SC_PAGESIZE);
  if (pagesz <= 0) pagesz = 4096;
  const size_t min_stack = 16 * 1024; // enforce a sane minimum
  if (size < min_stack) size = min_stack;
  size = (size + (size_t)pagesz - 1) & ~((size_t)pagesz - 1);
  // Allocate with two guard pages (low and high)
  size_t total = size + (size_t)pagesz * 2;
  void *mem = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) return -1;
  // Low guard
  if (mprotect(mem, (size_t)pagesz, PROT_NONE) != 0) {
    munmap(mem, total);
    return -1;
  }
  // High guard at end of usable region
  if (mprotect((uint8_t*)mem + (size_t)pagesz + size, (size_t)pagesz, PROT_NONE) != 0) {
    munmap(mem, total);
    return -1;
  }
  out->guard = mem;
  out->base = (uint8_t*)mem + (size_t)pagesz;
  out->size = size;
  out->painted = atomic_load(&gof_stack_paint_on);
  if (out->painted) paint(out->base, size);
  return 0;
#endif
}

void gof_stack_free(gof_stack *st) {
#if defined(_WIN32)
  if (st) st->size = 0; /* the fiber's stack goes with gof_ctx_destroy */
#else
  if (!st || !st->base) return;
  long pagesz = sysconf(_SC_PAGESIZE);
  if (pagesz <= 0) pagesz = 4096;
  void *mem = st->guard;
  size_t total = st->size + (size_t)pagesz * 2;
  munmap(mem, total);
  st->base = NULL; st->size = 0; st->guard = NULL;
#endif
}

void* gof_stack_top(const gof_stack *st) {
  return st ? (void*)((uintptr_t)st->base + st->size) : NULL;
}
