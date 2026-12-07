/* gsu_rt.h -- Nintendo GSU-1 / Super FX static-recompiled runtime (PC & N64).
 *
 * Architectural semantics match snesrecomp/runner/src/snes/superfx.c bit-for-bit:
 * 16x 16-bit registers, SFR flags, 2-slot 8-pixel planar cache, RAM byte-swap
 * XOR (ramaddr ^ 1), R14 ROM buffer prefetch, and POR color/dither rules.
 * Runs synchronously from STX $301E until STOP (valid whenever SCMR.RON|RAN
 * locks the 65816 out of ROM and Game Pak RAM, as in Star Fox). */
#ifndef STARFOX_GSU_RT_H
#define STARFOX_GSU_RT_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

enum {
  GSU_SFR_Z    = 1u << 1,
  GSU_SFR_CY   = 1u << 2,
  GSU_SFR_S    = 1u << 3,
  GSU_SFR_OV   = 1u << 4,
  GSU_SFR_G    = 1u << 5,
  GSU_SFR_R    = 1u << 6,
  GSU_SFR_ALT1 = 1u << 8,
  GSU_SFR_ALT2 = 1u << 9,
  GSU_SFR_B    = 1u << 12,
  GSU_SFR_IRQ  = 1u << 15,
};

typedef struct GsuPixelCache {
  uint16_t offset;
  uint8_t bitpend;
  uint8_t data[8];
} GsuPixelCache;

typedef struct GsuCore {
  const uint8_t *rom;
  uint32_t rom_mask;
  uint8_t *ram;
  uint32_t ram_mask;

  uint16_t r[16];
  uint16_t sfr;
  uint8_t pbr, rombr, rambr;
  uint16_t cbr;
  uint8_t scbr, scmr, colr, por, bramr, vcr, cfgr, clsr;
  uint16_t ramaddr;
  uint8_t romdr;
  bool irq_pending;
  GsuPixelCache pixel[2];
} GsuCore;

/* Implemented by the host (stops loudly on any uncompiled indirect jump target). */
_Noreturn void gsu_stop(GsuCore *g, uint8_t pbr, uint16_t pc, const char *why, unsigned v);

/* Generated entry point (gsu/gen/gsu_code.c, ROM-derived, never committed). */
void gsu_run(GsuCore *g);

static inline void gsu_reset(GsuCore *g, const uint8_t *rom, uint32_t rom_size,
                             uint8_t *ram, uint32_t ram_size) {
  memset(g, 0, sizeof(*g));
  g->rom = rom;
  g->rom_mask = rom_size - 1u;
  g->ram = ram;
  g->ram_mask = ram_size - 1u;
  g->vcr = 4;
  g->pixel[0].offset = g->pixel[1].offset = 0xFFFFu;
}

static inline uint8_t gsu_bus_read(const GsuCore *g, uint32_t a) {
  if ((a & 0xC00000u) == 0u) {
    uint32_t p = (((a & 0x3F0000u) >> 1) | (a & 0x7FFFu)) & g->rom_mask;
    return g->rom[p];
  }
  if ((a & 0xE00000u) == 0x400000u)
    return g->rom[a & g->rom_mask];
  if ((a & 0xFE0000u) == 0x700000u)
    return g->ram[a & g->ram_mask];
  return 0;
}

static inline void gsu_ram_w8(GsuCore *g, uint16_t a, uint8_t v) {
  uint32_t off = (((uint32_t)(g->rambr & 1u) << 16) | a) & g->ram_mask;
  g->ram[off] = v;
}

static inline uint8_t gsu_ram_r8(const GsuCore *g, uint16_t a) {
  uint32_t off = (((uint32_t)(g->rambr & 1u) << 16) | a) & g->ram_mask;
  return g->ram[off];
}

static inline uint16_t gsu_ram_r16(const GsuCore *g, uint16_t a) {
  return (uint16_t)gsu_ram_r8(g, a) | ((uint16_t)gsu_ram_r8(g, (uint16_t)(a ^ 1u)) << 8);
}

static inline void gsu_ram_w16(GsuCore *g, uint16_t a, uint16_t v) {
  gsu_ram_w8(g, a, (uint8_t)v);
  gsu_ram_w8(g, (uint16_t)(a ^ 1u), (uint8_t)(v >> 8));
}

static inline void gsu_update_rombuf(GsuCore *g) {
  g->romdr = gsu_bus_read(g, ((uint32_t)g->rombr << 16) | g->r[14]);
}

static inline uint8_t gsu_color(const GsuCore *g, uint8_t s) {
  if (g->por & 4u) return (uint8_t)((g->colr & 0xF0u) | (s >> 4));
  if (g->por & 8u) return (uint8_t)((g->colr & 0xF0u) | (s & 15u));
  return s;
}

static inline unsigned gsu_bpp(const GsuCore *g) {
  static const uint8_t k[4] = {2, 4, 4, 8};
  return k[g->scmr & 3u];
}

static inline uint32_t gsu_pixel_addr(const GsuCore *g, uint8_t x, uint8_t y) {
  unsigned ht = (g->por & 0x10u) ? 3u : ((((g->scmr >> 5) & 1u) << 1) | ((g->scmr >> 2) & 1u));
  uint32_t ch;
  switch (ht) {
    case 0: ch = ((x & 0xF8u) << 1) + ((y & 0xF8u) >> 3); break;
    case 1: ch = ((x & 0xF8u) << 1) + ((x & 0xF8u) >> 1) + ((y & 0xF8u) >> 3); break;
    case 2: ch = ((x & 0xF8u) << 1) + (x & 0xF8u) + ((y & 0xF8u) >> 3); break;
    default: ch = ((y & 0x80u) << 2) + ((x & 0x80u) << 1) + ((y & 0x78u) << 1) + ((x & 0x78u) >> 3); break;
  }
  return ch * (gsu_bpp(g) << 3) + ((uint32_t)g->scbr << 10) + ((y & 7u) * 2u);
}

static inline void gsu_flush_pixel(GsuCore *g, GsuPixelCache *p) {
  if (!p->bitpend) return;
  uint8_t x0 = (uint8_t)(p->offset << 3), y = (uint8_t)(p->offset >> 5);
  uint32_t a = gsu_pixel_addr(g, x0, y);
  unsigned nb = gsu_bpp(g);
  uint8_t mask = p->bitpend;
  for (unsigned n = 0; n < nb; n++) {
    uint32_t by = ((n >> 1) << 4) + (n & 1u);
    uint8_t d = 0;
    for (unsigned x = 0; x < 8; x++) d |= (uint8_t)(((p->data[x] >> n) & 1u) << x);
    uint32_t off = (a + by) & g->ram_mask;
    if (mask != 0xFFu) d = (uint8_t)((d & mask) | (g->ram[off] & (uint8_t)~mask));
    g->ram[off] = d;
  }
  p->bitpend = 0;
}

static inline void gsu_plot(GsuCore *g) {
  uint8_t x = (uint8_t)g->r[1], y = (uint8_t)g->r[2];
  bool transp = false;
  if (!(g->por & 1u)) {
    if ((g->scmr & 3u) == 3u) {
      if ((g->por & 8u) ? !(g->colr & 15u) : !g->colr) transp = true;
    } else if (!(g->colr & 15u)) {
      transp = true;
    }
  }
  if (!transp) {
    uint8_t c = g->colr;
    if ((g->por & 2u) && (g->scmr & 3u) != 3u) {
      if ((x ^ y) & 1u) c >>= 4;
      c &= 15u;
    }
    uint16_t off = (uint16_t)(((uint16_t)y << 5) | (x >> 3));
    if (off != g->pixel[0].offset) {
      gsu_flush_pixel(g, &g->pixel[1]);
      g->pixel[1] = g->pixel[0];
      g->pixel[0].bitpend = 0;
      g->pixel[0].offset = off;
    }
    uint8_t bx = (uint8_t)((x & 7u) ^ 7u);
    g->pixel[0].data[bx] = c;
    g->pixel[0].bitpend |= (uint8_t)(1u << bx);
    if (g->pixel[0].bitpend == 0xFFu) {
      gsu_flush_pixel(g, &g->pixel[1]);
      g->pixel[1] = g->pixel[0];
      g->pixel[0].bitpend = 0;
    }
  }
  g->r[1] = (uint16_t)(g->r[1] + 1u);
}

static inline uint8_t gsu_rpix(GsuCore *g) {
  gsu_flush_pixel(g, &g->pixel[1]);
  gsu_flush_pixel(g, &g->pixel[0]);
  uint8_t x = (uint8_t)g->r[1], y = (uint8_t)g->r[2];
  uint32_t a = gsu_pixel_addr(g, x, y);
  uint8_t d = 0, bx = (uint8_t)((x & 7u) ^ 7u);
  unsigned nb = gsu_bpp(g);
  for (unsigned n = 0; n < nb; n++) {
    uint32_t by = ((n >> 1) << 4) + (n & 1u);
    d |= (uint8_t)(((g->ram[(a + by) & g->ram_mask] >> bx) & 1u) << n);
  }
  return d;
}

#endif /* STARFOX_GSU_RT_H */
