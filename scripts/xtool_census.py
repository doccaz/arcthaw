#!/usr/bin/env python3
"""Census of an xtool container stream: counts streams per codec/kind/option.

usage: python3 -I scripts/xtool_census.py STREAM [--limit-chunks N]
Reads only headers and seeks over payloads, so it is fast on very large files.
Tolerates a truncated stream (stops at the first chunk that runs past EOF).
"""
import struct, sys, os, collections

def main():
    path = sys.argv[1]
    limit = None
    if '--limit-chunks' in sys.argv:
        limit = int(sys.argv[sys.argv.index('--limit-chunks') + 1])
    size = os.path.getsize(path)
    f = open(path, 'rb')
    rd = f.read
    assert rd(4) == b'XTL0', 'not an xtool stream'
    depth, = struct.unpack('<i', rd(4))
    method = rd(rd(1)[0]).decode()
    nres, = struct.unpack('<i', rd(4))
    for _ in range(nres):
        rd(rd(1)[0]); n, = struct.unpack('<i', rd(4)); f.seek(n, 1)
    store_dd, = struct.unpack('<i', rd(4))
    extra = rd(1)  # one byte present in the shipped build
    print(f'depth={depth} method={method!r} resources={nres} store_dd={store_dd} extra={extra!r}')
    codecs = collections.Counter(); kinds = collections.Counter(); opts = collections.Counter()
    total_old = total_new = streams = chunks = raw_tail = raw_gap = 0
    try:
        while limit is None or chunks < limit:
            c, = struct.unpack('<i', rd(4))
            for _ in range(c):
                rd(rd(1)[0]); n, = struct.unpack('<i', rd(4)); f.seek(n, 1)
            sc, = struct.unpack('<i', rd(4))
            if sc < 0:
                print('end marker'); break
            bs, = struct.unpack('<q', rd(8))
            hs = [struct.unpack('<BiiiBi', rd(18)) for _ in range(sc)]
            assert sum(h[2] for h in hs) == bs, 'block size mismatch'
            f.seek(bs, 1)
            for h in hs:
                g, = struct.unpack('<I', rd(4)); raw_gap += g; f.seek(g, 1)
            t, = struct.unpack('<I', rd(4)); raw_tail += t; f.seek(t, 1)
            if f.tell() > size:
                break
            for h in hs:
                codecs[h[4]] += 1; kinds[h[0]] += 1; opts[h[5]] += 1
                total_old += h[1]; total_new += h[2]
            streams += sc; chunks += 1
    except (struct.error, AssertionError) as e:
        print('stopped:', e)
    print(f'chunks={chunks} streams={streams} old_bytes={total_old} new_bytes={total_new}')
    print(f'raw gap bytes={raw_gap} raw tail bytes={raw_tail}')
    print('codec index counts:', dict(codecs))
    print('kind counts:', dict(kinds))
    print('top options:', opts.most_common(16))

main()
