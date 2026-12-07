/* sf_sched.c -- Standard SNES main-loop + HV-IRQ / NMI coroutine scheduler for Star Fox.
 *
 * Unlike ZAMN, Star Fox has no cooperative user thread scheduler: the main thread runs
 * from RESET ($00:FFFC -> $1F:BDB1) and waits for frame interrupts via WAI. Star Fox
 * uses HV-IRQ ($00:FFEE -> WRAM $00:010C JML $1F:DCB9 -> $7E:3193) during gameplay and
 * NMI ($00:FFEA -> WRAM $00:0108 JML $1F:DCE2) during boot/menus. */
#include <stdlib.h>
#include <string.h>
#include "native.h"
#include "native_coro.h"

#ifndef CORO_STACK
#define CORO_STACK 65536u
#endif

extern bool native_hw_irq_enabled(void);

uint32_t g_native_frame;
uint32_t g_native_rti_pc24;
uintptr_t g_coro_top;
uint32_t g_coro_stack_hw, g_coro_live, g_coro_peak;

static void *s_host;
static void *s_main;
static NativeFrameRecord *s_main_rec;
static uint32_t s_wait_resume;
static bool s_waiting;

static void main_entry(void *arg) {
  (void)arg;
  CpuState *c = &g_cpu;
  uint32_t reset = cpu_read16(c, 0x00, 0xFFFC);
  if (cpu_read8(c, 0x00, (uint16_t)reset) == 0x5Cu) { /* follow JML trampoline ($00:FF96 -> $1F:BDB1) */
    uint16_t a = (uint16_t)reset;
    reset = (uint32_t)cpu_read8(c, 0x00, (uint16_t)(a + 1)) |
            ((uint32_t)cpu_read8(c, 0x00, (uint16_t)(a + 2)) << 8) |
            ((uint32_t)cpu_read8(c, 0x00, (uint16_t)(a + 3)) << 16);
  }
  c->emulation = 1;
  c->m_flag = 1;
  c->x_flag = 1;
  c->P = 0x34;
  c->S = 0x01FF;
  c->PB = (uint8)(reset >> 16);
  c->DB = 0x00;
  c->D = 0x0000;
  /* Execute leading SEI; CLC; XCE (78 18 FB) if present so AOT entry begins in native mode ($1F:BDB4). */
  if (cpu_read8(c, c->PB, (uint16_t)reset) == 0x78u &&
      cpu_read8(c, c->PB, (uint16_t)(reset + 1)) == 0x18u &&
      cpu_read8(c, c->PB, (uint16_t)(reset + 2)) == 0xFBu) {
    c->emulation = 0;
    c->P = 0x34; /* I=1, M=1, X=1, C=0 */
    reset += 3u;
  }
  cpu_p_to_mirrors(c);
  native_dispatch(c, reset, "RESET vector");
  NATIVE_STOP("Star Fox main thread returned from RESET");
}

void native_sched_init(void) {
  s_host = native_fiber_main();
  s_main_rec = native_frame_record_new();
  s_main = native_fiber_new(CORO_STACK, main_entry, NULL);
  s_waiting = false;
  s_wait_resume = 0;
  g_native_frame = 0;
}

/* Called by generated code at WAI (wai_continues recipe). Yields back to the host frame loop. */
void cpu_wait_for_interrupt(CpuState *cpu, uint32_t resume_pc24) {
  (void)cpu;
  s_wait_resume = resume_pc24 & 0xFFFFFFu;
  s_waiting = true;
  native_frame_record_save(s_main_rec);
  native_fiber_switch(s_host);
  native_frame_record_load(s_main_rec);
  s_waiting = false;
}

/* The beam model's frame end (sf_hw.c SLHV: the latched line passed 261): the frame passes for the main thread here,
 * taking whichever of the frame's interrupts are enabled -- none at all is normal (boot code waits on the beam with
 * $4200 = 0). The resume address only pairs an interrupt's RTI. */
static bool s_wait_beam;
void native_beam_frame_end(uint32_t resume_pc24) {
  /* The frame's interrupts run here, inside the $2137 read, on the CpuState: the generated code keeps its registers in
   * locals (native/regs_local.py) and writes them back around every $2137 read it can name (native_read8_synced). A
   * frame end from any other read would run the handlers on stale registers: stop instead. */
  extern volatile uint8 g_native_regs_out;
  if (!g_native_regs_out) NATIVE_STOP("beam frame end from a $2137 read that did not write the registers back");
  s_wait_beam = true;
  cpu_wait_for_interrupt(&g_cpu, resume_pc24);
  s_wait_beam = false;
}

bool native_run_until_wait(void) {
  native_watchdog_frame_reset();
  if (!s_waiting) {
    native_fiber_switch(s_main);
  }
  return s_waiting;
}

/* Follow a 65816 WRAM JML trampoline ($5C lo hi bank) or RTI ($40) if vector points into WRAM < $2000. */
static bool resolve_vec_target(uint16_t vec, uint32_t *out_pc24) {
  if (vec < 0x2000u) {
    /* Star Fox copies its position-independent IRQ handler ($1F:DCB3) into WRAM $010C so it can run while GSU holds ROM. */
    if (vec == 0x010Cu && g_ram[0x010C] == 0xEAu && g_ram[0x010D] == 0xC2u && g_ram[0x010E] == 0x30u) {
      *out_pc24 = 0x1FFE2Au;   /* Rev 2: $1F:FE29 NOP; $1F:FE2A REP #$30 */
      return true;
    }
    while (vec < 0x1FFCu && g_ram[vec] == 0xEAu) vec++; /* skip leading NOPs */
    uint8_t op = g_ram[vec];
    if (op == 0x40u) return false;  /* bare RTI: nothing to run */
    if (op == 0x5Cu) {              /* JML $bb:aaaa */
      *out_pc24 = (uint32_t)g_ram[vec + 1] | ((uint32_t)g_ram[vec + 2] << 8) | ((uint32_t)g_ram[vec + 3] << 16);
      return true;
    }
    NATIVE_STOP("interrupt vector $%04X points to WRAM opcode $%02X (expected JML $5C or RTI $40)", vec, op);
  }
  *out_pc24 = vec;
  return true;
}

static void fire_interrupt(CpuState *c, uint16_t vec_addr, uint32_t resume, const char *label) {
  uint16_t vec = cpu_read16(c, 0x00, vec_addr);
  uint32_t target = 0;
  if (!resolve_vec_target(vec, &target)) return;
  cpu_push_interrupt_frame_at(c, resume);
  /* If handler starts with REP #$30 (C2 30) and has no direct body for current M/X, execute REP #$30 into M0X0 entry. */
  if (!native_compiled_entry(c, target) &&
      cpu_read8(c, (uint8)(target >> 16), (uint16_t)target) == 0xC2u &&
      cpu_read8(c, (uint8)(target >> 16), (uint16_t)(target + 1)) == 0x30u) {
    cpu_mirrors_to_p(c);
    c->P &= (uint8)~0x30u;
    cpu_p_to_mirrors(c);
    target += 2u;
  }
  g_native_rti_pc24 = 0xFFFFFFFFu;
  cpu_interrupt_context_enter();
  RecompReturn r = native_dispatch(c, target, label);
  cpu_interrupt_context_leave();
  if (r != RECOMP_RETURN_NORMAL) NATIVE_STOP("%s returned SKIP_%d", label, (int)r);
  if (g_native_rti_pc24 != resume)
    NATIVE_STOP("%s returned to $%06X, not interrupted $%06X", label, (unsigned)g_native_rti_pc24, (unsigned)resume);
  c->PB = (uint8)(resume >> 16);
}

void native_take_nmi(void) {
  CpuState *c = &g_cpu;
  if (!s_waiting) NATIVE_STOP("native_take_nmi while main thread not waiting at WAI");
  uint32_t resume = s_wait_resume;
  if (c->emulation) NATIVE_STOP("interrupt in emulation mode (WAI at $%06X)", (unsigned)(resume - 1));
  cpu_mirrors_to_p(c);
  bool irq_masked = (c->P & 0x04u) != 0;
  bool ran = false;
  if (native_hw_irq_enabled() && !irq_masked) {
    fire_interrupt(c, 0xFFEE, resume, "IRQ vector");
    ran = true;
  }
  if (native_hw_nmi_enabled()) {
    fire_interrupt(c, 0xFFEA, resume, "NMI vector");
    ran = true;
  }
  if (!ran) {
    if (native_hw_irq_enabled()) {
      /* WAI wakes on IRQ even with I=1, continuing at resume without jumping to IRQ vector. */
    } else {
      if (!s_wait_beam) NATIVE_STOP("WAI at $%06X with both NMI and IRQ disabled ($4200)", (unsigned)(resume - 1));
    }
  }
  g_native_frame++;
  s_waiting = false;
}
