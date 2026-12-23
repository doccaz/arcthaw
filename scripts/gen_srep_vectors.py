#!/usr/bin/env python3 -I
"""Build crafted srep test streams (docs/specs/srep.md). Each case is planned as a target output plus copy records;
the encoder side here is test tooling only. usage: gen_srep_vectors.py <outdir>
Outputs NAME.in (stream) and NAME.out (target). The real decoder is used afterwards as an independent check (see check_srep_vectors.sh)."""
import os, random, struct, sys
out = sys.argv[1]; os.makedirs(out, exist_ok=True)
rnd = random.Random(20261221)
HDR = struct.pack('<IIII', 0x26351817, 0x50455253, 0x103, 0)

def rb(n): return bytes(rnd.getrandbits(8) for _ in range(n))

def build(blocks, hdr=HDR):
    """blocks: list of (target_bytes, records) where records = [(s_abs, d_abs, L)] with s inside this block.
    Records are emitted in the block of their source, sorted by s."""
    o = 0; stream = hdr; target = b''.join(b for b, _ in blocks)
    # destination ranges
    dest = []
    for bt, recs in blocks:
        for (s, d, L) in recs: dest.append((d, L))
    dest.sort()
    for i in range(len(dest) - 1): assert dest[i][0] + dest[i][1] <= dest[i+1][0], 'overlapping destinations'
    O = 0
    for bt, recs in blocks:
        recs = sorted(recs); cur = O; desc = b''
        for (s, d, L) in recs:
            assert O <= s and s + L <= O + len(bt) and d > s
            desc += struct.pack('<IQI', s - cur, d - s, L); cur = s
        lit = bytearray(); end = O + len(bt)
        for p in range(O, end):
            if not any(dd <= p < dd + LL for dd, LL in dest): lit.append(target[p])
        stream += struct.pack('<IIIIIII', len(lit), len(bt), len(desc), 0, 0, 0, 0) + desc + bytes(lit)
        O = end
    return stream, target

def plant(target, s, d, L):
    """make target[d:d+L] equal the sequential copy of target[s:...] (handles overlap)."""
    t = bytearray(target)
    for i in range(L): t[d + i] = t[s + i]
    return bytes(t)

cases = {}
def case(name, sizes, recs):
    """sizes: block sizes; recs: [(s,d,L)] absolute."""
    total = sum(sizes); t = rb(total)
    for (s, d, L) in sorted(recs, key=lambda r: r[1]): t = plant(t, s, d, L)
    blocks = []; O = 0
    for sz in sizes:
        blocks.append((t[O:O+sz], [r for r in recs if O <= r[0] < O + sz])); O += sz
    cases[name] = build(blocks)

cases['header-only'] = (HDR, b'')
cases['one-block-literals'] = build([(rb(5000), [])])
case('copy-same-block', [4000], [(100, 2000, 500)])
case('run-x1', [3000], [(10, 11, 1500)])
case('run-x3', [3000], [(10, 13, 1500)])
case('overlap-x-lt-len', [3000], [(100, 150, 400)])
case('gap-zero-two-dests', [6000], [(0, 1000, 300), (0, 3000, 300)])
case('two-dests-same-source-range', [6000], [(200, 2000, 600), (200, 4000, 600)])
case('dest-next-block', [3000, 3000], [(500, 3500, 700)])
case('dest-far-future', [2000, 2000, 2000, 2000, 2000], [(100, 8100, 800), (900, 6500, 100)])
case('chained-copy', [6000], [(100, 2000, 400), (2100, 4000, 200)])      # second source lies inside the first destination
case('chained-copy-across-blocks', [3000, 3000, 3000], [(100, 3200, 400), (3300, 6500, 200)])
case('last-block-short', [4096, 4096, 10], [(50, 4200, 100), (4300, 8195, 5)])
case('tiny-blocks', [7, 5, 3, 1], [(1, 9, 3)])
case('dest-at-block-end', [2000, 2000], [(10, 1500, 500), (2010, 3000, 1000)])
case('dest-at-block-start', [2000, 2000], [(10, 2000, 500)])
case('many-records', [60000], [(i * 200 + 5, i * 200 + 5 + 30000, 150) for i in range(100)])
case('max-run', [20000], [(0, 1, 19999)])
for name, (stream, target) in cases.items():
    open(os.path.join(out, name + '.in'), 'wb').write(stream)
    open(os.path.join(out, name + '.out'), 'wb').write(target)
print(len(cases), 'crafted cases')
