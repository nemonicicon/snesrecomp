/* native.h -- the native ZAMN runtime (n64/README.md): shared declarations.
 *
 * The game's 65816 code is snesrecomp's generated C (recipe recomp_native, wai_continues). This runtime replaces
 * snesrecomp's interpreter, cycle model and emulated hardware with native pieces:
 *   native_abi.c   - the compiled-code call ABI helpers (carried over from snesrecomp's common_cpu_infra.c, PolyForm
 *                    Noncommercial 1.0.0, with the diagnostics left out; the contract is unchanged)
 *   native_tier.c  - interp_tier_* / interp_bridge_*: a compiled entry, or a STOP naming PC and M/X (no interpreter)
 *   native_sched.c - the game's thread scheduler and job queues as native code, SNES threads as coroutines
 *   native_coro*.c - the coroutine primitive (PC: Windows fibers)
 *   native_hw.c    - WRAM/SRAM/ROM and the hardware registers as the game uses them
 *   pc_main.c      - the PC harness (frame loop, NMI, state dumps for checking)
 * snesrecomp's cpu_state.c (memory routing, dispatch lookup) and program_module.c are linked as they are.
 */
#ifndef ZAMN_NATIVE_H
#define ZAMN_NATIVE_H

#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include "types.h"
#include "cpu_state.h"
#include "common_cpu_infra.h"   /* the ABI helpers native_abi.c defines: same declarations */
/* native_abi.c: the generated RTS/RTL block, shared (native/shrink_gen.py) */
RecompReturn native_gen_ret(CpuState *cpu, uint32_t site, uint16_t entry_s, uint8_t hrv, uint32_t host_ret, int frame);

#if defined(__GNUC__)
#define NATIVE_NORETURN __attribute__((noreturn))
#define NATIVE_PRINTF(a, b) __attribute__((format(printf, a, b)))
#else
#define NATIVE_NORETURN
#define NATIVE_PRINTF(a, b)
#endif

/* Something the native port does not implement was reached: say what and where, then stop. Never a guessed value. */
void native_stop(const char *file, int line, const char *fmt, ...) NATIVE_NORETURN NATIVE_PRINTF(3, 4);
#define NATIVE_STOP(...) native_stop(__FILE__, __LINE__, __VA_ARGS__)

/* The compiled function for (pc24, live M/X), or NULL. Looks in the generated dispatch table, LoROM mirror included. */
typedef RecompReturn (*CompiledFn)(CpuState *);
CompiledFn native_compiled_entry(CpuState *cpu, uint32_t pc24);
/* Call the compiled body at pc24 for the live M/X with the dispatch ABI (no paired caller), or STOP. */
RecompReturn native_dispatch(CpuState *cpu, uint32_t pc24, const char *why);

/* native_abi.c: the per-coroutine copy of the compiled-call frame record (what cpu_with_host_context saves). */
typedef struct NativeFrameRecord NativeFrameRecord;
NativeFrameRecord *native_frame_record_new(void);
void native_frame_record_save(NativeFrameRecord *r);
void native_frame_record_load(const NativeFrameRecord *r);
void native_frame_record_clear(void);
void native_frame_record_free(NativeFrameRecord *r);
void native_watchdog_frame_reset(void);
extern int g_recomp_stack_top;
extern const char *g_last_recomp_func;

/* native_hw.c */
extern uint8 g_ram[0x20000];
extern uint8 *g_sram;
extern int g_sram_size;
extern const uint8 *g_rom;
extern uint32_t g_rom_size;
void native_hw_reset(void);
void native_hw_rom_loaded(void);   /* after g_rom / g_rom_size are set: checks the size, sets the mirror mask */
void native_hw_frame_begin(uint16_t pad1, uint16_t pad2);  /* vblank flags and auto-joypad for the new frame */
bool native_hw_nmi_enabled(void);
uint8_t *native_hw_vram(void);   /* 64 KiB */
uint8_t *native_hw_cgram(void);  /* 512 bytes */
uint8_t *native_hw_oam(void);    /* 544 bytes */
uint8_t native_hw_inidisp(void);
uint8_t *native_hw_ppu_regs(void); /* last value written to $2100+n */
void native_hw_set_vblank(bool on);
void native_hw_apu_frame(void);   /* the APU stand-in's share of one frame (nothing with the responder) */
void native_hw_aram_check(void);  /* PC: the boot upload's ARAM against the stand-in's (NATIVE_ARAM_CHECK=1) */
extern uint8_t g_aram[0x10000];   /* the APU's RAM as the game's upload filled it */
extern int32_t g_aram_entry;      /* where the upload jumped (the driver's start), -1 before */
enum { NATIVE_APU_RESPONDER, NATIVE_APU_SPC, NATIVE_APU_NATIVE };
extern int g_native_apu_mode;     /* set before native_hw_reset */
/* native_apu.c: the sound driver recompiled, run by events in SPC700 time, and the S-DSP (NATIVE_APU_NATIVE) */
void native_apu_reset(void);
void native_apu_start(uint16_t entry, const uint8_t out[4], const uint8_t in[4]);
uint64_t native_apu_clock_read(void);     /* a game port read while the IPL still answers: the game's time moves on (returned) */
uint8_t native_apu_read(uint8_t p);
void native_apu_write(uint8_t p, uint8_t v);
void native_apu_frame(void);
void native_apu_send(void);               /* N64 play build: the frame's S-DSP work to the RSP, after drawing */
unsigned native_apu_pending_samples(void); /* samples the RSP is still making */
bool native_apu_running(void);
void native_audio_out(const int16_t *lr, uint32_t frames);   /* the host's sound output (pc_main.c, n64_main.c) */

/* native_sched.c */
void native_sched_init(void);
/* Run the game until its next frame boundary (a WAI); returns false if the game stopped. */
bool native_run_until_wait(void);
/* Take the NMI the way the CPU does at the WAI: push PB, PC, P on the SNES stack and run the compiled handler. */
void native_take_nmi(void);
extern uint32_t g_native_frame;

/* Measurement builds (-DNATIVE_STACK_PROBE): how deep the SNES threads' host stacks go. g_coro_top is the running
 * coroutine's stack top (0 on the host's own stack), g_coro_stack_hw the deepest use seen, in bytes; sampled at every
 * compiled call (RecompStackPush) and every hardware register write (the DMA paths go deepest). g_coro_live /
 * g_coro_peak: coroutines alive now / at most. */
extern uintptr_t g_coro_top;
extern uint32_t g_coro_stack_hw, g_coro_live, g_coro_peak;
static inline void native_stack_probe(void) {
#ifdef NATIVE_STACK_PROBE
  if (g_coro_top) {
    const uint32_t used = (uint32_t)(g_coro_top - (uintptr_t)__builtin_frame_address(0));
    if (used > g_coro_stack_hw) g_coro_stack_hw = used;
  }
#endif
}

#endif
