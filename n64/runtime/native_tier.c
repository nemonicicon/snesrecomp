/* native_tier.c -- what the generated code asks of snesrecomp's interpreter tier, answered natively.
 *
 * snesrecomp's interp_tier_* run guest bytes in its interpreter when no compiled body exists for a PC and the live
 * M/X. The native port has no interpreter: each entry point looks up the compiled body and calls it under the same
 * stack contract, or STOPs naming the PC, M/X and the site -- a coverage gap to close with a root or a cfg directive
 * and a regeneration, never something to execute another way. The interp_bridge_* queries describe the interpreter's
 * scheduler bounce; natively there is none, and the compiled RTI is always a host-delivered interrupt's boundary.
 */
#include "native.h"
#include "program_module.h"

/* ---- compiled entry lookup -------------------------------------------------------------------------------------- */
static const DispatchEntry *find_row(uint32_t pc24) {
  unsigned lo = 0, hi = g_dispatch_table_count;
  while (lo < hi) {
    unsigned mid = lo + (hi - lo) / 2;
    uint32_t mid_pc = g_dispatch_table[mid].pc24;
    if (mid_pc == pc24) return &g_dispatch_table[mid];
    if (mid_pc < pc24) lo = mid + 1; else hi = mid;
  }
  return NULL;
}

/* LoROM: banks $00-$3F and $80-$BF show the same ROM at $8000-$FFFF. */
static int has_rom_mirror(uint32_t pc24) {
  unsigned bank = pc24 >> 16;
  return (bank < 0x40 || (bank >= 0x80 && bank < 0xC0)) && (pc24 & 0xFFFF) >= 0x8000;
}

CompiledFn native_compiled_entry(CpuState *cpu, uint32_t pc24) {
  pc24 &= 0xFFFFFFu;
  const unsigned mx = ((cpu->m_flag & 1u) << 1) | (cpu->x_flag & 1u);
  const DispatchEntry *row = find_row(pc24);
  if (row && row->variant[mx]) return row->variant[mx];
  if (has_rom_mirror(pc24)) {
    row = find_row(pc24 ^ 0x800000u);
    if (row && row->variant[mx]) return row->variant[mx];
  }
  return NULL;
}

static void stop_missing(CpuState *cpu, uint32_t pc24, uint32_t site24, const char *why) {
  NATIVE_STOP("no compiled body for $%06X M%uX%u (%s; site $%06X; in %s; S=$%04X)", (unsigned)(pc24 & 0xFFFFFF),
              cpu->m_flag & 1u, cpu->x_flag & 1u, why, (unsigned)(site24 & 0xFFFFFF),
              g_last_recomp_func ? g_last_recomp_func : "?", (unsigned)cpu->S);
}

RecompReturn native_dispatch(CpuState *cpu, uint32_t pc24, const char *why) {
  CompiledFn fn = native_compiled_entry(cpu, pc24);
  if (!fn) stop_missing(cpu, pc24, pc24, why);
  cpu->host_return_valid = 0;       /* dispatch ABI: no paired host caller */
  cpu->PB = (uint8)(pc24 >> 16);
  return fn(cpu);
}

/* ---- interp_tier_* ---------------------------------------------------------------------------------------------- */
/* Run the routine at target sharing the caller's stack (an absolute-indirect default entry). */
RecompReturn interp_tier_dispatch(CpuState *cpu, uint32_t target_pc24) {
  (void)native_dispatch(cpu, target_pc24, "interp_tier_dispatch");
  return RECOMP_RETURN_NORMAL;
}

/* A tail transfer (JMP/JML) the static pass could not bind: the generated caller has already popped its own frame;
 * the target inherits the caller's entry S and return contract, exactly as a compiled tail call does. */
RecompReturn interp_tier_dispatch_tail(CpuState *cpu, uint32_t target_pc24, uint32_t site_pc24, uint16_t entry_s,
                                       uint8_t hrv) {
  CompiledFn fn = native_compiled_entry(cpu, target_pc24);
  if (!fn) stop_missing(cpu, target_pc24, site_pc24, "tail transfer");
  cpu->PB = (uint8)(target_pc24 >> 16);
  cpu->host_return_valid = hrv;
  cpu_tailcall_inherit_return_context(entry_s, hrv);
  return fn(cpu);
}

RecompReturn interp_tier_dispatch_balanced(CpuState *cpu, uint32_t target_pc24, uint32_t site_pc24, uint16_t entry_s,
                                           uint8_t hrv, bool from_indirect) {
  (void)from_indirect;
  return interp_tier_dispatch_tail(cpu, target_pc24, site_pc24, entry_s, hrv);
}

/* A known function boundary with no body for the live M/X (cpu_dispatch_pc_from's miss): an analysis gap. */
RecompReturn interp_tier_dispatch_popped_return(CpuState *cpu, uint32_t target_pc24, uint32_t site_pc24,
                                                uint16_t miss_restore_s) {
  (void)miss_restore_s;
  stop_missing(cpu, target_pc24, site_pc24, "known entry, no body for these widths");
  return RECOMP_RETURN_NORMAL;
}

/* A compiled body rewrote and popped its return frame (inline arguments): continue at the rewritten PC. */
RecompReturn interp_tier_dispatch_rewritten_return(CpuState *cpu, uint32_t target_pc24, uint32_t site_pc24) {
  stop_missing(cpu, target_pc24, site_pc24, "rewritten return continuation");
  return RECOMP_RETURN_NORMAL;
}

/* A runtime-pointer JSR (abs,X) whose target has no body for the live M/X; the JSR frame is already pushed. */
RecompReturn interp_tier_run_call_frame(CpuState *cpu, uint32_t target_pc24, uint32_t source_pc24, uint8_t frame_size,
                                        uint32_t *return_pc24) {
  (void)frame_size; (void)return_pc24;
  stop_missing(cpu, target_pc24, source_pc24, "pointer call");
  return RECOMP_RETURN_NORMAL;
}

RecompReturn interp_tier_run_call(CpuState *cpu, uint32_t target_pc24, uint32_t source_pc24) {
  return interp_tier_run_call_frame(cpu, target_pc24, source_pc24, 2, NULL);
}

/* ---- interp_bridge_*: there is no interpreter scheduler to bounce to ------------------------------------------ */
int interp_bridge_in_lle_scheduler(void) { return 0; }
int interp_bridge_lle_master_deadline_reached(const CpuState *cpu) { (void)cpu; return 0; }
int interp_bridge_lle_unwind_pending(void) { return 0; }
int interp_bridge_has_direct_paired_bounce(void) { return 0; }
int interp_bridge_return_targets_owner(uint16 ret_s, uint16 post_s) { (void)ret_s; (void)post_s; return 0; }

RecompReturn interp_bridge_lle_yield_unwind(CpuState *cpu, uint32 resume_pc24) {
  NATIVE_STOP("scheduler unwind requested at $%06X in %s: the native runtime has no interpreter scheduler",
              (unsigned)(resume_pc24 & 0xFFFFFF), g_last_recomp_func ? g_last_recomp_func : "?");
  (void)cpu;
  return RECOMP_RETURN_NORMAL;
}

/* The compiled RTI of an interrupt handler: the native host delivers every interrupt (native_take_nmi), so the RTI
 * is that call's boundary. */
RecompReturn interp_bridge_aot_rti(CpuState *cpu, uint32 popped_pc24) {
  extern uint32_t g_native_rti_pc24;
  g_native_rti_pc24 = popped_pc24 & 0xFFFFFFu;   /* native_take_nmi checks it is the interrupted PC */
  cpu->PB = (uint8)(popped_pc24 >> 16);
  return RECOMP_RETURN_NORMAL;
}

/* A goto the generator could not resolve (its target is outside the function's bank import range): reaching it means
 * the analysis decoded something it never proved; there is no interpreter to take over. */
RecompReturn cpu_unresolved_abandon_balanced(CpuState *cpu, uint32 site_pc24, uint16 entry_s, uint8 hrv) {
  (void)hrv;
  NATIVE_STOP("unresolved goto at $%06X (in %s; entry S=$%04X, S=$%04X)", (unsigned)(site_pc24 & 0xFFFFFF),
              g_last_recomp_func ? g_last_recomp_func : "?", (unsigned)entry_s, (unsigned)cpu->S);
}

/* ---- hooks and counters cpu_state.c references ------------------------------------------------------------------ */
void debug_on_wram_write_byte(uint32_t addr, uint8_t old_val, uint8_t new_val) { (void)addr; (void)old_val; (void)new_val; }
void debug_on_wram_write_word(uint32_t addr, uint16_t old_val, uint16_t new_val) { (void)addr; (void)old_val; (void)new_val; }
uint32_t g_interp816_cur_pc;
uint32_t g_interp_wlog_pc24;
uint64_t g_main_cpu_cycles_estimate;
uint64_t g_apu_pace_cycles_estimate;

/* The generated module registers itself at start-up; the native runtime reads g_dispatch_table directly and checks the
 * ROM itself (pc_main.c), so the registry has nothing to keep. */
int snes_program_module_register(const SnesProgramModule *module) { (void)module; return 0; }
