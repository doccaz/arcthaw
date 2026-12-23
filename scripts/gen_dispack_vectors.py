#!/usr/bin/env python3 -I
"""Generate test vectors for the dispack070 decoder spec (docs/specs/dispack070.md) from one real stage pair.
usage: gen_dispack_vectors.py <outdir> <stage-input (delta output)> <stage-expected-output (concatenated files)>"""
import os, struct, sys
out, inp, exp = sys.argv[1:4]
os.makedirs(out, exist_ok=True)
d = open(inp, 'rb').read(); e = open(exp, 'rb').read()
bs = struct.unpack('<I', d[:4])[0]
items = []   # (start, end, outsize)
p = 4
while p < len(d):
    tag = struct.unpack('<I', d[p:p+4])[0]
    if tag == 0xc71b3ae2:
        o, c = struct.unpack('<II', d[p+4:p+12]); q = p + 12 + c; items.append((p, q, o))
    elif tag == 0xc71b3ae1:
        l = struct.unpack('<I', d[p+4:p+8])[0]; q = p + 8 + l; items.append((p, q, l))
    else:
        q = p + bs; items.append((p, q, bs))
    p = q
assert p == len(d) and sum(i[2] for i in items) == len(e), (p, len(d), sum(i[2] for i in items), len(e))
def w(name, enc, exp=None):
    open(os.path.join(out, name + '.in'), 'wb').write(enc)
    if exp is not None: open(os.path.join(out, name + '.out'), 'wb').write(exp)
firstpacked = next(i for i, it in enumerate(items) if d[it[0]:it[0]+4] == struct.pack('<I', 0xc71b3ae2))
stored = next(i for i, it in enumerate(items) if d[it[0]:it[0]+4] == struct.pack('<I', 0xc71b3ae1))
counts = sorted({0, 1, 10, firstpacked, firstpacked + 1, firstpacked + 2, stored, stored + 1, 100, 200, len(items)})
for n in counts:
    end = items[n-1][1] if n else 4
    w('real-arc06-prefix-%d' % n, d[:end], e[:sum(i[2] for i in items[:n])])
w('empty', b'', b'')
w('header-only', d[:4], b'')
# error cases
pk = items[firstpacked]
def mod(buf, off, val): b = bytearray(buf); b[off:off+4] = struct.pack('<I', val); return bytes(b)
e1 = d[:pk[1]]
errs = {
    'err-truncated-blocksize': d[:2],
    'err-truncated-tag': d[:4 + 2],
    'err-truncated-raw': d[:4 + 100],
    'err-truncated-packed': d[:pk[0] + 30],
    'err-truncated-packed-tail': d[:pk[1] - 1],
    'err-bad-magic': d[:4] + struct.pack('<I', 0xc71b3ae3) + d[8:pk[0]],
    'err-outsize-plus1': mod(e1, pk[0] + 4, items[firstpacked][2] + 1),
    'err-outsize-minus1': mod(e1, pk[0] + 4, items[firstpacked][2] - 1),
    'err-compsize-mismatch': mod(e1, pk[0] + 8, struct.unpack('<I', e1[pk[0]+8:pk[0]+12])[0] - 1),
    'err-blocksize-zero': mod(d[:pk[0]], 0, 0),
    'err-sizes-sum': mod(e1, pk[0] + 12, struct.unpack('<I', e1[pk[0]+12:pk[0]+16])[0] + 1),
}
for k, v in errs.items(): w(k, v)
print(len(items), 'items;', len(counts) + 2 + len(errs), 'cases')
