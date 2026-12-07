"""sdsp_tables.py -- the RSP S-DSP's constant tables, written from native_dsp.c's (so the two cannot drift apart).

    py -3 spc/sdsp_tables.py        (from native/)

Writes rsp_sdsp_phase.inc (each rate's phase at power-on, (offset) mod period, as .half lines for the overlay's saved
state), rsp_sdsp_fmask.inc (each rate's firing mask for the first block, from those phases: saved state too) and
rsp_sdsp_consts.inc (RATE_PM1: each rate's period - 1; RATE_PAT: the samples 0, P, 2P... below 16 as bits; GAUSS32:
the Gaussian table times 32).
"""
import re

src = open("native_dsp.c", encoding="utf-8").read()
start = src.index("const uint16_t k_gauss[512] = {")
g = [int(x, 16) for x in re.findall(r"0x([0-9A-Fa-f]+)", src[start:src.index("};", start)])]
assert len(g) == 512 and g[0] == 0 and g[-1] == 0x519, (len(g), g[:4], g[-1])
P = [0, 2048, 1536, 1280, 1024, 768, 640, 512, 384, 320, 256, 192, 160, 128, 96, 80,
     64, 48, 40, 32, 24, 20, 16, 12, 10, 8, 6, 5, 4, 3, 2, 1]


def off(k):
    return 0 if k >= 30 else (0 if (k - 1) % 3 == 0 else 1040 if (k - 1) % 3 == 1 else 536)


def rows(vals, per=8):
    return "\n".join("    .half " + ", ".join("0x%04X" % v for v in vals[i:i + per]) for i in range(0, len(vals), per))


def pat(k):
    return 0 if k == 0 else sum(1 << s for s in range(0, 16, P[k]))


def fmask(k, ph):
    """the samples of a block at which rate k fires: s = phase - 1 (mod P): the first at phase - 1, or P - 1 at 0"""
    if k == 0:
        return 0
    s0 = ph - 1 if ph >= 1 else P[k] - 1
    return (pat(k) << s0) & 0xFFFF if s0 < 16 else 0


phase0 = [0] + [off(k) % P[k] for k in range(1, 32)]
head = "# %s -- written by spc/sdsp_tables.py from native_dsp.c; do not edit.\n"
with open("rsp_sdsp_phase.inc", "w", encoding="utf-8", newline="\n") as f:
    f.write(head % "rsp_sdsp_phase.inc")
    f.write(rows(phase0) + "\n")
with open("rsp_sdsp_fmask.inc", "w", encoding="utf-8", newline="\n") as f:
    f.write(head % "rsp_sdsp_fmask.inc")
    f.write(rows([fmask(k, phase0[k]) for k in range(32)]) + "\n")
with open("rsp_sdsp_consts.inc", "w", encoding="utf-8", newline="\n") as f:
    f.write(head % "rsp_sdsp_consts.inc")
    f.write("    .align 4\nRATE_PM1:\n" + rows([0] + [P[k] - 1 for k in range(1, 32)]) + "\n")
    f.write("    .align 4\nRATE_PAT:\n" + rows([pat(k) for k in range(32)]) + "\n")
    f.write("    .align 4\nGAUSS32:\n" + rows([v << 5 for v in g]) + "\n")
print("wrote rsp_sdsp_phase.inc, rsp_sdsp_fmask.inc, rsp_sdsp_consts.inc")
