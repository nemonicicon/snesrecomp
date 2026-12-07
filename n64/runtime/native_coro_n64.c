/* native_coro_n64.c -- the coroutine primitive on the N64: libdragon's coroutines (preview API, coroutine.h).
 *
 * libdragon's coroutines are asymmetric (coro_resume from the main context, coro_yield back to it). The native
 * scheduler only ever switches host -> thread and thread -> host (native_sched.c coro_switch), so a switch to the host
 * is coro_yield and a switch to a thread is coro_resume.
 */
#include <libdragon.h>
#include <coroutine.h>
#include "native_coro.h"
#include "native.h"

static int s_main_token;          /* the host's handle: any non-NULL value that is not a coroutine */

void *native_fiber_main(void) { return &s_main_token; }

typedef struct { void (*entry)(void *); void *arg; } Start;

void *native_fiber_new(size_t stack_bytes, void (*entry)(void *), void *arg) {
  coroutine_t *co = coro_create(entry, arg, stack_bytes);
  if (!co) {
    heap_stats_t hs;
    sys_get_heap_stats(&hs);
    NATIVE_STOP("no memory for a SNES thread's host stack: coro_create(%u) failed, %d bytes of heap free",
                (unsigned)stack_bytes, hs.free);
  }
  return co;
}

void native_fiber_switch(void *fiber) {
  if (fiber == &s_main_token) coro_yield();
  else coro_resume((coroutine_t *)fiber);
}

void native_fiber_free(void *fiber) {
  if (fiber && fiber != &s_main_token) coro_destroy((coroutine_t *)fiber);
}
