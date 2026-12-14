#ifndef LIBGO_FIBER_STACK_STACK_H
#define LIBGO_FIBER_STACK_STACK_H
#include <stddef.h>
#include <stdint.h>

typedef struct gof_stack {
  void   *base;      /* base address (lowest) */
  size_t  size;      /* bytes */
  void   *guard;     /* guard page address (if any) */
  int     painted;   /* filled with the high-water pattern at allocation */
} gof_stack;

int  gof_stack_alloc(gof_stack *out, size_t size);
void gof_stack_free(gof_stack *st);
void* gof_stack_top(const gof_stack *st);
/* High-water accounting (gof_stack_paint): stacks allocated while enabled are
 * painted; gof_stack_used is the depth below the top any frame has written,
 * or 0 for a stack not painted. */
void gof_stack_set_paint(int enable);
size_t gof_stack_used(const gof_stack *st);
#endif /* LIBGO_FIBER_STACK_STACK_H */
