/* native_sched.c -- ZAMN's thread scheduler, vblank job queues and frame boundary as native code.
 *
 * ZAMN runs its game as up to 24 cooperative threads (slot table at $1180/$11B0/$1300/$1330, current slot in $08, live
 * count in $06). A thread gives up the CPU with JSL $80:8353 (thread_yield): it pushes B, P, D, marks its slot waiting
 * (A | $8000), saves S, and the scan that follows ($836A) picks the next ready slot and resumes it with TCS / PLD / PLP /
 * PLB / RTL. When the scan passes the last slot it stops at WAI ($8371) for the NMI, counts the frame ($20/$22), resets
 * S to $125F, runs the housekeeping (JSL $80:BD1F) and the wait-counter tick (JSR $8398), and scans again from slot 0.
 *
 * Natively every SNES thread is a coroutine with its own host stack (native_coro.h), so a thread that yields deep inside
 * compiled calls simply sleeps there. The scan, the WAI, the NMI and the frame count run in the host fiber. Each routine
 * below does exactly what the ROM routine does to WRAM, the stack and the registers -- the bytes the hardware would leave
 * on the SNES stack included -- and STOPs where the ROM code would need something this file does not do.
 *
 * The routines replaced (recomp_native/bank00.cfg, hle_func):
 *   $80:8353 thread_yield   -> HleZamnThreadYield         $80:833E thread_exit  -> HleZamnThreadExit
 *   $80:8371 scheduler WAI  -> HleZamnSchedulerEnter (the reset code's JMP $8371 once the first thread exists)
 *   $80:83E0 / $80:843D vblank job queues A / B -> HleZamnVblQueueA / B (JSR; each job is entered by an RTL)
 *   $80:8480 thread handler call -> HleZamnCallThreadHandler (JSL; the handler is entered by an RTL)
 *   $80:8401 / $845E / $84A5, the RTL landing points of those calls -> HleZamnVblJobReturn (a paired return never
 *   gets there; reaching one means a job returned some other way, which STOPs)
 * and every WAI elsewhere in the game calls cpu_wait_for_interrupt (the wai_continues recipe).
 */
#include <stdlib.h>
#include <string.h>
#include "native.h"
#include "native_coro.h"

uint32_t g_native_frame;
uint32_t g_native_rti_pc24;      /* native_tier.c: the PB:PC the last compiled RTI popped */

/* ---- registers, flags and the SNES stack, as the 65816 changes them ----------------------------------------------- */
static inline void sync_p(CpuState *c) { cpu_mirrors_to_p(c); }
static inline void nz8(CpuState *c, uint8_t v) { c->_flag_N = (uint8)(v >> 7); c->_flag_Z = (uint8)(v == 0); sync_p(c); }
static inline void nz16(CpuState *c, uint16_t v) { c->_flag_N = (uint8)(v >> 15); c->_flag_Z = (uint8)(v == 0); sync_p(c); }
static inline void cmp16(CpuState *c, uint16_t a, uint16_t b) {
  uint16_t r = (uint16_t)(a - b);
  c->_flag_C = (uint8)(a >= b); c->_flag_Z = (uint8)(r == 0); c->_flag_N = (uint8)(r >> 15); sync_p(c);
}
static inline void rep(CpuState *c, uint8_t bits) { sync_p(c); c->P = (uint8)(c->P & ~bits); cpu_p_to_mirrors(c); }
static inline void sep(CpuState *c, uint8_t bits) { sync_p(c); c->P = (uint8)(c->P | bits); cpu_p_to_mirrors(c); }

static inline void push8(CpuState *c, uint8_t v) { cpu_write8(c, 0x00, c->S, v); c->S = (uint16)(c->S - 1); }
static inline void push16(CpuState *c, uint16_t v) { push8(c, (uint8_t)(v >> 8)); push8(c, (uint8_t)v); }
static inline uint8_t pull8(CpuState *c) { c->S = (uint16)(c->S + 1); return cpu_read8(c, 0x00, c->S); }
static inline uint16_t pull16(CpuState *c) { uint8_t lo = pull8(c); uint8_t hi = pull8(c); return (uint16_t)(lo | (hi << 8)); }
static inline uint16_t dp_read16(CpuState *c, uint8_t off) { return cpu_read16(c, 0x00, (uint16)(c->D + off)); }
static inline void dp_write16(CpuState *c, uint8_t off, uint16_t v) { cpu_write16(c, 0x00, (uint16)(c->D + off), v); }
/* Pull an RTL frame: PB:PC+1. */
static uint32_t pull_rtl(CpuState *c) {
  uint8_t pcl = pull8(c), pch = pull8(c), pb = pull8(c);
  return ((uint32_t)pb << 16) | (uint16_t)(((pch << 8) | pcl) + 1);
}

static void need_16(CpuState *c, const char *where) {
  if (c->m_flag || c->x_flag)
    NATIVE_STOP("%s needs 16-bit A and X (the ROM code there is assembled for them); found M%uX%u (in %s)", where,
                c->m_flag & 1u, c->x_flag & 1u, g_last_recomp_func ? g_last_recomp_func : "?");
}

/* ---- coroutines ------------------------------------------------------------------------------------------------- */
enum { CO_HOST, CO_BOOT, CO_THREAD };
#define NATIVE_SLOTS 24                   /* $1180,X with X = 0, 2, .. $2E */
#ifndef CORO_STACK
#define CORO_STACK (1u << 20)                /* PC; the N64 build sets its own (Makefile.n64) */
#endif

typedef struct Coro {
  void *fiber;
  uintptr_t top;                         /* its stack top, as its entry saw it (native_stack_probe) */
  NativeFrameRecord *rec;
  int kind;
  int slot;                              /* slot index (X / 2) it is registered under, or -1 */
  bool dead, parked;
  uint16_t parked_s;                     /* the S thread_yield stored in $11B0,X */
  uint8_t parked_frame[3];               /* the RTL frame above the parked B, P, D: PCL, PCH, PB */
  uint32_t start_pc24;
} Coro;

static Coro s_host;
static Coro *s_running = &s_host;
static Coro *s_slot_coro[NATIVE_SLOTS];
static Coro *s_dead;                      /* a finished coroutine, freed by the host once it is off its stack */

static void coro_entry(void *arg);

uintptr_t g_coro_top;
uint32_t g_coro_stack_hw, g_coro_live, g_coro_peak;

static Coro *coro_new(int kind, uint32_t start_pc24) {
  Coro *co = (Coro *)calloc(1, sizeof *co);
  if (!co) NATIVE_STOP("out of memory for a coroutine");
  if (++g_coro_live > g_coro_peak) g_coro_peak = g_coro_live;
  co->kind = kind;
  co->slot = -1;
  co->start_pc24 = start_pc24;
  co->rec = native_frame_record_new();
  co->fiber = native_fiber_new(CORO_STACK, coro_entry, co);
  return co;
}

static void coro_free(Coro *co) {
  if (!co || co == &s_host) return;
  if (co == s_running) NATIVE_STOP("a coroutine tried to free itself");
  if (co->slot >= 0 && s_slot_coro[co->slot] == co) s_slot_coro[co->slot] = NULL;
  native_fiber_free(co->fiber);
  native_frame_record_free(co->rec);
  free(co);
  g_coro_live--;
}

/* The compiled-call record belongs to the coroutine whose stack holds those frames: swap it with the stack. */
static void coro_switch(Coro *to) {
  Coro *from = s_running;
  native_frame_record_save(from->rec);
  native_frame_record_load(to->rec);
  s_running = to;
  g_coro_top = to->top;
  native_fiber_switch(to->fiber);
}

static void unregister(Coro *co) {
  if (co->slot >= 0 && s_slot_coro[co->slot] == co) s_slot_coro[co->slot] = NULL;
  co->slot = -1;
}

/* ---- the host's view: what the game is doing between switches --------------------------------------------------- */
enum { EV_NONE, EV_YIELD, EV_EXIT, EV_WAI, EV_SCHED };
enum { ST_RUN, ST_SCAN_INX, ST_SCHED_WAIT, ST_CORO_WAIT, ST_SCHED_AFTER_NMI, ST_CORO_AFTER_NMI };
static int s_event, s_state;
static Coro *s_next;                       /* ST_RUN: the coroutine to run */
static Coro *s_wait_coro;                  /* ST_CORO_WAIT: the coroutine stopped at a WAI, and where it goes on */
static uint32_t s_wait_resume;

#ifdef NATIVE_TRACE_SWITCH
static int s_trace_left = 40;
#define TRACE_SWITCH(...) do { if (s_trace_left > 0) { s_trace_left--; fprintf(stderr, __VA_ARGS__); } } while (0)
#else
#define TRACE_SWITCH(...) do { } while (0)
#endif

static void coro_entry(void *arg) {
  Coro *co = (Coro *)arg;
  co->top = g_coro_top = (uintptr_t)__builtin_frame_address(0);
  TRACE_SWITCH("coro_entry kind=%d pc=$%06X\n", co->kind, (unsigned)co->start_pc24);
  CpuState *c = &g_cpu;
  RecompReturn r = native_dispatch(c, co->start_pc24, co->kind == CO_BOOT ? "reset vector" : "thread start");
  NATIVE_STOP("%s at $%06X returned to the native host (%d) instead of ending in the scheduler",
              co->kind == CO_BOOT ? "the reset code" : "a thread body", (unsigned)co->start_pc24, (int)r);
}

/* ---- thread_yield ($80:8353), thread_exit ($00:833E), the scheduler's WAI ($80:8371) ---------------------------- */
static void park(Coro *self, uint16_t x) {
  if (x >= 2 * NATIVE_SLOTS || (x & 1))
    NATIVE_STOP("thread_yield with current slot $08 = $%04X, outside the slot table", x);
  int i = x >> 1;
  if (s_slot_coro[i] && s_slot_coro[i] != self) coro_free(s_slot_coro[i]);   /* the slot's earlier occupant is gone */
  unregister(self);
  s_slot_coro[i] = self;
  self->slot = i;
  self->parked = true;
  self->parked_s = g_cpu.S;
  for (int k = 0; k < 3; k++) self->parked_frame[k] = cpu_read8(&g_cpu, 0x00, (uint16)(g_cpu.S + 5 + k));
}

RecompReturn HleZamnThreadYield(CpuState *c) {
  Coro *self = s_running;
  if (self == &s_host) NATIVE_STOP("thread_yield called from the host (in %s)", g_last_recomp_func);
  if (c->host_return_valid != 3)
    NATIVE_STOP("thread_yield entered with return contract %u, not by a JSL (in %s)", c->host_return_valid,
                g_last_recomp_func);
  /* PHB; PHP; REP #$30; PHD; PEA $0000; PLD; PHK; PLB */
  push8(c, c->DB);
  sync_p(c); push8(c, c->P);
  rep(c, 0x30);
  push16(c, c->D);
  push16(c, 0x0000);
  c->D = pull16(c); nz16(c, c->D);
  push8(c, c->PB);
  c->DB = pull8(c); nz8(c, c->DB);
  /* LDX $08; ORA #$8000; STA $1180,X; TSC; STA $11B0,X */
  c->X = dp_read16(c, 0x08); nz16(c, c->X);
  c->A = (uint16)(c->A | 0x8000); nz16(c, c->A);
  cpu_write16(c, c->DB, (uint16)(0x1180 + c->X), c->A);
  c->A = c->S; nz16(c, c->A);
  cpu_write16(c, c->DB, (uint16)(0x11B0 + c->X), c->A);
  park(self, c->X);
  s_event = EV_YIELD;
  coro_switch(&s_host);
  /* Picked again: the host ran $838E-$8397 (STX $08, LDA $11B0,X, TCS, PLD, PLP, PLB, RTL) for this slot, which popped
   * this call's frame. The JSL site restores PB. */
  self->parked = false;
  return RECOMP_RETURN_NORMAL;
}

RecompReturn HleZamnThreadExit(CpuState *c) {
  Coro *self = s_running;
  if (self == &s_host) NATIVE_STOP("thread_exit called from the host (in %s)", g_last_recomp_func);
  need_16(c, "thread_exit ($00:833E)");
  /* PHK; PLB; LDA #$0000; TCD; LDX $08; STA $1180,X; STA $1300,X; STA $1330,X; DEC $06; BRA $836A */
  push8(c, c->PB);
  c->DB = pull8(c); nz8(c, c->DB);
  c->A = 0; nz16(c, 0);
  c->D = c->A; nz16(c, c->D);
  c->X = dp_read16(c, 0x08); nz16(c, c->X);
  cpu_write16(c, c->DB, (uint16)(0x1180 + c->X), c->A);
  cpu_write16(c, c->DB, (uint16)(0x1300 + c->X), c->A);
  cpu_write16(c, c->DB, (uint16)(0x1330 + c->X), c->A);
  uint16_t n = (uint16_t)(dp_read16(c, 0x06) - 1);
  dp_write16(c, 0x06, n); nz16(c, n);
  unregister(self);
  self->dead = true;
  s_dead = self;
  s_event = EV_EXIT;
  coro_switch(&s_host);
  NATIVE_STOP("a finished thread was switched to");
}

RecompReturn HleZamnSchedulerEnter(CpuState *c) {
  Coro *self = s_running;
  (void)c;
  if (self == &s_host) NATIVE_STOP("the scheduler's WAI ($8371) reached from the host (in %s)", g_last_recomp_func);
  /* The rest of this context's code is the scheduler: its WAI is the next instruction. */
  unregister(self);
  self->dead = true;
  s_dead = self;
  s_event = EV_SCHED;
  coro_switch(&s_host);
  NATIVE_STOP("a context that entered the scheduler was switched to");
}

/* A WAI anywhere else: this coroutine sleeps until the host has taken the NMI, then goes on after the WAI. */
void cpu_wait_for_interrupt(CpuState *c, uint32 resume_pc24) {
  (void)c;
  Coro *self = s_running;
  if (self == &s_host)
    NATIVE_STOP("WAI at $%06X inside code the host runs (%s): the host cannot wait", (unsigned)(resume_pc24 - 1),
                g_last_recomp_func);
  s_wait_coro = self;
  s_wait_resume = resume_pc24 & 0xFFFFFFu;
  s_event = EV_WAI;
  coro_switch(&s_host);
}

/* ---- host calls into compiled code ------------------------------------------------------------------------------ */
/* JSL (frame 3) or JSR (frame 2) from the host: push the hardware frame (return - 1), call the body paired. */
static void host_call(CpuState *c, uint32_t target24, int frame, uint16_t ret_m1, const char *what) {
  uint16_t s_before = c->S;
  if (frame == 3) push8(c, c->PB);
  push16(c, ret_m1);
  CompiledFn fn = native_compiled_entry(c, target24);
  if (!fn)
    NATIVE_STOP("no compiled body for %s $%06X M%uX%u", what, (unsigned)target24, c->m_flag & 1u, c->x_flag & 1u);
  uint8_t saved_pb = c->PB;
  c->host_return_valid = (uint8)frame;
  c->PB = (uint8)(target24 >> 16);
  RecompReturn r = fn(c);
  if (r != RECOMP_RETURN_NORMAL) NATIVE_STOP("%s $%06X returned SKIP_%d to the native host", what, (unsigned)target24, (int)r);
  if (c->S != s_before)
    NATIVE_STOP("%s $%06X returned with S=$%04X, not $%04X", what, (unsigned)target24, (unsigned)c->S, (unsigned)s_before);
  c->PB = saved_pb;
}

/* A job or handler entered by an RTL whose return frame the caller pushed: the same paired JSL contract. */
static void rtl_call(CpuState *c, uint32_t target24, uint8_t return_pb, const char *what) {
  uint16_t s_after = (uint16_t)(c->S + 3);
  CompiledFn fn = native_compiled_entry(c, target24);
  if (!fn)
    NATIVE_STOP("no compiled body for %s $%06X M%uX%u", what, (unsigned)target24, c->m_flag & 1u, c->x_flag & 1u);
  c->host_return_valid = 3;
  c->PB = (uint8)(target24 >> 16);
  RecompReturn r = fn(c);
  if (r != RECOMP_RETURN_NORMAL) NATIVE_STOP("%s $%06X returned SKIP_%d", what, (unsigned)target24, (int)r);
  if (c->S != s_after)
    NATIVE_STOP("%s $%06X returned with S=$%04X, not $%04X", what, (unsigned)target24, (unsigned)c->S, (unsigned)s_after);
  c->PB = return_pb;
}

/* ---- the scan ($836A-$8397) and the frame boundary ($8371-$8383) ----------------------------------------------- */
static void sched_resume(CpuState *c) {
  uint16_t x = c->X;
  if (x >= 2 * NATIVE_SLOTS) NATIVE_STOP("the scan picked slot X=$%04X, outside the table", x);
  /* STX $08; LDA $11B0,X */
  dp_write16(c, 0x08, x);
  uint16_t s = cpu_read16(c, c->DB, (uint16)(0x11B0 + x));
  c->A = s; nz16(c, s);
  Coro *co = s_slot_coro[x >> 1];
  bool same = co && co->parked && co->parked_s == s;
  for (int k = 0; same && k < 3; k++)
    if (cpu_read8(c, 0x00, (uint16)(s + 5 + k)) != co->parked_frame[k]) same = false;
  /* TCS; PLD; PLP; PLB; RTL */
  c->S = s;
  c->D = pull16(c); nz16(c, c->D);
  c->P = pull8(c); cpu_p_to_mirrors(c);
  c->DB = pull8(c); nz8(c, c->DB);
  uint32_t pc24 = pull_rtl(c);
  c->PB = (uint8)(pc24 >> 16);
  if (!same) {
    /* A thread the game built (spawn writes the first frame) or rebuilt in this slot: a new coroutine at its PC. */
    if (co) coro_free(co);
    co = coro_new(CO_THREAD, pc24);
    co->slot = x >> 1;
    s_slot_coro[x >> 1] = co;
  }
  s_next = co;
  s_state = ST_RUN;
}

static void sched_scan(CpuState *c, bool at_inx) {
  need_16(c, "the thread scan ($836A)");
  for (;;) {
    if (at_inx) {
      /* INX; INX; CPX #$0030; BNE $8386 -- else WAI */
      c->X = (uint16)(c->X + 2); nz16(c, c->X);
      cmp16(c, c->X, 0x0030);
      if (c->X == 0x0030) { s_state = ST_SCHED_WAIT; return; }
    }
    at_inx = true;
    /* $8386: LDA $1180,X; BPL $836A; ASL A; BNE $836A */
    uint16_t w = cpu_read16(c, c->DB, (uint16)(0x1180 + c->X));
    c->A = w; nz16(c, w);
    if (!(w & 0x8000)) continue;
    c->_flag_C = (uint8)(w >> 15);
    c->A = (uint16)(w << 1); nz16(c, c->A);
    if (c->A) continue;
    sched_resume(c);
    return;
  }
}

/* $8372: INC $20; BNE; INC $22; LDX #$125F; TXS; JSL $80:BD1F; JSR $8398; LDX #$0000; then the ready check ($8386). */
static void sched_after_nmi(CpuState *c) {
  need_16(c, "the scheduler after its WAI ($8372)");
  uint16_t v = (uint16_t)(dp_read16(c, 0x20) + 1);
  dp_write16(c, 0x20, v); nz16(c, v);
  if (v == 0) { v = (uint16_t)(dp_read16(c, 0x22) + 1); dp_write16(c, 0x22, v); nz16(c, v); }
  c->X = 0x125F; nz16(c, c->X);
  c->S = c->X;
  host_call(c, 0x80BD1F, 3, 0x837F, "the frame housekeeping (JSL $80:BD1F)");
  host_call(c, ((uint32_t)c->PB << 16) | 0x8398, 2, 0x8382, "the wait-counter tick (JSR $8398)");
  need_16(c, "the scheduler after the tick ($8383)");
  c->X = 0; nz16(c, 0);
  sched_scan(c, false);
}

/* Run one coroutine until it hands the CPU back, and note why. */
static void run_next(void) {
  Coro *co = s_next;
  s_next = NULL;
  s_event = EV_NONE;
  TRACE_SWITCH("run_next -> kind=%d pc=$%06X\n", co->kind, (unsigned)co->start_pc24);
  coro_switch(co);
  TRACE_SWITCH("run_next <- event=%d\n", s_event);
  switch (s_event) {
    case EV_YIELD: case EV_EXIT: s_state = ST_SCAN_INX; break;
    case EV_SCHED: s_state = ST_SCHED_WAIT; break;
    case EV_WAI: s_state = ST_CORO_WAIT; break;
    default: NATIVE_STOP("a coroutine handed the CPU back without a reason");
  }
  if (s_dead) { coro_free(s_dead); s_dead = NULL; }
}

void native_sched_init(void) {
  CpuState *c = &g_cpu;
  s_host.kind = CO_HOST;
  s_host.slot = -1;
  s_host.fiber = native_fiber_main();
  s_host.rec = native_frame_record_new();
  s_running = &s_host;
#ifdef NATIVE_N64
  /* Every coroutine the game can have alive at once -- one per thread slot, the reset code's, and a finished one not
   * yet freed -- gets its host stack from the heap when its thread starts. Check at power-on that RDRAM holds them
   * all, so a shortfall stops here and not in the middle of a level (each block a little over coro_create's need). */
  {
    enum { MOST = NATIVE_SLOTS + 2 };
    void *blk[MOST];
    int n = 0;
    for (; n < MOST; n++) if (!(blk[n] = malloc(CORO_STACK + 1024u))) break;
    for (int i = 0; i < n; i++) free(blk[i]);
    if (n < MOST)
      NATIVE_STOP("RDRAM holds the host stacks (%u bytes each) of %d of the game's %d threads", (unsigned)CORO_STACK, n,
                  (int)MOST);
  }
#endif
  /* RESET: emulation mode, the vector at $00:FFFC. */
  uint16_t reset = cpu_read16(c, 0x00, 0xFFFC);
  s_next = coro_new(CO_BOOT, reset);
  s_state = ST_RUN;
}

bool native_run_until_wait(void) {
  CpuState *c = &g_cpu;
  native_watchdog_frame_reset();
  for (;;) {
    switch (s_state) {
      case ST_RUN: run_next(); break;
      case ST_SCAN_INX: sched_scan(c, true); break;
      case ST_SCHED_AFTER_NMI: sched_after_nmi(c); break;
      case ST_CORO_AFTER_NMI: s_next = s_wait_coro; s_wait_coro = NULL; s_state = ST_RUN; break;
      case ST_SCHED_WAIT: case ST_CORO_WAIT: return true;
      default: NATIVE_STOP("scheduler state %d", s_state);
    }
  }
}

/* The NMI at the WAI: push PB, PC (the instruction after the WAI), P; enter the native NMI vector at $00:FFEA with
 * I set and D clear; the handler's RTI pops the frame and comes back here. */
void native_take_nmi(void) {
  CpuState *c = &g_cpu;
  uint32_t resume;
  if (s_state == ST_SCHED_WAIT) resume = ((uint32_t)c->PB << 16) | 0x8372;
  else if (s_state == ST_CORO_WAIT) resume = s_wait_resume;
  else NATIVE_STOP("NMI with the game not at a WAI (state %d)", s_state);
  if (!native_hw_nmi_enabled())
    NATIVE_STOP("WAI at $%06X with the NMI off ($4200 bit 7 clear) and no IRQ in this game: the CPU would wait forever",
                (unsigned)(resume - 1));
  if (c->emulation) NATIVE_STOP("NMI in emulation mode (WAI at $%06X)", (unsigned)(resume - 1));
  cpu_push_interrupt_frame_at(c, resume);
  uint16_t vec = cpu_read16(c, 0x00, 0xFFEA);
  g_native_rti_pc24 = 0xFFFFFFFFu;
  cpu_interrupt_context_enter();
  RecompReturn r = native_dispatch(c, vec, "NMI vector");
  cpu_interrupt_context_leave();
  if (getenv("NATIVE_NMI_TRACE"))
    fprintf(stderr, "nmi f=%u resume=$%06X vec=$%04X r=%d rti=$%06X $16=%04X $14=%04X $0000=%04X S=%04X\n",
            (unsigned)g_native_frame, (unsigned)resume, vec, (int)r, (unsigned)g_native_rti_pc24,
            g_ram[0x16] | g_ram[0x17] << 8, g_ram[0x14] | g_ram[0x15] << 8, g_ram[0] | g_ram[1] << 8, c->S);
  if (r != RECOMP_RETURN_NORMAL) NATIVE_STOP("the NMI handler returned SKIP_%d", (int)r);
  if (g_native_rti_pc24 != resume)
    NATIVE_STOP("the NMI handler returned to $%06X, not the interrupted $%06X", (unsigned)g_native_rti_pc24,
                (unsigned)resume);
  c->PB = (uint8)(resume >> 16);
  s_state = (s_state == ST_SCHED_WAIT) ? ST_SCHED_AFTER_NMI : ST_CORO_AFTER_NMI;
  g_native_frame++;
}

/* ---- vblank job queues A ($83E0) and B ($843D) ------------------------------------------------------------------ */
/* LDA count; BEQ done; STA $10; LDX #top; loop: LDA table,X; BEQ next; PHK; PEA ret-1; SEP #$20; LDA table+2,X; PHA;
 * REP #$30; LDA table,X; PHA; STX $12; RTL (into the job, which returns by RTL to ret); ret: LDX $12; BCS next;
 * LDA #0; STA table,X; DEC count; DEC $10; BEQ done; next: DEX x4; BPL loop; done: RTS. */
static RecompReturn vbl_queue(CpuState *c, uint8_t count_dp, uint16_t table, uint16_t top, uint16_t ret_m1,
                              const char *name) {
  if (c->host_return_valid != 2)
    NATIVE_STOP("%s entered with return contract %u, not by a JSR (in %s)", name, c->host_return_valid,
                g_last_recomp_func);
  need_16(c, name);
  const uint8_t queue_pb = c->PB;
  uint16_t n = dp_read16(c, count_dp);
  c->A = n; nz16(c, n);
  if (n) {
    dp_write16(c, 0x10, n);
    c->X = top; nz16(c, top);
    for (;;) {
      uint16_t lo = cpu_read16(c, c->DB, (uint16)(table + c->X));
      c->A = lo; nz16(c, lo);
      if (lo) {
        push8(c, c->PB);
        push16(c, ret_m1);
        sep(c, 0x20);
        uint8_t bank = cpu_read8(c, c->DB, (uint16)(table + 2 + c->X));
        c->A = (uint16)((c->A & 0xFF00) | bank); nz8(c, bank);
        push8(c, bank);
        rep(c, 0x30);
        c->A = cpu_read16(c, c->DB, (uint16)(table + c->X)); nz16(c, c->A);
        push16(c, c->A);
        dp_write16(c, 0x12, c->X);
        uint32_t job = pull_rtl(c);
        rtl_call(c, job, queue_pb, name);
        need_16(c, name);
        c->X = dp_read16(c, 0x12); nz16(c, c->X);
        if (!c->_flag_C) {
          c->A = 0; nz16(c, 0);
          cpu_write16(c, c->DB, (uint16)(table + c->X), 0);
          uint16_t t = (uint16_t)(dp_read16(c, count_dp) - 1);
          dp_write16(c, count_dp, t); nz16(c, t);
          t = (uint16_t)(dp_read16(c, 0x10) - 1);
          dp_write16(c, 0x10, t); nz16(c, t);
          if (t == 0) break;
        }
      }
      c->X = (uint16)(c->X - 4); nz16(c, c->X);
      if (c->X & 0x8000) break;
    }
  }
  (void)pull8(c); (void)pull8(c);          /* RTS */
  return RECOMP_RETURN_NORMAL;
}

RecompReturn HleZamnVblQueueA(CpuState *c) { return vbl_queue(c, 0x0C, 0x12A0, 0x38, 0x8400, "vblank job queue A ($83E0)"); }
RecompReturn HleZamnVblQueueB(CpuState *c) { return vbl_queue(c, 0x0E, 0x12E0, 0x1C, 0x845D, "vblank job queue B ($843D)"); }

RecompReturn HleZamnVblJobReturn(CpuState *c) {
  NATIVE_STOP("a queue job or thread handler returned to its landing point by a dispatch, not a paired RTL (PB=$%02X, "
              "in %s)", (unsigned)c->PB, g_last_recomp_func);
}

/* ---- thread handler call ($8480) -------------------------------------------------------------------------------- */
/* LDA $1300,X; ORA $1330,X; BEQ $84B0; PHB; PHD; PHX; SEP #$20; LDA #$80; PHA; PEA $84A4; LDA $1330,X; PHA; REP #$20;
 * LDA $1300,X; DEC A; PHA; LDA $8082DE,X; TCD; TYA; RTL (into the handler, which returns by RTL to $80:84A5);
 * $84A5: PLX; BCC +; LDA #$8000; STA $1180,X; +: PLD; PLB; $84B0: RTL. */
RecompReturn HleZamnCallThreadHandler(CpuState *c) {
  if (c->host_return_valid != 3)
    NATIVE_STOP("the thread handler call ($8480) entered with return contract %u, not by a JSL (in %s)",
                c->host_return_valid, g_last_recomp_func);
  need_16(c, "the thread handler call ($8480)");
  const uint16_t entry_s = c->S;
  const uint16_t x = c->X;
  uint16_t a = cpu_read16(c, c->DB, (uint16)(0x1300 + x));
  c->A = a; nz16(c, a);
  a = (uint16_t)(a | cpu_read16(c, c->DB, (uint16)(0x1330 + x)));
  c->A = a; nz16(c, a);
  if (a) {
    push8(c, c->DB);
    push16(c, c->D);
    push16(c, c->X);
    sep(c, 0x20);
    c->A = (uint16)((c->A & 0xFF00) | 0x80); nz8(c, 0x80);
    push8(c, 0x80);
    push16(c, 0x84A4);
    uint8_t bank = cpu_read8(c, c->DB, (uint16)(0x1330 + x));
    c->A = (uint16)((c->A & 0xFF00) | bank); nz8(c, bank);
    push8(c, bank);
    rep(c, 0x20);
    uint16_t h = (uint16_t)(cpu_read16(c, c->DB, (uint16)(0x1300 + x)) - 1);
    c->A = h; nz16(c, h);
    push16(c, h);
    uint16_t d = cpu_read16(c, 0x80, (uint16)(0x82DE + x));
    c->A = d; nz16(c, d);
    c->D = d; nz16(c, d);
    c->A = c->Y; nz16(c, c->A);
    uint32_t handler = pull_rtl(c);
    rtl_call(c, handler, 0x80, "a thread handler");
    need_16(c, "the thread handler return ($84A5)");
    c->X = pull16(c); nz16(c, c->X);
    if (c->_flag_C) {
      c->A = 0x8000; nz16(c, 0x8000);
      cpu_write16(c, c->DB, (uint16)(0x1180 + c->X), 0x8000);
    }
    c->D = pull16(c); nz16(c, c->D);
    c->DB = pull8(c); nz8(c, c->DB);
  }
  if (c->S != entry_s)
    NATIVE_STOP("the thread handler call left S=$%04X, entered with $%04X", (unsigned)c->S, (unsigned)entry_s);
  (void)pull_rtl(c);                         /* RTL; the JSL site restores PB */
  return RECOMP_RETURN_NORMAL;
}
