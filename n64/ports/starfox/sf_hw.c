/* native_hw.c -- the SNES hardware the game's code talks to, as native state (ZAMN, LoROM, no coprocessor).
 *
 * snesrecomp's cpu_state.c routes every guest access: WRAM -> here (g_ram), $2100-$21FF / $4000-$43FF ->
 * ReadRegOpenBus / WriteReg (here), SRAM -> g_sram (none), ROM -> RomPtr (here). No beam, no cycle timing: a register
 * write takes effect at once and the frame model (pc_main.c / native_sched.c) sets the vblank, NMI and joypad state.
 *   PPU ports: VRAM ($2115-$2119, $2139-$213A), CGRAM ($2121/$2122, $213B), OAM ($2102-$2104, $2138), PPU multiply
 *              ($211B/$211C -> $2134-$2136), STAT78 ($213F: version 3, NTSC, field); every other PPU register is
 *              stored for the renderer (regs[]).
 *   WRAM port: $2180-$2183.   APU ports: $2140-$2143 (stage 1 stand-in: snesrecomp's SPC700 + S-DSP, stepped on
 *              access and per frame; stage 4 replaces it with the recompiled driver).
 *   CPU regs:  $4200 NMITIMEN, $4201/$4213 WRIO/RDIO, $4202-$4206 multiply/divide (results at once, as snesrecomp's
 *              snes.c), $420B DMA (executed at once), $420C HDMA (stored for the renderer), $420D MEMSEL, $4210 RDNMI,
 *              $4211 TIMEUP, $4212 HVBJOY, $4214-$4217 results, $4218-$421F auto-joypad, $4300-$437F channel regs.
 * Anything else the game touches STOPs with the address, so nothing is answered with a guess.
 */
#include <string.h>
#include <stdlib.h>
#include "native.h"
#include "native_ppu.h"
#include "snes/snes.h"
#include "snes/apu.h"
#include "gsu/gsu_rt.h"

static uint8_t s_gsu_ram[0x10000];
static GsuCore s_gsu;
static uint64_t s_gsu_tasks;

_Noreturn void gsu_stop(GsuCore *g, uint8_t pbr, uint16_t pc, const char *why, unsigned v) {
  NATIVE_STOP("GSU at $%02X:%04X: %s ($%06X); R0=%04X R11=%04X R13=%04X R14=%04X tasks=%llu",
              pbr, pc, why, v, g->r[0], g->r[11], g->r[13], g->r[14], (unsigned long long)s_gsu_tasks);
}

/* ---- the memories snesrecomp's cpu_state.c reads through globals ------------------------------------------------ */
uint8 g_ram[0x20000];
uint8 *g_sram = NULL;
int g_sram_size = 0;
const uint8 *g_rom = NULL;
uint32_t g_rom_size = 0;
Snes *g_snes = NULL;             /* no emulated machine: cpu_state.c takes its g_snes == NULL paths */
uint8_t g_memsel = 0;
int snes_frame_counter = 0;
uint64_t g_apu_timer0_total_ticks;

/* LoROM: bank & $7F selects a 32 KiB half-bank, the ROM mirrors to its size (a power of two: native_hw_rom_loaded). */
uint32_t g_native_rom_mask;
void native_hw_rom_loaded(void) {
  if (!g_rom_size || (g_rom_size & (g_rom_size - 1)))
    NATIVE_STOP("the ROM is %u bytes, not a power of two (the mirroring here assumes one)", (unsigned)g_rom_size);
  g_native_rom_mask = g_rom_size - 1;
}
uint8 *RomPtr(uint32_t addr) {
  if (!g_rom) NATIVE_STOP("ROM read at $%06X before the ROM is loaded", (unsigned)addr);
  uint32_t off = ((((addr >> 16) & 0x7F) << 15) | (addr & 0x7FFF)) & g_native_rom_mask;
  return (uint8 *)g_rom + off;
}

/* ---- state -------------------------------------------------------------------------------------------------------- */
NativePpu g_ppu;                       /* VRAM, CGRAM, OAM, the PPU registers (native_ppu.h) */
static struct {
  uint16_t vmadd; uint8_t vmain; uint16_t vram_read_latch;
  uint16_t cgadd; uint8_t cg_latch; bool cg_high;
  uint16_t oam_reload; uint16_t oamadd; uint8_t oam_latch;
  int16_t m7a; uint8_t m7_latch; int8_t m7b;
  uint32_t wmadd;
  uint8_t nmitimen, wrio, wrmpya, hdmaen;
  uint16_t divide_a, divide_result, multiply_result;
  bool rdnmi_pending, timeup_pending, in_vblank, field;
  bool joy_busy;   /* HVBJOY bit 0: the auto-joypad read of this frame's vblank, until a $4212 read has seen it */
  uint16_t vcount, hcount; bool vcount_hi, hcount_hi;
  uint16_t joy[4];
  uint8_t dma[8][16];
  uint8_t open_bus;
  Apu *apu;
} hw;

static void stop_reg(const char *what, uint16_t addr, int val) {
  char v[16] = "";
  if (val >= 0) snprintf(v, sizeof v, " = $%02X", (unsigned)val);
  NATIVE_STOP("%s $%04X%s in %s (PB=$%02X)", what, addr, v, g_last_recomp_func ? g_last_recomp_func : "?",
              (unsigned)g_cpu.PB);
}

/* ---- PPU: VRAM ---------------------------------------------------------------------------------------------------- */
static uint16_t vram_word_addr(void) {
  uint16_t a = hw.vmadd;
  switch ((hw.vmain >> 2) & 3) {    /* address translation (VMAIN bits 2-3) */
    case 1: a = (a & 0xFF00) | ((a & 0x001F) << 3) | ((a >> 5) & 7); break;
    case 2: a = (a & 0xFE00) | ((a & 0x003F) << 3) | ((a >> 6) & 7); break;
    case 3: a = (a & 0xFC00) | ((a & 0x007F) << 3) | ((a >> 7) & 7); break;
  }
  return a & 0x7FFF;
}
static uint16_t vram_step(void) {
  static const uint16_t steps[4] = {1, 32, 128, 128};
  return steps[hw.vmain & 3];
}
static void vram_prefetch(void) {
  uint16_t w = vram_word_addr();
  hw.vram_read_latch = (uint16_t)(g_ppu.vram[w * 2] | (g_ppu.vram[w * 2 + 1] << 8));
}

/* ---- PPU: OAM ----------------------------------------------------------------------------------------------------- */
static void oam_write(uint8_t v) {
  uint16_t a = hw.oamadd & 0x3FF;
  if (a >= 0x200) {
    g_ppu.oam[0x200 + (a & 0x1F)] = v;
  } else if ((a & 1) == 0) {
    hw.oam_latch = v;
  } else {
    g_ppu.oam[a - 1] = hw.oam_latch;
    g_ppu.oam[a] = v;
  }
  hw.oamadd = (uint16_t)((a + 1) & 0x3FF);
}
static uint8_t oam_read(void) {
  uint16_t a = hw.oamadd & 0x3FF;
  uint8_t v = a >= 0x200 ? g_ppu.oam[0x200 + (a & 0x1F)] : g_ppu.oam[a];
  hw.oamadd = (uint16_t)((a + 1) & 0x3FF);
  return v;
}

/* ---- APU ports ----------------------------------------------------------------------------------------------------
 * Two ways to answer the game (g_native_apu_mode, set before native_hw_reset):
 *  NATIVE_APU_RESPONDER (the default, and the only one on the N64): silent. The game only ever waits for echoes
 *    (checked 12-05 against the SPC700 stand-in, routes/apu_responder_check.py: every read the game went on with along
 *    the play route, 63,388, is this model's value): the IPL ROM's ready signal $AA $BB on ports 0/1, then the upload
 *    counter echoed on port 0, then the driver's acknowledgement of each command, its sequence number copied to
 *    port 3. No sound is made (NATIVE_PLAN.md: the responder first, then the recompiled driver and the S-DSP).
 *  NATIVE_APU_SPC (PC harness, --apu-spc): snesrecomp's SPC700 + S-DSP stepped at each port read and per frame. */
int g_native_apu_mode = NATIVE_APU_RESPONDER;
static uint8_t s_port_out[4];
#define APU_STEP_PER_READ 64u      /* SPC700 clock cycles run before each port read (the stand-in) */
static int s_apu_log = -1;                 /* NATIVE_APU_LOG=1: every game access to the APU ports, for the responder */
static void ipl_take(void);
static void apu_native_start_check(void);
static uint8_t apu_port_read(uint8_t p) {
  ipl_take();                                /* the boot upload: a port 0 write is taken in here (ipl_take) */
  uint8_t v;
  if (g_native_apu_mode == NATIVE_APU_NATIVE) {
    apu_native_start_check();
    if (native_apu_running()) v = native_apu_read(p);
    else {
      /* the IPL's answers, as the responder gives them, once the IPL ROM has put up its ready signal: after power-on
       * it clears $00-$EF (239 x 10 clocks after 9 of set-up and the 3-clock reset) and writes $AA to port 0 at about
       * clock 2,402, $BB to port 1 five clocks later; ports read 0 before that */
      const uint64_t t = native_apu_clock_read();
      v = s_port_out[p & 3];
      if ((p & 3) == 0 && t < 2402u && v == 0xAA) v = 0;
      if ((p & 3) == 1 && t < 2407u && v == 0xBB) v = 0;
    }
  } else
#ifndef NATIVE_NO_SPC
  if (g_native_apu_mode == NATIVE_APU_SPC) {
    apu_runCycles(hw.apu, APU_STEP_PER_READ);
    v = hw.apu->outPorts[p & 3];
    /* a long handshake runs many samples within a frame: take them out before snesrecomp's 8192-sample ring drops
     * any, so the stand-in's sound keeps its time (the comparison with the native APU) */
    if (dsp_available(hw.apu->dsp) >= 4096) {
      static int16_t buf[4096 * 2];
      const uint32_t n = dsp_getSamples(hw.apu->dsp, buf, 4096);
      native_audio_out(buf, n);
    }
  } else
#endif
    v = s_port_out[p & 3];
  if (s_apu_log < 0) s_apu_log = getenv("NATIVE_APU_LOG") != NULL;
  if (s_apu_log) {
    extern uint32_t g_native_frame;
    static uint8_t last_p = 0xFF, last_v;
    static uint32_t repeats;
    if (p == last_p && v == last_v) repeats++;           /* a poll reading the same value again: counted, not printed */
    else {
      if (repeats) printf("A x%u\n", (unsigned)repeats);
      printf("A f=%u r%u=%02X\n", (unsigned)g_native_frame, (unsigned)(p & 3), v);
      last_p = p; last_v = v; repeats = 0;
    }
  }
  return v;
}
/* ---- the APU's RAM as the game's boot upload fills it (stage 4 step 1, NATIVE_PLAN.md) ------------------------------
 * The console's IPL protocol as documented (written here, not the boot ROM's code): the game puts a destination address
 * on ports 2/3 and a non-zero command on port 1 and kicks with $CC on port 0; each byte then comes on port 1 with its
 * index (from 0, its low 8 bits) on port 0; a port 0 value other than the next index ends the block, and then port 1
 * non-zero starts the next block at the address on ports 2/3, zero jumps there (the driver starts: g_aram_entry). The
 * responder's answers are not changed by this: it only files what the game sends. */
uint8_t g_aram[0x10000] __attribute__((aligned(16)));   /* (16: the RSP reads it by DMA, the cache by lines) */
int32_t g_aram_entry = -1;                 /* where the upload jumped, or -1 while the IPL is still listening */
static uint8_t s_cpu_port[4];              /* what the game last wrote to each port */
static enum { IPL_WAIT_KICK, IPL_BLOCK, IPL_DONE } s_ipl;
static uint16_t s_ipl_addr, s_ipl_count;
static uint8_t s_aram_written[0x10000 / 8];   /* bytes the upload wrote (for the PC's check against the stand-in) */
static void ipl_port0(uint8_t v) {
  const uint16_t to = (uint16_t)(s_cpu_port[2] | (s_cpu_port[3] << 8));
  switch (s_ipl) {
    case IPL_WAIT_KICK:
      if (v != 0xCC) return;
      if (!s_cpu_port[1]) { g_aram_entry = to; s_ipl = IPL_DONE; return; }
      s_ipl_addr = to; s_ipl_count = 0; s_ipl = IPL_BLOCK;
      return;
    case IPL_BLOCK:
      if (v == (uint8_t)s_ipl_count) {
        const uint16_t a = (uint16_t)(s_ipl_addr + s_ipl_count);
        g_aram[a] = s_cpu_port[1];
        s_aram_written[a >> 3] |= (uint8_t)(1u << (a & 7));
        s_ipl_count++;
        return;
      }
      if (!s_cpu_port[1]) { g_aram_entry = to; s_ipl = IPL_DONE; return; }
      s_ipl_addr = to; s_ipl_count = 0;
      return;
    case IPL_DONE:
      return;
  }
}

/* A port 0 write is taken in when the SPC side would look at it: at the game's next port read, or its next port 0
 * write. By then port 1 holds the byte that goes with it -- the game writes index and byte as one 16-bit store, port 0
 * first (the boot ROM itself reads the byte only after it has seen the index). */
static bool s_ipl_pending;
static uint8_t s_ipl_v;
static void ipl_take(void) {
  if (s_ipl_pending) { s_ipl_pending = false; ipl_port0(s_ipl_v); }
}

/* NATIVE_APU_NATIVE: once the upload has jumped, the recompiled driver answers (native_apu.c). It starts with the
 * ports as the IPL ROM leaves them: port 0 the echo of the jump's kick, port 1 the $BB of its ready signal (the IPL
 * never writes it again), ports 2 and 3 never written (0). */
static void apu_native_start_check(void) {
  if (s_ipl != IPL_DONE || native_apu_running()) return;
  const uint8_t ipl_out[4] = { s_port_out[0], 0xBB, 0, 0 };
  native_apu_start((uint16_t)g_aram_entry, ipl_out, s_cpu_port);
}

static void apu_port_write(uint8_t p, uint8_t v) {
  if ((p & 3) == 0) { ipl_take(); s_ipl_pending = true; s_ipl_v = v; }
  s_cpu_port[p & 3] = v;
  if (s_apu_log < 0) s_apu_log = getenv("NATIVE_APU_LOG") != NULL;
  if (s_apu_log) { extern uint32_t g_native_frame; printf("A f=%u w%u=%02X\n", (unsigned)g_native_frame, (unsigned)p, v); }
  if (g_native_apu_mode == NATIVE_APU_NATIVE) {
    apu_native_start_check();
    if (native_apu_running()) { native_apu_write(p, v); return; }
  }
#ifndef NATIVE_NO_SPC
  if (g_native_apu_mode == NATIVE_APU_SPC) { apu_writePortNow(hw.apu, p, v); return; }
#endif
  if (p == 0) {
    if (v == 0xFF && s_ipl == IPL_DONE) {
      s_port_out[0] = 0xAA; s_port_out[1] = 0xBB;
      s_ipl = IPL_WAIT_KICK; s_ipl_pending = false;
    } else {
      s_port_out[0] = v; if (s_port_out[1] == 0xBB) s_port_out[1] = 0;
    }
  }   /* the IPL's echo (and N-SPC $FF re-enter IPL) */
  else if (p == 3) s_port_out[3] = v;                                                 /* the driver's acknowledgement */
}
void native_hw_apu_frame(void) {
  if (g_native_apu_mode == NATIVE_APU_NATIVE) { native_apu_frame(); return; }
#ifndef NATIVE_NO_SPC
  /* one NTSC frame of SPC700 time: 1.024 MHz / 60.0988 Hz; the stand-in's samples go out as the native APU's do */
  if (g_native_apu_mode == NATIVE_APU_SPC) {
    apu_runCycles(hw.apu, 17039u);
    static int16_t buf[1024 * 2];
    uint32_t n;
    while ((n = dsp_available(hw.apu->dsp)) != 0) {
      n = dsp_getSamples(hw.apu->dsp, buf, (int)(n > 1024 ? 1024 : n));
      if (!n) break;
      native_audio_out(buf, n);
    }
  }
#endif
}

/* ---- DMA (general purpose, executed at once) -------------------------------------------------------------------- */
static uint8_t dma_abus_read(uint8_t bank, uint16_t addr) {
  if (bank == 0x7E || bank == 0x7F) return g_ram[((bank & 1) << 16) | addr];
  if (bank == 0x70 || bank == 0x71) return s_gsu_ram[addr];
  if ((bank & 0x40) == 0 && addr < 0x2000) return g_ram[addr];
  if (addr >= 0x8000 || (bank & 0x40)) return *RomPtr(((uint32_t)bank << 16) | addr);
  stop_reg("DMA read from A-bus", addr, -1);
  return 0;
}
static void dma_abus_write(uint8_t bank, uint16_t addr, uint8_t v) {
  if (bank == 0x7E || bank == 0x7F) { g_ram[((bank & 1) << 16) | addr] = v; return; }
  if (bank == 0x70 || bank == 0x71) { s_gsu_ram[addr] = v; return; }
  if ((bank & 0x40) == 0 && addr < 0x2000) { g_ram[addr] = v; return; }
  stop_reg("DMA write to A-bus", addr, v);
}
void WriteReg(uint16 addr, uint8 v);
uint8 ReadRegOpenBus(uint16 addr, uint8 open_bus);

/* The A-bus bytes a DMA reads, as one pointer, when [a, a+count) lies in one memory: WRAM, or one 32 KiB half-bank of
 * ROM (LoROM). NULL otherwise (the byte-by-byte path then reads them). */
static const uint8_t *dma_abus_span(uint8_t bank, uint16_t a, uint32_t count) {
  if ((uint32_t)a + count > 0x10000u) return NULL;
  if (bank == 0x7E || bank == 0x7F) return &g_ram[((bank & 1) << 16) | a];
  if (bank == 0x70 || bank == 0x71) return &s_gsu_ram[a];
  if ((bank & 0x40) == 0 && a < 0x2000) return (uint32_t)a + count <= 0x2000u ? &g_ram[a] : NULL;
  if (a >= 0x8000) return RomPtr(((uint32_t)bank << 16) | a);   /* a..0xFFFF stays in this half-bank */
  return NULL;
}
static void vram_port_write(unsigned port, uint8_t v);   /* $2118 (0) / $2119 (1), as WriteReg */
static void cgram_port_write(uint8_t v);                  /* $2122, as WriteReg */

/* A mode-1 DMA to $2118/$2119 with VMAIN $80 (the address steps one word after the high byte, no translation): count
 * (even) bytes land as count / 2 words from the VRAM address, exactly as the port writes would land them, a word at
 * a time. src: the bytes, or (fixed: a fixed A-bus address, the game's VRAM fills) one byte for every write. */
static void vram_dma_words(const uint8_t *src, bool fixed, uint32_t count) {
  uint16_t a = hw.vmadd;
  for (uint32_t k = 0; k < count / 2; k++, a++) {
    const uint32_t b = (uint32_t)(a & 0x7FFF) * 2u;
    const uint8_t lo = fixed ? src[0] : src[2 * k], hi = fixed ? src[0] : src[2 * k + 1];
    if (g_ppu.vram[b] != lo || g_ppu.vram[b + 1] != hi) {
      g_ppu.vram[b] = lo;
      g_ppu.vram[b + 1] = hi;
      g_ppu.dirty4[b >> 5] = 1; g_ppu.dirty2[b >> 4] = 1; g_ppu.dirty4c[b >> 5] = 1; g_ppu.dirty2c[b >> 4] = 1;
      g_ppu.vram_changed[b >> 7] |= 1ull << ((b >> 1) & 63);
    }
  }
  hw.vmadd = a;
  if (count) {                                         /* the registers keep the last bytes written (WriteReg) */
    g_ppu.regs[0x18] = fixed ? src[0] : src[count - 2];
    g_ppu.regs[0x19] = fixed ? src[0] : src[count - 1];
  }
}

static void run_dma(uint8_t channels) {
  static const uint8_t pattern[8][4] = {{0,0,0,0},{0,1,0,1},{0,0,0,0},{0,0,1,1},{0,1,2,3},{0,1,0,1},{0,0,0,0},{0,0,1,1}};
  static const uint8_t pattern_len[8] = {1, 2, 2, 4, 4, 4, 2, 4};
  for (int c = 0; c < 8; c++) {
    if (!(channels & (1 << c))) continue;
    uint8_t *r = hw.dma[c];
    uint8_t dmap = r[0], bbad = r[1];
    uint16_t a = (uint16_t)(r[2] | (r[3] << 8));
    uint8_t bank = r[4];
    uint32_t count = (uint32_t)(r[5] | (r[6] << 8));
    if (count == 0) count = 0x10000;
    uint8_t mode = dmap & 7;
    int step = (dmap & 0x08) ? 0 : ((dmap & 0x10) ? -1 : 1);
    /* The transfers the game streams every frame -- OAM, VRAM, CGRAM from WRAM or ROM, address counting up -- go
     * straight to those memories, with exactly the port writes' effects (WriteReg's cases). */
    const uint8_t *src = (!(dmap & 0x80) && step == 1) ? dma_abus_span(bank, a, count) : NULL;
    /* VRAM from a fixed A-bus address (a fill), with VMAIN $80: word at a time */
    if (!(dmap & 0x80) && step == 0 && mode == 1 && bbad == 0x18 && (hw.vmain & 0x8F) == 0x80 && !(count & 1)) {
      const uint8_t *one = dma_abus_span(bank, a, 1);
      if (one) {
        vram_dma_words(one, true, count);
        hw.open_bus = one[0];
        r[5] = 0; r[6] = 0;
        continue;
      }
    }
    if (src && mode == 1 && bbad == 0x18 && (hw.vmain & 0x8F) == 0x80 && !(count & 1)) {
      vram_dma_words(src, false, count);
      hw.open_bus = src[count - 1];
      a = (uint16_t)(a + count);
      r[2] = (uint8_t)a; r[3] = (uint8_t)(a >> 8);
      r[5] = 0; r[6] = 0;
      continue;
    }
    if (src && ((mode == 0 && bbad == 0x04) || (mode == 1 && bbad == 0x18) || ((mode == 0 || mode == 2) && bbad == 0x22))) {
      if (bbad == 0x04) {
        uint32_t i = 0;
        /* the low table from an even address: the byte pairs land as they are (oam_write's latch) */
        if (!(hw.oamadd & 1)) {
          uint32_t room = hw.oamadd < 0x200 ? 0x200u - hw.oamadd : 0;
          uint32_t pairs = (count < room ? count : room) & ~1u;
          memcpy(&g_ppu.oam[hw.oamadd], src, pairs);
          hw.oamadd = (uint16_t)((hw.oamadd + pairs) & 0x3FF);
          i = pairs;
        }
        for (; i < count; i++) oam_write(src[i]);
      }
      else if (bbad == 0x22) for (uint32_t i = 0; i < count; i++) cgram_port_write(src[i]);
      else for (uint32_t i = 0; i < count; i++) vram_port_write(i & 1, src[i]);
      hw.open_bus = src[count - 1];
      a = (uint16_t)(a + count);
      r[2] = (uint8_t)a; r[3] = (uint8_t)(a >> 8);
      r[5] = 0; r[6] = 0;
      continue;
    }
#ifndef NATIVE_N64
    {
      static int s_dma_log = -1;              /* NATIVE_DMA_LOG=1: each DMA the fast paths above do not take */
      if (s_dma_log < 0) s_dma_log = getenv("NATIVE_DMA_LOG") != NULL;
      if (s_dma_log) {
        extern uint32_t g_native_frame;
        printf("DMA f=%u ch%d dmap=%02X bbad=%02X src=%02X:%04X count=%u vmain=%02X vmadd=%04X\n", (unsigned)g_native_frame,
               c, dmap, bbad, bank, a, (unsigned)count, hw.vmain, hw.vmadd);
      }
    }
#endif
    for (uint32_t i = 0; i < count; i++) {
      uint16_t b = (uint16_t)(0x2100 | (uint8_t)(bbad + pattern[mode][i % pattern_len[mode]]));
      if (dmap & 0x80) dma_abus_write(bank, a, ReadRegOpenBus(b, hw.open_bus));
      else WriteReg(b, dma_abus_read(bank, a));
      a = (uint16_t)(a + step);
    }
    r[2] = (uint8_t)a; r[3] = (uint8_t)(a >> 8);
    r[5] = 0; r[6] = 0;
  }
}

/* ---- HDMA (run by the frame builder, one step per visible line) ------------------------------------------------- */
/* Channel registers as the hardware keeps them: [2,3] A1T table start, [4] A1B bank, [5,6] DAS indirect address,
 * [7] DASB indirect bank, [8,9] A2A table address, [10] NTRL line counter. Each line: a channel due to transfer writes
 * its unit to the B bus, the counter counts down; at zero the next entry (and indirect address) is loaded. */
static bool s_hdma_active[8], s_hdma_xfer[8];

static uint8_t hdma_table_byte(uint8_t *r) {
  uint16_t a = (uint16_t)(r[8] | (r[9] << 8));
  uint8_t v = dma_abus_read(r[4], a);
  a++;
  r[8] = (uint8_t)a; r[9] = (uint8_t)(a >> 8);
  return v;
}
static void hdma_load_entry(int c) {
  uint8_t *r = hw.dma[c];
  r[10] = hdma_table_byte(r);
  if (r[0] & 0x40) { r[5] = hdma_table_byte(r); r[6] = hdma_table_byte(r); }
  if (r[10] == 0) s_hdma_active[c] = false;
  s_hdma_xfer[c] = true;
}
uint64_t native_hw_hdma_targets(void) {
  static const uint8_t pattern[8][4] = {{0,0,0,0},{0,1,0,1},{0,0,0,0},{0,0,1,1},{0,1,2,3},{0,1,0,1},{0,0,0,0},{0,0,1,1}};
  static const uint8_t pattern_len[8] = {1, 2, 2, 4, 4, 4, 2, 4};
  uint64_t m = 0;
  for (int c = 0; c < 8; c++) {
    if (!((hw.hdmaen >> c) & 1)) continue;
    const uint8_t mode = hw.dma[c][0] & 7, bbad = hw.dma[c][1];
    for (int j = 0; j < pattern_len[mode]; j++) {
      const uint8_t reg = (uint8_t)(bbad + pattern[mode][j]);
      if (reg < 64) m |= 1ull << reg;
      else m |= 1ull << 63;                            /* outside $2100-$213F: counted as "something" */
    }
  }
  return m;
}

bool native_hw_hdma_any(void) { return hw.hdmaen != 0; }
void native_hw_hdma_init(void) {
  for (int c = 0; c < 8; c++) {
    s_hdma_active[c] = (hw.hdmaen >> c) & 1;
    if (!s_hdma_active[c]) continue;
    uint8_t *r = hw.dma[c];
    r[8] = r[2]; r[9] = r[3];
    hdma_load_entry(c);
  }
}
void native_hw_hdma_line(void) {
  static const uint8_t pattern[8][4] = {{0,0,0,0},{0,1,0,1},{0,0,0,0},{0,0,1,1},{0,1,2,3},{0,1,0,1},{0,0,0,0},{0,0,1,1}};
  static const uint8_t pattern_len[8] = {1, 2, 2, 4, 4, 4, 2, 4};
  for (int c = 0; c < 8; c++) {
    if (!s_hdma_active[c]) continue;
    uint8_t *r = hw.dma[c];
    if (s_hdma_xfer[c]) {
      uint8_t mode = r[0] & 7;
      for (int j = 0; j < pattern_len[mode]; j++) {
        uint8_t v;
        if (r[0] & 0x40) {
          uint16_t a = (uint16_t)(r[5] | (r[6] << 8));
          v = dma_abus_read(r[7], a);
          a++;
          r[5] = (uint8_t)a; r[6] = (uint8_t)(a >> 8);
        } else {
          v = hdma_table_byte(r);
        }
        WriteReg((uint16_t)(0x2100 | (uint8_t)(r[1] + pattern[mode][j])), v);
      }
    }
    r[10] = (uint8_t)(r[10] - 1);
    s_hdma_xfer[c] = (r[10] & 0x80) != 0;
    if ((r[10] & 0x7F) == 0) hdma_load_entry(c);
  }
}

/* ---- the data ports DMA streams to (also WriteReg's cases) ---------------------------------------------------- */
static void vram_port_write(unsigned port, uint8_t v) {
  uint32_t b = vram_word_addr() * 2u + port;
  if (g_ppu.vram[b] != v) {
    g_ppu.vram[b] = v;
    g_ppu.dirty4[b >> 5] = 1; g_ppu.dirty2[b >> 4] = 1; g_ppu.dirty4c[b >> 5] = 1; g_ppu.dirty2c[b >> 4] = 1;
    g_ppu.vram_changed[b >> 7] |= 1ull << ((b >> 1) & 63);
  }
  if (((hw.vmain & 0x80) != 0) == (port != 0)) hw.vmadd = (uint16_t)(hw.vmadd + vram_step());
}
static void cgram_port_write(uint8_t v) {
  if (!hw.cg_high) { hw.cg_latch = v; hw.cg_high = true; }
  else { g_ppu.cgram[hw.cgadd * 2] = hw.cg_latch; g_ppu.cgram[hw.cgadd * 2 + 1] = v & 0x7F;
         hw.cgadd = (uint8_t)(hw.cgadd + 1); hw.cg_high = false; g_ppu.cgram_dirty = 1; }
}


/* ---- Super FX (GSU-1) I/O ($3000-$32FF) ------------------------------------------------------------------------ */
static uint8_t gsu_io_read(uint16_t a) {
  a = 0x3000u | (a & 0x3FFu);
  if (a >= 0x3100u) return 0;
  if (a <= 0x301Fu) return (uint8_t)(s_gsu.r[(a >> 1) & 15u] >> ((a & 1u) * 8u));
  switch (a) {
    case 0x3030: return (uint8_t)s_gsu.sfr;
    case 0x3031: { uint8_t v = (uint8_t)(s_gsu.sfr >> 8); s_gsu.sfr &= (uint16_t)~GSU_SFR_IRQ; s_gsu.irq_pending = false; return v; }
    case 0x3034: return s_gsu.pbr;
    case 0x3036: return s_gsu.rombr;
    case 0x303B: return s_gsu.vcr;
    case 0x303C: return s_gsu.rambr;
    case 0x303E: return (uint8_t)s_gsu.cbr;
    case 0x303F: return (uint8_t)(s_gsu.cbr >> 8);
    default: return 0;
  }
}

#ifndef NATIVE_N64
/* Measurement only (never the game's behaviour): SF_GSU_DUMP=<dir>,<first frame>,<last frame> writes each Super FX task
 * the 65816 starts in those frames to <dir>/t<frame>_<n>.bin (gsu_task_io.h: the registers, then the 64 KB Game Pak RAM)
 * and prints its PC time, for gsu_bench to replay on the N64. */
#include <time.h>
#include "gsu/gsu_task_io.h"
static struct { int on, first, last; char dir[256]; uint32_t frame, n; struct timespec t0; } s_rec = {-1};
static void gsu_task_record_begin(const GsuCore *g) {
  extern uint32_t g_native_frame;
  if (s_rec.on < 0) {
    const char *e = getenv("SF_GSU_DUMP");
    s_rec.on = e && sscanf(e, "%255[^,],%d,%d", s_rec.dir, &s_rec.first, &s_rec.last) == 3;
  }
  if (!s_rec.on || (int)g_native_frame < s_rec.first || (int)g_native_frame > s_rec.last) return;
  if (g_native_frame != s_rec.frame) { s_rec.frame = g_native_frame; s_rec.n = 0; }
  char path[300];
  snprintf(path, sizeof path, "%s/t%05u_%02u.bin", s_rec.dir, (unsigned)g_native_frame, (unsigned)s_rec.n++);
  FILE *f = fopen(path, "wb");
  if (f) {
    uint8_t regs[GSU_TASK_REG_BYTES];
    gsu_task_pack(g, regs);
    fwrite(regs, 1, sizeof regs, f);
    fwrite(s_gsu_ram, 1, sizeof s_gsu_ram, f);
    fclose(f);
  }
  clock_gettime(CLOCK_MONOTONIC, &s_rec.t0);
}
static void gsu_task_record_end(void) {
  extern uint32_t g_native_frame;
  if (s_rec.on <= 0 || (int)g_native_frame < s_rec.first || (int)g_native_frame > s_rec.last) return;
  struct timespec t1;
  clock_gettime(CLOCK_MONOTONIC, &t1);
  fprintf(stderr, "GSUT f=%u n=%u us=%ld\n", (unsigned)g_native_frame, (unsigned)s_rec.n - 1,
          (long)((t1.tv_sec - s_rec.t0.tv_sec) * 1000000L + (t1.tv_nsec - s_rec.t0.tv_nsec) / 1000));
}
#endif

static void gsu_io_write(uint16_t a, uint8_t v) {
  a = 0x3000u | (a & 0x3FFu);
  if (a >= 0x3100u) return;
  if (a <= 0x301Fu) {
    unsigned n = (a >> 1) & 15u;
    uint16_t q = s_gsu.r[n];
    s_gsu.r[n] = (uint16_t)((a & 1u) ? ((q & 0x00FFu) | ((uint16_t)v << 8)) : ((q & 0xFF00u) | v));
    if (n == 14u) gsu_update_rombuf(&s_gsu);
    if (a == 0x301Fu) {
      s_gsu.sfr |= GSU_SFR_G;
      s_gsu_tasks++;
#ifndef NATIVE_N64
      gsu_task_record_begin(&s_gsu);   /* measurement only: SF_GSU_DUMP=<dir>,<first frame>,<last frame> */
#endif
      gsu_run(&s_gsu);
#ifndef NATIVE_N64
      gsu_task_record_end();
#endif
    }
    return;
  }
  switch (a) {
    case 0x3030: { bool g = (s_gsu.sfr & GSU_SFR_G) != 0; s_gsu.sfr = (uint16_t)((s_gsu.sfr & 0xFF00u) | v); if (g && !(s_gsu.sfr & GSU_SFR_G)) s_gsu.cbr = 0; } break;
    case 0x3031: s_gsu.sfr = (uint16_t)((s_gsu.sfr & 0x00FFu) | ((uint16_t)v << 8)); break;
    case 0x3033: s_gsu.bramr = v & 1u; break;
    case 0x3034: s_gsu.pbr = v & 0x7Fu; break;
    case 0x3037: s_gsu.cfgr = v & 0xA0u; break;
    case 0x3038: s_gsu.scbr = v; break;
    case 0x3039: s_gsu.clsr = v & 1u; break;
    case 0x303A: s_gsu.scmr = v & 0x3Fu; break;
    default: break;
  }
}

/* ---- register writes -------------------------------------------------------------------------------------------- */
void WriteReg(uint16 addr, uint8 v) {
  native_stack_probe();
  hw.open_bus = v;
  if (addr >= 0x2100 && addr <= 0x21FF) {
    uint8_t n = (uint8_t)addr;
    if (n < 0x40) g_ppu.regs[n] = v;
    switch (addr) {
      case 0x2102: hw.oam_reload = (uint16_t)((hw.oam_reload & 0x100) | v); hw.oamadd = (uint16_t)(hw.oam_reload << 1); return;
      case 0x2103: hw.oam_reload = (uint16_t)((hw.oam_reload & 0xFF) | ((v & 1) << 8)); hw.oamadd = (uint16_t)(hw.oam_reload << 1); return;
      case 0x2104: oam_write(v); return;
      case 0x2115: hw.vmain = v; return;
      case 0x2116: hw.vmadd = (uint16_t)((hw.vmadd & 0xFF00) | v); vram_prefetch(); return;
      case 0x2117: hw.vmadd = (uint16_t)((hw.vmadd & 0x00FF) | (v << 8)); vram_prefetch(); return;
      case 0x2118: case 0x2119: vram_port_write(addr & 1u, v); return;
      /* BGnHOFS / BGnVOFS through the shared BGOFS latches (as snesrecomp's ppu.c); mode 7 is never used here. */
      case 0x210D: case 0x210F: case 0x2111: case 0x2113:
        g_ppu.hofs[(addr - 0x210D) >> 1] =
            (uint16_t)(((v << 8) | (g_ppu.scroll_prev & 0xF8) | (g_ppu.scroll_prev2 & 7)) & 0x3FF);
        g_ppu.scroll_prev = v; g_ppu.scroll_prev2 = v;
        return;
      case 0x210E: case 0x2110: case 0x2112: case 0x2114:
        g_ppu.vofs[(addr - 0x210E) >> 1] = (uint16_t)(((v << 8) | g_ppu.scroll_prev) & 0x3FF);
        g_ppu.scroll_prev = v;
        return;
      case 0x2132:                      /* COLDATA: bits 5/6/7 pick R/G/B, bits 0-4 the intensity */
        if (v & 0x20) g_ppu.fixed[0] = v & 0x1F;
        if (v & 0x40) g_ppu.fixed[1] = v & 0x1F;
        if (v & 0x80) g_ppu.fixed[2] = v & 0x1F;
        return;
      case 0x211B: hw.m7a = (int16_t)((v << 8) | hw.m7_latch); hw.m7_latch = v; return;
      case 0x211C: hw.m7b = (int8_t)v; hw.m7_latch = v; return;
      case 0x2121: hw.cgadd = v; hw.cg_high = false; return;
      case 0x2122: cgram_port_write(v); return;
      case 0x2140: case 0x2141: case 0x2142: case 0x2143: apu_port_write((uint8_t)(addr & 3), v); return;
      case 0x2180: g_ram[hw.wmadd] = v; hw.wmadd = (hw.wmadd + 1) & 0x1FFFF; return;
      case 0x2181: hw.wmadd = (hw.wmadd & 0x1FF00) | v; return;
      case 0x2182: hw.wmadd = (hw.wmadd & 0x100FF) | ((uint32_t)v << 8); return;
      case 0x2183: hw.wmadd = (hw.wmadd & 0x0FFFF) | ((uint32_t)(v & 1) << 16); return;
    }
    if (n <= 0x33) return;              /* every other PPU register: stored above, read by the renderer */
    stop_reg("write to", addr, v);
  }
  if (addr >= 0x3000 && addr <= 0x32FF) { gsu_io_write(addr, v); return; }
  if (addr >= 0x4300 && addr <= 0x437F) { hw.dma[(addr >> 4) & 7][addr & 0xF] = v; return; }
  switch (addr) {
    case 0x4016: case 0x4017: return;                /* joypad latch: the game reads the auto-joypad registers */
    case 0x4200: hw.nmitimen = v; return;
    case 0x4201: hw.wrio = v; return;
    case 0x4202: hw.wrmpya = v; return;
    case 0x4203: hw.multiply_result = (uint16_t)(hw.wrmpya * v); return;
    case 0x4204: hw.divide_a = (uint16_t)((hw.divide_a & 0xFF00) | v); return;
    case 0x4205: hw.divide_a = (uint16_t)((hw.divide_a & 0x00FF) | (v << 8)); return;
    case 0x4206:
      if (v == 0) { hw.divide_result = 0xFFFF; hw.multiply_result = hw.divide_a; }
      else { hw.divide_result = (uint16_t)(hw.divide_a / v); hw.multiply_result = (uint16_t)(hw.divide_a % v); }
      return;
    case 0x4207: case 0x4208: case 0x4209: case 0x420A: return;   /* H/V IRQ times: the game takes no IRQ */
    case 0x420B: run_dma(v); return;
    case 0x420C: hw.hdmaen = v; return;
    case 0x420D: g_memsel = v & 1; return;
  }
  stop_reg("write to", addr, v);
}

void WriteRegWord(uint16 addr, uint16 v) {
  WriteReg(addr, (uint8_t)v);
  WriteReg((uint16_t)(addr + 1), (uint8_t)(v >> 8));
}

/* ---- register reads --------------------------------------------------------------------------------------------- */
uint8 ReadRegOpenBus(uint16 addr, uint8 open_bus) {
  uint8_t v;
  switch (addr) {
    case 0x2134: { int32_t r = (int32_t)hw.m7a * hw.m7b; v = (uint8_t)r; break; }
    case 0x2135: { int32_t r = (int32_t)hw.m7a * hw.m7b; v = (uint8_t)(r >> 8); break; }
    case 0x2136: { int32_t r = (int32_t)hw.m7a * hw.m7b; v = (uint8_t)(r >> 16); break; }
    /* SLHV: latch the H/V counters. No beam here: the counter starts each frame at line 0 (native_hw_frame_begin) and
     * a latch moves it one line on. Passing line 261 is the end of the frame: the game waits for the frame's interrupts
     * there, as at a WAI. A raster wait inside a frame ($03:BD8D: latch until line $16DB) costs nothing; a loop that
     * waits for the same line again ($02:EFA5, the pause screen: line 100, then the pad) takes one frame a pass, as on
     * the console. */
    case 0x2137:
      if (++hw.vcount >= 262u) {
        hw.vcount = 0;
        extern void native_beam_frame_end(uint32_t resume_pc24);
        native_beam_frame_end(((uint32_t)g_cpu.PB << 16) | 0x2137u);
      }
      hw.hcount = (uint16_t)((hw.hcount + 7u) % 340u); hw.vcount_hi = false; hw.hcount_hi = false; v = open_bus; break;
    case 0x2138: v = oam_read(); break;
    case 0x2139: v = (uint8_t)hw.vram_read_latch; if (!(hw.vmain & 0x80)) { vram_prefetch(); hw.vmadd = (uint16_t)(hw.vmadd + vram_step()); } break;
    case 0x213A: v = (uint8_t)(hw.vram_read_latch >> 8); if (hw.vmain & 0x80) { vram_prefetch(); hw.vmadd = (uint16_t)(hw.vmadd + vram_step()); } break;
    case 0x213B:
      v = hw.cg_high ? g_ppu.cgram[hw.cgadd * 2 + 1] : g_ppu.cgram[hw.cgadd * 2];
      if (hw.cg_high) hw.cgadd = (uint8_t)(hw.cgadd + 1);
      hw.cg_high = !hw.cg_high;
      break;
    case 0x213C: v = hw.hcount_hi ? (uint8_t)((hw.hcount >> 8) & 1u) : (uint8_t)(hw.hcount & 0xFFu); hw.hcount_hi = !hw.hcount_hi; break;  /* OPHCT */
    case 0x213D: v = hw.vcount_hi ? (uint8_t)((hw.vcount >> 8) & 1u) : (uint8_t)(hw.vcount & 0xFFu); hw.vcount_hi = !hw.vcount_hi; break;  /* OPVCT */
    case 0x213E: v = 0x01; break;            /* STAT77: PPU1 version 1 */
    case 0x213F: v = (uint8_t)(0x03 | (hw.field ? 0x80 : 0)); break;   /* STAT78: PPU2 version 3, NTSC, field */
    case 0x2140: case 0x2141: case 0x2142: case 0x2143: v = apu_port_read((uint8_t)(addr & 3)); break;
    case 0x2180: v = g_ram[hw.wmadd]; hw.wmadd = (hw.wmadd + 1) & 0x1FFFF; break;
    case 0x4210: v = (uint8_t)(0x02 | (hw.rdnmi_pending ? 0x80 : 0) | (open_bus & 0x70)); hw.rdnmi_pending = false; break;
    case 0x4211: v = (uint8_t)((hw.timeup_pending ? 0x80 : 0) | (open_bus & 0x7F)); hw.timeup_pending = false; break;                     /* no IRQ is ever raised */
    /* HVBJOY. Bit 0: the auto-joypad read runs for ~3 lines from the start of vblank. With no beam here, the read of
     * a frame is in progress until one $4212 read has seen it, and done after: a loop waiting for it to start and then
     * end ($03:CBD7/$03:CBDE) sees one of each and takes this frame's pads, a later wait for it to start takes the next
     * frame (wait_poll). */
    case 0x4212: v = (uint8_t)((hw.in_vblank ? 0x80 : 0) | (hw.joy_busy ? 0x01 : 0) | (open_bus & 0x3E)); hw.joy_busy = false; break;
    case 0x4213: v = hw.wrio; break;
    case 0x4214: v = (uint8_t)hw.divide_result; break;
    case 0x4215: v = (uint8_t)(hw.divide_result >> 8); break;
    case 0x4216: v = (uint8_t)hw.multiply_result; break;
    case 0x4217: v = (uint8_t)(hw.multiply_result >> 8); break;
    case 0x4218: case 0x421A: case 0x421C: case 0x421E: v = (uint8_t)hw.joy[(addr - 0x4218) >> 1]; break;
    case 0x4219: case 0x421B: case 0x421D: case 0x421F: v = (uint8_t)(hw.joy[(addr - 0x4219) >> 1] >> 8); break;
    default:
      if (addr >= 0x3000 && addr <= 0x32FF) { v = gsu_io_read(addr); break; }
      if (addr >= 0x4300 && addr <= 0x437F) { v = hw.dma[(addr >> 4) & 7][addr & 0xF]; break; }
      stop_reg("read of", addr, -1);
      v = open_bus;
  }
  hw.open_bus = v;
  return v;
}

uint16 ReadRegWord(uint16 addr) {
  uint8_t lo = ReadRegOpenBus(addr, hw.open_bus);
  uint8_t hi = ReadRegOpenBus((uint16_t)(addr + 1), lo);
  return (uint16_t)(lo | (hi << 8));
}

/* ---- the cartridge hooks cpu_state.c references (only reached with an emulated cartridge, never here) ----------- */
void cart_note_cpu_bus(Cart *cart, uint8_t bank, uint16_t addr) { (void)cart; (void)bank; (void)addr; }
uint8_t *cart_getRomPtr(Cart *cart, uint8_t bank, uint16_t addr) { (void)cart; return RomPtr(((uint32_t)bank << 16) | addr); }
uint8_t cart_read(Cart *cart, uint8_t bank, uint16_t addr) { (void)cart; stop_reg("cartridge read", addr, bank); return 0; }
void cart_write(Cart *cart, uint8_t bank, uint16_t addr, uint8_t v) { (void)cart; (void)bank; stop_reg("cartridge write", addr, v); }

/* ---- the APU stand-in's diagnostics hooks: silent ------------------------------------------------------------- */
void audio_trace_on_sample(int16_t l, int16_t r, int dropped, uint32_t ring_fill) { (void)l; (void)r; (void)dropped; (void)ring_fill; }
void audio_trace_on_reg_write(uint8_t a, uint8_t v) { (void)a; (void)v; }
void audio_trace_on_consume(uint64_t i, uint32_t c, uint32_t a) { (void)i; (void)c; (void)a; }
void audio_trace_on_cpu_port_apply(uint8_t p, uint8_t v) { (void)p; (void)v; }
void audio_trace_on_spc_port_read(uint8_t p, uint8_t v) { (void)p; (void)v; }
void audio_trace_on_spc_port_write(uint8_t p, uint8_t v) { (void)p; (void)v; }
struct DspShadow *dsp_shadow_create(void) { return NULL; }
void dsp_shadow_free(struct DspShadow *sh) { (void)sh; }
void dsp_shadow_process(struct DspShadow *sh, struct Dsp *dsp, int l, int r, int *ol, int *or_) {
  (void)sh; (void)dsp; (void)l; (void)r; (void)ol; (void)or_;
}

/* ---- frame model ------------------------------------------------------------------------------------------------ */
static uint16_t snes_joy_word(uint16_t pad) {
  /* pad: bit0 B, 1 Y, 2 Select, 3 Start, 4 Up, 5 Down, 6 Left, 7 Right, 8 A, 9 X, 10 L, 11 R (snesrecomp's order);
   * $4218: bit15 B, 14 Y, 13 Select, 12 Start, 11 Up, 10 Down, 9 Left, 8 Right, 7 A, 6 X, 5 L, 4 R. */
  uint16_t w = 0;
  for (int i = 0; i < 12; i++) if (pad & (1u << i)) w |= (uint16_t)(0x8000u >> i);
  return w;
}

void native_hw_frame_begin(uint16_t pad1, uint16_t pad2) {
  hw.joy[0] = (hw.nmitimen & 1) ? snes_joy_word(pad1) : 0;
  hw.joy[1] = (hw.nmitimen & 1) ? snes_joy_word(pad2) : 0;
  hw.rdnmi_pending = true;
  hw.joy_busy = (hw.nmitimen & 1) != 0;
  hw.vcount = 0;   /* the beam model: each frame starts at line 0 (see SLHV) */
  if (hw.nmitimen & 0x30) hw.timeup_pending = true;
  hw.field = !hw.field;
  if (!(g_ppu.regs[0x00] & 0x80)) hw.oamadd = (uint16_t)(hw.oam_reload << 1);   /* OAM address reload at vblank */
}
void native_hw_set_vblank(bool on) { hw.in_vblank = on; }

#ifndef NATIVE_N64
/* PC: the SPC700 stand-in marks each address it runs an instruction from (snesrecomp's spc.c, SNESRECOMP_SPC_COVERAGE);
 * NATIVE_SPC_COVERAGE=<file> writes the 64 KB map at the end of the run (pc_main.c): the driver analysis's check. */
uint8_t g_spc_coverage[0x10000];
void native_hw_spc_coverage_dump(void) {
  const char *path = getenv("NATIVE_SPC_COVERAGE");
  if (!path) return;
  FILE *f = fopen(path, "wb");
  if (f) { fwrite(g_spc_coverage, 1, sizeof g_spc_coverage, f); fclose(f); }
}
/* PC, with the SPC700 stand-in (--apu-spc) and NATIVE_ARAM_CHECK=1: once, at the first frame after the upload jumped,
 * the bytes the upload wrote against the stand-in's RAM (the boot ROM really ran there). */
void native_hw_aram_check(void) {
  static bool dumped;
  const char *dump = getenv("NATIVE_ARAM_DUMP");   /* write the uploaded ARAM to this file once (analysis only) */
  if (dump && !dumped && g_aram_entry >= 0) {
    FILE *f = fopen(dump, "wb");
    if (f) { fwrite(g_aram, 1, sizeof g_aram, f); fclose(f); }
    printf("ARAM dump %s entry %04X\n", dump, (unsigned)g_aram_entry);
    dumped = true;
  }
  static bool done;
  if (done || g_aram_entry < 0 || g_native_apu_mode != NATIVE_APU_SPC || !getenv("NATIVE_ARAM_CHECK")) return;
  done = true;
  extern uint32_t g_native_frame;
  unsigned n = 0, bad = 0;
  for (unsigned a = 0; a < 0x10000; a++) {
    if (!((s_aram_written[a >> 3] >> (a & 7)) & 1)) continue;
    n++;
    if (g_aram[a] != hw.apu->ram[a]) {
      if (bad < 20) printf("ARAM $%04X: upload %02X stand-in %02X\n", a, g_aram[a], hw.apu->ram[a]);
      bad++;
    }
  }
  printf("ARAM f=%u: the upload wrote %u bytes, entry $%04X; %u differ from the stand-in's RAM\n",
         (unsigned)g_native_frame, n, (unsigned)g_aram_entry, bad);
}
#endif
bool native_hw_nmi_enabled(void) { return (hw.nmitimen & 0x80) != 0; }
bool native_hw_irq_enabled(void) { return (hw.nmitimen & 0x30) != 0; }
uint8_t *native_hw_vram(void) { return g_ppu.vram; }
uint8_t *native_hw_cgram(void) { return g_ppu.cgram; }
uint8_t *native_hw_oam(void) { return g_ppu.oam; }
uint8_t native_hw_inidisp(void) { return g_ppu.regs[0x00]; }
uint8_t *native_hw_ppu_regs(void) { return g_ppu.regs; }

void native_hw_reset(void) {
  memset(&hw, 0, sizeof hw);
  memset(&g_ppu, 0, sizeof g_ppu);
  memset(g_ppu.dirty4, 1, sizeof g_ppu.dirty4);
  memset(g_ppu.dirty2, 1, sizeof g_ppu.dirty2);
  memset(g_ppu.dirty4c, 1, sizeof g_ppu.dirty4c);
  g_ppu.cgram_dirty = 1;
  memset(g_ppu.dirty2c, 1, sizeof g_ppu.dirty2c);
  memset(g_ram, 0, sizeof g_ram);
  memset(s_gsu_ram, 0, sizeof s_gsu_ram);
  g_sram = s_gsu_ram;
  g_sram_size = (int)sizeof(s_gsu_ram);
  if (g_rom) gsu_reset(&s_gsu, g_rom, g_rom_size, s_gsu_ram, (uint32_t)sizeof(s_gsu_ram));
  s_gsu_tasks = 0;           /* snesrecomp's hard reset (bsnes entropy None) */
  memset(g_aram, 0, sizeof g_aram);
  memset(s_aram_written, 0, sizeof s_aram_written);
  memset(s_cpu_port, 0, sizeof s_cpu_port);
  s_ipl = IPL_WAIT_KICK;
  s_ipl_pending = false;
  g_aram_entry = -1;
  g_ppu.regs[0x00] = 0x80;
  s_port_out[0] = 0xAA; s_port_out[1] = 0xBB; s_port_out[2] = 0; s_port_out[3] = 0;   /* the IPL ROM's ready signal */
  if (g_native_apu_mode == NATIVE_APU_NATIVE) native_apu_reset();
#ifndef NATIVE_NO_SPC
  if (g_native_apu_mode == NATIVE_APU_SPC) {
    hw.apu = apu_init();
    if (!hw.apu) NATIVE_STOP("apu_init failed");
    apu_reset(hw.apu);
  }
#endif
}

#ifdef NATIVE_MEASURE_NO_DSP
/* Measurement only (never a playable build): the S-DSP's sample step replaced by nothing, to time the SPC700 alone.
 * apu.o is compiled with -Ddsp_cycle=native_measure_no_dsp_cycle in that build. */
struct Dsp;
void native_measure_no_dsp_cycle(struct Dsp *dsp) { (void)dsp; }
#endif

/* $1F:D330: strategy epilogue after $1F:D26B's PHA;RTL computed call (SEP #$20; LDA $14CB; PLP; RTL).
 * Restores P from $1F:D26B's PHP and pops $1F:D26B's 3-byte JSL return frame cleanly back to $1F:D26B's caller. */
RecompReturn sf_hle_1fd330(CpuState *cpu) {
  cpu->P = (uint8_t)(cpu->P | 0x20u);
  cpu_p_to_mirrors(cpu);
  uint8_t a = cpu_read8(cpu, cpu->DB, 0x14C9u);
  cpu->A = (uint16_t)((cpu->A & 0xFF00u) | a);
  cpu->S = (uint16_t)(cpu->S + 1u);
  cpu->P = cpu_read8(cpu, 0x00, cpu->S);
  cpu_p_to_mirrors(cpu);
  cpu->S = (uint16_t)(cpu->S + 3u);
  return RECOMP_RETURN_NORMAL;
}

static void sf_push_jsl_frame(CpuState *cpu, uint8_t bank, uint16_t ret_minus1) {
  cpu_write8(cpu, 0x00, cpu->S, bank); cpu->S = (uint16_t)(cpu->S - 1u);
  cpu_write8(cpu, 0x00, cpu->S, (uint8_t)(ret_minus1 >> 8)); cpu->S = (uint16_t)(cpu->S - 1u);
  cpu_write8(cpu, 0x00, cpu->S, (uint8_t)ret_minus1); cpu->S = (uint16_t)(cpu->S - 1u);
}

extern RecompReturn sf_script_dispatch_M0X0(CpuState *cpu);

RecompReturn sf_hle_03ee84(CpuState *cpu) {
  uint16_t x = cpu->Y;
  uint8_t bank = cpu_read8(cpu, cpu->DB, (uint16_t)(0x8003u + x));
  uint16_t addr = (uint16_t)(cpu_read16(cpu, cpu->DB, (uint16_t)(0x8001u + x)) + 1u);
  cpu->X = cpu_read16(cpu, cpu->DB, 0x16F7u);
  cpu->DB = 0x00;
  cpu->P = (uint8_t)(cpu->P | 0x20u);
  cpu_p_to_mirrors(cpu);
  sf_push_jsl_frame(cpu, 0x03, 0xEEDAu);
  native_dispatch(cpu, ((uint32_t)bank << 16) | addr, "03:EEC0 script call");
  cpu->P = (uint8_t)(cpu->P & ~0x30u);
  cpu_p_to_mirrors(cpu);
  cpu->X = (uint16_t)(x + 4u);
  cpu->PB = 0x03;
  cpu->host_return_valid = 2;
  return sf_script_dispatch_M0X0(cpu);
}

RecompReturn sf_hle_03f3a1(CpuState *cpu) {
  uint16_t x = cpu->Y;
  uint8_t bank = cpu_read8(cpu, cpu->DB, (uint16_t)(0x8003u + x));
  uint16_t addr = cpu_read16(cpu, cpu->DB, (uint16_t)(0x8001u + x));
  cpu->DB = 0x00;
  cpu->P = (uint8_t)(cpu->P | 0x20u);
  cpu_p_to_mirrors(cpu);
  sf_push_jsl_frame(cpu, 0x03, 0xF3FDu);
  native_dispatch(cpu, ((uint32_t)bank << 16) | addr, "03:F3DD script call");
  bool carry = (cpu->_flag_C != 0);
  cpu->DB = cpu_read8(cpu, cpu->DB, 0x1FF4u);
  cpu->P = (uint8_t)(cpu->P & ~0x30u);
  cpu_p_to_mirrors(cpu);
  if (carry) {
    cpu->X = cpu_read16(cpu, cpu->DB, (uint16_t)(0x8004u + x));
    cpu->PB = 0x03;
    cpu->host_return_valid = 2;
    return sf_script_dispatch_M0X0(cpu);
  }
  cpu->X = (uint16_t)(x + 6u);
  cpu_write16(cpu, cpu->DB, 0x16FDu, cpu->X);
  cpu->A = 1;
  cpu_write16(cpu, cpu->DB, 0x16FBu, 1);
  cpu->S = (uint16_t)(cpu->S + 2u); /* RTS */
  return RECOMP_RETURN_NORMAL;
}

RecompReturn sf_hle_03f521(CpuState *cpu) {
  cpu->P = (uint8_t)(cpu->P & ~0x30u);
  cpu_p_to_mirrors(cpu);
  uint16_t x = cpu_read16(cpu, cpu->DB, 0x1741u);
  for (;;) {
    uint16_t w0 = cpu_read16(cpu, 0x03, (uint16_t)(0xAC42u + x));
    cpu_write16(cpu, 0x00, 0x0002u, w0);
    uint16_t w1 = cpu_read16(cpu, 0x03, (uint16_t)(0xAC43u + x));
    cpu_write16(cpu, 0x00, 0x0004u, w1);
    if ((w0 | w1) == 0) break;
    uint8_t bank = (uint8_t)w0;
    uint16_t addr = w1;
    cpu->P = (uint8_t)(cpu->P | 0x20u);
    cpu_p_to_mirrors(cpu);
    sf_push_jsl_frame(cpu, 0x03, 0xF587u);
    native_dispatch(cpu, ((uint32_t)bank << 16) | addr, "03:F55D init call");
    cpu->P = (uint8_t)(cpu->P & ~0x20u);
    cpu_p_to_mirrors(cpu);
    x = (uint16_t)(x + 3u);
  }
  cpu->X = x;
  cpu->S = (uint16_t)(cpu->S + 3u); /* RTL */
  return RECOMP_RETURN_NORMAL;
}

/* $04:9DB4: path-bytecode computed 24-bit call into $04:(A3FF+$28,X), then restores X/DB/P, stores A->$28,X, JMP $04:805F. */
RecompReturn sf_hle_049db4(CpuState *cpu) {
  cpu_mirrors_to_p(cpu);
  uint16_t saved_x = cpu->X;
  uint8_t saved_db = cpu->DB;
  uint8_t saved_p = cpu->P;
  uint16_t addr = (uint16_t)(cpu_read16(cpu, 0x00, (uint16_t)(cpu->D + 0x28u + saved_x)) + 0xA414u);   /* Rev 2: ADC #$A413 at $04:9DC9, and RTL adds 1 */
  cpu->DB = 0x7E;
  cpu->P = (uint8_t)(cpu->P | 0x20u);
  cpu_p_to_mirrors(cpu);
  sf_push_jsl_frame(cpu, 0x04, 0x9DD3u);
  native_dispatch(cpu, 0x040000u | addr, "04:9DB8 path call");
  cpu->P = saved_p;
  cpu_p_to_mirrors(cpu);
  cpu->DB = saved_db;
  cpu->X = saved_x;
  cpu->P = (uint8_t)(cpu->P & ~0x20u);
  cpu_p_to_mirrors(cpu);
  cpu_write16(cpu, 0x00, (uint16_t)(cpu->D + 0x28u + saved_x), cpu->A);
  cpu->P = (uint8_t)(cpu->P | 0x20u);
  cpu_p_to_mirrors(cpu);
  cpu_tailcall_inherit_return_context(cpu->S, 0);
  RecompReturn r = native_dispatch(cpu, 0x04805Fu, "04:9DDD -> 04:805F");
  return (r > 0) ? (RecompReturn)((int)r - 1) : r;
}

/* $0B:ADA4: return epilogue after $0B:ADA3 PHA;RTL call (PLX; PLY; continue at $0B:ADA6). */
RecompReturn sf_hle_0bada4(CpuState *cpu) {
  cpu->S = (uint16_t)(cpu->S + 1u); uint8_t xl = cpu_read8(cpu, 0x00, cpu->S);
  cpu->S = (uint16_t)(cpu->S + 1u); uint8_t xh = cpu_read8(cpu, 0x00, cpu->S);
  cpu->X = (uint16_t)(xl | ((uint16_t)xh << 8));
  cpu->S = (uint16_t)(cpu->S + 1u); uint8_t yl = cpu_read8(cpu, 0x00, cpu->S);
  cpu->S = (uint16_t)(cpu->S + 1u); uint8_t yh = cpu_read8(cpu, 0x00, cpu->S);
  cpu->Y = (uint16_t)(yl | ((uint16_t)yh << 8));
  cpu_tailcall_inherit_return_context(cpu->S, 0);
  RecompReturn r = native_dispatch(cpu, 0x0BADA6u, "0B:ADA4 -> 0B:ADA6");
  return (r > 0) ? (RecompReturn)((int)r - 1) : r;
}
