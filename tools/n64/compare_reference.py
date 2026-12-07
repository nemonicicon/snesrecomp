"""compare_reference.py: the native PC harness against the bsnes reference, frame point by frame point (phase 1).

Pass 1 (hash logs):
  compare_reference.py hashes <pc_hashes.txt> <ref_hashes.txt> <out_pairs.txt>
  pc_hashes.txt: the native harness's --hash-log ("H f=N wram=.. vram=..", one per native frame, at its frame point:
  the main thread waiting, before the frame's interrupts). ref_hashes.txt: run_reference.sh's hashes.txt ("H f=..
  wram=.. vram=.. cgram=.. oam=.. v=.. n=.. i=.. rf=.. at=wai|poll" at each frame point; V/N/I lines at each VBlank,
  NMI and IRQ). The two sides number frames differently (the native runtime never overruns a frame; boot code that
  waits on the beam has a frame point natively and none on bsnes), so frames are paired by STATE, in order: each native
  frame with the first reference frame point at or after the previous pair whose VRAM is the same. Reports how many
  native frames pair, where pairing stops, WRAM-exact pairs, the native frames per reference frame point and per VBlank
  along the route, and the reference's lag frames (VBlanks with no frame point since the previous VBlank: the game's
  main loop overran the frame). Writes the pairs ("pc_f ref_index") for pass 2.

Pass 2 (dumps at pairs):
  compare_reference.py dumps <pairs.txt> <pc_dump_dir> <ref_dump_dir> [max_pairs]
  pc_dump_dir: the native harness's --dumps (f%05u.wram.bin ...); ref_dump_dir: SNESREF_HASH_DUMP_DIR (r%05u.wram.bin
  ...). For every pair with both dumps: the WRAM bytes that differ, counted per address over all pairs (the addresses
  that always differ are counters and timing state; the rest are named for a look), CGRAM and OAM equality.
"""
import sys
from collections import Counter
from pathlib import Path


def parse(path, kind='H'):
    out = []
    for ln in open(path, encoding='utf-8', errors='replace'):
        if ln.startswith(kind + ' '):
            out.append(dict(w.split('=', 1) for w in ln.split()[1:] if '=' in w))
    return out


def key_of(d, full):
    """the pairing key: VRAM, and CGRAM and OAM when both logs carry them (the native harness's HC lines)"""
    return (d['vram'], d.get('cgram'), d.get('oam')) if full else (d['vram'],)


def hashes(pc_path, ref_path, pairs_path):
    pc = parse(pc_path)
    hc = {d['f']: d for d in parse(pc_path, 'HC')}
    for p in pc:
        p.update({k: v for k, v in hc.get(p['f'], {}).items() if k != 'f'})
    ref = parse(ref_path)
    vbl = parse(ref_path, 'V')
    full = bool(hc) and all('cgram' in r for r in ref)
    print('pairing key: %s' % ('VRAM + CGRAM + OAM' if full else 'VRAM'))
    by_vram = {}
    for j, r in enumerate(ref):
        by_vram.setdefault(key_of(r, full), []).append(j)
    pairs = []
    last = 0
    unmatched_runs = []
    run_start = None
    for p in pc:
        js = by_vram.get(key_of(p, full), [])
        j = next((x for x in js if x >= last), None)
        if j is None:
            if run_start is None:
                run_start = int(p['f'])
            continue
        if run_start is not None:
            unmatched_runs.append((run_start, int(p['f']) - 1))
            run_start = None
        pairs.append((int(p['f']), j))
        last = j
    if run_start is not None:
        unmatched_runs.append((run_start, int(pc[-1]['f'])))
    wram_exact = sum(1 for f, j in pairs if pc[f]['wram'] == ref[j]['wram'])
    print('native frames: %d; reference frame points: %d (%s), VBlanks: %d' % (
        len(pc), len(ref), ', '.join('%s %d' % (k, v) for k, v in Counter(r.get('at', '?') for r in ref).items()),
        len(vbl)))
    print('paired by VRAM, in order: %d of %d native frames (%.1f%%); WRAM equal at %d pairs' % (
        len(pairs), len(pc), 100.0 * len(pairs) / max(1, len(pc)), wram_exact))
    if pairs:
        print('last pair: native f=%d <-> reference point %d (VBlank %s)' % (pairs[-1][0], pairs[-1][1],
                                                                             ref[pairs[-1][1]].get('v')))
    long_runs = [r for r in unmatched_runs if r[1] - r[0] >= 30]
    print('unpaired native stretches of 30+ frames: %d' % len(long_runs))
    for a, b in long_runs[:12]:
        print('  native f=%d..%d (%d frames)' % (a, b, b - a + 1))
    # the pace along the route: native frames per reference frame point and per VBlank, by 1000-frame segments,
    # measured between pairs where the native state CHANGES (within a run of equal states every native frame pairs with
    # the run's first reference point, which says nothing about pace)
    keyf = {int(p['f']): key_of(p, full) for p in pc}
    changes = [(f, j) for f, j in pairs if keyf.get(f - 1) != keyf.get(f)]
    print('pace (per 1000 native frames, between state changes): reference frame points, VBlanks')
    for seg in range(0, len(pc), 1000):
        seg_pairs = [(f, j) for f, j in changes if seg <= f < seg + 1000]
        if len(seg_pairs) < 2:
            continue
        (f0, j0), (f1, j1) = seg_pairs[0], seg_pairs[-1]
        v0, v1 = int(ref[j0].get('v', 0)), int(ref[j1].get('v', 0))
        print('  native f=%5d..%5d: %5d frames -> %5d reference points, %5d VBlanks (%d state changes)' % (
            f0, f1, f1 - f0, j1 - j0, v1 - v0, len(seg_pairs)))
    # the reference's lag frames: a VBlank with no frame point since the previous VBlank
    lag = 0
    prev_f = None
    for v in vbl:
        f = int(v.get('f', 0))
        if prev_f is not None and f == prev_f and f > 0:
            lag += 1
        prev_f = f
    print('reference lag frames (VBlanks with no frame point since the previous one, after the first): %d of %d' % (
        lag, len(vbl)))
    Path(pairs_path).write_text(''.join('%d %d\n' % pr for pr in pairs), encoding='utf-8')
    print('pairs -> %s' % pairs_path)


def dumps(pairs_path, pc_dir, ref_dir, max_pairs=None):
    pairs = [tuple(map(int, ln.split())) for ln in open(pairs_path) if ln.strip()]
    pc_dir, ref_dir = Path(pc_dir), Path(ref_dir)
    diff_count = Counter()
    used = 0
    cg_eq = oam_eq = 0
    for f, j in pairs:
        pw, rw = pc_dir / ('f%05u.wram.bin' % f), ref_dir / ('r%05u.wram.bin' % j)
        if not (pw.exists() and rw.exists()):
            continue
        a, b = pw.read_bytes(), rw.read_bytes()
        for i in range(min(len(a), len(b))):
            if a[i] != b[i]:
                diff_count[i] += 1
        for part in ('cgram', 'oam'):
            pa, ra = pc_dir / ('f%05u.%s.bin' % (f, part)), ref_dir / ('r%05u.%s.bin' % (j, part))
            if pa.exists() and ra.exists() and pa.read_bytes() == ra.read_bytes():
                if part == 'cgram':
                    cg_eq += 1
                else:
                    oam_eq += 1
        used += 1
        if max_pairs and used >= max_pairs:
            break
    print('pairs with both dumps: %d; CGRAM equal at %d, OAM equal at %d' % (used, cg_eq, oam_eq))
    always = sorted(a for a, c in diff_count.items() if c == used)
    some = sorted((a for a, c in diff_count.items() if c < used), key=lambda a: -diff_count[a])
    print('WRAM addresses differing at every pair: %d; at some pairs: %d' % (len(always), len(some)))

    def ranges(addrs):
        out = []
        for a in addrs:
            if out and a == out[-1][1] + 1:
                out[-1][1] = a
            else:
                out.append([a, a])
        return ', '.join('$%05X' % a if a == b else '$%05X-$%05X' % (a, b) for a, b in out)
    print('  every pair: ' + ranges(always)[:2000])
    print('  some pairs (most often first): ' + ', '.join('$%05X x%d' % (a, diff_count[a]) for a in some[:80]))


if __name__ == '__main__':
    if sys.argv[1] == 'hashes':
        hashes(sys.argv[2], sys.argv[3], sys.argv[4])
    elif sys.argv[1] == 'dumps':
        dumps(sys.argv[2], sys.argv[3], sys.argv[4], int(sys.argv[5]) if len(sys.argv) > 5 else None)
    else:
        sys.exit(__doc__)
