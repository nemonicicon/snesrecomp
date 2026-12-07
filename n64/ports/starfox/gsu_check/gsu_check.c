/* gsu_check.c -- PC replay of recorded Super FX tasks (sf_hw.c SF_GSU_DUMP) through a translation of the GSU code:
 *   gsu_check <rom.sfc> <out.txt> <task.bin>...
 * writes one line per task: name, the time, an FNV-1a hash of the 64 KB Game Pak RAM after STOP and every register.
 * Two translations are exact to each other when their out files agree line for line except the time. With
 * -DGSU_PROFILE the generated code counts executed instructions by opcode (gsu_prof[]), printed at the end.
 * Measurement only. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "gsu_rt.h"
#include "gsu_task_io.h"

static uint8_t s_ram[0x10000];
static GsuCore s_gsu;
#ifdef GSU_PROFILE
unsigned long long gsu_prof[256 * 4];
#endif

_Noreturn void gsu_stop(GsuCore *g, uint8_t pbr, uint16_t pc, const char *why, unsigned v) {
  (void)g; fprintf(stderr, "GSU STOP at $%02X:%04X: %s ($%06X)\n", pbr, pc, why, v); exit(3);
}

int main(int argc, char **argv) {
  FILE *rf = fopen(argv[1], "rb"); fseek(rf, 0, SEEK_END); long rs = ftell(rf); fseek(rf, 0, SEEK_SET);
  uint8_t *rom = malloc((size_t)rs); fread(rom, 1, (size_t)rs, rf); fclose(rf);
  FILE *out = fopen(argv[2], "w");
  double total = 0;
  for (int i = 3; i < argc; i++) {
    FILE *f = fopen(argv[i], "rb");
    uint8_t regs[GSU_TASK_REG_BYTES];
    fread(regs, 1, sizeof regs, f); fread(s_ram, 1, sizeof s_ram, f); fclose(f);
    gsu_reset(&s_gsu, rom, (uint32_t)rs, s_ram, sizeof s_ram);
    gsu_task_unpack(&s_gsu, regs);
    s_gsu.sfr |= GSU_SFR_G;
    gsu_update_rombuf(&s_gsu);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    gsu_run(&s_gsu);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double us = (t1.tv_sec - t0.tv_sec) * 1e6 + (t1.tv_nsec - t0.tv_nsec) / 1e3;
    total += us;
    uint32_t h = 2166136261u;
    for (int k = 0; k < 0x10000; k++) { h ^= s_ram[k]; h *= 16777619u; }
    const char *name = strrchr(argv[i], '/'); name = name ? name + 1 : argv[i];
    fprintf(out, "%s %.0f ram=%08x", name, us, h);
    for (int r = 0; r < 16; r++) fprintf(out, " %04x", s_gsu.r[r]);
    fprintf(out, " sfr=%04x pbr=%02x rombr=%02x rambr=%02x cbr=%04x colr=%02x por=%02x ramaddr=%04x\n", s_gsu.sfr,
            s_gsu.pbr, s_gsu.rombr, s_gsu.rambr, s_gsu.cbr, s_gsu.colr, s_gsu.por, s_gsu.ramaddr);
  }
  fprintf(out, "total_us %.0f\n", total);
  fclose(out);
  printf("total %.0f us over %d tasks\n", total, argc - 3);
#ifdef GSU_PROFILE
  FILE *pf = fopen("gsu_prof.txt", "w");
  for (int k = 0; k < 1024; k++) if (gsu_prof[k]) fprintf(pf, "%02X alt%d %llu\n", k & 255, k >> 8, gsu_prof[k]);
  fclose(pf);
#endif
  return 0;
}
