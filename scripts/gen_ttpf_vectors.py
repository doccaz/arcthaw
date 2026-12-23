#!/usr/bin/env python3
"""Generate test vectors for the native ttpf-container decoder.

usage: python3 -I scripts/gen_ttpf_vectors.py SAMPLE_STREAM MODEL_DIR OUTDIR [--probes]

SAMPLE_STREAM  a real input stream of the stage (a prefix is fine; starts with the 9-byte header)
MODEL_DIR      directory holding the analyst's reference model (model.py + tables.json); it is NOT part of the repository.
               It restores texture records and was validated against the stored CRC-32 of every texture record of the sample.
OUTDIR         where NAME.in / NAME.out / err-*.in / unsup-*.in are written

Real cases copy records verbatim from the sample. The expected output of plain-zlib records comes from the system
libdeflate (level 12, verified against the stored CRCs), of texture records from the reference model (verified against the
stored CRCs; for the first records also byte-equal to the original tool's output). Crafted texture records (features the
sample never uses) are built here and must also be accepted by the original Windows tool: see scripts/run_ttpf_oracle.sh.
"""
import ctypes, importlib.util, os, struct, sys, zlib, json, random

SAMPLE, MODEL_DIR, OUT = sys.argv[1:4]
PROBES = '--probes' in sys.argv
os.makedirs(OUT, exist_ok=True)
spec = importlib.util.spec_from_file_location('ttpf_model', os.path.join(MODEL_DIR, 'model.py'))
M = importlib.util.module_from_spec(spec); spec.loader.exec_module(M)

HDR = b'TTPFPC\x1a\x02\x02'
TERM = b'\x00'      # the one-byte terminator that ends every stream
crc = lambda b: zlib.crc32(b) & 0xFFFFFFFF

ld = ctypes.CDLL('libdeflate.so.0')
ld.libdeflate_alloc_compressor.restype = ctypes.c_void_p
ld.libdeflate_alloc_compressor.argtypes = [ctypes.c_int]
ld.libdeflate_zlib_compress_bound.restype = ctypes.c_size_t
ld.libdeflate_zlib_compress_bound.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
ld.libdeflate_zlib_compress.restype = ctypes.c_size_t
ld.libdeflate_zlib_compress.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t]
_c = ld.libdeflate_alloc_compressor(12)


def zl12(data):
    cap = ld.libdeflate_zlib_compress_bound(_c, len(data)); buf = ctypes.create_string_buffer(cap)
    n = ld.libdeflate_zlib_compress(_c, data, len(data), buf, cap)      # (call first: reading buf.raw before it is filled gives zeros)
    return buf.raw[:n]


def varint(v):
    out = bytearray()
    while True:
        b = v & 0x7f; v >>= 7
        if v: out.append(b | 0x80)
        else: out.append(b); return bytes(out)


# ------------------------------------------------------------------ record builders
def rec1(data): return b'\x01' + struct.pack('<I', len(data)) + data, data
def rec2(n): return b'\x02' + struct.pack('<I', n), bytes(n)
def rec4(raw):
    out = zl12(raw)
    return b'\x04' + struct.pack('<III', len(out), len(raw), crc(out)) + raw, out
def rec6(mode, rawlen, payload, out):
    return b'\x06' + struct.pack('<IIBII', len(out), rawlen, mode, len(payload), crc(out)) + payload, out


# ------------------------------------------------------------------ the real sample
data = open(SAMPLE, 'rb').read()
assert data[:9] == HDR
recs = []; p = 9
while p < len(data):
    t = data[p]
    if t == 1: n, = struct.unpack_from('<I', data, p + 1); e = p + 5 + n
    elif t == 2: e = p + 5
    elif t == 4: _, rl, _ = struct.unpack_from('<III', data, p + 1); e = p + 13 + rl
    elif t == 6: _, rl, m, pl, _ = struct.unpack_from('<IIBII', data, p + 1); e = p + 18 + pl
    else: raise SystemExit('unknown tag %d at %d' % (t, p))
    if e > len(data): break
    recs.append((t, p, e)); p = e
print('real records', len(recs))


def expected(i):
    t, a, e = recs[i]; raw = data[a:e]
    if t == 1: return raw[5:]
    if t == 2: return bytes(struct.unpack_from('<I', raw, 1)[0])
    if t == 4: return zl12(raw[13:])
    _, rl, m, pl, c = struct.unpack_from('<IIBII', raw, 1)
    clen = struct.unpack_from('<I', raw, 1)[0]
    out = M.restore_tag6(m, rl, clen, raw[18:])
    assert crc(out) == c and len(out) == clen
    return out


def real(idxs):
    inp = HDR; exp = b''
    for i in idxs:
        inp += data[recs[i][1]:recs[i][2]]; exp += expected(i)
    return inp + TERM, exp


cases = {}


def put(name, inp, exp=None):
    open(os.path.join(OUT, name + '.in'), 'wb').write(inp)
    if exp is not None: open(os.path.join(OUT, name + '.out'), 'wb').write(exp)
    cases[name] = (len(inp), None if exp is None else len(exp))


def stream(*pairs):
    return HDR + b''.join(a for a, _ in pairs) + TERM, b''.join(b for _, b in pairs)


# ------------------------------------------------------------------ simple structure
put('empty', HDR + TERM, b'')
put('lit-and-zero', *stream(rec1(b'hello world'), rec2(100), rec1(b''), rec2(1), rec1(bytes(range(256)))))
put('zero-max', *stream(rec2(0x40000)))
put('zero-empty', *stream(rec2(0), rec1(b'abc'), rec2(0)))
byk = lambda t: [i for i, r in enumerate(recs) if r[0] == t]
t4 = sorted(byk(4), key=lambda i: struct.unpack_from('<I', data, recs[i][1] + 5)[0])
put('tag4-smallest', *real([t4[0]]))
put('tag4-median', *real([t4[len(t4) // 2]]))
put('tag4-largest', *real([t4[-1]]))
t6 = byk(6)
bymode = {}
for i in t6: bymode.setdefault(data[recs[i][1] + 9], []).append(i)
for m, lst in sorted(bymode.items()):
    lst.sort(key=lambda i: struct.unpack_from('<I', data, recs[i][1] + 5)[0])
    put('tag6-mode%d-smallest' % m, *real([lst[0]]))
    if len(lst) > 2: put('tag6-mode%d-median' % m, *real([lst[len(lst) // 2]]))
    if len(lst) > 1: put('tag6-mode%d-largest' % m, *real([lst[-1]]))
mix = []
for m, lst in sorted(bymode.items()): mix += lst[:12]
put('tag6-mixed-modes', *real(sorted(mix)))
put('real-first-60', *real(range(0, 60)))
# a long run of real records (all four tags): stop when the input reaches ~25 MB
n = 0; tot = 0
while tot < 25e6 and n < len(recs): tot += recs[n][2] - recs[n][1]; n += 1
put('real-run', *real(range(0, n)))
print('real-run records', n)

# ------------------------------------------------------------------ crafted texture records
def lead_zero(em):
    k = 0
    while k < len(em) and em[k] == 0: k += 1
    return k


def emission(model, syms):
    freq, start, _ = model; x = 1 << 24; out = bytearray()
    for s in reversed(syms):
        f = freq[s]; assert f, 'zero-probability symbol'
        while x >= (f << 16): out.append(x & 0xFF); x >>= 8
        x = ((x // f) << 16) + (x % f) + start[s]
    st = x
    while True:
        out.append(st & 0xFF); st >>= 8
        if st == 0: break
    return bytes(out)


def craft(mode, rawlen, rng, parts=(1,), d=0, models=None, drop=None, v0=0, skew=0, empty=False):
    """build (payload, clen, output) for a tag 6 record: every stream is split into `parts` chunks
    (a list of fractions, or an int); d = width reduction of every chunk; drop = how many leading zero bytes to drop"""
    ent = M.MODES[mode]; ns = ent['nstreams']; nsym = rawlen >> 3
    nparts = parts if isinstance(parts, int) else len(parts)
    payload = bytearray(varint(v0)); total = v0
    for s in range(ns):
        bits = ent['widths'][s] - d
        # skewed symbols (small values more likely), like real predicted data
        syms = bytes(min((1 << bits) - 1, int(rng.expovariate(1.0 / (1 + skew)))) if skew else rng.randrange(1 << bits) for _ in range(nsym))
        cut = sorted(rng.sample(range(1, nsym), nparts - 1)) if nparts > 1 and nsym > nparts else []
        if empty: cut = [nsym // 3, nsym // 3]          # the middle chunk has no symbols
        bounds = [0] + cut + [nsym]
        payload += varint(len(bounds) - 1)
        for a, b in zip(bounds, bounds[1:]):
            mnum = (models[s % len(models)] if models else 0) & 15
            em = emission(M.get_model(bits - 1, mnum), syms[a:b])
            E = min(lead_zero(em), 8) if drop is None else min(drop, lead_zero(em))
            L = len(em) - E
            flags = 0x10 | mnum | (0x20 if L > 0x100 else 0) | (d << 6)
            payload += bytes([flags]) + varint(L) + varint(b - a) + bytes([E])
            total += L + 2 + (1 if flags & 0x20 else 0)
        payload += syms
    return bytes(payload), total


def crafted(name, mode, rawlen, seed, **kw):
    rng = random.Random(seed)
    payload, clen = craft(mode, rawlen, rng, **kw)
    out = M.restore_tag6(mode, rawlen, clen, payload)
    b, o = rec6(mode, rawlen, payload, out); put(name, *stream((b, o)))
    return payload, clen, out


for mode in (1, 3, 4, 5, 6, 7):
    bs = M.MODES[mode]['block_size']
    crafted('crafted-mode%d-plain' % mode, mode, bs * 64, 100 + mode, parts=1, skew=3)
    crafted('crafted-mode%d-multichunk' % mode, mode, bs * 256, 200 + mode, parts=4, models=[0, 3, 7, 15, 9], skew=2)
for d in (1, 2, 3):
    crafted('crafted-width-reduced-%d' % d, 5, 16 * 128, 300 + d, parts=2, d=d)
crafted('crafted-zero-tail', 1, 8 * 64, 400, parts=1, v0=5)
crafted('crafted-empty-chunk', 1, 8 * 96, 405, parts=3, empty=True)
crafted('crafted-large-chunk', 1, 8 * 4096, 410, parts=1)
crafted('crafted-model-sweep', 7, 16 * 160, 420, parts=3, models=list(range(16)))
# dropped trailing zero bytes: search for chunks whose emission starts with zero bytes
found = {}
for seed in range(40000):
    rng = random.Random(seed); mode = 1; ent = M.MODES[mode]
    s0 = bytes(rng.randrange(1 << ent['widths'][0]) for _ in range(40))
    k = lead_zero(emission(M.get_model(ent['widths'][0] - 1, 0), s0))
    if k not in found and k > 0: found[k] = seed
print('seeds with k leading zero bytes:', found)

# ------------------------------------------------------------------ failures
good_in, good_out = real([t6[0]]); good_in = good_in[:-1]      # header + one texture record, no terminator
rec_start = 9
g = bytearray(good_in)
put('err-bad-magic', b'TTPFPD' + good_in[6:] + TERM)
put('unsup-A-3', good_in[:7] + b'\x03\x02' + good_in[9:] + TERM)
put('unsup-A-4', good_in[:7] + b'\x04\x02' + good_in[9:] + TERM)
put('unsup-B-1', good_in[:7] + b'\x02\x01' + good_in[9:] + TERM)
put('err-no-terminator', good_in)
put('err-trailing-byte', good_in + TERM + b'\x00')
put('err-trailing-record', good_in + TERM + b'\x01\x01\x00\x00\x00a')
put('err-trunc-header', good_in[:5])
put('err-trunc-record-header', good_in[:9 + 7])
put('err-trunc-payload', good_in[:len(good_in) - 5] + TERM)
put('err-unknown-tag-3', HDR + b'\x03' + struct.pack('<I', 4) + b'abcd' + TERM)
put('unsup-tag-5', HDR + b'\x05' + struct.pack('<I', 4) + b'abcd' + TERM)
put('unsup-tag-7', HDR + b'\x07' + bytes(17) + TERM)
put('err-tag2-too-long', HDR + b'\x02' + struct.pack('<I', 0x40001) + TERM)
put('err-tag1-truncated', HDR + b'\x01' + struct.pack('<I', 100) + b'short' + TERM)
# bad checksums and sizes
b4, o4 = rec4(bytes(range(200)) * 20)
x = bytearray(b4); x[9] ^= 1; put('err-tag4-crc', HDR + bytes(x) + TERM)
x = bytearray(b4); x[1] += 1; put('err-tag4-clen', HDR + bytes(x) + TERM)
x = bytearray(b4); x[-1] ^= 0xFF; put('err-tag4-payload-changed', HDR + bytes(x) + TERM)
x = bytearray(good_in); x[9 + 14] ^= 1; put('err-tag6-crc', bytes(x) + TERM)
x = bytearray(good_in); x[9 + 1] += 1; put('err-tag6-clen', bytes(x) + TERM)
x = bytearray(good_in); x[9 + 9] = 2; put('err-tag6-mode-2', bytes(x) + TERM)
x = bytearray(good_in); x[9 + 9] = 8; put('err-tag6-mode-8', bytes(x) + TERM)
x = bytearray(good_in); x[9 + 5:9 + 9] = struct.pack('<I', struct.unpack_from('<I', good_in, 9 + 5)[0] + 4); put('err-tag6-rawlen-not-multiple', bytes(x) + TERM)
x = bytearray(good_in); x[9 + 18 + 40] ^= 0x5A; put('err-tag6-payload-corrupt-1', bytes(x) + TERM)
x = bytearray(good_in); x[-3] = 0xFF; put('err-tag6-symbol-too-large', bytes(x) + TERM)
# payload of the wrong length (plen changed, bytes added/removed), crc recomputed is not needed (size error comes first)
pl = good_in[9 + 18:]
hdr6 = bytearray(good_in[9:9 + 18]); hdr6[10:14] = struct.pack('<I', len(pl) + 3)
put('err-tag6-payload-longer', HDR + bytes(hdr6) + pl + b'\0\0\0' + TERM)
hdr6[10:14] = struct.pack('<I', len(pl) - 3)
put('err-tag6-payload-shorter', HDR + bytes(hdr6) + pl[:-3] + TERM)

# crafted payload violations (all derived from a valid small crafted record)
mode = 1; rng = random.Random(7)
pay, clen = craft(mode, 8 * 40, rng, parts=1)
out = M.restore_tag6(mode, 8 * 40, clen, pay)
def tag6(payload, clen_, rawlen=8 * 40, mode_=1, out_=None):
    out_ = out if out_ is None else out_
    return HDR + b'\x06' + struct.pack('<IIBII', clen_, rawlen, mode_, len(payload), crc(out_)) + payload + TERM
x = bytearray(pay); x[0] = 5; put('err-v0-changes-total', tag6(bytes(x), clen))
put('err-v0-too-big', tag6(bytes([0xFF, 0xFF, 0xFF, 0xFF, 0x0F]) + pay[1:], clen))
# the first chunk descriptor begins after V0 (1 byte) and nchunks (1 byte): flags at pay[2]
x = bytearray(pay); x[2] &= ~0x10 & 0xFF; put('unsup-explicit-state-chunk', tag6(bytes(x), clen))
x = bytearray(pay); x[2] ^= 0x20; put('err-flag-long-mismatch', tag6(bytes(x), clen))
x = bytearray(pay); x[2] = (x[2] & 0x3F) | 0xC0; put('err-width-reduction-invalid', tag6(bytes(x), clen))

if PROBES:
    # chunks with no symbols, dropped-zero-byte variants and other forms; see the oracle runner
    for seed_k, seed in sorted(found.items()):
        pass

json.dump(cases, open(os.path.join(OUT, 'index.json'), 'w'), indent=0)
print('wrote', len(cases), 'cases to', OUT)
