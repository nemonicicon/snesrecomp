/* native_gen_prelude.h -- force-included (-include) ahead of every generated file of the native recipe.
 *
 * The generated code calls three per-block hooks that belong to snesrecomp's interpreter runtime: the block trace,
 * the loop watchdog and the LLE scheduler's master-clock deadline. The native runtime has no interpreter and no
 * master clock, so the deadline is never reached and the trace records nothing: they become constants here and the
 * compiler drops them (the deadline's unwind branch goes with it). The watchdog stays on the PC harness, where it
 * names a loop that never ends (native_abi.c), and is dropped on the N64. The headers that declare the hooks are
 * included first, so their declarations are read before the names become macros.
 * (native/regen.sh removes the cycle counting the generator writes into every block, for the same reason.)
 *
 * Memory: every 65816 load and store of the game is a call to snesrecomp's cpu_read8/16 / cpu_write8/16 (cpu_state.c),
 * which route the address (WRAM, I/O, SRAM, coprocessors, ROM). The accesses that go to WRAM or ROM -- nearly all of
 * them -- are done here inline, with exactly those functions' effect on this cartridge (LoROM, no SRAM, no
 * coprocessor, the native runtime's g_snes == NULL): the byte(s) moved and the open-bus latch left holding the last
 * one. Anything else (I/O registers, $6000-$7FFF, a word that wraps or leaves WRAM) calls the original function.
 */
#ifndef ZAMN_NATIVE_GEN_PRELUDE_H
#define ZAMN_NATIVE_GEN_PRELUDE_H
#include "cpu_state.h"
#include "cpu_trace.h"
#include "common_cpu_infra.h"
/* native_abi.c: the generated RTS/RTL block, shared (native/shrink_gen.py replaces each block with a call) */
RecompReturn native_gen_ret(CpuState *cpu, uint32_t site, uint16_t entry_s, uint8_t hrv, uint32_t host_ret, int frame);

/* Static inline stand-ins under the hooks' names: a later plain declaration of the same name (the generated funcs.h
 * declares WatchdogCheck again) then refers to the stand-in (C11 6.2.2p5). */
static inline void native_trace_block_none(CpuState *cpu, uint32_t pc24) { (void)cpu; (void)pc24; }
#define cpu_trace_block native_trace_block_none
static inline int native_deadline_never(const CpuState *cpu) { (void)cpu; return 0; }
#define interp_bridge_lle_master_deadline_reached native_deadline_never
/* The scheduler's two other queries: the native runtime has no scheduler frame and no pending unwind (native_tier.c
 * returns 0 for both); here they are the same constants, so the compiler drops what they guard. */
static inline int native_zero_void(void) { return 0; }
#define interp_bridge_lle_unwind_pending native_zero_void
#define interp_bridge_in_lle_scheduler native_zero_void
#if defined(NATIVE_N64) && !defined(NATIVE_WATCHDOG)
static inline void native_watchdog_none(void) {}
#define WatchdogCheck native_watchdog_none
#endif

/* ---- WRAM and ROM inline (see above) ---------------------------------------------------------------------------- */
extern const uint8 *g_rom;
extern uint32_t g_native_rom_mask;     /* ROM size - 1 (the size is a power of two; checked at load) */
/* LoROM: bank & $7F picks a 32 KiB half-bank; native_hw.c RomPtr with its modulo as a mask. */
static inline const uint8 *native_rom_at(uint8 bank, uint16 addr) {
  return g_rom + (((((uint32_t)bank & 0x7F) << 15) | (addr & 0x7FFF)) & g_native_rom_mask);
}
static inline uint8 native_cpu_read8(CpuState *cpu, uint8 bank, uint16 addr) {
  uint8 v;
  if ((bank & 0xFE) == 0x7E) v = cpu->ram[((uint32_t)(bank & 1) << 16) | addr];
  else if (!(bank & 0x40) && addr < 0x2000) v = cpu->ram[addr];
  else if (addr >= 0x8000) v = *native_rom_at(bank, addr);
  else return cpu_read8(cpu, bank, addr);
  cpu->open_bus = v;
  return v;
}
static inline uint16 native_cpu_read16(CpuState *cpu, uint8 bank, uint16 addr) {
  const uint8 *p;
  if ((bank & 0xFE) == 0x7E && addr != 0xFFFF) p = &cpu->ram[((uint32_t)(bank & 1) << 16) | addr];
  else if (!(bank & 0x40) && addr < 0x1FFF) p = &cpu->ram[addr];
  else if (addr >= 0x8000 && addr != 0xFFFF) p = native_rom_at(bank, addr);
  else return cpu_read16(cpu, bank, addr);
  cpu->open_bus = p[1];
  return (uint16)(p[0] | (p[1] << 8));
}
static inline void native_cpu_write8(CpuState *cpu, uint8 bank, uint16 addr, uint8 v) {
  if ((bank & 0xFE) == 0x7E) cpu->ram[((uint32_t)(bank & 1) << 16) | addr] = v;
  else if (!(bank & 0x40) && addr < 0x2000) cpu->ram[addr] = v;
  else { cpu_write8(cpu, bank, addr, v); return; }
  cpu->open_bus = v;
}
static inline void native_cpu_write16(CpuState *cpu, uint8 bank, uint16 addr, uint16 v) {
  uint8 *p;
  if ((bank & 0xFE) == 0x7E && addr != 0xFFFF) p = &cpu->ram[((uint32_t)(bank & 1) << 16) | addr];
  else if (!(bank & 0x40) && addr < 0x1FFF) p = &cpu->ram[addr];
  else { cpu_write16(cpu, bank, addr, v); return; }
  p[0] = (uint8)v;
  p[1] = (uint8)(v >> 8);
  cpu->open_bus = (uint8)(v >> 8);
}
/* NATIVE_SMALL_CODE (a game's build sets it where RDRAM is short): the generated code's flag and register helpers out
 * of line, one copy each (native_abi.c, the same bodies); and shrink_gen.py's native_nz8/16 for the N/Z update. */
void native_mirrors_to_p(CpuState *cpu);
void native_p_to_mirrors(CpuState *cpu);
void native_write_a_m(CpuState *cpu, uint16 v);
void native_write_x_x(CpuState *cpu, uint16 v);
void native_write_y_x(CpuState *cpu, uint16 v);
void native_nz8(CpuState *cpu, uint8 v);
void native_gen_prologue(CpuState *cpu, const char *name, uint32_t pc24, uint16_t *entry_s, uint8_t *hrv, uint32_t *host_ret);
void native_nz16(CpuState *cpu, uint16 v);
#ifdef NATIVE_SMALL_CODE
#define cpu_mirrors_to_p native_mirrors_to_p
#define cpu_p_to_mirrors native_p_to_mirrors
#define cpu_write_a_m native_write_a_m
#define cpu_write_x_x native_write_x_x
#define cpu_write_y_x native_write_y_x
#endif
/* ---- register locals (native/regs_local.py) ---------------------------------------------------------------------- */
/* A generated function holds the 65816's A, X, Y, S, D, DB, its N, Z, C, V flags and its M, X widths in these C locals,
 * as the Super FX translation does with its registers (gsu_recomp.py), so the compiler keeps them in VR4300 registers.
 * NL_OUT writes them back to the CpuState before anything outside the function can look (a call, a return, a runtime
 * helper, the $2137 read whose beam model can run the frame's interrupts); NL_IN reads them again after it. D, DB and
 * the widths are written through (their writes also store to the CpuState), so NL_OUT leaves them; P's I/D/X/M bits
 * and the I/D mirrors stay in the CpuState. Flag and width locals hold 0 or 1, as the mirrors do. The widths start as
 * the function's variant (native_gen_prologue checks it) and take REP/SEP's constants, so the compiler folds the width
 * tests of the register writes wherever it can prove the width; elsewhere the test runs, as it always did. */
#include "native_genabi.h"
void native_flags_out(CpuState *cpu, uint8 n, uint8 z, uint8 c);
void native_rep(CpuState *cpu, uint8 bits);
void native_sep(CpuState *cpu, uint8 bits);
uint8 native_read8_synced(CpuState *cpu, uint8 bank, uint16 addr);
/* ADC/SBC's decimal branch out of line (native_abi.c): result | C << 16 | V << 17 */
uint32 native_adc8_dec(int L, int R, int c);
uint32 native_adc16_dec(int L, int R, int c);
uint32 native_sbc8_dec(int L, int R, int c);
uint32 native_sbc16_dec(int L, int R, int c);
#define NL_DEC(fn, out, otype, L, R) \
  do { const uint32 _dec = fn((L), (R), nlC); out = (otype)_dec; nlC = (uint8)((_dec >> 16) & 1u); \
       nlV = (uint8)(_dec >> 17); } while (0)
/* (regs_local.py writes the widths' declaration after NL_DECL: the variant's constants, or the CpuState's) */
#define NL_DECL \
  uint16 nlA = cpu->A, nlX = cpu->X, nlY = cpu->Y, nlS = cpu->S, nlD = cpu->D; \
  uint8 nlDB = cpu->DB, nlN = cpu->_flag_N, nlZ = cpu->_flag_Z, nlC = cpu->_flag_C, nlV = cpu->_flag_V
/* the flags as both representations the runtime keeps: the mirrors, and P's N/V/Z/C bits (native_flags_out reads V
 * back from its mirror) */
#define NL_FLAGS_OUT (cpu->_flag_V = nlV, native_flags_out(cpu, nlN, nlZ, nlC))
#define NL_OUT (cpu->A = nlA, cpu->X = nlX, cpu->Y = nlY, cpu->S = nlS, NL_FLAGS_OUT)
/* after cpu_p_to_mirrors (PLP, RTI): the flags and widths from the mirrors, and the index high bytes cleared under
 * x=1, as cpu_p_to_mirrors clears them in the CpuState */
#define NL_FLAGS_IN \
  (nlN = cpu->_flag_N, nlZ = cpu->_flag_Z, nlC = cpu->_flag_C, nlV = cpu->_flag_V, nlM = cpu->m_flag, \
   nlXF = cpu->x_flag, nlXF ? (void)(nlX &= 0xFFu, nlY &= 0xFFu) : (void)0)
#define NL_IN \
  (nlA = cpu->A, nlX = cpu->X, nlY = cpu->Y, nlS = cpu->S, nlD = cpu->D, nlDB = cpu->DB, \
   nlN = cpu->_flag_N, nlZ = cpu->_flag_Z, nlC = cpu->_flag_C, nlV = cpu->_flag_V, nlM = cpu->m_flag, \
   nlXF = cpu->x_flag)
/* P as PHP pushes it: I/D/X/M from the CpuState, N/V/Z/C from the locals */
#define NL_P ((uint8)((cpu->P & 0x3Cu) | (nlN << 7) | (nlV << 6) | (nlZ << 1) | nlC))
#define NL_NZ8(v) do { const uint8 _nz8 = (uint8)(v); nlZ = (uint8)(_nz8 == 0); nlN = (uint8)(_nz8 >> 7); } while (0)
#define NL_NZ16(v) do { const uint16 _nz16 = (uint16)(v); nlZ = (uint8)(_nz16 == 0); nlN = (uint8)(_nz16 >> 15); } while (0)
/* register writes: cpu_write_a_m / cpu_write_x_x / cpu_write_y_x on the locals (the width decides at run time) */
#define NL_WAM(v) (nlA = nlM ? (uint16)((nlA & 0xFF00u) | (uint8)(v)) : (uint16)(v))
#define NL_WXX(v) (nlX = nlXF ? (uint16)(uint8)(v) : (uint16)(v))
#define NL_WYX(v) (nlY = nlXF ? (uint16)(uint8)(v) : (uint16)(v))

#ifndef NATIVE_NO_MEMFAST          /* -DNATIVE_NO_MEMFAST: the original calls (to check the paths above against) */
#define cpu_read8 native_cpu_read8
#define cpu_read16 native_cpu_read16
#define cpu_write8 native_cpu_write8
#define cpu_write16 native_cpu_write16
#endif
#endif
