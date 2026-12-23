# Spec: the `bink` ("bpk") stream decoder

Behaviour-only specification. It describes bytes in and bytes out: every formula, table, state variable and update rule
needed to re-create the output of one codec, with exact pseudocode. It contains no code from any tool, and the
implementer must not look at any binary, decompiler output, analysis notes or reference code of the original; use only
this document, the files in `docs/specs/bink_data/` (section 17), the test vectors (section 15) and the interface style of
the existing codec headers (`src/codecs/xtool_bink.h`, `src/codecs/ttpf.h`).

Contents: 1 purpose and scope, 2 conventions, 3 stream container and top-level procedure, 4 range coder and number coder,
5 header block, 6 geometry, 7 model (the entropy-decoding half), 8 records, 9 frame writer (bit packing and Bink 2
syntax), 10 output and its relation to the original file, 11 errors and robustness, 12 threading, memory and
performance, 13 libraries, 14 interface and files, 15 test vectors, 16 things this spec does not decide, 17 data files,
18 integrator checklist.

## 1. Purpose and scope

A stage of an archive pipeline receives the compressed form of a **Bink 2 video file** (`KB2` files: game cut-scenes)
produced by a lossless *video recompressor*. The recompressor parsed the Bink 2 bitstream of every frame into symbols
(block types, motion vectors, quantisers, DC values, AC coefficient lists, flag arrays), coded those symbols with a
heavily context-modelled binary range coder (an 88 MB table of adaptive probabilities), and kept the audio packets,
the file header and the frame index verbatim. This decoder reverses that: it decodes the symbols and **re-writes the
Bink 2 frame bitstream** with an independent bit writer.

The decoder output is **not always identical to the original Bink file**: see section 10. It is, byte for byte, the
output of the original (closed) decoder, and a later stage of the pipeline patches that output (with a zstd patch made
against it) into the original file. Therefore **bit-exactness against the output of the original decoder is the only
requirement**; it is not required (and not possible) to reproduce the original file.

Supported streams (everything the 93 real vectors exercise, plus a small set of obviously equivalent variations):

| item | supported |
|---|---|
| outer container | magic `BPK\x02`, exactly one compressed block (tag 2), end tag (section 3) |
| file kind | Bink 2 (`KB2`), revisions `j` and `n` only |
| header flags | bits `0x2` and `0x10` set; bit `0x1` free (selects 8 slices instead of 4); bit `0x40000` free; bit `0x100000` free (alpha plane); all other bits clear |
| audio tracks | 0 .. 8 (the corpus has 0, 1, 2 and 4) |
| frame size | width 1..16384, height 1..16384, padded height `(height+31) & ~31` at least 128, 4 or 8 slices (section 6) |
| frame flags (per frame, decoded from the stream) | bit `0x40000` set; the other bits free |
| frames | 0 .. 2^24 |

**Branches that the 93 vectors never exercise**, and how this spec treats each (all are *rejected* with an error, because the original's behaviour is
unverified; none can be reached by a valid stream of the corpus):

| never exercised | treatment |
|---|---|
| raw outer tags 0 (4 MiB copy) and 1 (length-prefixed copy); more than one compressed block; no compressed block | error "unsupported" (3.1) |
| non-`KB2` files; revisions other than `j`, `n` | error (5.1) |
| header flag `0x20000` (grayscale) and every flag bit outside the table above; 2- or 3-slice files (`hdr_flags & 3` is 2 or 3 in all vectors: 4 or 8 slices) | error (G3) |
| more than 8 audio tracks (the vectors have 0, 1, 2 or 4; 8 is a limit chosen by this spec) | error (G4) |
| padded height below 128 (a single slice); slice geometries whose arithmetic would pass the padded height | error (G5, G6) |
| frames whose flag word has bit `0x40000` clear (**every one of the 25,243 frames has it set**; the "empty group" decision of 7.6/7.9 is always taken) | error (7.2) |
| motion-vector components of magnitude 16384 or more (the largest seen is 3,746) | error (7.5) |
| block types 4 and above (the model only produces 0..3, so they cannot occur) | not applicable |

Everything else of section 11 (limits on frame count, dimensions, class sizes, coder overrun, record and output size) is a **safety limit chosen by this spec**
well beyond the values seen in the vectors (section 11 lists them). Branches of the original that the data never reaches are described nowhere in this document.

Throughput requirement: the real data is a few GB of compressed video; a scalar C++17 implementation reaches about
10 to 17 MB/s of output per core (section 12). The container layer decodes many streams in parallel (one `bink_decode` call
per stream), so each call is single-threaded and fully independent.

## 2. Conventions

- Multi-byte integers of the stream are little-endian, except where a field is explicitly big-endian (the first 4 bytes of
  a range-coder buffer). `u8 u16 u32 u64` are unsigned, `i32 i64` signed two's-complement.
- Unless a statement says "exact", arithmetic on `u32` values wraps modulo 2^32 and on `u16` values modulo 2^16.
  Where a formula mixes types, the type of the **destination** variable decides.
- `a >> b` on unsigned values is a logical shift; `<<` on a `u32` drops the bits that leave bit 31 (a 64-bit
  accumulator is **not** equivalent anywhere this document says `u32`).
- `bitlen(v)`: number of significant bits of the unsigned `v`: `bitlen(0)=0, bitlen(1)=1, bitlen(8)=4, bitlen(255)=8`.
- `popcount16(v)`: number of set bits among the low 16 bits of `v`.
- `s8(x)`, `s16(x)`: the low 8 / 16 bits of `x` interpreted as a signed number (sign-extended to 32 bits).
- `min`, `max` compare as unsigned numbers unless the operands are declared signed.
- `put(n, v)`: the bit writer of section 9.1. `fail(msg)`: the decode stops, `bink_decode` returns false with a short
  message, and the output vector is cleared.
- **Flat-table offsets are byte offsets** (always even): the cell of byte offset `off` is `off / 2`. All offsets of
  sections 5 and 7 are byte offsets into the model table of section 7.1.
- "Record" = one of the nine byte streams between the model half and the writer half (section 8).
- Pseudocode uses `//` for comments; indentation is the block structure; `for k in a..b` includes both ends.

## 3. Stream container and top-level procedure

### 3.1 Outer layout

```
offset 0   4 bytes   42 50 4B 02            "BPK" and the version byte 2           (anything else: fail)
offset 4   1 byte    tag byte t             t & 3 must be 2 (compressed block); the upper 6 bits are ignored
           block                            (section 3.2)
           1 byte    end tag e              e & 3 must be 3                         (a missing end tag: fail)
           ...       trailer                ignored: in all vectors the 24 ASCII bytes "EInOutError: Disk Full\r\n"
```
`t & 3 == 0` (raw 4 MiB copy), `t & 3 == 1` (raw block with a length) and `t & 3 == 3` in place of the block are
**unsupported** (fail). After the block, a byte with `& 3 == 2` (a second block) or `& 3 == 0/1` is unsupported (fail).
Bytes after the end tag are ignored (the stage that calls this decoder passes the whole compressed stream, including the
25-byte trailer). A stream that ends before the end tag byte fails ("no end tag").

### 3.2 The compressed block

```
4 bytes   42 50 4B 01      "BPK" 1                                               (else fail)
1 byte    N                length of the RC#1 data
N bytes   RC#1 data        42 range-coded numbers that only give buffer sizes of the original decoder: skipped, not parsed
3 bytes   L                length of the RC#2 data (little-endian)
L bytes   RC#2 data        the "size stream": a range coder carrying one number coder per context (section 4)
HB bytes  header block     range-coded (section 5); HB = the first number decoded from RC#2 with number-coder context 21
then      chunks           for each frame f = 0 .. nframes-1: S0[f] bytes ("audio chunk"), then S1[f] bytes ("video chunk")
```
All lengths are checked against the remaining input before use (a short input fails). The end tag follows immediately
after the last chunk.

### 3.3 Top-level procedure

```
bink_decode(in[0..n)):
  check magic, tag, block magic (3.1, 3.2);      skip RC#1;      read L; rc2 = RangeCoder(RC#2 bytes)
  nc0, nc1, nc21 = three independent number coders (4.3), each with its own 69 probabilities and history
  HB = number(rc2, nc21)                          // fail unless 0 <= HB <= bytes left after RC#2
  header = decode_header_block(next HB bytes)     // section 5; appends the file header to the output
  geometry = derive(header)                       // section 6, with all checks
  model = new Model(geometry)                     // section 7; the 88.38 MB table, all cells 0x8000
  size0 = 0; size1 = 0; cp = position after the header block
  for f in 0 .. nframes-1:
      size0 = size0 + number(rc2, nc0)            // exact (64-bit) arithmetic; the sizes are CUMULATIVE
      size1 = size1 + number(rc2, nc1)
      fail unless size0 >= 0 and size1 >= 0 and cp + size0 + size1 <= n
      audio = in[cp .. cp+size0);  video = in[cp+size0 .. cp+size0+size1);  cp += size0 + size1
      // audio: for each audio track (ntracks is 0 .. 8): a u32 length L_a, then L_a bytes
      p = 0
      repeat ntracks times:
          fail unless p + 4 <= size0;   L_a = u32(audio+p);   fail unless p + 4 + L_a <= size0
          append audio[p .. p+4+L_a) to the output;  p += 4 + L_a
      fail unless p == size0                      // exact fit (true for all vectors)
      key = (raw_index[f] & 1) != 0               // raw_index = the frame index of the header block (5.6)
      records = model.decode_frame(video, key)    // section 7 (also yields frame_flags and the slice offsets)
      append records[3][0 .. 4*nslices)           // frame flags + (nslices-1) slice offsets, VERBATIM (section 9)
      words = write_frame(records, key, frame_flags)        // section 9
      append every word of `words` as 4 little-endian bytes
      fail if the output has grown beyond 2^31 bytes
  fail unless cp < n and (in[cp] & 3) == 3        // the end tag (3.1)
  return the output
```
Notes.
1. The sizes are running sums: the number decoded for frame `f` is the *difference* to the previous frame's size of the
   same thread (0 or negative differences are allowed as long as the sum stays `>= 0`). The original also decodes a size
   of `-1` after the last frame ("no more frames"); it is **not** read here.
2. The model and the writer run strictly one after the other per frame; no state is shared between frames except the
   model's persistent state (7.1). (The original overlaps the decoding of frame f+1 with the writing of frame f; that is
   not observable.)
3. The index `raw_index` is only used for its key-frame bit. Output frame lengths are **not** taken from it (section 10).
4. After the last frame RC#2 is not examined further (no end-state check exists).

## 4. Range coder and number coder

### 4.1 The binary range coder

One arithmetic is used by all five coders (RC#2, header block, model chunks). State: `data[0..len)` (the bytes given to
it), `pos` (bytes consumed so far, *including* virtual zero bytes read past the end), `code` (u32), `range` (u32).

```
init(data, len):   code = big-endian value of the first 4 bytes (a byte at index >= len counts as 0);  range = 0xFFFFFFFF;  pos = 4
next_byte():       b = (pos < len) ? data[pos] : 0 ;  pos += 1 ;  if pos > len + 8: fail("range coder overrun") ; return b
decision(p):       // p: u16 variable, P(bit = 0) * 65536; the caller passes a reference to its probability variable
    while range < 0x01000000:                 // renormalise BEFORE the decision (lazy)
        code  = (code << 8) | next_byte()
        range = range << 8                    // u32
    bound = (range * p) >> 16                 // 64-bit product, result < 2^32
    if code < bound:   bit = 0 ; range = bound              ; p = p + ((0xFFFF - p) >> 6)
    else:              bit = 1 ; code = code - bound ; range = range - bound ; p = p - (p >> 6)
    return bit
```
- All probabilities start at `0x8000`. A probability always stays in `[63, 0xFFC0]` (the update steps stop there), so `bound` is
  never 0 and never equal to `range` (which is at least `0x01000000` after the renormalisation).
- Bytes past the end read as 0 (the original reads stale buffer bytes there; for the real data the last
  `pos - len` virtual bytes are never significant: in all vectors `pos - len` never exceeds 3 at the end of a chunk, 2 for RC#2 and 0 for the header block).
- **Overrun limit**: reading the 9th virtual byte (`pos > len + 8`) fails. This is the generic guard against hostile
  data that would otherwise decode zeros forever (section 11, rule R2). A chunk of length 0 starts at `pos = 4`, i.e.
  4 virtual bytes already used.
- `code` may become `>= range` on corrupt data: every operation is unsigned and total; nothing else is needed.

### 4.2 Decision on the flat model table

The model half decides on cells of the flat table `T` (7.1) with the same arithmetic. The table is addressed by byte offset:
```
dec(off):   // off: u64; offsets are computed in unsigned 64-bit arithmetic WITHOUT wrap-around
    if off >= TABLE_BYTES (= 0x5449260): fail("model index out of range")      // rule R1: the only memory-safety guard of the model
    return decision(T[off / 2])
```
`tree(base, k)` = the k-bit binary tree walk used throughout: `node = 1; repeat k times: node = 2*node + dec(base + 2*node)`;
the result is `node` (a value in `[2^k, 2^(k+1))`). Subtract `2^k` where a plain k-bit symbol is wanted.

### 4.3 The number coder (signed integers)

A number coder owns 69 probabilities `P[0..68]` (init `0x8000`) and a 2-bit history `hist` (init 0). It decodes a signed
integer (exact, `-(2^32-1) .. 2^32-1`):

```
number(rc, P, hist&):
    if decision(P[0]) == 1: return 0                       // "zero" flag
    s = decision(P[1 + hist]);  hist = ((hist << 1) | s) & 3 // sign (1 = negative); history of the last two signs
    node = 1; repeat 5 times: node = 2*node + decision(P[5 + node])
    e = node & 31                                          // exponent 0..31
    m = 0; ctx = 1                                         // m: u64
    for i in 0 .. e-1:                                     // mantissa bits, LEAST significant bit first
        b = decision(P[0x25 + ctx]);  m = m | (b << i)
        ctx = (ctx < 16) ? 2*ctx + b : (ctx & 0x1E) + b
    v = 2^e + m                                            // exact; at most 2^32 - 1
    return s ? -v : v
```
`ctx` stays in `1..31`, so `P` indices stay below `0x45`. The same procedure with the 69 cells replaced by the flat
table cells `base + 2*i` (cell `i`) and a caller-supplied `hist` variable is used for the slice offsets (7.3).
RC#2 uses three instances: context 0 (audio chunk size), context 1 (video chunk size), context 21 (header block size).
(The original owns 22 contexts, 0..20 per thread and 21 for the header; only these three are ever used.)

## 5. Header block

The `HB` bytes form one range-coder buffer (4.1) with a single probability array `P[0..0x483]` (all `0x8000`). It
decodes, in order, the bytes that start the output file. Define the helper

```
chain(nbits, c&):  // c: 2-bit history variable of one "chain"
    v = 0; repeat nbits times: b = decision(P[0x40 + c]);  c = ((c << 1) | b) & 3;  v = (v << 1) | b      // MSB first
    return v
```
### 5.1 Steps

1. **Skipped list.** Repeat: `node = 1; repeat 6 times: node = 2*node + decision(P[node])`; stop when `node & 63 == 0`.
   (The symbols are discarded; every vector carries `[16,50,47,38,50,33,39,37,50,0]`.)
2. **File header.** `c = 0`; 44 bytes `hdr[0..43]`, each `chain(8, c)`. Then `hdr[0..2]` must be `"KB2"` and `hdr[3]` must be `'j'`
   (0x6A) or `'n'` (0x6E), else fail. Then 4 more bytes `hdr[44..47]` with the same chain `c`.
3. Fields (little-endian, from `hdr`): `nframes = u32(hdr+8)`, `width = u32(hdr+0x14)`, `height = u32(hdr+0x18)`,
   `hdr_flags = u32(hdr+0x24)`, `ntracks = u32(hdr+0x28)`. Validate (section 6) before using them.
4. **Audio descriptors.** The three groups are decoded in this order, **each group for all tracks before the next group begins** (checked on streams with
   `ntracks` = 1, 2 and 4). A history variable (`c0`, `c2`, `c4`) is set to 0 **once at the start of its group** and then carries over from one track to the next
   (resetting it per track is wrong: it fails on streams whose tracks have different values); the probability cells are shared by all tracks and keep adapting
   from one track to the next (there is no per-track offset):
   - group 1: for `t = 0 .. ntracks-1`: `g1[t] = chain(32, c0)`;
   - group 2: for `t = 0 .. ntracks-1`: `lo` = an 8-bit tree `node = 1; repeat 8: node = 2*node + decision(P[0x44 + node])`, `lo = node & 255`; `hi` likewise with
     `P[0x144 + node]`; `rate = lo | (hi << 8)`; `flags = chain(16, c2)`; `g2[t] = rate | (flags << 16)`;
   - group 3: for `t = 0 .. ntracks-1`: `g3[t] = chain(32, c4)`.
5. **Frame index.** `raw[-1] = 0`; for `k = 0 .. nframes` (that is `nframes + 1` entries): `pb = 0; v = 0;` for `j = 0 .. 31`:
   `b = decision(P[0x444 + 2*j + pb]); pb = b; v = (v << 1) | b`; then `raw[k] = raw[k-1] + v` (u32). `raw[k]` is a byte offset
   of the original file with the key-frame flag in bit 0.
6. **Output.** Append: `hdr[0..47]`; `g1[0..ntracks)`, then `g2[0..ntracks)`, then `g3[0..ntracks)` (each as u32 little-endian);
   then `raw[0..nframes]` (u32 little-endian each). For all vectors this is bytes `0 .. 48 + 12*ntracks + 4*(nframes+1)` of the
   expected output (112 .. 13,580 bytes).

The header block is *not* required to be consumed exactly (its range coder reads 0..3 bytes ahead).

## 6. Geometry and header validation

Checks (each failure is an error; they are made before any large allocation):

| rule | check |
|---|---|
| G1 | `nframes <= 2^24` |
| G2 | `1 <= width <= 16384`, `1 <= height <= 16384` |
| G3 | `hdr_flags & ~0x00140013 == 0` and `hdr_flags & 0x12 == 0x12` (so only bit `0x1`, `0x40000`, `0x100000` vary) |
| G4 | `ntracks <= 8` |
| G5 | `ph = (height + 31) & ~31` must be `>= 128` |
| G6 | slice ends (below) valid |

Derived values:
```
alpha     = (hdr_flags & 0x100000) != 0            // the stream carries an alpha plane group per macroblock
nslices   = 4 if (hdr_flags & 3) == 2 ; 8 if (hdr_flags & 3) == 3         // table slice_count_by_header_flags_low2 (index 0, 1 are rejected by G3)
ncols     = (width + 31) >> 5                       // macroblock columns (32x32 pixel macroblocks)
nrows_pad = ph / 32                                 // macroblock rows
nrow_bits = ((height + 15) & ~15) / 8 - 1           // length of the "row flag array" (9.11)
ncol_bits = ((width + 31) & ~31) / 8 - 1            // length of the "column flag array"
slice ends bnd[0 .. nslices-1], in lines (multiples of 32):
    acc = 0
    for j in 0 .. nslices-2:
        acc = acc + ((((ph - 1 - acc) / (nslices - j)) + 32) & ~31)       // integer division of non-negative numbers
        fail unless acc < ph                                              // rule G6: every slice must contain at least one macroblock row
        bnd[j] = acc
    bnd[nslices-1] = ph
```
`bnd[j] < bnd[j+1]` holds for every valid geometry; slice `j` covers the lines `bnd[j-1] .. bnd[j]-1` (`bnd[-1] = 0`).
Checked examples: `height 1080` (`ph = 1088`): 4 slices end at 288, 576, 832, 1088; 8 slices at 160, 320, 448, 576, 704, 832, 960, 1088.
`height 1440`: 4 slices 384, 736, 1088, 1440; 8 slices 192, 384, 576, 768, 960, 1120, 1280, 1440. `height 512`: 4 slices 128, 256,
384, 512; 8 slices 64, 128, ..., 512. `height 468` (`ph = 480`), 4 slices: 128, 256, 384, 480. `ph = 128` with 8 slices and
`ph = 224` with 8 slices fail G6 (the arithmetic would pass `ph`; the original wraps and runs about 2^30 lines).
The macroblock row loop of the model is simply "rows `y = 0, 32, ..., ph-32`"; the slice boundaries are used by the writer (9.2) and
by the number of slice-offset numbers (7.3).

## 7. Model: decoding the video chunk into records

The model decodes one video chunk (the `size1` bytes of a frame) into the nine records of section 8. It owns all
adaptive state of the stream and is the compression-critical half. Everything in this section is exact.

### 7.1 State

**Flat probability table `T`.** `TABLE_CELLS = 0x2A24930` cells of `u16` (`TABLE_BYTES = 0x5449260` = 88,380,000 bytes).
Every cell is initialised to `0x8000`. The table is **never reset within a stream** (not at a frame, a slice or a row);
a new `bink_decode` call starts again from `0x8000`. All syntax elements share this one table; each logical table is a
region of it addressed by a byte offset formula given below. **The logical tables overlap** (aliasing). Example: the
quantiser-delta zero-flag table is indexed `0x3460 + 2*(q*0x80 + ...)`, i.e. it grows by 0x100 bytes per unit of the
quantiser `q`, so for `q >= 64` it runs into the sign table that starts at `0x7460` (observed extents over the vectors: zero flags
`0x3460 .. 0x12F60`, signs `0x7460 .. 0xB320`); likewise the 2-bit-history stride `0x2000` of the class tree reaches the
mantissa table, and the intra quantiser mantissa table (observed `0xC562 .. 0x8A4DA`) runs through the inter quantiser tables (from `0x2C460`) and the intra alpha set
(from `0x55460`). An implementation **must
use the flat table with exactly these offsets**; giving each logical table its own array changes the result (85 of the
93 vectors contain accesses that alias). `bink_data/model_layout.json` lists every base offset; `bink_data/observed_extents.json`
the extent every table reached over the real data (informative).

*Allocation advice (bit-identical).* A freshly zero-filled array is equivalent to an all-`0x8000` table if the stored
cell value is `p XOR 0x8000` (decode with `p = cell ^ 0x8000`, store `cell = p ^ 0x8000`). `calloc` / `mmap` of 88.38 MB then
costs nothing until a page is touched, so small streams use a few MB instead of 88 MB.

**Persistent state** (initialised when the stream starts, never reset):

| name | size | init | meaning |
|---|---|---|---|
| `prevoff[1..7]` | u32 | 0 | running slice offsets (7.3) |
| `hoff[1..7]` | 2 bits | 0 | sign history of the number coder of slice `k` (7.3) |
| `rowbits[]`, `colbits[]` | `ceil(nrow_bits/8)`, `ceil(ncol_bits/8)` bytes | 0 | the previous frame's flag arrays (bit `i` of byte `i/8` is entry `i`) (7.3) |
| `qrow[0 .. 2*ncols+1]` | `2*(ncols+1)` bytes | 0 | per macroblock column a pair `(intra q, inter q)` stored by the row above (7.7); the extra last pair stays 0 forever |

**Per-frame state** (re-initialised at the start of each frame, before the first macroblock): `tabove[0 .. ncols+2]` (u8, all
0: block type of the macroblock above), `sabove[0 .. ncols+2]` (u8, all 0: "single vector" flag of the macroblock above),
the nine records (empty).

**Per-row registers** (re-initialised at the start of EVERY macroblock row, i.e. every 32 lines; **not** at a slice start
specifically):
```
q = 16, q2 = 16                      u32      intra / inter quantiser
h3 = h5 = pq = 0                     u32      history registers of the intra quantiser delta (7.8)
h3b = h5b = pqb = 0                  u32      the same for the inter quantiser delta
HL = hL = HA = hA = HU = hU = HV = hV = 0     class / history registers of the intra plane groups (luma, alpha, U, V)
HIL = hIL = HIA = hIA = HIU = hIU = HIV = hIV = 0   the same for the inter groups
hc = 4                               history of the "chroma present" flag; the INITIAL value 4 (not 0) is used as is in the first
                                     context computation of the row; after the first update it is masked to 2 bits (7.10)
nbr = 0, hsplit = 0                  neighbourhood context and the 4-bit history of the split flag (7.5)
MX[0..2] = MY[0..2] = 0              motion component states: zero-history (4 bits), sign-history (3 bits), last class
```
### 7.2 Frame decoding procedure

```
decode_frame(chunk, key):           // chunk: the video chunk (size1 bytes); key: key-frame flag of the frame index
    init range coder on chunk (4.1)
    frame_flags = 0; prev = 0                                   // 32 decisions, MSB first
    for j in 0..31:  prev = dec(0x2000 + 4*j + 2*prev);  frame_flags = (frame_flags << 1) | prev
    fail unless frame_flags & 0x40000                           // unsupported otherwise
    record3.put_u32(frame_flags)
    for k in 1 .. nslices-1:                                    // slice offsets (7.3)
        v = number on the flat table at base 0x2080 with history hoff[k]         // 4.3; cell i = byte offset 0x2080 + 2*i
        prevoff[k] = prevoff[k] + (u32)v ;   record3.put_u32(prevoff[k])
    if frame_flags & 0x10000:                                   // flag arrays (7.3)
        if !(frame_flags & 0x8000):  flag_array(first = 0x2C5C, data = 0x2C5E, count = nrow_bits, rowbits)
        if !(frame_flags & 0x4000):  flag_array(first = 0x305E, data = 0x3060, count = ncol_bits, colbits)
    clear tabove, sabove
    for y in 0, 32, ..., ph-32:                                 // macroblock rows (slice boundaries are irrelevant here)
        reset the per-row registers (7.1)
        for col in 0 .. ncols-1:
            if key:   intra_macroblock(colx = 0)                // no block-type decision in a key frame
            else:     inter_frame_macroblock(col)               // 7.5
            macroblock_end(col, y)                              // 7.7
    return the nine records
```
`frame_flags` bits that matter: `0x40000` (the "empty luma group" decision of 7.9, required set), `0x10000` (flag arrays
present), `0x8000` (no row array), `0x4000` (no column array). The other bits are carried verbatim into the output
(they are the first word of the frame) and have no other effect. (The values seen in the vectors: `66018, 6E000, 6E018,
6E0FF, 72018, 720FF, 76018, 760FF, 7A018, 7A0FF, EE000, FF0EE000`.) The range coder restarts at every chunk (fresh
`code`, `range`, `pos`); the table does not.

### 7.3 Prelude: slice offsets and flag arrays

**Slice offsets.** For slice index `k = 1 .. nslices-1` (in this order) one signed number is decoded with the procedure of 4.3
using cells of the flat table instead of `P[]`: cell `i` is the u16 at byte offset `0x2080 + 2*i` (zero flag at `0x2080`,
sign at `0x2082 + 2*hist`, exponent tree nodes at `0x208A + 2*node`, mantissa at `0x20CA + 2*ctx`), and the history variable
is `hoff[k]` (so each slice index has its own sign history but all share the cells). The value `v` is added to `prevoff[k]` (mod 2^32;
for exponent 31 `v` is taken modulo 2^32 first) and the **new cumulative value** is appended to record 3 as a u32.
These are the slice offsets the original file had; they are copied to the output verbatim and are not recomputed.

**Flag arrays.** `flag_array(first, data, count, prevbits)`:
```
mode = dec(first)                                  // one decision, no history
record3.put_u8(mode)
hist = 0; i = 0                                    // hist: the previous 8 decoded bits of THIS array, newest in bit 0, carried across bytes
left = count
while left > 0:
    nb = min(left, 8);  old = prevbits[i];  val = 0
    for t in 0 .. nb-1:
        b = dec(data + 2*(256*(old & 1) + hist));  // context = the bit at the same position of the previous frame's array, and hist
        old = old >> 1;  hist = ((hist << 1) | b) & 0xFF;  val = val | (b << t)
    prevbits[i] = val;  record3.put_u8(val)        // (bits above nb are 0)
    i += 1;  left -= nb
```
All `count` data bits are decoded whatever `mode` is; `mode` only matters to the writer (9.11). The stored previous-frame
bits are replaced by the new ones (an array that is not decoded in a frame keeps its old bits). Offsets reached: `0x2C5E .. 0x305C`
(row) and `0x3060 .. 0x345E` (column).

### 7.4 Syntax-element toolbox

Three small procedures are used repeatedly; all decisions go through `dec` (4.2).
```
unary(base, zmax):  z = 0; while dec(base + 2*z) == 0: z += 1; fail if z > zmax ;  return z       // number of 0 decisions before the first 1
mant_tree(base, k): node = 1; repeat k times: node = 2*node + dec(base + 2*node);  return node       // = 2^k + the k-bit value
clamp3(n): min(max(n, 1), 13)                                                                         // class of a count of non-empty blocks
```
### 7.5 Macroblocks of an inter frame, block type

```
inter_frame_macroblock(col):
    t1 = dec(nbr * 8)
    t2 = dec(nbr * 8 + 2 * (2 + t1))
    type = 2*t1 + t2                                // 0 intra, 1 skip, 2 motion, 3 motion + residue
    record1.put_u8(type)
    a0 = tabove[col];  a1 = tabove[col+1];  a2 = tabove[col+2]     // BEFORE the store below
    fabove = sabove[col]
    tabove[col] = type
    nbr = a2*0x10 + a1*4 + (nbr & 3)*0x100 + a0*0x40 + type          // (nbr & 3) is the previous macroblock's type; 0 at the row start
    colx = (nbr >> 3) & ~7
    if type is 0 or 1:                              // type & 2 == 0
        MX[2] = 0xF;  MY[2] = 0xF;  sabove[col] = 1
        if type == 0:  intra_macroblock(colx)
    else:                                           // 2 or 3
        s = dec(0x52F9060 + 2*(hsplit*0x400 + nbr + fabove*0x4000))     // 1: one vector for the macroblock, 0: four
        record2.put_u8(s);  hsplit = ((hsplit << 1) | s) & 15;  sabove[col] = s
        nv = s ? 1 : 4
        mc = nbr >> 6
        for i in 0 .. nv-1:
            xs[i] = mv_component(0x5309060, mc, MX, s, 0)
            ys[i] = mv_component(0x53A9160, mc, MY, s, MX[2])          // MX[2] = class of the x component just decoded
        record2.put_s16 for xs[0..nv-1], then for ys[0..nv-1]
        if type == 3:  inter_residue(colx, nbr)
```
`nbr` is at most 1023 (so `nbr*8 + 6 <= 0x1FFE`: the block-type decisions use offsets `0 .. 0x1FFE`, directly below the
frame-flag cells at `0x2000`).

**Motion component** (`B` = base of the x or y table, `mc` = context 0..15, `st[0..2]` = `MX` or `MY`, `s`, `p6`):
```
mv_component(B, mc, st, s, p6):
    z = dec(B + 2*(s*0x10 + mc*0x200 + p6*0x2000 + st[0] + st[2]*0x20))        // 1: component is zero
    if z == 1:  st[0] = ((st[0] << 1) | 1) & 15;  st[2] = 0;  st[1] = (st[1] << 1) & 7;  return 0
    st[0] = (st[0] << 1) & 15
    sg = dec(B + 0x40000 + 2*(st[1] + mc*8));   st[1] = ((st[1] << 1) | sg) & 7
    cl = mant_tree(B + mc*0x200 + s*0x2000 + st[2]*0x20 + p6*0x4000 + 0x40100, 4) & 15 // class 0..15 (4-bit tree)
    st[2] = cl
    if cl == 0: mag = 1
    else:       m = 0;  for i in 0 .. cl-1: m = 2*m + dec(B + mc*0x20 + p6*0x2000 + cl*0x200 + 0x80100 + 2*i);   mag = 2^cl + m
    fail if mag >= 16384                                                         // unsupported escape of the writer (9.10)
    return sg ? -mag : mag
```
(The mantissa uses one context per bit index `i`, MSB first, not a tree.) The record order is *all* x components of the
macroblock, then *all* y components.

### 7.6 Intra macroblock

```
intra_macroblock(colx):
    quant_delta(q, h3, h5, pq, colx, 0)                      // 7.8, intra tables
    record4.put_u8(q & 255)
    q4 = max(q, 8);   qb = bitlen(q4)                       // used by every plane group of this macroblock
    // luma
    f = luma_prelude(0xE36260, HL, hL, record5)              // 7.9
    hL = (f + 4*hL) & 15
    nz = plane_group(0xE36260, 16, HL, qb, q4, f, colx, record5, record6)
    HL = clamp3(nz)
    // chroma U then V (each with its own H, h registers)
    for c in (U, V):
        ctx = H_c*0x100 + h_c + q4*4 + HL*0x1000            // HL is the luma class JUST updated
        b1 = dec(0x1BF6C60 - 0x20000 + 2*ctx);   record5.put_u8(b1);  h_c = ((h_c << 1) | b1) & 3
        if b1 == 0:  f = dec(0x1BF6C60 - 0x20400);  record5.put_u8(f)   else  f = 2
        nz = plane_group(0x1BF6C60, 4, H_c, qb, q4, f, colx, record5, record6);   H_c = clamp3(nz)
    if alpha:                                                // same as luma with the alpha set
        f = luma_prelude(0x75860, HA, hA, record5);  hA = (f + 4*hA) & 15
        nz = plane_group(0x75860, 16, HA, qb, q4, f, colx, record5, record6);  HA = clamp3(nz)
```
`luma_prelude(S, H, h, rec)`:
```
    ctx = H*0x10 + h
    if dec(S - 0x20200 + 2*ctx) == 1:  return 2               // "empty group": no byte is stored; the 16 blocks below are STILL decoded (with f = 2)
    f = dec(S - 0x20400 + 2*ctx);  rec.put_u8(f);  return f   // f is 0 or 1
```
(`hL = (f + 4*hL) & 15` is applied after the prelude with the returned `f`, including `f = 2`.) For the chroma groups
the order is: `b1` decision, its byte, the history update, then the optional `f` decision and its byte.

### 7.7 Quantiser smoothing at the end of every macroblock

```
macroblock_end(col, y):                  // pb = qrow pair of column col; pair[col+1] is the pair stored by the row above for the next column
    if y == 0:                           // the first macroblock row of the FRAME only (y counts lines across slices)
        qrow[2*col] = q & 255;  qrow[2*col+1] = q2 & 255;  return
    a = qrow[2*col+2];  b = qrow[2*col];  lo = min(a, b);  hi = max(a, b)      // intra: above-right and above
    qrow[2*col] = q & 255
    if q < lo:  q = lo
    if q >= hi: q = hi
    a = qrow[2*col+3];  b = qrow[2*col+1];  lo = min(a, b);  hi = max(a, b)    // inter
    qrow[2*col+1] = q2 & 255
    if q2 < lo: q2 = lo
    if q2 >= hi: q2 = hi
```
`q`, `q2` are the u32 registers; the stored bytes are the *unclamped* values truncated to 8 bits, and the clamped values become the
registers used by the next macroblock of the row (the next row starts again at 16). The comparisons are on the full u32
registers against the (0..255) stored bytes. Both registers are processed for every macroblock regardless of its type
and also in key frames (where `q2` stays 16).

### 7.8 Quantiser delta

```
quant_delta(Q&, h3&, h5&, pq&, colx, T0):       // T0 = 0 (intra) or 0x29000 (inter)
    q0 = Q
    if dec(T0 + 0x3460 + 2*(q0*0x80 + h3 + colx)) == 0:           // 0: a non-zero delta follows
        h3 = h3 * 2
        sg = dec(T0 + 0x7460 + 2*(q0*0x20 + h5));   h5 = h5*2 + sg                 // h5 is updated BEFORE its use below
        nb = mant_tree(T0 + (pq + q0*8 + (h5 & 3)*0x200)*0x10 + 0x8460, 3) & 7      // class 0..7 (3-bit tree)
        pq = nb
        if nb == 0: mag = 1
        else:       mag = mant_tree(T0 + nb*0x100 + sg*0x80 + q0*0x800 + 0xC460, nb)   // = 2^nb + nb-bit value
        delta = sg ? -mag : mag
    else:
        h3 = h3*2 + 1;  h5 = h5 * 2;  pq = 0;  delta = 0
    h3 = h3 & 7;  h5 = h5 & 31;  Q = Q + delta                                       // u32 wrap
```
The intra delta is used with `(q, h3, h5, pq)`, the inter delta with `(q2, h3b, h5b, pqb)` and `T0 = 0x29000`. Observed
q values in the vectors: intra up to 251 (the four alpha streams' first frames), inter up to 36; with a wrapped (negative)
`q` the next offset leaves the table and rule R1 fails the decode.

### 7.9 Plane groups: luma (16 blocks), chroma U and V (4 blocks each), alpha (16 blocks)

Six table sets, one per (intra/inter, luma/chroma/alpha), with bases
`S_L = 0xE36260, S_C = 0x1BF6C60, S_A = 0x75860` (intra) and `S_IL = 0x3798060, S_IC = 0x4558A60, S_IA = 0x29D7660` (inter).
Sub-tables of a set at base `S` (all offsets in bytes):

| sub-table | offset from `S` |
|---|---|
| count flag | `0x0` |
| count class tree | `0x20000` |
| count mantissa tree | `0x30000` |
| DC zero flag | `0x30600` |
| DC sign | `0x70600` |
| DC class (unary) | `0xF0600` |
| DC mantissa | `0x100600` |
| AC zero flag | `0x110600` |
| AC sign | `0x190600` |
| AC class (unary) | `0x590600` |
| AC mantissa tree | `0xD90600` |

`plane_group(S, nblk, H, qb, q4, f, colx, recDC, recAC)` decodes `nblk` blocks and returns `nz`, the number of blocks with a non-zero
count. `H` is the group's class register *before* its update, `f` is 0, 1 or 2.
```
plane_group:
    pc = 0;  dcc = 6;  dhist = 1;  dsign = 0;  nz = 0                      // per-group state
    for b in 0 .. nblk-1:
        // ---- coefficient count of the block (0..63)
        if dec(S + 2*(H*0x200 + colx + qb*0x2000 + f*0x80 + pc)) == 1:     // 1: the block is empty
            pc = 6;  cnt = 0
        else:
            nz += 1
            pn = mant_tree(S + 0x20000 + (H*0x20 + qb*0x200 + f*8)*0x10 + pc*0x10, 3) & 7
            fail if pn >= 6                                               // would give a count above 63
            cnt = (pn == 0) ? 1 : mant_tree(S + 0x30000 + pn*0x40 + f*0x200, pn)      // 2^pn + pn-bit value
            pc = pn
        recAC.put_u8(cnt)
        // ---- DC value
        dcs = 2                                                            // class of the DC sign: 0 positive, 1 negative, 2 zero
        if dec(S + 0x30600 + 2*(dcc*0x800 + dhist + pc*0x4000)) == 0:      // non-zero DC
            dhist = dhist*2
            sg = dec(S + 0x70600 + 2*(b*0x800 + dcc*0x100 + dsign + pc*0x8000));  dsign = dsign*2 + sg
            z = unary(S + 0xF0600 + (dcc*0x40 + q4 + pc*0x200)*0x10, 14)
            mag = 1 if z == 0 else 2^z + (z decisions, MSB first, decision i at S + 0x100600 + q4*0x10 + z*0x400 + pc*0x2000 + 2*i)
            dcc = z;  dcs = sg;  value = sg ? -mag : mag
        else:                                                              // zero DC
            dhist = dhist*2 + 1;  dsign = dsign*2;  dcc = 7;  value = 0
        if dhist > 0x7FF: dhist = (dhist & 0x3FF) + 0x400
        dsign = dsign & 0xFF
        recDC.put_s16(value)
        // ---- AC coefficients of the block
        s = 4;  sh = 0;  pk = 0
        for i in 0 .. cnt-1:
            if dec(S + 0x110600 + f*0x20000 + cnt*0x20 + 2*(i*0x400 + s)) == 0:       // non-zero coefficient
                s = (s < 5) ? s - (s != 0) : 4
                sg = dec(S + 0x190600 + 2*(pc*0x400 + dcs*0x80000 + i*0x2000 + sh));  sh = sh*2 + sg
                z = unary(S + 0x590600 + q4*0x4000 + pc*0x20 + pk*0x100000 + i*0x100, 17)
                if z < 5:
                    v = z + 1;  pk = z
                else:
                    pk = (z < 7) ? z : 6
                    v = 4 + mant_tree(S + 0xD90600 + z*0x1000 + pc*0x200, z - 4)      // = 4 + (2^(z-4) + (z-4)-bit value)
                recAC.put_s16(sg ? -v : v)
            else:                                                                           // zero coefficient
                sh = sh*2;  s = (s < 5) ? 5 : s + (s < 15);  pk = 7
                recAC.put_s16(0)
            sh = sh & 0x3FF
    return nz
```
After the call the caller sets the group's class register to `clamp3(nz)`. Details to note:
- the `pc` used by the DC and AC contexts is the one assigned by the count decode of the *same* block (6 for an empty block);
- `dcc`, `dhist`, `dsign` carry from block to block within one group call (and restart at each call);
- **the AC sign context uses `dcs` (the sign class of this block's DC value), not `f`**;
- in the AC loop `s`, `sh`, `pk` restart for every block, `i` is the index within the block (`0 .. cnt-1`), `cnt` is the block's count;
- the mantissa tree with `z - 4` decisions starts at node 1 and is read as `node` (so `v = 4 + node`; for `z = 5, 6`: 6..7, 8..11);
- `f = 2` ("empty group", luma-like groups only) is a context value like any other; **the 16 blocks are still decoded**;
- limits (rule R3): `pn >= 6`, DC class `z > 14`, AC class `z > 17` fail. They keep every stored value inside 16 bits and every shift defined.
  (Values seen: `pn <= 5`, count `<= 63`, DC class `<= 8`, AC class `<= 13`.)

### 7.10 Type-3 macroblock residue (inter)

```
inter_residue(colx, nbr):
    quant_delta(q2, h3b, h5b, pqb, colx, 0x29000);  record7.put_u8(q2 & 255)
    q4 = max(q2, 8);  qb = bitlen(q4)
    // luma
    ctx = HIL*0x10 + hIL
    if dec(0x3798060 - 0x20200 + 2*ctx) == 1:  f = 2
    else:  f = dec(0x3798060 - 0x20400 + 2*ctx);  record8.put_u8(f)
    hIL = (f + 4*hIL) & 15
    nz = plane_group(0x3798060, 16, HIL, qb, q4, f, colx, record8, record9);  HIL = clamp3(nz)
    // chroma-present decision
    c = dec(0x2997260 + 2*(((nbr >> 5) & ~7) + hc + HIL*0x20));   record7.put_u8(c);  hc = ((hc << 1) | c) & 3
    if c == 1:
        for cc in (U, V):                                  // registers HIU/hIU and HIV/hIV
            ctx = H_cc*0x100 + h_cc + q4*4 + HIL*0x1000
            b1 = dec(0x4558A60 - 0x20000 + 2*ctx);  record8.put_u8(b1);  h_cc = ((h_cc << 1) | b1) & 3
            if b1 == 0:  f = dec(0x4558A60 - 0x20400);  record8.put_u8(f)  else  f = 2
            nz = plane_group(0x4558A60, 4, H_cc, qb, q4, f, colx, record8, record9);  H_cc = clamp3(nz)
    else:  HIU = hIU = HIV = hIV = 0
    if alpha:  (luma procedure with the set 0x29D7660, registers HIA/hIA, records 8 and 9; D1 base = 0x29D7660 - 0x20200, D2 base = 0x29D7660 - 0x20400)
```
Note the inter `q4`/`qb` come from `q2` (the inter quantiser) and the chroma-present context uses the (already updated) `HIL`. The
`nbr` argument is the macroblock's value after the update of 7.5 (also used for `colx`).

## 8. Records: the interface between the model and the writer

The model produces, for each frame, nine byte streams (records 1..9; record 0, the audio, is handled in 3.3). They are
written by the model in the order of its decoding and read by the writer in the same order; the writer never skips
or re-orders. A single-pass implementation that hands the values from the model to the writer through FIFO queues (or
fuses the two halves) is equivalent as long as the values are the same. Multi-byte values are little-endian.

| rec | written by | one entry per | content |
|---|---|---|---|
| 1 | 7.5 | macroblock of an inter frame (none in key frames) | `u8` block type 0..3 |
| 2 | 7.5 | macroblock of type 2 or 3 | `u8 s` (1: one vector, 0: four); then `nv` x-components (`s16`), then `nv` y-components (`s16`), `nv = s ? 1 : 4` |
| 3 | 7.2, 7.3 | frame | `u32 frame_flags`; `nslices-1` `u32` slice offsets; then, if present, the row flag array and the column flag array: each `u8 mode` followed by `ceil(count/8)` bytes of bits (LSB first inside a byte) |
| 4 | 7.6 | intra macroblock | `u8` intra quantiser (`q & 255`) |
| 5 | 7.6, 7.9 | intra macroblock | luma: optional `u8 f` (absent when the prelude returned 2), then 16 `s16` DC values (block 0..15); U: `u8 b1`, optional `u8 f` (present iff `b1 == 0`), 4 `s16`; V: same; alpha (if the stream has alpha): like luma |
| 6 | 7.9 | intra macroblock | for each block of luma (16), U (4), V (4), alpha (16): `u8 count`, then `count` `s16` AC coefficients (zero coefficients included) |
| 7 | 7.10 | macroblock of type 3 | `u8` inter quantiser (`q2 & 255`), later `u8` chroma-present flag `c` |
| 8 | 7.10 | macroblock of type 3 | like record 5 for the inter groups (luma, U and V only if `c == 1`, alpha) |
| 9 | 7.10 | macroblock of type 3 | like record 6 |

A macroblock of type 3 writes into 2, 7, 8, 9; type 2 into 2 only; type 1 nothing but record 1; type 0 (or any macroblock of a
key frame) into 4, 5, 6 (and 1 in inter frames). The values of the single-byte flags (`s`, `mode`, `f`, `b1`, `c`, block type) are
produced by the model and are always in `0..1` (`f`: 0..2 but a stored `f` is 0 or 1; block type 0..3).

Rules: `s16` values are stored as the low 16 bits of the integer. The writer reads every record through a cursor with a
bounds check (R4, section 11): reading past the end of a record fails; at the end of the frame every record must be consumed
exactly (record 3 including its first `4*nslices` bytes, which are copied to the output). In all vectors both hold for every
frame. A record may be materialised (all frames: at most a few MB) or streamed.

## 9. The Bink 2 frame writer

The writer turns the records of one frame into the slice bitstreams of a Bink 2 frame. The output of a frame is

```
[audio packets: appended by 3.3]  [frame_flags u32][slice offsets u32 x (nslices-1): record 3, verbatim]  [writer words, little-endian u32]
```
The slice offsets are the original file's: **they are not recomputed and no longer point at the slice starts of the written
frame whenever the written frame differs in length from the original** (section 10). Do not "fix" them.

### 9.1 The bit writer

`put(n, v)` adds `v` (a `u32`) at bit position `cnt` of the current word and advances the bit count by `n` (`n` in 0..32); for a `v` that
fits in `n` bits this appends the `n` low bits of `v` to a bitstream that is packed **LSB first** into 32-bit words; for a larger `v` see the overflow rule below. State: `out` (the list of finished words), `acc` (`u32`), `cnt` (bits held in `acc`, `0..32`).

```
put(n, v):
    if n == 0: return
    if cnt + n <= 32:
        acc = acc + (v << cnt)                    // u32 add, NOT or; (v << cnt) keeps only the low 32 bits
        cnt = cnt + n
    else:
        if cnt == 32:  word = acc;                          new_acc = v
        else:          word = acc + (v << cnt);             new_acc = v >> (32 - cnt)      // u32 arithmetic
        out.append(word);  acc = new_acc;  cnt = cnt + n - 32
end_slice():  out.append(acc);  acc = 0;  cnt = 0          // ALWAYS appends one word, also when nothing was put in the slice
```
- A full accumulator (`cnt == 32`) is **not** flushed until the next `put` (or `end_slice`). Hence a slice that received `b > 0` bits
  produces exactly `ceil(b/32)` words and an empty slice produces one zero word. An eager flush at 32 bits would add a spurious word.
- **`v` may have bits above `n`** (a field overflow): `put_q` (9.5) produces such values in real data (2,342 events in 4 of the 93
  vectors: the first frames of the four alpha streams of section 10; the first branch 1,758 times, the second 584 times). The extra high bits are not masked: in the first branch
  they are *added* into the accumulator at their natural positions (bits that leave bit 31 are lost); in the second branch they travel
  into `new_acc` (`v >> (32 - cnt)` has more than `cnt + n - 32` significant bits) and are added into whatever is put next.
  `cnt` counts only the nominal `n`. **An implementation that masks `v` to `n` bits, that ORs instead of adding, or that uses a 64-bit
  accumulator produces different words.**
- Known answers. In the calls, the widths (30, 6, 4, 3, 32, 1) and the values 502, 54, 3, 0, 1 are **decimal**; the 8-digit words and the numbers marked `0x` are hexadecimal.
  `put(30, 0x3FFFFFFF); put(6, 502); put(4, 3); end_slice()` gives the words `0xBFFFFFFF, 0x000000AD`
  (second branch: `word = 0x3FFFFFFF + (502 << 30) = 0xBFFFFFFF`, `new_acc = 502 >> 2 = 125 = 0x7D`, `cnt = 4`, then `0x7D + (3 << 4) = 0xAD`; a masked `v = 54` would give `0x3D` as the second word);
  `put(3, 0); put(6, 502); end_slice()` gives `0x00000FB0` (first branch; masking to 6 bits would give `0x000001B0`); `put(32, 0xDEADBEEF); end_slice()` gives the single word
  `0xDEADBEEF`; `put(32, 0xDEADBEEF); put(1, 1); end_slice()` gives `0xDEADBEEF, 0x00000001`; `end_slice()` alone gives `0x00000000`.

### 9.2 Frame, slice, row and macroblock loops

State per frame: `states[0..7]` (`u32`; 0 luma, 1 U, 2 V, 3 alpha of the intra groups; 4..7 the same for the inter groups), the
block-type list, the quantiser-pair arrays, `y`. The record cursors start at the beginning of records 1, 2, 4..9 and at byte
`4*nslices` of record 3.
```
write_frame(records, key, frame_flags):
    if frame_flags & 0x10000:                           // the flag arrays are the first bits of slice 0
        if !(frame_flags & 0x8000): flag_array_write(nrow_bits)       // 9.11, from record 3
        if !(frame_flags & 0x4000): flag_array_write(ncol_bits)
    y = 0
    for sl in 0 .. nslices-1:
        cur = pair array 0, oth = pair array 1;  each has ncols+1 pairs of bytes (qi, qp)
        cur[0] = (0x10, 0x10);  first = true
        while y < bnd[sl]:                              // always true at least once for a valid geometry
            states[0..7] = 0;   list = [2, 3, 1, 0]     // reset at EVERY row, also inside a slice
            for x in 0 .. ncols-1:
                if key:  intra_mb(cur[x])
                else:
                    type = u8 from record 1;  put the type code (9.4)
                    type 0: intra_mb(cur[x]);   type 1: nothing;   type 2: motion();   type 3: motion(); inter_mb(cur[x]);   other: fail
                // predictor of the next macroblock
                if first:   cur[x+1] = cur[x]                       // both bytes
                else:
                    a = oth[x].qi;  b = oth[x+1].qi;   cur[x+1].qi = min(max(min(a, b), cur[x].qi), max(a, b))       // clamp(cur[x].qi, min(a,b), max(a,b))
                    if !key:
                        a = oth[x].qp;  b = oth[x+1].qp;  cur[x+1].qp = clamp(cur[x].qp, min(a, b), max(a, b))
            y += 32
            oth[0] = cur[0]                              // the finished row's first pair becomes the other buffer's first pair
            if y >= bnd[sl]: break
            first = false;  swap(cur, oth)
        end_slice()
    return out
```
Notes. `cur[x]` is the pair of the macroblock being written; `intra_mb` / `inter_mb` read and update `cur[x].qi` / `cur[x].qp` in place (9.5).
After the swap `oth` holds the complete previous row (`oth[x]` = the pair used by macroblock `x` after its update,
`oth[x+1]` = the pair derived for the next one) and `cur[0]` holds the previous row's first pair, so the first macroblock of a new
row predicts its quantiser from the previous row's first macroblock; the pair `(16,16)` is only used at the start of a **slice**.
Contents of `cur`/`oth` at other positions are never read before being written. This differs from the model's smoothing (7.7), which
restarts at 16 at every row and clamps from the second row of the **frame**. In key frames `qp` is never used.
`clamp(v, lo, hi) = min(max(v, lo), hi)` on bytes. The `y` loop condition uses the same `y` across slices (the first row of slice `sl+1` is `bnd[sl]`).

### 9.3 Cursor semantics

`u8`/`s8`/`s16` reads advance the named record's cursor. Every read is bounds-checked (R4). "Peeking" (9.7, 9.8) scans ahead without
moving the cursor.

### 9.4 Block-type code (inter frames)

The writer keeps a list of four small integers, reset to `[2, 3, 1, 0]` at the start of every row. For a macroblock of block type `t`
(from record 1), with `l0..l3` the current list:
```
t == l0:  put(1, 1)                                              // list unchanged
t == l1:  put(2, 2);  list = [t, l0, l2, l3]
t == l2:  put(3, 0);  list = [l0, t, l1, 0]                      // note the 0 in the last position
else:     put(3, 4);  list = [l0, l1, t, l2]                     // taken for t == l3 AND for any value not in the first three entries; l3 is not compared
```
(Tests are made in this order. `[l0, t, l1, 0]` can create duplicate entries; that is the specified behaviour.)

### 9.5 Quantiser code and the quantiser pairs

`put_q(q, prev)`; `q` is the **signed byte** (`s8`) from record 4 (intra) or 7 (inter), `prev` the **unsigned byte** of the pair
(`cur[x].qi` for intra, `cur[x].qp` for inter), computed in 32-bit signed arithmetic:
```
d = q - prev                  // q sign-extended: q = -5, prev = 251 gives d = -256
a = |d|
a < 3:   put(a + 1, 1 << a)                       // a = 0,1,2:  "1", "10"-style: values 1, 2, 4 in 1, 2, 3 bits
a >= 3:  put(3, 0);   a < 5: put(2, 2*a - 5)       // a = 3: 1; a = 4: 3
                       else:  put(6, 2*a - 10)     // a = 5..36 fits; a >= 37 OVERFLOWS the 6-bit field (9.1)
if d != 0: put(1, d < 0 ? 1 : 0)
the caller then stores  pair.q = q & 255            // the pair byte becomes the unsigned byte (intra: qi, inter: qp)
```
A quantiser byte of 128 or more is read as a negative number while the pair byte stays unsigned, so `d` can reach +-256 (the model's
`q` reaches 226 to 251 in frame 0 of the four alpha streams of section 10, the only frames of the vectors with such values); `|d| >= 37` overflows the 6-bit field and the sum-not-mask
semantics of 9.1 then matters (`put(6, 502)` occurs in real data).

### 9.6 Macroblocks

```
intra_mb(pair):                                   // key frames; type 0 of inter frames
    q = s8(record4.u8());  put_q(q, pair.qi);  pair.qi = q & 255
    luma_group(states[0], record5, record6)
    chroma_group(states[1], record5, record6)     // U
    chroma_group(states[2], record5, record6)     // V
    if alpha: luma_group(states[3], record5, record6)
inter_mb(pair):                                   // type 3, AFTER motion()
    q = s8(record7.u8());  put_q(q, pair.qp);  pair.qp = q & 255
    luma_group(states[4], record8, record9)
    c = record7.u8();  put(1, c != 0 ? 1 : 0)
    if c == 0:  states[5] = 0;  states[6] = 0
    else:       chroma_group(states[5], record8, record9);  chroma_group(states[6], record8, record9)
    if alpha: luma_group(states[7], record8, record9)
motion():  motion_vectors(record2)                // 9.10
```
### 9.7 Luma-like group (luma, alpha: 16 blocks)

`luma_group(st&, recDC, recAC)`; `st` is the group's state word (`u32`, 0 at the start of each row).
```
cbp = 0;  p = AC cursor (peek)
for b in 0..15:  n = byte at p;  if n != 0: cbp |= 1 << b;  p += 1 + 2*n   else  p += 1        // pattern of non-empty blocks; no cursor movement
pop = popcount16(st)                                   // the low 16 bits of the state
if pop < 8:  mask = 0;      k = pop
else:        mask = 0xFFFF; k = 16 - pop
x = mask ^ cbp
put(1, x == 0 ? 1 : 0)
if x != 0:
    if k < 4:  for i in 0..3: nib = (x >> (4*i)) & 15;   if nib == 0: put(1, 1)  else  put(5, 2*nib)
    else:      put(16, x)
newst = cbp
if cbp != 0:                                           // (frame flag 0x40000 is required, so there is no other case)
    b = recDC.u8();  put(1, b != 0 ? 1 : 0);   if b != 0: newst = cbp + (cbp << 16)       // u32
st = newst
v[0..15] = 16 x s16 from recDC;   dc_group(v, 16)
s = st;  for k in 0..3:  ac_group(s, recAC);  s = s >> 4
```
(The "VLC selector" byte `b` is the model's `f` of the group; when the group has no non-empty block no byte exists.)

### 9.8 Chroma group (U or V: 4 blocks)

`chroma_group(st&, recDC, recAC)`:
```
cb = 0;  p = AC cursor (peek);  for b in 0..3: n = byte at p;  if n != 0: cb |= 1 << b;  p += 1 + 2*n  else p += 1
u = CHROMA_MAP[st & 15] + (st & 0xF0000)               // table chroma_pattern_map
flag = recDC.u8()                                      // the model's b1
if flag == 0:   put(5, 2*cb);  b = recDC.u8();  put(1, b != 0 ? 1 : 0);   u = cb + (b != 0 ? cb << 16 : 0)       // the model's f
else:           put(1, 1)                              // u stays the predicted pattern
st = u
v[0..3] = 4 x s16 from recDC;  dc_group(v, 4)
ac_group(u, recAC)
```
### 9.9 DC values and AC coefficient lists

```
put_dc(v):  a = |v|
    a < 4:   put(a + 1, 2^a - 1)                       // a ones then a zero
    else:    u = a - 2;  n = bitlen(u);  put(n + 3, 2^(n+2) - 1);  put(n - 1, u & (2^(n-1) - 1))
    if v != 0: put(1, v < 0 ? 1 : 0)
dc_group(v[0..cnt-1], cnt):  any = (some v[i] != 0);  put(1, any);  if any: for i: put_dc(v[i])
```
(When all values are zero the writer emits the canonical single `0` bit; see section 10.)

`ac_group(state, recAC)` writes 4 consecutive blocks from the AC record. `T` = `ac_symbol_codes_hi` if `(state & 0xFFFF0000) != 0`
else `ac_symbol_codes_lo` (`tables.json`): `T[i] = (code, len)`, written with `put(len, code)`. For luma-like groups the
`state` passed for the k-th call is `st >> (4*k)` (see 9.7); for chroma it is `u`.
```
sym(i):          put(T[i].len, T[i].code)
value(v):        a = |v|
                 a < 4:  put(a, small[a])                // small = {0, 0, 1, 3}; a = 0 writes nothing
                 else:   u = a - 2;  n = bitlen(u);  put(n + 2, 2^(n+1) - 1);  put(n - 1, u & (2^(n-1) - 1))
                 put(1, v < 0 ? 1 : 0)
ac_group(state, recAC):
  repeat 4 times:                                          // one block per iteration
    n = recAC.u8();   if n == 0: continue                 // an empty block writes nothing at all (no end-of-block symbol)
    P[1..n] = n x s16 from recAC;   P[k] = 0 for k > n    // 1-based coefficient positions; P has 66 entries, indices 0..65 (see below)
    pos = 1;  left = 0
    loop:
        left = left - 1
        v = P[pos]
        if left < 1:                                       // a new symbol is needed
            if v == 0:                                     // a run of zeros followed by a value
                next = pos + 1
                while P[next] == 0:  next += 1;  if next > n: break
                r = next - pos                              // number of zeros starting at pos (1 .. n+2-pos; n+2-pos only when pos == n)
                if r > 10:  sym(12);  put(6, r)  else  sym(r + 1)
                v = P[next];   next += 1;   left = 0       // v is the value after the run (0 only if the list ends with zeros)
            else:
                next = pos + 1
                if pos + 6 <= n and P[pos+1] .. P[pos+6] are all non-zero:  sym(0);  left = 7      // "seven non-zero coefficients" marker
                else:                                                           sym(1);  left = 0   // "no zeros skipped"
        else:
            next = pos + 1                                  // inside a seven-run: no symbol
        value(v)
        if n < next: break
        pos = next
    if next < 64:  sym(13)                                  // end of block (not written when the block runs to position 63)
```
The seven-run marker covers the current coefficient and the next six (the following 6 iterations have `left` from 6 down to 1 and write only
values). All coefficients are written in order; `next` after the last iteration is the position following the last written coefficient.
(In every real list the last coefficient is non-zero; the zero-extension rules above define the behaviour otherwise. The
count `n` is at most 63 (rule R3). The highest index read is `n + 2 = 65`: for `pos == n` with `P[n] == 0`, `next` starts at `n + 1`, the
scan moves it to `n + 2` and `v = P[n + 2]`; so **`P` needs 66 entries (0..65), all zero beyond `n`**, and a buffer of 65 entries is an out-of-bounds read.)

### 9.10 Motion vectors

```
motion_vectors(rec2):
    s = rec2.u8();   put(1, s != 0 ? 1 : 0);   nv = s ? 1 : 4
    repeat for the x components, then for the y components:  for i in 0 .. nv-1:
        v = s16 from rec2;  a = |v|
        a < 8:  put(MV[v + 7].len, MV[v + 7].code)                 // table mv_component_codes
        else:   hb = bitlen(a) - 1                                  // floor(log2(a)); 3..13 because a < 16384
                put(hb + 2, 2^(hb+1));  put(hb + 1, (v >= 0 ? 1 : 0) + 2*(a - 2^hb))
```
(The original's code for `a >= 16384`, `put(32, ...)`, is never reached: the model rejects such components, 7.5.)

### 9.11 Flag arrays

`flag_array_write(N)` reads from record 3: `mode = u8`, then `ceil(N/8)` bytes (the bits `b[0..N-1]`, bit `i` = bit `i%8` of byte `i/8`).
```
put(1, mode != 0 ? 1 : 0)
mode == 0:  for each byte of the array, in order:  nb = min(8, bits left);  put(nb, byte)
mode != 0:                                       // run-length style coding of the bit array
    p = 0;  rem = N;  md = 0;  cur = 0
    while rem != 0:
        k = (rem < 4) ? 2 : (rem < 16 ? 4 : 5);   maxrun = 2^k - 1
        wl = (md == 3) ? k : k + 1                 // window length
        if md == 3:  cur = cur ^ 1   else  cur = b[p]
        p += 1;   rest = rem - 1;   wl = min(wl, rest)
        same = (b[p .. p+wl-1] are all equal to cur)       // true for an empty window
        if same:
            put(1, 1);  if md != 3: put(1, cur)
            p += wl;  rem2 = rest - wl
            if rem2 == 0: return
            L = min(rem2, maxrun);  ext = 0
            while ext < L and b[p] == cur:  p += 1;  ext += 1
            md = (ext < L) ? 3 : 1;   put(k, ext);   rem = rem2 - ext
        else:
            put(1, 0);  if md != 3: put(1, cur)
            nb = min(rest, 4);  bits = sum over i < nb of b[p+i] << i;  put(nb, bits);  p += nb;  rem = rest - nb;  md = 2
```
Initial `cur` is 0 (it is only read after being assigned in the `md == 3` case, which needs a previous iteration). The array bytes of mode 0
and mode 1 occupy the same number of bytes in record 3.

## 10. Output, and its relation to the original Bink file

The output of `bink_decode` is the concatenation of: the file header block output (5.6: 48-byte Bink 2 header, audio
descriptors, frame index), then for every frame the bytes of 3.3 (audio packet, frame header words, writer words).

**Relation to the original file.** The header, the audio descriptors, the frame index and the audio packets are identical to the
original. Over the 25,243 frames of the 93 vectors, 24,628 frames (97.6 %) are byte-identical to the frames of the original
file, 18 streams are completely identical, and 615 frames differ: 412 with the same length, 140 shorter by 4 bytes, 26 by 8, 19 by 12 and
14 by 16 bytes, and 4 longer (frame 0 of the streams s062, s074, s079, s080 by 4,184 .. 7,404 bytes). The cause of all but the four is understood: the
original encoder sometimes wrote the "any DC value non-zero" bit of a DC group (9.9) as 1 although every value was zero (then
1 + `n` zero DC codes follow), a choice the record streams do not carry; this writer emits the canonical `0`. (An experiment that
peeked at the original bit and emitted `1` plus zero codes there made 25,239 of 25,243 frames identical.) The four exceptions are the first frames of
four alpha streams (small original frames, about 7 bits per macroblock); the decoder's output for them is whatever the algorithm above
produces (their frame 0 contains the quantiser overflow of 9.1/9.5; no other frame of the 93 vectors does). The slice offsets in a frame header are the original's, so for a shorter or longer
frame they do not match the written slices; and **the frame index in the file header must not be used to cut the output into frames**.

Consequently the output length differs slightly from the original file's (in the vectors from 0 to 120 bytes shorter, except the four streams, which are 4.2 to 7.4 KB longer).
**Bit-exactness against the output of the original decoder is the requirement**, because a later stage applies a zstd patch
made against exactly that output (the patch is produced from the original file and the original decoder's output); a decoder that
reproduces the *original file* instead (for example one that emits non-canonical zero-DC flags) would be wrong for this
purpose. The 93 vectors give the exact expected output.

## 11. Errors and robustness

Any failed check makes `bink_decode` return false with a short message and leaves `*out` empty. The decoder is fed hostile input in tests: it must
**never read or write out of bounds, never loop without bound, never allocate from an unchecked length, and report allocation failure as an error**.
There is no checksum in the stream: a corrupted payload may legitimately decode to garbage without any error; for such inputs the only requirements are
that the call terminates, within bounded memory and time, without a sanitizer report (the test cases `robust-*`). Only the vectors `err-*` and
the structural checks below must fail.

| id | check |
|---|---|
| C1 | input shorter than 4 bytes; magic not `42 50 4B 02`; no tag byte; the tag byte's low 2 bits not 2 (raw copies, an empty stream or end tag instead of a block); block magic not `42 50 4B 01` |
| C2 | `N`, `L`, the RC#2 bytes, `HB` or a chunk extending beyond the input; `HB` negative |
| C3 | after the last chunk: no byte left, or its low 2 bits not 3 ("no end tag"; a second block `& 3 == 2` and raw tags are unsupported) |
| C4 | the cumulative chunk sizes become negative or exceed the remaining input; the audio packets do not fill the audio chunk exactly (or a packet overruns it) |
| H1 | file magic not `KB2`; revision not `j` or `n` |
| H2..H6 | the geometry rules G1..G6 (section 6) |
| R1 | a model-table decision at byte offset `>= 0x5449260` (every context offset is computed in unsigned 64-bit arithmetic without wrap) |
| R2 | any range coder (RC#2, header block, a chunk) reads more than 8 bytes past the end of its data (the 9th virtual byte) |
| R3 | `frame_flags & 0x40000 == 0`; block-count class `pn >= 6`; DC class `z > 14`; AC class `z > 17`; motion component of magnitude `>= 16384` |
| R4 | the writer reads past the end of a record; or a record is not fully consumed at the end of the frame |
| R5 | the records of one frame together exceed 2^28 bytes (checked at least once per macroblock) |
| R6 | the output (header, audio, frames) would exceed 2^31 bytes (the writer checks `output so far + 4*words of the frame so far` at least once per macroblock row, and 3.3 after every frame); an allocation fails |

Rationale and measured margins (over the 93 vectors): the largest `pos - len` of any range coder is 3 (limit 8); intra quantiser <= 251,
inter quantiser <= 36; block count `<= 63`; DC class `<= 8`, AC class `<= 13`; motion class `<= 11`, magnitude `<= 3746`; every record is consumed exactly
in every frame; the audio packets fill the audio chunk exactly; no AC list ends with a zero coefficient; whenever the frame flag `0x40000` is set, an "empty" luma-like
group (`f = 2`) is decoded exactly when all its counts are zero (this is why a lost synchronisation between the model and the
writer can only occur on corrupt data, and why R4 detects it).

Why the checks give memory safety: (a) every table access goes through `dec`, which checks R1 (the contexts are products of registers that corrupt data can drive
to huge values, e.g. a wrapped quantiser); (b) all loops are bounded by structure (`nframes <= 2^24`, `ncols <= 512`, rows, 16/4 blocks, `cnt <= 63`) or by
R2/R3 (unary loops, the header lists); (c) record cursors are bounds-checked; (d) per-frame arrays are sized from the validated geometry; (e) shifts are
only by amounts `<= 31` (`2^z` with `z <= 17`, `put` widths `<= 32`).

Order of errors: any failure ends the decode; which of several failing rules is reported is not specified.

## 12. Threading, memory and performance

**One call = one decode, single-threaded**; `bink_decode` has no global mutable state (the constant tables are `static const`) and is
reentrant: the container layer runs many calls in parallel. The tests decode the same input with 1 and with 4 threads at the same time and require identical results.

**Memory per call**: the model table (88.38 MB when completely touched; with the zero-filled XOR trick of 7.1 only the touched pages: measured 45 MB peak
resident for the smallest vector, 4.6 KB in / 142 KB out), the input (borrowed), the output vector (1.0 to 1.2 times the input in the vectors;
`out->reserve` of a guess such as `n + n/4 + 1 MiB`, capped at 2^31, avoids repeated reallocation; the vector must be allowed to grow past the guess),
per-frame records (a few MB) and one bit-writer word vector per frame. The largest vector (58 MB in, 72 MB out) needs about 260 MB peak resident
(measured, zero-filled table; a table filled with `0x8000` up front adds up to 88 MB for small streams).

**Speed.** A straightforward scalar implementation of this document (`g++ -O2`, no tuning) runs at about 12 to 17 MB/s of output per core when one decode runs alone
(measured: the largest vector, 72 MB out, 4.3 s; 68 MB out, 3.9 s) and about 10 to 14 MB/s per core when 16 decodes run at once (memory-bound: all 93 vectors, 525 MB of
output, took 5.4 s wall / 43 core-seconds on 16 parallel processes). The cost is
dominated by (1) the model decisions (`dec`): a dependent chain of random accesses into the 88 MB table (cache and TLB misses) with a multiply and a
data-dependent branch each, (2) the writer's `put` calls and AC lists. Where care or optimisation is allowed:
- `dec` must stay a branchy bit-exact range coder (the multiply is `u32 x u16` into 64 bits, a shift by 16); use `__builtin_expect` for the renormalisation loop (taken about once per 8 decisions on average);
- offsets: the context sums are built from registers; compute `S + ...` once per group, hoist the invariant parts (`H*0x200 + colx + qb*0x2000` etc.), and prefetch the AC and DC tables of the next block while the current one is decoded;
- the AC loop of `plane_group` is the hottest part (the tables for `s`, `sh`, `pk` are tiny state machines);
- the table may use huge pages (`madvise`) to reduce TLB misses; any layout change must preserve the exact flat offsets semantics (a bijection of cells is allowed in principle, but the XOR/zero trick above is the only recommended deviation);
- the model and the writer may be fused per macroblock (the writer consumes in the model's order), saving the record memory, provided R4 is still enforced for corrupt data (or the fused code simply fails when the writer would underrun);
- everything must stay bit-identical; there is no floating point; `put` can keep a 64-bit staging area only if it reproduces the 32-bit semantics of 9.1 exactly (including field overflow).

## 13. Libraries

None. Standard C++17 only (`<vector>`, `<string>`, `<cstdint>`, `<cstring>`, `<cstdlib>` for `calloc`). No SIMD is needed.

## 14. Interface and files

```cpp
// src/codecs/bink.h
namespace arcthaw {
// Decodes the compressed stream in[0..n) (section 3) and stores the output in *out (replacing its contents).
// Returns false with a short message in *err (if non-null) on any error of section 11; *out is then empty (release its memory:
// `std::vector<uint8_t>().swap(*out)`).
// Thread-safe, no global state; one call uses one thread.
bool bink_decode(const uint8_t* in, size_t n, std::vector<uint8_t>* out, std::string* err);
}
```
The declaration is the one already used by `src/codecs/xtool_bink.h` (identical signature; the two headers may both declare it).

Files to create: `src/codecs/bink.h`, `src/codecs/bink.cpp` (plus helpers `src/codecs/bink_*.cpp` / `bink_*.h`, for example `bink_tables.h` for the tables of
`bink_data/tables.json` as constant arrays, `bink_model.*`, `bink_writer.*`), `tests/bink_test.cpp`. Do not edit other files.
Compile: `g++ -std=c++17 -O2 tests/bink_test.cpp src/codecs/bink*.cpp -lpthread`.

`tests/bink_test.cpp` is a runner like `tests/rpf_test.cpp`: argument 1 = cases directory, optional argument 2 = name filter (substring).
`NAME.in` is a compressed stream; for every case without an `err-`/`robust-` prefix `NAME.out` is the exact expected decoder output. For each case the runner
performs run A (one `bink_decode` call on the calling thread) and run B (4 threads, each calling `bink_decode` on the same input at the same time, each with its
own output vector) and requires: identical success/failure and identical output bytes in all five results; for `NAME.out` cases success and output equal to the file;
`err-*.in`: failure; `robust-*.in`: only termination (success or failure; both are PASS provided the runs agree). It prints `PASS name (...)`/`FAIL name (...)` per case, a final
line `N passed, M failed`, and the peak RSS (`getrusage`); exit status non-zero on any failure; it caps the address space (for example 8 GiB) at start.
Inputs and outputs of up to 72 MB are read fully into memory.

## 15. Test vectors

`work/vec-bink/cases/` (described by `bink_data/vectors_manifest.json`, with the size and sha256 of every file):

- `s000 .. s092` (`.in` -> `.out`): 93 real compressed streams (4.6 KB .. 58 MB) and the exact outputs of the original decoder (50 KB .. 72 MB; 525 MB in total).
  They cover: 83 `KB2n` and 10 `KB2j` streams; 512x256 .. 2560x1440; 4 and 8 slices; alpha (`0x100000`) and non-alpha; 0, 1, 2 or 4 audio tracks (the 93 `s` streams have 0 or 1); all four flag-array combinations;
  key and inter frames; heights that are not multiples of 32 (468, 558, 1080); 25,243 frames in total.
- `m000 .. m029` (`.in` -> `.out`): 30 more real streams (4.1 MB .. 330 MB in; 4.8 MB .. 374 MB out; 2.7 GB of expected output in total) taken from a later part of the same
  archive. Every one has **2 audio tracks, except `m005` which has 4**. They exercise the multi-track header block (5.1 step 4) and the per-frame audio packets
  (3.3), and the largest decoder outputs and call times of the whole set (see section 12).
- `err-bad-magic`, `err-empty`, `err-garbage`, `err-no-trailer-tag` (a valid stream whose 25-byte trailer was removed), `err-trunc-end` (cut inside the last chunk),
  `err-trunc-magic`, `err-trunc-mid`, `err-trunc-rc1`: must fail.
- `robust-corrupt-early`, `robust-corrupt-mid` (a valid 4.6 KB stream with one corrupted byte early / in the middle): must terminate without a sanitizer
  report. (A decoder without the limits R3 and R4 overflows an internal AC-list buffer on `robust-corrupt-mid`; with them the decode fails with
"block count class" or a similar message. A conforming decoder may succeed or fail on either case.)

`vectors_manifest.json` also has, for every real stream, the length and sha256 of the **header part** of the output (5.6), so that the header block can be
checked on its own, and a `debug_checkpoints` section for three small streams (`s028`: 512x512 alpha `KB2j`, 15 frames; `s058`; `s059`: 1920x1080, 150 frames): the
output offset after the end of every frame and the sha256 of every frame, to locate the first wrong frame.

Run the whole suite also under `-fsanitize=address,undefined` (the larger vectors take a few minutes).

## 16. Things this spec does not decide

- Raw outer tags (0 and 1), more than one compressed block, other file kinds/revisions, header flags other than the table of section 1,
  2- and 3-slice files, `ph < 128`, more than 8 audio tracks, frames with flag `0x40000` clear, motion components `>= 2^14`: rejected (the original's behaviour for them was never
  observed, and for several of them only read from code). A future corpus that needs one of them requires a new analysis.
- The meaning of the 44+4 header bytes (only the fields of 5.1 step 3 are used), the 42 numbers of RC#1, the symbols of the skipped list in the header block, the exact
  purpose of the flag bytes `f` / `b1` / "VLC selector", and why the AC sign context uses the DC sign class: not needed, not decided.
- The cause of the four large first frames (s062, s074, s079, s080 frame 0): unexplained (hypothesis: the compressor parsed them with the wrong plane syntax). The decoder's
  output for them is defined by the algorithm (including field overflow) and verified byte for byte on those four vectors.
- What the original does after the last frame (it reads one more size, -1), for trailing bytes after the end tag (ignored here), for a truncated trailer (accepted here) and
  for bytes past the end of a range-coder buffer (it reads stale bytes; zeros here; irrelevant for valid data).
- Strictness choices of this spec (not observable on valid data): exact fit of the audio packets, exact consumption of every record, the limits of section 11
  (`nframes`, dimensions, class limits, overrun 8, record cap, output cap). A stream rejected by one of them but accepted by the original would be a spec bug; none of the 93 vectors triggers them.
- Allocation strategy, internal layout of the table (if bit-identical), any optimisation.
- Which error message is reported when several rules fail.

## 17. Data files (`docs/specs/bink_data/`)

| file | content |
|---|---|
| `tables.json` | the constant tables: AC symbol codes (two tables), AC small value codes, motion component codes, chroma pattern map, slice counts, the initial block-type list, the model size |
| `model_layout.json` | all base offsets of the flat model table (as hex strings), the six plane-group sets and their sub-table offsets, the prelude offsets |
| `observed_extents.json` | informative: minimum and maximum offset reached by every logical table over the 93 vectors |
| `vectors_manifest.json` | sizes and sha256 of the vectors, decoded header fields of the real streams, expected results of the err/robust cases |
| `README.md` | the description of each file |

## 18. Checklist for the integrator

1. Build with the compile line of section 14; run `tests/bink_test <cases>`: all 93 real vectors exact (sha256 as in the manifest), the 8 `err-*` cases failing, the 2
   `robust-*` cases terminating, with 1 and 4 concurrent decodes giving identical results; `N passed, 0 failed`.
2. Run the suite under `-fsanitize=address,undefined`, and a fuzz pass (single-byte flips, truncations and splices of `s058`/`s059`, a few thousand each, with a
   timeout of a few seconds per case): no crash, no hang, no sanitizer report.
3. Check the peak RSS of a decode of the largest vector (about 260 MB) and of the smallest (about 45 MB with the zero-filled table).
4. Check that decoding 8 vectors concurrently gives the same results as decoding them one by one (no hidden global state).
5. Check that `xtool_bink_test` links and passes with the real `bink_decode` in place of its stand-in for a few vectors (the output of `bink_decode` for `sNNN` is the
   file `work/vec-bink/cases/sNNN.out`).
6. Do not "improve" the output: no canonical frame sizes, no slice-offset recomputation, no zero-DC flags, no original-file reconstruction.
