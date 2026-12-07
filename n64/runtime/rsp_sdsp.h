/* rsp_sdsp.h -- the layout of the RSP S-DSP's state (rsp_sdsp.S's saved state), shared with the CPU (native_apu.c),
 * which turns S-DSP register writes into halfword stores at these offsets (from the state's start). Only #defines:
 * included by both the C and the RSP assembly. */
#ifndef RSP_SDSP_H
#define RSP_SDSP_H

/* a voice: VSZ bytes; voice ch at ch * VSZ */
#define V_PITCH    0
#define V_COUNTER  2
#define V_GAIN     4
#define V_STATE    6
#define V_KONDLY   8
#define V_FLAGS    10
#define V_SRCN     12
#define V_OFFSET   14
#define V_OLD      16
#define V_OLDER    18
#define V_RATE     20      /* rate indices, 4 halfwords: attack, decay, sustain, gain */
#define V_SUSTAIN  28
#define V_GVALUE   30
#define V_GMODE    32
#define V_BITS     34      /* B_* below (written by the CPU only) */
#define V_VOLLH    36      /* vol_l >> 6 */
#define V_VOLLL    38      /* (vol_l & 63) << 10 */
#define V_VOLRH    40
#define V_VOLRL    42
#define V_KON      44      /* the key-on latch: set by the CPU ($4C), cleared by the RSP when the voice starts */
#define V_KOF      46      /* the key-off latch ($5C) */
#define V_BUF      48      /* 19 decoded samples, doubled */
#define VSZ        96

#define B_USEGAIN  1
#define B_DIRECT   2
#define B_PMOD     16
#define B_NOISE    32
#define B_ECHO     64

/* after the 8 voices */
#define S_PHASE    768     /* 32 halfwords: each rate's phase */
#define S_FIR      832     /* 8 halfwords */
#define S_FBL      848     /* 8 halfwords: the FIR's history, left */
#define S_FBR      864
#define S_DIR      880
#define S_EVEN     882
#define S_MUTE     884
#define S_RESET    886
#define S_ECHOWR   888
#define S_NOISE    890
#define S_NRATE    892
#define S_ESA      894
#define S_EDL      896
#define S_EREM     898
#define S_EIDX     900
#define S_FIDX     902
#define S_MVOLL    904
#define S_MVOLR    906
#define S_EVOLL    908
#define S_EVOLR    910
#define S_EFB      912
#define S_SIZE     928     /* (a multiple of 16) */

/* the command list: a store of a halfword into the state, or a run of samples */
#define SDSP_STORE(off, val) ((uint32_t)(off) << 16 | (uint16_t)(val))
#define SDSP_RENDER(n)       (0x80000000u | (uint32_t)(n))

#endif
