#!/usr/bin/env python3 -I
"""Assemble the srep test-vector directory from crafted cases and real streams cut at block boundaries.
usage: collect_srep_vectors.py <vec dir (crafted/, errs/, srepx/*.in/.oracle)> <arc05 srep input> <arc05 expected output> <outdir>"""
import os, shutil, struct, sys
srepx, arc05in, arc05out, out = sys.argv[1:5]
os.makedirs(out, exist_ok=True)
def put(name, enc, exp=None, fail=False):
    open(os.path.join(out, name + '.in'), 'wb').write(enc)
    if exp is not None: open(os.path.join(out, name + '.out'), 'wb').write(exp)
    if fail: open(os.path.join(out, name + '.fail'), 'wb').write(b'')
for f in sorted(os.listdir(os.path.join(srepx, 'crafted'))):
    if f.endswith('.in'): n = f[:-3]; put(n, open(os.path.join(srepx, 'crafted', f), 'rb').read(), open(os.path.join(srepx, 'crafted', n + '.out'), 'rb').read())
E_ = os.path.join(srepx, 'errs')
def err(n, src): put('err-' + n, open(os.path.join(E_, src + '.in'), 'rb').read())
for n, src in [('badmagic', 'e-badmagic'), ('ver1', 'e-ver1'), ('ver2', 'e-ver2'), ('ver4', 'e-ver4'), ('ver5', 'e-ver5'), ('b-too-big', 'e-b-too-big'),
               ('desc-not-mult16', 'e-desc-not-mult16'), ('dest-overlap', 'e-dest-overlap'), ('s-out-of-block', 'e-s-out-of-block'),
               ('s-plus-len-past-block', 'e-s+L-past-block'), ('x0', 'e-x0'), ('len0', 'e-len0'), ('straddle', 's-straddle'),
               ('literal-count-mismatch', 'e-lit-count-mismatch'), ('truncated-literals', 'e-truncated-literals')]:
    err(n, src)
rd = lambda n: open(os.path.join(E_, n), 'rb').read()
put('header-extra-bytes', rd('e-extra-header-bytes.in'), os.urandom(0) or b'\0' * 0) if False else None
# accepted-by-real cases: extra header bytes, nonzero ignored fields, W12 nonzero, terminator then data
def ok_with_lit(name, src):
    enc = rd(src + '.in'); real = rd(src + '.real'); put(name, enc, real)
ok_with_lit('header-extra-bytes', 'e-extra-header-bytes'); ok_with_lit('ignored-header-fields', 'e-hdr-field3-nonzero'); ok_with_lit('w12-nonzero-no-records', 'e-w12-nonzero')
ok_with_lit('two-plain-blocks', 's-two-blocks-ok'); ok_with_lit('terminator-then-data', 'e-zero-block-then-data')
put('pending-at-end', rd('e-pending-at-end.in'), rd('e-pending-at-end.real'), fail=True)
put('xhuge-pending', rd('s-xhuge.in'), rd('s-xhuge.real'), fail=True)
# real streams
def blocks(d):
    magic, sig, w8, w12 = struct.unpack('<IIII', d[:16]); hb = (((w8 >> 24) + 0x10) & 0xff) + 0xc; p = 16 + ((w8 >> 16) & 0xff); ends = []
    while p + hb <= len(d):
        a, b, c = struct.unpack('<III', d[p:p+12])
        if p + hb + a + c > len(d): break
        p += hb + a + c; ends.append((p, b))
    return ends
def prefix(name, d, nblk, expected, fail=False):
    e = blocks(d); end = e[nblk - 1][0]; o = sum(b for _, b in e[:nblk])
    put(name, d[:end], expected[:o], fail)
for tag, fn in (('arc04', 'arc04'), ('arc03', 'arc03')):
    d = open(os.path.join(srepx, fn + '.in'), 'rb').read(); o = open(os.path.join(srepx, fn + '.oracle'), 'rb').read()
    for k in (1, 8): prefix('real-%s-%d-blocks' % (tag, k), d, k, o)
d = open(os.path.join(srepx, 'arc02.in'), 'rb').read(); o = open(os.path.join(srepx, 'arc02.oracle'), 'rb').read()
prefix('real-arc02-20-blocks-pending', d, 20, o, fail=True)
d5 = open(arc05in, 'rb').read(); o5 = open(arc05out, 'rb').read()
for k in (35, 50): prefix('real-arc05-%d-blocks' % k, d5, k, o5)
put('real-arc05-full', d5, o5)
print(len(os.listdir(out)), 'files')
