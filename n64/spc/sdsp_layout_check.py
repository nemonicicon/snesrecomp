"""sdsp_layout_check.py -- the RSP S-DSP's state as built (its .elf's symbols) against rsp_sdsp.h's offsets.

    py -3 spc/sdsp_layout_check.py <build dir>          (from native/; e.g. build_n64_auto)

The CPU writes the RSP's state by offset (native_apu.c, rsp_sdsp.h); rsp_sdsp.S lays the state out by hand. This
reads the offsets of its labels from VOICES with the SDK's nm and compares them with the header's S_* values.
"""
import os
import re
import subprocess
import sys

NM = os.path.join(os.environ.get("N64_INST", ""), "bin", "mips64-elf-nm")
build = sys.argv[1]
syms = {}
for line in subprocess.run([NM, "-n", build + "/rsp_sdsp.elf"], capture_output=True, text=True, check=True).stdout.splitlines():
    p = line.split()
    if len(p) == 3:
        syms[p[2]] = int(p[0], 16)
hdr = dict((m.group(1), int(m.group(2))) for m in re.finditer(r"#define (S_\w+)\s+(\d+)", open("rsp_sdsp.h").read()))
base = syms["VOICES"]
bad = 0
for name, off in sorted(hdr.items(), key=lambda kv: kv[1]):
    label = "G_END" if name == "S_SIZE" else "G_" + name[2:]
    if label not in syms:
        print("%-9s %4d: no label %s" % (name, off, label))
        bad += 1
        continue
    got = syms[label] - base
    if got != off:
        print("%-9s %4d: the ucode has %d" % (name, off, got))
        bad += 1
print("state layout: %d of %d offsets differ" % (bad, len(hdr)))
sys.exit(1 if bad else 0)
