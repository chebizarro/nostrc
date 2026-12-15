#ifndef LIBGO_FIBER_DEBUG_DEBUG_H
#define LIBGO_FIBER_DEBUG_DEBUG_H
#include <stdint.h>
#include <stddef.h>
#include "../include/libgo/fiber.h"
#include "../sched/sched.h"

/* Internal counters (atomic, incremented by scheduler) */
extern _Atomic uint64_t gof_ctx_switches;
extern _Atomic uint64_t gof_parks;
extern _Atomic uint64_t gof_unparks;

/* Fiber introspection registry (nostrc-l1no)
 * Called by scheduler on fiber create/destroy to maintain fiber list. */
void gof_introspect_register(gof_fiber *f);
void gof_introspect_unregister(gof_fiber *f);
/* Call fn for every registered fiber under the registry lock: a fiber cannot
 * be unregistered (and so freed) while fn runs. fn must not take scheduler
 * locks that a worker holds while unregistering. */
void gof_introspect_foreach(void (*fn)(gof_fiber *f, void *user), void *user);

/* Weak hooks declared in public header are defined as no-ops here unless overridden */
#endif /* LIBGO_FIBER_DEBUG_DEBUG_H */
