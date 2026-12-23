#!/usr/bin/env python3 -I
"""Generate test vectors for the `delta` decoder spec (docs/specs/delta.md).
usage: gen_delta_vectors.py <outdir> <oracle-binary> [real-arc06.rz.out real-arc05.rz.out]
Expected outputs come from the reference decoder (the oracle); this script only builds encoded inputs."""
import hashlib, os, random, struct, subprocess, sys

out, oracle = sys.argv[1], sys.argv[2]
real = sys.argv[3:]
os.makedirs(out, exist_ok=True)
rnd = random.Random(20261221)
u32 = lambda x: struct.pack('<I', x)

def block(data, tables):
    """tables: list of (skip, N, immutable_mask, rows)"""
    ts = b''.join(u32(t[0]) for t in tables)
    ty = b''.join(u32((1 << t[1]) | t[2]) for t in tables)
    rw = b''.join(u32(t[3]) for t in tables)
    return u32(len(data)) + u32(4 * len(tables)) + ts + ty + rw + data

def rb(n): return bytes(rnd.getrandbits(8) for _ in range(n))

cases = {}
cases['empty'] = b''
cases['no-tables'] = block(rb(1000), [])
cases['empty-block'] = block(b'', [])
cases['n0-table'] = block(rb(50), [(7, 0, 0, 5)])
def tbl(name, N, mask, rows, skip=0, pre=0, post=0):
    cases[name] = block(rb(pre + skip + N * rows + post), [(skip, N, mask, rows)])
tbl('all-diffed-n1', 1, 0, 300)
tbl('all-diffed-n2', 2, 0, 500)
tbl('all-diffed-n4', 4, 0, 400, skip=3, post=9)
tbl('all-diffed-n8', 8, 0, 100)
tbl('all-immutable-n3', 3, 0b111, 200)
tbl('mixed-n6', 6, 0b001101, 300, skip=5)
tbl('mixed-n5-imm-high', 5, 0b11000, 123)
tbl('mixed-n30', 30, 0x2AAAAAAA & ((1 << 30) - 1), 40)
tbl('n30-all-diffed', 30, 0, 40)
tbl('rows0', 4, 0b0101, 0, skip=2, post=4)
tbl('rows1', 4, 0b0101, 1)
tbl('rows2-n3-mixed', 3, 0b010, 2)
# carry propagation: 4-byte little-endian counters whose bytes overflow
rows = 64
data = bytearray()
for r in range(rows): data += bytes([0xFF, 0xFF, 0x00, 0x80])   # every row adds with carry through columns 0,1,2
cases['carry-chain'] = block(bytes(data), [(0, 4, 0, rows)])
data = bytearray()
for r in range(rows): data += bytes([0xFF, 0x01, 0xFF, 0xFF, 0xFF, 0xFF])
cases['carry-break-by-immutable'] = block(bytes(data), [(0, 6, 0b000100, rows)])
# several tables per block, with skips, plus several blocks
d = rb(11 + 4 * 50 + 6 + 3 * 70 + 13)
cases['multi-table'] = block(d, [(11, 4, 0b0010, 50), (6, 3, 0, 70)])
cases['multi-block'] = (block(rb(4 * 30), [(0, 4, 0, 30)]) + block(rb(9), []) + block(rb(5 + 7 * 20 + 2), [(5, 7, 0b1001001, 20)]))
cases['big-block'] = block(rb(3 * 1000 * 1000), [(0, 12, 0b000011110000, 200000), (10, 3, 0, 100000)])
# error cases
good = block(rb(4 * 30), [(0, 4, 0, 30)])
errs = {
    'err-truncated-header': good[:2],
    'err-truncated-descriptor': good[:12],
    'err-truncated-data': good[:-5],
    'err-tablesize-not-mult4': u32(10) + u32(6) + bytes(100),
    'err-table-beyond-data': block(rb(20), [(0, 4, 0, 30)]),
    'err-n-too-large': block(rb(400), [(0, 31, 0, 1)]),
}
with open(os.path.join(out, 'MANIFEST.sha256'), 'w') as mf:
    def emit(name, enc, expect=True):
        open(os.path.join(out, name + '.in'), 'wb').write(enc)
        if expect:
            r = subprocess.run([oracle], input=enc, capture_output=True, check=True)
            open(os.path.join(out, name + '.out'), 'wb').write(r.stdout)
            mf.write('%s  %s.out\n' % (hashlib.sha256(r.stdout).hexdigest(), name))
        else:
            mf.write('%s  %s.in (must fail)\n' % (hashlib.sha256(enc).hexdigest(), name))
    for k, v in cases.items(): emit(k, v)
    for k, v in errs.items(): emit(k, v, expect=False)
    if len(real) >= 1:
        emit('real-arc06', open(real[0], 'rb').read())
    if len(real) >= 2:   # first blocks of the big one, cut at a block boundary near 48 MB
        src = open(real[1], 'rb'); acc = b''
        while len(acc) < 48 * 1024 * 1024:
            h = src.read(8); ds, ts = struct.unpack('<II', h)
            acc += h + src.read(3 * ts + ds)
        emit('real-arc05-head', acc)
print('cases:', len(cases) + len(errs) + len(real) - (1 if len(real) > 2 else 0))
