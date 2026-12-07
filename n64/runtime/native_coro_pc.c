/* native_coro_pc.c -- native_coro.h on Windows fibers (the PC harness). */
#include <windows.h>
#include <stdlib.h>
#include <stdio.h>
#include "native_coro.h"

typedef struct {
  void (*entry)(void *);
  void *arg;
  void *fiber;
} FiberStart;

static void WINAPI fiber_proc(LPVOID p) {
  FiberStart *fs = (FiberStart *)p;
  fs->entry(fs->arg);
  fprintf(stderr, "native_coro: a fiber's entry returned\n");
  abort();
}

/* The host's handle is the raw fiber; every other handle is a FiberStart. */
static void *s_host_raw;

void *native_fiber_main(void) {
  void *f = ConvertThreadToFiber(NULL);
  if (!f) { fprintf(stderr, "native_coro: ConvertThreadToFiber failed (%lu)\n", GetLastError()); abort(); }
  s_host_raw = f;
  return f;
}

/* The handle given out is the FiberStart, so the start block lives exactly as long as the fiber. */
void *native_fiber_new(size_t stack_bytes, void (*entry)(void *), void *arg) {
  FiberStart *fs = (FiberStart *)calloc(1, sizeof *fs);
  if (!fs) { fprintf(stderr, "native_coro: out of memory\n"); abort(); }
  fs->entry = entry;
  fs->arg = arg;
  fs->fiber = CreateFiberEx(64 * 1024, stack_bytes, FIBER_FLAG_FLOAT_SWITCH, fiber_proc, fs);
  if (!fs->fiber) { fprintf(stderr, "native_coro: CreateFiberEx failed (%lu)\n", GetLastError()); abort(); }
  return fs;
}

void native_fiber_switch(void *fiber) {
  if (fiber == s_host_raw) { SwitchToFiber(fiber); return; }
  SwitchToFiber(((FiberStart *)fiber)->fiber);
}

void native_fiber_free(void *fiber) {
  if (!fiber || fiber == s_host_raw) return;
  FiberStart *fs = (FiberStart *)fiber;
  DeleteFiber(fs->fiber);
  free(fs);
}
