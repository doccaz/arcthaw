#!/usr/bin/env python3
"""Generate test vectors for the native rpf-container decoder.

usage: python3 -I scripts/gen_rpf_vectors.py STREAM_HEAD ORIGINAL_HEAD XTOOL_CASES OUTDIR

STREAM_HEAD    the first bytes of a real input stream of the stage (starts with the 9-byte header)
ORIGINAL_HEAD  the real, verified output of the stage for that input (only a prefix is read)
XTOOL_CASES    directory with the xtool vectors; a few of their real preflate streams are reused for crafted records
OUTDIR         where NAME.in / NAME.out / err-*.in / unsup-*.in are written

Real-frame cases copy whole frames from STREAM_HEAD and slice their expected output out of ORIGINAL_HEAD.
Crafted cases build frames from scratch with the same layout; compression for ordinary records uses the system
libdeflate (level 12), and all crafted positives are checked against the original Windows tool afterwards.
"""
import ctypes, os, struct, sys, zlib, json

HEAD, ORIG, XCASES, OUT = sys.argv[1:5]
os.makedirs(OUT, exist_ok=True)
HDR = b'RPF9PC\x1a\x02\x02'
TERM = struct.pack('<I', 0)

# ------------------------------------------------------------ libdeflate through ctypes (level 12, zlib wrapper)
ld = ctypes.CDLL('libdeflate.so.0')
ld.libdeflate_alloc_compressor.restype = ctypes.c_void_p
ld.libdeflate_alloc_compressor.argtypes = [ctypes.c_int]
ld.libdeflate_zlib_compress_bound.restype = ctypes.c_size_t
ld.libdeflate_zlib_compress_bound.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
ld.libdeflate_zlib_compress.restype = ctypes.c_size_t
ld.libdeflate_zlib_compress.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t]
_comp = ld.libdeflate_alloc_compressor(12)


def zl12(data):
    cap = ld.libdeflate_zlib_compress_bound(_comp, len(data))
    buf = ctypes.create_string_buffer(cap)
    n = ld.libdeflate_zlib_compress(_comp, data, len(data), buf, cap)
    return buf.raw[:n]


def varint(v):
    out = bytearray()
    while True:
        b = v & 0x7f; v >>= 7
        if v: out.append(b | 0x80)
        else: out.append(b); return bytes(out)


crc = lambda b: zlib.crc32(b) & 0xFFFFFFFF


# ------------------------------------------------------------ frame builder
class Frame:
    """records: ('raw', bytes) | ('zero', n) | ('coded', plaintext, recipe_size_or_None, original_bytes, recipe_bytes)"""
    def __init__(self, records):
        self.records = records


def build_frame(records, **tweak):
    mp = b''; raw = b''; rs = b''; rec = b''; pt = b''; exp_coded = b''; out = b''; f5 = 0
    for r in records:
        if r[0] == 'raw':
            mp += varint((len(r[1]) << 2) | 0); raw += r[1]; out += r[1]
        elif r[0] == 'zero':
            mp += varint((r[1] << 2) | 1); out += b'\0' * r[1]
        else:
            _, plain, rsize, orig, recipe = r
            mp += varint((len(orig) << 2) | 2) + varint(len(plain))
            rs += varint(rsize); f5 += len(plain)
            if rsize == 0: pt += orig
            else: pt += plain
            if rsize >= 3: rec += recipe
            exp_coded += orig; out += orig
    body = mp + raw + rs + rec + pt
    f1 = len(mp); f2 = len(out)
    expanded = mp + raw + exp_coded
    h = dict(L=len(body), f1=f1, f2=f2, f3=crc(body), f4=crc(expanded), f5=f5)
    h.update(tweak.get('hdr', {}))
    body = tweak.get('body', body)
    if 'fix_f3' in tweak: h['f3'] = crc(body)
    return struct.pack('<6I', h['L'], h['f1'], h['f2'], h['f3'], h['f4'], h['f5']) + body, out


def coded1(plain):               # recipe size 1: libdeflate
    return ('coded', plain, 1, zl12(plain), b'')


def coded0(orig):                # recipe size 0: verbatim
    return ('coded', orig, 0, orig, b'')


# ------------------------------------------------------------ real frames and their expected output
f = open(HEAD, 'rb'); head_size = os.path.getsize(HEAD)
assert f.read(9) == HDR
frames = []; pos = 9; outpos = 0
while pos + 24 <= head_size:
    f.seek(pos); h = struct.unpack('<6I', f.read(24))
    if h[0] == 0 or pos + 24 + h[0] > head_size: break
    frames.append(dict(pos=pos, L=h[0], f2=h[2], out=outpos)); pos += 24 + h[0]; outpos += h[2]
print('real frames', len(frames), 'output bytes', outpos)
of = open(ORIG, 'rb')


def real(idxs):
    inp = HDR; exp = b''
    for i in idxs:
        fr = frames[i]; f.seek(fr['pos']); inp += f.read(24 + fr['L'])
        of.seek(fr['out']); exp += of.read(fr['f2'])
        assert len(exp) >= 0
    return inp + TERM, exp


cases = {}


def put(name, data, exp=None):
    open(os.path.join(OUT, name + '.in'), 'wb').write(data)
    if exp is not None: open(os.path.join(OUT, name + '.out'), 'wb').write(exp)
    cases[name] = (len(data), None if exp is None else len(exp))


order = sorted(range(len(frames)), key=lambda i: frames[i]['L'])
put('empty', HDR + TERM, b'')
put('real-first', *real([0]))
put('real-smallest', *real([order[0]]))
put('real-median', *real([order[len(order) // 2]]))
put('real-p90', *real([order[len(order) * 9 // 10]]))
put('real-largest', *real([order[-1]]))
wide = [i for i in range(len(frames)) if frames[i]['f2'] > 0x80000]
print('wide frames', len(wide))
if wide: put('real-wide', *real([wide[0]]))
put('real-run-10', *real(range(0, 10)))
put('real-run-20-middle', *real(range(1000, 1020)))
put('real-smallest-20', *real(sorted(order[:20])))
put('real-every-215th', *real(range(0, len(frames), 215)))

# ------------------------------------------------------------ crafted frames
import hashlib
def noise(n, seed):
    out = bytearray(); c = 0
    while len(out) < n:
        out += hashlib.sha256(b'%d-%d' % (seed, c)).digest(); c += 1
    return bytes(out[:n])


rnd = lambda n, s: bytes((s * 131 + i * 7 + (i >> 3) * 13) & 0xFF for i in range(n))
text = (b'The quick brown fox jumps over the lazy dog. ' * 400)[:12000]
plain_a, plain_b = rnd(3000, 1) + text, rnd(500, 2) * 6
fr_a, out_a = build_frame([('raw', b'HEAD'), ('zero', 100), coded1(plain_a), ('raw', b'MID'), coded1(plain_b), ('zero', 7)])
put('crafted-basic', HDR + fr_a + TERM, out_a)
fr_b, out_b = build_frame([coded0(rnd(777, 3)), ('raw', b'x'), coded0(rnd(9, 4))])
put('crafted-verbatim', HDR + fr_b + TERM, out_b)
fr_c, out_c = build_frame([('zero', 400000)])
put('crafted-only-zeros', HDR + fr_c + TERM, out_c)
fr_d, out_d = build_frame([('raw', rnd(70000, 5))])
put('crafted-only-raw', HDR + fr_d + TERM, out_d)
fr_w, out_w = build_frame([coded1(noise(600000, 11))])
put('crafted-wide-single', HDR + fr_w + TERM, out_w)
fr_w, out_w = build_frame([coded1(b'\0' * 3000000)])
put('crafted-wide-by-plaintext', HDR + fr_w + TERM, out_w)
fr_w, out_w = build_frame([('zero', 1000), coded1(plain_b)])
put('crafted-small-zeros-plus-coded', HDR + fr_w + TERM, out_w)
put('crafted-three-frames', HDR + fr_a + fr_b + fr_a + TERM, out_a + out_b + out_a)

# preflate records: reuse real preflate streams from the xtool vectors (plaintext, correction data, original deflate)
def xtool_stream(name):
    d = open(os.path.join(XCASES, name + '.in'), 'rb').read(); o = open(os.path.join(XCASES, name + '.out'), 'rb').read()
    p = 31 + 8                       # file header, resource count, stream count
    n, = struct.unpack_from('<i', d, 35); assert n == 1
    bs, = struct.unpack_from('<q', d, 39)
    kind, old, new = struct.unpack_from('<Bii', d, 47)
    pay = d[65:65 + new]
    e, = struct.unpack_from('<i', pay, new - 4)
    return pay[:new - 4 - e], pay[new - 4 - e:new - 4], o      # plaintext, diff, deflate


pf = []
for nm in ('pf-smallest', 'pf-p25', 'pf-median'):
    plain, diff, defl = xtool_stream(nm)
    zh = b'\x78\xda'
    orig = zh + defl + struct.pack('>I', zlib.adler32(plain) & 0xFFFFFFFF)
    pf.append(('coded', plain, 2 + len(diff), orig, zh + diff))
fr_e, out_e = build_frame([('raw', b'AB'), pf[0], ('zero', 3), pf[1], coded1(plain_b), pf[2]])
put('crafted-preflate-records', HDR + fr_e + TERM, out_e)

# ------------------------------------------------------------ failures and unsupported features
base_in = HDR + fr_a + fr_b + TERM
put('err-bad-magic', b'RPF9PD\x1a\x02\x02' + base_in[9:])
put('unsup-version-1', HDR[:7] + b'\x01\x02' + base_in[9:])
put('unsup-version-3', HDR[:7] + b'\x03\x02' + base_in[9:])
put('unsup-stage-1', HDR[:8] + b'\x01' + base_in[9:])
put('err-trunc-header', base_in[:5])
put('err-trunc-frame-header', base_in[:9 + 10])
put('err-trunc-body', base_in[:9 + 24 + 20])
put('err-trunc-second-frame', base_in[:len(base_in) - 4 - 3])
put('err-no-terminator', base_in[:-4])
put('err-trailing-byte', base_in + b'\x00')
put('err-trailing-frame', base_in + fr_a)
put('unsup-key-record', HDR + struct.pack('<I', 0xFFFFFFFF) + base_in[9:])
# corrupt stored body: f3 mismatch
bad, _ = build_frame([('raw', b'abc'), coded1(plain_b)]); b = bytearray(bad); b[-3] ^= 0xFF
put('err-body-crc', HDR + bytes(b) + TERM)
# corrupt a plaintext byte but fix f3: the re-created record then has a different length than the map says
bad, _ = build_frame([coded1(plain_a)]); b = bytearray(bad); b[-5] ^= 0x55; b[12:16] = struct.pack('<I', crc(bytes(b[24:])))
put('err-plaintext-changed-size-mismatch', HDR + bytes(b) + TERM)
# header field disagreements (f3 and f4 stay consistent with the real content)
fx, _ = build_frame([coded1(plain_b)], hdr={'f2': 12345}); put('err-f2-mismatch', HDR + fx + TERM)
fx, _ = build_frame([coded1(plain_b)], hdr={'f5': 12345}); put('err-f5-mismatch', HDR + fx + TERM)
fx, _ = build_frame([coded1(plain_b)], hdr={'f1': 3}); put('err-f1-mismatch', HDR + fx + TERM)
fx, _ = build_frame([coded1(plain_b)], hdr={'L': 99999999}); put('err-L-too-big', HDR + fx + TERM)
# extra byte at the end of the body (lanes do not fill it), with CRC fixed
fx, _ = build_frame([coded1(plain_b)]); b = bytearray(fx + b'\x00'); b[0:4] = struct.pack('<I', len(b) - 24); b[12:16] = struct.pack('<I', crc(bytes(b[24:])))
put('err-body-leftover', HDR + bytes(b) + TERM)
# a record whose declared bytes differ from what the compressor re-creates (same length): expanded-frame CRC (f4) mismatch
fx, _ = build_frame([('coded', plain_b, 1, zl12(plain_b)[:-1] + b'\x00', b'')]); put('err-expanded-crc', HDR + fx + TERM)
# a record of size zero in the map
mp = varint((0 << 2) | 0); body = mp; hdr = struct.pack('<6I', len(body), len(mp), 0, crc(body), crc(mp), 0)
put('err-record-size-zero', HDR + hdr + body + TERM)
# unsupported record type 3 and recipe size 2
mp = varint((5 << 2) | 3); body = mp + b'\0' * 5; hdr = struct.pack('<6I', len(body), len(mp), 5, crc(body), crc(body), 0)
put('unsup-record-type-3', HDR + hdr + body + TERM)
fx, _ = build_frame([('coded', b'hello', 2, b'x' * 11, b'ab')]); put('unsup-recipe-size-2', HDR + fx + TERM)
# non-shortest varint in the map
mp = b'\x84\x00' + b'';  # type 0, A=1 in two bytes
body = mp + b'Z'; hdr = struct.pack('<6I', len(body), len(mp), 1, crc(body), crc(mp + b'Z'), 0)
put('err-varint-not-shortest', HDR + hdr + body + TERM)
# preflate recipe with an invalid zlib header, and with corrupted correction data
plain, diff, defl = xtool_stream('pf-p25')
orig = b'\x78\xda' + defl + struct.pack('>I', zlib.adler32(plain) & 0xFFFFFFFF)
fx, _ = build_frame([('coded', plain, 2 + len(diff), orig, b'\x78\xdb' + diff)]); put('err-zlib-header', HDR + fx + TERM)
fx, _ = build_frame([('coded', plain, 2 + len(diff), orig, b'\x78\xda' + diff[:-3] + b'\xff\xff\xff')]); put('err-preflate-diff', HDR + fx + TERM)
fx, _ = build_frame([('zero', 600000)]); put('err-wide-zero-run', HDR + fx + TERM)
fx, _ = build_frame([('raw', noise(600000, 12))]); put('err-wide-raw', HDR + fx + TERM)
fx, _ = build_frame([coded1(noise(600000, 14)), coded1(noise(100, 15))]); put('err-wide-two-coded', HDR + fx + TERM)
fx, o = build_frame([coded0(noise(600000, 16))]); put('crafted-wide-verbatim', HDR + fx + TERM, o)
fx, _ = build_frame([coded0(rnd(7, 3))]); put('err-coded-too-small', HDR + fx + TERM)
# too many records (513 raw records of one byte)
recs = [('raw', b'a')] * 513
fx, _ = build_frame(recs); put('err-too-many-records', HDR + fx + TERM)
# a wide frame with two records
fx, _ = build_frame([('zero', 0x90000), ('raw', b'a')]); put('err-wide-two-records', HDR + fx + TERM)



json.dump(cases, open(os.path.join(OUT, 'index.json'), 'w'), indent=0)
print('wrote', len(cases), 'cases to', OUT)
