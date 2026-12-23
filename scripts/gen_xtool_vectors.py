#!/usr/bin/env python3
"""Generate test vectors for the native xtool-container decoder.

usage: python3 -I scripts/gen_xtool_vectors.py STAGE_IN STAGE_OUT OUTDIR

STAGE_IN  is a real captured xtool stream (the input of the stage), STAGE_OUT the real output of the original
tool on it. Small cases are cut out of those two files: stream records are copied verbatim, while the raw
"gap" and "tail" bytes between streams are replaced by short deterministic filler (their content is
passed through untouched, so any bytes are valid). The expected output of every case is built from the
original tool's real output for each stream.

Files written: NAME.in / NAME.out (must decode and match), err-*.in (must fail), unsup-*.in (the decoder is
allowed to refuse these, and the test treats refusal as a pass).
"""
import json, os, struct, sys, collections

STAGE_IN, STAGE_OUT, OUT = sys.argv[1:4]
os.makedirs(OUT, exist_ok=True)
fi = open(STAGE_IN, 'rb')
fo = open(STAGE_OUT, 'rb')
size_in = os.path.getsize(STAGE_IN)

# ---------------------------------------------------------------- index of the real stream
fi.seek(0)
HDR = fi.read(31)               # file header: magic, depth, method, resources, dedup flag, compressed byte
assert HDR[:4] == b'XTL0' and HDR[-1] == 0
streams = []                    # all streams of the capture, in order
chunks = []
outpos = 0
while True:
    start = fi.tell()
    try:
        c, sc = struct.unpack('<ii', fi.read(8))
        if sc < 0:
            break
        bs, = struct.unpack('<q', fi.read(8))
        hs = [struct.unpack('<BiiiBi', fi.read(18)) for _ in range(sc)]
        pay = fi.tell()
        fi.seek(bs, 1)
        gaps = []
        for _ in hs:
            g, = struct.unpack('<I', fi.read(4)); gaps.append(g); fi.seek(g, 1)
        t, = struct.unpack('<I', fi.read(4)); tpos = fi.tell(); fi.seek(t, 1)
    except struct.error:
        break
    if fi.tell() > size_in:
        break
    p, o = pay, outpos
    first = len(streams)
    for h, g in zip(hs, gaps):
        o += g
        streams.append(dict(kind=h[0], old=h[1], new=h[2], res=h[3], codec=h[4], opt=h[5], pay=p, out=o))
        p += h[2]; o += h[1]
    chunks.append(dict(first=first, n=sc, outstart=outpos, tail_out=o, tail=t))
    outpos = o + t
print('real streams indexed:', len(streams), 'in', len(chunks), 'chunks')


def rd_in(off, n):
    fi.seek(off); return fi.read(n)


def rd_out(off, n):
    fo.seek(off); return fo.read(n)


def filler(n, seed):
    out = bytearray(); x = (seed * 2654435761 + 12345) & 0xFFFFFFFF
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF
        out.append((x >> 16) & 0xFF)
    return bytes(out)


class S:
    """one stream of a crafted chunk"""
    def __init__(self, st, gap=0, seed=0):
        self.h = (st['kind'], st['old'], st['new'], st['res'], st['codec'], st['opt'])
        self.payload = rd_in(st['pay'], st['new'])
        self.expect = rd_out(st['out'], st['old'])
        self.gap = filler(gap, seed)


def chunk(ss, tail=0, seed=0, count_override=None, nested=False):
    """returns (input bytes, expected output bytes) for one chunk"""
    tailb = filler(tail, seed + 99)
    inp = struct.pack('<i', len(ss) if count_override is None else count_override)
    if not nested:
        inp = struct.pack('<i', 0) + inp   # resource count (only present at the top level)
    inp += struct.pack('<q', sum(s.h[2] for s in ss))
    for s in ss:
        inp += struct.pack('<BiiiBi', *s.h)
    for s in ss:
        inp += s.payload
    exp = b''
    for s in ss:
        inp += struct.pack('<I', len(s.gap)) + s.gap
        exp += s.gap + s.expect
    inp += struct.pack('<I', len(tailb)) + tailb
    exp += tailb
    return inp, exp


END = struct.pack('<ii', 0, -1)
END_MIN = struct.pack('<ii', 0, -2147483648)
cases = {}


def put(name, data, exp=None):
    open(os.path.join(OUT, name + '.in'), 'wb').write(data)
    if exp is not None:
        open(os.path.join(OUT, name + '.out'), 'wb').write(exp)
    cases[name] = (len(data), None if exp is None else len(exp))


def whole(chs, end=END):
    inp = HDR; exp = b''
    for i, e in chs:
        inp += i; exp += e
    return inp + end, exp


def is_pf(s): return (s['opt'] & 7) == 2
def is_zl(s): return (s['opt'] & 7) == 0


# ---------------------------------------------------------------- simple structure cases
put('empty', HDR + END, b'')
put('empty-intmin', HDR + END_MIN, b'')
i, e = chunk([], tail=1000, seed=1);   put('tail-only', *whole([(i, e)]))
i, e = chunk([], tail=0);              put('tail-zero', *whole([(i, e)]))
i, e = chunk([], tail=3 << 20, seed=2); put('tail-3mib', *whole([(i, e)]))
i, e = chunk([], tail=5, seed=3)
put('two-empty-chunks', *whole([(i, e), (i, e)]))

ext_pf = [s for s in streams if s['kind'] == 1 and is_pf(s)]
zl0 = [s for s in streams if s['kind'] == 0 and is_zl(s)]
nested = [s for s in streams if s['kind'] == 2]
nested_zl = [s for s in nested if is_zl(s)]
nested_pf = [s for s in nested if is_pf(s)]
print('extended preflate', len(ext_pf), 'plain zlib', len(zl0), 'nested', len(nested), 'nested zlib', len(nested_zl))

# ---------------------------------------------------------------- single preflate streams, by size
ext_pf.sort(key=lambda s: s['new'])
pick = {'pf-smallest': ext_pf[0], 'pf-p25': ext_pf[len(ext_pf) // 4], 'pf-median': ext_pf[len(ext_pf) // 2],
        'pf-p90': ext_pf[len(ext_pf) * 9 // 10], 'pf-largest': ext_pf[-1]}
for name, st in pick.items():
    put(name, *whole([chunk([S(st)])]))
st = ext_pf[len(ext_pf) // 3]
put('pf-with-gap-and-tail', *whole([chunk([S(st, gap=17, seed=4)], tail=5, seed=4)]))
put('pf-big-gap', *whole([chunk([S(st, gap=5 << 20, seed=5)], tail=1 << 20, seed=5)]))

# ---------------------------------------------------------------- plain zlib: one per distinct option
by_opt = collections.defaultdict(list)
for s in zl0: by_opt[s['opt']].append(s)
for opt, lst in sorted(by_opt.items()):
    lst.sort(key=lambda s: s['new'])
    put('zl-opt%d' % opt, *whole([chunk([S(lst[0])])]))
big = sorted(zl0, key=lambda s: s['new'])[-1]
put('zl-largest', *whole([chunk([S(big)])]))

# ---------------------------------------------------------------- nested
nested_pf.sort(key=lambda s: s['new'])
companion = sorted(zl0, key=lambda s: s['new'])[0]   # (the original tool stalls on a chunk whose only record is nested)
for name, st in {'nest-smallest': nested_pf[0], 'nest-median': nested_pf[len(nested_pf) // 2],
                 'nest-p95': nested_pf[len(nested_pf) * 95 // 100], 'nest-largest': nested_pf[-1]}.items():
    put(name, *whole([chunk([S(st), S(companion)])]))
for k, st in enumerate(nested_zl):
    put('nest-zlib-%d' % k, *whole([chunk([S(st), S(companion)])]))


def nest_depth(payload):
    """deepest nesting level found below this nested payload (1 = payload holds plain streams only)"""
    pos = 0; depth = 1
    try:
        while True:
            sc, = struct.unpack_from('<i', payload, pos); pos += 4
            if sc < 0: break
            bs, = struct.unpack_from('<q', payload, pos); pos += 8
            hs = [struct.unpack_from('<BiiiBi', payload, pos + 18 * k) for k in range(sc)]; pos += 18 * sc
            p = pos
            for h in hs:
                if h[0] == 2:
                    depth = max(depth, 1 + nest_depth(payload[p:p + h[2]]))
                p += h[2]
            pos += bs
            for _ in hs:
                g, = struct.unpack_from('<I', payload, pos); pos += 4 + g
            t, = struct.unpack_from('<I', payload, pos); pos += 4 + t
    except struct.error:
        pass
    return depth


# No real stream nests deeper than one level, so build a two-level case from real parts: the middle stream is
# a real nested stream X (restores to a deflate stream); the outer stream holds
# [u32 len(X restored)][X restored][u32 0] as its nested output and is restored by plain zlib.
import zlib
X = nested_pf[len(nested_pf) // 4]
Xs = S(X)
gap_hdr = struct.pack('<I', X['old'])
inner = struct.pack('<i', 1) + struct.pack('<q', X['new']) + struct.pack('<BiiiBi', *Xs.h) + Xs.payload
inner += struct.pack('<I', len(gap_hdr)) + gap_hdr + struct.pack('<I', 4) + struct.pack('<I', 0)
inner += struct.pack('<i', -2147483648)
zopt = zl0[0]['opt']
lm = (zopt >> 3) & 0x7f; zc = zlib.compressobj(lm // 10, zlib.DEFLATED, -(((zopt >> 10) & 7) + 8), lm % 10)
zexp = zc.compress(Xs.expect) + zc.flush()
outer = dict(kind=2, old=len(zexp), new=len(inner), res=-1, codec=7, opt=zopt)
deep_in = struct.pack('<ii', 0, 1) + struct.pack('<q', len(inner)) + struct.pack('<BiiiBi', 2, len(zexp), len(inner), -1, 7, zopt)
deep_in += inner + struct.pack('<I', 0) + struct.pack('<I', 0)
put('nest-deep', HDR + deep_in + END, zexp)
shallow = bytearray(HDR + deep_in + END); shallow[4:8] = struct.pack('<i', 2)
put('err-depth-exceeded', bytes(shallow))

# ---------------------------------------------------------------- many streams / chunks, mixed kinds
mix = []
for ch in chunks[5:400]:
    for s in streams[ch['first']:ch['first'] + ch['n']]:
        mix.append(s)
    if len(mix) > 400: break
small = [s for s in mix if s['new'] < 200000][:60]
put('multi-60', *whole([chunk([S(s, gap=k * 7 % 40, seed=k) for k, s in enumerate(small)], tail=33, seed=6)]))
plain_small = [s for s in small if s['kind'] != 2]
three = []
for j in range(3):
    seg = plain_small[j * 8:(j + 1) * 8]
    three.append(chunk([S(s, gap=j + k % 5, seed=k + j) for k, s in enumerate(seg)], tail=j * 11, seed=j))
put('multi-3-chunks', *whole(three))
zs = sorted(zl0, key=lambda s: s['new'])
put('multi-2-chunks-zlib', *whole([chunk([S(zs[0]), S(zs[1])], tail=3, seed=1), chunk([S(zs[2]), S(zs[3])], tail=4, seed=2)]))
pfs = [s for s in ext_pf if s['new'] < 3000][:4]
put('multi-2-chunks-pf', *whole([chunk([S(pfs[0]), S(pfs[1])], tail=3, seed=1), chunk([S(pfs[2]), S(pfs[3])], tail=4, seed=2)]))
kinds_seen = {}
for s in mix:
    kinds_seen.setdefault((s['kind'], s['opt'] & 7), s)
put('mixed-kinds', *whole([chunk([S(kinds_seen[k]) for k in sorted(kinds_seen)])]))

# ---------------------------------------------------------------- trailing bytes after the end marker are ignored
i, e = chunk([S(pick['pf-p25'])])
put('trailing-garbage', HDR + i + END + filler(1000, 7), e)

# ---------------------------------------------------------------- failure cases (the original tool also fails on these)
base_i, base_e = chunk([S(pick['pf-p25'], gap=3), S(zl0[0])], tail=9)
good = HDR + base_i + END
put('err-bad-magic', b'XTL1' + good[4:])
put('err-trunc-method', good[:12])
put('err-trunc-header-end', good[:30])
put('err-trunc-chunk-header', HDR + base_i[:12])
put('err-trunc-stream-headers', HDR + base_i[:16 + 18])
put('err-trunc-payload', HDR + base_i[:16 + 36 + 100])
put('err-trunc-gap', HDR + base_i[:len(base_i) - 9 - 4 - 2])
put('err-trunc-tail', HDR + base_i[:len(base_i) - 4])
put('err-no-end-marker', HDR + base_i)
put('err-compressed-1', HDR[:-1] + b'\x01' + base_i + END)
put('err-compressed-2', HDR[:-1] + b'\x02' + base_i + END)
bad = bytearray(HDR + chunk([S(pick['pf-p25'])])[0] + END)
d = len(HDR) + 16 + 18 + pick['pf-p25']['new'] // 2     # inside the payload (data/diff part): corrupt one byte
bad[d] ^= 0xFF
put('err-corrupt-payload', bytes(bad))
# the diff part is at the end of the payload: corrupt it too
bad2 = bytearray(HDR + chunk([S(pick['pf-p25'])])[0] + END)
p_end = len(HDR) + 16 + 18 + pick['pf-p25']['new']
bad2[p_end - 4 - 2] ^= 0xFF
put('err-corrupt-diff', bytes(bad2))
# extended size field larger than the payload
bad3 = bytearray(HDR + chunk([S(pick['pf-p25'])])[0] + END)
bad3[p_end - 4:p_end] = struct.pack('<i', pick['pf-p25']['new'] + 1000)
put('err-ext-size-too-big', bytes(bad3))
bad4 = bytearray(HDR + chunk([S(pick['pf-p25'])])[0] + END)
bad4[p_end - 4:p_end] = struct.pack('<i', -5)
put('err-ext-size-negative', bytes(bad4))

# ---------------------------------------------------------------- features the real archives never use: refusal is fine
# header layout: magic(4) depth(4) method length(1) method(13) resource count(4) dedup flag(4) compressed byte(1)
assert HDR[8] == 13 and len(HDR) == 31
res_hdr = HDR[:22] + struct.pack('<i', 1) + bytes([3]) + b'abc' + struct.pack('<i', 2) + b'zz' + HDR[26:]
put('unsup-resources', res_hdr + base_i + END)
put('unsup-dedup', HDR[:26] + struct.pack('<i', 0) + HDR[30:] + base_i + END)
dup = bytearray(HDR + chunk([S(pick['pf-p25'])])[0] + END)
dup[len(HDR) + 16] = 4          # kind byte of the first stream header
put('unsup-kind-dup', bytes(dup))
oth = bytearray(HDR + chunk([S(pick['pf-p25'])])[0] + END)
oth[len(HDR) + 16 + 1 + 4 + 4 + 4] = 99      # codec byte
put('unsup-codec-index', bytes(oth))

json.dump(cases, open(os.path.join(OUT, 'index.json'), 'w'), indent=0)
print('wrote', len(cases), 'cases to', OUT)
