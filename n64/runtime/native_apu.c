/* native_apu.c -- the SNES APU in the native port (NATIVE_PLAN.md stage 4).
 *
 * The sound driver the game uploads at boot runs as C (spc/gen/spc_driver.c, recompiled from the ARAM by
 * spc/spc_recomp.py), by events, in SPC700 time:
 *  - Time is counted in SPC700 clocks (1.024 MHz) from power-on. The game's present (s_now) moves on 64 clocks at each
 *    read of an APU port and 17,039 clocks (1.024 MHz / 60.0988 Hz) at each frame -- the same measure the SPC700
 *    stand-in (--apu-spc) is stepped by, so the two can be compared. The driver's own time (s_spc.t) moves on by each
 *    instruction's documented cycles.
 *  - The driver runs until its time reaches the game's present at its idle loop (the timer wait), then returns; it is
 *    run again at the game's next port read and at the end of each frame. While idle its time moves straight to the
 *    next timer tick (spc_idle). Work longer than the time the game has given it (the boot's 320 ms clearing the echo
 *    region) runs ahead; what it writes to the ports then is seen by the game only once the game's time gets there
 *    (s_outq), and its S-DSP register writes carry their time (s_dspq).
 *  - The game's port writes are seen by the driver at once (the driver is never behind the game when the game writes).
 *  - The timers count as the hardware's: a stage clock every 128 SPC700 clocks (timer 2: 16), the counter steps when
 *    the stage reaches the target, a read returns the steps since the last read (4 bits) and clears them.
 *  - The S-DSP: native_dsp.c (the same samples as snesrecomp's sample mixer, dsp.c, the mixer the stand-in uses; on the
 *    PC NATIVE_DSP_CHECK=1 runs dsp.c beside it and compares every sample), one sample every 32 clocks, each register
 *    write applied before the first sample at or after its time. The samples go to native_audio_out().
 * The S-DSP's voice state registers (ENVX, OUTX, ENDX) are not readable here: the driver never reads them (a read
 * STOPs naming it). */
#include "native.h"
#include "native_spc.h"
#include "native_dsp.h"
#ifndef NATIVE_N64
#include "snes/dsp.h"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CLOCKS_PER_READ 64u
/* The S-DSP's samples within their own frame (test builds, so the "AU" hashes are the PC's frame by frame), unless
 * NATIVE_APU_PLAY asks a test build for the play build's arrangement (sent after drawing, taken a frame later). */
#if defined(NATIVE_AUTOPLAY) && !defined(NATIVE_APU_PLAY)
#define APU_IN_FRAME 1
#endif
/* The APU's time per frame: 1.024 MHz / 60.0988 Hz, the SNES's frame. The N64's play build sets it each frame from
 * what the audio interface has played (n64_main.c), so the sound keeps real time as the SNES's APU does on its own
 * clock; the game's state does not depend on it (checked: native, stand-in and responder runs equal on every frame). */
uint32_t g_native_apu_frame_clocks = 17039u;

static SpcCore s_spc;
static bool s_running;            /* the upload has jumped into the driver */
static uint64_t s_now;            /* the game's present, in SPC700 clocks */
static uint8_t s_in[4];           /* what the driver reads at $F4-$F7: the game's last writes */
static uint8_t s_out[4];          /* what the game reads at $2140-$2143 */

typedef struct { uint64_t t; uint8_t port, val; } PortW;
#define OUTQ 256u
static PortW s_outq[OUTQ];
static unsigned s_outq_n;

/* t: the write's time, its low 32 bits (8 bytes an entry, not 16): a queued write is never more than the driver's
 * run-ahead from the renderer's time (s_dsp_t), far below 2^31 clocks (35 minutes); dspq_time() restores the 64 bits
 * and the enqueue STOPs if a write were ever 2^30 clocks away. */
typedef struct { uint32_t t; uint8_t reg, val; } DspW;
#define DSPQ 2048u          /* about 7 writes a frame on the routes; the renderer empties it every frame */
static DspW s_dspq[DSPQ];
static uint32_t s_dspq_r, s_dspq_w;   /* counters; index & (DSPQ - 1) */
static uint8_t s_dsp_adr, s_dsp_reg[128];
static int s_dsp_log = -1;

typedef struct { bool on; uint32_t target; uint64_t en_t; uint32_t base, frozen, read; } Timer;
static Timer s_tm[3];

static uint64_t s_dsp_t;          /* the time of the next sample */
static inline uint64_t dspq_time(const DspW *w) {
  return s_dsp_t + (uint64_t)(int64_t)(int32_t)(w->t - (uint32_t)s_dsp_t);
}
#ifndef NATIVE_N64
static Dsp *s_ref;                /* NATIVE_DSP_CHECK=1: snesrecomp's mixer on the same writes */
static uint8_t s_ref_ram[0x10000];  /* its copy of the ARAM */
static int s_check = -1;
static uint64_t s_check_n, s_check_bad;
#endif

/* ---- timers -------------------------------------------------------------------------------------------------- */
static uint64_t tm_period(int i) { return i == 2 ? 16u : 128u; }
/* the counter's steps since the timer was enabled: base (before the current target) + those since en_t; the stage
 * clocks fall on the clocks c with (c + 1) a multiple of the period (the stand-in's phase) */
static uint32_t tm_ticks(int i, uint64_t t) {
  const Timer *m = &s_tm[i];
  if (!m->on) return m->frozen;
  if (t <= m->en_t) return m->base;
  const uint64_t P = tm_period(i);
  const uint64_t n = (t + 1) / P - (m->en_t + 1) / P;
  return m->base + (uint32_t)(n / m->target);
}
static uint64_t tm_next(int i, uint64_t t) {          /* the time of the first step after t */
  const Timer *m = &s_tm[i];
  const uint64_t P = tm_period(i);
  const uint64_t k = (uint64_t)(tm_ticks(i, t) - m->base) + 1u;
  return ((m->en_t + 1) / P + k * m->target) * P - 1u;
}

/* ---- the driver's I/O ------------------------------------------------------------------------------------------ */
_Noreturn void spc_stop(SpcCore *s, uint16_t pc, const char *why, unsigned v) {
  NATIVE_STOP("sound driver at $%04X: %s ($%04X); A=%02X X=%02X Y=%02X SP=%02X t=%llu", pc, why, v, s->a, s->x, s->y,
              s->sp, (unsigned long long)s->t);
}

uint8_t spc_io_read(SpcCore *s, uint16_t a) {
  switch (a) {
    case 0xF2: return s_dsp_adr;
    case 0xF3: {
      const uint8_t r = s_dsp_adr & 0x7F;
      if ((r & 0x0F) == 0x08 || (r & 0x0F) == 0x09 || r == 0x7C)
        NATIVE_STOP("the sound driver read S-DSP register $%02X (a voice's state: not modelled)", r);
      return s_dsp_reg[r];
    }
    case 0xF4: case 0xF5: case 0xF6: case 0xF7: return s_in[a - 0xF4];
    case 0xF8: case 0xF9: return s->ram[a];
    case 0xFD: case 0xFE: case 0xFF: {
      const int i = a - 0xFD;
      const uint32_t k = tm_ticks(i, s->t);
      const uint8_t v = (uint8_t)((k - s_tm[i].read) & 15u);
      s_tm[i].read = k;
      return v;
    }
    default: return 0;                  /* $F0, $F1, $FA-$FC read as 0 */
  }
}

void spc_io_write(SpcCore *s, uint16_t a, uint8_t v) {
  switch (a) {
    case 0xF1:
      for (int i = 0; i < 3; i++) {
        Timer *m = &s_tm[i];
        const bool bit = (v >> i) & 1;
        if (bit && !m->on) { m->on = true; m->en_t = s->t; m->base = 0; m->read = 0; }
        else if (!bit && m->on) { m->frozen = tm_ticks(i, s->t); m->on = false; }
      }
      if (v & 0x10) s_in[0] = s_in[1] = 0;
      if (v & 0x20) s_in[2] = s_in[3] = 0;
      return;
    case 0xF2: s_dsp_adr = v; return;
    case 0xF3: {
      if (s_dsp_adr & 0x80) return;     /* $80-$FF: read-only mirrors */
      s_dsp_reg[s_dsp_adr] = v;
      if (s_dspq_w - s_dspq_r >= DSPQ) NATIVE_STOP("S-DSP write queue full (the renderer is %u writes behind)", DSPQ);
      if (s->t + (1ull << 30) < s_dsp_t || s->t > s_dsp_t + (1ull << 30))
        NATIVE_STOP("an S-DSP write at %llu, the renderer at %llu: too far apart for the queue's 32-bit times",
                    (unsigned long long)s->t, (unsigned long long)s_dsp_t);
      DspW *w = &s_dspq[s_dspq_w++ & (DSPQ - 1)];
      w->t = (uint32_t)s->t; w->reg = s_dsp_adr; w->val = v;
      if (s_dsp_log) printf("[nd] SE %02X %llu %02X\n", v, (unsigned long long)s->t, s_dsp_adr);
      return;
    }
    case 0xF4: case 0xF5: case 0xF6: case 0xF7:
      if (s_outq_n >= OUTQ) NATIVE_STOP("sound driver port queue full");
      s_outq[s_outq_n++] = (PortW){ s->t, (uint8_t)(a - 0xF4), v };
      if (s_dsp_log) printf("[nd] SW %02X %llu %u\n", v, (unsigned long long)s->t, (unsigned)(a - 0xF4));
      return;
    case 0xF8: case 0xF9: s->ram[a] = v; return;
    case 0xFA: case 0xFB: case 0xFC: {
      Timer *m = &s_tm[a - 0xFA];
      if (m->on) { m->base = tm_ticks(a - 0xFA, s->t); m->en_t = s->t; }
      m->target = v ? v : 256u;
      return;
    }
    default: return;                    /* $F0 (test) */
  }
}

void spc_idle(SpcCore *s) {
  uint64_t nx = s->limit;
  for (int i = 0; i < 3; i++)
    if (s_tm[i].on) {
      const uint64_t t = tm_next(i, s->t);
      if (t < nx) nx = t;
    }
  if (nx > s->t) s->t = nx;
}

/* ---- the host's side ------------------------------------------------------------------------------------------ */
static void out_flush(void) {               /* the driver's port writes up to the game's present become visible */
  unsigned k = 0;
  while (k < s_outq_n && s_outq[k].t <= s_now) { s_out[s_outq[k].port] = s_outq[k].val; k++; }
  if (k) { memmove(s_outq, s_outq + k, (s_outq_n - k) * sizeof s_outq[0]); s_outq_n -= k; }
}

/* ---- the S-DSP's backend: native_dsp.c here and now, or (N64) the RSP a frame later -------------------------------
 * The ARAM pages the driver writes are marked (native_spc.h wr()); the RSP backend copies them into its own ARAM
 * (s_rsp_aram) before each command. */
uint8_t g_aram_dirty[256];

#if defined(NATIVE_N64) && !defined(NATIVE_CPU_DSP)
#include <libdragon.h>
#include <malloc.h>
#include "rsp_sdsp.h"
/* The S-DSP on the RSP (rsp_sdsp.S): the S-DSP's state is the overlay's; each command is a list of register writes
 * (0x0000RRVV) and sample counts (0x01NNNNNN) in time order, the samples go to s_rsp_out. A frame's list is sent at the
 * frame's end and its samples taken at the next APU access (rsp_wait): the driver writes ARAM only while the RSP is
 * not reading it. A long run (a load) is sent in pieces of RSP_OUT_MAX samples, waited for at once. */
DEFINE_RSP_UCODE(rsp_sdsp);
#define RSP_LIST_MAX 1024u
#define RSP_OUT_MAX 2048u
static uint32_t s_ovl;
static uint32_t *s_list_mem[2], *s_list;
static int s_list_buf;
static unsigned s_list_n, s_list_samples;
static int16_t *s_rsp_out;
static bool s_pending;
static unsigned s_pending_samples;
static rspq_syncpoint_t s_sync;
/* The RSP's own ARAM: the pages the driver wrote are copied in before each command, while the RSP is idle, so a command
 * reads the ARAM as the driver left it at the end of its frame (as the PC's S-DSP does) even while the driver already
 * runs the next frame (the play build): a dirty data-cache line the CPU evicts lands in the driver's ARAM, never here.
 * The S-DSP's echo writes stay here; the driver never reads the echo region (as with the in-frame builds, whose cached
 * ARAM never sees them either). */
static uint8_t s_rsp_aram[0x10000] __attribute__((aligned(16)));

static void sdsp_init(void) {
  if (s_ovl) return;
  s_ovl = rspq_overlay_register(&rsp_sdsp);
  for (int i = 0; i < 2; i++) {
    s_list_mem[i] = memalign(16, RSP_LIST_MAX * 4u);
    if (!s_list_mem[i]) NATIVE_STOP("no memory for the RSP S-DSP's lists");
    data_cache_hit_writeback_invalidate(s_list_mem[i], RSP_LIST_MAX * 4u);
  }
  s_rsp_out = memalign(16, (RSP_OUT_MAX + 4u) * 4u);
  if (!s_rsp_out) NATIVE_STOP("no memory for the RSP S-DSP's samples");
  data_cache_hit_writeback_invalidate(s_rsp_out, (RSP_OUT_MAX + 4u) * 4u);
  s_list_buf = 0;
  s_list = UncachedAddr(s_list_mem[0]);
}
uint64_t g_rsp_wait_ticks;                  /* time the CPU spent waiting for the RSP (the S line's rspw) */
uint64_t g_rsp_drain_ticks;                 /* NATIVE_RSP_MEASURE: waiting for the RSP's queue before (drain) */
static void sdsp_wait(void) {                /* the last command's samples, once the RSP is done */
  if (!s_pending) return;
  const uint64_t t0 = get_ticks();
  rspq_syncpoint_wait(s_sync);
  g_rsp_wait_ticks += get_ticks() - t0;
  /* read through KSEG1 (uncached) so CPU cache lines never alias RSP DMA writes to s_rsp_out */
  native_audio_out(UncachedAddr(s_rsp_out), s_pending_samples);
  s_pending = false;
}
static void sdsp_send(bool wait) {
  if (!s_list_n) return;
  sdsp_wait();
  for (unsigned p = 0; p < 256; p++)
    if (g_aram_dirty[p]) {
      g_aram_dirty[p] = 0;
      memcpy(&s_rsp_aram[p << 8], &g_aram[p << 8], 256);
      data_cache_hit_writeback_invalidate(&s_rsp_aram[p << 8], 256);
    }
#ifdef NATIVE_RSP_MEASURE
  { /* measurement builds: the RSP's queue drained first, so the wait below is the S-DSP's own time */
    extern uint64_t g_rsp_drain_ticks;
    const uint64_t t0 = get_ticks();
    rspq_wait();
    g_rsp_drain_ticks += get_ticks() - t0;
  }
#endif
  rspq_write(s_ovl, 0, s_list_n, PhysicalAddr(s_list_mem[s_list_buf]), PhysicalAddr(s_rsp_aram), PhysicalAddr(s_rsp_out));
  s_sync = rspq_syncpoint_new();
  rspq_flush();
  s_pending = true;
  s_pending_samples = s_list_samples;
  s_list_buf ^= 1;
  s_list = UncachedAddr(s_list_mem[s_list_buf]);
  s_list_n = s_list_samples = 0;
  if (wait) sdsp_wait();
}
/* An S-DSP register write becomes halfword stores into the RSP's state (rsp_sdsp.h), decoded here as native_dsp.c's
 * nd_write decodes it. The pitch and the per-voice flags are written by the CPU only: kept here to rebuild them. */
static struct { uint16_t pitch, bits; } s_rv[8];
static uint8_t s_ren_kof;
static inline void st(unsigned off, unsigned val) { s_list[s_list_n++] = SDSP_STORE(off, val); }
static void ev_write(uint8_t adr, uint8_t val) {
  if (s_list_n + 8u > RSP_LIST_MAX) sdsp_send(true);
  const unsigned ch = (adr >> 4) & 7, vb = ch * VSZ;
  const int sv = (int8_t)val;
  switch (adr & 0xF) {
    case 0x0: st(vb + V_VOLLH, (unsigned)(sv >> 6)); st(vb + V_VOLLL, (unsigned)(sv & 63) << 10); return;
    case 0x1: st(vb + V_VOLRH, (unsigned)(sv >> 6)); st(vb + V_VOLRL, (unsigned)(sv & 63) << 10); return;
    case 0x2: s_rv[ch].pitch = (uint16_t)((s_rv[ch].pitch & 0x3F00) | val); st(vb + V_PITCH, s_rv[ch].pitch); return;
    case 0x3:
      s_rv[ch].pitch = (uint16_t)(((s_rv[ch].pitch & 0x00FF) | (val << 8)) & 0x3FFF);
      st(vb + V_PITCH, s_rv[ch].pitch);
      return;
    case 0x4: st(vb + V_SRCN, val); return;
    case 0x5:
      st(vb + V_RATE + 0, (val & 0xFu) * 2u + 1u);
      st(vb + V_RATE + 2, ((val >> 4) & 7u) * 2u + 16u);
      s_rv[ch].bits = (uint16_t)((val & 0x80) ? s_rv[ch].bits & ~B_USEGAIN : s_rv[ch].bits | B_USEGAIN);
      st(vb + V_BITS, s_rv[ch].bits);
      return;
    case 0x6: st(vb + V_RATE + 4, val & 0x1Fu); st(vb + V_SUSTAIN, ((val >> 5) + 1u) << 8); return;
    case 0x7:
      s_rv[ch].bits = (uint16_t)((val & 0x80) ? s_rv[ch].bits & ~B_DIRECT : s_rv[ch].bits | B_DIRECT);
      st(vb + V_BITS, s_rv[ch].bits);
      if (val & 0x80) { st(vb + V_GMODE, (val >> 5) & 3u); st(vb + V_RATE + 6, val & 0x1Fu); }
      else st(vb + V_GVALUE, (val & 0x7Fu) << 4);
      return;
    case 0xF: st(S_FIR + ch * 2u, (unsigned)sv); return;
    default: break;
  }
  unsigned bit = 0;
  switch (adr) {
    case 0x0C: st(S_MVOLL, (unsigned)sv); return;
    case 0x1C: st(S_MVOLR, (unsigned)sv); return;
    case 0x2C: st(S_EVOLL, (unsigned)sv); return;
    case 0x3C: st(S_EVOLR, (unsigned)sv); return;
    case 0x0D: st(S_EFB, (unsigned)sv); return;
    case 0x4C: for (unsigned i = 0; i < 8; i++) st(i * VSZ + V_KON, (val >> i) & 1u); return;
    case 0x5C: s_ren_kof = val; for (unsigned i = 0; i < 8; i++) st(i * VSZ + V_KOF, (val >> i) & 1u); return;
    case 0x6C:
      st(S_RESET, val >> 7); st(S_MUTE, (val >> 6) & 1u); st(S_ECHOWR, ((val >> 5) & 1u) ^ 1u); st(S_NRATE, val & 0x1Fu);
      return;
    case 0x2D: bit = B_PMOD; break;
    case 0x3D: bit = B_NOISE; break;
    case 0x4D: bit = B_ECHO; break;
    case 0x5D: st(S_DIR, (unsigned)val << 8); return;
    case 0x6D: st(S_ESA, (unsigned)val << 8); return;
    case 0x7D: st(S_EDL, (val & 0xFu) ? (val & 0xFu) * 512u : 1u); return;
    default: return;                        /* ENDX, the unused registers */
  }
  for (unsigned i = 0; i < 8; i++) {
    s_rv[i].bits = (uint16_t)(((val >> i) & 1) ? s_rv[i].bits | bit : s_rv[i].bits & ~bit);
    st(i * VSZ + V_BITS, s_rv[i].bits);
  }
}
static void ev_render(int16_t *buf, unsigned n) {
  (void)buf;
  if (s_list_samples + n > RSP_OUT_MAX || s_list_n + 1u > RSP_LIST_MAX) sdsp_send(true);
  s_list[s_list_n++] = SDSP_RENDER(n);
  s_list_samples += n;
}
#else
uint64_t g_rsp_wait_ticks, g_rsp_drain_ticks;
static inline void sdsp_init(void) {}
static inline void sdsp_wait(void) {}
static inline void sdsp_send(bool wait) { (void)wait; }
static void ev_write(uint8_t reg, uint8_t val) { nd_write(reg, val); }
static void ev_render(int16_t *buf, unsigned n) { nd_render(buf, n); native_audio_out(buf, n); }
#endif

static void drive(void) {                   /* the driver up to the game's present */
#if NATIVE_HAVE_SPC_DRIVER
  if (!s_running || s_spc.t >= s_now) return;
#ifdef APU_IN_FRAME
  sdsp_wait();   /* test builds: the RSP is not reading the ARAM while the driver writes it (so the PC's samples) */
#endif
  s_spc.limit = s_now;
  spc_driver_run(&s_spc);
#endif
}

static void render(void) {                  /* the S-DSP up to the game's present */
  enum { CHUNK = 256 };
  static int16_t buf[CHUNK * 2];
  while (s_dsp_t <= s_now) {
    while (s_dspq_r != s_dspq_w && dspq_time(&s_dspq[s_dspq_r & (DSPQ - 1)]) <= s_dsp_t) {
      const DspW *w = &s_dspq[s_dspq_r++ & (DSPQ - 1)];
#ifndef NATIVE_N64
      if (!s_ref) { ev_write(w->reg, w->val); continue; }
      nd_write(w->reg, w->val);
#else
      ev_write(w->reg, w->val);
#endif
#ifndef NATIVE_N64
      if (s_ref) dsp_write(s_ref, w->reg, w->val);
#endif
    }
    /* the samples up to the next write's time (a write at t comes before the first sample at or after t) */
    uint64_t last = s_now;
    if (s_dspq_r != s_dspq_w && dspq_time(&s_dspq[s_dspq_r & (DSPQ - 1)]) - 1 < last)
      last = dspq_time(&s_dspq[s_dspq_r & (DSPQ - 1)]) - 1;
#if defined(NATIVE_N64) && !defined(APU_IN_FRAME)
    /* Play build: a huge single-frame song/driver upload advances s_now by 10,000-50,000 samples via port-read
     * clocks; everything earlier than AU_RING (4096) samples before s_now is overwritten before audio_feed() runs.
     * Render a brief settling burst (256 samples if KOF is active so voices decay to 0, else 8 for FLG/RESET/KON),
     * then fast-forward across the discarded middle up to 1024 samples before s_now. Normal frames (~533 samples)
     * never exceed the 4096-sample threshold. */
    if (s_now - s_dsp_t > 4096u * 32u) {
      const uint64_t keep_from = s_now - 1024u * 32u;
      const uint64_t target = (last + 1u < keep_from) ? (last + 1u) : keep_from;
      const uint64_t span = (target > s_dsp_t) ? (target - s_dsp_t) / 32u : 0u;
      const unsigned settle = s_ren_kof ? 256u : 8u;
      if (span > settle) {
        ev_render(buf, settle);
        s_dsp_t += span * 32u;
        continue;
      }
    }
#endif
    unsigned n = (unsigned)((last - s_dsp_t) / 32u) + 1u;
    if (n > CHUNK) n = CHUNK;
#ifndef NATIVE_N64
    if (s_ref) {
      /* the reference runs on its own copy of the ARAM, made equal to ours before each piece: both read samples and
       * echo history from it and write echo into it; after the piece the two copies and every sample must agree */
      static int16_t r[CHUNK * 2];
      memcpy(s_ref_ram, g_aram, sizeof s_ref_ram);
      for (unsigned i = 0; i < n; i++) dsp_cycle(s_ref);
      dsp_getSamples(s_ref, r, (int)n);
      nd_render(buf, n);
      for (unsigned i = 0; i < n; i++)
        if ((r[i * 2] != buf[i * 2] || r[i * 2 + 1] != buf[i * 2 + 1]) && s_check_bad++ < 10)
          printf("DSP check: sample %llu (clock %llu) native %d,%d snesrecomp %d,%d\n",
                 (unsigned long long)(s_check_n + i), (unsigned long long)(s_dsp_t + 32u * i), buf[i * 2],
                 buf[i * 2 + 1], r[i * 2], r[i * 2 + 1]);
      if (memcmp(s_ref_ram, g_aram, sizeof s_ref_ram) && s_check_bad++ < 10)
        printf("DSP check: the ARAM differs after the piece ending at sample %llu\n",
               (unsigned long long)(s_check_n + n));
      s_check_n += n;
      native_audio_out(buf, n);
    } else
#endif
      ev_render(buf, n);
    s_dsp_t += 32u * n;
  }
}

#ifndef NATIVE_N64
void native_apu_check_report(void) {
  if (s_ref) printf("DSP check: %llu samples, %llu differ from snesrecomp's mixer\n", (unsigned long long)s_check_n,
                    (unsigned long long)s_check_bad);
}
#endif

void native_apu_reset(void) {
  memset(&s_spc, 0, sizeof s_spc);
  s_spc.ram = g_aram;
  s_running = false;
  s_now = 0;
  memset(s_in, 0, sizeof s_in);
  memset(s_out, 0, sizeof s_out);
  s_outq_n = 0;
  s_dspq_r = s_dspq_w = 0;
  s_dsp_adr = 0;
  memset(s_dsp_reg, 0, sizeof s_dsp_reg);
  memset(s_tm, 0, sizeof s_tm);
  for (int i = 0; i < 3; i++) s_tm[i].target = 256;
  nd_reset(g_aram);
  sdsp_init();
#if defined(NATIVE_N64) && !defined(NATIVE_CPU_DSP)
  s_ren_kof = 0;
#endif
  memset(g_aram_dirty, 1, sizeof g_aram_dirty);
  s_dsp_t = 0;
#ifndef NATIVE_N64
  if (s_check < 0) s_check = getenv("NATIVE_DSP_CHECK") != NULL;
  if (s_check) {
    if (!s_ref) s_ref = dsp_init(s_ref_ram);
    if (!s_ref) NATIVE_STOP("dsp_init failed");
    dsp_reset(s_ref);
  }
#endif
  if (s_dsp_log < 0) s_dsp_log = getenv("NATIVE_DSP_LOG") != NULL;
}

/* The upload jumped to `entry`: the driver starts now, the ports as the IPL left them. */
void native_apu_start(uint16_t entry, const uint8_t out[4], const uint8_t in[4]) {
#if NATIVE_HAVE_SPC_DRIVER
  extern const uint16_t g_spc_driver_entry;
  extern const uint32_t g_spc_driver_hash;
  uint32_t spc_driver_code_hash(const uint8_t *ram);
  if (entry != g_spc_driver_entry)
    NATIVE_STOP("the upload jumped to $%04X; the recompiled driver starts at $%04X", entry, g_spc_driver_entry);
  const uint32_t h = spc_driver_code_hash(g_aram);
  if (h != g_spc_driver_hash)
    NATIVE_STOP("the uploaded driver's code (hash %08X) is not the one recompiled (%08X): regenerate spc/gen",
                (unsigned)h, (unsigned)g_spc_driver_hash);
  memcpy(s_out, out, 4);
  memcpy(s_in, in, 4);
  s_spc.sp = 0xEF;                          /* as the IPL ROM leaves it */
  /* the IPL ROM polls port 0 every 11 clocks; from seeing the kick it reads ports 2/3 and 0/1, echoes, and jumps
   * (MOVW, MOVW, MOVW, MOV, MOV, MOV, BNE, JMP [d+X]): about 30 clocks after the game's write */
  s_spc.t = s_now + 30u;
  s_spc.resume = 0;
  s_running = true;
  memset(g_aram_dirty, 1, sizeof g_aram_dirty);  /* the upload filled the ARAM */
  if (s_dsp_log) printf("[nd] start $%04X at %llu\n", entry, (unsigned long long)s_now);
#else
  (void)entry; (void)out; (void)in;
  NATIVE_STOP("no recompiled sound driver in this build (spc/gen/spc_driver.c: spc/regen_spc.sh)");
#endif
}

uint64_t native_apu_clock_read(void) { return s_now += CLOCKS_PER_READ; }   /* a port read while the IPL answers */

uint8_t native_apu_read(uint8_t p) {
  s_now += CLOCKS_PER_READ;
  drive();
  out_flush();
  return s_out[p & 3];
}

void native_apu_write(uint8_t p, uint8_t v) { s_in[p & 3] = v; }

void native_apu_frame(void) {
  s_now += g_native_apu_frame_clocks;
  drive();
  out_flush();
  render();
#ifdef APU_IN_FRAME
  sdsp_send(true);   /* test builds: the frame's samples within the frame, as the PC's (the "AU" hashes compare them) */
#endif
}

/* The play build sends the frame's S-DSP work after the frame's drawing commands (n64_main.c), so the RSP feeds the
 * RDP first and makes the sound while the RDP draws and the CPU runs the next frame; the samples are taken a frame
 * later (sdsp_send waits for the command before). The driver writes its ARAM meanwhile; the RSP reads its own copy
 * (s_rsp_aram), brought up to date between commands. */
void native_apu_send(void) {
#ifndef APU_IN_FRAME
  sdsp_send(false);
#endif
}
unsigned native_apu_pending_samples(void) {
#if defined(NATIVE_N64) && !defined(NATIVE_CPU_DSP)
  return s_pending ? s_pending_samples : 0u;
#else
  return 0;
#endif
}

bool native_apu_running(void) { return s_running; }
