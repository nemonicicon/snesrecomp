###############################################################################################################
# rsp_sdsp.S -- the SNES S-DSP on the RSP, for the ZAMN native port (NATIVE_PLAN.md stage 4).
#
# The same samples as native_dsp.c (the PC's S-DSP, itself checked sample for sample against snesrecomp's mixer):
# the RSP owns the S-DSP's state (the saved state below) and runs one command a frame, a list of register writes and
# sample counts in time order (native_apu.c builds it). Samples, the BRR blocks and the echo buffer live in the ARAM
# in RDRAM (DMA); the samples go out to an RDRAM buffer.
#
# A block of up to BLK samples is done voice by voice, as native_dsp.c's render_block: the scalar unit runs each
# voice's per-sample control (key-on delay, pitch, BRR stepping, key-on/off, envelope) and gathers the four samples
# and four Gaussian coefficients of each output sample; the vector unit then does the Gaussian interpolation, the
# envelope, the volumes and the mix for the block, 8 samples a vector. The products are exact:
#   (s * g) >> 10          vmudm with the samples kept doubled and the table times 32 (s * g * 64 >> 16)
#   (x * gain) >> 11       vmudm with gain * 32
#   (o * vol) >> 6         vmudm by (vol & 63) << 10, vmadh by vol >> 6: o * vol * 1024 >> 16
#   clamp16(a + b)         vadd (saturating), the carry flags cleared first
#   int16 wrap of a sum    vaddc
# Rates fire as the hardware's counter says: each rate's phase is stepped once a block, and its firing mask for the
# next block (G_FMASK: bit s = it fires at the block's sample s) is made then;
# echo is done sample by sample with exact scalar arithmetic (Mul: a 16 x 16 product through the vector unit).
###############################################################################################################
#include <rsp_queue.inc>

#define BLK 16

#include "rsp_sdsp.h"

# the scratch block (bss): per-sample arrays of BLK halfwords (32 bytes), the fire masks (BLK words)
#define SC_GS0     0
#define SC_GS1     32
#define SC_GS2     64
#define SC_GS3     96
#define SC_GC0     128
#define SC_GC1     160
#define SC_GC2     192
#define SC_GC3     224
#define SC_GAINS   256
#define SC_NOISE   288
#define SC_PREV    320
#define SC_CUR     352
#define SC_TL      384
#define SC_TR      416
#define SC_EL      448
#define SC_ER      480

#define SC_SIZE    512

    .data
    RSPQ_BeginOverlayHeader
        RSPQ_DefineCommand SdspCmdRun, 16        # 0x0: count | list, ARAM, output (RDRAM addresses)
    RSPQ_EndOverlayHeader

    .align 4
    RSPQ_BeginSavedState
VOICES:     .fill 8 * VSZ, 1, 0
G_PHASE:
#include "rsp_sdsp_phase.inc"
G_FIR:      .half 0, 0, 0, 0, 0, 0, 0, 0
G_FBL:      .half 0, 0, 0, 0, 0, 0, 0, 0
G_FBR:      .half 0, 0, 0, 0, 0, 0, 0, 0
G_DIR:      .half 0
G_EVEN:     .half 0
G_MUTE:     .half 1
G_RESET:    .half 1
G_ECHOWR:   .half 0
G_NOISE:    .half -0x4000
G_NRATE:    .half 0
G_ESA:      .half 0
G_EDL:      .half 1
G_EREM:     .half 1
G_EIDX:     .half 0
G_FIDX:     .half 0
G_MVOLL:    .half 0
G_MVOLR:    .half 0
G_EVOLL:    .half 0
G_EVOLR:    .half 0
G_EFB:      .half 0
            .half 0, 0, 0, 0, 0, 0, 0
G_END:
G_FMASK:                                # each rate's firing mask for the block to come (kept with the phases)
#include "rsp_sdsp_fmask.inc"
    # (checked against rsp_sdsp.h from the built ucode's symbols: spc/sdsp_layout_check.py)
    RSPQ_EndSavedState

#include "rsp_sdsp_consts.inc"
    .align 4
VFFFE:      .half 0xFFFE, 0xFFFE, 0xFFFE, 0xFFFE, 0xFFFE, 0xFFFE, 0xFFFE, 0xFFFE
    .align 2
DB_FILTERS: .word DB_clamp, DB_f1, DB_f2, DB_f3   # DecodeBrr: each BRR filter's code

    .bss
    .align 4
SCR:        .ds.b SC_SIZE
    .align 4
LIST:       .ds.l 32
    .align 4
OUTBUF:     .ds.l 32
    .align 3
BRRBUF:     .ds.b 24
    .align 3
SMALLBUF:   .ds.b 16
    .align 4
XL:         .ds.b 96       # the echo samples, 7 remembered + 16, left; right at +48
    .align 4
EOUT:       .ds.b 128      # out left, out right, feedback left, feedback right: 16 each
    .align 3
ECHOWIN:    .ds.b 72       # a piece's echo entries (16 x 4 bytes, + 4 for alignment)
    .align 2
G_ARAM:     .ds.l 1        # this command's ARAM (RDRAM)
G_OUT:      .ds.l 1        # where the next flush of OUTBUF goes (RDRAM)
G_OUTN:     .ds.l 1        # samples in OUTBUF
M_REMAIN:   .ds.l 1        # list entries left
M_PTR:      .ds.l 1        # the list's next entry (RDRAM)
M_K:        .ds.l 1        # byte offset of the next entry in LIST
M_CHUNK:    .ds.l 1        # bytes of LIST filled
M_N:        .ds.l 1        # samples left of a RENDER entry
RA_RB:      .ds.l 1
RA_DEC:     .ds.l 1
RA_DIR:     .ds.l 1
RA_KON:     .ds.l 1
EO_A:       .ds.l 1        # the piece's DMA size
EO_P:       .ds.l 1        # where the piece's entries are in ECHOWIN
EO_I:       .ds.l 1

    .text

###############################################################################################################
# SdspCmdRun: a0 = list entries (low 24 bits), a1 = list (RDRAM, 8-aligned), a2 = ARAM (RDRAM), a3 = output
# (RDRAM, 8-aligned). List entries: 0x0000RRVV write VV to register RR; 0x01NNNNNN render NNNNNN samples.
###############################################################################################################
    .func SdspCmdRun
SdspCmdRun:
    sw a2, %lo(G_ARAM)
    sw a3, %lo(G_OUT)
    sw zero, %lo(G_OUTN)
    li t3, 0xFFFFFF
    and a0, a0, t3
    sw a0, %lo(M_REMAIN)
    sw a1, %lo(M_PTR)
CR_chunk:
    lw t3, %lo(M_REMAIN)
    beqz t3, CR_done
    sltiu t4, t3, 33
    bnez t4, 1f
    move t5, t3
    li t3, 32
1:  subu t5, t5, t3
    sw t5, %lo(M_REMAIN)
    sll t3, t3, 2                       # bytes
    sw t3, %lo(M_CHUNK)
    sw zero, %lo(M_K)
    lw s0, %lo(M_PTR)
    addu t5, s0, t3
    sw t5, %lo(M_PTR)
    addiu t0, t3, 7
    andi t0, t0, 0xFFF8                 # rounded up to 8
    addiu t0, t0, -1                    # DMA_SIZE(width, 1)
    jal DMAIn
    li s4, %lo(LIST)
CR_entry:
    lw t3, %lo(M_K)
    lw t4, %lo(M_CHUNK)
    beq t3, t4, CR_chunk
    lw t5, %lo(LIST)(t3)
    addiu t3, t3, 4
    bltz t5, CR_render
    sw t3, %lo(M_K)
    srl t6, t5, 16                      # a store into the state: offset, value (the CPU decodes register writes)
    j CR_entry
    sh t5, %lo(VOICES)(t6)
CR_render:
    li t6, 0xFFFFFF
    and t5, t5, t6
    sw t5, %lo(M_N)
CR_block:
    lw t5, %lo(M_N)
CR_block2:
    beqz t5, CR_entry
    sltiu t6, t5, BLK + 1
    bnez t6, 1f
    move a0, t5
    li a0, BLK
1:  subu t5, t5, a0
    jal RenderBlock
    sw t5, %lo(M_N)
    j CR_block2
    lw t5, %lo(M_N)
CR_done:
    lw t3, %lo(G_OUTN)
    beqz t3, 1f
    nop
    jal FlushOut
    nop
1:  j RSPQ_Loop
    nop
    .endfunc

###############################################################################################################
# FlushOut: OUTBUF's G_OUTN samples to G_OUT (rounded up to 8 bytes; a full buffer is 128 bytes).
###############################################################################################################
FlushOut:
    move t8, ra
    lw t3, %lo(G_OUTN)
    sll t3, t3, 2
    lw s0, %lo(G_OUT)
    addu t4, s0, t3
    sw t4, %lo(G_OUT)
    sw zero, %lo(G_OUTN)
    addiu t0, t3, 7
    andi t0, t0, 0xFFF8
    addiu t0, t0, -1
    jal DMAOut
    li s4, %lo(OUTBUF)
    jr t8
    nop

###############################################################################################################
# Mul: v0 = a0 * a1 (16-bit signed each, the 32-bit product). Uses v0, t9, $v26-$v29 only.
###############################################################################################################
Mul:
    mtc2 a0, $v28.e0
    mtc2 a1, $v29.e0
    vmudh $v27, $v28, $v29
    vsar $v26, COP2_ACC_HI
    vsar $v27, COP2_ACC_MD
    mfc2 v0, $v26.e0
    mfc2 t9, $v27.e0
    sll v0, v0, 16
    andi t9, t9, 0xFFFF
    jr ra
    or v0, v0, t9

# VolHL: an 8-bit signed volume v (t5) as v * 512 = H * 65536 + L: $v20.e0 = L = (v & 127) << 9, $v21.e0 = H = v >> 7
VolHL:
    andi t7, t5, 127
    sll t7, t7, 9
    mtc2 t7, $v20.e0
    sra t7, t5, 7
    jr ra
    mtc2 t7, $v21.e0

# FirTerm: $v12 = (x * h) >> 6 for the 8 samples x in $v02 and the tap h (t5): vmudm/vmadh by h * 1024's halves,
# exact for |h| <= 127; -2x, wrapped, for h = -128 (whose 32768 would clamp)
FirTerm:
    li t7, -128
    bne t5, t7, 1f
    andi t7, t5, 63
    vsubc $v12, vzero, $v02
    jr ra
    vsubc $v12, $v12, $v02
1:  sll t7, t7, 10
    mtc2 t7, $v22.e0
    sra t7, t5, 6
    mtc2 t7, $v23.e0
    vmudm $v12, $v02, $v22.e0
    jr ra
    vmadh $v12, $v02, $v23.e0


###############################################################################################################
# A rate fires at sample s3 of the block when bit s3 of its G_FMASK is set. The hardware's counter steps once a
# sample and a rate of period P fires when its phase (G_PHASE: as at the block's start, before its first step) has
# stepped to 0: (phase - 1 - s) mod P == 0, so at s = phase - 1, phase - 1 + P, ... (P - 1, 2P - 1, ... at phase 0);
# the masks are made when the phases step (the end of RenderBlock) and, for the first block, by spc/sdsp_tables.py.
###############################################################################################################

###############################################################################################################
# RenderBlock: a0 = samples in the block (1..BLK). First the noise generator's value for each sample (kept before
# it steps).
###############################################################################################################
RenderBlock:
    sw ra, %lo(RA_RB)
    move s7, a0
    lhu a1, %lo(G_NRATE)
    sll a1, a1, 1
    lhu a1, %lo(G_FMASK)(a1)            # the noise rate's firing mask
    li t3, %lo(SCR)
    bnez a1, RB_noise_go
    lh t7, %lo(G_NOISE)
    mtc2 t7, $v02.e0
    vor $v01, vzero, $v02.e0
    sqv $v01, SC_NOISE, t3
    j RB_zero
    sqv $v01, SC_NOISE+16, t3
RB_noise_go:
    li s3, 0
    li t4, 0
RB_mask:
    sh t7, %lo(SCR)+SC_NOISE(t4)
    srlv v0, a1, s3
    andi v0, v0, 1
    beqz v0, 1f
    andi t8, t7, 1
    srl t9, t7, 1
    andi t9, t9, 1
    xor t8, t8, t9
    sra t7, t7, 1
    andi t7, t7, 0x3FFF
    sll t8, t8, 14
    or t7, t7, t8
    sll t7, t7, 17
    sra t7, t7, 17
1:  addiu s3, s3, 1
    bne s3, s7, RB_mask
    sll t4, s3, 1
    sh t7, %lo(G_NOISE)
RB_zero:
    # the sums and the voice before's output start at 0 (t3 = SCR)
    sqv vzero, SC_TL, t3
    sqv vzero, SC_TL+16, t3
    sqv vzero, SC_TR, t3
    sqv vzero, SC_TR+16, t3
    sqv vzero, SC_EL, t3
    sqv vzero, SC_EL+16, t3
    sqv vzero, SC_ER, t3
    sqv vzero, SC_ER+16, t3
    sqv vzero, SC_PREV, t3
    sqv vzero, SC_PREV+16, t3

###############################################################################################################
# The voices, in order
###############################################################################################################
    li s2, 0
    li s1, %lo(VOICES)
VL_voice:
#ifdef SDSP_SKIP_VOICES                 /* measurement builds only: every voice taken as silent */
    j VL_silent
    nop
#endif
    lhu t6, V_BITS(s1)
    lhu t7, V_STATE(s1)
    lhu t8, V_GAIN(s1)
    lhu t5, V_KONDLY(s1)
    xori t9, t7, 4
    or t9, t9, t8
    or t9, t9, t5
    lhu t5, V_KON(s1)
    or t9, t9, t5
    bnez t9, VL_active
    andi t5, t6, B_PMOD
    beqz t5, VL_silent
    lhu t5, V_COUNTER(s1)
    bnez s2, VL_active
    nop
VL_silent:
    # silent for the whole block: the pitch counter and the BRR blocks it crosses
    lhu t5, V_COUNTER(s1)
    lhu t7, V_PITCH(s1)
    move t8, s7
1:  addiu t8, t8, -1
    bnez t8, 1b
    addu t5, t5, t7
    sh t5, V_COUNTER(s1)
    srl s3, t5, 16
    beqz s3, 3f
    li t3, %lo(SCR)
#ifdef SDSP_SKIP_BRR                    /* measurement builds only: no BRR decoding for silent voices */
    j 3f
    nop
#endif
2:  jal DecodeBrr
    addiu s3, s3, -1
    bnez s3, 2b
    li t3, %lo(SCR)
3:  sqv vzero, SC_PREV, t3
    j VL_next
    sqv vzero, SC_PREV+16, t3

VL_active:
    # Steady-voice per-block fast path: no key-on/off/delay/reset, no pmod/noise, not releasing, and active
    # envelope rate does not fire during this block (G_FMASK == 0) -> constant gain in s6, counter in s5, pitch in k1.
    lhu t3, V_KONDLY(s1)
    lhu t4, V_KON(s1)
    lhu t5, V_KOF(s1)
    lhu t9, %lo(G_RESET)
    or t3, t3, t4
    or t3, t3, t5
    or t3, t3, t9
    lhu t6, V_BITS(s1)
    andi t4, t6, B_PMOD | B_NOISE
    or t3, t3, t4
    bnez t3, VS_slow
    lhu t7, V_STATE(s1)
    xori t9, t7, 4
    beqz t9, VS_slow
    andi t4, t6, B_USEGAIN
    beqz t4, VF_adsr
    andi t5, t6, B_DIRECT
    beqz t5, VF_gainrate
    lhu a2, V_RATE+6(s1)
    lhu s6, V_GVALUE(s1)
    j VF_go
    sh s6, V_GAIN(s1)
VF_gainrate:
    j VF_chk
    sll a2, a2, 1
VF_adsr:
    sll a3, t7, 1
    addu a3, a3, s1
    lhu a2, V_RATE(a3)
    sll a2, a2, 1
VF_chk:
    lhu v0, %lo(G_FMASK)(a2)
    bnez v0, VS_slow
    lhu s6, V_GAIN(s1)
VF_go:
    beqz s6, VL_silent
    sll s6, s6, 5
    lhu s5, V_COUNTER(s1)
    lhu k1, V_PITCH(s1)
    li s3, 0
    sll t8, s7, 1
    li k0, %lo(VF_after)
VF_loop:
    addu s5, s5, k1
    srl t7, s5, 16
    bnez t7, VF_brr
    move t4, s3
Gather4:
    srl a2, s5, 11
    andi a2, a2, 0x1E
    addu a2, a2, s1
    lh a3, V_BUF+0(a2)
    sh a3, %lo(SCR)+SC_GS0(t4)
    lh a3, V_BUF+2(a2)
    sh a3, %lo(SCR)+SC_GS1(t4)
    lh a3, V_BUF+4(a2)
    sh a3, %lo(SCR)+SC_GS2(t4)
    lh a3, V_BUF+6(a2)
    sh a3, %lo(SCR)+SC_GS3(t4)
    srl a2, s5, 3
    andi a2, a2, 0x1FE
    li a3, %lo(GAUSS32) + 0xFF * 2
    subu a3, a3, a2
    lhu t9, 0(a3)
    sh t9, %lo(SCR)+SC_GC0(t4)
    lhu t9, 0x100 * 2(a3)
    sh t9, %lo(SCR)+SC_GC1(t4)
    li a3, %lo(GAUSS32)
    addu a3, a3, a2
    lhu t9, 0x100 * 2(a3)
    sh t9, %lo(SCR)+SC_GC2(t4)
    lhu t9, 0(a3)
    jr k0
    sh t9, %lo(SCR)+SC_GC3(t4)
VF_after:
    addiu s3, s3, 2
    bne s3, t8, VF_loop
    sh s6, %lo(SCR)+SC_GAINS-2(s3)
    j VV_mix
    sh s5, V_COUNTER(s1)
VF_brr:
    jal DecodeBrr
    andi s5, s5, 0xFFFF
    lhu s6, V_GAIN(s1)
    sll t8, s7, 1
    sll s6, s6, 5
    li k0, %lo(VF_after)
    j Gather4
    move t4, s3

VS_slow:
    li s3, 0
    lhu k1, %lo(G_EVEN)
    li t4, 0
VS_loop:
    lhu t3, V_KONDLY(s1)
    beqz t3, VS_nodly
    lhu t5, V_PITCH(s1)
    sh zero, V_GAIN(s1)
    addiu t3, t3, -1
    bnez t3, VS_zero
    sh t3, V_KONDLY(s1)
    jal DecodeBrr
    sh zero, V_COUNTER(s1)
    j VS_zero_t4
    sll t4, s3, 1
VS_nodly:
    lhu t6, V_BITS(s1)
    andi t7, t6, B_PMOD
    beqz t7, VS_pitch
    lhu t3, V_COUNTER(s1)
    beqz s2, VS_pitch
    lh a1, %lo(SCR)+SC_PREV(t4)
    sra a1, a1, 4
    addiu a1, a1, 0x400
    jal Mul
    move a0, t5
    sra v0, v0, 10
    andi t5, v0, 0xFFFF
    sltiu t7, t5, 0x4000
    bnez t7, VS_pitch
    lhu t3, V_COUNTER(s1)
    li t5, 0x3FFF
VS_pitch:
    addu t3, t3, t5
    srl t7, t3, 16
    andi t3, t3, 0xFFFF
    beqz t7, VS_counted
    sh t3, V_COUNTER(s1)
    jal DecodeBrr
    nop
VS_counted:
    sll t4, s3, 1
    lhu t6, V_BITS(s1)
    lhu t7, V_STATE(s1)
    lhu t8, V_GAIN(s1)
    xori t9, t7, 4
    or t9, t9, t8
    lhu a2, V_KON(s1)
    or t9, t9, a2
    beqz t9, VS_zero                    # silent this sample
    andi a2, t6, B_NOISE
    bnez a2, VS_gathered
    lhu s5, V_COUNTER(s1)
#ifdef SDSP_SKIP_GATHER                 /* measurement builds only: no gather of samples and coefficients */
    j VS_gathered
    nop
#endif
    j Gather4
    li k0, %lo(VS_gathered)
VS_gathered:
#ifdef SDSP_SKIP_ENV                    /* measurement builds only: no per-sample envelope work (gain as stored) */
    j VS_gain
    nop
#endif
    andi a2, s3, 1
    xor a2, a2, k1
    beqz a2, VS_noeven                  # key-on and key-off are polled every other sample
    lhu a3, V_KOF(s1)
    bnez a3, VS_kof
    lhu a3, V_KON(s1)
    beqz a3, VS_noeven
    nop
    jal KonStart
    nop
    j VS_zero_t4
    sll t4, s3, 1
VS_kof:
    li t7, 4
    sh t7, V_STATE(s1)
VS_noeven:
    lhu a2, %lo(G_RESET)
    beqz a2, VS_env
    li a3, 4
    sh a3, V_STATE(s1)
    sh zero, V_GAIN(s1)
VS_env:
    lhu t7, V_STATE(s1)
    lhu t6, V_BITS(s1)
    xori a2, t7, 4
    bnez a2, VS_notrel
    andi a2, t6, B_USEGAIN
    jal EnvStep                         # releasing: every sample
    li a0, 0
    j VS_gain
    nop
VS_notrel:
    beqz a2, VS_adsr
    andi a2, t6, B_DIRECT
    bnez a2, VS_direct
    lhu a2, V_RATE+6(s1)
    j VS_fires
    li a0, 1
VS_direct:
    lhu a2, V_GVALUE(s1)
    j VS_gain
    sh a2, V_GAIN(s1)
VS_adsr:
    sll a3, t7, 1
    addu a3, a3, s1
    lhu a2, V_RATE(a3)
    li a0, 0
VS_fires:
    sll t9, a2, 1
    lhu v0, %lo(G_FMASK)(t9)
    srlv v0, v0, s3
    andi v0, v0, 1
    beqz v0, VS_gain
    nop
    jal EnvStep
    nop
VS_gain:
    sll t4, s3, 1
    lhu a2, V_GAIN(s1)
    sll a2, a2, 5
    j VS_next
    sh a2, %lo(SCR)+SC_GAINS(t4)
VS_zero:
    sll t4, s3, 1
VS_zero_t4:
    sh zero, %lo(SCR)+SC_GAINS(t4)
VS_next:
    addiu s3, s3, 1
    bne s3, s7, VS_loop
    sll t4, s3, 1

VV_mix:
    # the block's samples: interpolation (or noise), envelope, volumes, mix -- 8 samples a vector
    lhu t6, V_BITS(s1)
    lhu t5, V_VOLLL(s1)
    mtc2 t5, $v20.e0
    lhu t5, V_VOLLH(s1)
    mtc2 t5, $v21.e0
    lhu t5, V_VOLRL(s1)
    mtc2 t5, $v22.e0
    lhu t5, V_VOLRH(s1)
    mtc2 t5, $v23.e0
    li t3, %lo(SCR)
    li t5, 2
VV_half:
    andi a2, t6, B_NOISE
    bnez a2, 2f
    lqv $v01, SC_NOISE, t3
1:  lqv $v01, SC_GS0, t3
    lqv $v02, SC_GS1, t3
    lqv $v03, SC_GS2, t3
    lqv $v04, SC_GS3, t3
    lqv $v05, SC_GC0, t3
    lqv $v06, SC_GC1, t3
    lqv $v07, SC_GC2, t3
    lqv $v08, SC_GC3, t3
    vmudm $v01, $v01, $v05
    vmudm $v02, $v02, $v06
    vmudm $v03, $v03, $v07
    vmudm $v04, $v04, $v08
    vaddc $v01, $v01, $v02
    vaddc $v01, $v01, $v03
    vaddc $v29, vzero, vzero            # VCO = 0
    vadd $v01, $v01, $v04
    vmudm $v01, $v01, K32768
2:  lqv $v09, SC_GAINS, t3
    vmudm $v10, $v01, $v09
    sqv $v10, SC_CUR, t3
    vmudm $v11, $v10, $v20.e0
    vmadh $v11, $v10, $v21.e0
    vmudm $v12, $v10, $v22.e0
    vmadh $v12, $v10, $v23.e0
    lqv $v13, SC_TL, t3
    lqv $v14, SC_TR, t3
    vaddc $v29, vzero, vzero
    vadd $v13, $v13, $v11
    vadd $v14, $v14, $v12
    sqv $v13, SC_TL, t3
    sqv $v14, SC_TR, t3
    andi a2, t6, B_ECHO
    beqz a2, 3f
    lqv $v13, SC_EL, t3
    lqv $v14, SC_ER, t3
    vadd $v13, $v13, $v11
    vadd $v14, $v14, $v12
    sqv $v13, SC_EL, t3
    sqv $v14, SC_ER, t3
3:  sqv $v10, SC_PREV, t3
    addiu t5, t5, -1
    bnez t5, VV_half
    addiu t3, t3, 16

VL_next:
    addiu s2, s2, 1
    slti t5, s2, 8
    bnez t5, VL_voice
    addiu s1, s1, VSZ

###############################################################################################################
# Echo and out, by pieces: a piece is the samples whose echo entries are contiguous and not yet written by it
# (up to the block's end, the buffer's wrap -- its countdown -- or the ARAM's end). A piece's entries come in by one
# DMA and go back by one; within it everything is 8 samples a vector, both channels by one loop (c = 0 left, 1
# right: X arrays 48 bytes apart, sums and outputs 32, volumes 2):
#   o  = clamp((sum * mvol) >> 7)                 vmudm/vmadh, the accumulator clamped once
#   fir = clamp(wrap(taps 0-6) + wrap(tap 7)) & ~1  each tap vmudm/vmadh (exact for |h| <= 127), -2x for h = -128
#   out = clamp(o + (fir * evol) >> 7)            the accumulator: fir * evol * 512, then + o << 16 (vmadh by 1)
#   fb  = clamp(echo + (fir * efb) >> 7) & ~1     the same; written back into the entries
###############################################################################################################
#ifdef SDSP_SKIP_ECHO                   /* measurement builds only: no echo and no output */
    j RB_phases
    nop
#endif
    li s3, 0
EO_piece:
    subu s5, s7, s3                     # m = min(samples left, the buffer's countdown, entries before $10000)
    lhu t5, %lo(G_EREM)
    sltu t6, t5, s5
    beqz t6, 1f
    nop
    move s5, t5
1:  lhu t5, %lo(G_EIDX)
    lhu t6, %lo(G_ESA)
    sll t5, t5, 2
    addu s6, t5, t6
    andi s6, s6, 0xFFFF                 # the piece's first entry
    li t5, 0x10000
    subu t5, t5, s6
    srl t5, t5, 2
    sltu t6, t5, s5
    beqz t6, 1f
    nop
    move s5, t5
1:  lw s0, %lo(G_ARAM)
    addu s0, s0, s6
    andi t5, s6, 7
    sll t0, s5, 2
    addu t0, t0, t5
    addiu t0, t0, 7
    andi t0, t0, 0xFFF8
    addiu t0, t0, -1
    sw t0, %lo(EO_A)                    # the DMA's size, for the way back
    jal DMAIn
    li s4, %lo(ECHOWIN)
    sw s4, %lo(EO_P)
    # the entries as samples (>> 1), after the 7 the FIR remembers
    li t3, 0
    move t6, s4
2:  sll t8, t3, 1
    lb t5, 1(t6)
    lbu t7, 0(t6)
    sll t5, t5, 8
    or t5, t5, t7
    sra t5, t5, 1
    sh t5, %lo(XL)+14(t8)
    lb t5, 3(t6)
    lbu t7, 2(t6)
    sll t5, t5, 8
    or t5, t5, t7
    sra t5, t5, 1
    sh t5, %lo(XL)+48+14(t8)
    addiu t3, t3, 1
    bne t3, s5, 2b
    addiu t6, t6, 4
    lhu t3, %lo(G_FIDX)
    li t5, 0
3:  addu t6, t3, t5
    addiu t6, t6, 1
    andi t6, t6, 7
    sll t6, t6, 1
    sll t8, t5, 1
    lh t7, %lo(G_FBL)(t6)
    sh t7, %lo(XL)(t8)
    lh t7, %lo(G_FBR)(t6)
    addiu t5, t5, 1
    slti t6, t5, 7
    bnez t6, 3b
    sh t7, %lo(XL)+48(t8)
    # vectors: c = 0, 1 (t4: 0, 2 -- volumes; t1: 0, 32 -- sums and outputs; t2: 0, 48 -- X), halves of 8
    li t4, 0
    li t1, 0
EO_c:
    srl t2, t1, 1
    addu t2, t1, t2
    li a2, 0                            # the half: 0, 16 (bytes)
EO_h:
    # o = clamp((sum * mvol) >> 7)
    sll s0, s3, 1
    addu s0, s0, a2
    addu s0, s0, t1
    addiu a3, s0, %lo(SCR)+SC_TL
    lqv $v01, 0, a3
    lh t5, %lo(G_MVOLL)(t4)
    jal VolHL
    lrv $v01, 16, a3
    vmudm $v10, $v01, $v20.e0
    vmadh $v10, $v01, $v21.e0
    # the FIR
    vxor $v11, $v11, $v11
    li t3, 0
    addiu a1, a2, %lo(XL)
    addu a1, a1, t2                     # H[half]
4:  sll t6, t3, 1
    lh t5, %lo(G_FIR)(t6)
    beqz t5, 6f
    addu a3, a1, t6
    lqv $v02, 0, a3
    jal FirTerm
    lrv $v02, 16, a3
    vaddc $v11, $v11, $v12              # wrapped
6:  addiu t3, t3, 1
    slti t6, t3, 7
    bnez t6, 4b
    vxor $v12, $v12, $v12
    lh t5, %lo(G_FIR) + 14
    beqz t5, 7f
    addiu a3, a1, 14
    lqv $v02, 0, a3
    jal FirTerm
    lrv $v02, 16, a3
7:  vaddc $v29, vzero, vzero            # VCO = 0
    vadd $v11, $v11, $v12               # clamped
    li t5, %lo(VFFFE)
    lqv $v15, 0, t5
    vand $v11, $v11, $v15
    # out = clamp(o + (fir * evol) >> 7)
    jal VolHL
    lh t5, %lo(G_EVOLL)(t4)
    vmudm $v13, $v11, $v20.e0
    vmadh $v13, $v11, $v21.e0
    vmadh $v13, $v10, K1
    # fb = clamp(echo + (fir * efb) >> 7) & ~1
    addiu a3, s0, %lo(SCR)+SC_EL
    lqv $v03, 0, a3
    lrv $v03, 16, a3
    jal VolHL
    lh t5, %lo(G_EFB)
    vmudm $v14, $v11, $v20.e0
    vmadh $v14, $v11, $v21.e0
    vmadh $v14, $v03, K1
    vand $v14, $v14, $v15
    addu a3, t1, a2
    addiu a3, a3, %lo(EOUT)
    sqv $v13, 0, a3
    sqv $v14, 64, a3
    sltiu t5, s5, 9                     # a second half if the piece is longer than 8
    bnez t5, 8f
    move t7, a2
    beqz t7, EO_h
    li a2, 16
8:  addiu t4, t4, 2
    xori t5, t4, 4
    bnez t5, EO_c
    sll t1, t4, 4
    # out (interleaved; mute), the feedback into the entries, the FIR's memory
    lw t6, %lo(EO_P)
    lhu t9, %lo(G_MUTE)
    lhu a3, %lo(G_FIDX)
    li t3, 0
9:  sll t8, t3, 1
    lh t5, %lo(EOUT)(t8)                # out left
    lh t7, %lo(EOUT)+32(t8)             # out right
    beqz t9, 1f
    lw a1, %lo(G_OUTN)
    li t5, 0
    li t7, 0
1:  sll a2, a1, 2
    sh t5, %lo(OUTBUF)(a2)
    sh t7, %lo(OUTBUF)+2(a2)
    lh t5, %lo(EOUT)+64(t8)             # feedback left
    sb t5, 0(t6)
    srl t5, t5, 8
    sb t5, 1(t6)
    lh t5, %lo(EOUT)+96(t8)             # feedback right
    sb t5, 2(t6)
    srl t5, t5, 8
    sb t5, 3(t6)
    addu t7, a3, t3                     # the FIR's memory: this sample's input
    andi t7, t7, 7
    sll t7, t7, 1
    lh t5, %lo(XL)+14(t8)
    sh t5, %lo(G_FBL)(t7)
    lh t5, %lo(XL)+48+14(t8)
    sh t5, %lo(G_FBR)(t7)
    addiu a1, a1, 1
    xori t5, a1, 32
    bnez t5, 2f
    sw a1, %lo(G_OUTN)
    sw t6, %lo(EO_P)                    # (FlushOut uses t6? no: t3, t4, t8, t0, s0, s4 -- keep ours in DMEM)
    jal FlushOut
    sw t3, %lo(EO_I)
    lw t3, %lo(EO_I)
    lw t6, %lo(EO_P)
    lhu t9, %lo(G_MUTE)
    lhu a3, %lo(G_FIDX)
2:  addiu t3, t3, 1
    bne t3, s5, 9b
    addiu t6, t6, 4
    # the entries back, if echo writes are on
    lhu t5, %lo(G_ECHOWR)
    beqz t5, 3f
    lw t0, %lo(EO_A)
    lw s0, %lo(G_ARAM)
    addu s0, s0, s6
    li t5, ~7
    and s0, s0, t5
    jal DMAOut
    li s4, %lo(ECHOWIN)
3:  lhu t5, %lo(G_FIDX)
    addu t5, t5, s5
    andi t5, t5, 7
    sh t5, %lo(G_FIDX)
    lhu t5, %lo(G_EIDX)
    addu t5, t5, s5
    sh t5, %lo(G_EIDX)
    lhu t5, %lo(G_EREM)
    subu t5, t5, s5
    bnez t5, 4f
    sh t5, %lo(G_EREM)
    lhu t5, %lo(G_EDL)
    sh t5, %lo(G_EREM)
    sh zero, %lo(G_EIDX)
4:  addu s3, s3, s5
    bne s3, s7, EO_piece
    li t3, 2
RB_phases:
    # the rates' phases step over the block: (phase - n) mod P
5:  lhu t5, %lo(G_PHASE)(t3)
    lhu t6, %lo(RATE_PM1)(t3)
    addiu t6, t6, 1
    subu t5, t5, s7
6:  bltz t5, 6b
    addu t5, t5, t6
    subu t5, t5, t6
7:  sh t5, %lo(G_PHASE)(t3)
    addiu t5, t5, -1                    # the first firing sample: phase - 1, or P - 1 at phase 0
    bgez t5, 8f
    lhu t7, %lo(RATE_PAT)(t3)
    addiu t5, t6, -1
8:  sltiu t8, t5, 16
    bnez t8, 9f
    sllv t7, t7, t5
    move t7, zero                       # (past the block)
9:  addiu t3, t3, 2
    slti t5, t3, 64
    bnez t5, 5b
    sh t7, %lo(G_FMASK)-2(t3)
    lhu t5, %lo(G_EVEN)
    andi t6, s7, 1
    xor t5, t5, t6
    lw ra, %lo(RA_RB)
    jr ra
    sh t5, %lo(G_EVEN)

###############################################################################################################
# DecodeBrr: the voice at s1 moves to its next BRR block (as native_dsp.c's decode_brr). Keeps s1-s3, s5-s7, k1.
###############################################################################################################
DecodeBrr:
    sw ra, %lo(RA_DEC)
    lh t5, V_BUF+32(s1)
    sh t5, V_BUF+0(s1)
    lh t5, V_BUF+34(s1)
    sh t5, V_BUF+2(s1)
    lh t5, V_BUF+36(s1)
    sh t5, V_BUF+4(s1)
    lhu t6, V_FLAGS(s1)
    andi t7, t6, 1
    beqz t7, DB_fetch                   # flags 1 or 3: loop to the sample's loop point
    lhu t5, V_OFFSET(s1)
    jal ReadDirWord
    li a0, 2
    sh v0, V_OFFSET(s1)
    lhu t6, V_FLAGS(s1)
    xori t7, t6, 1
    bnez t7, DB_fetch                   # flags 1 (end without loop): release, envelope 0
    move t5, v0
    li t7, 4
    sh t7, V_STATE(s1)
    sh zero, V_GAIN(s1)
    move t5, v0
DB_fetch:
    lw s0, %lo(G_ARAM)
    addu s0, s0, t5
    addiu t5, t5, 9
    sh t5, V_OFFSET(s1)
    li s4, %lo(BRRBUF)
    jal DMAIn
    li t0, DMA_SIZE(16, 1)
    lbu t6, 0(s4)                       # the header
    srl t7, t6, 4                       # shift
    srl t8, t6, 2
    andi t8, t8, 3                      # filter
    andi t9, t6, 3
    sh t9, V_FLAGS(s1)
    # the block's scaling of a nibble n as three shifts, (n << t7) >> t6 << t4: (n << shift) >> 1 for the shifts 0-12;
    # for 13-15 only the sign is kept, n & ~0x7FF = (n >> 3) << 11
    li t6, 1
    sltiu t9, t7, 13
    bnez t9, 1f
    move t4, zero
    move t7, zero
    li t6, 3
    li t4, 11
1:  sll t8, t8, 2
    lw t8, %lo(DB_FILTERS)(t8)          # the block's filter: its code, jumped to for each nibble
    lh a2, V_OLD(s1)
    lh a3, V_OLDER(s1)
    addiu v1, s4, 1
    addiu t3, s1, V_BUF+6               # where the next sample goes: buf[3 + i]
    addiu k0, s1, V_BUF+6+32            # (its end)
DB_byte:
    lbu a1, 0(v1)                       # two nibbles, the high one first
DB_byte2:
    addiu v1, v1, 1
    sll a1, a1, 24
DB_nib:
    sra t5, a1, 28                      # the nibble, signed
    sll a1, a1, 4
    sllv t5, t5, t7
    srav t5, t5, t6
    jr t8
    sllv t5, t5, t4
DB_f1:
    subu t9, zero, a2                   # filter 1: + old + (-old >> 4)
    sra t9, t9, 4
    addu t5, t5, a2
    j DB_clamp
    addu t5, t5, t9
DB_f2:
    sll t9, a2, 1
    addu t5, t5, t9                     # filter 2: + 2 old + ((3 * -old) >> 5) - older + (older >> 4)
    addu t9, t9, a2
    subu t9, zero, t9
    sra t9, t9, 5
    addu t5, t5, t9
    subu t5, t5, a3
    sra t9, a3, 4
    j DB_clamp
    addu t5, t5, t9
DB_f3:
    sll t9, a2, 1
    addu t5, t5, t9                     # filter 3: + 2 old + ((13 * -old) >> 6) - older + ((3 older) >> 4)
    sll t9, a2, 3
    sll a0, a2, 2
    addu t9, t9, a0
    addu t9, t9, a2
    subu t9, zero, t9
    sra t9, t9, 6
    addu t5, t5, t9
    subu t5, t5, a3
    sll t9, a3, 1
    addu t9, t9, a3
    sra t9, t9, 4
    addu t5, t5, t9
DB_clamp:                               # (filter 0 jumps here) clamped to 16 bits, then clipped to 15: a value clamped
    slti t9, t5, -32768                 # to 32767 clips to -1, one clamped to -32768 to 0
    bnez t9, DB_low
    slti t9, t5, 32767
    beqz t9, DB_high
    sll t5, t5, 17
DB_store:
    sra t5, t5, 17
    move a3, a2
    move a2, t5
    sll t5, t5, 1
    sh t5, 0(t3)                        # doubled
    addiu t3, t3, 2
    andi t9, t3, 2                      # (buf + 6 + 2i: bit 1 clear before an odd i, the same byte's low nibble)
    beqz t9, DB_nib
    nop
    bne t3, k0, DB_byte2
    lbu a1, 0(v1)
    sh a2, V_OLD(s1)
    lw ra, %lo(RA_DEC)
    jr ra
    sh a3, V_OLDER(s1)
DB_low:
    j DB_store
    move t5, zero
DB_high:
    j DB_store
    li t5, 0xFFFE0000                   # 32767 << 17

###############################################################################################################
# ReadDirWord: v0 = the 16-bit little-endian word at ARAM address G_DIR + V_SRCN*4 + a0 (a0 = 0 start, 2 loop)
###############################################################################################################
ReadDirWord:
    sw ra, %lo(RA_DIR)
    lhu t5, V_SRCN(s1)
    lhu t7, %lo(G_DIR)
    sll t5, t5, 2
    addu a0, a0, t5
    addu a0, a0, t7
    andi a0, a0, 0xFFFF
    lw s0, %lo(G_ARAM)
    addu s0, s0, a0
    li s4, %lo(SMALLBUF)
    jal DMAIn
    li t0, DMA_SIZE(8, 1)
    lbu v0, 0(s4)
    lbu t9, 1(s4)
    sll t9, t9, 8
    lw ra, %lo(RA_DIR)
    jr ra
    or v0, v0, t9

###############################################################################################################
# KonStart: the voice at s1 keys on (the latch taken on an even sample): the sample from its start, envelope 0 in
# attack, 5 silent samples first
###############################################################################################################
KonStart:
    sw ra, %lo(RA_KON)
    sh zero, V_KON(s1)
    sh zero, V_FLAGS(s1)
    jal ReadDirWord
    li a0, 0
    sh v0, V_OFFSET(s1)
    sqv vzero, V_BUF, s1
    sqv vzero, V_BUF+16, s1
    sqv vzero, V_BUF+32, s1
    sh zero, V_GAIN(s1)
    sh zero, V_STATE(s1)
    li t5, 5
    lw ra, %lo(RA_KON)
    jr ra
    sh t5, V_KONDLY(s1)

###############################################################################################################
# EnvStep: one step of the voice's envelope (a0 = 1: the GAIN program, 0: ADSR), as native_dsp.c's envelope_step
###############################################################################################################
EnvStep:
    lhu t5, V_GAIN(s1)
    lhu t7, V_STATE(s1)
    xori t9, t7, 4
    bnez t9, ES_notrel
    nop
    addiu t5, t5, -8                    # release
    bgez t5, 1f
    sh t5, V_GAIN(s1)
    sh zero, V_GAIN(s1)
1:  jr ra
    nop
ES_notrel:
    beqz a0, ES_adsr
    lhu t9, V_GMODE(s1)
    beqz t9, ES_lindec
    li t8, 1
    beq t9, t8, ES_expdec
    li t8, 2
    beq t9, t8, ES_lininc
    slti t8, t5, 0x600                  # bent increase
    beqz t8, 2f
    addiu t5, t5, 8
    addiu t5, t5, 24
2:  j ES_max
    slti t8, t5, 0x800
ES_lindec:
    addiu t5, t5, -32
    bgez t5, ES_trans
    slti t8, t5, 0x800
    j ES_trans
    li t5, 0
ES_adsr:
    bnez t7, ES_expdec
    lhu t9, V_RATE+0(s1)                # attack: +32, or +1024 at the fastest rate
    xori t9, t9, 31
    bnez t9, 3f
    addiu t5, t5, 32
    addiu t5, t5, 992
3:  j ES_max
    slti t8, t5, 0x800
ES_expdec:
    addiu t8, t5, -1
    sra t8, t8, 8
    addiu t8, t8, 1
    j ES_trans
    subu t5, t5, t8
ES_lininc:
    addiu t5, t5, 32
    slti t8, t5, 0x800
ES_max:
    bnez t8, ES_trans
    li t8, 0x7FF
    move t5, t8
ES_trans:
    bnez t7, 4f
    slti t8, t5, 0x7E0
    bnez t8, ES_done
    li t9, 1
    j ES_done
    sh t9, V_STATE(s1)
4:  xori t9, t7, 1
    bnez t9, ES_done
    lhu t8, V_SUSTAIN(s1)
    slt t9, t5, t8
    beqz t9, ES_done
    li t9, 2
    sh t9, V_STATE(s1)
ES_done:
    jr ra
    sh t5, V_GAIN(s1)

