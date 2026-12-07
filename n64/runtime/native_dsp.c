/* native_dsp.c -- the S-DSP for the native port: the same samples as snesrecomp's sample mixer (dsp.c built with
 * SNESRECOMP_DSP_NATIVE_MIX=1, the mixer the SPC700 stand-in uses), made cheap enough for the VR4300.
 *
 * Checked on the PC against dsp.c on the same register writes, every sample (NATIVE_DSP_CHECK=1, native_apu.c).
 * What is the same: one stereo sample per call of the voice loop, voices 0-7 in order (a voice's pitch modulation reads
 * the voice before it in the same sample), BRR decoding, the Gaussian interpolation, ADSR and GAIN with key-on and
 * key-off latched and polled every other sample, the key-on delay of 5 samples, noise, echo with its 8-tap FIR and
 * feedback into ARAM, the master volume, mute and reset.
 * What is cheaper:
 *  - The envelope and noise rates fire when (counter + offset) % period == 0, the counter stepping down once a sample
 *    through 0x7800 values. Every period divides 0x7800, so with S the samples made since reset (the counter at
 *    sample S is -(S + 1) mod 0x7800) a rate fires exactly when S = offset - 1 (mod period): each voice keeps the
 *    sample its rate fires next, recomputed (one modulo) only when its rate changes; a sample costs a compare.
 *  - A silent voice (released, envelope 0, nothing latched, no key-on delay) runs only its pitch counter and BRR
 *    decoding (the decoder's history carries into the next key-on), and outputs 0.
 * Not kept: ENVX, OUTX and ENDX (the driver never reads them: native_apu.c STOPs if it does). */
#include "native_dsp.h"
#include <string.h>

static const uint16_t k_rate[32] = {
  0, 2048, 1536, 1280, 1024, 768, 640, 512, 384, 320, 256, 192, 160, 128, 96, 80,
  64, 48, 40, 32, 24, 20, 16, 12, 10, 8, 6, 5, 4, 3, 2, 1
};
extern const uint16_t k_gauss[512];   /* below */

typedef struct {
  uint16_t pitch, counter;
  bool pmod, noise, echo;
  int16_t buf[19];                    /* 16 decoded samples + the 3 before them */
  uint8_t srcn, flags;                /* flags: the last block header's loop/end bits */
  uint16_t offset;                    /* the next BRR byte */
  int16_t old, older;
  uint8_t rate[4];                    /* rate indices: attack, decay, sustain, gain */
  uint8_t state;                      /* 0 attack, 1 decay, 2 sustain, 4 release */
  uint16_t sustain;
  bool use_gain, direct;
  uint8_t gain_mode;
  uint16_t gain_value, gain;
  bool kon, kof;
  uint8_t kon_delay;
  uint8_t fire_k;                     /* the rate index fire_next belongs to */
  uint64_t fire_next;                 /* the sample that rate fires next */
  int16_t out;
  int8_t vol_l, vol_r;
} Voice;

static struct {
  uint8_t *ram;
  Voice v[8];
  uint64_t S;                         /* samples made since reset */
  uint8_t noise_k;
  uint64_t noise_next;
  uint16_t dir;
  bool even, mute, reset;
  int8_t mvol_l, mvol_r, evol_l, evol_r, efb;
  int16_t noise;
  uint8_t noise_rate;
  bool echo_writes;
  uint16_t esa, edl, eremain, eidx;
  uint8_t fidx;
  int8_t fir[8];
  int16_t fbl[8], fbr[8];
} d;

static unsigned rate_offset(unsigned k) {
  return k >= 30 ? 0u : ((k - 1) % 3 == 0 ? 0u : (k - 1) % 3 == 1 ? 1040u : 536u);
}

void nd_reset(uint8_t *aram) {
  memset(&d, 0, sizeof d);
  d.ram = aram;
  for (int i = 0; i < 8; i++) d.v[i].state = 0;
  d.mute = true;
  d.reset = true;
  d.noise = -0x4000;
  d.edl = 1;
  d.eremain = 1;
}

void nd_write(uint8_t adr, uint8_t val) {
  Voice *v = &d.v[(adr >> 4) & 7];
  switch (adr & 0x0F) {
    case 0x0: if (adr < 0x80) v->vol_l = (int8_t)val; return;
    case 0x1: v->vol_r = (int8_t)val; return;
    case 0x2: v->pitch = (uint16_t)((v->pitch & 0x3F00) | val); return;
    case 0x3: v->pitch = (uint16_t)(((v->pitch & 0x00FF) | (val << 8)) & 0x3FFF); return;
    case 0x4: v->srcn = val; return;
    case 0x5:
      v->rate[0] = (uint8_t)((val & 0xF) * 2 + 1);
      v->rate[1] = (uint8_t)(((val & 0x70) >> 4) * 2 + 16);
      v->use_gain = (val & 0x80) == 0;
      return;
    case 0x6:
      v->rate[2] = val & 0x1F;
      v->sustain = (uint16_t)((((val & 0xE0) >> 5) + 1) * 0x100);
      return;
    case 0x7:
      v->direct = (val & 0x80) == 0;
      if (val & 0x80) { v->gain_mode = (uint8_t)((val & 0x60) >> 5); v->rate[3] = val & 0x1F; }
      else v->gain_value = (uint16_t)((val & 0x7F) * 16);
      return;
    case 0xF: d.fir[(adr >> 4) & 7] = (int8_t)val; return;
    default: break;
  }
  switch (adr) {
    case 0x0C: d.mvol_l = (int8_t)val; return;
    case 0x1C: d.mvol_r = (int8_t)val; return;
    case 0x2C: d.evol_l = (int8_t)val; return;
    case 0x3C: d.evol_r = (int8_t)val; return;
    case 0x4C: for (int i = 0; i < 8; i++) d.v[i].kon = (val >> i) & 1; return;
    case 0x5C: for (int i = 0; i < 8; i++) d.v[i].kof = (val >> i) & 1; return;
    case 0x6C:
      d.reset = (val & 0x80) != 0;
      d.mute = (val & 0x40) != 0;
      d.echo_writes = (val & 0x20) == 0;
      d.noise_rate = val & 0x1F;
      return;
    case 0x0D: d.efb = (int8_t)val; return;
    case 0x2D: for (int i = 0; i < 8; i++) d.v[i].pmod = (val >> i) & 1; return;
    case 0x3D: for (int i = 0; i < 8; i++) d.v[i].noise = (val >> i) & 1; return;
    case 0x4D: for (int i = 0; i < 8; i++) d.v[i].echo = (val >> i) & 1; return;
    case 0x5D: d.dir = (uint16_t)(val << 8); return;
    case 0x6D: d.esa = (uint16_t)(val << 8); return;
    case 0x7D: d.edl = (uint16_t)((val & 0xF) * 512); if (!d.edl) d.edl = 1; return;
    default: return;
  }
}

uint16_t nd_echo_address(void) { return (uint16_t)(d.esa + d.eidx * 4); }

/* does rate k fire at this sample? *ck and *next cache the sample it fires next */
static inline bool fires(unsigned k, uint8_t *ck, uint64_t *next, uint64_t S) {
  if (k == 0) return false;
  if (k != *ck || S > *next) {
    const uint32_t P = k_rate[k];
    *ck = (uint8_t)k;
    *next = S + (rate_offset(k) + 0x7800u - 1u - (uint32_t)(S % 0x7800u)) % P;
  }
  if (S != *next) return false;
  *next += k_rate[k];
  return true;
}
static inline int clamp16(int x) { return x < -0x8000 ? -0x8000 : x > 0x7FFF ? 0x7FFF : x; }

static void decode_brr(Voice *v) {
  uint8_t *ram = d.ram;
  v->buf[0] = v->buf[16]; v->buf[1] = v->buf[17]; v->buf[2] = v->buf[18];
  if (v->flags == 1 || v->flags == 3) {                    /* loop */
    const uint16_t p = (uint16_t)(d.dir + 4 * v->srcn);
    v->offset = (uint16_t)(ram[(uint16_t)(p + 2)] | (ram[(uint16_t)(p + 3)] << 8));
    if (v->flags == 1) { v->state = 4; v->gain = 0; }       /* end without loop: release, envelope 0 */
  }
  const uint8_t header = ram[v->offset++];
  const int shift = header >> 4, filter = (header >> 2) & 3;
  v->flags = header & 3;
  int old = v->old, older = v->older;
  uint8_t byte = 0;
  for (int i = 0; i < 16; i++) {
    int s;
    if (i & 1) s = byte & 0xF;
    else { byte = ram[v->offset++]; s = byte >> 4; }
    if (s > 7) s -= 16;
    if (shift <= 12) s = (s << shift) >> 1;
    else s &= ~0x7FF;
    switch (filter) {
      case 1: s += old + (-old >> 4); break;
      case 2: s += 2 * old + ((3 * -old) >> 5) - older + (older >> 4); break;
      case 3: s += 2 * old + ((13 * -old) >> 6) - older + ((3 * older) >> 4); break;
    }
    s = clamp16(s);
    s = ((int16_t)((s & 0x7FFF) << 1)) >> 1;
    older = old;
    old = s;
    v->buf[i + 3] = (int16_t)s;
  }
  v->old = (int16_t)old;
  v->older = (int16_t)older;
}

static inline int gauss(const Voice *v, int n, int off) {
  int out = (k_gauss[0xFF - off] * v->buf[n]) >> 10;
  out += (k_gauss[0x1FF - off] * v->buf[n + 1]) >> 10;
  out += (k_gauss[0x100 + off] * v->buf[n + 2]) >> 10;
  out = (int16_t)(out & 0xFFFF);
  out += (k_gauss[off] * v->buf[n + 3]) >> 10;
  return clamp16(out) >> 1;
}

static void envelope_step(Voice *v, bool live_gain) {
  if (v->state == 4) {
    v->gain = (uint16_t)(v->gain - 8);
    if (v->gain > 0x7FF) v->gain = 0;
    return;
  }
  if (live_gain) {
    switch (v->gain_mode) {
      case 0: v->gain = (uint16_t)(v->gain - 32); if (v->gain > 0x7FF) v->gain = 0; break;
      case 1: v->gain = (uint16_t)(v->gain - ((((int)v->gain - 1) >> 8) + 1)); break;
      case 2: v->gain = (uint16_t)(v->gain + 32); if (v->gain > 0x7FF) v->gain = 0x7FF; break;
      case 3: v->gain = (uint16_t)(v->gain + (v->gain < 0x600 ? 32 : 8)); if (v->gain > 0x7FF) v->gain = 0x7FF; break;
    }
  } else if (v->state == 0) {
    v->gain = (uint16_t)(v->gain + (v->rate[0] == 31 ? 1024 : 32));
    if (v->gain > 0x7FF) v->gain = 0x7FF;
  } else {
    v->gain = (uint16_t)(v->gain - ((((int)v->gain - 1) >> 8) + 1));
  }
  if (v->state == 0 && v->gain >= 0x7E0) {
    v->state = 1;
    if (v->gain > 0x7FF) v->gain = 0x7FF;
  } else if (v->state == 1 && v->gain < v->sustain) {
    v->state = 2;
  }
}

/* One sample of a voice (sample S of the stream; even: the key-on/off poll; noise: the noise generator's value this
 * sample; prev: the voice before's output this sample, for pitch modulation) */
static inline int16_t voice_sample(Voice *v, int ch, int16_t prev, uint64_t S, bool even, int16_t noise) {
  if (v->kon_delay) {
    v->gain = 0;
    if (--v->kon_delay == 0) { v->counter = 0; decode_brr(v); }
    return 0;
  }
  uint16_t pitch = v->pitch;
  if (ch > 0 && v->pmod) {
    const int factor = (prev >> 4) + 0x400;
    pitch = (uint16_t)((pitch * factor) >> 10);
    if (pitch > 0x3FFF) pitch = 0x3FFF;
  }
  const int nc = v->counter + pitch;
  if (nc > 0xFFFF) decode_brr(v);
  v->counter = (uint16_t)nc;
  /* silent: released with the envelope at 0 and nothing latched -- the rest of the step would leave it so */
  if (v->state == 4 && v->gain == 0 && !v->kon) return 0;
  int sample = v->noise ? noise : gauss(v, v->counter >> 12, (v->counter >> 4) & 0xFF);
  if (even) {
    if (v->kof) v->state = 4;
    else if (v->kon) {
      v->kon = false;
      v->flags = 0;
      const uint16_t p = (uint16_t)(d.dir + 4 * v->srcn);
      v->offset = (uint16_t)(d.ram[p] | (d.ram[(uint16_t)(p + 1)] << 8));
      memset(v->buf, 0, sizeof v->buf);
      v->gain = 0;
      v->state = 0;
      v->kon_delay = 5;
      return 0;
    }
  }
  if (d.reset) { v->state = 4; v->gain = 0; }
  const bool releasing = v->state == 4;
  const bool live_gain = !releasing && v->use_gain;
  const bool direct = live_gain && v->direct;
  unsigned rk;
  if (releasing) rk = 0;
  else if (live_gain) rk = direct ? 0 : v->rate[3];
  else rk = v->rate[v->state > 2 ? 2 : v->state];
  if (releasing || (!direct && fires(rk, &v->fire_k, &v->fire_next, S))) envelope_step(v, live_gain);
  if (direct) v->gain = v->gain_value;
  return (int16_t)((sample * v->gain) >> 11);
}

/* One block of up to BLOCK samples, voice by voice. The same as running the voices sample by sample: voice ch reads
 * voice ch-1's output of the same sample (kept in prev[]), the mix is clamped after each voice in voice order (the
 * running sums tl/tr/el/er per sample), noise is stepped after the voices of a sample (its values computed first). */
#define BLOCK 64
static void render_block(int16_t *out, unsigned n) {
  int16_t noise[BLOCK], bufa[BLOCK], bufb[BLOCK];
  int16_t *prev = bufa, *cur = bufb;
  int tl[BLOCK], tr[BLOCK], el[BLOCK], er[BLOCK];
  const uint64_t S0 = d.S;
  const bool even0 = d.even;
  for (unsigned s = 0; s < n; s++) {
    noise[s] = d.noise;
    if (fires(d.noise_rate, &d.noise_k, &d.noise_next, S0 + s)) {
      const int bit = (d.noise & 1) ^ ((d.noise >> 1) & 1);
      d.noise = (int16_t)(((d.noise >> 1) & 0x3FFF) | (bit << 14));
      d.noise = (int16_t)(((int16_t)((d.noise & 0x7FFF) << 1)) >> 1);
    }
    tl[s] = tr[s] = el[s] = er[s] = 0;
    prev[s] = 0;
  }
  for (int ch = 0; ch < 8; ch++) {
    Voice *v = &d.v[ch];
    bool any = false;
    if (v->state == 4 && v->gain == 0 && !v->kon && !v->kon_delay && !(ch > 0 && v->pmod)) {
      /* silent for the whole block (nothing can wake it before the next register write, a block boundary): only the
       * pitch counter and the BRR blocks it crosses -- one decode per wrap of the counter, as sample by sample */
      const uint32_t total = v->counter + (uint32_t)v->pitch * n;
      for (uint32_t k = total >> 16; k; k--) decode_brr(v);
      v->counter = (uint16_t)total;
    } else {
      for (unsigned s = 0; s < n; s++) {
        const int16_t o = voice_sample(v, ch, prev[s], S0 + s, even0 ^ (s & 1), noise[s]);
        cur[s] = o;
        if (!o) continue;                      /* adds nothing (the running clamps leave the sums as they are) */
        any = true;
        const int l = (o * v->vol_l) >> 6, r = (o * v->vol_r) >> 6;
        tl[s] = clamp16(tl[s] + l);
        tr[s] = clamp16(tr[s] + r);
        if (v->echo) { el[s] = clamp16(el[s] + l); er[s] = clamp16(er[s] + r); }
      }
    }
    if (any) { int16_t *t = prev; prev = cur; cur = t; }
    else for (unsigned s = 0; s < n; s++) prev[s] = 0;
  }
  uint8_t *ram = d.ram;
  for (unsigned s = 0; s < n; s++) {
    int ol = clamp16((tl[s] * d.mvol_l) >> 7);
    int orr = clamp16((tr[s] * d.mvol_r) >> 7);
    /* echo: the FIR over the buffer's history, mixed into the output; the voices' echo input plus feedback written
     * back */
    const uint16_t a = (uint16_t)(d.esa + d.eidx * 4);
    d.fbl[d.fidx] = (int16_t)(ram[a] + (ram[(uint16_t)(a + 1)] << 8));
    d.fbl[d.fidx] >>= 1;
    d.fbr[d.fidx] = (int16_t)(ram[(uint16_t)(a + 2)] + (ram[(uint16_t)(a + 3)] << 8));
    d.fbr[d.fidx] >>= 1;
    int sl = 0, sr = 0;
    for (int i = 0; i < 7; i++) {
      sl += (d.fbl[(d.fidx + i + 1) & 7] * d.fir[i]) >> 6;
      sr += (d.fbr[(d.fidx + i + 1) & 7] * d.fir[i]) >> 6;
    }
    sl = (int16_t)sl; sr = (int16_t)sr;
    sl += (int16_t)((d.fbl[d.fidx] * d.fir[7]) >> 6);
    sr += (int16_t)((d.fbr[d.fidx] * d.fir[7]) >> 6);
    sl = clamp16(sl) & ~1;
    sr = clamp16(sr) & ~1;
    ol = clamp16(ol + ((sl * d.evol_l) >> 7));
    orr = clamp16(orr + ((sr * d.evol_r) >> 7));
    const int wl = clamp16(el[s] + ((sl * d.efb) >> 7)) & 0xFFFE;
    const int wr = clamp16(er[s] + ((sr * d.efb) >> 7)) & 0xFFFE;
    if (d.echo_writes) {
      ram[a] = (uint8_t)wl; ram[(uint16_t)(a + 1)] = (uint8_t)(wl >> 8);
      ram[(uint16_t)(a + 2)] = (uint8_t)wr; ram[(uint16_t)(a + 3)] = (uint8_t)(wr >> 8);
    }
    d.fidx = (d.fidx + 1) & 7;
    d.eidx++;
    if (--d.eremain == 0) { d.eremain = d.edl; d.eidx = 0; }
    if (d.mute) ol = orr = 0;
    out[s * 2] = (int16_t)ol;
    out[s * 2 + 1] = (int16_t)orr;
  }
  d.S = S0 + n;
  d.even = even0 ^ (n & 1);
}

void nd_render(int16_t *out, unsigned n) {
  while (n) {
    const unsigned m = n > BLOCK ? BLOCK : n;
    render_block(out, m);
    out += 2 * m;
    n -= m;
  }
}

/* The S-DSP's Gaussian interpolation table, 512 entries (the hardware's; the same values as dsp.c's gaussValues) */
const uint16_t k_gauss[512] = {
  0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000, 0x000,
  0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x001, 0x002, 0x002, 0x002, 0x002, 0x002,
  0x002, 0x002, 0x003, 0x003, 0x003, 0x003, 0x003, 0x004, 0x004, 0x004, 0x004, 0x004, 0x005, 0x005, 0x005, 0x005,
  0x006, 0x006, 0x006, 0x006, 0x007, 0x007, 0x007, 0x008, 0x008, 0x008, 0x009, 0x009, 0x009, 0x00A, 0x00A, 0x00A,
  0x00B, 0x00B, 0x00B, 0x00C, 0x00C, 0x00D, 0x00D, 0x00E, 0x00E, 0x00F, 0x00F, 0x00F, 0x010, 0x010, 0x011, 0x011,
  0x012, 0x013, 0x013, 0x014, 0x014, 0x015, 0x015, 0x016, 0x017, 0x017, 0x018, 0x018, 0x019, 0x01A, 0x01B, 0x01B,
  0x01C, 0x01D, 0x01D, 0x01E, 0x01F, 0x020, 0x020, 0x021, 0x022, 0x023, 0x024, 0x024, 0x025, 0x026, 0x027, 0x028,
  0x029, 0x02A, 0x02B, 0x02C, 0x02D, 0x02E, 0x02F, 0x030, 0x031, 0x032, 0x033, 0x034, 0x035, 0x036, 0x037, 0x038,
  0x03A, 0x03B, 0x03C, 0x03D, 0x03E, 0x040, 0x041, 0x042, 0x043, 0x045, 0x046, 0x047, 0x049, 0x04A, 0x04C, 0x04D,
  0x04E, 0x050, 0x051, 0x053, 0x054, 0x056, 0x057, 0x059, 0x05A, 0x05C, 0x05E, 0x05F, 0x061, 0x063, 0x064, 0x066,
  0x068, 0x06A, 0x06B, 0x06D, 0x06F, 0x071, 0x073, 0x075, 0x076, 0x078, 0x07A, 0x07C, 0x07E, 0x080, 0x082, 0x084,
  0x086, 0x089, 0x08B, 0x08D, 0x08F, 0x091, 0x093, 0x096, 0x098, 0x09A, 0x09C, 0x09F, 0x0A1, 0x0A3, 0x0A6, 0x0A8,
  0x0AB, 0x0AD, 0x0AF, 0x0B2, 0x0B4, 0x0B7, 0x0BA, 0x0BC, 0x0BF, 0x0C1, 0x0C4, 0x0C7, 0x0C9, 0x0CC, 0x0CF, 0x0D2,
  0x0D4, 0x0D7, 0x0DA, 0x0DD, 0x0E0, 0x0E3, 0x0E6, 0x0E9, 0x0EC, 0x0EF, 0x0F2, 0x0F5, 0x0F8, 0x0FB, 0x0FE, 0x101,
  0x104, 0x107, 0x10B, 0x10E, 0x111, 0x114, 0x118, 0x11B, 0x11E, 0x122, 0x125, 0x129, 0x12C, 0x130, 0x133, 0x137,
  0x13A, 0x13E, 0x141, 0x145, 0x148, 0x14C, 0x150, 0x153, 0x157, 0x15B, 0x15F, 0x162, 0x166, 0x16A, 0x16E, 0x172,
  0x176, 0x17A, 0x17D, 0x181, 0x185, 0x189, 0x18D, 0x191, 0x195, 0x19A, 0x19E, 0x1A2, 0x1A6, 0x1AA, 0x1AE, 0x1B2,
  0x1B7, 0x1BB, 0x1BF, 0x1C3, 0x1C8, 0x1CC, 0x1D0, 0x1D5, 0x1D9, 0x1DD, 0x1E2, 0x1E6, 0x1EB, 0x1EF, 0x1F3, 0x1F8,
  0x1FC, 0x201, 0x205, 0x20A, 0x20F, 0x213, 0x218, 0x21C, 0x221, 0x226, 0x22A, 0x22F, 0x233, 0x238, 0x23D, 0x241,
  0x246, 0x24B, 0x250, 0x254, 0x259, 0x25E, 0x263, 0x267, 0x26C, 0x271, 0x276, 0x27B, 0x280, 0x284, 0x289, 0x28E,
  0x293, 0x298, 0x29D, 0x2A2, 0x2A6, 0x2AB, 0x2B0, 0x2B5, 0x2BA, 0x2BF, 0x2C4, 0x2C9, 0x2CE, 0x2D3, 0x2D8, 0x2DC,
  0x2E1, 0x2E6, 0x2EB, 0x2F0, 0x2F5, 0x2FA, 0x2FF, 0x304, 0x309, 0x30E, 0x313, 0x318, 0x31D, 0x322, 0x326, 0x32B,
  0x330, 0x335, 0x33A, 0x33F, 0x344, 0x349, 0x34E, 0x353, 0x357, 0x35C, 0x361, 0x366, 0x36B, 0x370, 0x374, 0x379,
  0x37E, 0x383, 0x388, 0x38C, 0x391, 0x396, 0x39B, 0x39F, 0x3A4, 0x3A9, 0x3AD, 0x3B2, 0x3B7, 0x3BB, 0x3C0, 0x3C5,
  0x3C9, 0x3CE, 0x3D2, 0x3D7, 0x3DC, 0x3E0, 0x3E5, 0x3E9, 0x3ED, 0x3F2, 0x3F6, 0x3FB, 0x3FF, 0x403, 0x408, 0x40C,
  0x410, 0x415, 0x419, 0x41D, 0x421, 0x425, 0x42A, 0x42E, 0x432, 0x436, 0x43A, 0x43E, 0x442, 0x446, 0x44A, 0x44E,
  0x452, 0x455, 0x459, 0x45D, 0x461, 0x465, 0x468, 0x46C, 0x470, 0x473, 0x477, 0x47A, 0x47E, 0x481, 0x485, 0x488,
  0x48C, 0x48F, 0x492, 0x496, 0x499, 0x49C, 0x49F, 0x4A2, 0x4A6, 0x4A9, 0x4AC, 0x4AF, 0x4B2, 0x4B5, 0x4B7, 0x4BA,
  0x4BD, 0x4C0, 0x4C3, 0x4C5, 0x4C8, 0x4CB, 0x4CD, 0x4D0, 0x4D2, 0x4D5, 0x4D7, 0x4D9, 0x4DC, 0x4DE, 0x4E0, 0x4E3,
  0x4E5, 0x4E7, 0x4E9, 0x4EB, 0x4ED, 0x4EF, 0x4F1, 0x4F3, 0x4F5, 0x4F6, 0x4F8, 0x4FA, 0x4FB, 0x4FD, 0x4FF, 0x500,
  0x502, 0x503, 0x504, 0x506, 0x507, 0x508, 0x50A, 0x50B, 0x50C, 0x50D, 0x50E, 0x50F, 0x510, 0x511, 0x511, 0x512,
  0x513, 0x514, 0x514, 0x515, 0x516, 0x516, 0x517, 0x517, 0x517, 0x518, 0x518, 0x518, 0x518, 0x518, 0x519, 0x519
};
