#!/usr/bin/env python3
"""Generate test vectors for the native xtool container decoder, video-recompressor variant (arc-04 form).

usage: python3 -I scripts/gen_xtool_bink_vectors.py BINKDIR OUTDIR

BINKDIR  a directory with the real sample: head.in (the first chunk of a real stream, a 65-byte file header with one resource,
         then the chunk), head.out (the original tool's output for it), meta.json (per stream: old, new, ext, out, bpk) and per
         stream sNNN.bpk (compressed data), sNNN.patch (zstd patch) and sNNN.dec (the real decoder's raw output)
OUTDIR   where NAME.in / NAME.out / err-*.in / unsup-*.in and bink_stub.tsv are written

Expected outputs are slices of the original tool's real output. The stand-in manifest maps the (length, CRC-32) of each stream's
compressed data to the file with the real decoder output for it, so the container layer can be tested before the decoder exists.
"""
import json, os, struct, sys, zlib

SRC, OUT = sys.argv[1:3]
os.makedirs(OUT, exist_ok=True)
meta = json.load(open(os.path.join(SRC, 'meta.json')))
head = open(os.path.join(SRC, 'head.in'), 'rb')
HDR = head.read(65)
assert HDR[:4] == b'XTL0'
# parse the real chunk 0: C, count, block size, headers
c, sc = struct.unpack('<ii', head.read(8)); bs, = struct.unpack('<q', head.read(8))
HS = [head.read(18) for _ in range(sc)]
assert sc == len(meta)
orig = open(os.path.join(SRC, 'head.out'), 'rb')
END = struct.pack('<ii', 0, -1)


def payload(i):
    n = 's%03d' % i
    return open(os.path.join(SRC, n + '.bpk'), 'rb').read() + open(os.path.join(SRC, n + '.patch'), 'rb').read() + struct.pack('<i', meta[i]['ext'])


def original(i):
    orig.seek(meta[i]['out']); return orig.read(meta[i]['old'])


def filler(n, seed):
    out = bytearray(); x = (seed * 2654435761 + 7) & 0xFFFFFFFF
    for _ in range(n):
        x = (x * 1103515245 + 12345) & 0x7FFFFFFF; out.append((x >> 16) & 0xFF)
    return bytes(out)


def chunk(ids, gaps=None, tail=0, seed=0, hdr_mod=None, pay_mod=None):
    ids = list(ids); gaps = gaps or [0] * len(ids)
    pays = [payload(i) for i in ids]
    if pay_mod: pays = [pay_mod(k, p) for k, p in enumerate(pays)]
    hs = []
    for k, i in enumerate(ids):
        h = bytearray(HS[i]); h[5:9] = struct.pack('<i', len(pays[k]))       # 'new' = payload length
        if hdr_mod: hdr_mod(k, h)
        hs.append(bytes(h))
    inp = struct.pack('<i', 0) + struct.pack('<i', len(ids)) + struct.pack('<q', sum(len(p) for p in pays)) + b''.join(hs) + b''.join(pays)
    exp = b''
    for k, i in enumerate(ids):
        g = filler(gaps[k], seed + k)
        inp += struct.pack('<I', len(g)) + g; exp += g + original(i)
    t = filler(tail, seed + 99)
    inp += struct.pack('<I', len(t)) + t; exp += t
    return inp, exp


cases = {}


def put(name, data, exp=None):
    open(os.path.join(OUT, name + '.in'), 'wb').write(data)
    if exp is not None: open(os.path.join(OUT, name + '.out'), 'wb').write(exp)
    cases[name] = (len(data), None if exp is None else len(exp))


order = sorted(range(len(meta)), key=lambda i: meta[i]['old'])
put('empty', HDR + END, b'')
for nm, i in (('single-smallest', order[0]), ('single-median', order[len(order) // 2]), ('single-p90', order[len(order) * 9 // 10]), ('single-largest', order[-1])):
    a, b = chunk([i]); put(nm, HDR + a + END, b)
a, b = chunk(order[:5], gaps=[0, 3, 17, 0, 1000], tail=64, seed=3); put('five-small-with-gaps', HDR + a + END, b)
a, b = chunk(order[:20], tail=0); put('twenty-small', HDR + a + END, b)
a1, b1 = chunk(order[:3], tail=5, seed=1); a2, b2 = chunk(order[3:6], gaps=[2, 0, 9], tail=7, seed=2); put('two-chunks', HDR + a1 + a2 + END, b1 + b2)
a, b = chunk([], tail=2000, seed=5); put('tail-only', HDR + a + END, b)
# the whole real chunk: symbolic links (the original input is a prefix of the real stream plus the end marker)
for suf, src in (('.in', 'head2.in'), ('.out', 'head.out')):
    p = os.path.join(OUT, 'real-chunk0' + suf)
    if os.path.lexists(p): os.remove(p)
    os.symlink(os.path.abspath(os.path.join(SRC, src)), p)
cases['real-chunk0'] = ('symlink',)

# ------------------------------------------------------------ failures
i0 = order[0]
a, b = chunk([i0, order[1]], gaps=[1, 1], tail=3)
good = HDR + a + END
put('err-bad-magic', b'XTL1' + good[4:])
put('err-trunc-header', good[:40])
put('err-trunc-chunk', good[:65 + 20])
put('err-trunc-payload', good[:65 + 16 + 36 + 1000])
put('err-no-end-marker', HDR + a)
put('err-trunc-end-marker', good[:-6])
for nm, mod in (('unsup-codec-7', lambda k, h: h.__setitem__(13, 7)), ('unsup-kind-0', lambda k, h: h.__setitem__(0, 0)), ('unsup-kind-2', lambda k, h: h.__setitem__(0, 2)),
                ('unsup-option-no-patch-bit', lambda k, h: h.__setitem__(slice(14, 18), struct.pack('<I', 0x3CBA7B89))), ('unsup-option-other', lambda k, h: h.__setitem__(slice(14, 18), struct.pack('<I', 0xBCBA7B8A)))):
    a2, _ = chunk([i0], hdr_mod=mod); put(nm, HDR + a2 + END)
# payload damage
def flip_patch(k, p):
    e, = struct.unpack('<i', p[-4:]); q = bytearray(p); q[len(p) - 4 - e] ^= 0xFF; return bytes(q)      # damage the frame magic: always an error
    # (a flipped literal byte inside the patch would just change one output byte: the format has no checksum of its own)
a2, _ = chunk([i0], pay_mod=flip_patch); put('err-corrupt-patch', HDR + a2 + END)
def flip_data(k, p):
    q = bytearray(p); q[len(p) // 3] ^= 0x01; return bytes(q)
a2, _ = chunk([i0], pay_mod=flip_data); put('err-corrupt-data', HDR + a2 + END)               # the stand-in decoder does not know these bytes
def bad_e(k, p): return p[:-4] + struct.pack('<i', len(p))
a2, _ = chunk([i0], pay_mod=bad_e); put('err-extsize-too-big', HDR + a2 + END)
def neg_e(k, p): return p[:-4] + struct.pack('<i', -1)
a2, _ = chunk([i0], pay_mod=neg_e); put('err-extsize-negative', HDR + a2 + END)
def short_patch(k, p):
    e, = struct.unpack('<i', p[-4:]); return p[:len(p) - 4 - e] + p[len(p) - 4 - e:len(p) - 4 - e // 2] + struct.pack('<i', e - e // 2)
a2, _ = chunk([i0], pay_mod=short_patch); put('err-truncated-patch', HDR + a2 + END)
# resources: two resources, and an oversized one
nres_pos = 4 + 4 + 1 + 4                       # magic, depth, method length byte, method text 'bink'
assert HDR[nres_pos:nres_pos + 4] == struct.pack('<i', 1)
res_end = 65 - 4 - 1                           # dedup flag (4) and compressed byte (1) follow the resources
two = HDR[:nres_pos] + struct.pack('<i', 2) + HDR[nres_pos + 4:res_end] + bytes([1]) + b'k' + struct.pack('<i', 2) + b'zz' + HDR[res_end:]
put('unsup-two-resources', two + a + END)
big = HDR[:res_end - 32 - 4] + struct.pack('<i', 2 << 20) + HDR[res_end - 32:res_end] + HDR[res_end:]
put('err-resource-too-big', big + a + END)
put('err-dedup-flag', HDR[:res_end] + struct.pack('<i', 0) + HDR[res_end + 4:] + a + END)
put('err-compressed-byte', HDR[:-1] + b'\x01' + a + END)

# stand-in manifest: crc32 (hex), length of the data part, path of the real decoder output
with open(os.path.join(OUT, 'bink_stub.tsv'), 'w') as f:
    for i in range(len(meta)):
        n = 's%03d' % i; d = open(os.path.join(SRC, n + '.bpk'), 'rb').read()
        f.write('%08x\t%d\t%s\n' % (zlib.crc32(d) & 0xFFFFFFFF, len(d), os.path.abspath(os.path.join(SRC, n + '.dec'))))
json.dump(cases, open(os.path.join(OUT, 'index.json'), 'w'), indent=0)
print('wrote', len(cases), 'cases to', OUT)
