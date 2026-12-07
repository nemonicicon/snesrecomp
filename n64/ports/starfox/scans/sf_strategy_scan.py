"""sf_strategy_scan.py <rom.sfc> <gen_dir> [--cfg-dir DIR --write]: Star Fox's object strategy (AI) routines, found
statically in the code that is already decoded.

Each object's strategy is the 24-bit address in its fields $16 (word) and $18 (bank), or the override $7E:1CD6/$1CD8;
$1F:D26B calls it through PHA/PHA/RTL at M1 X0 ($1F:D32F). The routines set the next strategy with immediates:
`LDA #$9085 ; STA $16,X` (M0), the bank with `LDA #$0B ; STA $18,X` (M1) or left as it is (then the bank of the code).
This walks every function variant the analyzer decoded (program_manifest.json: entry, widths), instruction by instruction
with widths followed (REP/SEP, PHP/PLP, callee exit widths from the manifest), and takes a store only where the LDA #imm
and the STA are real decoded instructions. Prints the targets; --write puts them in each bank's recipe as roots
(entry M1X0) inside a block this script owns. Run, regenerate, run again until nothing new.
"""
import os
import json
import re
import sys
from collections import defaultdict
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / 'recompiler'))
import snes65816 as s  # noqa: E402

args = [a for a in sys.argv[1:] if not a.startswith('--')]
ROMP, GEN = args[0], Path(args[1])
CFG = Path(sys.argv[sys.argv.index('--cfg-dir') + 1]) if '--cfg-dir' in sys.argv else None
WRITE = '--write' in sys.argv
rom = s.load_rom(ROMP); s.set_rom_mapping(s.detect_rom_mapping(rom))
man = json.loads((GEN / 'program_manifest.json').read_text())
exits = man['exit_modes']

STOP = {0x60, 0x6B, 0x40, 0x4C, 0x5C, 0x6C, 0x7C, 0xDC, 0x00, 0x02, 0xDB, 0x82, 0x80}
BR = {0x10, 0x30, 0x50, 0x70, 0x90, 0xB0, 0xD0, 0xF0}


def rb(bank, pc):
    return rom[s.rom_offset(bank, pc)]


def walk(bank, entry, m, x):
    """yield (pc, op, m, x, insn) for every instruction of the function variant (intra-function flow only)."""
    seen = set()
    work = [(entry, m, x, ())]
    while work:
        pc, m, x, pst = work.pop()
        while True:
            if (pc, m, x) in seen or pc < 0x8000 or len(seen) > 20000:
                break
            seen.add((pc, m, x))
            off = s.rom_offset(bank, pc)
            op = rom[off]
            insn = s.decode_insn(rom, off, pc, bank, m, x)
            if insn is None:
                break
            yield pc, op, m, x
            nxt = (pc + insn.length) & 0xFFFF
            if op == 0xC2:
                if rom[off + 1] & 0x20: m = 0
                if rom[off + 1] & 0x10: x = 0
            elif op == 0xE2:
                if rom[off + 1] & 0x20: m = 1
                if rom[off + 1] & 0x10: x = 1
            elif op == 0x08:
                pst = pst + ((m, x),)
            elif op == 0x28:
                if pst:
                    (m, x), pst = pst[-1], pst[:-1]
                else:
                    break                                  # PLP of the caller's P: widths unknown here
            elif op in (0x20, 0x22, 0xFC):               # JSR / JSL / JSR (abs,X): the callee's exit widths
                if op == 0x22:
                    t = rom[off + 1] | rom[off + 2] << 8 | rom[off + 3] << 16
                elif op == 0x20:
                    t = (bank << 16) | rom[off + 1] | rom[off + 2] << 8
                else:
                    t = None
                k = '%06X:M%dX%d' % (t, m, x) if t is not None else None
                if k and k in exits:
                    m, x = exits[k]['m'], exits[k]['x']
                elif t is None:
                    break
                # an unknown exit: assume the widths are kept (the analyzer proved the function, so most are)
            if op in BR:
                d = rom[off + 1]
                d = d - 256 if d > 127 else d
                work.append(((nxt + d) & 0xFFFF, m, x, pst))
            if op == 0x80:
                d = rom[off + 1]; d = d - 256 if d > 127 else d
                pc = (nxt + d) & 0xFFFF; continue
            if op == 0x82:
                d = rom[off + 1] | rom[off + 2] << 8; d = d - 65536 if d > 32767 else d
                pc = (nxt + d) & 0xFFFF; continue
            if op == 0x4C:
                pc = rom[off + 1] | rom[off + 2] << 8; continue
            if op in STOP:
                break
            pc = nxt


def looks_like_code(bank, pc, m=1, x=0, n=12):
    """the first n instructions from bank:pc (widths followed) reach no BRK/COP/STP/WDM before a return or jump"""
    for _ in range(n):
        if pc < 0x8000:
            return False
        off = s.rom_offset(bank, pc)
        op = rom[off]
        if op in (0x00, 0x02, 0xDB, 0x42):
            return False
        if op in (0x60, 0x6B, 0x40, 0x4C, 0x5C, 0x6C, 0x7C, 0xDC, 0x80, 0x82):
            return True
        insn = s.decode_insn(rom, off, pc, bank, m, x)
        if insn is None:
            return False
        if op == 0xC2:
            m = 0 if rom[off + 1] & 0x20 else m
            x = 0 if rom[off + 1] & 0x10 else x
        elif op == 0xE2:
            m = 1 if rom[off + 1] & 0x20 else m
            x = 1 if rom[off + 1] & 0x10 else x
        pc = (pc + insn.length) & 0xFFFF
    return True


found = {}
for key in man['nodes']:
    pc24 = int(key[:6], 16)
    bank = pc24 >> 16
    if bank > 0x1F or (pc24 & 0xFFFF) < 0x8000:
        continue
    m, x = int(key[8]), int(key[10])
    insns = list(walk(bank, pc24 & 0xFFFF, m, x))
    byp = {}
    for pc, op, mm, xx in insns:
        byp.setdefault(pc, (op, mm, xx))
    order = sorted(byp)

    # An object's strategy pointers, each a word and its bank two bytes up: $16/$18 (its own, direct page), and the
    # three in its $1CD0 table, $1CD0/$1CD2, $1CD3/$1CD5, $1CD6/$1CD8 (the last is the override $1F:D26B reads first;
    # Rev 2 stores the others too, e.g. `LDA #$87C7; STA $1CD3,Y; LDA #$A066; STA $1CD0,Y` at $06:A90D).
    WORDS = (0x16, 0x1CD0, 0x1CD3, 0x1CD6)

    def store_to(pc, words):
        """(index register, field) through which the instruction at pc stores A to one of `words`; None if not"""
        if pc not in byp:
            return None
        op = byp[pc][0]
        b1, b2, b3 = rb(bank, pc + 1), rb(bank, pc + 2), rb(bank, pc + 3)
        a = b1 | b2 << 8
        if op == 0x95 and b1 in words:
            return ('X', b1)
        if op == 0x9D and a in words:
            return ('X', a)
        if op == 0x99 and a in words:
            return ('Y', a)
        if op == 0x9F and a in words and b3 == 0x7E:
            return ('X', a)
        return None

    def bank_near(i0, reg, field):
        """the immediate bank stored to field+2 through the same index register within 12 instructions, else None"""
        for i in range(max(0, i0 - 12), min(len(order), i0 + 13)):
            pc = order[i]
            if byp[pc][0] == 0xA9 and byp[pc][1] == 1 and store_to((pc + 2) & 0xFFFF, (field + 2,)) == (reg, field + 2):
                return rb(bank, pc + 1)
        return None

    CODE_BANKS = {0x02, 0x03, 0x04, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x1F}
    for i0, pc in enumerate(order):
        op, mm, xx = byp[pc]
        if op != 0xA9 or mm != 0:
            continue
        imm = rb(bank, pc + 1) | rb(bank, pc + 2) << 8
        st = store_to((pc + 3) & 0xFFFF, WORDS)
        if imm < 0x8000 or st is None:
            continue
        b = bank_near(i0, st[0], st[1])
        tb = bank if b is None else b
        if tb not in CODE_BANKS or not looks_like_code(tb, imm):   # data decodes into BRK/COP/STP/WDM soon
            continue
        found.setdefault((tb << 16) | imm, '%06X' % ((bank << 16) | pc))

have = {k for k in man['nodes']}
new = {t: site for t, site in found.items() if '%06X:M1X0' % t not in have}
for t, site in sorted(new.items()):
    print('$%06X  (stored at $%s)' % (t, site))
print(f'{len(found)} strategy targets, {len(new)} not yet compiled at M1X0', file=sys.stderr)

if WRITE and CFG:
    BEGIN = '# >>> BEGIN sf_strategy_scan (routes/sf_strategy_scan.py: object strategy routines, entered at M1X0; regenerate, do not edit)'
    END = '# <<< END sf_strategy_scan'
    by = defaultdict(set)
    for p in CFG.glob('bank*.cfg'):
        txt = p.read_text()
        if BEGIN in txt:
            for ln in txt[txt.index(BEGIN):txt.index(END)].splitlines()[1:]:
                if ln.startswith('func'):
                    by[int(p.stem[4:], 16)].add(ln)
    for t in new:
        by[t >> 16].add('func sf_strat_%06x %04x entry_mx:1,0' % (t, t & 0xFFFF))
    for b, lines in by.items():
        p = CFG / ('bank%02x.cfg' % b)
        txt = p.read_text() if p.exists() else 'bank = %02x\n' % b
        if BEGIN in txt:
            txt = txt[:txt.index(BEGIN)] + txt[txt.index(END) + len(END):].lstrip('\n')
        txt = txt.rstrip('\n') + '\n' + BEGIN + '\n' + '\n'.join(sorted(lines)) + '\n' + END + '\n'
        p.write_text(txt)
    print('written', file=sys.stderr)
