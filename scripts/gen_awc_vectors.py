#!/usr/bin/env python3
"""Generate test vectors for the native awc-container decoder.

usage: python3 -I scripts/gen_awc_vectors.py SAMPLE_STREAM SAMPLE_OUTPUT OUTDIR

SAMPLE_STREAM  a real input stream of the stage (a prefix is fine; starts with the 16-byte signature)
SAMPLE_OUTPUT  the real, verified output of the original tool for the first records of that stream
OUTDIR         where NAME.in / NAME.out / err-*.in / unsup-*.in are written

Real cases copy whole records from the sample; the expected output is the original tool's real output (every block of it
carries a CRC-32C that matches). Crafted cases use only raw inner blocks, so no Opus model is involved; their expected
output is computed here from the container rules and is checked against the original Windows tool
(scripts/run_awc_oracle.sh). Very large real cases are written as symbolic links to the sample files.
"""
import os, struct, sys, json

SAMPLE, SAMPLE_OUT, OUT = sys.argv[1:4]
os.makedirs(OUT, exist_ok=True)
SIG = b'OPUSBLR3' + bytes.fromhex('abd762862e9239ca')
END = bytes(32)


def _table():
    t = []
    for i in range(256):
        c = i
        for _ in range(8): c = (c >> 1) ^ 0x82F63B78 if c & 1 else c >> 1
        t.append(c)
    return t
_T = _table()


def crc32c(b):
    c = 0xFFFFFFFF
    for x in b: c = _T[(c ^ x) & 0xFF] ^ (c >> 8)
    return c ^ 0xFFFFFFFF


try:                                    # fast path when available
    import zlib  # noqa: F401
except ImportError:
    pass


def hdr(*v): return struct.pack('<8I', *v)


def raw_block(d): return hdr(1, len(d), len(d), crc32c(d), 0, 0, 0, 0) + d


def inner_raw(d, mib=0):
    """the inner block of a dedup record when the inner data is stored raw: header + payload"""
    return hdr(1 | (mib << 8), len(d), len(d), crc32c(d), 0, 0, 0, 0) + d


def dedup_block(inner, entries, final, I=None, T=None, A=None, crc=None, E=None, inner_bytes=None):
    """a kind-3 record. entries = list of (offset, size, id); final = the expected output bytes of the block"""
    ib = inner_raw(inner) if inner is not None else b''
    if inner_bytes is not None: ib = inner_bytes
    ent = b''.join(struct.pack('<QQ', off | (size << 32), i) for off, size, i in entries)
    body = ib + ent
    return hdr(3, len(final) if A is None else A, len(body) if T is None else T,
               crc32c(final) if crc is None else crc,
               (len(inner) if inner is not None else 0) if I is None else I,
               len(ent) if E is None else E, 0, 0) + body


class Dedup:
    """model of the dedup rules, used to compute the expected output of crafted dedup records"""
    def __init__(self): self.defs = []

    def block(self, inner, entries):
        out = bytearray(); prev = 0
        for off, size, i in entries:
            out += inner[prev:off]
            if i == 0:
                d = inner[off:off + size]; out += d; self.defs.append(d); prev = off + size
            else:
                out += self.defs[i - 1]; prev = off
        out += inner[prev:]
        return bytes(out)


cases = {}


def put(name, data, exp=None):
    open(os.path.join(OUT, name + '.in'), 'wb').write(data)
    if exp is not None: open(os.path.join(OUT, name + '.out'), 'wb').write(exp)
    cases[name] = (len(data), None if exp is None else len(exp))


def link(name, target, suffix):
    p = os.path.join(OUT, name + suffix)
    if os.path.lexists(p): os.remove(p)
    os.symlink(os.path.abspath(target), p)
    cases[name] = ('symlink', suffix)


def rnd(n, s):
    out = bytearray(); x = (s * 2654435761 + 1) & 0xFFFFFFFF
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF; out.append((x >> 16) & 0xFF)
    return bytes(out)


# ------------------------------------------------------------------ simple raw streams
d1, d2, d3 = rnd(300, 1), rnd(5000, 2), b'x'
put('empty', SIG + END, b'')
put('raw-one', SIG + raw_block(d1) + END, d1)
put('raw-three', SIG + raw_block(d1) + raw_block(d2) + raw_block(d3) + END, d1 + d2 + d3)
put('raw-large', SIG + raw_block(rnd(3 << 20, 3)) + END, rnd(3 << 20, 3))

# ------------------------------------------------------------------ dedup records with raw inner data
a = rnd(4096, 11); b_ = rnd(8192, 12); c_ = rnd(2048, 13)
inner1 = rnd(100, 21) + a + rnd(50, 22) + b_ + rnd(30, 23)
off_a = 100; off_b = 100 + 4096 + 50
ent1 = [(off_a, 4096, 0), (off_b, 8192, 0)]
dd = Dedup(); out1 = dd.block(inner1, ent1)
put('dedup-defs-only', SIG + dedup_block(inner1, ent1, out1) + END, out1)

# a reference to an earlier definition in the same block: entry offset = position of the gap end in inner coordinates
inner2 = rnd(64, 31) + a + rnd(40, 32)
ent2 = [(64, 4096, 0), (64 + 4096, 4096, 1)]         # define a, then reference definition 1 right after it
dd = Dedup(); out2 = dd.block(inner2, ent2)
put('dedup-ref-same-block', SIG + dedup_block(inner2, ent2, out2) + END, out2)

# across blocks: block 2 holds only references (I = 0)
dd = Dedup(); o1 = dd.block(inner1, ent1)
entr = [(0, 8192, 2), (0, 4096, 1)]
o2 = dd.block(b'', entr)
blk2 = dedup_block(None, entr, o2)
put('dedup-refs-only-block', SIG + dedup_block(inner1, ent1, o1) + blk2 + END, o1 + o2)

# a reference after a literal gap, plus a trailing literal
inner3 = rnd(500, 41)
ent3 = [(200, 64, 0)]
dd3 = Dedup(); o3 = dd3.block(inner3, ent3)
put('dedup-gap-and-tail', SIG + dedup_block(inner3, ent3, o3) + END, o3)

# mixed: raw record, dedup, raw, dedup with references to the first one
dd = Dedup(); m1 = dd.block(inner1, ent1)
inner4 = rnd(60 + 2048 + 30, 51); ent4 = [(60, 2048, 0)]
m2 = dd.block(inner4, ent4)
inner5 = rnd(70, 61)
ent5 = [(10, 8192, 2), (10, 4096, 1)]     # references to definitions 2 and 1 (1-based) after a 10 byte gap
m3 = dd.block(inner5, ent5)
put('mixed-records', SIG + raw_block(d1) + dedup_block(inner1, ent1, m1) + raw_block(d3) + dedup_block(inner4, ent4, m2) + dedup_block(inner5, ent5, m3) + END, d1 + m1 + d3 + m2 + m3)

# ------------------------------------------------------------------ real records
data = open(SAMPLE, 'rb').read()
assert data[:16] == SIG
recs = []; p = 16
while p + 32 <= len(data):
    h = struct.unpack_from('<8I', data, p); kind = h[0] & 0xFF
    if kind == 0: break
    if kind == 1: ln = h[1]; e = p + 32 + ln; A = ln
    elif kind == 3: A = h[1]; e = p + 32 + h[2]
    else: raise SystemExit('unexpected kind %d at %d' % (kind, p))
    if e > len(data): break
    recs.append((p, e, A)); p = e
print('real records', len(recs))
outsz = os.path.getsize(SAMPLE_OUT)
sums = [0]
for r in recs: sums.append(sums[-1] + r[2])
ok_recs = max(i for i in range(len(sums)) if sums[i] <= outsz)
print('records with ground truth:', ok_recs, 'output bytes', sums[ok_recs])


def real(n, name, big=False):
    start, end = 16, recs[n - 1][1]
    inp = SIG + data[start:end] + END
    exp_len = sums[n]
    open(os.path.join(OUT, name + '.in'), 'wb').write(inp)
    with open(SAMPLE_OUT, 'rb') as f, open(os.path.join(OUT, name + '.out'), 'wb') as o:
        left = exp_len
        while left:
            b = f.read(min(left, 1 << 24)); o.write(b); left -= len(b)
    cases[name] = (len(inp), exp_len)


real(1, 'real-raw-record')
real(2, 'real-first-2')
real(4, 'real-first-4')
real(8, 'real-first-8')

# ------------------------------------------------------------------ failures (raw and dedup structure)
good = SIG + raw_block(d1) + END
put('err-bad-signature', b'OPUSBLR9' + good[8:])
put('unsup-signature-1', b'OPUSBLR1' + good[8:])
put('unsup-signature-2', b'OPUSBLR2' + good[8:])
put('err-trunc-signature', good[:10])
put('err-no-end-marker', SIG + raw_block(d1))
put('err-trailing-byte', good + b'\0')
put('err-trunc-header', SIG + raw_block(d1)[:20])
put('err-trunc-body', SIG + raw_block(d1)[:32 + 100])
x = bytearray(raw_block(d1)); x[12] ^= 1
put('err-raw-crc', SIG + bytes(x) + END)
put('err-raw-h1-ne-h2', SIG + hdr(1, 300, 299, crc32c(d1), 0, 0, 0, 0) + d1 + END)
put('err-raw-length-zero', SIG + hdr(1, 0, 0, 0, 0, 0, 0, 0) + END)
put('err-raw-nonzero-reserved', SIG + hdr(1, 300, 300, crc32c(d1), 1, 0, 0, 0) + d1 + END)
put('err-unknown-kind', SIG + hdr(9, 300, 300, crc32c(d1), 0, 0, 0, 0) + d1 + END)
put('unsup-unwrapped-solid', SIG + hdr(2, 300, 300, 0, 0, 0, 0, 0) + d1 + END)
# dedup structure
dd = Dedup(); od = dd.block(inner1, ent1)
okb = dedup_block(inner1, ent1, od)
x = bytearray(okb); x[12] ^= 1;                    put('err-dedup-final-crc', SIG + bytes(x) + END)
put('err-dedup-A-wrong', SIG + dedup_block(inner1, ent1, od, A=len(od) + 1) + END)
put('err-dedup-T-wrong', SIG + dedup_block(inner1, ent1, od, T=len(okb) - 32 + 16) + END)
put('err-dedup-I-wrong', SIG + dedup_block(inner1, ent1, od, I=len(inner1) + 1) + END)
put('err-dedup-E-not-multiple', SIG + dedup_block(inner1, ent1, od, E=31, T=None) + END)
put('err-dedup-forward-reference', SIG + dedup_block(rnd(100, 71), [(0, 64, 1)], rnd(64, 72)) + END)
put('err-dedup-reference-size', SIG + dedup_block(inner1, ent1, od) + dedup_block(b'', [(0, 8000, 2)], bytes(8000)) + END)
put('err-dedup-entry-beyond-inner', SIG + dedup_block(inner3, [(480, 64, 0)], rnd(500, 1)) + END)
put('err-dedup-entry-size-below-64', SIG + dedup_block(inner3, [(10, 63, 0)], inner3) + END)
put('err-dedup-entries-unordered', SIG + dedup_block(inner1, [(off_b, 8192, 0), (off_a, 4096, 0)], od) + END)
put('err-dedup-inner-crc', SIG + dedup_block(inner1, ent1, od, inner_bytes=inner_raw(inner1)[:12] + b'\0\0\0\0' + inner_raw(inner1)[16:]) + END)


# ------------------------------------------------------------------ corrupted real solid records (record 1 is a dedup record with a solid inner block)
r1 = recs[1]
rec = bytearray(data[r1[0]:r1[1]])
inner_off = 32                                   # inner header follows the outer header
i = struct.unpack_from('<8I', rec, inner_off)
P, i6 = i[2], i[6]
pay0 = inner_off + 32                            # payload start: layout (i6 bytes) then the Opus archive


def fix_payload_crc(b):
    struct.pack_into('<I', b, inner_off + 28, crc32c(bytes(b[pay0:pay0 + P])))
    return b


x = bytearray(rec); x[pay0 + i6 + 1000] ^= 0x10
put('err-solid-payload-crc', SIG + bytes(x) + END)                      # stored payload checksum no longer matches
x = fix_payload_crc(bytearray(rec)); x[pay0 + i6 + 5000] ^= 0x01; fix_payload_crc(x)
put('err-solid-archive-corrupt', SIG + bytes(x) + END)                  # corrupted Opus archive, payload checksum repaired
x = bytearray(rec); x[pay0 + 40] ^= 0x01; fix_payload_crc(x)
put('err-solid-layout-corrupt', SIG + bytes(x) + END)                   # corrupted layout, payload checksum repaired
put('err-solid-truncated', SIG + bytes(rec)[:pay0 + P // 2] + END)

json.dump(cases, open(os.path.join(OUT, 'index.json'), 'w'), indent=0)
print('wrote', len(cases), 'cases to', OUT)
