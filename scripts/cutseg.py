#!/usr/bin/env python3
"""cutseg.py <archive.bin> <out> <nblocks>: magic2 raw data starts at file offset 31; layout = 9B + 2B header,
then [u32 size][payload] blocks (meta/data pairs). Writes header + first nblocks blocks + u32 0 terminator.
Cut only at a pair boundary (even nblocks): magic2 emits nothing if input ends mid-segment."""
import sys, struct
src, out, nb = sys.argv[1], sys.argv[2], int(sys.argv[3])
f = open(src, 'rb'); f.seek(31); head = f.read(11); o = open(out, 'wb'); o.write(head); tot = 11
for i in range(nb):
    b = f.read(4); sz = struct.unpack('<I', b)[0]
    if sz == 0: break
    o.write(b); data = f.read(sz); assert len(data) == sz; o.write(data); tot += 4 + sz
    print("block", i + 1, "size", sz)
o.write(b'\0\0\0\0'); print("wrote", tot + 4)
