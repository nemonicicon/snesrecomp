/* native_dl.h -- ZAMN's picture as an RDP draw list (NATIVE_PLAN.md stage 3); the drawing itself is the RDP's (the
 * N64) or a C model of the same operations (the PC harness).
 *
 * Backgrounds (12-05): a BG whose map is at most 512 x 512 pixels is kept as a plane in RDRAM -- a byte a pixel, the
 * tile's priority and CGRAM index, redrawn only where VRAM changed -- and a pass is a few DL_PLANE rectangles drawn
 * through the TLUT_PL_* palettes (CI8). Any other BG takes the tile path below. Sprites are always tiles.
 *
 * The tile path: every tile is drawn from a cache of the SNES tiles converted to the N64's 4-bit colour-index format
 * (CI4: 8 rows of 4 bytes, the left pixel in the high nibble), through one of three 256-entry palettes (TLUTs,
 * RGBA5551) with a palette bank of 16 entries per tile; colour index 0 of a bank has alpha 0 and is not drawn:
 *   TLUT_BG12: bank p = CGRAM 16p..16p+15 (BG1/BG2 palettes 0-7); bank 8+p = the same colours after colour math
 *   TLUT_BG3:  bank q = CGRAM 4q..4q+3 in entries 0-3 (BG3's 2bpp palettes 0-7); bank 8+q = after colour math
 *   TLUT_OBJ:  bank 8+p = CGRAM 128+16p.. (sprite palettes 0-7)
 * Brightness is in every palette. The list, in the PPU's mode-1 order (back to front): the backdrop (fills, the
 * colour-math spans in their own colour), BG3 low, sprites 0, [BG3 high], sprites 1, BG2 low, BG1 low, sprites 2,
 * BG2 high, BG1 high, sprites 3, [BG3 high with the BG3 priority bit]. A layer whose pixels take colour math inside
 * the colour window is drawn whole, then drawn again inside each math span (a scissor) with the math banks. HDMA
 * changes are drawn as runs of lines with the same registers. The same unsupported features as native_ppu.c are
 * flagged (g_ppu_unsupported) and drawn as if off.
 */
#ifndef ZAMN_NATIVE_DL_H
#define ZAMN_NATIVE_DL_H
#include <stdint.h>
#include <stdbool.h>
#include "native_ppu.h"

enum { DL_TLUT, DL_SCISSOR, DL_TILE, DL_FILL, DL_BREAK, DL_PLANE, DL_IMG16 };   /* DL_BREAK: the end of a run of BG tiles that may be reordered */
/* TLUT_PL_*: the background planes' palettes (CI8, the pixel byte = priority << 7 | CGRAM index, 0 = transparent):
 * LO draws the low-priority pixels (entries 1-127), HI the high-priority ones (129-255); _MATH after colour math. */
enum { TLUT_BG12, TLUT_BG3, TLUT_OBJ, TLUT_PL_LO, TLUT_PL_HI, TLUT_PL_LO_MATH, TLUT_PL_HI_MATH, TLUT_COUNT };
#define DL_FLIP_H 1
#define DL_FLIP_V 2

/* DL_IMG16: the screen rectangle [x, x1) x [y, y1) from 256-pixel rows of RGBA5551 (tex: the row of line y; pixel
 * (x, y') at element (y' - y) * 256 + x), alpha 0 not drawn: colour math with the subscreen, composed on the CPU.
 * DL_PLANE: the screen rectangle [x, x1) x [y, y1) from a background's plane (see native_dl.c): screen pixel (x + i, y + j)
 * shows the plane's pixel (u + i) mod W, (v + j) mod H through the current TLUT (CI8); W = 1 << wlog, H = 1 << hlog. */
typedef struct DlOp {
  uint8_t op;
  uint8_t pal;            /* DL_TILE: palette bank 0-15; DL_TLUT: which TLUT; DL_PLANE: which BG (0-2) */
  uint8_t flip;           /* DL_TILE: DL_FLIP_H | DL_FLIP_V */
  uint8_t pad;            /* DL_TILE: 1 = a sprite's tile (order matters), 0 = a BG tile (none of a pass overlap) */
  int16_t x, y;           /* DL_TILE: the tile's top left; DL_SCISSOR / DL_FILL / DL_PLANE: top left */
  int16_t x1, y1;         /* DL_SCISSOR / DL_FILL / DL_PLANE: bottom right, exclusive */
  uint16_t colour;        /* DL_FILL: RGBA5551 */
  uint16_t u, v;          /* DL_PLANE: the plane pixel at the top left */
  uint8_t wlog, hlog;     /* DL_PLANE: the plane's size */
  const uint8_t *tex;     /* DL_TILE: 32 bytes of CI4, 8-byte aligned; DL_PLANE: the plane's first pixel */
} DlOp;

#define DL_MAX 2048           /* with the planes a frame lists at most 975 ops on both play routes (12-05); overflow is flagged */
typedef struct DrawList {
  bool blank;             /* forced blank: nothing but black */
  int n;
  uint16_t tlut[TLUT_COUNT][256] __attribute__((aligned(16)));
  DlOp op[DL_MAX];
} DrawList;
extern DrawList g_dl;

/* Build g_dl from the snapshots native_ppu_snapshot took (call it first). */
void native_dl_build(void);
void native_dl_overlay_reuse(void);   /* host: returns once the last frame's drawing no longer reads the overlay */
/* The C model of the RDP's work for a list: what the N64 draws, into a 256x224 RGBA5551 picture. */
void native_dl_draw_sw(const DrawList *dl, uint16_t *fb);

#endif
