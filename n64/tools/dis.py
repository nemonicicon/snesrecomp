"""dis.py <bank:addr hex> <count> [m] [x]: linear 65816 listing from the ROM with snesrecomp's own decoder.

Widths (m, x: 1 = 8-bit, 0 = 16-bit) are followed through REP/SEP; start widths default to 16-bit (0 0).
Read-only: the ROM is opened, never written.
"""
import os
import sys
from pathlib import Path

ENGINE = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ENGINE / "recompiler"))
import snes65816 as s  # noqa: E402

ROM = os.environ.get("SNES_ROM") or sys.exit("set SNES_ROM to the path of your own dump of the game")
rom = s.load_rom(ROM)
s.set_rom_mapping(s.detect_rom_mapping(rom))
bank, addr = (int(v, 16) for v in sys.argv[1].split(":"))
count = int(sys.argv[2])
m = int(sys.argv[3]) if len(sys.argv) > 3 else 0
x = int(sys.argv[4]) if len(sys.argv) > 4 else 0
pc = addr
for _ in range(count):
    off = s.rom_offset(bank, pc)
    insn = s.decode_insn(rom, off, pc, bank, m, x)
    if insn is None:
        print(f"${bank:02X}:{pc:04X}  ??")
        break
    raw = rom[off:off + insn.length].hex()
    print(f"${bank:02X}:{pc:04X}  {raw:<10} {insn}")
    mn = getattr(insn, "mnem", "") or ""
    op = rom[off]
    if op == 0xC2:   # REP
        if rom[off + 1] & 0x20: m = 0
        if rom[off + 1] & 0x10: x = 0
    elif op == 0xE2:  # SEP
        if rom[off + 1] & 0x20: m = 1
        if rom[off + 1] & 0x10: x = 1
    pc = (pc + insn.length) & 0xFFFF
