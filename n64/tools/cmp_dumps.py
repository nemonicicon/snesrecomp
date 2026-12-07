"""cmp_dumps.py <ref_dumps> <test_dumps> [tags...]: compare snesrecomp/snesref state dumps tag by tag.

WRAM: byte differences outside the stack page $7E:0100-01FF (dead residue below S).
VRAM: byte differences.
Picture: pixels whose 5-bit-per-channel colour differs; a 512x448 frame (bsnes) is sampled at every second pixel
so it lines up with a 256x224 one; colour conversion differences between frontends are removed by the 5-bit step.
"""
import sys
from pathlib import Path

ref, test = Path(sys.argv[1]), Path(sys.argv[2])
tags = sys.argv[3:] or sorted(p.name[:-len(".wram.bin")] for p in ref.glob("*.wram.bin"))


def fb(path):
    data = path.read_bytes()
    n = len(data) // 4
    w, h = (512, 448) if n == 512 * 448 else (256, 224) if n == 256 * 224 else (None, None)
    if w is None:
        return None
    step = w // 256
    px = []
    for y in range(0, h, step):
        row = y * w * 4
        for x in range(0, w, step):
            o = row + x * 4
            px.append((data[o] >> 3, data[o + 1] >> 3, data[o + 2] >> 3))
    return px


def count(a, b, skip=None):
    return sum(1 for i in range(min(len(a), len(b))) if a[i] != b[i] and not (skip and skip[0] <= i < skip[1]))


for t in tags:
    out = [t]
    for k, skip in (("wram.bin", (0x100, 0x200)), ("vram.bin", None)):
        pa, pb = ref / f"{t}.{k}", test / f"{t}.{k}"
        out.append(f"{k.split('.')[0]}:{count(pa.read_bytes(), pb.read_bytes(), skip) if pa.exists() and pb.exists() else '-'}")
    pa, pb = ref / f"{t}.fb.bgrx", test / f"{t}.fb.bgrx"
    if pa.exists() and pb.exists():
        fa, fbb = fb(pa), fb(pb)
        if not (fa and fbb):
            out.append("picture:?")
        else:
            # Identical up to colour conversion: every reference colour maps to one test colour. Pixels that break
            # the majority mapping for their reference colour (or reuse a test colour another reference colour
            # owns) are real differences.
            from collections import Counter
            pairs = Counter(zip(fa, fbb))
            best = {}
            for (ca, cb), n in pairs.most_common():
                best.setdefault(ca, cb)
            owner = {}
            for ca, cb in best.items():
                owner.setdefault(cb, ca)
            bad = sum(n for (ca, cb), n in pairs.items() if best[ca] != cb or owner.get(cb) != ca)
            out.append(f"picture_mismatch:{bad}")
    print("  ".join(out))
