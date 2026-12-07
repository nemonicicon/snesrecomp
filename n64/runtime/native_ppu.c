/* native_ppu.c -- ZAMN's picture from the PPU state the game wrote (see native_ppu.h for the scheme).
 *
 * What the game uses (PPU register census of the attract route, 12-05; the reference dumps): BG mode 1 only (BG1/BG2
 * 4bpp, BG3 2bpp, BG3 priority bit), 8x8 and 16x16 tiles, sprites with OBSEL 0, colour math with the fixed colour
 * (subtract on BG2 + backdrop, add on BG3) limited by the colour window, the window edges and BG1's horizontal scroll
 * changed per line by HDMA, brightness fades. Everything else the PPU can do is flagged in g_ppu_unsupported (the
 * host reports each once) and drawn as if it were off.
 *
 * Line numbering: visible line i (0..223) is the SNES's line i+1; a background shows its row i + 1 + VOFS there and a
 * sprite with OAM y covers lines y .. y+h-1 (as snesrecomp's ppu.c: BG y = line + vScroll, sprites evaluated on line-1).
 */
#include <string.h>
#include "native_ppu.h"

#ifndef NATIVE_N64
NativeFrame g_frame;
#endif
uint32_t g_ppu_unsupported;

enum {
  UNS_BGMODE, UNS_MOSAIC, UNS_LAYER_WINDOW, UNS_SUBSCREEN_MATH, UNS_CLIP_BLACK, UNS_OBJ_MATH, UNS_HIRES,
  UNS_OBJ_ROTATION, UNS_SPR_POOL, UNS_LINE_BRIGHTNESS, UNS_COUNT
};
static const char *const s_uns_names[UNS_COUNT] = {
  "a BG mode other than 1", "mosaic", "layer windows (TMW/TSW)",
  "colour math with the subscreen on the backdrop or with sprites on the subscreen (CGWSEL bit 1)",
  "clip-to-black (CGWSEL bits 6-7)", "colour math on sprites", "hi-res / interlace / overscan (SETINI)",
  "OAM priority rotation", "more sprite pixels than the pool holds", "brightness changed by HDMA within a frame",
};
const char *native_ppu_unsupported_name(int bit) {
  if (bit == 31) return "more draw list operations than DL_MAX (native_dl.h)";
  return bit >= 0 && bit < UNS_COUNT ? s_uns_names[bit] : "?";
}
#define UNSUPPORTED(b) (g_ppu_unsupported |= 1u << (b))

void native_ppu_flag_subscreen(void) { UNSUPPORTED(UNS_SUBSCREEN_MATH); }

uint16_t native_ppu_sub_math(const NpLine *l, unsigned mi, int si) {
  const uint8_t cgadsub = l->r[0x31];
  const unsigned level = l->r[0x00] & 15;
  const uint16_t m = (uint16_t)(g_ppu.cgram[2 * mi] | (g_ppu.cgram[2 * mi + 1] << 8));
  int r = m & 31, g = (m >> 5) & 31, b = (m >> 10) & 31, sr, sg, sb;
  bool half = (cgadsub & 0x40) != 0;
  if (si >= 0) {
    const uint16_t c = (uint16_t)(g_ppu.cgram[2 * si] | (g_ppu.cgram[2 * si + 1] << 8));
    sr = c & 31; sg = (c >> 5) & 31; sb = (c >> 10) & 31;
  } else {
    sr = l->fixed[0]; sg = l->fixed[1]; sb = l->fixed[2];
    half = false;
  }
  if (cgadsub & 0x80) { r -= sr; g -= sg; b -= sb; } else { r += sr; g += sg; b += sb; }
  if (half) { r >>= 1; g >>= 1; b >>= 1; }
  r = r < 0 ? 0 : r > 31 ? 31 : r; g = g < 0 ? 0 : g > 31 ? 31 : g; b = b < 0 ? 0 : b > 31 ? 31 : b;
  /* brightness (2 c level + 15) / 30, from a table: the VR4300's divide is slow */
  static uint8_t s_bt[16][32];
  static bool s_bt_ready;
  if (!s_bt_ready) {
    for (unsigned lv = 0; lv < 16; lv++)
      for (unsigned c = 0; c < 32; c++) s_bt[lv][c] = (uint8_t)((2u * c * lv + 15u) / 30u);
    s_bt_ready = true;
  }
  return (uint16_t)((s_bt[level][r] << 11) | (s_bt[level][g] << 6) | (s_bt[level][b] << 1) | 1);
}

/* ---- per-line register snapshots (one HDMA pass a frame; both picture builders read them) ------------------- */
NpLine g_np_start, g_np_line[NP_H];
static const NpLine *s_cur = &g_np_start;
#define R(n) (s_cur->r[(n)])

static void snap(NpLine *l) {
  memcpy(l->r, g_ppu.regs, sizeof l->r);
  for (int i = 0; i < 3; i++) { l->hofs[i] = g_ppu.hofs[i]; l->vofs[i] = g_ppu.vofs[i]; l->fixed[i] = g_ppu.fixed[i]; }
}
void native_ppu_snapshot(void) {
  snap(&g_np_start);
  if (!native_hw_hdma_any()) {                       /* no channel on: every line has the frame's start registers */
    for (int i = 0; i < NP_H; i++) g_np_line[i] = g_np_start;
    return;
  }
  native_hw_hdma_init();
  for (int i = 0; i < NP_H; i++) { native_hw_hdma_line(); snap(&g_np_line[i]); }
}

/* The features this frame used that neither builder draws (each flagged once; drawn as if off). */
void native_ppu_check_unsupported(void) {
  int vis_y = -1;
  for (int i = 0; i < NP_H; i++) if (!(g_np_line[i].r[0x00] & 0x80)) { vis_y = i; break; }
  if (vis_y < 0) return;                                            /* forced blank: nothing is drawn */
  const NpLine *st = &g_np_line[vis_y];
  const uint8_t bgm = st->r[0x05] & 7;
  if (bgm != 1 && bgm != 2) UNSUPPORTED(UNS_BGMODE);
  if (st->r[0x06] & 0xF0) UNSUPPORTED(UNS_MOSAIC);
  if (st->r[0x2E] || st->r[0x2F]) UNSUPPORTED(UNS_LAYER_WINDOW);
  if (st->r[0x33] & 0x0F) UNSUPPORTED(UNS_HIRES);
  /* priority rotation: the first object is the reload address's ((OAMADDH bit 0 << 8 | OAMADDL) >> 1) -- object 0,
   * the order without rotation, as ZAMN sets it ($80/$00), changes nothing */
  if ((st->r[0x03] & 0x80) && ((((st->r[0x03] & 1u) << 8) | st->r[0x02]) >> 1) & 0x7F) UNSUPPORTED(UNS_OBJ_ROTATION);
  for (int i = 0; i < NP_H; i++) {
    const NpLine *l = &g_np_line[i];
    if (l->r[0x00] & 0x80) continue;
    if ((l->r[0x00] & 15) != (st->r[0x00] & 15)) UNSUPPORTED(UNS_LINE_BRIGHTNESS);
    uint8_t cgwsel = l->r[0x30], cgadsub = l->r[0x31];
    if (cgwsel & 0xC0) UNSUPPORTED(UNS_CLIP_BLACK);
    if (((cgwsel >> 4) & 3) != 3 && (cgadsub & 0x37)) {
      /* the subscreen is drawn for its BGs on BG pixels; with sprites on it, or on the backdrop, the fixed colour */
      if ((cgwsel & 0x02) && ((l->r[0x2D] & 0x10) || (cgadsub & 0x20))) UNSUPPORTED(UNS_SUBSCREEN_MATH);
      if (cgadsub & 0x10) UNSUPPORTED(UNS_OBJ_MATH);
    }
  }
}

#ifndef NATIVE_N64          /* the CPU-composed planes: the PC harness's reference picture, not in the N64 build */

/* ---- tile caches: one byte per pixel (colour 0..15); a horizontally flipped tile is read backwards ------------- */
static uint8_t s_t4[2048][64];             /* 4bpp tiles, 32 bytes of VRAM each */
static uint8_t s_t2[4096][64];             /* 2bpp tiles, 16 bytes each */

static const uint8_t *tile4(uint32_t byte_addr) {
  uint32_t n = (byte_addr >> 5) & 2047;
  if (g_ppu.dirty4[n]) {
    const uint8_t *t = &g_ppu.vram[n << 5];
    for (int r = 0; r < 8; r++) {
      uint8_t p0 = t[2 * r], p1 = t[2 * r + 1], p2 = t[16 + 2 * r], p3 = t[17 + 2 * r];
      for (int x = 0; x < 8; x++) {
        int b = 7 - x;
        uint8_t c = (uint8_t)(((p0 >> b) & 1) | (((p1 >> b) & 1) << 1) | (((p2 >> b) & 1) << 2) | (((p3 >> b) & 1) << 3));
        s_t4[n][r * 8 + x] = c;
      }
    }
    g_ppu.dirty4[n] = 0;
  }
  return s_t4[n];
}
static const uint8_t *tile2(uint32_t byte_addr) {
  uint32_t n = (byte_addr >> 4) & 4095;
  if (g_ppu.dirty2[n]) {
    const uint8_t *t = &g_ppu.vram[n << 4];
    for (int r = 0; r < 8; r++) {
      uint8_t p0 = t[2 * r], p1 = t[2 * r + 1];
      for (int x = 0; x < 8; x++) {
        int b = 7 - x;
        uint8_t c = (uint8_t)(((p0 >> b) & 1) | (((p1 >> b) & 1) << 1));
        s_t2[n][r * 8 + x] = c;
      }
    }
    g_ppu.dirty2[n] = 0;
  }
  return s_t2[n];
}

/* ---- colours ---------------------------------------------------------------------------------------------------- */
static inline unsigned bright5(unsigned c, unsigned level) { return (2u * c * level + 15u) / 30u; }  /* ppu_brightness.h */
static inline uint16_t rgba5551(unsigned r, unsigned g, unsigned b, unsigned a) {
  return (uint16_t)((r << 11) | (g << 6) | (b << 1) | a);
}
static inline uint16_t cg(int i) { return (uint16_t)(g_ppu.cgram[2 * i] | (g_ppu.cgram[2 * i + 1] << 8)); }

static void build_tluts(void) {
  unsigned level = R(0x00) & 15;
  uint8_t cgadsub = R(0x31);
  bool sub = (cgadsub & 0x80) != 0, half = (cgadsub & 0x40) != 0;
  for (int i = 0; i < 256; i++) {
    uint16_t c = cg(i);
    unsigned r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
    unsigned a = (i & 15) != 0;
    if (i < 128) {
      g_frame.tlut_bg[i] = rgba5551(bright5(r, level), bright5(g, level), bright5(b, level), a);
      /* colour math with the fixed colour, then brightness (the PPU's order) */
      int mr, mg, mb;
      if (sub) { mr = (int)r - s_cur->fixed[0]; mg = (int)g - s_cur->fixed[1]; mb = (int)b - s_cur->fixed[2]; }
      else { mr = (int)r + s_cur->fixed[0]; mg = (int)g + s_cur->fixed[1]; mb = (int)b + s_cur->fixed[2]; }
      if (half) { mr >>= 1; mg >>= 1; mb >>= 1; }
      mr = mr < 0 ? 0 : mr > 31 ? 31 : mr;
      mg = mg < 0 ? 0 : mg > 31 ? 31 : mg;
      mb = mb < 0 ? 0 : mb > 31 ? 31 : mb;
      g_frame.tlut_bg[128 + i] = rgba5551(bright5((unsigned)mr, level), bright5((unsigned)mg, level),
                                          bright5((unsigned)mb, level), a);
      g_frame.tlut_obj[i] = 0;
    } else {
      g_frame.tlut_obj[i] = rgba5551(bright5(r, level), bright5(g, level), bright5(b, level), a);
    }
  }
  /* the backdrop slots */
  g_frame.tlut_bg[16] = (uint16_t)(g_frame.tlut_bg[0] | 1);
  g_frame.tlut_bg[144] = (uint16_t)(g_frame.tlut_bg[128] | 1);
}

/* ---- colour window and math region for the current line --------------------------------------------------------- */
/* Fills math[x] with 0x80 where colour math applies on this line; returns false when it applies nowhere. */
static bool math_line(uint8_t *math) {
  uint8_t cgwsel = R(0x30), cgadsub = R(0x31);
  if (cgwsel & 0xC0) UNSUPPORTED(UNS_CLIP_BLACK);
  int mode = (cgwsel >> 4) & 3;
  if (mode == 3 || (cgadsub & 0x37) == 0) return false;
  if (cgadsub & 0x10) UNSUPPORTED(UNS_OBJ_MATH);
  if (mode == 0) { memset(math, 0x80, NP_W); return true; }
  uint8_t wobjsel = R(0x25);
  bool e1 = (wobjsel >> 5) & 1, i1 = (wobjsel >> 4) & 1, e2 = (wobjsel >> 7) & 1, i2 = (wobjsel >> 6) & 1;
  int logic = (R(0x2B) >> 2) & 3;
  unsigned l1 = R(0x26), r1 = R(0x27), l2 = R(0x28), r2 = R(0x29);
  bool any = false;
  for (unsigned x = 0; x < NP_W; x++) {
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
    math[x] = on ? 0x80 : 0;
    any |= on;
  }
  return any;
}

/* ---- one background line -------------------------------------------------------------------------------------- */
static void bg_line(int bg, int line, uint8_t *lo, uint8_t *hi, const uint8_t *math) {
  const uint8_t mode = R(0x05);
  const bool big = (mode >> (4 + bg)) & 1;
  const bool four = bg < 2;
  const uint8_t sc = R(0x07 + bg);
  const unsigned map_base = (unsigned)(sc & 0xFC) << 8;          /* words */
  const unsigned wide = sc & 1, tall = (sc >> 1) & 1;
  const uint8_t nba = bg < 2 ? R(0x0B) : R(0x0C);
  const unsigned chr_base = (unsigned)((bg == 1 ? nba >> 4 : nba) & 15) << 12;   /* words */
  const unsigned tshift = big ? 4 : 3;
  const unsigned mapw = (32u << wide) << tshift, maph = (32u << tall) << tshift;
  const unsigned y = (unsigned)(line + 1 + s_cur->vofs[bg]) & (maph - 1);
  const unsigned hofs = s_cur->hofs[bg];
  const unsigned fine = hofs & 7;
  const unsigned ty = y >> tshift;
  const unsigned yin = y & ((1u << tshift) - 1);
  uint8_t blo[NP_W + 16], bhi[NP_W + 16];
  unsigned x = hofs - fine;
  for (unsigned k = 0; k < 33; k++, x += 8) {
    const unsigned mx = x & (mapw - 1);
    const unsigned tx = mx >> tshift;
    unsigned w = map_base + ((ty & 31) << 5) + (tx & 31);
    if (tx & 32) w += 0x400;
    if (ty & 32) w += wide ? 0x800 : 0x400;
    w &= 0x7FFF;
    const unsigned e = g_ppu.vram[2 * w] | (g_ppu.vram[2 * w + 1] << 8);
    unsigned tile = e & 0x3FF;
    const unsigned pal = (e >> 10) & 7;
    const int hf = (e >> 14) & 1, vf = (e >> 15) & 1;
    unsigned yy = vf ? ((1u << tshift) - 1 - yin) : yin;
    if (big) {
      tile += (((mx >> 3) & 1) ^ (unsigned)hf) + ((yy >> 3) << 4);
      tile &= 0x3FF;
      yy &= 7;
    }
    const uint8_t *row;
    uint8_t base;
    if (four) { row = tile4(((chr_base + tile * 16u) & 0x7FFF) * 2u); base = (uint8_t)(pal << 4); }
    else { row = tile2(((chr_base + tile * 8u) & 0x7FFF) * 2u); base = (uint8_t)(pal << 2); }
    row += yy * 8;
    uint8_t *d = (e & 0x2000) ? bhi : blo, *z = (e & 0x2000) ? blo : bhi;
    d += k * 8; z += k * 8;
    if (hf) {
      for (int j = 0; j < 8; j++) { uint8_t c = row[7 - j]; d[j] = c ? (uint8_t)(c | base) : 0; z[j] = 0; }
    } else {
      for (int j = 0; j < 8; j++) { uint8_t c = row[j]; d[j] = c ? (uint8_t)(c | base) : 0; z[j] = 0; }
    }
  }
  if (math) {
    for (unsigned i = 0; i < NP_W; i++) {
      uint8_t a = blo[fine + i], b = bhi[fine + i], m = math[i];
      lo[i] = a ? (uint8_t)(a | m) : 0;
      hi[i] = b ? (uint8_t)(b | m) : 0;
    }
  } else {
    memcpy(lo, blo + fine, NP_W);
    memcpy(hi, bhi + fine, NP_W);
  }
}

/* ---- sprites ---------------------------------------------------------------------------------------------------- */
static void build_sprites(void) {
  static const uint8_t sizes[8][2] = {{8, 16}, {8, 32}, {8, 64}, {16, 32}, {16, 64}, {32, 64}, {16, 32}, {16, 32}};
  const uint8_t obsel = R(0x01);
  const unsigned base = (unsigned)(obsel & 7) << 13;              /* words */
  const unsigned gap = (unsigned)(((obsel >> 3) & 3) + 1) << 12;  /* words */
  if ((R(0x03) & 0x80) && ((((R(0x03) & 1u) << 8) | R(0x02)) >> 1) & 0x7F) UNSUPPORTED(UNS_OBJ_ROTATION);   /* object 0 first: no change */
  memset(g_frame.nspr, 0, sizeof g_frame.nspr);
  unsigned pool = 0;
  /* Lower OAM index is in front: draw from 127 down to 0 within each priority. */
  for (int idx = 127; idx >= 0; idx--) {
    const uint8_t *o = &g_ppu.oam[idx * 4];
    const uint8_t hb = (uint8_t)(g_ppu.oam[0x200 + (idx >> 2)] >> ((idx & 3) * 2));
    int x = o[0] | ((hb & 1) << 8);
    if (x >= 256) x -= 512;
    const unsigned sz = sizes[obsel >> 5][(hb >> 1) & 1];
    const int y = o[1];
    if (x >= 256 || x + (int)sz <= 0) continue;
    if (y >= NP_H && y + (int)sz <= 256) continue;
    const unsigned attr = o[3];
    const unsigned tile = o[2] | ((attr & 1) << 8);
    const unsigned pal = (attr >> 1) & 7, prio = (attr >> 4) & 3;
    const int hf = (attr >> 6) & 1, vf = (attr >> 7) & 1;
    if (pool + sz * sz > NP_SPR_POOL) { UNSUPPORTED(UNS_SPR_POOL); break; }
    uint8_t *pix = &g_frame.pool[pool];
    pool += sz * sz;
    const unsigned n8 = sz >> 3;
    for (unsigned cy = 0; cy < n8; cy++) {
      for (unsigned cx = 0; cx < n8; cx++) {
        unsigned t = (((tile & 15) + cx) & 15) | ((((tile >> 4) + cy) & 15) << 4);
        unsigned word = ((tile & 0x100) ? base + gap : base) + t * 16u;
        const uint8_t *src = tile4((word & 0x7FFF) * 2u);
        /* where this 8x8 lands inside the sprite after flipping */
        unsigned dx = hf ? (n8 - 1 - cx) * 8 : cx * 8;
        unsigned dy = vf ? (n8 - 1 - cy) * 8 : cy * 8;
        for (unsigned r = 0; r < 8; r++) {
          const uint8_t *s = src + (vf ? 7 - r : r) * 8;
          uint8_t *d = pix + (dy + r) * sz + dx;
          for (unsigned j = 0; j < 8; j++) {
            uint8_t c = s[hf ? 7 - j : j];
            d[j] = c ? (uint8_t)(128 | (pal << 4) | c) : 0;
          }
        }
      }
    }
    NpSprite *sp = &g_frame.spr[prio][g_frame.nspr[prio]++];
    sp->x = (int16_t)x; sp->y = (int16_t)y; sp->w = (uint8_t)sz; sp->h = (uint8_t)sz; sp->pix = pix;
  }
}

/* ---- the frame -------------------------------------------------------------------------------------------------- */
static void add_step(int kind, int which) {
  g_frame.step_kind[g_frame.nsteps] = (uint8_t)kind;
  g_frame.step_which[g_frame.nsteps] = (uint8_t)which;
  g_frame.nsteps++;
}

void native_ppu_build_frame(void) {
  int vis_y = -1;
  for (int i = 0; i < NP_H; i++) if (!(g_np_line[i].r[0x00] & 0x80)) { vis_y = i; break; }
  g_frame.blank = (vis_y < 0);
  g_frame.nsteps = 0;
  if (g_frame.blank) return;
  s_cur = &g_np_line[vis_y];
  const uint8_t inidisp = R(0x00);
  const uint8_t bgm = R(0x05) & 7;
  if (bgm != 1 && bgm != 2) UNSUPPORTED(UNS_BGMODE);
  if (R(0x06) & 0xF0) UNSUPPORTED(UNS_MOSAIC);
  if (R(0x2E) || R(0x2F)) UNSUPPORTED(UNS_LAYER_WINDOW);
  if (R(0x33) & 0x0F) UNSUPPORTED(UNS_HIRES);
  build_tluts();
  build_sprites();
  const bool bg3prio = (bgm == 1) && ((R(0x05) & 0x08) != 0);

  uint8_t math[NP_W];
  for (int i = 0; i < NP_H; i++) {
    s_cur = &g_np_line[i];
    if (!(R(0x00) & 0x80) && (R(0x00) & 15) != (inidisp & 15)) UNSUPPORTED(UNS_LINE_BRIGHTNESS);
    const uint8_t tm = R(0x2C), cgadsub = R(0x31);
    const bool any_math = math_line(math);
    static const int lo_plane[3] = {NP_BG1LO, NP_BG2LO, NP_BG3LO}, hi_plane[3] = {NP_BG1HI, NP_BG2HI, NP_BG3HI};
    for (int bg = 0; bg < 3; bg++) {
      uint8_t *lo = g_frame.plane[lo_plane[bg]][i], *hi = g_frame.plane[hi_plane[bg]][i];
      if ((bg == 2 && (R(0x05) & 7) == 2) || !(tm & (1 << bg))) { memset(lo, 0, NP_W); memset(hi, 0, NP_W); continue; }
      bg_line(bg, i, lo, hi, (any_math && (cgadsub & (1 << bg))) ? math : NULL);
    }
    /* The subscreen under this line, where colour math takes it (CGWSEL bit 1): its BGs in mode 1's order (BG3 high
     * first with the BG3 priority bit), the first opaque pixel; -1 where none is (the fixed colour). */
    g_frame.sub_line[i] = any_math && (R(0x30) & 0x02);
    if (g_frame.sub_line[i]) {
      static uint8_t sl[3][NP_W], sh[3][NP_W];
      const uint8_t ts = R(0x2D);
      for (int bg = 0; bg < 3; bg++) {
        if (ts & (1 << bg)) bg_line(bg, i, sl[bg], sh[bg], NULL);
        else { memset(sl[bg], 0, NP_W); memset(sh[bg], 0, NP_W); }
      }
      const bool prio3 = (R(0x05) & 0x08) != 0;
      const uint8_t *order[6];
      int n = 0;
      if (prio3) order[n++] = sh[2];
      order[n++] = sh[0]; order[n++] = sh[1]; order[n++] = sl[0]; order[n++] = sl[1];
      if (!prio3) order[n++] = sh[2];
      order[n++] = sl[2];
      for (int x = 0; x < NP_W; x++) {
        int16_t v = -1;
        for (int k = 0; k < n; k++) if (order[k][x]) { v = order[k][x]; break; }
        g_frame.sub_idx[i][x] = v;
      }
    }
    /* The backdrop shows wherever BG3's low-priority plane (the rearmost) is transparent: it is folded into that
     * plane as palette slot 16 (144 with colour math), which no layer pixel can use (native_ppu.h). */
    uint8_t *base = g_frame.plane[NP_BG3LO][i];
    const bool back_math = any_math && (cgadsub & 0x20);
    for (int x = 0; x < NP_W; x++)
      if (!base[x]) base[x] = (back_math && math[x]) ? 144 : 16;
  }
  /* Sprites are drawn only when OBJ is on the main screen (TM bit 4) at the end of the frame. */
  s_cur = &g_np_line[NP_H - 1];
  const bool obj = (R(0x2C) & 0x10) != 0;
  if (!obj) memset(g_frame.nspr, 0, sizeof g_frame.nspr);
  add_step(NP_STEP_PLANE, NP_BG3LO);
  add_step(NP_STEP_OBJ, 0);
  if (!bg3prio) add_step(NP_STEP_PLANE, NP_BG3HI);
  add_step(NP_STEP_OBJ, 1);
  add_step(NP_STEP_PLANE, NP_BG2LO);
  add_step(NP_STEP_PLANE, NP_BG1LO);
  add_step(NP_STEP_OBJ, 2);
  add_step(NP_STEP_PLANE, NP_BG2HI);
  add_step(NP_STEP_PLANE, NP_BG1HI);
  add_step(NP_STEP_OBJ, 3);
  if (bg3prio) add_step(NP_STEP_PLANE, NP_BG3HI);
}
#endif /* NATIVE_N64 */
