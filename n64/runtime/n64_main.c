/* n64_main.c -- ZAMN on the N64, the native port (NATIVE_PLAN.md stages 2 and 3).
 *
 * Per frame, as the PC harness (pc_main.c): the game's compiled code runs until its WAI, the pad is latched, the
 * vblank NMI runs the game's compiled handler, the picture of the new frame is built (native_ppu.c), and the RDP
 * draws it: copy mode, the 8-bit colour-index planes and sprites through the frame's palettes (TLUT), colour index
 * alpha 0 transparent, in SNES priority order -- the same rules the PC compositor follows. The picture's 224 lines sit
 * at lines 8..231 of a 256x240 VI frame. The SNES cartridge image is your own dump, packed into the N64 ROM's filesystem
 * at build time (rom:/zamn.sfc). The 8 MiB Expansion Pak is required.
 *
 * The ROM log (ISViewer / USB): a speed line every 60 frames, the PPU features the game used that are drawn as off,
 * and any STOP (also shown on screen).
 */
#include <libdragon.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "native.h"
#include "native_ppu.h"
#include "native_dl.h"
#include "crc32.h"
#include "snesrecomp_rom_identity.h"

#define PIC_Y 8          /* the picture's first line in the 240-line frame */

/* ---- STOP: log it and show it ------------------------------------------------------------------------------------ */
void native_stop(const char *file, int line, const char *fmt, ...) {
  static char msg[512];
  va_list ap;
  va_start(ap, fmt);
  int n = snprintf(msg, sizeof msg, "NATIVE STOP f=%u (%s:%d)\n", (unsigned)g_native_frame, file, line);
  vsnprintf(msg + n, sizeof msg - (size_t)n, fmt, ap);
  va_end(ap);
  CpuState *c = &g_cpu;
  cpu_mirrors_to_p(c);
  fprintf(stderr, "%s\n  in %s; A=%04X X=%04X Y=%04X S=%04X D=%04X DB=%02X PB=%02X P=%02X\n", msg,
          g_last_recomp_func ? g_last_recomp_func : "?", c->A, c->X, c->Y, c->S, c->D, c->DB, c->PB, c->P);
  rspq_wait();
  for (;;) {
    surface_t *disp = display_get();
    graphics_fill_screen(disp, graphics_make_color(96, 0, 0, 255));
    graphics_set_color(graphics_make_color(255, 255, 255, 255), graphics_make_color(96, 0, 0, 255));
    /* wrap the message at 30 columns */
    char row[32];
    int y = 16;
    for (const char *p = msg; *p && y < 224; y += 10) {
      int k = 0;
      while (*p && *p != '\n' && k < 30) row[k++] = *p++;
      if (*p == '\n') p++;
      row[k] = 0;
      graphics_draw_text(disp, 8, y, row);
    }
    display_show(disp);
  }
}

/* ---- the cartridge image ------------------------------------------------------------------------------------------ */
/* The SNES ROM in the N64 ROM's filesystem: each game's Makefile.n64 names it (ZAMN's is the default). */
#ifndef NATIVE_SNES_ROM_FS
#define NATIVE_SNES_ROM_FS "rom:/zamn.sfc"
#endif
static uint8_t *load_cart(uint32_t *size_out) {
  FILE *f = fopen(NATIVE_SNES_ROM_FS, "rb");
  if (!f) NATIVE_STOP("%s not found in the N64 ROM's filesystem", NATIVE_SNES_ROM_FS);
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *data = malloc((size_t)size);
  if (!data) NATIVE_STOP("not enough RDRAM for the SNES cartridge image");
  if (fread(data, 1, (size_t)size, f) != (size_t)size) NATIVE_STOP("short read of %s", NATIVE_SNES_ROM_FS);
  fclose(f);
  uint32_t skip = (size % 0x8000) == 512 ? 512 : 0;   /* a copier header */
  if (skip) memmove(data, data + skip, (size_t)size - skip);
  *size_out = (uint32_t)(size - skip);
  return data;
}

/* ---- the pad ------------------------------------------------------------------------------------------------------ */
/* SNES pad bits as native_hw_frame_begin takes them: 0 B, 1 Y, 2 Select, 3 Start, 4 Up, 5 Down, 6 Left, 7 Right, 8 A,
 * 9 X, 10 L, 11 R. N64: A -> B, B -> Y, the C buttons as the SNES diamond (C-down B, C-left Y, C-up X, C-right A),
 * Start, Z -> Select, L/R, D-pad or stick -> D-pad. */
static uint16_t snes_pad(joypad_port_t port) {
  if (!joypad_is_connected(port)) return 0;
  joypad_inputs_t in = joypad_get_inputs(port);
  uint16_t w = 0;
  if (in.btn.a || in.btn.c_down)  w |= 1u << 0;
  if (in.btn.b || in.btn.c_left)  w |= 1u << 1;
  if (in.btn.z)                   w |= 1u << 2;
  if (in.btn.start)               w |= 1u << 3;
  if (in.btn.d_up    || in.stick_y >  40) w |= 1u << 4;
  if (in.btn.d_down  || in.stick_y < -40) w |= 1u << 5;
  if (in.btn.d_left  || in.stick_x < -40) w |= 1u << 6;
  if (in.btn.d_right || in.stick_x >  40) w |= 1u << 7;
  if (in.btn.c_right)             w |= 1u << 8;
  if (in.btn.c_up)                w |= 1u << 9;
  if (in.btn.l)                   w |= 1u << 10;
  if (in.btn.r)                   w |= 1u << 11;
  return w;
}

/* ---- autoplay (test builds only, -DNATIVE_AUTOPLAY): a route's presses instead of the pad ------------------------ */
#ifdef NATIVE_AUTOPLAY
#include "autoplay_route.h"
static unsigned s_auto_seg, s_auto_left = 0xFFFFFFFFu;
static uint16_t autoplay_pad(void) {
  const unsigned n = sizeof s_autoplay / sizeof s_autoplay[0];
  while (s_auto_seg < n) {
    if (s_auto_left == 0xFFFFFFFFu) s_auto_left = s_autoplay[s_auto_seg].frames;
    if (s_auto_left > 0) { s_auto_left--; return s_autoplay[s_auto_seg].mask; }
    s_auto_seg++;
    s_auto_left = 0xFFFFFFFFu;
  }
  return 0;
}
#endif

/* ---- the picture, by the RDP: the draw list (native_dl.c) ---------------------------------------------------------
 * Fills (the backdrop and its colour-math spans) in fill mode; then the background planes' rectangles (dl_plane, CI8
 * bands of whole plane rows) and every 8x8 tile in standard (1-cycle) mode with
 * the TLUT, alpha compare on (colour index 0 of a bank has alpha 0), point sampling, no dithering, the combiner
 * passing the texel: a palette's RGBA5551 colour reaches the 16-bit frame buffer unchanged. A tile is 32 bytes of
 * CI4 (8 rows of 4 bytes); it is loaded as a 4x8 CI8 image into TMEM rows of 8 bytes and drawn through a CI4 tile
 * descriptor that carries the palette bank. The picture sits at lines PIC_Y.. of the frame. */
static uint16_t s_readout[256 * 8] __attribute__((aligned(16)));

/* TMEM's texel half (2 KB with a TLUT) holds 32 tiles: slot k at rows 8k..8k+7 of one CI4 descriptor (TILE0, 8 texels
 * wide, 256 rows, 8-byte rows) whose palette is the tile's bank; the rectangle's t coordinate picks the slot. A tile
 * already in a slot this frame is drawn without loading it again. Slots are reused round-robin, so a load always goes
 * to the slot used longest ago -- no rectangle in flight reads it -- and libdragon's automatic SYNC_LOAD is off
 * (main); the palette uploads, which do rewrite what rectangles in flight read, get an explicit one. */
#define SLOTS 32
static const uint8_t *s_slot_tex[SLOTS];
static int8_t s_lookup[1024];
static int s_slot_next;
static unsigned s_loads, s_draws;
/* What TMEM's texel half holds: the slots (dl_tile), a page (bg_run), a plane's band (dl_plane), or nothing loaded this
 * frame. A switch to the slots waits for what was drawn before (SYNC_LOAD): slot loads skip that wait themselves. */
enum { TM_NONE, TM_SLOTS, TM_PAGE, TM_BAND, TM_IMG };
static int s_tmem;

static void tmem_reset(void) {
  memset(s_slot_tex, 0, sizeof s_slot_tex);
  memset(s_lookup, -1, sizeof s_lookup);
  s_slot_next = 0;
}
static int tmem_slot(const uint8_t *tex) {
  const unsigned h = ((uintptr_t)tex >> 5) & 1023;
  int s = s_lookup[h];
  if (s >= 0 && s_slot_tex[s] == tex) return s;
  s = s_slot_next;
  s_slot_next = (s_slot_next + 1) & (SLOTS - 1);
  if (s_slot_tex[s]) {
    const unsigned h_old = ((uintptr_t)s_slot_tex[s] >> 5) & 1023;
    if (s_lookup[h_old] == s) s_lookup[h_old] = -1;
  }
  s_slot_tex[s] = tex;
  s_lookup[h] = (int8_t)s;
  rdpq_set_tile(TILE5, FMT_CI8, s * 64, 8, NULL);
  rdpq_set_texture_image_raw(0, PhysicalAddr(tex), FMT_CI8, 4, 8);
  rdpq_load_tile(TILE5, 0, 0, 4, 8);
  s_loads++;
  return s;
}

static void dl_tile(const DlOp *o, int *cur_pal) {
  int x = o->x, y = o->y + PIC_Y, s = 0, tt = 0, w = 8, h = 8;
  const int fh = o->flip & DL_FLIP_H, fv = o->flip & DL_FLIP_V;
  /* the rectangle command takes no negative coordinates: clip the left and top edges here */
  if (x < 0) { s = -x; w += x; x = 0; }
  if (y < 0) { tt = -y; h += y; y = 0; }
  if (w <= 0 || h <= 0) return;
  if (s_tmem != TM_SLOTS) {
    if (s_tmem != TM_NONE) rdpq_sync_load();
    tmem_reset();
    s_tmem = TM_SLOTS;
  }
  const int slot = tmem_slot(o->tex);
  if (o->pal != *cur_pal) {
    rdpq_set_tile(TILE0, FMT_CI4, 0, 8, &(rdpq_tileparms_t){.palette = o->pal});
    rdpq_set_tile_size(TILE0, 0, 0, 8, 256);
    *cur_pal = o->pal;
  }
  /* 10.5 texel coordinates, 5.10 steps; a flipped tile starts at its far texel and steps back */
  const int s0 = fh ? 7 - s : s, t0 = slot * 8 + (fv ? 7 - tt : tt);
  __rdpq_texture_rectangle_raw_fx(TILE0, (uint16_t)(x * 4), (uint16_t)(y * 4), (uint16_t)((x + w) * 4),
                                  (uint16_t)((y + h) * 4), (uint16_t)(s0 * 32), (uint16_t)(t0 * 32),
                                  (int16_t)(fh ? -1024 : 1024), (int16_t)(fv ? -1024 : 1024));
  s_draws++;
}

/* A run of BG tiles (no two overlap, so their order is free): bucketed by (page, bank) -- 192 pages of 32 tiles in the
 * two caches, 16 banks -- then each page loaded into TMEM once (its 32 tiles at rows 0..255 of TILE0) and each tile
 * drawn with one rectangle, t picking its rows. */
#define NPAGES 256
static uint16_t s_bucket_count[NPAGES * 16];
static uint16_t s_order[DL_MAX];
static uint16_t s_key[DL_MAX];
static unsigned s_pages;
static void dl_tile(const DlOp *o, int *cur_pal);
#ifndef BG_RUN_SORT_MIN
#define BG_RUN_SORT_MIN 1000     /* measured 12-05: gameplay runs (under 1000 tiles) are cheaper through the slots */
#endif
/* BG_RUN_SORT_MIN: a shorter run (a line or a few of an HDMA effect) is drawn through the slots */
static void bg_run(const DlOp *op, int n, int *cur_pal) {
  if (n < BG_RUN_SORT_MIN) {
    for (int i = 0; i < n; i++) dl_tile(&op[i], cur_pal);
    return;
  }
  /* page numbers: the tile's address with the low 10 bits cleared, as an index from the lower cache */
  extern const uint8_t *native_dl_page_base(void);
  const uintptr_t base = (uintptr_t)native_dl_page_base();
  unsigned kmin = NPAGES * 16, kmax = 0;
  for (int i = 0; i < n; i++) {
    unsigned page = (unsigned)(((uintptr_t)op[i].tex - base) >> 10) & (NPAGES - 1);
    unsigned k = page * 16 + op[i].pal;
    s_key[i] = (uint16_t)k;
    if (k < kmin) kmin = k;
    if (k > kmax) kmax = k;
  }
  memset(&s_bucket_count[kmin], 0, (kmax - kmin + 1) * sizeof s_bucket_count[0]);
  for (int i = 0; i < n; i++) s_bucket_count[s_key[i]]++;
  unsigned sum = 0;
  for (unsigned k = kmin; k <= kmax; k++) { unsigned c = s_bucket_count[k]; s_bucket_count[k] = (uint16_t)sum; sum += c; }
  for (int i = 0; i < n; i++) s_order[s_bucket_count[s_key[i]]++] = (uint16_t)i;
  int cur_page = -1;
  for (int j = 0; j < n; j++) {
    const DlOp *o = &op[s_order[j]];
    const int page = s_key[s_order[j]] >> 4;
    if (page != cur_page) {
      const uint8_t *pg = (const uint8_t *)((uintptr_t)o->tex & ~(uintptr_t)1023);
      rdpq_sync_load();
      rdpq_set_texture_image_raw(0, PhysicalAddr(pg), FMT_CI8, 4, 256);
      rdpq_set_tile(TILE5, FMT_CI8, 0, 8, NULL);
      rdpq_load_tile(TILE5, 0, 0, 4, 256);
      cur_page = page;
      s_pages++;
    }
    if (o->pal != *cur_pal) {
      rdpq_set_tile(TILE0, FMT_CI4, 0, 8, &(rdpq_tileparms_t){.palette = o->pal});
      rdpq_set_tile_size(TILE0, 0, 0, 8, 256);
      *cur_pal = o->pal;
    }
    int x = o->x, y = o->y + PIC_Y, s = 0, tt = 0, w = 8, h = 8;
    const int fh = o->flip & DL_FLIP_H, fv = o->flip & DL_FLIP_V;
    if (x < 0) { s = -x; w += x; x = 0; }
    if (y < 0) { tt = -y; h += y; y = 0; }
    if (w <= 0 || h <= 0) continue;
    const int row0 = (int)(((uintptr_t)o->tex >> 5) & 31) * 8;
    const int s0 = fh ? 7 - s : s, t0 = row0 + (fv ? 7 - tt : tt);
    __rdpq_texture_rectangle_raw_fx(TILE0, (uint16_t)(x * 4), (uint16_t)(y * 4), (uint16_t)((x + w) * 4),
                                    (uint16_t)((y + h) * 4), (uint16_t)(s0 * 32), (uint16_t)(t0 * 32),
                                    (int16_t)(fh ? -1024 : 1024), (int16_t)(fv ? -1024 : 1024));
    s_draws++;
  }
  tmem_reset();                       /* the slots' tiles are gone from TMEM */
  s_tmem = TM_PAGE;
}

/* A background plane's rectangle (DL_PLANE; native_dl.c). TMEM's texel half holds a band of whole plane rows -- 2 KB:
 * 4 rows of a 512-pixel plane, 8 of a 256-pixel one -- loaded through TILE1 (one LOAD_BLOCK) and drawn through TILE2 (CI8, the row
 * pitch the plane's, s wrapping at its width: the BG's horizontal wrap-around); each run of screen lines inside a band
 * is one rectangle, t picking its row. A band already in TMEM is not loaded again (consecutive rectangles of a pass,
 * the one-line runs of an HDMA scroll). Every band load waits for the rectangles before it (SYNC_LOAD). */
static const uint8_t *s_band_px;          /* the plane whose rows [s_band_r0, s_band_r0 + s_band_n) TMEM holds, or NULL */
static int s_band_r0, s_band_n, s_band_wlog = -1;
static unsigned s_bands;

static void dl_plane(const DlOp *o) {
  const int W = 1 << o->wlog, H = 1 << o->hlog, R = 2048 >> o->wlog;
  if (s_tmem != TM_BAND) { s_band_px = NULL; s_tmem = TM_BAND; }   /* the band load below waits (SYNC_LOAD) */
  if (o->wlog != s_band_wlog) {
    /* the band load is one LOAD_BLOCK (the rows are consecutive in RDRAM): the tile as 16-bit texels and no RDRAM
     * skip, the TMEM line the plane's width (libdragon's rdpq_load_block) */
    rdpq_set_tile(TILE1, FMT_RGBA16, 0, 0, NULL);
    rdpq_set_tile(TILE2, FMT_CI8, 0, W, &(rdpq_tileparms_t){.s.mask = o->wlog});
    rdpq_set_tile_size(TILE2, 0, 0, W, R);
    s_band_wlog = o->wlog;
    s_band_px = NULL;
  }
  int y = o->y;
  while (y < o->y1) {
    const int row = (o->v + (y - o->y)) & (H - 1);
    if (s_band_px != o->tex || row < s_band_r0 || row >= s_band_r0 + s_band_n) {
      const int r0 = row & ~(R - 1);
      rdpq_sync_load();
      rdpq_set_texture_image_raw(0, PhysicalAddr(o->tex + (size_t)r0 * W), FMT_RGBA16, W / 2, R);
      rdpq_load_block(TILE1, 0, 0, (W * R) / 2, W);
      s_band_px = o->tex; s_band_r0 = r0; s_band_n = R;
      s_bands++;
    }
    int n = s_band_r0 + s_band_n - row;
    if (n > o->y1 - y) n = o->y1 - y;
    __rdpq_texture_rectangle_raw_fx(TILE2, (uint16_t)(o->x * 4), (uint16_t)((y + PIC_Y) * 4), (uint16_t)(o->x1 * 4),
                                    (uint16_t)((y + n + PIC_Y) * 4), (uint16_t)(o->u * 32),
                                    (uint16_t)((row - s_band_r0) * 32), 1024, 1024);
    s_draws++;
    y += n;
  }
}

/* A CPU-composed RGBA5551 image (DL_IMG16: colour math with the subscreen, native_dl.c sub_overlay): rows of 256
 * pixels from o->tex, line o->y first. Bands of up to 4 rows (2 KB: TMEM's lower half, so the TLUT above it stays)
 * are loaded with one LOAD_BLOCK through TILE3 and drawn through TILE4 (RGBA16, 512-byte rows), the palette mode off
 * for them. */
static void dl_img16(const DlOp *o) {
  if (s_tmem != TM_IMG) { s_tmem = TM_IMG; s_band_px = NULL; }
  rdpq_mode_tlut(TLUT_NONE);
  rdpq_set_tile(TILE3, FMT_RGBA16, 0, 0, NULL);
  rdpq_set_tile(TILE4, FMT_RGBA16, 0, 512, NULL);
  rdpq_set_tile_size(TILE4, 0, 0, 256, 4);
  const uint16_t *img = (const uint16_t *)(const void *)o->tex;
  for (int y = o->y; y < o->y1; y += 4) {
    const int n = o->y1 - y < 4 ? o->y1 - y : 4;
    rdpq_sync_load();
    rdpq_set_texture_image_raw(0, PhysicalAddr(img + (size_t)(y - o->y) * 256), FMT_RGBA16, 256, n);
    rdpq_load_block(TILE3, 0, 0, (uint16_t)(256 * n), 512);
    __rdpq_texture_rectangle_raw_fx(TILE4, (uint16_t)(o->x * 4), (uint16_t)((y + PIC_Y) * 4), (uint16_t)(o->x1 * 4),
                                    (uint16_t)((y + n + PIC_Y) * 4), (uint16_t)(o->x * 32), 0, 1024, 1024);
    s_draws++;
  }
  rdpq_mode_tlut(TLUT_RGBA16);
}

/* The frames handed to the RDP and the frames it has finished drawing (rdpq_detach_cb, under interrupt): the subscreen
 * overlay is one buffer, written again only once the last frame's drawing no longer reads it (native_dl.c). */
static volatile uint32_t s_frames_sent, s_frames_drawn;
static void frame_drawn(void *disp) { s_frames_drawn++; display_show((surface_t *)disp); }
void native_dl_overlay_reuse(void) {
  while (s_frames_drawn != s_frames_sent) { }
}

static void draw_frame(surface_t *disp) {
  rdpq_attach(disp, NULL);
  rdpq_set_mode_fill(RGBA32(0, 0, 0, 255));
  if (g_dl.blank) {
    rdpq_fill_rectangle(0, 0, NP_W, 240);
  } else {
    rdpq_fill_rectangle(0, 0, NP_W, PIC_Y);
    rdpq_fill_rectangle(0, PIC_Y + NP_H, NP_W, 240);
    data_cache_hit_writeback(g_dl.tlut, sizeof g_dl.tlut);
    /* the fills come first in every list */
    int i = 0;
    for (; i < g_dl.n && (g_dl.op[i].op == DL_FILL || g_dl.op[i].op == DL_SCISSOR); i++) {
      const DlOp *o = &g_dl.op[i];
      if (o->op == DL_FILL) {
        rdpq_set_fill_color(color_from_packed16(o->colour));
        rdpq_fill_rectangle(o->x, o->y + PIC_Y, o->x1, o->y1 + PIC_Y);
      }
    }
    rdpq_set_mode_standard();
    rdpq_mode_tlut(TLUT_RGBA16);
    rdpq_mode_alphacompare(1);
    rdpq_mode_filter(FILTER_POINT);
    rdpq_mode_dithering(DITHER_NONE_NONE);
    rdpq_mode_combiner(RDPQ_COMBINER_TEX);
    tmem_reset();                                         /* TILE7 is libdragon's own (its TLUT upload uses it) */
    s_tmem = TM_NONE;
    s_band_px = NULL;
    s_band_wlog = -1;
    int cur_pal = -1;
    for (; i < g_dl.n; i++) {
      const DlOp *o = &g_dl.op[i];
      if (o->op == DL_TILE && !o->pad) {
        int j = i + 1;
        while (j < g_dl.n && g_dl.op[j].op == DL_TILE && !g_dl.op[j].pad) j++;
        bg_run(o, j - i, &cur_pal);
        i = j - 1;
        continue;
      }
      switch (o->op) {
        case DL_TILE: dl_tile(o, &cur_pal); break;
        case DL_PLANE: dl_plane(o); break;
        case DL_IMG16: dl_img16(o); break;
        case DL_TLUT: rdpq_sync_load(); rdpq_tex_upload_tlut(g_dl.tlut[o->pal], 0, 256); cur_pal = -1; break;
        case DL_SCISSOR: rdpq_set_scissor(o->x, o->y + PIC_Y, o->x1, o->y1 + PIC_Y); break;
        case DL_FILL: break;      /* only at the start (above) */
      }
    }
    rdpq_set_scissor(0, 0, NP_W, 240);
  }
  /* the speed readout under the picture */
  data_cache_hit_writeback(s_readout, sizeof s_readout);
  rdpq_sync_load();
  rdpq_set_mode_copy(false);
  surface_t ro = surface_make(s_readout, FMT_RGBA16, 256, 8, 512);
  rdpq_tex_blit(&ro, 0, PIC_Y + NP_H, NULL);
#ifdef NATIVE_FB_HASH
  /* check builds: every 30th frame, the picture the RDP drew, hashed as the PC hashes its draw list's picture
   * (pc_main.c --fb-hash): FNV-1a over each pixel's 15 colour bits, rows 0..223 */
  if (g_native_frame % 30 == 0) {
    rdpq_detach_wait();
    const uint16_t *fb = (const uint16_t *)UncachedAddr(disp->buffer);
    uint32_t hsh = 2166136261u;
    for (int y = 0; y < NP_H; y++)
      for (int x = 0; x < NP_W; x++) {
        uint16_t v = (uint16_t)(fb[(y + PIC_Y) * (disp->stride / 2) + x] & 0xFFFE);
        hsh ^= (uint8_t)(v >> 8); hsh *= 16777619u;
        hsh ^= (uint8_t)v; hsh *= 16777619u;
      }
    fprintf(stderr, "FB f=%u h=%08lx\n", (unsigned)g_native_frame, (unsigned long)hsh);
    display_show(disp);
    return;
  }
#endif
  s_frames_sent++;
  rdpq_detach_cb(frame_drawn, disp);           /* = rdpq_detach_show, counting the frame drawn */
}

/* ---- sound out: the S-DSP's samples (native_apu.c) to the AI at 32 kHz ------------------------------------------
 * native_audio_out() files the samples in a ring; audio_feed() hands what fits to libdragon's AI buffers. The play
 * build keeps the APU in real time: each frame it advances by what the AI has played since (apu_frame_clocks), as the
 * SNES's APU runs on its own clock whatever the game's frame rate; a long load that ran the APU ahead drops its
 * oldest samples. Test builds (NATIVE_AUTOPLAY) keep the SNES's 17,039 clocks a frame, so their sound is the PC
 * harness's sample for sample: "AU" lines carry a hash of every sample as pc_main.c prints it. */
/* the ring holds what the AI's buffers cannot take yet: the play build makes at most 4096 samples a frame, counting
 * what is queued (apu_frame_clocks); the test builds' AU hashes are taken before it */
#define AU_RING 4096u
static int16_t s_au[AU_RING * 2];
static uint32_t s_au_r, s_au_w;
static uint32_t s_au_hash = 2166136261u;
static uint64_t s_au_frames;
static bool s_audio_on;
void native_audio_out(const int16_t *lr, uint32_t frames) {
  for (uint32_t i = 0; i < frames; i++) {
#ifdef NATIVE_AUTOPLAY
    for (int c = 0; c < 2; c++) {
      s_au_hash ^= (uint8_t)lr[i * 2 + c]; s_au_hash *= 16777619u;
      s_au_hash ^= (uint8_t)((uint16_t)lr[i * 2 + c] >> 8); s_au_hash *= 16777619u;
    }
#endif
    if (s_au_w - s_au_r >= AU_RING) s_au_r++;            /* full: the oldest goes */
    const uint32_t w = s_au_w++ & (AU_RING - 1);
    s_au[w * 2] = lr[i * 2];
    s_au[w * 2 + 1] = lr[i * 2 + 1];
  }
  s_au_frames += frames;
}
static void audio_feed(void) {
  if (!s_audio_on) return;
  while (s_au_r != s_au_w) {
    const uint32_t r = s_au_r & (AU_RING - 1);
    uint32_t n = s_au_w - s_au_r;
    if (n > AU_RING - r) n = AU_RING - r;
    const int k = audio_push(&s_au[r * 2], (int)n, false);
    s_au_r += (uint32_t)k;
    if (k < (int)n) break;
  }
}
#ifndef NATIVE_AUTOPLAY
/* the APU clocks for this frame: enough samples to bring what is queued for the AI back to about two of its buffers
 * and two frames (32 clocks a sample) */
static uint32_t apu_frame_clocks(void) {
  const int buf = audio_get_buffer_length();
  const int queued = audio_get_queued_buffers() * buf + (int)(s_au_w - s_au_r) + (int)native_apu_pending_samples();
  int need = 2 * buf + 1066 - queued;
  if (need < 0) need = 0;
  if (need > 4096) need = 4096;
  return (uint32_t)need * 32u;
}
#endif

static void set_readout(const char *text) {
  surface_t s = surface_make(s_readout, FMT_RGBA16, 256, 8, 512);
  graphics_draw_box(&s, 0, 0, 256, 8, graphics_make_color(0, 0, 0, 255));
  graphics_set_color(graphics_make_color(255, 255, 0, 255), graphics_make_color(0, 0, 0, 255));
  graphics_draw_text(&s, 2, 0, text);
}

/* ---- the frame loop ----------------------------------------------------------------------------------------------- */
/* The frame buffers: three (one shown, one waiting, one being drawn); a game whose RDRAM is short builds with two
 * (-DNATIVE_FB_COUNT=2: 123 KB more heap at 256x240x16; the draw then waits for the shown buffer's flip). */
#ifndef NATIVE_FB_COUNT
#define NATIVE_FB_COUNT 3
#endif
int main(void) {
  debug_init_isviewer();
  debug_init_usblog();
  dfs_init(DFS_DEFAULT_LOCATION);
  display_init(RESOLUTION_256x240, DEPTH_16_BPP, NATIVE_FB_COUNT, GAMMA_NONE, FILTERS_RESAMPLE);
  rdpq_init();
  rdpq_config_disable(RDPQ_CFG_AUTOSYNCLOAD);    /* draw_frame keeps TMEM loads apart from what is being drawn */
  joypad_init();
  if (!is_memory_expanded()) NATIVE_STOP("this ROM needs the 8 MiB Expansion Pak");
#if NATIVE_HAVE_SPC_DRIVER
  g_native_apu_mode = NATIVE_APU_NATIVE;           /* the recompiled sound driver and the S-DSP (native_apu.c) */
  audio_init(32000, AUDIO_INIT_LATENCY_MS(100));
  s_audio_on = true;
  fprintf(stderr, "zamn native: audio %d Hz, %d buffers of %d samples\n", audio_get_frequency(), audio_get_num_buffers(),
          audio_get_buffer_length());
#endif
#ifdef NATIVE_NO_PLANES
  { extern int g_dl_no_planes; g_dl_no_planes = 1; }   /* measurement builds: every BG by the tile path */
#endif

  uint32_t rom_size = 0;
  g_rom = load_cart(&rom_size);
  g_rom_size = rom_size;
  char crc[16];
  snprintf(crc, sizeof crc, "%08lx", (unsigned long)crc32_compute(g_rom, g_rom_size));
  if (strcmp(crc, SNESRECOMP_ROM_EXPECTED_CRC32) != 0)
    NATIVE_STOP("the SNES image's CRC32 %s is not the one the native code was made from (%s)", crc,
                SNESRECOMP_ROM_EXPECTED_CRC32);

  native_hw_rom_loaded();
  native_hw_reset();
  cpu_state_init(&g_cpu, g_ram);
  native_sched_init();
  fprintf(stderr, "zamn native: scheduler up, reset vector entered next\n");
  {
    heap_stats_t hs;
    sys_get_heap_stats(&hs);
    fprintf(stderr, "zamn native: heap total %d used %d free %d\n", hs.total, hs.used, hs.free);
  }

  uint32_t reported = 0;
  uint64_t t_logic = 0, t_ppu = 0, t_apu = 0, t_draw = 0, t_wait = 0, sec_start = get_ticks();
  unsigned frames_sec = 0, fps = 0;
  char line[64];
  set_readout("");
  for (;;) {
#ifdef NATIVE_PAD_LOG
    fprintf(stderr, "F f=%u;\n", (unsigned)g_native_frame);   /* test builds: the frame each pass starts (routes/n64_pad_route.js) */
#endif
    uint64_t t0 = get_ticks();
    native_run_until_wait();
    if (g_native_frame < 4) fprintf(stderr, "frame %u at WAI\n", (unsigned)g_native_frame);
    joypad_poll();
#ifdef NATIVE_AUTOPLAY
#ifdef NATIVE_AUTOPLAY_POKE
    /* test builds: the PC harness's "poke" (pc_main.c), a WRAM word held at a value over a window of frames, e.g.
     * -DNATIVE_AUTOPLAY_POKE=0x1E7C,2,1974,450 as routes/native_level2_test.txt (the level number, to start the second
     * level from route 2's presses) */
    {
      static const unsigned pk[4] = {NATIVE_AUTOPLAY_POKE};
      if (g_native_frame >= pk[2] && g_native_frame < pk[2] + pk[3]) {
        g_ram[pk[0]] = (uint8_t)pk[1];
        g_ram[pk[0] + 1] = (uint8_t)(pk[1] >> 8);
      }
    }
#endif
    native_hw_frame_begin(autoplay_pad(), 0);
#else
    {
      const uint16_t pad1 = snes_pad(JOYPAD_PORT_1), pad2 = snes_pad(JOYPAD_PORT_2);
#ifdef NATIVE_PAD_LOG
      /* test builds: the SNES pad word whenever it changes (bits as snes_pad: 0 B, 1 Y, 2 Select, 3 Start, 4 Up,
       * 5 Down, 6 Left, 7 Right, 8 A, 9 X, 10 L, 11 R) */
      static uint16_t last = 0xFFFF;
      if (pad1 != last) { fprintf(stderr, "PAD f=%u snes=%03x\n", (unsigned)g_native_frame, pad1); last = pad1; }
#endif
      native_hw_frame_begin(pad1, pad2);
    }
#endif
    native_hw_set_vblank(true);
    native_take_nmi();
    native_hw_set_vblank(false);
    uint64_t t1 = get_ticks();
    native_ppu_snapshot();
#ifdef NATIVE_AUTOPLAY_FAST_TO
    /* test builds: until this frame no picture is built or drawn (HDMA still runs, so the game's state is the same),
     * so a measurement reaches gameplay in seconds */
    if (g_native_frame < NATIVE_AUTOPLAY_FAST_TO) {
      if (g_native_frame % 256 == 0) fprintf(stderr, "fast f=%u\n", (unsigned)g_native_frame);
      native_hw_apu_frame();                     /* the APU keeps its time (and its sound) through the fast frames */
      audio_feed();
      continue;
    }
#endif
    native_dl_build();
    uint64_t t2 = get_ticks();
#if !defined(NATIVE_AUTOPLAY)
    if (s_audio_on) { extern uint32_t g_native_apu_frame_clocks; g_native_apu_frame_clocks = apu_frame_clocks(); }
#endif
    native_hw_apu_frame();
    audio_feed();
#ifdef NATIVE_AUTOPLAY
#ifdef NATIVE_APU_PLAY
    /* here the samples are through frame f-2 (frame f-1's are taken after this frame's drawing): printed two frames
     * later, at the same sample count (n) as the in-frame builds */
    if (g_native_frame % 30 == 2)
#else
    if (g_native_frame % 30 == 0)
#endif
      fprintf(stderr, "AU f=%u n=%llu h=%08lx\n", (unsigned)g_native_frame, (unsigned long long)s_au_frames,
              (unsigned long)s_au_hash);
#endif
    uint64_t t3 = get_ticks();
    if (g_ppu_unsupported & ~reported) {
      for (int b = 0; b < 32; b++)
        if ((g_ppu_unsupported & ~reported) >> b & 1)
          fprintf(stderr, "PPU: the game used %s (frame %u); drawn as if off\n", native_ppu_unsupported_name(b),
                  (unsigned)g_native_frame);
      reported = g_ppu_unsupported;
    }
    surface_t *disp = display_get();
    uint64_t t4 = get_ticks();
    draw_frame(disp);
    native_apu_send();                           /* the S-DSP's work for this frame, after its drawing commands */
    uint64_t t5 = get_ticks();
    t_logic += t1 - t0; t_ppu += t2 - t1; t_apu += t3 - t2; t_wait += t4 - t3; t_draw += t5 - t4;
    frames_sec++;
    if (t5 - sec_start >= TICKS_PER_SECOND) {
      fps = frames_sec;
      unsigned n = frames_sec ? frames_sec : 1;
      extern uint64_t g_rsp_wait_ticks, g_rsp_drain_ticks;   /* in apu: the CPU waiting for the RSP */
      fprintf(stderr, "S f=%u fps=%u logic=%lluus ppu=%lluus apu=%lluus rspw=%lluus drain=%lluus wait=%lluus draw=%lluus loads=%u pages=%u draws=%u bands=%u\n",
              (unsigned)g_native_frame, fps, TICKS_TO_US(t_logic) / n, TICKS_TO_US(t_ppu) / n,
              TICKS_TO_US(t_apu) / n, TICKS_TO_US(g_rsp_wait_ticks) / n, TICKS_TO_US(g_rsp_drain_ticks) / n,
              TICKS_TO_US(t_wait) / n, TICKS_TO_US(t_draw) / n, s_loads / n, s_pages / n, s_draws / n, s_bands / n);
      g_rsp_wait_ticks = g_rsp_drain_ticks = 0;
#ifdef NATIVE_STACK_PROBE
      {
        heap_stats_t hs;
        sys_get_heap_stats(&hs);
        fprintf(stderr, "K f=%u stack_hw=%u coros=%u peak=%u heap_free=%d\n", (unsigned)g_native_frame,
                (unsigned)g_coro_stack_hw, (unsigned)g_coro_live, (unsigned)g_coro_peak, hs.free);
      }
#endif
      s_loads = s_draws = s_pages = s_bands = 0;
      snprintf(line, sizeof line, "%ufps L%llu P%llu A%llu", fps, TICKS_TO_US(t_logic) / n / 100,
               TICKS_TO_US(t_ppu) / n / 100, TICKS_TO_US(t_apu) / n / 100);
      set_readout(line);
      t_logic = t_ppu = t_apu = t_draw = t_wait = 0;
      frames_sec = 0;
      sec_start = t5;
    }
  }
}
