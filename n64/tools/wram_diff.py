"""wram_diff.py -- byte diff of the N64 build's WRAM dump lines against a PC route's dump.

    python wram_diff.py <pc_run_dir> <n64_log.txt> <frame>

N64 lines: "W f=N o=XXXXX <128 hex chars>" (zamn64 main.c dump_wram). PC: <pc_run_dir>/dumps/fNNNNN.wram.bin.
Prints the differing addresses as runs ($7E:xxxx-$7E:yyyy / $7F:...) with both sides' bytes.
"""
import os
import re
import sys


def main():
    pc_dir, log, frame = sys.argv[1], sys.argv[2], int(sys.argv[3])
    n64 = bytearray(0x20000)
    seen = 0
    pat = re.compile(r"W f=(\d+) o=([0-9a-f]{5}) ([0-9a-f]{128})")
    with open(log, encoding="utf-8", errors="replace") as f:
        for line in f:
            m = pat.search(line)
            if m and int(m.group(1)) == frame:
                o = int(m.group(2), 16)
                n64[o:o + 64] = bytes.fromhex(m.group(3))
                seen += 1
    if seen < 0x20000 // 64:
        sys.exit(f"frame {frame}: {seen} of {0x20000 // 64} dump lines in the log")
    with open(os.path.join(pc_dir, "dumps", f"f{frame:05d}.wram.bin"), "rb") as f:
        pc = f.read()
    diffs = [i for i in range(0x20000) if pc[i] != n64[i]]
    print(f"frame {frame}: {len(diffs)} bytes differ")
    runs = []
    for i in diffs:
        if runs and i <= runs[-1][1] + 4:
            runs[-1][1] = i
        else:
            runs.append([i, i])
    for a, b in runs[:60]:
        bank = 0x7E + (a >> 16)
        print(f"  ${bank:02X}:{a & 0xFFFF:04X}-{b & 0xFFFF:04X}  pc {pc[a:b + 1].hex()}  n64 {bytes(n64[a:b + 1]).hex()}")


if __name__ == "__main__":
    main()
