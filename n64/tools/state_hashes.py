"""state_hashes.py -- compare the N64 build's per-frame machine state with a PC route's dumps.

    python state_hashes.py <pc_run_dir> <n64_log.txt>

PC side: <pc_run_dir>/dumps/fNNNNN.wram.bin (bytes) and .vram.bin (little-endian 16-bit words, state_dump.c), hashed
with FNV-1a 32 over the file bytes. N64 side: the ROM's "H f=N wram=XXXXXXXX vram=XXXXXXXX ..." log lines (zamn64
main.c log_state, the same hash over the same byte sequences). Prints one row per frame present on both sides and
the first frame where WRAM or VRAM differs.
"""
import os
import re
import sys


def fnv(data):
    h = 2166136261
    for b in data:
        h ^= b
        h = (h * 16777619) & 0xFFFFFFFF
    return h


def main():
    pc_dir, n64_log = sys.argv[1], sys.argv[2]
    n64 = {}
    pat = re.compile(r"H f=(\d+) wram=([0-9a-f]{8}) vram=([0-9a-f]{8}) insn=(\d+) icyc=(\d+) cyc=(\d+) nd=(\d+)(?: miss=\d+ mc=(\d+))?(?: pix=([0-9a-f]{8}))?")
    with open(n64_log, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = pat.search(line)
            if m:
                n64[int(m.group(1))] = (int(m.group(2), 16), int(m.group(3), 16), int(m.group(4)),
                                        int(m.group(5)), int(m.group(6)), int(m.group(7)),
                                        int(m.group(8)) if m.group(8) else None,
                                        int(m.group(9), 16) if m.group(9) else None)
    dumps = os.path.join(pc_dir, "dumps")
    first_bad = None
    rows = 0
    for frame in sorted(n64):
        tag = os.path.join(dumps, f"f{frame:05d}")
        if not os.path.exists(tag + ".wram.bin"):
            continue
        with open(tag + ".wram.bin", "rb") as f:
            pw = fnv(f.read())
        with open(tag + ".vram.bin", "rb") as f:
            pv = fnv(f.read())
        nw, nv, insn, icyc, cyc, nd, mc, npix = n64[frame]
        pixs = ""
        if npix is not None and os.path.exists(tag + ".fb.bgrx"):
            with open(tag + ".fb.bgrx", "rb") as f:
                pixs = " pix =" if fnv(f.read()) == npix else " pix X"
        pmc = None
        if os.path.exists(tag + ".info.json"):
            import json
            with open(tag + ".info.json") as f:
                pmc = json.load(f).get("master_clock")
        mcs = "" if mc is None or pmc is None else (" mc =" if mc == pmc else f" mc X pc {pmc:,} n64 {mc:,} ({mc - pmc:+,})")
        ok_w, ok_v = pw == nw, pv == nv
        rows += 1
        print(f"f{frame:5d}  wram {'=' if ok_w else 'X'} vram {'=' if ok_v else 'X'}{mcs}{pixs}  "
              f"n64 interp insn {insn:>10,} interp cyc {icyc:>11,} of {cyc:>11,} dispatches {nd:>8,}")
        if (not ok_w or not ok_v) and first_bad is None:
            first_bad = frame
    print(f"{rows} frames compared; first difference: {first_bad if first_bad is not None else 'none'}")


if __name__ == "__main__":
    main()
