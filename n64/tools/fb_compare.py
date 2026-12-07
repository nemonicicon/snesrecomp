"""fb_compare.py -- the N64's frame buffer hashes against the PC draw list's, frame by frame.

    py -3 fb_compare.py <n64 log> <pc log>

The N64 build with -DNATIVE_FB_HASH logs "FB f=N h=XXXXXXXX" every 30th frame: FNV-1a over the 15 colour bits of each
pixel of the RDP's picture (n64_main.c draw_frame). The PC harness with --fb-hash logs the same hash of its draw list's
picture drawn by the C model (pc_main.c). Both runs must play the same route (the autoplay header is made from the
PC route: route_to_header.py). Lines may carry a prefix (ISVIEWER, ROM|). Prints the frames both logged, how many
agree, and each one that differs.
"""
import re
import sys

PAT = re.compile(r"FB f=(\d+) h=([0-9a-fA-F]{8})")


def read(path):
    out = {}
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = PAT.search(line)
            if m:
                out[int(m.group(1))] = m.group(2).lower()
    return out


def main():
    n64, pc = read(sys.argv[1]), read(sys.argv[2])
    both = sorted(set(n64) & set(pc))
    differ = [f for f in both if n64[f] != pc[f]]
    print(f"N64 frames hashed {len(n64)}, PC {len(pc)}, both {len(both)} (f={both[0] if both else '-'}.."
          f"{both[-1] if both else '-'}): {len(both) - len(differ)} equal, {len(differ)} differ")
    for f in differ[:20]:
        print(f"  f={f}: N64 {n64[f]} PC {pc[f]}")
    return 1 if differ or not both else 0


if __name__ == "__main__":
    sys.exit(main())
