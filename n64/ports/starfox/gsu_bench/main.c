/* gsu_bench -- times the translated Super FX code (gsu/gen/gsu_code.c) on the N64 with real tasks.
 *
 * Each task is the GSU's registers and its 64 KB Game Pak RAM at the moment the 65816 started it, recorded from the PC
 * build in Corneria flight (sf_hw.c SF_GSU_DUMP; gsu_task_io.h). For each task: restore, run gsu_run() to STOP, read the
 * VR4300's COUNT register (half the CPU clock, 46.875 MHz) around it. Prints one line per task and a total per SNES frame
 * through the IS-Viewer (the runner's IS-Viewer log). Measurement only. */
#include <libdragon.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gsu_rt.h"
#include "gsu_task_io.h"

static uint8_t s_ram[0x10000] __attribute__((aligned(16)));
static GsuCore s_gsu;

_Noreturn void gsu_stop(GsuCore *g, uint8_t pbr, uint16_t pc, const char *why, unsigned v) {
  (void)g;
  debugf("S GSU STOP at $%02X:%04X: %s ($%06X)\n", pbr, pc, why, v);
  for (;;) {}
}

static uint8_t *load(const char *path, long *size) {
  FILE *f = fopen(path, "rb");
  if (!f) { debugf("S cannot open %s\n", path); for (;;) {} }
  fseek(f, 0, SEEK_END); *size = ftell(f); fseek(f, 0, SEEK_SET);
  uint8_t *d = malloc((size_t)*size);
  fread(d, 1, (size_t)*size, f); fclose(f);
  return d;
}

int main(void) {
  debug_init_isviewer();
  debug_init_usblog();
  dfs_init(DFS_DEFAULT_LOCATION);
  long rom_size, list_size;
  uint8_t *rom = load("rom:/starfox.sfc", &rom_size);
  char *list = (char *)load("rom:/tasks.txt", &list_size);
  list = realloc(list, (size_t)list_size + 1); list[list_size] = 0;
  debugf("S gsu_bench: ROM %ld bytes\n", rom_size);
  uint64_t frame_ticks = 0, all_ticks = 0;
  int frame = -1, frames = 0, tasks = 0;
  for (char *line = strtok(list, "\r\n"); line; line = strtok(NULL, "\r\n")) {
    char path[96];
    snprintf(path, sizeof path, "rom:/tasks/%s", line);
    long sz;
    uint8_t *t = load(path, &sz);
    gsu_reset(&s_gsu, rom, (uint32_t)rom_size, s_ram, sizeof s_ram);
    gsu_task_unpack(&s_gsu, t);
    memcpy(s_ram, t + GSU_TASK_REG_BYTES, sizeof s_ram);
    free(t);
    s_gsu.sfr |= GSU_SFR_G;
    gsu_update_rombuf(&s_gsu);
    int f = atoi(line + 1);
    if (f != frame) {
      if (frame >= 0) { debugf("S frame %d: %lu us\n", frame, (unsigned long)(frame_ticks / 47)); frames++; }
      frame = f; frame_ticks = 0;
    }
#ifdef BENCH_TWICE
    /* the same task again from the same start: the second run finds the code and data in the caches */
    static uint8_t ram0[0x10000]; GsuCore g0 = s_gsu; memcpy(ram0, s_ram, sizeof s_ram);
    uint32_t w0 = C0_COUNT(); gsu_run(&s_gsu); uint32_t w1 = C0_COUNT();
    s_gsu = g0; memcpy(s_ram, ram0, sizeof s_ram);
    uint32_t c0 = C0_COUNT();
    gsu_run(&s_gsu);
    uint32_t c1 = C0_COUNT();
    debugf("S twice %s: first %lu us, again %lu us\n", line, (unsigned long)((uint32_t)(w1 - w0) / 47), (unsigned long)((uint32_t)(c1 - c0) / 47));
#else
    uint32_t c0 = C0_COUNT();
    gsu_run(&s_gsu);
    uint32_t c1 = C0_COUNT();
#endif
    frame_ticks += (uint32_t)(c1 - c0); all_ticks += (uint32_t)(c1 - c0); tasks++;
    debugf("S task %s: %lu us\n", line, (unsigned long)((uint32_t)(c1 - c0) / 47));
  }
  if (frame >= 0) { debugf("S frame %d: %lu us\n", frame, (unsigned long)(frame_ticks / 47)); frames++; }
  debugf("S total %d tasks in %d frames with tasks: %lu us\n", tasks, frames, (unsigned long)(all_ticks / 47));
  debugf("S done\n");
  for (;;) {}
}
