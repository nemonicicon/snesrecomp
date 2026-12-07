/* native_spc.h -- what the recompiled sound driver (spc/gen/spc_driver.c, written by spc/spc_recomp.py) runs on:
 * the SPC700's registers and flags, its time in clocks, and its memory and I/O (native_apu.c).
 *
 * Memory: the 64 KB ARAM the game's upload filled (g_aram). $F0-$FF are the SPC700's I/O registers -- the timers,
 * the S-DSP's address and data, the four ports -- and go to native_apu.c; every other address is ARAM itself (a
 * constant address folds to a plain load or store). The direct page is page 0 (the driver never sets P). */
#ifndef NATIVE_SPC_H
#define NATIVE_SPC_H
#include <stdint.h>

typedef struct SpcCore {
  uint8_t *ram;                 /* the ARAM (g_aram) */
  uint8_t a, x, y, sp;
  uint8_t n, v, p, h, z, c;     /* flags, one byte each (the driver never pushes PSW) */
  uint64_t t;                   /* SPC700 clocks since power-on, at the end of the instruction being run */
  uint64_t limit;               /* the game's present: the driver runs until its time reaches this at its idle loop */
  uint16_t resume;              /* 0: start at the entry; else the idle loop head to go on from */
} SpcCore;

void spc_driver_run(SpcCore *s);                       /* spc/gen/spc_driver.c */
uint8_t spc_io_read(SpcCore *s, uint16_t a);           /* native_apu.c */
void spc_io_write(SpcCore *s, uint16_t a, uint8_t v);
void spc_idle(SpcCore *s);
_Noreturn void spc_stop(SpcCore *s, uint16_t pc, const char *why, unsigned v);

static inline uint8_t rd(SpcCore *s, uint16_t a) {
  return (a >= 0xF0 && a <= 0xFF) ? spc_io_read(s, a) : s->ram[a];
}
extern uint8_t g_aram_dirty[256];               /* ARAM pages written since the RSP last had them (native_apu.c) */
static inline void wr(SpcCore *s, uint16_t a, uint8_t v) {
  if (a >= 0xF0 && a <= 0xFF) spc_io_write(s, a, v);
  else { s->ram[a] = v; g_aram_dirty[a >> 8] = 1; }
}
/* a word from the direct page: the high byte wraps within page 0 */
static inline uint16_t rd16dp(SpcCore *s, uint8_t d) {
  return (uint16_t)(rd(s, d) | (rd(s, (uint8_t)(d + 1)) << 8));
}
static inline void push(SpcCore *s, uint8_t v) { s->ram[0x100 | s->sp] = v; s->sp--; g_aram_dirty[1] = 1; }
static inline uint8_t pop(SpcCore *s) { s->sp++; return s->ram[0x100 | s->sp]; }

#endif
