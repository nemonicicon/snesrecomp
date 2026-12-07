/* native_abi.c -- the compiled-code call ABI helpers for the native ZAMN runtime.
 *
 * Carried over from snesrecomp runner/src/common_cpu_infra.c (RetroPortingToolKit/snesrecomp, PolyForm
 * Noncommercial 1.0.0; used here for a noncommercial port): the per-frame record of compiled calls (entry S,
 * return-frame size, tail-entered, return contract), the tail-call return context, the interrupt-context depth, the
 * return-to-ancestor resolution (SKIP_N) and RecompStackPush/Pop. The CONTRACT is unchanged -- generated code depends
 * on it -- only the diagnostics (profilers, write logs, snapshots, auditors) are left out.
 *
 * Native additions: a per-coroutine copy of that record (every SNES thread runs on its own host stack and owns its own
 * stretch of compiled frames), and a loop budget in WatchdogCheck so a poll that can never end is reported instead of
 * hanging.
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "native.h"
#include "native_genabi.h"
#include "cpu_trace.h"   /* native_gen_ret: cpu_trace_mark_nlr_exit, BD_EXIT_KIND_* */

const char *g_last_recomp_func = "(none)";
/* Compiled call depth: nested host calls, which are guest calls AND the cross-function tail transfers the generated
 * code makes as nested calls. A capacity, set by a game's build where its code nests deeper (Star Fox's script
 * interpreter goes back to its dispatcher by JMP after every script instruction); g_recomp_stack_peak measures it. */
#ifndef RECOMP_STACK_DEPTH
#define RECOMP_STACK_DEPTH 64
#endif
int g_recomp_stack_peak;
const char *g_recomp_stack[RECOMP_STACK_DEPTH];
int g_recomp_stack_top = 0;
uint16_t g_cpu_entry_s[RECOMP_STACK_DEPTH];
static uint8_t g_cpu_entry_s_valid[RECOMP_STACK_DEPTH];
static uint8_t g_cpu_entry_return_frame[RECOMP_STACK_DEPTH];
static uint8_t g_cpu_entry_tailcall[RECOMP_STACK_DEPTH];
static uint8_t g_cpu_entry_hrv[RECOMP_STACK_DEPTH];
static uint8_t g_tailcall_context_valid;
static uint16_t g_tailcall_entry_s;
static uint8_t g_tailcall_hrv;
static unsigned g_interrupt_context_depth;
int g_recomp_yield_popped_top = -1;

/* ---- interrupt context ------------------------------------------------------------------------------------------ */
void cpu_interrupt_context_enter(void) { g_interrupt_context_depth++; }
void cpu_interrupt_context_leave(void) { if (g_interrupt_context_depth) g_interrupt_context_depth--; }
int cpu_interrupt_context_active(void) { return g_interrupt_context_depth != 0; }

/* ---- tail-call return context ----------------------------------------------------------------------------------- */
void cpu_tailcall_inherit_return_context(uint16_t entry_s, uint8_t hrv) {
  g_tailcall_entry_s = entry_s;
  g_tailcall_hrv = hrv;
  g_tailcall_context_valid = 1;
}

int cpu_take_tailcall_return_context(uint16_t *entry_s, uint8_t *hrv) {
  /* HLE forwarding stubs call this with NULL right after their stack push; exclude their seeded baseline from the
   * ancestor scans (as snesrecomp does). */
  if (!entry_s && g_recomp_stack_top > 0)
    g_cpu_entry_s_valid[g_recomp_stack_top - 1] = 0;
  if (!g_tailcall_context_valid) return 0;
  if (entry_s) *entry_s = g_tailcall_entry_s;
  if (hrv) *hrv = g_tailcall_hrv;
  g_tailcall_context_valid = 0;
  if (entry_s && g_recomp_stack_top > 0) {
    g_cpu_entry_tailcall[g_recomp_stack_top - 1] = 1;
    g_cpu_entry_hrv[g_recomp_stack_top - 1] = g_tailcall_hrv;
  }
  return 1;
}

/* ---- compiled resume: not used by the native recipe (aot_resume off); cpu_state.c references the pair ---------- */
void cpu_arm_aot_resume(uint32_t pc24, uint16_t entry_s, uint8_t hrv) {
  (void)entry_s; (void)hrv;
  NATIVE_STOP("compiled resume armed at $%06X: the native recipe generates no resume entries", (unsigned)pc24);
}
uint32_t cpu_take_aot_resume(uint16_t *entry_s, uint8_t *hrv) { (void)entry_s; (void)hrv; return 0; }

/* ---- return to an ancestor (SKIP_N) ----------------------------------------------------------------------------- */
/* A matched ancestor's frame INDEX -> the SKIP_N depth the generated return contract expects. One decrement happens
 * per CALL-entered frame on the way down (at its caller's call site, `return _r - 1`); a tail-entered frame (JMP/JML,
 * or a dispatched entry) returns its callee's value verbatim. The guest frame being returned from is the matched
 * frame's tail chain, whose HEAD h (the frame that was call-entered; the tail frames above it share its entry S) must
 * return NORMAL to its caller, which then resumes after its call. With value_k the value frame k returns,
 *     value_k = value_{k+1} - (tailcall[k+1] ? 0 : 1),   value_h = 0   =>   N = |{ m in [h+1, top-1] : !tailcall[m] }|.
 * snesrecomp's common_cpu_infra.c computes 1 + |{ m in [i+2, top-1] : !tailcall[m] }| for the topmost match i, which is
 * the same number whenever frame i+1 was call-entered (always, where only JMP/JML make tail frames: a tail frame shares
 * its parent's entry S, so the topmost match's successor is call-entered). Star Fox's runtime also makes dispatched
 * entries tail frames with their own entry S (NATIVE_SUPERFX_RAM, cpu_dispatch_pc_from), and there the old count
 * unwound one guest frame too many (12-06: its object path interpreter's RTS at $04:A1AE skipped the strategy
 * epilogue $1F:D330 and left 4 bytes on the stack). */
static int cpu_resolve_unwind_depth(int i, int top) {
  int h = i;
  while (h > 0 && g_cpu_entry_tailcall[h]) h--;
  int n = 0;
  for (int m = h + 1; m <= top - 1; m++)
    if (!g_cpu_entry_tailcall[m]) n++;
  return n;
}

int cpu_resolve_ancestor_skip(uint16_t ret_s) {
  int top = g_recomp_stack_top;
  if (top < 2 || top > RECOMP_STACK_DEPTH) return -1;
  for (int i = top - 2; i >= 0; i--) {
    if (g_cpu_entry_s_valid[i] && g_cpu_entry_s[i] == ret_s)
      return cpu_resolve_unwind_depth(i, top);
  }
  return -1;
}

/* ---- RecompStackPush / Pop -------------------------------------------------------------------------------------- */
void RecompStackPush(const char *name) {
  native_stack_probe();
#ifdef NATIVE_N64
  /* a SNES thread's host stack (CORO_STACK, measured 856 bytes deep at most): stop with the depth, never overrun it */
  if (g_coro_top) {
    const uint32_t used = (uint32_t)(g_coro_top - (uintptr_t)__builtin_frame_address(0));
    if (used > CORO_STACK - 4096u)
      NATIVE_STOP("a SNES thread's host stack is %u bytes deep (of %u) entering %s", (unsigned)used, (unsigned)CORO_STACK,
                  name ? name : "?");
  }
#endif
  g_recomp_yield_popped_top = -1;
  if (g_recomp_stack_top >= RECOMP_STACK_DEPTH)
    NATIVE_STOP("compiled call depth over %d entering %s", RECOMP_STACK_DEPTH, name ? name : "?");
  int slot = g_recomp_stack_top++;
  if (g_recomp_stack_top > g_recomp_stack_peak) g_recomp_stack_peak = g_recomp_stack_top;
  g_recomp_stack[slot] = name;
  g_cpu_entry_return_frame[slot] =
      (g_cpu.host_return_valid == 2 || g_cpu.host_return_valid == 3) ? g_cpu.host_return_valid : 0;
  /* Seed the entry-S baseline here (the generated prologue records it again after its early-exit checks). */
  g_cpu_entry_s[slot] = g_cpu.S;
  g_cpu_entry_hrv[slot] = g_cpu.host_return_valid;
  g_cpu_entry_s_valid[slot] = 1;
  g_cpu_entry_tailcall[slot] = 0;
  g_last_recomp_func = name;
}

static void recomp_stack_pop_common(void) {
  if (g_recomp_stack_top > 0) g_recomp_stack_top--;
  g_last_recomp_func = g_recomp_stack_top > 0 ? g_recomp_stack[g_recomp_stack_top - 1] : "(none)";
}

void RecompStackPop(void) {
  recomp_stack_pop_common();
  g_recomp_yield_popped_top = g_recomp_stack_top;
}

void RecompStackPopYield(void) {
  recomp_stack_pop_common();
  g_recomp_yield_popped_top = g_recomp_stack_top;
}

/* ---- loop budget ------------------------------------------------------------------------------------------------ */
/* Generated code calls WatchdogCheck at every loop head. Natively time does not advance inside a frame except through
 * the hardware layer, so a poll on something that never changes would spin forever: stop instead, naming the loop. */
static uint64_t s_watchdog_ticks;
#define NATIVE_LOOP_BUDGET 20000000ull
void native_watchdog_frame_reset(void) { s_watchdog_ticks = 0; }
void WatchdogCheck(void) {
  if (++s_watchdog_ticks > NATIVE_LOOP_BUDGET)
    NATIVE_STOP("more than %llu loop iterations in one frame, in %s (PB=$%02X)",
                (unsigned long long)NATIVE_LOOP_BUDGET, g_last_recomp_func ? g_last_recomp_func : "?",
                (unsigned)g_cpu.PB);
}

/* ---- per-coroutine frame record --------------------------------------------------------------------------------- */
struct NativeFrameRecord {
  const char *names[RECOMP_STACK_DEPTH], *last;
  uint16_t entry_s[RECOMP_STACK_DEPTH];
  uint8_t valid[RECOMP_STACK_DEPTH], frames[RECOMP_STACK_DEPTH], tail[RECOMP_STACK_DEPTH], hrv[RECOMP_STACK_DEPTH];
  int top, yield_top;
  uint8_t tail_valid, tail_hrv, host_return;
  uint16_t tail_s;
  unsigned interrupt_depth;
};

NativeFrameRecord *native_frame_record_new(void) {
  NativeFrameRecord *r = calloc(1, sizeof *r);
  if (!r) NATIVE_STOP("out of memory for a frame record");
  r->last = "(none)";
  r->yield_top = -1;
  return r;
}

void native_frame_record_free(NativeFrameRecord *r) { free(r); }

void native_frame_record_save(NativeFrameRecord *r) {
  r->top = g_recomp_stack_top; r->last = g_last_recomp_func; r->yield_top = g_recomp_yield_popped_top;
  memcpy(r->names, g_recomp_stack, sizeof r->names);
  memcpy(r->entry_s, g_cpu_entry_s, sizeof r->entry_s);
  memcpy(r->valid, g_cpu_entry_s_valid, sizeof r->valid);
  memcpy(r->frames, g_cpu_entry_return_frame, sizeof r->frames);
  memcpy(r->tail, g_cpu_entry_tailcall, sizeof r->tail);
  memcpy(r->hrv, g_cpu_entry_hrv, sizeof r->hrv);
  r->tail_valid = g_tailcall_context_valid; r->tail_s = g_tailcall_entry_s; r->tail_hrv = g_tailcall_hrv;
  r->interrupt_depth = g_interrupt_context_depth; r->host_return = g_cpu.host_return_valid;
}

void native_frame_record_load(const NativeFrameRecord *r) {
  g_recomp_stack_top = r->top; g_last_recomp_func = r->last; g_recomp_yield_popped_top = r->yield_top;
  memcpy(g_recomp_stack, r->names, sizeof r->names);
  memcpy(g_cpu_entry_s, r->entry_s, sizeof r->entry_s);
  memcpy(g_cpu_entry_s_valid, r->valid, sizeof r->valid);
  memcpy(g_cpu_entry_return_frame, r->frames, sizeof r->frames);
  memcpy(g_cpu_entry_tailcall, r->tail, sizeof r->tail);
  memcpy(g_cpu_entry_hrv, r->hrv, sizeof r->hrv);
  g_tailcall_context_valid = r->tail_valid; g_tailcall_entry_s = r->tail_s; g_tailcall_hrv = r->tail_hrv;
  g_interrupt_context_depth = r->interrupt_depth; g_cpu.host_return_valid = r->host_return;
}

void native_frame_record_clear(void) {
  g_recomp_stack_top = 0; g_last_recomp_func = "(none)"; g_recomp_yield_popped_top = -1;
  g_tailcall_context_valid = 0; g_interrupt_context_depth = 0;
}

/* ---- the generated return, shared (native/shrink_gen.py) ------------------------------------------------------- */
/* Every RTS and RTL the generator writes is one block of ~60 lines, the same at every site but for the site's address
 * and the frame size (checked 12-06: routes/gen_templates.py finds exactly two shapes over 3,187 sites). shrink_gen.py
 * replaces each block with `return native_gen_ret(cpu, site, _entry_s, _hrv, _host_return_pc24, 2 or 3)`; this is the
 * block, statement for statement: pop the return frame (2 bytes, the bank kept, for RTS; 3 for RTL), then the host
 * return, the return to an ancestor, the bounces and the dispatch on the popped address, in the block's order. The
 * host-frame kind the RTS block tests is hrv == 2 and the RTL block's hrv == 3: the frame size. */
RecompReturn native_gen_ret(CpuState *cpu, uint32_t site, uint16_t entry_s, uint8_t hrv, uint32_t host_ret, int frame) {
  const uint16_t ret_s = cpu->S;
  cpu->S = (uint16_t)(cpu->S + 1);
  const uint16_t lo = (uint16_t)cpu_read8(cpu, 0x00, cpu->S);
  cpu->S = (uint16_t)(cpu->S + 1);
  const uint16_t hi = (uint16_t)cpu_read8(cpu, 0x00, cpu->S);
  uint8_t pb = cpu->PB;
  if (frame == 3) {
    cpu->S = (uint16_t)(cpu->S + 1);
    pb = cpu_read8(cpu, 0x00, cpu->S);
  }
  const uint32_t rpc24 = ((uint32_t)pb << 16) | ((((hi << 8) | lo) + 1u) & 0xFFFFu);
  const bool host_kind = hrv == (uint8_t)frame;
  if (host_kind && ret_s == entry_s && rpc24 != host_ret && !cpu_dispatch_has_entry(cpu, rpc24)) {
    RecompStackPop();
    return interp_tier_dispatch_rewritten_return(cpu, rpc24, site);
  }
  if (host_kind && ret_s == entry_s && rpc24 == host_ret) {
    RecompStackPop();
    return RECOMP_RETURN_NORMAL;                                       /* host return */
  }
  if (ret_s != entry_s) {
    const int anc = cpu_resolve_ancestor_skip(ret_s);
    if (anc >= 0) {
      cpu_trace_mark_nlr_exit(BD_EXIT_KIND_TRAMPOLINE);
      RecompStackPop();
      return (RecompReturn)anc;                                        /* return to an ancestor */
    }
    if (host_kind && rpc24 == host_ret && (uint16_t)(ret_s - entry_s) < 0x8000u) {
      RecompStackPop();
      return RECOMP_RETURN_NORMAL;                                     /* callee-cleaned host return */
    }
    if (interp_bridge_return_targets_owner(ret_s, cpu->S)) {
      cpu_trace_mark_nlr_exit(BD_EXIT_KIND_TRAMPOLINE);
      RecompStackPopYield();
      return interp_bridge_lle_yield_unwind(cpu, rpc24);
    }
    if ((uint16_t)(ret_s - entry_s) < 0x8000u && interp_bridge_has_direct_paired_bounce()) {
      RecompStackPop();
      return interp_tier_dispatch_rewritten_return(cpu, rpc24, site);
    }
  }
  if (ret_s != entry_s && (uint16_t)(entry_s - ret_s) < 0x8000u && interp_bridge_has_direct_paired_bounce()) {
    RecompStackPop();
    return interp_tier_dispatch_rewritten_return(cpu, rpc24, site);
  }
  if (ret_s != entry_s && (uint16_t)(entry_s - ret_s) < 0x8000u && cpu->S != entry_s &&
      (uint16_t)(cpu->S - entry_s) < 0x8000u) {
    RecompStackPop();
    return interp_tier_dispatch_rewritten_return(cpu, rpc24, site);
  }
  if (ret_s != entry_s && (uint16_t)(entry_s - ret_s) < 0x8000u && !cpu_dispatch_has_entry(cpu, rpc24)) {
    RecompStackPop();
    return interp_tier_dispatch_popped_return(cpu, rpc24, site, (uint16_t)(entry_s + (uint16_t)frame));
  }
  cpu_trace_mark_nlr_exit(BD_EXIT_KIND_TRAMPOLINE);
  RecompStackPop();
  return cpu_dispatch_pc_from(cpu, rpc24, (uint16_t)(entry_s + (uint16_t)frame), site);   /* dispatch */
}

/* ---- generated code's helpers, out of line (NATIVE_SMALL_CODE; native_gen_prelude.h redirects the calls) -------- */
/* The same bodies as snesrecomp's static inline helpers (cpu_state.h) and the generated N/Z update, one copy each
 * instead of one per site: Star Fox's generated code calls cpu_mirrors_to_p/cpu_p_to_mirrors ~12,300 times each and
 * cpu_write_a_m ~33,400 times, ~20-30 VR4300 instructions apiece inline. Behaviour is unchanged; each call costs a
 * jump and a return. */
void native_mirrors_to_p(CpuState *cpu) { cpu_mirrors_to_p(cpu); }
void native_p_to_mirrors(CpuState *cpu) { cpu_p_to_mirrors(cpu); }
void native_write_a_m(CpuState *cpu, uint16 v) { cpu_write_a_m(cpu, v); }
void native_write_x_x(CpuState *cpu, uint16 v) { cpu_write_x_x(cpu, v); }
void native_write_y_x(CpuState *cpu, uint16 v) { cpu_write_y_x(cpu, v); }
/* the generated N/Z update after an 8- or 16-bit result (shrink_gen.py): _flag_Z, _flag_N, then P's N and Z from them */
void native_nz8(CpuState *cpu, uint8 v) {
  cpu->_flag_Z = (v == 0) ? 1 : 0;
  cpu->_flag_N = ((v & 0x80) != 0) ? 1 : 0;
  cpu->P = (uint8)((cpu->P & ~0x82) | (cpu->_flag_Z ? 0x02 : 0) | (cpu->_flag_N ? 0x80 : 0));
}
void native_nz16(CpuState *cpu, uint16 v) {
  cpu->_flag_Z = (v == 0) ? 1 : 0;
  cpu->_flag_N = ((v & 0x8000) != 0) ? 1 : 0;
  cpu->P = (uint8)((cpu->P & ~0x82) | (cpu->_flag_Z ? 0x02 : 0) | (cpu->_flag_N ? 0x80 : 0));
}

#ifndef NATIVE_N64
/* Measurement only: with NATIVE_USED_LOG=<file> the PC harness writes the name of every compiled function that ran
 * (native_gen_prologue's), one per line, at exit -- what a route needs of the generated code. */
#include <stdio.h>
static const char **s_used; static unsigned s_used_n, s_used_cap; static int s_used_on = -1;
void native_used_record(const char *name) {
  if (s_used_on < 0) s_used_on = getenv("NATIVE_USED_LOG") != NULL;
  if (!s_used_on) return;
  for (unsigned i = s_used_n; i-- > 0 && i + 64 >= s_used_n;) if (s_used[i] == name) return;   /* recent repeats */
  if (s_used_n == s_used_cap) { s_used_cap = s_used_cap ? 2 * s_used_cap : 4096; s_used = realloc(s_used, s_used_cap * sizeof *s_used); }
  s_used[s_used_n++] = name;
}
void native_used_dump(void) {
  const char *path = getenv("NATIVE_USED_LOG");
  if (!path) return;
  FILE *f = fopen(path, "w");
  if (!f) return;
  for (unsigned i = 0; i < s_used_n; i++) fprintf(f, "%s\n", s_used[i]);
  fclose(f);
}
#endif

/* ---- the generated function prologue, shared (native/shrink_gen.py) ---------------------------------------------- */
/* The generator opens each function with the same ~30 lines (routes/gen_prologues.py: 4,891 of Star Fox's 4,931 share
 * one shape); shrink_gen.py replaces those with this, the same statements in the same order: the record of the call,
 * the tail-call return context, the host return address read from the 65816 stack (2 or 3 bytes by the host frame;
 * the open-bus latch left as it was), the entry S in the record. (The prologue's master-clock deadline test is a
 * constant false in the native recipe: native_gen_prelude.h.) */
void native_gen_prologue(CpuState *cpu, const char *name, uint32_t pc24, uint16_t *entry_s, uint8_t *hrv,
                         uint32_t *host_ret) {
  /* native/regs_local.py sets bit 31 of pc24 and the variant's M in bit 25 and X in bit 24: a compiled variant is
   * entered only with the M/X it was compiled for (call sites then call it directly; the M/X switch they replace
   * stopped the game on any other M/X, and so does this). */
  if (pc24 & 0x80000000u) {
    const uint8_t m = (uint8_t)((pc24 >> 25) & 1u), x = (uint8_t)((pc24 >> 24) & 1u);
    pc24 &= 0xFFFFFFu;
    if ((cpu->m_flag & 1) != m || (cpu->x_flag & 1) != x)
      NATIVE_STOP("%s (compiled for M%uX%u) entered with M%uX%u", name, m, x, cpu->m_flag & 1u, cpu->x_flag & 1u);
  }
#ifndef NATIVE_N64
  native_used_record(name);   /* measurement only: NATIVE_USED_LOG (pc_main.c writes the names at exit) */
#endif
  g_last_recomp_func = name;
  RecompStackPush(name);
  cpu_dbg_funcname(name);
  cpu_trace_func_entry(cpu, pc24, name);
  uint16_t es = cpu->S;
  uint8_t hv = cpu->host_return_valid;
  if (cpu_take_tailcall_return_context(&es, &hv)) cpu->host_return_valid = hv;
  uint32_t hr = 0xFFFFFFFFu;
  if (hv == 2 || hv == 3) {
    const uint8_t bus = cpu->open_bus;
    const uint16_t lo = cpu_read8(cpu, 0x00, (uint16_t)(es + 1u));
    const uint16_t hi = cpu_read8(cpu, 0x00, (uint16_t)(es + 2u));
    const uint8_t pb = (hv == 3) ? cpu_read8(cpu, 0x00, (uint16_t)(es + 3u)) : cpu->PB;
    hr = ((uint32_t)pb << 16) | (uint16_t)((((hi << 8) | lo) + 1u) & 0xFFFFu);
    cpu->open_bus = bus;
  }
  if (g_recomp_stack_top >= 1) g_cpu_entry_s[g_recomp_stack_top - 1] = es;
  *entry_s = es;
  *hrv = hv;
  *host_ret = hr;
}

/* ---- register locals (native/regs_local.py; the macros are in native_gen_prelude.h) ------------------------------ */
/* A generated function keeps A, X, Y, S, D, DB and N, Z, C, V in C locals and writes them back (NL_OUT) wherever code
 * outside it can see the CpuState. The flags go back as both representations the runtime keeps, the per-flag mirrors
 * and P's bits, exactly as every generated flag update wrote them before (P's I/D/X/M bits are kept in memory). */
void native_flags_out(CpuState *cpu, uint8 n, uint8 z, uint8 c) {   /* V: the caller has stored its mirror */
  const uint8 v = cpu->_flag_V;
  cpu->_flag_N = n;
  cpu->_flag_Z = z;
  cpu->_flag_C = c;
  cpu->P = (uint8)((cpu->P & 0x3Cu) | (n ? 0x80u : 0) | (v ? 0x40u : 0) | (z ? 0x02u : 0) | (c ? 0x01u : 0));
}
/* REP/SEP's I, D, X and M part (bits within $3C; the N/Z/C/V part is the caller's locals). The generated REP/SEP block
 * built P from the mirrors, changed the bits, and set the mirrors from P: the same for these four bits. The X/Y high
 * byte clear that followed (x=1) is the caller's, on its locals. */
static void native_p_hi(CpuState *cpu, uint8 hi) {
  cpu->P = (uint8)((cpu->P & 0xC3u) | hi);
  cpu->m_flag = (uint8)((hi >> 5) & 1u);
  cpu->x_flag = (uint8)((hi >> 4) & 1u);
  cpu->_flag_D = (uint8)((hi >> 3) & 1u);
  cpu->_flag_I = (uint8)((hi >> 2) & 1u);
}
static uint8 native_hi_from_mirrors(const CpuState *cpu) {
  return (uint8)((cpu->m_flag ? 0x20u : 0) | (cpu->x_flag ? 0x10u : 0) | (cpu->_flag_D ? 0x08u : 0) |
                 (cpu->_flag_I ? 0x04u : 0));
}
void native_rep(CpuState *cpu, uint8 bits) { native_p_hi(cpu, (uint8)(native_hi_from_mirrors(cpu) & ~bits)); }
void native_sep(CpuState *cpu, uint8 bits) { native_p_hi(cpu, (uint8)(native_hi_from_mirrors(cpu) | bits)); }
/* A read of the one I/O register whose model can end the frame inside the access ($2137, SLHV: the beam model runs the
 * frame's interrupts there on the CpuState). The caller has written its locals back (NL_OUT); the frame end checks it. */
volatile uint8 g_native_regs_out;
uint8 native_read8_synced(CpuState *cpu, uint8 bank, uint16 addr) {
  g_native_regs_out = 1;
  const uint8 v = cpu_read8(cpu, bank, addr);
  g_native_regs_out = 0;
  return v;
}
/* ADC/SBC's decimal-mode (D=1) branch, out of line: the generator's four templates (codegen.py _emit_addsub), statement
 * for statement, with the operands L and R and the carry in as arguments. Returns the result in bits 0-15, C in bit 16,
 * V in bit 17 (regs_local.py checks each block against the template before replacing it with a call). */
uint32 native_adc8_dec(int L, int R, int c) {
  int _bcd = (L & 0xf) + (R & 0xf) + c;
  if (_bcd > 0x9) _bcd = ((_bcd + 0x6) & 0xf) + 0x10;
  _bcd = (L & 0xf0) + (R & 0xf0) + _bcd;
  const uint32 v = ((L & 0x80) == (R & 0x80)) && ((R & 0x80) != (_bcd & 0x80)) ? 1 : 0;
  if (_bcd > 0x9f) _bcd += 0x60;
  const uint32 cc = (_bcd > 0xff) ? 1 : 0;
  return (uint32)(uint8)(_bcd & 0xff) | (cc << 16) | (v << 17);
}
uint32 native_adc16_dec(int L, int R, int c) {
  int _bcd = (L & 0xf) + (R & 0xf) + c;
  if (_bcd > 0x9) _bcd = ((_bcd + 0x6) & 0xf) + 0x10;
  _bcd = (L & 0xf0) + (R & 0xf0) + _bcd;
  if (_bcd > 0x9f) _bcd = ((_bcd + 0x60) & 0xff) + 0x100;
  _bcd = (L & 0xf00) + (R & 0xf00) + _bcd;
  if (_bcd > 0x9ff) _bcd = ((_bcd + 0x600) & 0xfff) + 0x1000;
  _bcd = (L & 0xf000) + (R & 0xf000) + _bcd;
  const uint32 v = ((L & 0x8000) == (R & 0x8000)) && ((R & 0x8000) != (_bcd & 0x8000)) ? 1 : 0;
  if (_bcd > 0x9fff) _bcd += 0x6000;
  const uint32 cc = (_bcd > 0xffff) ? 1 : 0;
  return (uint32)(uint16)_bcd | (cc << 16) | (v << 17);
}
uint32 native_sbc8_dec(int L, int R, int c) {
  int _bcv = (R ^ 0xff) & 0xff;
  int _bcd = (L & 0xf) + (_bcv & 0xf) + c;
  if (_bcd < 0x10) _bcd = (_bcd - 0x6) & ((_bcd - 0x6 < 0) ? 0xf : 0x1f);
  _bcd = (L & 0xf0) + (_bcv & 0xf0) + _bcd;
  const uint32 v = ((L & 0x80) == (_bcv & 0x80)) && ((_bcv & 0x80) != (_bcd & 0x80)) ? 1 : 0;
  if (_bcd < 0x100) _bcd -= 0x60;
  const uint32 cc = (_bcd > 0xff) ? 1 : 0;
  return (uint32)(uint8)(_bcd & 0xff) | (cc << 16) | (v << 17);
}
uint32 native_sbc16_dec(int L, int R, int c) {
  int _bcv = (R ^ 0xffff) & 0xffff;
  int _bcd = (L & 0xf) + (_bcv & 0xf) + c;
  if (_bcd < 0x10) _bcd = (_bcd - 0x6) & ((_bcd - 0x6 < 0) ? 0xf : 0x1f);
  _bcd = (L & 0xf0) + (_bcv & 0xf0) + _bcd;
  if (_bcd < 0x100) _bcd = (_bcd - 0x60) & ((_bcd - 0x60 < 0) ? 0xff : 0x1ff);
  _bcd = (L & 0xf00) + (_bcv & 0xf00) + _bcd;
  if (_bcd < 0x1000) _bcd = (_bcd - 0x600) & ((_bcd - 0x600 < 0) ? 0xfff : 0x1fff);
  _bcd = (L & 0xf000) + (_bcv & 0xf000) + _bcd;
  const uint32 v = ((L & 0x8000) == (_bcv & 0x8000)) && ((_bcv & 0x8000) != (_bcd & 0x8000)) ? 1 : 0;
  if (_bcd < 0x10000) _bcd -= 0x6000;
  const uint32 cc = (_bcd > 0xffff) ? 1 : 0;
  return (uint32)(uint16)_bcd | (cc << 16) | (v << 17);
}
/* The prologue and the RTS/RTL block with their three values in one NativeFrame (native_genabi.h): the same
 * functions. */
void native_gen_prologue_f(CpuState *cpu, const char *name, uint32 pc24, NativeFrame *f) {
  uint16_t es; uint8_t hv; uint32_t hr;
  native_gen_prologue(cpu, name, pc24, &es, &hv, &hr);
  f->entry_s = es;
  f->hrv = hv;
  f->host_ret = hr;
}
RecompReturn native_gen_ret_f(CpuState *cpu, uint32 site_frame, const NativeFrame *f) {
  return native_gen_ret(cpu, site_frame & 0xFFFFFFu, f->entry_s, f->hrv, f->host_ret, (int)(site_frame >> 24));
}
/* A call's return address, byte by byte as the generated JSR/JSL block pushed it: (PB,) high, low; S after each. */
uint16 native_push2(CpuState *cpu, uint16 s, uint32 v) {
  cpu_write8(cpu, 0x00, s, (uint8)(v >> 8)); s = (uint16)(s - 1);
  cpu_write8(cpu, 0x00, s, (uint8)v); s = (uint16)(s - 1);
  return s;
}
uint16 native_push3(CpuState *cpu, uint16 s, uint32 v) {
  cpu_write8(cpu, 0x00, s, (uint8)(v >> 16)); s = (uint16)(s - 1);
  cpu_write8(cpu, 0x00, s, (uint8)(v >> 8)); s = (uint16)(s - 1);
  cpu_write8(cpu, 0x00, s, (uint8)v); s = (uint16)(s - 1);
  return s;
}
RecompReturn native_tail(CpuState *cpu, NativeGenFn fn, const NativeFrame *f) {
  cpu->host_return_valid = f->hrv;
  cpu_tailcall_inherit_return_context(f->entry_s, f->hrv);
  const RecompReturn r = fn(cpu);
  RecompStackPop();
  return r;
}
/* a void alias's report of a non-local return that leaked past it, as the generator wrote it */
void native_alias_leak(int r, const char *name) {
  fprintf(stderr, "[recomp] non-local-return SKIP_%d leaked past void alias %s\n", r, name);
  abort();
}
