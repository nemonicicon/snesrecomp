"""rev_map.py <old.sfc> <new.sfc> <pc24> [...]: where each code address of one revision of a ROM sits in another.

Each LoROM bank of the two ROMs is aligned byte by byte (difflib matching blocks of 8 bytes or more; cached in
_runs/rev_align_<crc-old>_<crc-new>.json). An address inside a matching block moves by that block's offset; one in a
changed run takes the offset of the block before it, or after it, and is accepted only if the instructions there
agree: the same opcode bytes at the same instruction boundaries for 4 instructions (operands may differ -- moved code
has new absolute addresses). Prints `old new how` or `old ? reason`. Read-only (writes only the cache).
"""
import os
import difflib
import json
import sys
import zlib
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[4] / 'recompiler'))
import snes65816 as s  # noqa: E402

CACHE_DIR = Path(os.environ.get('CACHE_DIR', '.'))
_align = {}
_roms = {}


def lorom_off(pc24):
    return ((pc24 >> 16) & 0x7F) * 0x8000 + ((pc24 & 0xFFFF) - 0x8000)


def _alignment(old, new):
    key = '%08X_%08X' % (zlib.crc32(old), zlib.crc32(new))
    if key in _align:
        return _align[key]
    p = CACHE_DIR / f'rev_align_{key}.json'
    if p.exists():
        _align[key] = {int(k): v for k, v in json.loads(p.read_text()).items()}
        return _align[key]
    out = {}
    for bank in range(len(old) // 0x8000):
        a, b = old[bank * 0x8000:(bank + 1) * 0x8000], new[bank * 0x8000:(bank + 1) * 0x8000]
        if a == b:
            out[bank] = [[0, 0, 0x8000]]
            continue
        sm = difflib.SequenceMatcher(None, a, b, autojunk=False)
        out[bank] = [[m.a, m.b, m.size] for m in sm.get_matching_blocks() if m.size >= 8]
    p.write_text(json.dumps(out))
    _align[key] = out
    return out


def _ops(rom, bank, pc, n=4):
    """opcode bytes and lengths of n instructions from pc (widths M1X0, followed through REP/SEP)"""
    s.set_rom_mapping('lorom')
    m, x, out = 1, 0, []
    for _ in range(n):
        if pc < 0x8000:
            return None
        off = lorom_off((bank << 16) | pc)
        insn = s.decode_insn(rom, off, pc, bank, m, x)
        if insn is None:
            return None
        op = rom[off]
        out.append((op, insn.length))
        if op == 0xC2:
            m = 0 if rom[off + 1] & 0x20 else m
            x = 0 if rom[off + 1] & 0x10 else x
        elif op == 0xE2:
            m = 1 if rom[off + 1] & 0x20 else m
            x = 1 if rom[off + 1] & 0x10 else x
        pc = (pc + insn.length) & 0xFFFF
    return out


def window_map(old, new, pc24):
    """the address whose surrounding bytes (one of several windows) occur exactly once in the new ROM"""
    o = lorom_off(pc24)
    bank = (pc24 >> 16) & 0x7F
    for lo, hi in ((-8, 24), (-16, 16), (0, 32), (-24, 8), (-32, 32), (0, 64)):
        if o + lo < 0 or o + hi > len(old):
            continue
        pat = old[o + lo:o + hi]
        for base, end in ((bank * 0x8000, (bank + 1) * 0x8000), (0, len(new))):
            hits = []
            i = new.find(pat, base, end)
            while i >= 0 and len(hits) < 2:
                hits.append(i)
                i = new.find(pat, i + 1, end)
            if len(hits) == 1:
                h = hits[0] - lo
                return (((h // 0x8000) << 16) | (0x8000 + h % 0x8000)) | (pc24 & 0x800000)
    return None


def map_addr(old, new, pc24):
    w = window_map(old, new, pc24)
    if w is not None:
        return w, 'window'
    al = _alignment(old, new)
    bank = (pc24 >> 16) & 0x7F
    a = (pc24 & 0xFFFF) - 0x8000
    blocks = al.get(bank, al.get(str(bank)))
    if not blocks or a < 0:
        return None, 'not in ROM'
    before = after = None
    for ma, mb, sz in blocks:
        if ma <= a < ma + sz:
            return (pc24 & 0xFF0000) | (0x8000 + a - ma + mb), 'block'
        if ma + sz <= a:
            before = (ma, mb)
        elif ma > a and after is None:
            after = (ma, mb)
    want = _ops(old, bank, pc24 & 0xFFFF)
    for nb in (before, after):
        if nb is None:
            continue
        cand = 0x8000 + a - nb[0] + nb[1]
        if 0x8000 <= cand <= 0xFFFF and want is not None and _ops(new, bank, cand) == want:
            return (pc24 & 0xFF0000) | cand, 'gap+ops'
    return None, 'changed code'


if __name__ == '__main__':
    old = open(sys.argv[1], 'rb').read()
    new = open(sys.argv[2], 'rb').read()
    for v in sys.argv[3:]:
        n, how = map_addr(old, new, int(v, 16))
        print(f'{int(v, 16):06X} ' + (f'{n:06X} {how}' if n is not None else f'? {how}'))
