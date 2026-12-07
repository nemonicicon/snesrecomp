/* native_genabi.h -- the shared helpers the native recipe's generated code calls after native/regs_local.py (native_abi.c
 * holds them; native_gen_prelude.h includes this for the generated files). Each does what the generated statements it
 * replaces did, in the same order. */
#ifndef NATIVE_GENABI_H
#define NATIVE_GENABI_H
#include "cpu_state.h"

/* The prologue's three outputs (the entry S, the host-return kind, the host return address), kept together so the
 * prologue and the RTS/RTL block take one pointer instead of three values. */
typedef struct NativeFrame { uint32 host_ret; uint16 entry_s; uint8 hrv; } NativeFrame;
typedef RecompReturn (*NativeGenFn)(CpuState *cpu);

void native_gen_prologue_f(CpuState *cpu, const char *name, uint32 pc24, NativeFrame *f);
/* site_frame: the RTS/RTL's 24-bit site, the frame size (2 RTS, 3 RTL) in bits 24-31 */
RecompReturn native_gen_ret_f(CpuState *cpu, uint32 site_frame, const NativeFrame *f);
/* a call's return address on the 65816 stack: JSR's two bytes (v = hi:lo), JSL's three (v = PB:hi:lo); returns S */
uint16 native_push2(CpuState *cpu, uint16 s, uint32 v);
uint16 native_push3(CpuState *cpu, uint16 s, uint32 v);
/* a tail call as the generated block made it: the host-return kind and the tail-call return context from the frame,
 * the call, the call record popped; the callee's result returned */
RecompReturn native_tail(CpuState *cpu, NativeGenFn fn, const NativeFrame *f);
/* a void alias's report of a non-local return that leaked past it (then abort) */
void native_alias_leak(int r, const char *name);
#endif
