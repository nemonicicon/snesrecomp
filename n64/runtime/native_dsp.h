/* native_dsp.h -- the S-DSP of the native port (native_dsp.c): register writes in, 32 kHz stereo samples out */
#ifndef NATIVE_DSP_H
#define NATIVE_DSP_H
#include <stdint.h>
#include <stdbool.h>

void nd_reset(uint8_t *aram);                   /* power-on state; samples and the echo buffer live in this ARAM */
void nd_write(uint8_t adr, uint8_t val);        /* a write to S-DSP register adr ($00-$7F) */
void nd_render(int16_t *out, unsigned n);       /* n stereo samples (L, R interleaved) */
uint16_t nd_echo_address(void);                 /* where the next sample's echo is read and written (the PC check) */

#endif
