/* native_coro.h -- the coroutine primitive the native scheduler runs SNES threads on.
 *
 * One host stack per SNES thread: a thread that yields deep inside compiled calls keeps those C frames on its own
 * stack until the scheduler picks it again. PC: Windows fibers (native_coro_pc.c). N64: libdragon (later).
 */
#ifndef ZAMN_NATIVE_CORO_H
#define ZAMN_NATIVE_CORO_H
#include <stddef.h>

/* Turn the calling thread into the first fiber (the host); returns its handle. */
void *native_fiber_main(void);
/* A new fiber that runs entry(arg) when first switched to; entry must never return. */
void *native_fiber_new(size_t stack_bytes, void (*entry)(void *), void *arg);
void native_fiber_switch(void *fiber);
/* Free a fiber that is not running. */
void native_fiber_free(void *fiber);

#endif
