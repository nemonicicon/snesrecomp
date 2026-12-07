/* gsu_task_io.h -- one Super FX task (the GSU's registers when the 65816 starts it, and its 64 KB of Game Pak RAM) as a
 * byte stream with a fixed little-endian layout, so a task recorded on the PC (sf_hw.c, SF_GSU_DUMP) replays on the
 * N64 (gsu_bench). Measurement only; the game never uses it. */
#ifndef STARFOX_GSU_TASK_IO_H
#define STARFOX_GSU_TASK_IO_H
#include <stdint.h>
#include "gsu_rt.h"

#define GSU_TASK_REG_BYTES 64u

static inline void gsu_task_pack(const GsuCore *g, uint8_t out[GSU_TASK_REG_BYTES]) {
  uint8_t *p = out;
  for (int i = 0; i < 16; i++) { *p++ = (uint8_t)g->r[i]; *p++ = (uint8_t)(g->r[i] >> 8); }
  *p++ = (uint8_t)g->sfr; *p++ = (uint8_t)(g->sfr >> 8);
  *p++ = g->pbr; *p++ = g->rombr; *p++ = g->rambr;
  *p++ = (uint8_t)g->cbr; *p++ = (uint8_t)(g->cbr >> 8);
  *p++ = g->scbr; *p++ = g->scmr; *p++ = g->colr; *p++ = g->por; *p++ = g->bramr; *p++ = g->vcr; *p++ = g->cfgr;
  *p++ = g->clsr;
  *p++ = (uint8_t)g->ramaddr; *p++ = (uint8_t)(g->ramaddr >> 8);
  *p++ = g->romdr; *p++ = (uint8_t)g->irq_pending;
  while (p < out + GSU_TASK_REG_BYTES) *p++ = 0;
}

static inline void gsu_task_unpack(GsuCore *g, const uint8_t in[GSU_TASK_REG_BYTES]) {
  const uint8_t *p = in;
  for (int i = 0; i < 16; i++) { g->r[i] = (uint16_t)(p[0] | p[1] << 8); p += 2; }
  g->sfr = (uint16_t)(p[0] | p[1] << 8); p += 2;
  g->pbr = *p++; g->rombr = *p++; g->rambr = *p++;
  g->cbr = (uint16_t)(p[0] | p[1] << 8); p += 2;
  g->scbr = *p++; g->scmr = *p++; g->colr = *p++; g->por = *p++; g->bramr = *p++; g->vcr = *p++; g->cfgr = *p++;
  g->clsr = *p++;
  g->ramaddr = (uint16_t)(p[0] | p[1] << 8); p += 2;
  g->romdr = *p++; g->irq_pending = *p++ != 0;
  g->pixel[0].offset = g->pixel[1].offset = 0xFFFFu;   /* the plot cache is empty when a task starts (flushed at STOP) */
  g->pixel[0].bitpend = g->pixel[1].bitpend = 0;
}
#endif
