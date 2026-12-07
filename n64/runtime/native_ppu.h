/* native_ppu.h -- ZAMN's picture, built from the PPU state the game wrote (NATIVE_PLAN.md stage 3).
 *
 * The CPU turns each background layer into 8-bit colour-index planes, one line at a time with HDMA applied per line,
 * split by tile priority (lo/hi), and each sprite into a small 8-bit image. The colour-index values are CGRAM
 * indices; colour math and brightness live in the two 256-entry palettes (TLUTs), so drawing is nothing but copying
 * indexed texels through a palette with colour index 0 (alpha 0) transparent, in SNES priority order:
 *   backdrop + BG3 lo, OBJ 0, [BG3 hi], OBJ 1, BG2 lo, BG1 lo, OBJ 2, BG2 hi, BG1 hi, OBJ 3, [BG3 hi if BG3 priority]
 * The N64 does that with the RDP (copy mode, TLUT, alpha compare); the PC harness does the same in C for checking.
 *
 * Palette layout (RGBA5551, N64 order: R 15-11, G 10-6, B 5-1, A bit 0):
 *   tlut_bg[i],     i < 128: CGRAM i at the frame's brightness; alpha 0 where i % 16 == 0 (a layer's colour 0)
 *   tlut_bg[128+i], i < 128: the same colour after colour math (BG pixels inside the math region carry bit 7)
 *   tlut_bg[16] / [144]:     the backdrop (CGRAM 0) without / with colour math -- slots no layer pixel can use
 *   tlut_obj[128+i]:         CGRAM 128+i (sprite palettes), alpha 0 where i % 16 == 0
 */
#ifndef ZAMN_NATIVE_PPU_H
#define ZAMN_NATIVE_PPU_H
#include <stdint.h>
#include <stdbool.h>

#define NP_W 256
#define NP_H 224

/* The PPU memories and the registers as the hardware latches them (native_hw.c writes, native_ppu.c reads). */
typedef struct NativePpu {
  uint8_t vram[0x10000], cgram[0x200], oam[0x220];
  uint8_t regs[0x40];                 /* last value written to $2100+n */
  uint16_t hofs[4], vofs[4];          /* BGnHOFS / BGnVOFS through the BGOFS latches */
  uint8_t scroll_prev, scroll_prev2;
  uint8_t fixed[3];                   /* COLDATA: R, G, B (5 bits each) */
  uint8_t dirty4[0x10000 / 32];       /* VRAM written since the 4bpp / 2bpp tile caches last decoded the unit */
  uint8_t dirty2[0x10000 / 16];
  uint8_t dirty4c[0x10000 / 32];      /* the same for the draw list's CI4 caches (native_dl.c) */
  uint8_t cgram_dirty;                /* CGRAM written since the draw list's palettes were last built */
  uint8_t dirty2c[0x10000 / 16];
  /* VRAM words changed since the draw list's background planes last took them in (native_dl.c): bit w & 63 of
   * word w >> 6, for the 32K words. Set by every VRAM write that changes a byte. */
  uint64_t vram_changed[0x8000 / 64];
} NativePpu;
extern NativePpu g_ppu;

/* BG3LO also carries the backdrop (palette slots 16 / 144), so it is opaque everywhere. */
enum { NP_BG3LO, NP_BG3HI, NP_BG2LO, NP_BG2HI, NP_BG1LO, NP_BG1HI, NP_PLANES };
enum { NP_STEP_PLANE, NP_STEP_OBJ };

typedef struct NpSprite {
  int16_t x, y;                       /* screen position; y in 0..255 (rows past 255 wrap to the top) */
  uint8_t w, h;
  uint8_t *pix;                       /* w*h colour indices (128..255), 0 transparent; flips already applied */
} NpSprite;

#define NP_SPR_POOL (128 * 16 * 16 + 16 * 32 * 32)   /* ZAMN uses 8x8 and 16x16 (OBSEL 0); room for some 32x32 */
typedef struct NativeFrame {
  bool blank;                         /* forced blank: the whole picture is black */
  uint8_t plane[NP_PLANES][NP_H][NP_W];
  uint16_t tlut_bg[256], tlut_obj[256];
  /* Sprites per priority, in drawing order (the later one is in front). */
  uint8_t nspr[4];
  NpSprite spr[4][128];
  uint8_t pool[NP_SPR_POOL];
  /* Drawing order: steps of (kind, which): a plane index, or a sprite priority. */
  uint8_t nsteps;
  uint8_t step_kind[16], step_which[16];
  /* Colour math with the subscreen (CGWSEL bit 1): on a line where it applies, the subscreen's pixel under each x --
   * the CGRAM index of the top subscreen BG pixel, or -1 where the subscreen is transparent (the fixed colour). */
  bool sub_line[NP_H];
  int16_t sub_idx[NP_H][NP_W];
} NativeFrame;
extern NativeFrame g_frame;

/* The PPU registers at the start of the frame and after each visible line's HDMA step (the registers HDMA can
 * change, the BG scrolls through their latches, the fixed colour). native_ppu_snapshot runs the HDMA channels the
 * game enabled, once a frame, after the NMI; both picture builders read these. */
typedef struct NpLine { uint8_t r[0x34]; uint16_t hofs[3], vofs[3]; uint8_t fixed[3]; } NpLine;
extern NpLine g_np_start, g_np_line[NP_H];
void native_ppu_snapshot(void);
/* Build g_frame (the CPU-composed planes: the PC harness's reference picture) from the snapshots. */
void native_ppu_build_frame(void);
/* Unsupported PPU features the game used (printed once each by the host; 0 = none). native_ppu_check_unsupported
 * flags this frame's from the snapshots. */
extern uint32_t g_ppu_unsupported;
void native_ppu_check_unsupported(void);
const char *native_ppu_unsupported_name(int bit);
/* Colour math with the subscreen, as the PPU does it, then brightness (line l's CGADSUB, fixed colour, INIDISP): the
 * main pixel's CGRAM index mi plus or minus the subscreen pixel's (si; -1: the subscreen is transparent there, the
 * fixed colour is used and the result is not halved), halved when CGADSUB bit 6 says so, each component clamped to
 * 0..31. RGBA5551, alpha 1. Both picture builders use it. */
uint16_t native_ppu_sub_math(const NpLine *l, unsigned mi, int si);
/* The draw list met colour math with the subscreen it cannot compose (a subscreen BG not kept as a plane): flagged as
 * the unsupported subscreen case, drawn with the fixed colour. */
void native_ppu_flag_subscreen(void);

/* native_hw.c: HDMA, run by the frame builder. */
bool native_hw_hdma_any(void);        /* some HDMA channel is enabled ($420C) */
void native_hw_hdma_init(void);
void native_hw_hdma_line(void);
/* The B-bus registers ($2100 + bit) the enabled HDMA channels write, as a bit mask. */
uint64_t native_hw_hdma_targets(void);

#endif
