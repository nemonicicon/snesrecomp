/* pc_main.c -- the PC harness of the native ZAMN runtime (NATIVE_PLAN.md stages 1 and 3, checked on the PC).
 *
 *   zamn_native.exe --rom <file.sfc> [--frames N] [--script route.txt] [--dumps DIR] [--dump-every K] [--hash-log]
 *                   [--png-dir DIR] [--png-every K]
 *
 * One frame = the game reaches a WAI (the frame boundary), the state is dumped as the reference dumps it (the game
 * sitting at WAI, before the NMI), the vblank NMI is taken, the picture of the new frame is built (native_ppu.c) and,
 * when asked, drawn the way the N64's RDP draws it (palette lookup, colour index alpha 0 transparent, SNES priority
 * order) and written as a PNG. The APU stand-in runs a frame.
 * Scripts use snesrecomp's route grammar (subset): wait N | press a+b [N] (held N frames, then one idle frame) |
 * shot <tag> | dump <tag> | quit.
 * --hash-log prints "H f=N wram=XXXXXXXX vram=XXXXXXXX" (FNV-1a 32 over the dump bytes) every frame.
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "native.h"
#include "native_ppu.h"
#include "native_dl.h"
#include "crc32.h"
#include "snesrecomp_rom_identity.h"

static const char *s_dump_dir, *s_png_dir;
static bool s_check_dl;                 /* --check-dl: every frame, the draw list's picture against the planes' */
static bool s_fb_hash;                  /* --fb-hash: every 30th frame, the draw list's picture hashed as the N64 does */
static uint16_t s_fb_dl[NP_H * NP_W];
static unsigned s_dl_frames_bad, s_dl_frames, s_dl_first_bad = 0xFFFFFFFFu, s_dl_ops_max;

static void write_file(const char *dir, const char *tag, const char *kind, const void *data, size_t n) {
  char path[1024];
  snprintf(path, sizeof path, "%s/%s.%s", dir, tag, kind);
  FILE *f = fopen(path, "wb");
  if (!f) { fprintf(stderr, "cannot write %s\n", path); return; }
  fwrite(data, 1, n, f);
  fclose(f);
}

static void dump_state(const char *tag) {
  if (!s_dump_dir) return;
  write_file(s_dump_dir, tag, "wram.bin", g_ram, sizeof g_ram);
  write_file(s_dump_dir, tag, "vram.bin", native_hw_vram(), 0x10000);
  write_file(s_dump_dir, tag, "cgram.bin", native_hw_cgram(), 0x200);
  write_file(s_dump_dir, tag, "oam.bin", native_hw_oam(), 0x220);
  write_file(s_dump_dir, tag, "regs.bin", native_hw_ppu_regs(), 0x40);
}

/* ---- NATIVE_BG_CENSUS=1: the background set-up of each scene and how much of VRAM changes a frame ----------------
 * A scene = the frames with the same BGMODE, BGnSC, BG12NBA/BG34NBA, TM and HDMA targets. Per scene: frames, and for
 * each BG the frames in which its map / its character area (1024 tiles from the base) changed and the bytes changed,
 * then the sprites' character area. Printed when the scene ends. */
static bool s_census;
static uint8_t s_census_prev[0x10000];
static struct {
  bool on;
  uint8_t key[10];
  uint64_t hd;
  unsigned first, frames, map_frames[3], map_bytes[3], chr_frames[3], chr_bytes[3], obj_frames, obj_bytes;
} s_cen;
static void census_print(void) {
  if (!s_cen.frames) return;
  const uint8_t *k = s_cen.key;
  printf("SCENE f=%u..%u (%u frames) mode=%02X sc=%02X/%02X/%02X nba=%02X/%02X tm=%02X obsel=%02X ts=%02X cgwsel=%02X hdma=%llx\n",
         s_cen.first, s_cen.first + s_cen.frames - 1, s_cen.frames, k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7], k[8], k[9],
         (unsigned long long)s_cen.hd);
  for (int bg = 0; bg < 3; bg++)
    printf("  bg%d map: %u frames changed, %u bytes; chr: %u frames, %u bytes\n", bg + 1, s_cen.map_frames[bg],
           s_cen.map_bytes[bg], s_cen.chr_frames[bg], s_cen.chr_bytes[bg]);
  printf("  obj chr: %u frames changed, %u bytes\n", s_cen.obj_frames, s_cen.obj_bytes);
}
static unsigned census_count(const uint8_t *v, unsigned byte0, unsigned bytes) {
  unsigned n = 0;
  for (unsigned i = 0; i < bytes; i++) { unsigned a = (byte0 + i) & 0xFFFF; n += v[a] != s_census_prev[a]; }
  return n;
}
static void census_frame(void) {
  const uint8_t *r = g_np_start.r, *v = native_hw_vram();
  const uint8_t key[10] = {r[0x05], r[0x07], r[0x08], r[0x09], r[0x0B], r[0x0C], r[0x2C], r[0x01], r[0x2D], r[0x30]};
  const uint64_t hd = native_hw_hdma_targets();
  if (!s_cen.on || memcmp(key, s_cen.key, sizeof key) || hd != s_cen.hd) {
    census_print();
    memset(&s_cen, 0, sizeof s_cen);
    s_cen.on = true;
    memcpy(s_cen.key, key, sizeof key);
    s_cen.hd = hd;
    s_cen.first = g_native_frame;
  }
  s_cen.frames++;
  for (int bg = 0; bg < 3; bg++) {
    const uint8_t sc = r[0x07 + bg];
    const unsigned map0 = (unsigned)(sc & 0xFC) << 9, map_bytes = 0x800u << ((sc & 1) + ((sc >> 1) & 1));
    const uint8_t nba = bg < 2 ? r[0x0B] : r[0x0C];
    const unsigned chr0 = (unsigned)((bg == 1 ? nba >> 4 : nba) & 15) << 13, chr_bytes = bg < 2 ? 0x8000u : 0x4000u;
    unsigned m = census_count(v, map0, map_bytes), c = census_count(v, chr0, chr_bytes);
    s_cen.map_frames[bg] += m != 0; s_cen.map_bytes[bg] += m;
    s_cen.chr_frames[bg] += c != 0; s_cen.chr_bytes[bg] += c;
  }
  const unsigned obase = (unsigned)(r[0x01] & 7) << 14, ogap = (unsigned)(((r[0x01] >> 3) & 3) + 1) << 13;
  unsigned o = census_count(v, obase, 0x2000) + census_count(v, obase + ogap, 0x2000);
  s_cen.obj_frames += o != 0; s_cen.obj_bytes += o;
  memcpy(s_census_prev, v, sizeof s_census_prev);
}

static uint32_t fnv1a(const uint8_t *p, size_t n) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
  return h;
}

/* ---- the picture, drawn as the RDP draws it -------------------------------------------------------------------- */
static uint16_t s_fb[NP_H][NP_W];

static void composite(void) {
  if (g_frame.blank) { memset(s_fb, 0, sizeof s_fb); return; }
  for (int s = 0; s < g_frame.nsteps; s++) {
    if (g_frame.step_kind[s] == NP_STEP_PLANE) {
      const int which = g_frame.step_which[s];
      const uint8_t (*p)[NP_W] = g_frame.plane[which];
      for (int y = 0; y < NP_H; y++)
        for (int x = 0; x < NP_W; x++) {
          const uint8_t v = p[y][x];
          uint16_t c = g_frame.tlut_bg[v];
          /* a BG pixel taking colour math on a line that adds the subscreen (the backdrop, slot 144, keeps the fixed
           * colour: flagged) */
          if ((v & 0x80) && g_frame.sub_line[y] && !(which == NP_BG3LO && v == 144))
            c = native_ppu_sub_math(&g_np_line[y], v & 0x7Fu, g_frame.sub_idx[y][x]);
          if (c & 1) s_fb[y][x] = c;
        }
    } else {
      int pr = g_frame.step_which[s];
      for (int k = 0; k < g_frame.nspr[pr]; k++) {
        const NpSprite *sp = &g_frame.spr[pr][k];
        for (int r = 0; r < sp->h; r++) {
          int y = (sp->y + r) & 255;
          if (y >= NP_H) continue;
          for (int j = 0; j < sp->w; j++) {
            int x = sp->x + j;
            if (x < 0 || x >= NP_W) continue;
            uint8_t i = sp->pix[r * sp->w + j];
            if (!i) continue;
            uint16_t c = g_frame.tlut_obj[i];
            if (c & 1) s_fb[y][x] = c;
          }
        }
      }
    }
  }
  for (int y = 0; y < NP_H; y++)
    if (g_np_line[y].r[0x00] & 0x80)
      for (int x = 0; x < NP_W; x++) s_fb[y][x] = 0x0001u;
}

/* PNG, stored (uncompressed) deflate blocks. */
static uint32_t s_crc_table[256];
static uint32_t png_crc(uint32_t c, const uint8_t *p, size_t n) {
  if (!s_crc_table[1])
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t v = i;
      for (int k = 0; k < 8; k++) v = (v & 1) ? 0xEDB88320u ^ (v >> 1) : v >> 1;
      s_crc_table[i] = v;
    }
  c = ~c;
  for (size_t i = 0; i < n; i++) c = s_crc_table[(c ^ p[i]) & 255] ^ (c >> 8);
  return ~c;
}
static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v; }
static void png_chunk(FILE *f, const char *type, const uint8_t *data, uint32_t n) {
  uint8_t h[8];
  put32(h, n); memcpy(h + 4, type, 4);
  fwrite(h, 1, 8, f);
  if (n) fwrite(data, 1, n, f);
  uint32_t c = png_crc(0, (const uint8_t *)type, 4);
  c = png_crc(c, data, n);
  put32(h, c);
  fwrite(h, 1, 4, f);
}
static void write_png(const char *tag) {
  if (!s_png_dir) return;
  composite();
  char path[1024];
  snprintf(path, sizeof path, "%s/%s.png", s_png_dir, tag);
  FILE *f = fopen(path, "wb");
  if (!f) { fprintf(stderr, "cannot write %s\n", path); return; }
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
  fwrite(sig, 1, 8, f);
  uint8_t ihdr[13];
  put32(ihdr, NP_W); put32(ihdr + 4, NP_H);
  ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = 0; ihdr[11] = 0; ihdr[12] = 0;
  png_chunk(f, "IHDR", ihdr, 13);
  const uint32_t row = 1 + NP_W * 3, raw_n = row * NP_H;
  static uint8_t raw[(1 + NP_W * 3) * NP_H];
  for (int y = 0; y < NP_H; y++) {
    uint8_t *d = raw + y * row;
    *d++ = 0;
    for (int x = 0; x < NP_W; x++) {
      uint16_t c = s_fb[y][x];
      unsigned r = (c >> 11) & 31, g = (c >> 6) & 31, b = (c >> 1) & 31;
      *d++ = (uint8_t)((r << 3) | (r >> 2)); *d++ = (uint8_t)((g << 3) | (g >> 2)); *d++ = (uint8_t)((b << 3) | (b >> 2));
    }
  }
  const uint32_t nblocks = (raw_n + 65534) / 65535;
  uint32_t zn = 2 + raw_n + nblocks * 5 + 4;
  uint8_t *z = (uint8_t *)malloc(zn), *q = z;
  *q++ = 0x78; *q++ = 0x01;
  uint32_t a = 1, b = 0;
  for (uint32_t i = 0; i < raw_n; i++) { a = (a + raw[i]) % 65521; b = (b + a) % 65521; }
  for (uint32_t off = 0; off < raw_n; off += 65535) {
    uint32_t n = raw_n - off < 65535 ? raw_n - off : 65535;
    *q++ = (uint8_t)(off + n >= raw_n);
    *q++ = (uint8_t)n; *q++ = (uint8_t)(n >> 8); *q++ = (uint8_t)~n; *q++ = (uint8_t)(~n >> 8);
    memcpy(q, raw + off, n); q += n;
  }
  put32(q, (b << 16) | a); q += 4;
  png_chunk(f, "IDAT", z, (uint32_t)(q - z));
  png_chunk(f, "IEND", NULL, 0);
  fclose(f);
  free(z);
}

/* ---- the input script -------------------------------------------------------------------------------------------- */
typedef struct { int kind; int frames; uint16_t mask; char tag[48]; } Cmd;   /* kind: 0 wait/hold, 1 shot, 2 dump, 3 quit,
                                                                                4 poke */
static Cmd *s_cmds; static int s_ncmds, s_cmd, s_cmd_left;
/* poke <WRAM address> <value> <frames> (hex, hex, decimal): a test route holds a WRAM word at a value for that many
 * frames, written before each frame's NMI (the script goes on at once) -- e.g. the level number $1E7C, to start a level
 * no route reaches yet. Test routes only: a poked run is not the game's own play. */
static uint32_t s_poke_addr; static uint16_t s_poke_val; static int s_poke_left;

static uint16_t parse_buttons(const char *s) {
  static const char *names[12] = {"b", "y", "select", "start", "up", "down", "left", "right", "a", "x", "l", "r"};
  uint16_t m = 0;
  char buf[128];
  snprintf(buf, sizeof buf, "%s", s);
  for (char *t = strtok(buf, "+"); t; t = strtok(NULL, "+")) {
    for (char *c = t; *c; c++) *c = (char)tolower((unsigned char)*c);
    int k;
    for (k = 0; k < 12; k++) if (!strcmp(t, names[k])) break;
    if (k == 12) { fprintf(stderr, "script: unknown button '%s'\n", t); exit(1); }
    m |= (uint16_t)(1u << k);
  }
  return m;
}
static void add_cmd(int kind, int frames, uint16_t mask, const char *tag) {
  s_cmds = (Cmd *)realloc(s_cmds, sizeof(Cmd) * (size_t)(s_ncmds + 1));
  Cmd *c = &s_cmds[s_ncmds++];
  c->kind = kind; c->frames = frames; c->mask = mask;
  snprintf(c->tag, sizeof c->tag, "%s", tag ? tag : "");
}
static void load_script(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) { fprintf(stderr, "cannot open script %s\n", path); exit(1); }
  char line[256];
  while (fgets(line, sizeof line, f)) {
    char *h = strchr(line, '#'); if (h) *h = 0;
    char cmd[64], a1[128]; int n = 0;
    int k = sscanf(line, "%63s %127s %d", cmd, a1, &n);
    if (k < 1) continue;
    if (!strcmp(cmd, "wait")) add_cmd(0, atoi(a1), 0, NULL);
    else if (!strcmp(cmd, "press")) { add_cmd(0, k >= 3 ? n : 1, parse_buttons(a1), NULL); add_cmd(0, 1, 0, NULL); }
    else if (!strcmp(cmd, "shot")) add_cmd(1, 0, 0, k >= 2 ? a1 : "shot");
    else if (!strcmp(cmd, "dump")) add_cmd(2, 0, 0, k >= 2 ? a1 : "dump");
    else if (!strcmp(cmd, "quit")) add_cmd(3, 0, 0, NULL);
    else if (!strcmp(cmd, "poke")) {
      unsigned a = 0, v = 0; int fr = 0;
      if (sscanf(line, "%*s %x %x %d", &a, &v, &fr) != 3 || a > 0x1FFFEu) { fprintf(stderr, "script: poke <addr> <val> <frames>\n"); exit(1); }
      add_cmd(4, fr, (uint16_t)v, NULL);
      s_cmds[s_ncmds - 1].tag[0] = 0;
      snprintf(s_cmds[s_ncmds - 1].tag, sizeof s_cmds[0].tag, "%x", a);
    }
    else { fprintf(stderr, "script: unknown command '%s'\n", cmd); exit(1); }
  }
  fclose(f);
  s_cmd = 0; s_cmd_left = s_ncmds ? s_cmds[0].frames : 0;
}
/* The pad for the next frame; runs the zero-frame commands that are due. Returns false at quit. */
static bool script_pad(uint16_t *pad) {
  *pad = 0;
  while (s_cmd < s_ncmds) {
    Cmd *c = &s_cmds[s_cmd];
    if (c->kind == 0) {
      if (s_cmd_left > 0) { s_cmd_left--; *pad = c->mask; return true; }
    } else if (c->kind == 1) { write_png(c->tag); }
    else if (c->kind == 2) { dump_state(c->tag); }
    else if (c->kind == 4) {
      s_poke_addr = (uint32_t)strtoul(c->tag, NULL, 16); s_poke_val = c->mask; s_poke_left = c->frames;
      fprintf(stderr, "poke $%04X = $%04X for %d frames from frame %u\n", (unsigned)s_poke_addr, s_poke_val, s_poke_left,
              (unsigned)g_native_frame);
      s_cmd++;
      if (s_cmd < s_ncmds) s_cmd_left = s_cmds[s_cmd].frames;
      continue;
    }
    else return false;
    s_cmd++;
    if (s_cmd < s_ncmds) s_cmd_left = s_cmds[s_cmd].frames;
  }
  return true;
}

void native_stop(const char *file, int line, const char *fmt, ...) {
  va_list ap;
  fflush(stdout);
  fprintf(stderr, "\nNATIVE STOP at frame %u (%s:%d)\n  ", (unsigned)g_native_frame, file, line);
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  CpuState *c = &g_cpu;
  cpu_mirrors_to_p(c);
  fprintf(stderr, "\n  in %s; A=%04X X=%04X Y=%04X S=%04X D=%04X DB=%02X PB=%02X P=%02X e=%u\n",
          g_last_recomp_func ? g_last_recomp_func : "?", c->A, c->X, c->Y, c->S, c->D, c->DB, c->PB, c->P,
          c->emulation);
  if (s_dump_dir) dump_state("stop");
  if (s_png_dir) write_png("stop");
  fflush(stderr);
  exit(2);
}

static uint8_t *load_rom(const char *path, uint32_t *size_out) {
  FILE *f = fopen(path, "rb");
  if (!f) { fprintf(stderr, "cannot open ROM %s\n", path); exit(1); }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  uint8_t *buf = (uint8_t *)malloc((size_t)n);
  if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) { fprintf(stderr, "cannot read ROM %s\n", path); exit(1); }
  fclose(f);
  uint32_t skip = (n % 0x8000) == 512 ? 512 : 0;     /* a copier header */
  if (skip) memmove(buf, buf + skip, (size_t)n - skip);
  *size_out = (uint32_t)(n - skip);
  return buf;
}

/* ---- sound out: --wav <file> keeps every sample (32 kHz, stereo, 16 bits) and writes a WAV file at the end -------- */
static const char *s_wav_path;
static int16_t *s_wav;
static size_t s_wav_n, s_wav_cap;               /* stereo frames */
static uint32_t s_audio_hash = 2166136261u;     /* FNV-1a over every sample, logged as "AU f=N n=frames h=..." */
static uint64_t s_audio_frames;
void native_audio_out(const int16_t *lr, uint32_t frames) {
  for (uint32_t i = 0; i < frames * 2; i++) {
    s_audio_hash ^= (uint8_t)lr[i]; s_audio_hash *= 16777619u;
    s_audio_hash ^= (uint8_t)((uint16_t)lr[i] >> 8); s_audio_hash *= 16777619u;
  }
  s_audio_frames += frames;
  if (!s_wav_path) return;
  if (s_wav_n + frames > s_wav_cap) {
    s_wav_cap = (s_wav_n + frames) * 2;
    s_wav = (int16_t *)realloc(s_wav, s_wav_cap * 4);
    if (!s_wav) { fprintf(stderr, "out of memory for the WAV\n"); exit(1); }
  }
  memcpy(s_wav + s_wav_n * 2, lr, (size_t)frames * 4);
  s_wav_n += frames;
}
static void wav32(FILE *f, uint32_t v) { fputc(v & 255, f); fputc(v >> 8 & 255, f); fputc(v >> 16 & 255, f); fputc(v >> 24, f); }
static void wav16(FILE *f, uint16_t v) { fputc(v & 255, f); fputc(v >> 8, f); }
static void wav_write(void) {
  if (!s_wav_path) return;
  FILE *f = fopen(s_wav_path, "wb");
  if (!f) { fprintf(stderr, "cannot write %s\n", s_wav_path); return; }
  const uint32_t bytes = (uint32_t)(s_wav_n * 4);
  fwrite("RIFF", 1, 4, f); wav32(f, 36 + bytes); fwrite("WAVEfmt ", 1, 8, f);
  wav32(f, 16); wav16(f, 1); wav16(f, 2); wav32(f, 32000); wav32(f, 32000 * 4); wav16(f, 4); wav16(f, 16);
  fwrite("data", 1, 4, f); wav32(f, bytes);
  fwrite(s_wav, 4, s_wav_n, f);
  fclose(f);
  printf("WAV %s: %llu samples (%.1f s)\n", s_wav_path, (unsigned long long)s_wav_n, s_wav_n / 32000.0);
}

int main(int argc, char **argv) {
  const char *rom_path = NULL, *script = NULL;
  unsigned frames = 600, dump_every = 0, png_every = 0;
  bool hash_log = false;
#if NATIVE_HAVE_SPC_DRIVER
  g_native_apu_mode = NATIVE_APU_NATIVE;          /* the recompiled driver and the S-DSP (native_apu.c) */
#endif
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "--rom") && i + 1 < argc) rom_path = argv[++i];
    else if (!strcmp(argv[i], "--frames") && i + 1 < argc) frames = (unsigned)strtoul(argv[++i], NULL, 0);
    else if (!strcmp(argv[i], "--script") && i + 1 < argc) script = argv[++i];
    else if (!strcmp(argv[i], "--dumps") && i + 1 < argc) s_dump_dir = argv[++i];
    else if (!strcmp(argv[i], "--dump-every") && i + 1 < argc) dump_every = (unsigned)strtoul(argv[++i], NULL, 0);
    else if (!strcmp(argv[i], "--png-dir") && i + 1 < argc) s_png_dir = argv[++i];
    else if (!strcmp(argv[i], "--png-every") && i + 1 < argc) png_every = (unsigned)strtoul(argv[++i], NULL, 0);
    else if (!strcmp(argv[i], "--hash-log")) hash_log = true;
    else if (!strcmp(argv[i], "--apu-spc")) g_native_apu_mode = NATIVE_APU_SPC;   /* the SPC700 stand-in, not the responder */
    else if (!strcmp(argv[i], "--apu-responder")) g_native_apu_mode = NATIVE_APU_RESPONDER;   /* silent */
    else if (!strcmp(argv[i], "--wav") && i + 1 < argc) s_wav_path = argv[++i];
    else if (!strcmp(argv[i], "--check-dl")) s_check_dl = true;
    else if (!strcmp(argv[i], "--fb-hash")) { s_check_dl = true; s_fb_hash = true; }
    else { fprintf(stderr, "unknown argument %s\n", argv[i]); return 1; }
  }
  if (!rom_path) { fprintf(stderr, "usage: %s --rom <file.sfc> [options]\n", argv[0]); return 1; }

  uint32_t rom_size = 0;
  g_rom = load_rom(rom_path, &rom_size);
  g_rom_size = rom_size;
  /* The generated code is this ROM's: refuse any other. */
  char crc[16];
  snprintf(crc, sizeof crc, "%08x", (unsigned)crc32_compute(g_rom, g_rom_size));
  if (strcmp(crc, SNESRECOMP_ROM_EXPECTED_CRC32) != 0) {
    fprintf(stderr, "this ROM (CRC32 %s) is not the one the native code was generated from (%s)\n", crc,
            SNESRECOMP_ROM_EXPECTED_CRC32);
    return 1;
  }
  if (script) load_script(script);
  s_census = getenv("NATIVE_BG_CENSUS") != NULL;
  { extern int g_dl_no_planes; g_dl_no_planes = getenv("NATIVE_NO_PLANES") != NULL; }

  native_hw_rom_loaded();
  native_hw_reset();
  cpu_state_init(&g_cpu, g_ram);
  native_sched_init();

  uint32_t reported = 0;
  for (unsigned f = 0; f < frames; f++) {
    if (!native_run_until_wait()) break;
    if (hash_log) {
      printf("H f=%u wram=%08x vram=%08x\n", (unsigned)g_native_frame, fnv1a(g_ram, sizeof g_ram),
             fnv1a(native_hw_vram(), 0x10000));
      /* CGRAM and OAM on their own line (the H line stays as the baselines have it): with the reference's H lines
       * (snesrecomp tools/n64/compare_reference.py) a frame is paired by VRAM, CGRAM and OAM together */
      printf("HC f=%u cgram=%08x oam=%08x\n", (unsigned)g_native_frame, fnv1a(native_hw_cgram(), 0x200),
             fnv1a(native_hw_oam(), 0x220));
    }
    if (dump_every && g_native_frame % dump_every == 0) {
      char tag[32];
      snprintf(tag, sizeof tag, "f%05u", (unsigned)g_native_frame);
      dump_state(tag);
    }
    uint16_t pad = 0;
    if (script && !script_pad(&pad)) break;
    if (s_poke_left > 0) { g_ram[s_poke_addr] = (uint8_t)s_poke_val; g_ram[s_poke_addr + 1] = (uint8_t)(s_poke_val >> 8); s_poke_left--; }
    native_hw_frame_begin(pad, 0);
    native_hw_set_vblank(true);
    native_take_nmi();
    native_hw_set_vblank(false);
    native_ppu_snapshot();
    if (getenv("NATIVE_VIEW_TM")) {                   /* look at chosen layers: TM forced to this value (hex) */
      const uint8_t tm = (uint8_t)strtoul(getenv("NATIVE_VIEW_TM"), NULL, 16);
      g_np_start.r[0x2C] = tm;
      for (int i = 0; i < NP_H; i++) g_np_line[i].r[0x2C] = tm;
    }
    if (getenv("NATIVE_VIEW_SUB")) {                  /* look at the subscreen: its layers drawn as the main screen */
      g_np_start.r[0x2C] = g_np_start.r[0x2D];
      for (int i = 0; i < NP_H; i++) { g_np_line[i].r[0x2C] = g_np_line[i].r[0x2D]; g_np_line[i].r[0x31] = 0; }
      g_np_start.r[0x31] = 0;
    }
    if (s_census) census_frame();
    native_ppu_build_frame();
    if (s_check_dl) {
      { extern int g_dl_debug_spans; g_dl_debug_spans = getenv("NATIVE_DL_SPANS") && g_native_frame % 300 == 0; }
      native_dl_build();
      native_dl_draw_sw(&g_dl, s_fb_dl);
      composite();
      unsigned bad = 0, fx = 0, fy = 0;
      for (int y = 0; y < NP_H; y++)
        for (int x = 0; x < NP_W; x++)
          if (s_fb[y][x] != s_fb_dl[y * NP_W + x]) { if (!bad) { fx = (unsigned)x; fy = (unsigned)y; } bad++; }
      s_dl_frames++;
      if (s_fb_hash && g_native_frame % 30 == 0) {
        uint32_t hsh = 2166136261u;
        for (int k = 0; k < NP_H * NP_W; k++) {
          uint16_t v = (uint16_t)(s_fb_dl[k] & 0xFFFE);
          hsh ^= (uint8_t)(v >> 8); hsh *= 16777619u;
          hsh ^= (uint8_t)v; hsh *= 16777619u;
        }
        printf("FB f=%u h=%08lx\n", (unsigned)g_native_frame, (unsigned long)hsh);
      }
      if (getenv("NATIVE_DL_STATS") && g_native_frame % 100 == 0) {
        extern unsigned g_dl_stat_runs, g_dl_stat_math_rects, g_dl_stat_tiles_walked;
        int tiles = 0;
        for (int k = 0; k < g_dl.n; k++) tiles += g_dl.op[k].op == DL_TILE;
        printf("DLSTAT f=%u ops=%d tiles=%d walked=%u runs=%u math_rects=%u\n", (unsigned)g_native_frame, g_dl.n, tiles,
               g_dl_stat_tiles_walked, g_dl_stat_runs, g_dl_stat_math_rects);
      }
      if ((unsigned)g_dl.n > s_dl_ops_max) s_dl_ops_max = (unsigned)g_dl.n;
      if (bad) {
        if (s_dl_frames_bad < 10)
          printf("DL f=%u: %u pixels differ, first (%u,%u): planes %04X list %04X (%d ops)\n", (unsigned)g_native_frame,
                 bad, fx, fy, s_fb[fy][fx], s_fb_dl[fy * NP_W + fx], g_dl.n);
        if (s_dl_first_bad == 0xFFFFFFFFu) s_dl_first_bad = g_native_frame;
        s_dl_frames_bad++;
      }
    }
    if (g_ppu_unsupported & ~reported) {
      for (int b = 0; b < 32; b++)
        if ((g_ppu_unsupported & ~reported) >> b & 1)
          printf("PPU: the game used %s (frame %u); drawn as if off\n", native_ppu_unsupported_name(b),
                 (unsigned)g_native_frame);
      reported = g_ppu_unsupported;
    }
    if (png_every && g_native_frame % png_every == 0) {
      char tag[32];
      snprintf(tag, sizeof tag, "f%05u", (unsigned)g_native_frame);
      write_png(tag);
    }
    native_hw_apu_frame();
    native_hw_aram_check();
    if (g_native_frame % 30 == 0)
      printf("AU f=%u n=%llu h=%08lx\n", (unsigned)g_native_frame, (unsigned long long)s_audio_frames,
             (unsigned long)s_audio_hash);
  }
  wav_write();
  { extern void native_apu_check_report(void); native_apu_check_report(); }
  { extern void native_hw_spc_coverage_dump(void); native_hw_spc_coverage_dump(); }
  if (s_census) census_print();
  if (s_check_dl)
    printf("DL check: %u of %u frames differ (first %d); most list ops in a frame %u\n", s_dl_frames_bad, s_dl_frames,
           s_dl_first_bad == 0xFFFFFFFFu ? -1 : (int)s_dl_first_bad, s_dl_ops_max);
  printf("ran %u frames\n", (unsigned)g_native_frame);
  { extern int g_recomp_stack_peak; printf("compiled call depth peak %d\n", g_recomp_stack_peak); }
  { extern void native_used_dump(void); native_used_dump(); }   /* NATIVE_USED_LOG (native_abi.c) */
  return 0;
}
