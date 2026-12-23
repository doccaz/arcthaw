#!/usr/bin/env python3
"""extract_magic2_segments.py ARCHIVE OUTDIR TAG INDEX...

Writes every requested segment of a magic2 stream (block pair number INDEX, counted from 0) as a stand-alone stream
OUTDIR/TAG-sNNN.in: the 11-byte stream header, the pair [u32 lenA][A][u32 lenB][B], and the u32 0 terminator.
The data starts at file offset 31 of the archive. Only the pair headers are read to find a segment (seeks over data)."""
import struct, sys
src, out, tag, idx = sys.argv[1], sys.argv[2], sys.argv[3], [int(x) for x in sys.argv[4:]]
f = open(src, 'rb'); f.seek(31); head = f.read(11)
pos = 31 + 11; i = 0; want = set(idx)
while want:
    f.seek(pos); la, = struct.unpack('<I', f.read(4))
    if la == 0: break
    f.seek(pos + 4 + la); lb, = struct.unpack('<I', f.read(4))
    if i in want:
        f.seek(pos); blob = f.read(4 + la + 4 + lb)
        open('%s/%s-s%03d.in' % (out, tag, i), 'wb').write(head + blob + b'\0\0\0\0')
        want.discard(i); print('segment', i, 'lenA', la, 'lenB', lb)
    pos += 4 + la + 4 + lb; i += 1
