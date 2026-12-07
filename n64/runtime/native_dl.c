/* native_dl.c -- the picture as an RDP draw list (see native_dl.h). Same reading of the PPU as native_ppu.c (the PC
 * harness checks every frame of a route: this list drawn by native_dl_draw_sw against native_ppu.c's planes).
 */
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "native_dl.h"
#ifdef NATIVE_N64
#include <libdragon.h>
/* The RDP reads the tile caches from RDRAM: a tile the CPU just converted is written back from the data cache. */
#define TILE_WRITTEN(p) data_cache_hit_writeback((p), 32)
#else
#define TILE_WRITTEN(p) ((void)0)
#endif

DrawList g_dl;
extern unsigned g_dl_stat_runs, g_dl_stat_math_rects, g_dl_stat_tiles_walked;

#define R(l, n) ((l)->r[(n)])

/* ---- tile caches in CI4, with a note of the tiles that are all colour 0 (never listed) ---------------------------- */
/* 32 tiles of 32 bytes make a 1 KB page: the N64 loads a page into TMEM at once (n64_main.c), so the caches start on
 * a page boundary and a tile's page is its address with the low 10 bits cleared. */
static uint8_t s_c4[2048][32] __attribute__((aligned(1024)));   /* 4bpp tiles (32 bytes of VRAM each) */
static uint8_t s_c2[4096][32] __attribute__((aligned(1024)));   /* 2bpp tiles (16 bytes each), colours 0-3 */
static uint8_t s_c4_empty[2048], s_c2_empty[4096];

static void convert4(uint32_t n);
static const uint8_t *ci4_4(uint32_t byte_addr, bool *empty) {
  uint32_t n = (byte_addr >> 5) & 2047;
  if (g_ppu.dirty4c[n]) convert4(n);
  *empty = s_c4_empty[n];
  return s_c4[n];
}
static void convert4(uint32_t n) {
  {
    const uint8_t *t = &g_ppu.vram[n << 5];
    uint8_t any = 0;
    for (int r = 0; r < 8; r++) {
      uint8_t p0 = t[2 * r], p1 = t[2 * r + 1], p2 = t[16 + 2 * r], p3 = t[17 + 2 * r];
      any |= p0 | p1 | p2 | p3;
      for (int k = 0; k < 4; k++) {
        int b0 = 7 - 2 * k, b1 = 6 - 2 * k;
        uint8_t c0 = (uint8_t)(((p0 >> b0) & 1) | (((p1 >> b0) & 1) << 1) | (((p2 >> b0) & 1) << 2) | (((p3 >> b0) & 1) << 3));
        uint8_t c1 = (uint8_t)(((p0 >> b1) & 1) | (((p1 >> b1) & 1) << 1) | (((p2 >> b1) & 1) << 2) | (((p3 >> b1) & 1) << 3));
        s_c4[n][r * 4 + k] = (uint8_t)((c0 << 4) | c1);
      }
    }
    s_c4_empty[n] = any == 0;
    g_ppu.dirty4c[n] = 0;
    TILE_WRITTEN(s_c4[n]);
  }
}
static void convert2(uint32_t n) {
  {
    const uint8_t *t = &g_ppu.vram[n << 4];
    uint8_t any = 0;
    for (int r = 0; r < 8; r++) {
      uint8_t p0 = t[2 * r], p1 = t[2 * r + 1];
      any |= p0 | p1;
      for (int k = 0; k < 4; k++) {
        int b0 = 7 - 2 * k, b1 = 6 - 2 * k;
        uint8_t c0 = (uint8_t)(((p0 >> b0) & 1) | (((p1 >> b0) & 1) << 1));
        uint8_t c1 = (uint8_t)(((p0 >> b1) & 1) | (((p1 >> b1) & 1) << 1));
        s_c2[n][r * 4 + k] = (uint8_t)((c0 << 4) | c1);
      }
    }
    s_c2_empty[n] = any == 0;
    g_ppu.dirty2c[n] = 0;
    TILE_WRITTEN(s_c2[n]);
  }
}

static bool s_math_any_line[NP_H];          /* a line has colour math on for some layer (filled before the palettes) */

/* ---- the list --------------------------------------------------------------------------------------------------- */
static bool s_full;
static inline DlOp *add(int op) {
  if (g_dl.n >= DL_MAX) { s_full = true; return NULL; }
  DlOp *o = &g_dl.op[g_dl.n++];
  o->op = (uint8_t)op;
  return o;
}
static int s_tlut_now = -1;
static void use_tlut(int which) {
  if (s_tlut_now == which) return;
  DlOp *o = add(DL_TLUT);
  if (o) o->pal = (uint8_t)which;
  s_tlut_now = which;
}
static int s_sc[4];
static void scissor(int x0, int y0, int x1, int y1) {
  if (s_sc[0] == x0 && s_sc[1] == y0 && s_sc[2] == x1 && s_sc[3] == y1) return;
  DlOp *o = add(DL_SCISSOR);
  if (!o) return;
  o->x = (int16_t)x0; o->y = (int16_t)y0; o->x1 = (int16_t)x1; o->y1 = (int16_t)y1;
  s_sc[0] = x0; s_sc[1] = y0; s_sc[2] = x1; s_sc[3] = y1;
}
static void fill(int x0, int y0, int x1, int y1, uint16_t colour) {
  DlOp *o = add(DL_FILL);
  if (!o) return;
  o->x = (int16_t)x0; o->y = (int16_t)y0; o->x1 = (int16_t)x1; o->y1 = (int16_t)y1; o->colour = colour;
}
static inline void tile(const uint8_t *tex, int x, int y, unsigned pal, unsigned flip) {
  DlOp *o = add(DL_TILE);
  if (!o) return;
  o->tex = tex; o->x = (int16_t)x; o->y = (int16_t)y; o->pal = (uint8_t)pal; o->flip = (uint8_t)flip;
  o->pad = 1;                                          /* a sprite's tile: drawn in list order */
}

/* ---- palettes (as native_ppu.c build_tluts: brightness, then colour math with the fixed colour) ------------------ */
static inline unsigned bright5(unsigned c, unsigned level) { return (2u * c * level + 15u) / 30u; }
static inline uint16_t rgba5551(unsigned r, unsigned g, unsigned b, unsigned a) {
  return (uint16_t)((r << 11) | (g << 6) | (b << 1) | a);
}
static uint8_t s_bright[32];               /* this frame's brightness, per 5-bit component */
static uint16_t colour_of(const NpLine *l, int i, bool math, unsigned a) {
  uint16_t c = (uint16_t)(g_ppu.cgram[2 * i] | (g_ppu.cgram[2 * i + 1] << 8));
  int r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
  if (math) {
    uint8_t cgadsub = R(l, 0x31);
    if (cgadsub & 0x80) { r -= l->fixed[0]; g -= l->fixed[1]; b -= l->fixed[2]; }
    else { r += l->fixed[0]; g += l->fixed[1]; b += l->fixed[2]; }
    if (cgadsub & 0x40) { r >>= 1; g >>= 1; b >>= 1; }
    r = r < 0 ? 0 : r > 31 ? 31 : r; g = g < 0 ? 0 : g > 31 ? 31 : g; b = b < 0 ? 0 : b > 31 ? 31 : b;
  }
  return rgba5551(s_bright[r], s_bright[g], s_bright[b], a);
}
static uint8_t s_tlut_key[8];
static bool s_tlut_valid;
/* sub_overlay's table: [main CGRAM index][subscreen index + 1, 0 = transparent] -> colour, valid where the version is
 * s_mt_cur (bumped whenever the palettes are built again) */
static uint16_t s_mt_val[128][129];
static uint8_t s_mt_ver[128][129];
static uint8_t s_mt_cur = 1;
static uint8_t s_ft_ver;                                  /* the s_mt_cur sub_overlay's fast table was filled for */
static void build_tluts(const NpLine *l) {
  const unsigned level = R(l, 0x00) & 15;
  {
    bool math_any = false;
    for (int i = 0; i < NP_H && !math_any; i++) math_any = s_math_any_line[i];
    const uint8_t key[8] = {(uint8_t)level, R(l, 0x31), l->fixed[0], l->fixed[1], l->fixed[2], (uint8_t)math_any, 0, 0};
    if (s_tlut_valid && !g_ppu.cgram_dirty && !memcmp(key, s_tlut_key, sizeof key)) return;
    memcpy(s_tlut_key, key, sizeof key);
    s_tlut_valid = true;
    if (++s_mt_cur == 0) { memset(s_mt_ver, 0, sizeof s_mt_ver); s_mt_cur = 1; s_ft_ver = 0; }   /* sub_overlay's */
    g_ppu.cgram_dirty = 0;
  }
  for (unsigned c = 0; c < 32; c++) s_bright[c] = (uint8_t)bright5(c, level);
  /* colour math is needed in the palettes only on a frame where some line has it on */
  bool math = false;
  for (int i = 0; i < NP_H && !math; i++) math = s_math_any_line[i];
  memset(g_dl.tlut, 0, sizeof g_dl.tlut);
  for (int i = 0; i < 128; i++) {
    unsigned a = (i & 15) != 0;
    g_dl.tlut[TLUT_BG12][i] = colour_of(l, i, false, a);
    g_dl.tlut[TLUT_OBJ][128 + i] = colour_of(l, 128 + i, false, a);
    if (math) g_dl.tlut[TLUT_BG12][128 + i] = colour_of(l, i, true, a);
  }
  for (int q = 0; q < 8; q++)
    for (int c = 1; c < 4; c++) {
      g_dl.tlut[TLUT_BG3][16 * q + c] = g_dl.tlut[TLUT_BG12][4 * q + c] | 1;
      if (math) g_dl.tlut[TLUT_BG3][128 + 16 * q + c] = colour_of(l, 4 * q + c, true, 1);
    }
  /* the backdrop's math colour is read from the palette even when its own bit is the only one on */
  g_dl.tlut[TLUT_BG12][128] = colour_of(l, 0, true, 0);
  /* the planes' (CI8): entry i (1-127) = CGRAM i in the low pass, entry 128 + i in the high pass; a plane pixel is
   * never i % 16 == 0 at 4bpp nor i % 4 == 0 at 2bpp (colour 0 is stored as 0), so every other entry is opaque */
  for (int i = 1; i < 128; i++) {
    g_dl.tlut[TLUT_PL_LO][i] = g_dl.tlut[TLUT_PL_HI][128 + i] = colour_of(l, i, false, 1);
    if (math) g_dl.tlut[TLUT_PL_LO_MATH][i] = g_dl.tlut[TLUT_PL_HI_MATH][128 + i] = colour_of(l, i, true, 1);
  }
}

/* ---- colour math spans of a line (as native_ppu.c math_line, by intervals) ---------------------------------------- */
typedef struct { uint8_t n; uint16_t x0[4], x1[4]; } Spans;   /* [x0, x1) */
static bool math_spans(const NpLine *l, Spans *s) {
  uint8_t cgwsel = R(l, 0x30), cgadsub = R(l, 0x31);
  s->n = 0;
  int mode = (cgwsel >> 4) & 3;
  if (mode == 3 || (cgadsub & 0x37) == 0) return false;
  if (mode == 0) { s->n = 1; s->x0[0] = 0; s->x1[0] = NP_W; return true; }
  uint8_t wobjsel = R(l, 0x25);
  bool e1 = (wobjsel >> 5) & 1, i1 = (wobjsel >> 4) & 1, e2 = (wobjsel >> 7) & 1, i2 = (wobjsel >> 6) & 1;
  int logic = (R(l, 0x2B) >> 2) & 3;
  unsigned l1 = R(l, 0x26), r1 = R(l, 0x27), l2 = R(l, 0x28), r2 = R(l, 0x29);
  /* the predicate only changes at these x */
  unsigned cut[6] = {0, l1, r1 + 1, l2, r2 + 1, NP_W}, nc = 6;
  for (unsigned a = 1; a < nc; a++)                 /* sort (insertion) */
    for (unsigned b = a; b > 0 && cut[b] < cut[b - 1]; b--) { unsigned t = cut[b]; cut[b] = cut[b - 1]; cut[b - 1] = t; }
  for (unsigned k = 0; k + 1 < nc; k++) {
    unsigned x = cut[k], xe = cut[k + 1] > NP_W ? NP_W : cut[k + 1];
    if (x >= xe) continue;
    bool w1 = (x >= l1 && x <= r1) != i1, w2 = (x >= l2 && x <= r2) != i2, w;
    if (e1 && e2) {
      switch (logic) {
        case 0: w = w1 || w2; break;
        case 1: w = w1 && w2; break;
        case 2: w = w1 != w2; break;
        default: w = w1 == w2; break;
      }
    } else if (e1) w = w1;
    else if (e2) w = w2;
    else w = false;
    bool on = (mode == 1) ? w : !w;
    if (!on) continue;
    if (s->n && s->x1[s->n - 1] == x) s->x1[s->n - 1] = (uint16_t)xe;
    else if (s->n < 4) { s->x0[s->n] = (uint16_t)x; s->x1[s->n] = (uint16_t)xe; s->n++; }
  }
  return s->n != 0;
}
static bool spans_equal(const Spans *a, const Spans *b) {
  if (a->n != b->n) return false;
  for (int k = 0; k < a->n; k++) if (a->x0[k] != b->x0[k] || a->x1[k] != b->x1[k]) return false;
  return true;
}

/* ---- one background's tiles inside a rectangle of the screen ----------------------------------------------------- */
typedef struct {
  bool on, big, sub;                   /* on: the main screen shows it (TM); sub: the subscreen does (TS) */
  unsigned map_base, wide, tall, chr_base;
  uint16_t hofs, vofs;
} BgRegs;
static void bg_regs(const NpLine *l, int bg, BgRegs *b) {
  b->on = (R(l, 0x2C) >> bg) & 1;
  b->sub = (R(l, 0x2D) >> bg) & 1;
  b->big = (R(l, 0x05) >> (4 + bg)) & 1;
  uint8_t sc = R(l, 0x07 + bg);
  b->map_base = (unsigned)(sc & 0xFC) << 8;
  b->wide = sc & 1; b->tall = (sc >> 1) & 1;
  uint8_t nba = bg < 2 ? R(l, 0x0B) : R(l, 0x0C);
  b->chr_base = (unsigned)((bg == 1 ? nba >> 4 : nba) & 15) << 12;
  b->hofs = l->hofs[bg]; b->vofs = l->vofs[bg];
}
static bool bg_regs_equal(const BgRegs *a, const BgRegs *b) {
  return a->on == b->on && a->sub == b->sub && a->big == b->big && a->map_base == b->map_base && a->wide == b->wide &&
         a->tall == b->tall && a->chr_base == b->chr_base && a->hofs == b->hofs && a->vofs == b->vofs;
}

static void convert4(uint32_t n);
static void convert2(uint32_t n);
/* The CI4 tile for a 4bpp (four) or 2bpp tile at a VRAM word address, or NULL when every pixel is colour 0. */
static inline const uint8_t *ci4_tile(bool four, unsigned word) {
  if (four) {
    const uint32_t n = (word & 0x7FFF) >> 4;
    if (g_ppu.dirty4c[n]) convert4(n);
    return s_c4_empty[n] ? NULL : s_c4[n];
  }
  const uint32_t n = (word & 0x7FFF) >> 3;
  if (g_ppu.dirty2c[n]) convert2(n);
  return s_c2_empty[n] ? NULL : s_c2[n];
}

/* One walk of a rectangle of a BG's map: its low-priority tiles go into the list now, its high-priority ones into the
 * BG's own buffer (with the same scissor and break), copied into the list when the high pass comes (bg_hi). */
#define HI_MAX 1024                    /* a 16x16-tile BG shows at most 17 x 15 cells of 4 tiles */
static DlOp s_hi_op[3][HI_MAX];
static int s_hi_n[3];
static void bg_walk(int bg, const BgRegs *b, unsigned bank_or, int rx0, int ry0, int rx1, int ry1) {
  add(DL_BREAK);                                      /* this walk's tiles are never reordered with another walk's */
  DlOp *hi = s_hi_op[bg];
  int hn = s_hi_n[bg];
  if (hn + 2 > HI_MAX) { s_full = true; return; }
  hi[hn].op = DL_SCISSOR; hi[hn].x = (int16_t)rx0; hi[hn].y = (int16_t)ry0; hi[hn].x1 = (int16_t)rx1; hi[hn].y1 = (int16_t)ry1;
  hn++;
  hi[hn++].op = DL_BREAK;
  const unsigned T = b->big ? 16u : 8u, tshift = b->big ? 4u : 3u;
  const unsigned cols = 32u << b->wide, rows = 32u << b->tall;
  const unsigned mapw = cols << tshift, maph = rows << tshift;
  const bool four = bg < 2;
  const unsigned tstep = four ? 16u : 8u;
  const unsigned by0 = ((unsigned)ry0 + 1u + b->vofs) & (maph - 1);
  const unsigned bx0 = ((unsigned)rx0 + b->hofs) & (mapw - 1);
  const int sx0 = rx0 - (int)(bx0 & (T - 1));
  const unsigned tcol0 = bx0 >> tshift;
  const int ncols = (rx1 - sx0 + (int)T - 1) >> tshift;
  int sy = ry0 - (int)(by0 & (T - 1));
  unsigned trow = by0 >> tshift;
  for (; sy < ry1; sy += (int)T, trow++) {
    const unsigned ty = trow & (rows - 1);
    unsigned rowbase = b->map_base + ((ty & 31) << 5);
    if (ty & 32) rowbase += b->wide ? 0x800 : 0x400;
    /* room for this row's tiles (4 per 16x16 cell) in both */
    if (g_dl.n + ncols * 4 > DL_MAX || hn + ncols * 4 > HI_MAX) { s_full = true; break; }
    DlOp *lo = &g_dl.op[g_dl.n];
    DlOp *ho = &hi[hn];
    unsigned tcol = tcol0;
    for (int k = 0, sx = sx0; k < ncols; k++, sx += (int)T, tcol++) {
      const unsigned tx = tcol & (cols - 1);
      const unsigned w = (rowbase + (tx & 31) + ((tx & 32) ? 0x400u : 0u)) & 0x7FFF;
      const unsigned e = g_ppu.vram[2 * w] | (g_ppu.vram[2 * w + 1] << 8);
      const bool high = (e & 0x2000u) != 0;
      const unsigned t0 = e & 0x3FF, pal = ((e >> 10) & 7) | bank_or;
      const unsigned hf = (e >> 14) & 1, vf = (e >> 15) & 1, flip = hf | (vf << 1);
      if (!b->big) {
        const uint8_t *tex = ci4_tile(four, b->chr_base + t0 * tstep);
        if (!tex) continue;
        DlOp *o = high ? ho++ : lo++;
        o->op = DL_TILE; o->tex = tex; o->x = (int16_t)sx; o->y = (int16_t)sy; o->pal = (uint8_t)pal;
        o->flip = (uint8_t)flip; o->pad = 0;
        continue;
      }
      for (unsigned qy = 0; qy < 2; qy++)
        for (unsigned qx = 0; qx < 2; qx++) {
          const unsigned tq = (t0 + (qx ^ hf) + ((qy ^ vf) << 4)) & 0x3FF;
          const uint8_t *tex = ci4_tile(four, b->chr_base + tq * tstep);
          if (!tex) continue;
          DlOp *o = high ? ho++ : lo++;
          o->op = DL_TILE; o->tex = tex; o->x = (int16_t)(sx + (int)(qx * 8)); o->y = (int16_t)(sy + (int)(qy * 8));
          o->pal = (uint8_t)pal; o->flip = (uint8_t)flip; o->pad = 0;
        }
    }
    g_dl.n = (int)(lo - g_dl.op);
    hn = (int)(ho - hi);
  }
  s_hi_n[bg] = hn;
}

/* The low pass of a BG (and, recorded on the way, its high pass): the tiles of each run of lines with the same
 * registers, then again inside each colour-math span with the math banks. */
static Spans s_math[NP_H];
static bool s_math_on[NP_H];
/* The frame's colour-math runs: lines [y0, y1) with math on, one CGADSUB value and the same spans (s_math[y0]); made
 * once a frame (math_runs), each pass takes the runs whose CGADSUB has its layer's bit. */
typedef struct { int16_t y0, y1; uint8_t cgadsub, cgwsel; } MathRun;
static MathRun s_mrun[NP_H];
static int s_nmrun;
static void math_runs(bool per_line) {
  s_nmrun = 0;
  for (int m0 = 0; m0 < NP_H;) {
    const bool on = s_math_on[m0];
    const uint8_t cg = R(&g_np_line[m0], 0x31), cw = R(&g_np_line[m0], 0x30), ts = R(&g_np_line[m0], 0x2D);
    int m1 = per_line ? m0 + 1 : NP_H;
    if (per_line)
      while (m1 < NP_H && s_math_on[m1] == on && R(&g_np_line[m1], 0x31) == cg && R(&g_np_line[m1], 0x30) == cw &&
             R(&g_np_line[m1], 0x2D) == ts && (!on || spans_equal(&s_math[m0], &s_math[m1])))
        m1++;
    if (on) {
      s_mrun[s_nmrun].y0 = (int16_t)m0; s_mrun[s_nmrun].y1 = (int16_t)m1;
      s_mrun[s_nmrun].cgadsub = cg; s_mrun[s_nmrun].cgwsel = cw;
      s_nmrun++;
    }
    m0 = m1;
  }
}
static BgRegs s_bgl[3][NP_H];                         /* each line's registers for each BG, read once a frame */
static bool s_bg_static[3];                           /* no HDMA writes this BG's registers this frame: line 0 holds them */
unsigned g_dl_stat_runs, g_dl_stat_math_rects, g_dl_stat_tiles_walked;   /* per frame, for tuning */
int g_dl_debug_spans;                               /* PC: print each colour-math rectangle */
static void bg_lo(int bg) {
  const int which = bg == 2 ? TLUT_BG3 : TLUT_BG12;
  s_hi_n[bg] = 0;
  int y0 = 0;
  while (y0 < NP_H) {
    const BgRegs *b = &s_bgl[bg][s_bg_static[bg] ? 0 : y0];
    int y1 = y0 + 1;
    if (s_bg_static[bg]) y1 = NP_H;
    else while (y1 < NP_H && bg_regs_equal(b, &s_bgl[bg][y1])) y1++;
    g_dl_stat_runs++;
    if (b->on) {
      use_tlut(which);
      scissor(0, y0, NP_W, y1);
      bg_walk(bg, b, 0, 0, y0, NP_W, y1);
      /* colour math inside the spans of these lines */
      for (int r = 0; r < s_nmrun; r++) {
        const MathRun *mr = &s_mrun[r];
        if (!(mr->cgadsub & (1 << bg))) continue;
        const int m0 = mr->y0 > y0 ? mr->y0 : y0, m1 = mr->y1 < y1 ? mr->y1 : y1;
        if (m0 >= m1) continue;
        const Spans *sp = &s_math[mr->y0];
        if (mr->cgwsel & 0x02) native_ppu_flag_subscreen();   /* the tile path draws the fixed colour */
        for (int k = 0; k < sp->n; k++) {
          g_dl_stat_math_rects++;
#ifndef NATIVE_N64
          if (g_dl_debug_spans) printf("MATH bg%d lines %d-%d x %d-%d\n", bg + 1, m0, m1, sp->x0[k], sp->x1[k]);
#endif
          scissor(sp->x0[k], m0, sp->x1[k], m1);
          bg_walk(bg, b, 8, sp->x0[k], m0, sp->x1[k], m1);
        }
      }
    }
    y0 = y1;
  }
}
/* The high pass: what bg_lo recorded, in the same order. */
static void bg_hi(int bg) {
  if (!s_hi_n[bg]) return;
  use_tlut(bg == 2 ? TLUT_BG3 : TLUT_BG12);
  if (g_dl.n + s_hi_n[bg] > DL_MAX) { s_full = true; return; }
  memcpy(&g_dl.op[g_dl.n], s_hi_op[bg], (size_t)s_hi_n[bg] * sizeof(DlOp));
  g_dl.n += s_hi_n[bg];
  s_sc[0] = s_sc[1] = s_sc[2] = s_sc[3] = -1;          /* the copied scissors: the next one is always written */
}

/* ---- background planes ----------------------------------------------------------------------------------------------
 * A BG whose whole tile map is at most 512 x 512 pixels (8x8 tiles with any map size, 16x16 tiles with a 32x32 map)
 * keeps its picture as a plane in memory, a byte a pixel: 0 transparent, else (the tile's priority << 7) | the CGRAM
 * index (4bpp: palette * 16 + colour, 2bpp: palette * 4 + colour). A cell -- one map entry's 8x8 or 16x16 pixels -- is
 * drawn into the plane again only when its map entry or one of its tiles changed (g_ppu.vram_changed) or the BG's
 * set-up changed, and only once it is on screen. A BG pass is then a few DL_PLANE rectangles that the RDP draws from
 * the plane through the TLUT_PL_* palettes (CI8), the low-priority pixels in the low pass, the high ones in the high
 * pass; the BG's wrap-around is the plane's. A BG whose map is larger, or whose set-up changes within the frame,
 * keeps the tile path above. */
#ifdef NATIVE_N64
/* The RDP reads the plane from RDRAM: a row the CPU just drew is written back from the data cache. */
#define PLANE_WRITTEN(p, n) data_cache_hit_writeback((p), (n))
#else
#define PLANE_WRITTEN(p, n) ((void)0)
#endif
#define PL_W 512
typedef struct Plane {
  bool keyed;                         /* the set-up below is the plane's (else nothing in it counts) */
  bool big, wide, tall, four;
  unsigned map_base, chr_base;        /* VRAM words */
  unsigned tshift, cols, rows;        /* cells of 1 << tshift pixels; the map is cols x rows cells (32 or 64 each) */
  unsigned wlog, hlog;                /* the plane is (1 << wlog) x (1 << hlog) pixels */
  uint64_t dirty[64];                 /* per cell row, a bit per cell column: not drawn as the map now stands */
  uint64_t occ_lo[64], occ_hi[64];    /* per cell row: drawn cells with any low / high priority pixel */
  uint64_t used[16];                  /* the tile numbers drawn cells use (only grows until the plane is set up again) */
  uint8_t *px;
} Plane;
static Plane s_pl[3];
static uint8_t s_plane_px[3][PL_W * PL_W] __attribute__((aligned(16)));
static bool s_plane_on[3];            /* this frame, the BG is drawn from its plane */
int g_dl_no_planes;                   /* every BG by the tile path (PC: NATIVE_NO_PLANES=1; N64: -DNATIVE_NO_PLANES) */

/* s_spread[b]: 8 bytes, byte k (in memory order, k = 0 the leftmost pixel) = bit 7 - k of b; _rev: bit k */
static uint64_t s_spread[256], s_spread_rev[256];
static void spread_init(void) {
  for (int b = 0; b < 256; b++) {
    uint8_t f[8], r[8];
    for (int k = 0; k < 8; k++) { f[k] = (uint8_t)((b >> (7 - k)) & 1); r[k] = (uint8_t)((b >> k) & 1); }
    memcpy(&s_spread[b], f, 8);
    memcpy(&s_spread_rev[b], r, 8);
  }
}
#define ONES 0x0101010101010101ull

/* One 8x8 tile from VRAM (at a word address) into the plane at dst (8-byte aligned; rows pitch bytes apart): each
 * pixel's colour number, or'd with add where it is not 0. Returns whether any pixel is not 0. */
static bool put_tile(uint8_t *dst, unsigned pitch, bool four, unsigned word, unsigned add, bool hf, bool vf) {
  const uint8_t *t = &g_ppu.vram[(word & 0x7FFF) * 2u];
  const uint64_t *sp = hf ? s_spread_rev : s_spread;
  const uint64_t addw = (uint64_t)add * ONES;
  uint64_t all = 0;
  for (unsigned r = 0; r < 8; r++) {
    uint64_t row = sp[t[2 * r]] | (sp[t[2 * r + 1]] << 1);
    if (four) row |= (sp[t[16 + 2 * r]] << 2) | (sp[t[17 + 2 * r]] << 3);
    all |= row;
    const uint64_t nz = (row | (row >> 1) | (row >> 2) | (row >> 3)) & ONES;
    row |= (nz * 0xFFu) & addw;
    uint8_t *d = dst + (size_t)(vf ? 7 - r : r) * pitch;
    *(uint64_t *)(void *)d = row;
    PLANE_WRITTEN(d, 8);
  }
  return all != 0;
}

/* Draw cell (cx, cy) of a plane from its map entry. */
static void plane_cell(Plane *p, unsigned cx, unsigned cy) {
  unsigned rowbase = p->map_base + ((cy & 31) << 5);
  if (cy & 32) rowbase += p->wide ? 0x800 : 0x400;
  const unsigned w = (rowbase + (cx & 31) + ((cx & 32) ? 0x400u : 0u)) & 0x7FFF;
  const unsigned e = g_ppu.vram[2 * w] | (g_ppu.vram[2 * w + 1] << 8);
  const unsigned t0 = e & 0x3FF, pal = (e >> 10) & 7, prio = (e >> 13) & 1;
  const bool hf = (e >> 14) & 1, vf = (e >> 15) & 1;
  const unsigned add = (prio << 7) | (p->four ? pal << 4 : pal << 2), tstep = p->four ? 16u : 8u;
  const unsigned pitch = 1u << p->wlog;
  bool any = false;
  if (!p->big) {
    any = put_tile(p->px + ((size_t)cy * 8 * pitch) + cx * 8, pitch, p->four, p->chr_base + t0 * tstep, add, hf, vf);
    p->used[t0 >> 6] |= 1ull << (t0 & 63);
  } else {
    for (unsigned qy = 0; qy < 2; qy++)
      for (unsigned qx = 0; qx < 2; qx++) {
        const unsigned tq = (t0 + (qx ^ hf) + ((qy ^ vf) << 4)) & 0x3FF;
        any |= put_tile(p->px + ((size_t)(cy * 16 + qy * 8) * pitch) + cx * 16 + qx * 8, pitch, p->four,
                        p->chr_base + tq * tstep, add, hf, vf);
        p->used[tq >> 6] |= 1ull << (tq & 63);
      }
  }
  const uint64_t bit = 1ull << cx;
  p->occ_lo[cy] = (any && !prio) ? (p->occ_lo[cy] | bit) : (p->occ_lo[cy] & ~bit);
  p->occ_hi[cy] = (any && prio) ? (p->occ_hi[cy] | bit) : (p->occ_hi[cy] & ~bit);
}

static inline uint64_t cols_all(unsigned cols) { return cols == 64 ? ~0ull : ((1ull << cols) - 1); }
/* rotate a mask of cols bits (32 or 64) left by k */
static inline uint64_t rot_cols(uint64_t m, unsigned k, unsigned cols) {
  k &= cols - 1;
  if (!k) return m;
  return ((m << k) | (m >> (cols - k))) & cols_all(cols);
}

/* Set a plane up for a BG's registers; a new set-up leaves every cell to be drawn. */
static void plane_key(int bg, const BgRegs *b) {
  Plane *p = &s_pl[bg];
  if (p->keyed && p->big == b->big && p->wide == b->wide && p->tall == b->tall && p->map_base == b->map_base &&
      p->chr_base == b->chr_base)
    return;
  p->keyed = true;
  p->big = b->big; p->wide = b->wide; p->tall = b->tall; p->four = bg < 2;
  p->map_base = b->map_base; p->chr_base = b->chr_base;
  p->tshift = b->big ? 4u : 3u;
  p->cols = 32u << b->wide; p->rows = 32u << b->tall;
  p->wlog = 5u + b->wide + p->tshift; p->hlog = 5u + b->tall + p->tshift;
  p->px = s_plane_px[bg];
  memset(p->dirty, 0, sizeof p->dirty);
  for (unsigned r = 0; r < p->rows; r++) p->dirty[r] = cols_all(p->cols);
  memset(p->occ_lo, 0, sizeof p->occ_lo);
  memset(p->occ_hi, 0, sizeof p->occ_hi);
  memset(p->used, 0, sizeof p->used);
}

/* The VRAM changes since the last frame: the map entries and the tiles of each plane's cells. */
static void planes_take_changes(void) {
  uint64_t *ch = g_ppu.vram_changed;
  for (int bg = 0; bg < 3; bg++) {
    Plane *p = &s_pl[bg];
    if (!p->keyed) continue;
    /* map entries: each 32x32 screen of the map is 1024 consecutive words, two map rows per change word */
    const unsigned nscr = 1u << (p->wide + p->tall);
    for (unsigned s = 0; s < nscr; s++) {
      const unsigned base = (p->map_base + s * 0x400u) & 0x7FFF;
      const unsigned sx = p->wide ? (s & 1) : 0, sy = p->wide ? (s >> 1) : s;
      for (unsigned k = 0; k < 16; k++) {
        const uint64_t m = ch[(base >> 6) + k];
        if (!m) continue;
        const unsigned cy = sy * 32 + 2 * k;
        p->dirty[cy] |= (m & 0xFFFFFFFFull) << (sx * 32);
        p->dirty[cy + 1] |= (m >> 32) << (sx * 32);
      }
    }
    /* tiles: 1024 from chr_base (16 words each at 4bpp, 8 at 2bpp), wrapping at the end of VRAM */
    const unsigned tstep = p->four ? 16u : 8u, per = 64u / tstep;
    const uint64_t tmask = p->four ? 0xFFFFull : 0xFFull;
    uint64_t changed[16] = {0};
    bool any = false;
    for (unsigned k = 0; k < 1024u / per; k++) {
      const uint64_t m = ch[((p->chr_base + k * 64u) & 0x7FFF) >> 6];
      if (!m) continue;
      for (unsigned j = 0; j < per; j++)
        if ((m >> (j * tstep)) & tmask) {
          const unsigned t = k * per + j;
          changed[t >> 6] |= 1ull << (t & 63);
          any = true;
        }
    }
    if (!any) continue;
    bool hit = false;
    for (int i = 0; i < 16; i++) { changed[i] &= p->used[i]; hit |= changed[i] != 0; }
    if (!hit) continue;
    /* a drawn cell uses a changed tile: find every such cell */
    for (unsigned cy = 0; cy < p->rows; cy++) {
      unsigned rowbase = p->map_base + ((cy & 31) << 5);
      if (cy & 32) rowbase += p->wide ? 0x800 : 0x400;
      for (unsigned cx = 0; cx < p->cols; cx++) {
        const unsigned w = (rowbase + (cx & 31) + ((cx & 32) ? 0x400u : 0u)) & 0x7FFF;
        const unsigned t0 = (g_ppu.vram[2 * w] | (g_ppu.vram[2 * w + 1] << 8)) & 0x3FF;
        bool use = (changed[t0 >> 6] >> (t0 & 63)) & 1;
        if (p->big)
          for (unsigned q = 1; q < 4 && !use; q++) {
            const unsigned tq = (t0 + (q & 1) + ((q >> 1) << 4)) & 0x3FF;
            use = (changed[tq >> 6] >> (tq & 63)) & 1;
          }
        if (use) p->dirty[cy] |= 1ull << cx;
      }
    }
  }
  memset(ch, 0, sizeof g_ppu.vram_changed);
}

/* This frame, may BG bg be drawn from its plane? Every line that shows it must have the same set-up (only the
 * scrolls may differ) and the map must fit the plane. Sets the plane up for it. */
static bool plane_frame(int bg) {
  const BgRegs *k = NULL;
  const int n = s_bg_static[bg] ? 1 : NP_H;
  for (int i = 0; i < n; i++) {
    const BgRegs *b = &s_bgl[bg][i];
    if (!b->on && !b->sub) continue;
    if (!k) { k = b; continue; }
    if (b->big != k->big || b->wide != k->wide || b->tall != k->tall || b->map_base != k->map_base ||
        b->chr_base != k->chr_base)
      return false;
  }
  if (!k) return true;                                /* not shown on any line: the passes draw nothing */
  const unsigned tshift = k->big ? 4u : 3u;
  if (((32u << k->wide) << tshift) > PL_W || ((32u << k->tall) << tshift) > PL_W) return false;
  plane_key(bg, k);
  return true;
}

/* The rectangles of one pass (low or high priority pixels) of a plane over screen lines [y0, y1) and columns
 * [xa, xb), with one set of scrolls: per cell row, the span from the first to the last cell that has such pixels;
 * the rows' rectangles merge where their spans agree. Cells on screen not yet drawn are drawn first. */
static void plane_rects(int bg, const BgRegs *b, int y0, int y1, int xa, int xb, bool hi, int tlut) {
  Plane *p = &s_pl[bg];
  const unsigned T = 1u << p->tshift, W = 1u << p->wlog, H = 1u << p->hlog, cols = p->cols;
  const unsigned px0 = ((unsigned)xa + b->hofs) & (W - 1), fine = px0 & (T - 1), c0 = px0 >> p->tshift;
  const unsigned ncells = (fine + (unsigned)(xb - xa) + T - 1) >> p->tshift;
  const bool wraps = ncells > cols;                   /* a cell shows twice: no trimming to the occupied cells */
  const uint64_t vis = ncells >= cols ? cols_all(cols) : rot_cols((1ull << ncells) - 1, c0, cols);
  DlOp *open = NULL;
  for (int y = y0; y < y1;) {
    const unsigned prow = ((unsigned)y + 1u + b->vofs) & (H - 1), cy = prow >> p->tshift;
    int n = (int)(T - (prow & (T - 1)));
    if (n > y1 - y) n = y1 - y;
    uint64_t d = p->dirty[cy] & vis;
    if (d) {
      p->dirty[cy] &= ~d;
      while (d) { const unsigned cx = (unsigned)__builtin_ctzll(d); d &= d - 1; plane_cell(p, cx, cy); }
    }
    const uint64_t occ = (hi ? p->occ_hi[cy] : p->occ_lo[cy]) & vis;
    if (!occ) { open = NULL; y += n; continue; }
    int x0 = xa, x1 = xb;
    if (!wraps) {
      const uint64_t r = rot_cols(occ, cols - c0, cols);   /* bit k: the k-th cell from the left edge */
      const int kf = __builtin_ctzll(r), kl = 63 - __builtin_clzll(r);
      x0 = xa - (int)fine + kf * (int)T;
      x1 = xa - (int)fine + (kl + 1) * (int)T;
      if (x0 < xa) x0 = xa;
      if (x1 > xb) x1 = xb;
    }
    if (open && open->x == x0 && open->x1 == x1 && open->y1 == y) {
      open->y1 = (int16_t)(y + n);
    } else {
      use_tlut(tlut);
      DlOp *o = add(DL_PLANE);
      if (!o) return;
      o->pal = (uint8_t)bg; o->x = (int16_t)x0; o->y = (int16_t)y; o->x1 = (int16_t)x1; o->y1 = (int16_t)(y + n);
      o->u = (uint16_t)(((unsigned)x0 + b->hofs) & (W - 1)); o->v = (uint16_t)prow;
      o->wlog = (uint8_t)p->wlog; o->hlog = (uint8_t)p->hlog; o->tex = p->px;
      open = o;
    }
    y += n;
  }
}

/* Draw the cells of a plane on screen over lines [y0, y1) and columns [xa, xb) that are not drawn yet (as plane_rects
 * does before it lists rectangles): a subscreen BG read by sub_overlay. */
static void plane_touch(int bg, const BgRegs *b, int y0, int y1, int xa, int xb) {
  Plane *p = &s_pl[bg];
  const unsigned T = 1u << p->tshift, W = 1u << p->wlog, H = 1u << p->hlog, cols = p->cols;
  const unsigned px0 = ((unsigned)xa + b->hofs) & (W - 1), fine = px0 & (T - 1), c0 = px0 >> p->tshift;
  const unsigned ncells = (fine + (unsigned)(xb - xa) + T - 1) >> p->tshift;
  const uint64_t vis = ncells >= cols ? cols_all(cols) : rot_cols((1ull << ncells) - 1, c0, cols);
  for (int y = y0; y < y1;) {
    const unsigned prow = ((unsigned)y + 1u + b->vofs) & (H - 1), cy = prow >> p->tshift;
    int n = (int)(T - (prow & (T - 1)));
    if (n > y1 - y) n = y1 - y;
    uint64_t d = p->dirty[cy] & vis;
    if (d) {
      p->dirty[cy] &= ~d;
      while (d) { const unsigned cx = (unsigned)__builtin_ctzll(d); d &= d - 1; plane_cell(p, cx, cy); }
    }
    y += n;
  }
}

/* Colour math with the subscreen (CGWSEL bit 1) on a plane BG's pass: the RDP's adder wraps past 1.0 instead of
 * clamping, so the pass's pixels inside [m0, m1) x [x0, x1) are composed on the CPU into s_ov -- each the main pixel's
 * colour with the subscreen pixel under it (the subscreen's BGs, kept as planes, in mode 1's order), through
 * native_ppu_sub_math -- and listed as DL_IMG16 rectangles drawn over the pass. Each rectangle takes its own rows of
 * the overlay buffer (one: before its first rectangle of a frame, native_dl_overlay_reuse waits until the RDP has
 * finished the last frame, which read it); cell rows with no pixel of the pass's priority are skipped (the planes' occupancy). A pair of CGRAM indices
 * is computed once until the palettes change (s_mt_*). False when a subscreen BG is not a plane this frame; lines the
 * buffer has no room for take the fixed colour (flagged). */
static uint16_t s_ov[NP_H * NP_W] __attribute__((aligned(16)));
static int s_ov_rows;                                      /* the rows this frame has given out */
static bool s_ov_free;                                     /* the last frame's drawing is done with it */
#ifndef NATIVE_N64
void native_dl_overlay_reuse(void) {}                      /* (the PC draws a frame before the next is built) */
#endif
static bool sub_overlay(int bg, const BgRegs *b, int m0, int m1, int x0, int x1, bool hi) {
  const NpLine *l0 = &g_np_line[m0];
  const uint8_t ts = R(l0, 0x2D);
  if (ts & 0xF8) return false;                             /* sprites on the subscreen: flagged */
  int sbg[6], ns = 0;
  bool shi[6];
  const bool prio3 = (R(l0, 0x05) & 0x08) != 0;
#define SUB_SLOT(g, h) do { if (ts & (1 << (g))) { sbg[ns] = (g); shi[ns] = (h); ns++; } } while (0)
  if (prio3) SUB_SLOT(2, true);
  SUB_SLOT(0, true); SUB_SLOT(1, true); SUB_SLOT(0, false); SUB_SLOT(1, false);
  if (!prio3) SUB_SLOT(2, true);
  SUB_SLOT(2, false);
#undef SUB_SLOT
  for (int k = 0; k < ns; k++)
    if (!s_plane_on[sbg[k]] || !s_pl[sbg[k]].keyed) return false;
  for (int g = 0; g < 3; g++) {
    if (!(ts & (1 << g))) continue;
    if (s_bg_static[g]) plane_touch(g, &s_bgl[g][0], m0, m1, x0, x1);
    else for (int y = m0; y < m1; y++) plane_touch(g, &s_bgl[g][y], y, y + 1, x0, x1);
  }
  /* The fast case, the player select's: BG3 on the main screen (2bpp: CGRAM 0-31) and one BG on the subscreen. Each
   * pixel is two byte codes -- the main pixel's index, 0 where it has no pixel of this pass; the subscreen pixel's
   * index, 128 where it is transparent (the fixed colour) -- and one look-up in an 8 KB table filled again only when
   * the palettes change: no branch per pixel. */
  static uint16_t s_ft[129 << 5];                          /* [subscreen code][main code] */
  static uint8_t s_mcode[2][256], s_scode[256];
  static bool s_codes;
  int nsub = 0;
  for (int g = 0; g < 3; g++) if (ts & (1 << g)) nsub++;
  const bool fast = bg == 2 && nsub == 1;
  if (fast) {
    if (!s_codes) {
      for (int v = 0; v < 256; v++) {
        s_mcode[0][v] = (uint8_t)((v && !(v & 0x80)) ? (v & 0x1F) : 0);
        s_mcode[1][v] = (uint8_t)((v & 0x80) && (v & 0x7F) ? (v & 0x1F) : 0);
        s_scode[v] = (uint8_t)(v ? (v & 0x7F) : 128);
      }
      s_codes = true;
    }
    if (s_ft_ver != s_mt_cur) {
      for (unsigned sc = 0; sc <= 128; sc++)
        for (unsigned mc = 0; mc < 32; mc++)
          s_ft[(sc << 5) | mc] = mc ? native_ppu_sub_math(&g_np_start, mc, sc == 128 ? -1 : (int)sc) : 0;
      s_ft_ver = s_mt_cur;
    }
  }
  const Plane *p = &s_pl[bg];
  const unsigned T = 1u << p->tshift, W = 1u << p->wlog, H = 1u << p->hlog, cols = p->cols;
  const unsigned px0 = ((unsigned)x0 + b->hofs) & (W - 1), c0 = px0 >> p->tshift;
  const unsigned ncells = ((px0 & (T - 1)) + (unsigned)(x1 - x0) + T - 1) >> p->tshift;
  const uint64_t vis = ncells >= cols ? cols_all(cols) : rot_cols((1ull << ncells) - 1, c0, cols);
  if (!s_ov_free) { native_dl_overlay_reuse(); s_ov_free = true; }
  uint16_t *const buf = s_ov;
  DlOp *open = NULL;
  for (int y = m0; y < m1; y++) {
    const unsigned prow = ((unsigned)y + 1u + b->vofs) & (H - 1);
    if (!((hi ? p->occ_hi : p->occ_lo)[prow >> p->tshift] & vis)) { open = NULL; continue; }   /* none in this cell row */
    if (s_ov_rows >= NP_H) {                               /* no room: the fixed colour for these lines */
      native_ppu_flag_subscreen();
      plane_rects(bg, b, y, y + 1, x0, x1, hi, hi ? TLUT_PL_HI_MATH : TLUT_PL_LO_MATH);
      open = NULL;
      continue;
    }
    if (!open) {
      open = add(DL_IMG16);
      if (!open) return true;
      open->x = (int16_t)x0; open->x1 = (int16_t)x1; open->y = (int16_t)y;
      open->tex = (const uint8_t *)(const void *)&buf[(size_t)s_ov_rows * NP_W];
    }
    open->y1 = (int16_t)(y + 1);
    uint16_t *const out = &buf[(size_t)s_ov_rows * NP_W];
    s_ov_rows++;
    const uint8_t *row = p->px + (size_t)(prow << p->wlog);
    const unsigned u = (unsigned)x0 + b->hofs;
    const uint8_t *srow[6];
    unsigned su[6], swm[6];
    for (int k = 0; k < ns; k++) {
      const Plane *q = &s_pl[sbg[k]];
      const BgRegs *qb = &s_bgl[sbg[k]][s_bg_static[sbg[k]] ? 0 : y];
      srow[k] = q->px + (size_t)((((unsigned)y + 1u + qb->vofs) & ((1u << q->hlog) - 1)) << q->wlog);
      su[k] = (unsigned)x0 + qb->hofs;
      swm[k] = (1u << q->wlog) - 1;
    }
    if (fast) {
      /* runs of pixels where neither plane wraps */
      const uint8_t *mc = s_mcode[hi], *sr = srow[0];
      const unsigned SW = swm[0] + 1;
      for (int x = x0; x < x1;) {
        const unsigned mx = (u + (unsigned)(x - x0)) & (W - 1), sx = (su[0] + (unsigned)(x - x0)) & (SW - 1);
        int n = x1 - x;
        if (n > (int)(W - mx)) n = (int)(W - mx);
        if (n > (int)(SW - sx)) n = (int)(SW - sx);
        const uint8_t *mp = row + mx, *sp = sr + sx;
        uint16_t *op = out + x;
        int k = 0;
        for (; k + 4 <= n; k += 4) {
          const unsigned m0 = mp[k], m1 = mp[k + 1], m2 = mp[k + 2], m3 = mp[k + 3];
          const unsigned q0 = sp[k], q1 = sp[k + 1], q2 = sp[k + 2], q3 = sp[k + 3];
          const unsigned i0 = ((unsigned)s_scode[q0] << 5) | mc[m0], i1 = ((unsigned)s_scode[q1] << 5) | mc[m1];
          const unsigned i2 = ((unsigned)s_scode[q2] << 5) | mc[m2], i3 = ((unsigned)s_scode[q3] << 5) | mc[m3];
          const uint16_t c0 = s_ft[i0], c1 = s_ft[i1], c2 = s_ft[i2], c3 = s_ft[i3];
          op[k] = c0; op[k + 1] = c1; op[k + 2] = c2; op[k + 3] = c3;
        }
        for (; k < n; k++) op[k] = s_ft[((unsigned)s_scode[sp[k]] << 5) | mc[mp[k]]];
        x += n;
      }
      PLANE_WRITTEN(&out[x0], (size_t)(x1 - x0) * 2u);
      continue;
    }
    for (int x = x0; x < x1; x++) {
      const unsigned i = (unsigned)(x - x0);
      const uint8_t v = row[(u + i) & (W - 1)];
      if (!v || ((v & 0x80) != 0) != hi) { out[x] = 0; continue; }
      int si = -1;
      for (int k = 0; k < ns; k++) {
        const uint8_t q = srow[k][(su[k] + i) & swm[k]];
        if (q && ((q & 0x80) != 0) == shi[k]) { si = q & 0x7F; break; }
      }
      const unsigned mi = v & 0x7Fu;
      uint8_t *ver = &s_mt_ver[mi][si + 1];
      if (*ver != s_mt_cur) { s_mt_val[mi][si + 1] = native_ppu_sub_math(&g_np_start, mi, si); *ver = s_mt_cur; }
      out[x] = s_mt_val[mi][si + 1];
    }
    PLANE_WRITTEN(&out[x0], (size_t)(x1 - x0) * 2u);
  }
  return true;
}

/* One pass of a plane BG: each run of lines with the same registers, then again inside each colour-math span with the
 * math palette (as bg_lo does for the tile path), or, adding the subscreen, the CPU-composed overlay. */
static void plane_pass(int bg, bool hi) {
  const int tl = hi ? TLUT_PL_HI : TLUT_PL_LO, tl_math = hi ? TLUT_PL_HI_MATH : TLUT_PL_LO_MATH;
  scissor(0, 0, NP_W, NP_H);
  int y0 = 0;
  while (y0 < NP_H) {
    const BgRegs *b = &s_bgl[bg][s_bg_static[bg] ? 0 : y0];
    int y1 = y0 + 1;
    if (s_bg_static[bg]) y1 = NP_H;
    else while (y1 < NP_H && bg_regs_equal(b, &s_bgl[bg][y1])) y1++;
    if (b->on) {
      plane_rects(bg, b, y0, y1, 0, NP_W, hi, tl);
      for (int r = 0; r < s_nmrun; r++) {
        const MathRun *mr = &s_mrun[r];
        if (!(mr->cgadsub & (1 << bg))) continue;
        const int m0 = mr->y0 > y0 ? mr->y0 : y0, m1 = mr->y1 < y1 ? mr->y1 : y1;
        if (m0 >= m1) continue;
        const Spans *sp = &s_math[mr->y0];
        for (int k = 0; k < sp->n; k++) {
          g_dl_stat_math_rects++;
          if ((mr->cgwsel & 0x02) && sub_overlay(bg, b, m0, m1, sp->x0[k], sp->x1[k], hi)) continue;
          if (mr->cgwsel & 0x02) native_ppu_flag_subscreen();
          plane_rects(bg, b, m0, m1, sp->x0[k], sp->x1[k], hi, tl_math);
        }
      }
    }
    y0 = y1;
  }
}
static void bg_pass_lo(int bg) { if (s_plane_on[bg]) plane_pass(bg, false); else bg_lo(bg); }
static void bg_pass_hi(int bg) { if (s_plane_on[bg]) plane_pass(bg, true); else bg_hi(bg); }

/* ---- sprites (as native_ppu.c build_sprites) ---------------------------------------------------------------------- */
/* The OAM indices of each priority in drawing order (the lower index in front: drawn last), one scan a frame. */
static uint8_t s_obj_idx[4][128], s_obj_cnt[4];
static void obj_sort(void) {
  memset(s_obj_cnt, 0, sizeof s_obj_cnt);
  for (int idx = 127; idx >= 0; idx--) {
    const unsigned prio = (g_ppu.oam[idx * 4 + 3] >> 4) & 3;
    s_obj_idx[prio][s_obj_cnt[prio]++] = (uint8_t)idx;
  }
}
static void obj_pass(int prio) {
  static const uint8_t sizes[8][2] = {{8, 16}, {8, 32}, {8, 64}, {16, 32}, {16, 64}, {32, 64}, {16, 32}, {16, 32}};
  const NpLine *l = &g_np_start;
  const uint8_t obsel = R(l, 0x01);
  const unsigned base = (unsigned)(obsel & 7) << 13, gap = (unsigned)(((obsel >> 3) & 3) + 1) << 12;
  bool listed = false;
  for (int j = 0; j < s_obj_cnt[prio]; j++) {
    const int idx = s_obj_idx[prio][j];
    const uint8_t *o = &g_ppu.oam[idx * 4];
    const unsigned attr = o[3];
    const uint8_t hb = (uint8_t)(g_ppu.oam[0x200 + (idx >> 2)] >> ((idx & 3) * 2));
    int x = o[0] | ((hb & 1) << 8);
    if (x >= 256) x -= 512;
    const unsigned sz = sizes[obsel >> 5][(hb >> 1) & 1];
    const int y = o[1];
    if (x >= 256 || x + (int)sz <= 0) continue;
    if (y >= NP_H && y + (int)sz <= 256) continue;
    const unsigned tile0 = o[2] | ((attr & 1) << 8);
    const unsigned pal = 8 + ((attr >> 1) & 7);
    const unsigned hf = (attr >> 6) & 1, vf = (attr >> 7) & 1, flip = hf | (vf << 1);
    const unsigned n8 = sz >> 3;
    if (!listed) { use_tlut(TLUT_OBJ); scissor(0, 0, NP_W, NP_H); listed = true; }
    for (unsigned cy = 0; cy < n8; cy++)
      for (unsigned cx = 0; cx < n8; cx++) {
        unsigned t = (((tile0 & 15) + cx) & 15) | ((((tile0 >> 4) + cy) & 15) << 4);
        unsigned word = ((tile0 & 0x100) ? base + gap : base) + t * 16u;
        bool empty;
        const uint8_t *tex = ci4_4((word & 0x7FFF) * 2u, &empty);
        if (empty) continue;
        int sx = x + (int)((hf ? (n8 - 1 - cx) : cx) * 8), sy = y + (int)((vf ? (n8 - 1 - cy) : cy) * 8);
        if (sx >= NP_W || sx + 8 <= 0) continue;
        if (sy < NP_H) tile(tex, sx, sy, pal, flip);
        if (sy + 8 > 256) tile(tex, sx, sy - 256, pal, flip);
      }
  }
}

/* ---- the frame -------------------------------------------------------------------------------------------------- */
void native_dl_build(void) {
  const NpLine *st = &g_np_start;
  static bool once;
  if (!once) { spread_init(); once = true; }
  planes_take_changes();                              /* every frame, blank ones too: the change bits are cleared */
  s_ov_free = false;                                  /* sub_overlay: the buffer, all its rows free once reusable */
  s_ov_rows = 0;
  g_dl.n = 0;
  s_full = false;
  g_dl_stat_runs = g_dl_stat_math_rects = g_dl_stat_tiles_walked = 0;
  s_tlut_now = -1;
  s_sc[0] = s_sc[1] = s_sc[2] = s_sc[3] = -1;
  int vis_y = -1;
  for (int i = 0; i < NP_H; i++) if (!(g_np_line[i].r[0x00] & 0x80)) { vis_y = i; break; }
  g_dl.blank = (vis_y < 0);
  if (g_dl.blank) return;
  st = &g_np_line[vis_y];
  native_ppu_check_unsupported();
  /* Registers no enabled HDMA channel writes are the same on every line: read them once. */
  const uint64_t hd = native_hw_hdma_targets();
  const uint64_t MATH_REGS = (0x7Full << 0x25) | (3ull << 0x30);          /* $2125-$212B, $2130-$2131 */
  /* per BG: BGMODE (tile size), BGnSC, its BGnNBA, BGnHOFS/VOFS, TM */
  for (int bg = 0; bg < 3; bg++) {
    const uint64_t mine = (1ull << 0x05) | (1ull << (0x07 + bg)) | (1ull << (bg < 2 ? 0x0B : 0x0C)) |
                          (3ull << (0x0D + 2 * bg)) | (1ull << 0x2C) | (1ull << 0x2D);
    s_bg_static[bg] = (hd & mine) == 0;
  }
  if (hd & MATH_REGS) {
    for (int i = 0; i < NP_H; i++) s_math_any_line[i] = s_math_on[i] = math_spans(&g_np_line[i], &s_math[i]);
  } else {
    const bool on = math_spans(&g_np_line[0], &s_math[0]);
    for (int i = 0; i < NP_H; i++) { s_math_any_line[i] = s_math_on[i] = on; s_math[i] = s_math[0]; }
  }
  math_runs((hd & MATH_REGS) != 0);
  build_tluts(st);
  const bool bg3prio = (R(st, 0x05) & 0x08) != 0;

  /* the backdrop, and its colour-math spans */
  const uint16_t back = (uint16_t)(g_dl.tlut[TLUT_BG12][0] | 1), back_math = (uint16_t)(g_dl.tlut[TLUT_BG12][128] | 1);
  scissor(0, 0, NP_W, NP_H);
  fill(0, 0, NP_W, NP_H, back);
  for (int r = 0; r < s_nmrun; r++) {
    const MathRun *mr = &s_mrun[r];
    if (!(mr->cgadsub & 0x20)) continue;
    const Spans *sp = &s_math[mr->y0];
    for (int k = 0; k < sp->n; k++) fill(sp->x0[k], mr->y0, sp->x1[k], mr->y1, back_math);
  }

  const bool obj = (R(&g_np_line[NP_H - 1], 0x2C) & 0x10) != 0;
  if (obj) obj_sort();
  for (int bg = 0; bg < 3; bg++) {
    if (s_bg_static[bg]) bg_regs(&g_np_line[0], bg, &s_bgl[bg][0]);
    else for (int i = 0; i < NP_H; i++) bg_regs(&g_np_line[i], bg, &s_bgl[bg][i]);
    s_plane_on[bg] = !g_dl_no_planes && plane_frame(bg);
  }
  bg_pass_lo(2);
  if (obj) obj_pass(0);
  if (!bg3prio) bg_pass_hi(2);
  if (obj) obj_pass(1);
  bg_pass_lo(1);
  bg_pass_lo(0);
  if (obj) obj_pass(2);
  bg_pass_hi(1);
  bg_pass_hi(0);
  if (obj) obj_pass(3);
  if (bg3prio) bg_pass_hi(2);
  /* Forced-blank letterbox bands (e.g. Star Fox HDMA INIDISP $80 on top/bottom bars). */
  for (int y = 0; y < NP_H; ) {
    if (!(g_np_line[y].r[0x00] & 0x80)) { y++; continue; }
    int y0 = y;
    while (y < NP_H && (g_np_line[y].r[0x00] & 0x80)) y++;
    scissor(0, 0, NP_W, NP_H);
    fill(0, y0, NP_W, y, 0x0001u);
  }
  if (s_full) g_ppu_unsupported |= 1u << 31;          /* the list ran out of room: reported as bit 31 */
}

/* The lower of the two tile caches' addresses: page numbers are counted from it (n64_main.c). */
const uint8_t *native_dl_page_base(void) {
  return (const uint8_t *)s_c4 < (const uint8_t *)s_c2 ? (const uint8_t *)s_c4 : (const uint8_t *)s_c2;
}

/* ---- the C model of the RDP's work -------------------------------------------------------------------------------- */
void native_dl_draw_sw(const DrawList *dl, uint16_t *fb) {
  if (dl->blank) { memset(fb, 0, NP_W * NP_H * 2); return; }
  const uint16_t *tl = dl->tlut[0];
  int c0 = 0, c1 = 0, c2 = NP_W, c3 = NP_H;
  for (int i = 0; i < dl->n; i++) {
    const DlOp *o = &dl->op[i];
    switch (o->op) {
      case DL_TLUT: tl = dl->tlut[o->pal]; break;
      case DL_SCISSOR:
        c0 = o->x < 0 ? 0 : o->x; c1 = o->y < 0 ? 0 : o->y;
        c2 = o->x1 > NP_W ? NP_W : o->x1; c3 = o->y1 > NP_H ? NP_H : o->y1;
        break;
      case DL_FILL:
        for (int y = o->y; y < o->y1; y++)
          for (int x = o->x; x < o->x1; x++)
            if (x >= c0 && x < c2 && y >= c1 && y < c3) fb[y * NP_W + x] = o->colour;
        break;
      case DL_IMG16: {
        const uint16_t *img = (const uint16_t *)(const void *)o->tex;   /* its first row is line o->y */
        for (int y = o->y; y < o->y1; y++) {
          if (y < c1 || y >= c3) continue;
          for (int x = o->x; x < o->x1; x++) {
            if (x < c0 || x >= c2) continue;
            const uint16_t col = img[(y - o->y) * NP_W + x];
            if (col & 1) fb[y * NP_W + x] = col;
          }
        }
        break;
      }
      case DL_PLANE: {
        const unsigned W = 1u << o->wlog, H = 1u << o->hlog;
        for (int y = o->y; y < o->y1; y++) {
          if (y < c1 || y >= c3) continue;
          const uint8_t *row = o->tex + (size_t)((o->v + (unsigned)(y - o->y)) & (H - 1)) * W;
          for (int x = o->x; x < o->x1; x++) {
            if (x < c0 || x >= c2) continue;
            const uint16_t col = tl[row[(o->u + (unsigned)(x - o->x)) & (W - 1)]];
            if (col & 1) fb[y * NP_W + x] = col;
          }
        }
        break;
      }
      case DL_TILE:
        for (int r = 0; r < 8; r++) {
          int y = o->y + r;
          if (y < c1 || y >= c3) continue;
          int tr = (o->flip & DL_FLIP_V) ? 7 - r : r;
          for (int c = 0; c < 8; c++) {
            int x = o->x + c;
            if (x < c0 || x >= c2) continue;
            int tc = (o->flip & DL_FLIP_H) ? 7 - c : c;
            uint8_t b = o->tex[tr * 4 + (tc >> 1)];
            unsigned texel = (tc & 1) ? (b & 15) : (b >> 4);
            uint16_t col = tl[o->pal * 16 + texel];
            if (col & 1) fb[y * NP_W + x] = col;
          }
        }
        break;
    }
  }
}
