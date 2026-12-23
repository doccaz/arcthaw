# Spec: the `magic2` ("lolz") stream decoder

Behaviour-only specification. It describes bytes in and bytes out: every formula, table, state variable and update
rule needed to re-create the output of one codec, with exact pseudocode. It contains no code from any tool, and the
implementer must not look at any binary, decompiler output, analysis notes or reference code of the original; use only
this document, the files in `docs/specs/magic2_data/` (section 16), the test vectors (section 14) and the interface
style of the existing codec headers.

Contents: 1 purpose and scope, 2 conventions, 3 stream layout, 4 segments and commands, 5 entropy-coding primitives,
6 control block, 7 chunk decoder (literals and matches), 8 typed words, 9 model state, 10 errors and robustness,
11 performance and threading, 12 libraries, 13 interface, 14 test vectors, 15 things this spec does not decide,
16 data files, 17 integrator checklist.

## 1. Purpose and scope

A stage of an archive pipeline receives a byte stream produced by a compressor that works on very large inputs
(hundreds of GB over a whole archive; most of it is game data: executable images, tables and block-compressed
textures). The compressor cut its input into **segments** of 512 MiB (the last one may be shorter) and compressed each
segment independently into two blocks:

- a **control block** (block A, 2 KB to 125 KB): a short entropy-coded list of *commands*;
- a **data block** (block B, up to about 530 MB): the concatenation of one *payload* per command.

Each command says "the next `rawlen` bytes of the segment are produced from `complen` bytes of block B by method
`op`". Three kinds of method exist:

1. **stored** (`op = 0x3F`): the payload is the data itself;
2. **core** (`op` in {0, 0xC, 0xD, 0xE, 0xF}): an LZ-style byte coder (literals, matches with a 22-entry distance
   list, a 16-state machine, adaptive probability models, a range-ANS entropy coder). The ops differ only in the
   period of a position-dependent context ("class"): 1, 2, 4, 8 or 16 bytes;
3. **typed** (`op` in 1..7): the same literal/match coder, plus *typed words*: fields of block-compressed texture
   data (BC1/DXT1, BC2/DXT3, BC3/DXT5 blocks, or raw 1 to 4 byte pixels) predicted from their left and upper
   neighbours by specialised models. A command's `aux` value (the texture width) selects the "block above" neighbour.

This stage reverses all of that: it reads the stream, decodes each segment, and writes the concatenation of all
segment outputs. The decoder is **bit-exact**: one wrong detail desynchronises the adaptive models for the rest of the
segment, and every modelled payload carries a hard end-state check (section 7.9) that detects this.

Scope: exactly the codec variant used by the three real archives (one header value set, section 3.1). Everything else
(other header values, other ops, the "ROLZ" match kind, other model variants) is **rejected as unsupported**, never
guessed. The real data is 368 GB of output, so the decoder must be a fast, **multi-threaded streaming filter**
(section 11). A scalar C++17 implementation reaches roughly 35 to 80 MB/s per thread; SSE2 or auto-vectorisation of
the 16-lane loops is welcome but must be **bit-identical**.

## 2. Conventions

- All multi-byte integers in the stream are little-endian. `u8 u16 u32 u64` are unsigned, `i16 i32 i64` signed
  two's-complement. In pseudocode `a = b` is assignment, `==` comparison, `//` a comment.
- **Wrapping**: arithmetic on `u16` values (CDF entries, probabilities, mixing weights, `s16` lanes) wraps modulo 2^16,
  on `u32` modulo 2^32, unless a statement says "exact". Every place where wrapping can actually occur is called out.
- `>>` on a signed value is an **arithmetic** (flooring) shift, on an unsigned value a logical shift. `<<` never loses
  bits in this spec unless a mask is shown.
- `mulhu16(a, b) = (a * b) >> 16` with `a, b` as `u16` and the product as `u32` (the high half of the unsigned 16x16
  multiply).
- `bitlen(v)`: the number of significant bits of the unsigned value `v`: `bitlen(0) = 0`, `bitlen(1) = 1`,
  `bitlen(255) = 8`, `bitlen(2^31) = 32`.
- `abs1c(x)` for a signed `x`: `x < 0 ? ~x : x` (one's-complement magnitude, equal to `-x - 1` for negative `x`).
- `zigzag(e, nb)` for a residual `d` taken modulo `2^nb`: let `e` be `d` interpreted as a signed `nb`-bit number
  (`-2^(nb-1) .. 2^(nb-1)-1`); the result is `2e` if `e >= 0` else `-2e - 1`. `unzig(t, Q, nb)` is its inverse added to
  a prediction: `m = t >> 1; e = (t & 1) ? -m - 1 : m; result = (Q + e) mod 2^nb`.
- `min`, `max` have their usual meaning. `floor(a / b)` is exact integer division of non-negative numbers.
- **Window**: `W(i)` is the byte `i` of the output of the current segment (`i = 0` is the first output byte). By
  definition `W(i) = 0` for every `i < 0` (the segment is preceded by a zero prefix of 131072 bytes; no check in this
  spec ever lets a read go below `-131072`). `W(i)` is only ever read for `i < pos`, where `pos` is the position of
  the event being decoded (the checks in sections 7 and 8 guarantee it).
- "Fail" / "error" means: the decode function returns false with a short message (section 10).

## 3. Stream layout

```
Header                          11 bytes
Segment pair*                   repeated:  u32 lenA ; A[lenA] ; u32 lenB ; B[lenB]      (lenA != 0)
Terminator                      u32 0   (in the place of lenA)
(end of input; any further byte is an error)
```

An *empty stream* is the 11 header bytes followed by the terminator (15 bytes) and decodes to zero bytes.

### 3.1 Header (11 bytes)

| bytes | name | rule |
|---|---|---|
| 0..3 | `d0` (u32) | must equal `0xEE284844` (bytes `44 48 28 EE`) |
| 4..7 | `d1` (u32) | must satisfy `(d1 & 0xFF0FFFFF) == 0xFF04001F`. Bits 20..23 are free (a thread-count field that the producing tool overwrote; the real archives carry 9, 9 and 3 there); they have no effect on the data |
| 8 | `d2` (u8) | must be 0 |
| 9..10 | `cap` (u16) | not used for decoding; it bounds the block sizes: every `lenB` must be at most `cap * 65536` (3.2). In the real archives `cap * 65536` is the maximum `lenB` rounded up to 64 KiB |

Any other value of `d0`, of the checked bits of `d1`, or of `d2` is an error ("unsupported header"). The three real
archives use `d0 = 0xEE284844`, `d1 = 0xFF94001F, 0xFF94001F, 0xFF34001F`, `d2 = 0`, `cap = 0x1F9F, 0x125B, 0x2000`.

What the supported header values mean (informative; this explains why other values are not supported, because they
would enable code paths this spec does not describe):

- `d0`: parallel-segment mode; selects the two-model-mixing literal coder; several small parameters that fix the
  context shifts used by the literal, match-kind and mixing-weight contexts (section 7.4: the shifts 4, 4, 0, 4, 0)
  and the typed-word expert modes (section 8: "adaptive 3-expert" type 2, "adaptive 4-expert" type 0, "single
  fixed expert" pixels).
- `d1` bits 24..31 (`0xFF`): segment size `(0xFF + 1) * 2 MiB = 512 MiB`; bits 13..19 (value 32): window `32 * 16 MiB = 512 MiB`,
  equal to the segment size, so no output byte is ever overwritten and a flat output buffer is enough; bits 8..12 (0): the
  smallest literal model set, and the "ROLZ" position tables are off; bits 0..7: a table size used only by those
  tables.
- `d2`: bit 0 is the "long-distance matcher with temporary files" flag; 0 here.

### 3.2 Segment pairs

- `lenA` (u32): `4 <= lenA <= 2^26`. (A real control block is 1.8 KB to 123 KB. The upper bound is an implementation
  limit; `0` is the terminator.)
- `lenB` (u32): `lenB <= cap * 65536` and `lenB <= 2^30`. `lenB = 0` is legal only for a command list that consists
  of the end marker alone (an empty segment, section 6.5).
- A segment whose output is shorter than 512 MiB (`2^29` bytes) must be the **last** segment of the stream: if another
  pair or anything but the terminator follows, fail. (In the real archives only the last segment of each archive is
  short: 300,952,793, 101,041,852 and 364,631,594 bytes.)
- The terminator must be followed by end of input.

Memory safety of reading: lengths come from untrusted input. Block A and block B must be read **incrementally** (for
example in chunks of at most 1 MiB appended to a buffer) so that a lying length cannot trigger a huge allocation before
the data exists; a short read (fewer bytes than announced) is an error ("truncated").

## 4. Segments and commands

### 4.1 Segment independence

Every segment is decoded from the **initial state** of everything (all models, the state machine, the distance list,
the two typed expert states, output position 0, a window that is all zeros before position 0). Nothing carries over
from the previous segment, so segments can be decoded in any order and in parallel; only the *output* must be
written in stream order. The output buffer of one segment is a flat array of `total = sum(rawlen)` bytes
(at most `2^29`); because the window of the original equals the segment size, no output byte is ever overwritten and
no wrap-around exists (the original keeps its window in 16 MiB pieces and has special code near their boundaries; that code
is not observable: all reads behave as reads of one flat array).

### 4.2 Procedure

```
decode_segment(A, lenA, B, lenB, header) -> out[0 .. total):
    check_header(header)                                   // 3.1, and lenB <= cap*65536
    cmds = parse_control(A, lenA)                          // section 6: ends at the end marker, all checks inside
    total = sum(cmds[i].rawlen)                            // <= 2^29
    require sum(cmds[i].complen) == lenB                   // else fail "block B size mismatch"
    init_models(); pos = 0; state = 0; rep[0..21] = 0      // section 9
    mode2 = 0x2000; mode0 = 0x6000                         // typed expert states (section 8.1)
    boff = 0
    for c in cmds (in order):
        payload = B[boff .. boff + c.complen); boff += c.complen
        if c.op == 0x3F: out[pos .. pos + c.rawlen) = payload; pos += c.rawlen     // stored: nothing else changes
        else decode_chunk(c, payload)                                               // section 7
    require pos == total
```

A stored command touches **no** model, does not change `state`, the distance list or the expert states; it only
advances the window. (The "previous byte" of the next modelled command is simply the last stored byte.)
Stored payloads carry no checksum, so corruption inside a stored payload is not detectable by this decoder.

State that **persists across commands inside a segment**: the output/window, `state` (0..15), the 22-entry distance
list `rep[]`, all adaptive models of sections 7 and 8, the two expert states `mode2`, `mode0`.
State that is **recomputed at every command**: the period mask, the default distance `deflt`, the pitch (below), the
class phase origin (`cmd_start`, the output position where the command starts) and a fresh rANS state per payload.

### 4.3 Ops

| op | kind | period mask `M` | class row (class of position `p`: `row[(p - cmd_start) & M]`) |
|---|---|---|---|
| 0x00 | core | 0 | `[0]` |
| 0x0C | core | 1 | `[1, 2]` |
| 0x0D | core | 3 | `[3, 4, 5, 6]` |
| 0x0E | core | 7 | `[7 .. 14]` |
| 0x0F | core | 15 | `[15 .. 30]` |
| 0x01 | typed, raw 1-byte pixels | 0 | `[55]` |
| 0x02 | typed, raw 2-byte pixels | 1 | `[56, 57]` |
| 0x03 | typed, raw 3-byte pixels | 0 | `[58]` (every position has class 58, there is no alignment) |
| 0x04 | typed, raw 4-byte pixels | 3 | `[61, 62, 63, 64]` |
| 0x05 | typed, BC1 (8-byte blocks) | 7 | `[31 .. 38]` |
| 0x06 | typed, BC2 (16-byte blocks) | 15 | `[39 .. 46, 31 .. 38]` |
| 0x07 | typed, BC3 (16-byte blocks) | 15 | `[47 .. 54, 31 .. 38]` |
| 0x3F | stored | - | - |

Every other op value (8, 9, 0xA, 0xB, 0x10..0x13, 0x20..0x24, 0x3E, anything else) is **unsupported**: fail. The
phase `(p - cmd_start) & M` is relative to the start of the **command**, not to the segment. There are 65 classes
(0..64).

**Word type of a class** (a typed word can only start at a position whose class has a type; all other classes have
none): class 31 -> type 2 (BC1 colour endpoints), 35 -> type 3 (BC1 index word), 39 -> type 4 (BC2 alpha), 47 -> type 0
(BC3 alpha endpoints), 49 -> type 1 (BC3 alpha indices), 55 -> type 5 (1-byte pixel), 56 -> type 6 (2-byte pixel),
58 -> type 7 (3-byte pixel), 61 -> type 8 (4-byte pixel). Word sizes in bytes: type 0: 2, 1: 6, 2: 4, 3: 4, 4: 8, 5: 1,
6: 2, 7: 3, 8: 4. Consequently the core ops 0, 0xC..0xF never produce typed words.

**Pitch** (used by typed words only). For ops 1..7 let `k = op` for ops 1..4 and `k = 2, 4, 4` for ops 5, 6, 7;
`pu = (u32)(aux * k)` (a 32-bit wrapping product); the command is invalid unless `pu == 0` or `16 <= pu <= 65536`;
`pitch = -(i64)pu` (so `pitch` is 0 or in `[-65536, -16]`). `pitch = 0` means "there is no block above". For all other
ops `pitch = 0` (their `aux` is always 0). Meaning (informative): `aux` is the image width in pixels, and `-pitch` is
the number of bytes from a word to the same word one row of blocks (or one pixel row) above it. In the real data
non-zero pitches lie in `[30, 32776]`.

**Default distance** `deflt = max(M, 7)`: 15 for ops 0xF, 6 and 7, and 7 for every other op (it is the value shifted
into the last slot of the distance list when an entry of the explicit part is promoted, 7.1).

## 5. Entropy-coding primitives

All entropy decoding is range-ANS with one 32-bit state `x` per payload, a 15-bit (or 14-bit) probability scale and
byte renormalisation, reading the payload forwards.

### 5.1 The rANS reader

```
init(payload, n):  if n < 4: fail;   x = LE32(payload[0..3]);   p = 4;   end = n
renorm():          while x < 0x00800000:  if p == end: fail("read past end");   x = (x << 8) | payload[p];   p = p + 1
```

`renorm()` is called after **every** primitive below. Reading past the end of the payload is an immediate error (the
original reads zeros there, which can loop forever on hostile data; valid payloads never need it, because they end
with `p == end` exactly). At the end of a payload the decoder requires `p == end` **and** `x == 0x00800000`
(section 7.9 and 6.5).

### 5.2 Binary decision `bin(P, B, S)`

`P` is an adaptive `u16` probability of the bit being **0** on a scale of `2^B` (`B` = 14 or 15); `S` is the
adaptation shift.

```
M = (1 << B) - 1;   bound = (x >> B) * P                      // u32
if (x & M) < P:    x = (x & M) + bound;        P = P + (((1 << B) - P) >> S);    bit = 0
else:              x = x - bound - P;          P = P - (P >> S);                bit = 1
renorm();   return bit
```

Uses: control block `bin(.., 15, S)` (S = 4 or 5); core decisions `bin(.., 14, 5)`; the two typed-0 variants of
section 8.1 (`b14`: scale 2^14, S = 4; `b15`: scale 2^15, S = 6).

### 5.3 Adaptive CDF (N symbols)

A CDF is `N + 1` `u16` entries `t[0..N]`, `t[0] = 0`, `t[N] = 0x8000`; symbol `s` has the interval `[t[s], t[s+1])`.
Initial value (all CDFs everywhere in this codec): `t[i] = floor(32768 * i / N)` for `i = 0..N` (so 16-ary: `2048 i`,
8-ary: `4096 i`, 4-ary: `8192 i`, 32-ary: `1024 i`, 7-ary: `0, 4681, 9362, 14043, 18724, 23405, 28086, 32768`, 9-ary:
`0, 3640, 7281, 10922, 14563, 18204, 21845, 25486, 29127, 32768`).

```
decode(t, N):                      // returns sym; caller then applies update(t, N, sym, c, S)
    s   = x & 0x7FFF
    idx = N;  for i = 0 .. N-1:  if t[i] > s: idx = i; break         // t[0] = 0 can never be > s
    sym = idx - 1;  lo = t[sym];  hi = t[idx]
    x   = (x >> 15) * (hi - lo) + (s - lo)
    update(t, N, sym, c, S);  renorm();  return sym

update(t, N, sym, c, S):           // "step" c and shift S are fixed per use (table 5.4)
    for i = 0 .. N-1:
        R = (i <= sym) ? c * i : 0x8000 + c * i - 1               // fits in 16 bits
        d = (i16)(u16)(R - t[i])                                  // 16-bit wrapping difference, as signed
        t[i] = (u16)(t[i] + (d >> S))                             // arithmetic shift, wrapping add
```

`t[0]` and `t[N]` never change, and `t[0..N]` stays non-decreasing with `t[i] < 0x8000` for `i < N` (the loops above
can use unsigned or signed compares alike). In SIMD form the 16-lane update is `paddw`, `psubw`, `psraw`, `paddw`
against a row table; the rows are given by the closed form above.

### 5.4 Parameter sets (N, step c, shift S)

| name | N | c | S | used for |
|---|---|---|---|---|
| `K16a` | 16 | 2 | 5 | control block op CDFs and number-model CDFs; distance-coder first stage and escape |
| `K16b` | 16 | 4 | 6 | literal nibble 1, match kind, number coder, distance stage 3, rep-index CDF; BC2 nibbles (type 4) |
| `K16c` | 16 | 8 | 7 | literal nibble 2, distance stage 4; pixel residual symbols (types 5..8), BC3 nibbles (type 0) |
| `K8a`  |  8 | 8 | 6 | kind-1 first level; type 2 planes and green nibbles; type 1 indices |
| `K8b`  |  8 | 16 | 7 | kind-1 second level, rep length |
| `K4`   |  4 | 32 | 7 | type 3 (BC1 indices) |
| `K7`   |  7 | 9 | 6 | type 2 expert 0 class |
| `K9`   |  9 | 7 | 6 | type 0 expert 0 class |
| `K32`  | 32 | 4 | 7 | type 2 experts 1 and 2 channel values |

### 5.5 Mixed 16-ary decode `decode_mixed(A, B, w)`

Used for literal nibbles, the match kind and the first stage of the distance coders. `A` and `B` are 16-ary CDFs and
`w` a `u16` weight (initially `0x8000`).

```
w2 = (u16)(0x10000 - w)
for i = 0 .. 15:  m[i] = (u16)( mulhu16(w, A[i]) + mulhu16(w2, B[i]) );    m[16] = 0x8000
decode a symbol from m exactly as in 5.3 (the same search and the same x update, using m instead of t, no update of m)
// weight update (uses the CDFs before their update; entry 16 of A and B is 0x8000):
nw = (u16)(w - (w >> 4))
if (u16)(B[sym+1] - B[sym]) <= (u16)(A[sym+1] - A[sym]):   nw = (u16)(nw + 0xFFF)
w = nw
update(A, 16, sym, c, S);  update(B, 16, sym, c, S);  renorm()          // same (c, S) for both
```

`w` always stays in `[15, 0xFFF0]` (`0xFFF0` is the fixed point when A is never worse than B; `15` when B is always
better). The mixed values `m[i]` are non-decreasing and below `0x8000`.

### 5.6 Raw bits `raw(n)`, `1 <= n <= 24`

```
v = x & ((1 << n) - 1);   x = x >> n;   renorm();   return v
```

## 6. Control block (block A)

Block A is one rANS stream (initial state = its first 4 bytes) that encodes the command list of the segment. It is
decoded to the end marker, and then it must be consumed exactly: `p == lenA` and `x == 0x00800000` after the last
primitive of the marker. (Every one of the 687 real control blocks contains the explicit end marker, also when the segment is a full 512 MiB,
and ends exactly in this state: there is no padding after the marker and decoding does not stop merely because 512 MiB
were produced.)

### 6.1 Models (initial values)

```
flagP[2]   : u16 = 0x4000 each                 // probability that the next command has a different op, context = previous flag
opA, opB   : two independent 16-ary CDFs (uniform), parameter set K16a
num[1..3]  : three independent "number models" (6.2): rawlen, complen, aux
prevflag = 0;  prevop = 0
```

### 6.2 Number model

```
state: zp[4] (u16, 0x4000);  hist = 0;  prevk = 0;  cdfA[32], cdfB[32] (16-ary uniform, K16a);  mant[32][64] (u16, 0x4000)

number():
    nz   = bin(zp[hist], 15, 4)                      // bit 1 means "non-zero"
    hist = ((hist << 1) | nz) & 3
    if nz == 0:  prevk = 0;  return 0
    s1 = decode16(cdfA[prevk], K16a)
    k  = (s1 == 15) ? 15 + decode16(cdfB[prevk], K16a) : s1          // bit length minus one, 0 .. 30
    v = 1;  node = 1
    repeat k times:  b = bin(mant[k][node], 15, 4);  node = ((node << 1) | b) & 63;  v = (v << 1) | b
    prevk = k + 1;  return v                                        // 1 .. 2^31 - 1
```

The context of the next number of the same model is `prevk` (the bit length of the previous number of that
model, or 0 after a zero) and `hist` (the last two zero/non-zero results). The three models are independent.

### 6.3 Command grammar

```
loop:
    f = bin(flagP[prevflag], 15, 5)                  // 0 = "op differs from the previous command's op", 1 = "same op"
    if f == 0:  prevflag = 0;  s = decode16(opA, K16a)
                if s < 15:  op = OPMAP[s]           // OPMAP = 0x00 01 02 03 04 05 06 07 08 0C 0D 0E 0F 3F 3E
                else:       decode16(opB, K16a); fail("escaped op")        // ops 0x10.. are unsupported
    else:       prevflag = 1;  op = prevop
    prevop  = op
    rawlen  = num[1].number()
    complen = (op == 0x3F) ? rawlen : num[2].number()
    aux     = (1 <= op <= 0x0B) ? num[3].number() : 0
    if op == 0x3F and rawlen == 0:  break            // END MARKER (always present, also in full 512 MiB segments)
    checks (6.4);  append (op, rawlen, complen, aux)
```

`prevop` starts at 0 and `prevflag` at 0. The end marker is a normal command (so its flag may be 1 if the previous
command was stored): op `0x3F` with `rawlen = 0`; `complen = 0` and no `aux` follow from the grammar.

### 6.4 Checks per command

- `op` must be supported (section 4.3), else fail "unsupported op".
- `rawlen >= 1` (a zero `rawlen` on any op but the marker is an error).
- modelled ops (`op != 0x3F`): `complen >= 4`. (Real data: `4 <= complen < rawlen`; `complen >= rawlen` is not
  rejected.)
- running sum of `rawlen` (use 64-bit): must stay `<= 2^29`.
- number of commands `<= 2^22` (implementation limit: real segments have at most 52,159; this bounds the memory a
  hostile block can take).
- `aux` is irrelevant for ops 0, 0xC..0xF and 0x3F (always 0 there); for ops 1..7 see "pitch" in section 4.3.

### 6.5 After the marker

`p == lenA` and `x == 0x00800000` (else fail "control block end state"). Then `sum(complen) == lenB` (4.2), and, if the
caller supplies an output capacity, `total <= capacity`. A command list with no commands but the marker is legal
(`total = 0`, `lenB = 0`).

The control-block parser needs only the three number models and two CDFs: about 20 KB of state.

## 7. Chunk decoder (modelled commands)

A modelled command (`op` in 0, 1..7, 0xC..0xF) is an independent rANS stream: its payload of `complen` bytes
produces exactly `rawlen` output bytes at the current window position. The decoder state that belongs to the segment
(not to the command) is listed in section 4.2.

```
decode_chunk(op, rawlen, aux, payload, complen):
    init rANS reader on payload                       // 5.1 (fails if complen < 4)
    cmd_start = pos;   end = pos + rawlen
    M = period mask of op (4.3);  deflt = max(M, 7);  pitch = pitch of the command (4.3, fail if invalid)
    while pos < end:  decode_event()                  // 7.3 .. 7.5, 8
    require (p == complen and x == 0x00800000)        // 7.9
```

### 7.1 Distance list and state

`state` (0..15, initially 0) is a 16-state history machine. `rep[0..21]` are 22 `u32` "stored distances" (initially
all 0). A stored distance `D` means "copy from `D + 1` bytes back": a match with stored distance `D` copies from
output index `pos - 1 - D` (so `D = 0` is the previous byte). `rep[0..16]` form a move-to-front list; `rep[17..21]`
hold the five most recent explicitly coded distances.

State transition tables (index = current state):

```
T_LIT  = 0 0 0 0 1 2 3 4 5 6 7 8 9 7 8 0            // after a literal
T_NEW  = 10 10 10 10 10 10 10 10 10 10 13 13 13 13 13 10    // after a match with an explicitly coded distance (kinds 1,2,3)
T_REP  = 11 11 11 11 11 11 11 11 11 11 14 14 14 14 14 11    // after a rep match (kinds 4..10, 12..15)
T_SREP = 12 12 12 12 12 12 12 12 12 12 14 14 14 14 14 12    // after a short rep (kind 0)
after a typed word: 15
```

**Distance-list operations.**

```
insert_explicit(D):        rep[18..21] = rep[17..20];   rep[17] = D            // old rep[21] is dropped; rep[0] is NOT changed
use_rep(idx):                                                                  // returns rep[idx] (read before calling)
    if idx == 0: nothing
    else if idx < 17:      v = rep[idx];  rep[1..idx] = rep[0..idx-1];  rep[0] = v                    // classic move-to-front
    else (idx in 17..21):  v = rep[idx];  rep[1..16] = rep[0..15];                                    // rep[16] is lost
                           rep[idx .. 20] = rep[idx+1 .. 21];  rep[21] = deflt;  rep[0] = v           // promotion from the explicit part
```

A new explicit distance does **not** become `rep[0]` until it is used again (this is why the "expected byte" below
keeps using an old distance for a long time).

### 7.2 Models of the core coder

All are initialised at the start of the segment and never reset (not even between commands). Class dimension `[65]`
covers classes 0..64. `K16b`, `K8a` etc. are the parameter sets of table 5.4. "weight" = `u16`, initially `0x8000`.

| name | dimensions | element | initial | use |
|---|---|---|---|---|
| `P01` | `[65][16][2]` | `u16` probability | `0x2000` | first decision `[..][..][0]`, second decision `[..][..][1]` |
| `Akind` | `[65][16]` (class, state) | 16-ary CDF | uniform | match kind, CDF A |
| `Bkind` | `[16][32]` (expected byte >> 4, bitlen of rep0) | 16-ary CDF | uniform | match kind, CDF B |
| `Wkind` | `[16][16]` (previous byte >> 4, state) | weight | `0x8000` | match kind weight |
| `K1` | `[65]` | 8-ary CDF | uniform | kind 1 first level |
| `K2` | `[65][2][8]` (class, state > 9, first level) | 8-ary CDF | uniform | kind 1 second level |
| `C2P` | `[65][8][2]` | `u16` probability | `0x2000` | kind 2 length bit |
| `D2`, `D3` | two instances of the *distance coder block* | see below | | kind 2, kind 3 |
| `N1c` | `[65][8][2]` | 16-ary CDF | uniform | kind 3 length number, first CDF |
| `N2esc` | `[16]` | 16-ary CDF | uniform | kind 3 length number, escape CDF |
| `RI` | `[65][16]` | 16-ary CDF | uniform | kind 10 history index |
| `RL` | `[65][16][2]` | 8-ary CDF | uniform | rep length |
| `RLX1` | `[65][2][16]` | 16-ary CDF | uniform | rep length extension, first CDF |
| `RLX2` | `[2]` | 16-ary CDF | uniform | rep length extension, escape CDF |
| `LA1` | `[65][16]` (class, expected byte >> 4) | 16-ary CDF | uniform | literal nibble 1, CDF A |
| `LB1` | `[65][256]` (class, previous byte) | 16-ary CDF | uniform | literal nibble 1, CDF B |
| `LW1` | `[16][65][16]` (previous byte >> 4, class, state) | weight | `0x8000` | literal nibble 1 weight |
| `LA2` | `[65][32]` (class, nibble context) | 16-ary CDF | uniform | literal nibble 2, CDF A |
| `LB2` | `[65][256]` (class, previous byte) | 16-ary CDF | uniform | literal nibble 2, CDF B |
| `LW2` | `[16][65][16]` | weight | `0x8000` | literal nibble 2 weight |

*Distance coder block* (one per instance): `cdf[34]` 16-ary CDFs; `w[16]` weights (`0x8000`); `st3[32]` 16-ary CDFs;
`st4[16][32]` 16-ary CDFs; `bp[16][32]` `u16` probabilities (`0x2000`).

The model memory of the core coder is about 1.6 MB; with the typed models (section 9) about 5.8 MB per segment.

### 7.3 One event

`pos` is the position of the next byte to produce. Let `cls = CLASSROW[op][(pos - cmd_start) & M]` (4.3), `wt` the word
type of `cls` (or none), `prev = W(pos - 1)`, `rep0 = rep[0]`.

```
decode_event():
    b0 = bin(P01[cls][state][0], 14, 5)
    if b0 == 0 and wt != none:
        if bin(P01[cls][state][1], 14, 5) == 1:                 // typed word
            if pos + WORDSIZE[wt] > end: fail("typed word overruns the command")
            decode_word(wt);  pos = pos + WORDSIZE[wt];  state = 15;  return          // section 8
    e = W(pos - 1 - rep0)                                       // "expected byte"; 0 if the index is negative
    if b0 == 0:  literal(e, prev)  else  match(e, prev)
```

The second decision exists only for classes that have a word type; a class without one never produces a word.
"previous byte" after a typed word is simply `W(pos - 1)` of the new position (the last byte of the word).

### 7.4 Literal

```
literal(e, prev):
    s1 = decode_mixed(LA1[cls][e >> 4],  LB1[cls][prev], LW1[prev >> 4][cls][state];   K16b)          // high nibble
    i2 = (s1 == (e >> 4)) ? 16 + (e & 15) : s1
    s2 = decode_mixed(LA2[cls][i2],      LB2[cls][prev], LW2[prev >> 4][cls][state];   K16c)          // low nibble
    W(pos) = 16 * s1 + s2;   pos = pos + 1;   state = T_LIT[state]
```

The context shifts 4, 4, 0, 4, 0 mentioned in section 3.1 are the `>> 4` of the expected byte (CDFs `LA1`, `Bkind`),
the `>> 4` of the previous byte (weights `LW1`, `LW2`, `Wkind`) and the whole previous byte (`LB1`, `LB2`). The second
nibble's CDF B does **not** depend on `s1`.

### 7.5 Match

```
match(e, prev):
    nb0  = bitlen(rep0)                                          // 0 .. 30 (rep0 is always a validated distance)
    kind = decode_mixed(Akind[cls][state], Bkind[e >> 4][nb0], Wkind[prev >> 4][state];   K16b)        // 0 .. 15
    switch kind:
      0:        D = rep[0];   len = 1;   ns = T_SREP[state]
      1:        s2 = decode8(K1[cls], K8a);   s3 = decode8(K2[cls][state > 9][s2], K8b)
                D = 8 * s2 + s3;   len = 2;   ns = T_NEW[state];   explicit = true                      // D in 0..63
      2:        D = distance_coder(D2, state, rep0);   check_distance(D);   nb = bitlen(D)
                len = 3 + bin(C2P[cls][nb >> 2][state == 0], 14, 5);   ns = T_NEW[state];   explicit = true
      3:        D = distance_coder(D3, state, rep0);   check_distance(D);   nb = bitlen(D)
                len = 5 + number_coder(N1c[cls][nb >> 2][state == 0], N2esc[nb >> 2]);   ns = T_NEW[state];   explicit = true
      4..9:     idx = {0, 1, 2, 3, 17, 18}[kind - 4];  D = rep[idx];  use_rep(idx);  len = rep_length(idx);  ns = T_REP[state]
      10:       k = decode16(RI[cls][state], K16b);   idx = {4,5,6,7,8,9,10,11,12,13,14,15,16,19,20,21}[k]
                D = rep[idx];  use_rep(idx);  len = rep_length(idx);  ns = T_REP[state]
      11:       fail("unsupported match kind 11")                                                          // table (ROLZ) match
      12..15:   idx = kind - 12;  use_rep(idx);  D = rep[0];  len = 2;  ns = T_REP[state]
    if explicit:  insert_explicit(D)
    require pos + len <= end                                     // else fail "match overruns the command"
    check_distance(D)                                            // D <= pos + 131071, else fail "distance before the window"
    repeat len times:  W(pos) = W(pos - 1 - D);  pos = pos + 1   // byte by byte, forward; overlapping copies replicate the pattern
    state = ns

check_distance(D):  if D > pos + 131071: fail          // pos = position at the start of the event; makes the source index >= -131072

rep_length(idx):
    b = (idx != 0);   l = decode8(RL[cls][state][b], K8b);   len = l + 3                        // 3 .. 10
    if len == 10:  len = 10 + number_coder(RLX1[cls][b][state], RLX2[b])
    return len
```

Notes. (1) Kinds 12..15 read nothing more from the stream. (2) The new distance of kinds 2 and 3 is checked
**immediately** after it is decoded, before `bitlen(D)` selects model contexts (a hostile 32-bit value would
otherwise index outside the tables); in valid data `D < 2^30`, so `nb >> 2 <= 7`. A distance may point into the zero
prefix (up to 131072 bytes before position 0; real streams do that at the start of segments). (3) Copy source bytes
at negative indices read as 0. (4) The maximum match length is about 4201 (`10 + 4191`), so `pos + len` needs no
overflow care in 64-bit arithmetic. (5) Every match, including kind 0, is validated with `check_distance`.

### 7.6 Number coder `number_coder(c1, c2)` (two 16-ary CDFs)

```
s1 = decode16(c1, K16b);   if s1 <= 7: return s1
s2 = decode16(c2, K16b);   e = NUM_BITS[s2];   v = s1 + NUM_BASE[s2]
if e > 3:  v = v + (raw(e - 3) << 3)
return v                                           // 0 .. about 4191
```

`NUM_BITS = 3 3 3 3 3 4 4 4 5 5 6 7 8 9 10 11` and `NUM_BASE[i] = sum of 2^NUM_BITS[j] for j < i`
(`0, 8, 16, 24, 32, 40, 56, 72, 88, 120, 152, 216, 344, 600, 1112, 2136`; also in `tables.json`).

### 7.7 Distance coder `distance_coder(blk, state, rep0)` (blk = D2 or D3)

```
nb0 = bitlen(rep0)                                                       // 0 .. 30
s   = decode_mixed(blk.cdf[0], blk.cdf[2 + nb0], blk.w[state];  K16a)    // 0 .. 15
if blk is D3 and s == 15:  s = 15 + decode16(blk.cdf[1], K16a)           // 15 .. 30 (D2 never escapes)
e = DIST_BITS[s];   v = DIST_BASE[s];   s3 = 0
if e > 5:
    s3 = decode16(blk.st3[s], K16b)
    v  = v + (s3 << (max(e, 9) - 4))
    if e >= 10:  v = v + (raw(e - 9) << 5)
t   = decode16(blk.st4[s3][s], K16c)
bit = bin(blk.bp[s3][s], 14, 5)
return v + 2 * t + bit                                                   // a stored distance (u32; < 2^32 always)
```

`DIST_BITS = 5 5 5 6 7 8 9 10 11 12 13 14 15 16 17 18 5 6 7 19 20 21 22 23 24 25 26 27 28 29 30` (31 entries) and
`DIST_BASE[i]` the prefix sums of `2^DIST_BITS` (`0, 32, 64, 96, 160, 288, 544, 1056, 2080, 4128, 8224, 16416, 32800,
65568, 131104, 262176, 524320, 524352, 524416, 524544, 1048832, 2097408, 4194560, 8388864, 16777472, 33554688,
67109120, 134217984, 268435712, 536871168, 1073742080`). The decoded value may exceed the span the bucket "should"
cover (the adaptive `st3` symbol is not range-limited); that is harmless because it is validated afterwards.

### 7.8 Class 0..64 and the layout of typed commands

Literal and match events of typed commands (ops 1..7) are decoded with exactly the same procedure and the shared
models; only the class differs (classes 31..64 are used by typed ops only, 0..30 by the core ops only). A typed
command therefore **cannot be skipped** even if it contains no typed word. The models without a class index (`Bkind`,
`Wkind`, `D2`, `D3`, `N2esc`, `RLX2`) are shared by all ops.

### 7.9 End conditions of a modelled command (hard checks)

After the last event (`pos == end`) and the last `renorm()`:

- the reader must have consumed **exactly** `complen` bytes (`p == complen`; consuming fewer, or trying to read past
  the end, is an error), and
- the rANS state must be exactly `x == 0x00800000`.

Every modelled command of every real segment satisfies both (verified for all 687 real segments), so a corrupted
payload is detected here (with overwhelming probability) even when no earlier check fires. Other end checks of a
chunk: no match or typed word crosses `end` (7.3, 7.5).

## 8. Typed words

A typed word is a field of block-compressed texture data that is decoded by a specialised model instead of the
literal/match coder. It is started by the second decision of section 7.3 and produces `WORDSIZE[wt]` bytes at
`pos`, in all cases from the window contents and the stream only. Word type, size and meaning:

| type | size | op(s) | meaning | neighbours used |
|---|---|---|---|---|
| 2 | 4 | 5, 6, 7 | BC1 colour endpoints `c0, c1` (two RGB565 values) | the same word one block to the left (`pos - (M+1)`) and the block above (`pos + pitch`) |
| 3 | 4 | 5, 6, 7 | BC1 index word (16 x 2 bit), directly after a type 2 word | left block, block above, this block's endpoints (`pos - 4`) |
| 4 | 8 | 6 | BC2 explicit alpha (16 x 4 bit) | left block (`pos - 16`), block above |
| 0 | 2 | 7 | BC3 alpha endpoints `a0, a1` | left block (`pos - 16`), block above |
| 1 | 6 | 7 | BC3 alpha indices (16 x 3 bit), directly after a type 0 word | left block (`pos - 18`), block above, this block's endpoints (`pos - 2`) |
| 5, 6, 7, 8 | 1, 2, 3, 4 | 1, 2, 3, 4 | raw pixels of 1, 2, 3, 4 bytes | the previous pixel(s), the pixel above (`pos + pitch`) |

In ops 5, 6 and 7 the block layout is: op 5 (period 8): endpoints (type 2) at phase 0, indices (type 3) at phase 4.
Op 6 (period 16): BC2 alpha (type 4) at phase 0, then endpoints at phase 8 and indices at phase 12. Op 7 (period 16):
alpha endpoints (type 0) at phase 0, alpha indices (type 1) at phase 2, then endpoints at phase 8 and indices at
phase 12. A typed word is *optional per position*: at a typed class a literal or a match can happen instead, and the
neighbour reads still look at the fixed offsets above, whatever bytes are there.

Common rules. `P = pitch` (4.3, `P = 0` or `-65536 <= P <= -16`); "block above" quantities are only used when `P != 0`
(otherwise they are 0 and the corresponding code is skipped, as written below). All window reads of a word are at
indices `< pos` (guaranteed by `|P| >= 16`), and `>= -131072`. The words write their bytes (little-endian for
multi-byte values) to `W(pos ..)`, after all reads of the word are done. The two model sets are described in section
9.2 (set A: types 0..4; set B: types 5..8; names like `T2.e0.cls0` are logical arrays defined there).

Helpers (all arithmetic exact unless a width is given):

```
rd16(i) = W(i) | W(i+1) << 8;      rd32(i) = rd16(i) | rd16(i+2) << 16
med3(a, b, c):   mx = max(a, b); mn = min(a, b);   if c >= mx: return mn;   if c > mn: return a + b - c;   return mx     // median of the "MED/LOCO-I" predictor
unpack(v) = ((v >> 11) & 31) << 16 | ((v >> 5) & 63) << 8 | (v & 31)           // RGB565 -> channels in bytes (R,G,B); fields: R(c) = (c>>16)&255, G(c) = (c>>8)&255, B(c) = c&255
pack(c)   = (R(c) << 11) | (G(c) << 5) | B(c)
```

### 8.1 Costed coding and the adaptive expert choice (types 2 and 0)

Types 2 and 0 have several **experts**: complete alternative models of the same word. Exactly one expert decodes the
word from the stream; afterwards every other expert is *evaluated* on the decoded values (its models are updated as if
it had coded them, which trains it) and the cost of each expert is compared to choose the expert for the next word.

*Costed primitives.* In **decode** mode a primitive behaves as in section 5 and additionally adds a cost to the expert's
cost counter (`u64`); in **evaluate** mode the symbol or bit is given ("known"), the stream is not touched
(no `renorm`), the CDF or probability is updated exactly as in decode mode, and the same cost is added.
`COST[0..8191]` is the table in `cost_table.u16le.bin` (`u16`, little-endian; approximately `4096 * (13 - log2(i))`,
`COST[0] = 65535`).

```
code_sym(t, N, c, S, known):      // CDF symbol; (c, S) from table 5.4
    decode mode: sym = decode as in 5.3 up to the interval lo/hi            evaluate mode: sym = known; lo = t[sym]; hi = t[sym+1]
    cost += COST[(hi - lo) >> 2]       // hi, lo before the update; (hi - lo) is in 1 .. 0x7FFF, so the index is < 8192
    update(t, N, sym, c, S);   decode mode: renorm();   return sym
b14(P, known):    // probability of bit 0 on a 2^14 scale, shift 4
    decode: as 5.2 with B = 14, S = 4        evaluate: bit = known
    cost += (bit == 0) ? COST[P >> 1] : COST[(0x4000 - P) >> 1]      // P before the update
    update P as 5.2 (S = 4);   decode mode: renorm();   return bit
b15(P, known):    // scale 2^15, shift 6
    decode: as 5.2 with B = 15, S = 6        evaluate: bit = known
    cost += (bit == 0) ? COST[P >> 2] : COST[(0x8000 - P) >> 2];   update (S = 6); decode: renorm(); return bit
```

*Expert choice.* Each of the two types owns a `u16` state `m` (type 2: `mode2`, initial `0x2000`; type 0: `mode0`, initial
`0x6000`), persistent in the segment. `u = m >> 13` is the expert that decodes the next word, `cur = m & 0x1FFF` a
"regret" counter.

```
choose(m, nexperts, threshold_test):
    u = m >> 13;  cur = m & 0x1FFF
    cost[u] = (decode with expert u)                         // yields the word's values
    for e in 0 .. nexperts-1, e != u (ascending):  cost[e] = (evaluate expert e on those values)
    best = the e with the smallest cost[e], lowest index on ties      // strict "<" while scanning ascending
    if best == u:   cur = cur >> 2
    else:           cur = min(cur + ((cost[u] - cost[best]) >> 1), 0x1FFF)
                    if threshold_test(cur):  u = best;  cur = cur >> 3
    m = cur + u * 0x2000
```

Type 2: 3 experts (0, 1, 2), switch when `cur > 0x0DAB`. Type 0: 4 experts (0..3), switch when `cur >= 0x0FA0`.
The experts of one type have disjoint models, so the evaluation order is irrelevant for the models; it only matters
that the decoding expert runs first.

### 8.2 Type 2 (BC1 colour endpoints)

Inputs: `blk = pos - (M + 1)`; left endpoints `L0 = unpack(rd16(blk))`, `L1 = unpack(rd16(blk + 2))`, left index
word `LI = rd32(blk + 4)`. (`M` is the period mask of the command: 7 or 15 here.)

```
bc1_palette(c0, c1):                       // unpacked colours; compare as 32-bit numbers (= lexicographic R,G,B)
    p[0] = c0;  p[1] = c1
    if c1 < c0:  for each channel ch (B, G, R):  p[2].ch = ((c1.ch + 2*c0.ch) * 86) >> 8;   p[3].ch = ((c0.ch + 2*c1.ch) * 86) >> 8
    else:        p[2].ch = (c0.ch + c1.ch) >> 1 per channel;   p[3] = 0
```
**Prediction pair `(Q0, Q1)`** (unpacked colours): if `P == 0`: `(Q0, Q1) = (L0, L1)`. Else take 8 colours: the colours of the
pixels 3, 7, 11, 15 of the left block (`bc1_palette(L0, L1)[(LI >> (2*px)) & 3]`) in this order, then the colours of
pixels 12, 13, 14, 15 of the block above (endpoints `unpack(rd16(pos + P))`, `unpack(rd16(pos + P + 2))`, index word
`rd32(pos + P + 4)`, palette and index extraction as for the left block). Order them by the key `colour & 0xFFFF`
(green, blue; the red channel is ignored for ordering): `Q0` = the colour with the largest key, `Q1` = the colour with the
smallest key; ties keep the **earlier** colour (compare strictly; the first colour initialises both).

Then `(L0, L1, Q0, Q1)` is the context of all experts, and the experts produce `(O0, O1)`, unpacked decoded colours. The
word is `pack(O0) | pack(O1) << 16` stored little-endian (4 bytes: `c0` then `c1`). The experts (`code_sym` calls give
`known` only in evaluate mode):

**Expert 0** (joint residual bit-planes). Per colour `k` (0 then 1) with prediction `Q = Q_k` and, in evaluate mode,
`O = O_k`: residual codes `tB = zigzag(B(O) - B(Q), 5)`, `tG = zigzag(G(O) - G(Q), 6)`, `tR = zigzag(R(O) - R(Q), 5)`
(at most 31, 63, 31). Context numbers (the same for both colours):
`bl1 = bitlen( abs1c(B(L0)-B(L1)) | abs1c(G(L0)-G(L1)) | abs1c(R(L0)-R(L1)) )`, `bl2 = bitlen(abs1c(G(Q0)-G(Q1)))`,
`c = bitlen((G(Q0)+G(Q1)) >> 1)` (all `0..6`).

```
cl0 = 0
for k in 0, 1:
    known = bitlen(tB | tG | tR)
    cl = code_sym( (k == 0) ? T2.e0.cls0[c][bl1][bl2] : T2.e0.cls1[cl0][c][bl1][bl2],  N=7, K7, known )        // 0 .. 6
    if k == 0: cl0 = cl
    accB = accG = accR = 0;  prev = 0
    for j in 0 .. cl-1:                                  // planes, most significant first
        bit = cl - 1 - j
        ks  = 4*((tB >> bit) & 1) + 2*((tG >> bit) & 1) + ((tR >> bit) & 1)
        sy  = code_sym( ((k == 0) ? T2.e0.pl0 : T2.e0.pl1)[cl-1][j][prev],  N=8, K8a, ks )
        accB = 2*accB + ((sy >> 2) & 1);  accG = 2*accG + ((sy >> 1) & 1);  accR = 2*accR + (sy & 1);  prev = sy
    decode mode:  O_k = unzig(accB, B(Q_k), 5) | unzig(accG, G(Q_k), 6) << 8 | unzig(accR, R(Q_k), 5) << 16
```

**Expert 1** (channels in the order B, G, R) and **Expert 2** (order R, G, B) share one structure; "first" is B (expert 1)
or R (expert 2), "last" is the other one. For colour `k` with known/decoded fields `kB = B(O_k), kG = G(O_k), kR = R(O_k)`:

```
first-channel CDF (32-ary):
    expert 1:  k == 0: T2.e1.first0[bitlen(B(L0))][bitlen((R(Q0)+R(Q1)) >> 1)]        k == 1: T2.e1.first1[B(L1)]
    expert 2:  k == 0: T2.e2.first0[R(L0)][(R(Q0)+R(Q1)) >> 2]                          k == 1: T2.e2.first1[R(L1)]
v1 = code_sym(first CDF, N=32, K32, known = (expert 1 ? kB : kR))                        // 0 .. 31
gh = code_sym( Tx.ghi[k][v1],       N=8, K8a, known = kG >> 3 )
gl = code_sym( Tx.glo[k][gh][v1],   N=8, K8a, known = kG & 7 );      G = 8*gh + gl
v3 = code_sym( Tx.last[k][v1][G],   N=32, K32, known = (expert 1 ? kR : kB) )
decode mode:  expert 1: O_k = B = v1, G, R = v3;     expert 2: R = v1, G, B = v3;     O_k = B | G << 8 | R << 16
```
(`Tx` = `T2.e1` or `T2.e2`; the arrays `ghi`, `glo`, `last`, `first1` of the two experts are separate.)

Then `choose` (8.1). The decoded `O0, O1` are valid colours by construction.

### 8.3 Type 3 (BC1 index word)

Inputs: this block's endpoints are the bytes just written by the type 2 word: `c0 = rd16(pos - 4)`, `c1 = rd16(pos - 2)`
(raw 565 values, compared as `u16`); left block `lc0 = rd16(pos - (M+1) - 4)`, `lc1 = rd16(pos - (M+1) - 2)`,
`LI = rd32(pos - (M+1))`; if `P != 0`: `ac0 = rd16(pos + P - 4)`, `ac1 = rd16(pos + P - 2)`, `AI = rd32(pos + P)`.

```
green_palette(c0, c1):                         // greens (6 bit) of the 4 palette entries and their ranks
    g0 = (c0 >> 5) & 63;  g1 = (c1 >> 5) & 63
    if c0 > c1:   g[2] = ((g1 + 2*g0) * 0x56) >> 8;  g[3] = ((g0 + 2*g1) * 0x56) >> 8
                  rank = (g0 < g1) ? {0, 3, 1, 2} : {3, 0, 2, 1}
    else:         g[2] = (g0 + g1) >> 1;  g[3] = 0
                  rank = (g0 < g1) ? {1, 3, 2, 0} : {3, 1, 2, 0}
    g[0] = g0; g[1] = g1
```
`P_` = `green_palette(c0, c1)` (greens `g`, ranks `rank`), `LP` of `(lc0, lc1)`, `AP` of `(ac0, ac1)` (greens only). Left
right-column greens: `Lg[y] = LP.g[(LI >> (2*(4*y + 3))) & 3]` for `y = 0..3`; above bottom-row greens
`Ag[x] = AP.g[(AI >> (2*(12 + x))) & 3]` for `x = 0..3`, all 0 if `P == 0`.
Sub-array of the models: `T3[bitlen(|g0 - g1|)][c0 > c1 ? 1 : 0]` (`g0, g1` of this block).

```
for p in 0 .. 15:     x = p & 3;  y = p >> 2                 // pixel order: row by row
    if x == 0 or y == 0:                                     // first row or first column
        if y == 0:  a = (x == 0) ? Lg[0] : G[p-1];   b = Ag[x];     c = (x == 0) ? Ag[0] : Ag[x-1];   ctx = (x == 0) ? 0 : s[p-1] + 1
        else:       a = Lg[y];                       b = G[p-4];    c = Lg[y-1];                      ctx = s[p-4] + 5
        pred = med3(a, b, c) & 0xFF
        sel  = the index i in 0..3 minimising |P_.g[i] - pred| (the first one on ties)
        s[p] = code symbol with the 4-ary CDF  T3.edge[ctx][sel]                        (K4)
    else:                                                    // interior
        pr   = med3(R[p-1], R[p-4], R[p-5])                  // R = ranks of the already decoded pixels
        s[p] = code symbol with the 4-ary CDF  T3.int[pr][s[p-5]][s[p-4]][s[p-1]]       (K4)
    G[p] = P_.g[s[p]];   R[p] = P_.rank[s[p]]
word = sum over p of s[p] << (2*p)                            // 4 bytes little-endian; s[p] is the pixel's 2-bit index
```
`ctx` is 0..8, `pr` 0..3. No expert choice, plain decode.

### 8.4 Type 4 (BC2 explicit alpha)

Inputs: left alpha (the 8 bytes at `pos - 16`): `llo = rd32(pos - 16)`, `lhi = rd32(pos - 12)`; left right-column nibbles
`Ln[0..3] = (llo >> 12) & 15, (llo >> 28) & 15, (lhi >> 12) & 15, (lhi >> 28) & 15`; if `P != 0`: `ahi = rd32(pos + P + 4)` and the
bottom-row nibbles `An[x] = (ahi >> (16 + 4*x)) & 15`; otherwise `An[x] = 0`.

```
for p in 0 .. 15:     x = p & 3;  y = p >> 2
    if y == 0:      a = (x == 0) ? Ln[0] : s[p-1];    b = An[x];    c = (x == 0) ? Ln[0] : An[x-1]
    else if x == 0: a = Ln[y];                         b = s[p-4];   c = Ln[y-1]
    else:           a = s[p-1];                        b = s[p-4];   c = s[p-5]
    s[p] = code symbol with the 16-ary CDF  T4[a][b][c]       (K16b)
word = sum over p of s[p] << (4*p)                            // 8 bytes little-endian
```

### 8.5 Types 5..8 (raw pixels of n = 1..4 bytes)

Type `t` has `n = t - 4` channels, `n` independent channel models in set B (`CH[t][0..n-1]`, section 9.2): each has three
weight vectors `w1, w2, w3` (8 x `s16`, initially 0) and 4096 16-ary CDFs. The pixel is predicted channel by channel
from the previous pixel's bytes and the pixel above, by a sign-sign LMS filter. Define the lane vectors (8 x `s16`,
each lane an exact difference of window bytes or of earlier deltas, `-255 .. 255` or `-128 .. 127`; lanes not
listed are 0). Notation `W(i)` as before, `P` the pitch.

| type | `dh` (horizontal) | `dv` and `dg` (only if `P != 0`) |
|---|---|---|
| 5 | `dh[0] = W(pos-2) - W(pos-3)`, `dh[1] = W(pos-1) - W(pos-2)` | `dv[i] = W(pos+P-2+i) - W(pos+P-1+i)` for `i = 0..3`; `dv[4] = 0`; `dv[5] = W(pos+P-1) - W(pos-1)`; `dv[6] = W(pos+P) - W(pos+2P)`; `dv[7] = W(pos+P+1) - W(pos+2P+1)`; `dg = 0` |
| 6 | `dh[i] = W(pos-4+i) - W(pos-6+i)`, `i = 0..3` | `a_i = W(pos+P-4+i)`; `c = (W(pos-4), W(pos-3), W(pos-2), W(pos-1), W(pos+2P), W(pos+2P+1), W(pos+2P+2), W(pos+2P+3))`; `dv[i] = a_i - c[i]`, `dg[i] = a_i - a_{i+2}` for `i = 0..7` |
| 7 | `dh[i] = W(pos-3+i) - W(pos-6+i)`, `i = 0..2` | `a_i = W(pos+P-3+i)`; `c = (W(pos-3), W(pos-2), W(pos-1), W(pos+2P), W(pos+2P+1), W(pos+2P+2))`; `dv[i] = a_i - c[i]`, `dg[i] = a_i - a_{i+3}` for `i = 0..5` only (lanes 6, 7 are 0) |
| 8 | `dh[i] = W(pos-4+i) - W(pos-8+i)`, `i = 0..3` | `a_i = W(pos+P-4+i)`; `c = (W(pos-4), ..., W(pos-1), W(pos+2P), ..., W(pos+2P+3))`; `dv[i] = a_i - c[i]`, `dg[i] = a_i - a_{i+4}` for `i = 0..7` |

(`dv` is the 8-lane "above minus current row" vector, `dg` the "above row gradient". Type 5 has no `dg` and no
third weight vector.)

Per channel `k = 0 .. n-1` (in this order), with `ch = CH[t][k]`:

```
if k >= 1:  set the extra horizontal lane:  dh[4] = delta[0]  (type 6, k = 1);   types 7, 8:  dh[3 + k] = delta[k-1]      // lanes persist
            // i.e. type 7: k=1 sets dh[4] = delta[0]; k=2 sets dh[5] = delta[1];  type 8: k=1: dh[4], k=2: dh[5], k=3: dh[6]
cB, cC:   type 5:  cB = dh[1],  cC = dv[5]
          type 6:  k=0: cB = dh[2], cC = dv[2];   k=1: cB = dh[3], cC = dv[3]
          types 7, 8:  cB = dh[k], cC = dv[k]                      // (dv = 0 when P == 0)
sum = sum_i dh[i]*ch.w1[i]   (+ sum_i dv[i]*ch.w2[i] + [types 6,7,8] sum_i dg[i]*ch.w3[i]   if P != 0)       // signed 32-bit, exact
esi = (sum + 0x800) >> 12                                         // arithmetic shift
ctxval(v) = (v < 0 ? 8 : 0) + min(7, bitlen(v < 0 ? ~v : v))      // 0 .. 15
sy  = decode16( ch.cdf[ctxval(esi)*256 + ctxval(cB)*16 + ctxval(cC)], K16c )
v   = RES_BASE[sy] + (RES_BITS[sy] > 0 ? raw(RES_BITS[sy]) : 0)       // 0 .. 256
r   = (int8)( (v >> 1) xor -(v & 1) )                                   // truncate to 8 bits, then sign-extend; v = 256 gives -128
if r != 0:                                                          // sign-sign LMS update, s16 lanes, wrapping
    for each used weight vector w with its data vector dd (dh/w1, dv/w2, dg/w3):
        for each lane i with dd[i] != 0:   w[i] = w[i] + ((dd[i] < 0) == (r < 0) ? +1 : -1)
delta[k]  = (int8)(esi + r)                                         // 8-bit wrap then sign-extend
byte[k]   = (u8)( W(pos - n + k) + (u8)(esi + r) )
```
`RES_BITS = 0 0 0 1 1 1 2 2 3 3 4 4 5 5 6 6`, `RES_BASE` their prefix sums (`0 1 2 3 5 7 9 13 17 25 33 49 65 97 129 193`).
The pixel's bytes are written after all channels are decoded: `W(pos + k) = byte[k]`. Note the channel weights of
channel `k` are separate from those of channel 0 (`CH[t][k]` each have their own `w1, w2, w3`), but `dh` is shared
and gets the extra lanes. For `P == 0` the vectors `dv` and `dg` do not exist: no `w2/w3` term, no update of them
(and `cC = 0`, since `dv` is 0).

### 8.6 Type 0 (BC3 alpha endpoints)

Inputs: `L0 = W(pos-16)`, `L1 = W(pos-15)`. If `P == 0`: `A0 = L0`, `A1 = L1`, `Qh = L0`, `Ql = L1` (no max/min).
If `P != 0`: `A0 = W(pos+P)`, `A1 = W(pos+P+1)`; left index field (6 bytes at `pos - 14`): `lo = rd32(pos-14)`,
`hi = rd32(pos-11)`; above index dword `ai = rd32(pos+P+5)`.

```
alpha_palette(a0, a1):     p[0] = a0; p[1] = a1
    if a0 > a1:  for i in 2..7:  p[i] = ((a0*m0[i] + a1*m1[i]) * 36) >> 8      m0 = {-,-,6,5,4,3,2,1}   m1 = {-,-,1,2,3,4,5,6}
    else:        for i in 2..5:  p[i] = ((a0*m0[i] + a1*m1[i]) * 51) >> 8      m0 = {-,-,4,3,2,1},      m1 = {-,-,1,2,3,4};   p[6] = 0;  p[7] = 255
```
(the multiplier tables with the dead lanes are in `tables.json`; all values are exact integers `<= 255`.) With
`pl = alpha_palette(L0, L1)`, `pa = alpha_palette(A0, A1)`: eight values
`v = ( pl[(hi>>21)&7], pl[(lo>>9)&7], pl[(lo>>21)&7], pl[(hi>>9)&7], pa[(ai>>12)&7], pa[(ai>>15)&7], pa[(ai>>18)&7], pa[(ai>>21)&7] )`
(pixels 15, 3, 7, 11 of the left block; pixels 12..15 of the block above); `Qh = max(v)`, `Ql = min(v)`.

Let `sumLA = |L0 - L1| + |A0 - A1|`, `Qs = Qh + Ql`, `fL = (L0 <= L1) ? 1 : 0`. The experts produce `(O0, O1)` (8-bit values);
the word is the 2 bytes `O0, O1`. Contexts `bl(x)` = `bitlen(x)`. All nibble CDFs are 16-ary with `K16c`; `h` = high nibble, `l` = low nibble.

- **Expert 0** (residual bit-planes with the prediction `(Qh, Ql)`): evaluate mode: `t0 = zigzag(O0 - Qh, 8)`, `t1 = zigzag(O1 - Ql, 8)`.
  `c1 = bl( ((|A0-A1| + |L0-L1|) >> 1) & 0xFF )`, `c2 = bl(|Qh - Ql| & 0xFF)`.
  `cls = code_sym(T0.e0.cls[c1][c2], N=9, K9, known = bl(t0 | t1))` (0..8). For `it = 0 .. cls-1` (`j = cls-1-it`): with the probability
  quadruple `nd = T0.e0.node[c2][cls-1][it][prev]` (`prev` = 0 at `it = 0`, else `2*b1 + b2` of the previous plane):
  `b1 = b14(nd[0], (t0 >> j) & 1)`, `b2 = b14(nd[1 + b1], (t1 >> j) & 1)`, `a0 = 2*a0 + b1`, `a1 = 2*a1 + b2`
  (`a0 = a1 = 0` initially; `nd[3]` is unused). Decode mode: `O0 = unzig(a0, Qh, 8)`, `O1 = unzig(a1, Ql, 8)`.
- **Expert 1** (mean and difference): evaluate mode: `kd = O0 - O1`, `km = (O0 + O1) >> 1`, `kb = (kd <= 0)`, `kv = |kd|`.
  `cx = (Qs >> 3)*4 + (sumLA >> 7)`;
  `h = code_sym(T0.e1.mhi[cx], .., km >> 4)`, `l = code_sym(T0.e1.mlo[h][cx], .., km & 15)`, `m = 16h + l`;
  `b = b15(T0.e1.b[bl(sumLA >> 2)][fL], kb)`; `cy = 2m + b`;
  `h1 = code_sym(T0.e1.vhi[cy], .., kv >> 4)`, `l1 = code_sym(T0.e1.vlo[h1][cy], .., kv & 15)`, `v = 16 h1 + l1`;
  decode mode: `dp = b ? -v : v`, `O0 = m + (dp >> 1) + (dp & 1)`, `O1 = O0 - dp` (arithmetic shift, `&` on the two's-complement
  value). **If `O0` or `O1` is outside `0..255` the stream is corrupt: fail** (before the other experts are evaluated).
- **Expert 2** (difference first): evaluate mode as expert 1. `bl1 = bl(|L0 - L1|)` (0..8); `b = b15(T0.e2.b[bl1][fL], kb)`;
  `bp = bl((A0 + A1) >> 2)`; `cy = 16*bl1 + b + 2*bp`; `h1 = code_sym(T0.e2.vhi[cy], .., kv >> 4)`,
  `l1 = code_sym(T0.e2.vlo[h1][cy], .., kv & 15)`, `v = 16 h1 + l1`; `cz = (Qs >> 5)*8 + min(7, bl(h1))` (the bit length of the *high
  nibble of |difference|*); `h = code_sym(T0.e2.mhi[cz], .., km >> 4)`, `l = code_sym(T0.e2.mlo[h][cz], .., km & 15)`, `m = 16h + l`;
  reconstruct and range-check as expert 1.
- **Expert 3** (direct): `c0 = (Qh >> 2)*8 + min(7, bl(Ql))`; `h = code_sym(T0.e3.o0hi[c0], .., O0 >> 4)`,
  `l = code_sym(T0.e3.o0lo[h][c0], .., O0 & 15)`, `o0 = 16h + l`; `c1 = (Ql >> 2)*8 + min(7, bl(o0))`;
  `h1 = code_sym(T0.e3.o1hi[c1], .., O1 >> 4)`, `l1 = code_sym(T0.e3.o1lo[h1][c1], .., O1 & 15)`, `O1 = 16 h1 + l1`, `O0 = o0`.
  (In evaluate mode `o0` is built from the coded symbols, which equal the known `O0`.)

Then `choose` (8.1) with 4 experts. `W(pos) = O0`, `W(pos + 1) = O1`.

### 8.7 Type 1 (BC3 alpha indices)

Inputs: this block's endpoints `a0 = W(pos-2)`, `a1 = W(pos-1)` (the type 0 word just written); left block `l0 = W(pos-18)`,
`l1 = W(pos-17)`, left index field `llo = rd32(pos-16)`, `lhi = rd32(pos-13)`; if `P != 0`: `b0 = W(pos+P-2)`, `b1 = W(pos+P-1)`,
`ai = rd32(pos+P+3)`.

```
Pv = alpha_palette(a0, a1);  LPv = alpha_palette(l0, l1);  APv = alpha_palette(b0, b1)
rank = (a0 > a1) ? {7,0,6,5,4,3,2,1} : {1,6,2,3,4,5,0,7}                 // rank of this block's palette entries
Lv[0..3] = LPv[(llo>>9)&7], LPv[(llo>>21)&7], LPv[(lhi>>9)&7], LPv[(lhi>>21)&7]          // left right column (pixels 3,7,11,15)
Av[x]    = APv[(ai >> (12 + 3*x)) & 7],  x = 0..3                                         // above bottom row; all 0 if P == 0
d  = |a0 - a1|;   ctxD = (d == 0) ? 0 : bs + ((bs + 1 < 5) ? 1 : 0)  where bs = bitlen(d) - 1                       // 0 .. 7
for p in 0 .. 15:   x = p & 3; y = p >> 2
    if x == 0 or y == 0:
        if p == 0:    pred = Av[0];                                  ctx = 0
        elif y == 0:  pred = med3(V[p-1], Av[x], Av[x-1]);           ctx = s[p-1] + 1
        else:         pred = med3(Lv[y], V[p-4], Lv[y-1]);           ctx = s[p-4] + 9
        pred = pred & 0xFF;   sel = the index i in 0..7 minimising |Pv[i] - pred| (first on ties)
        s[p] = code symbol with the 8-ary CDF  T1[ctxD].edge[ctx][sel]                                  (K8a)
    else:
        pr = med3(R[p-1], R[p-4], R[p-5])
        s[p] = code symbol with the 8-ary CDF  T1[ctxD].int[pr][s[p-5]][s[p-4]][s[p-1]]                  (K8a)
    V[p] = Pv[s[p]];   R[p] = rank[s[p]]
word = sum over p of s[p] << (3*p)                       // 48 bits, 6 bytes little-endian
```
(In contrast to type 3, pixel 0 is predicted from the block **above**, not from the left block.)

### 8.8 Interplay with the core coder

A typed command's events are: at a position whose class has a type, three outcomes (literal, match, typed word); at
other positions only literal or match. Typed words advance `pos` by their size and set `state = 15`; they never touch
the distance list or any core model. Over the three real archives the decoder meets about 9.0 M words of type 0, 6.3 M
of type 1, 70.7 M of type 2, 86.5 M of type 3, 1.7 M of type 4, 1.1 M of type 5, 76.8 M of type 6, 239.7 M of type 7 and
89.6 M of type 8.

## 9. Model state

Every adaptive object of the decoder is listed in sections 6.1, 7.2 and here. Their initial values are all constants
(uniform CDFs by the formula of 5.3, probabilities `0x2000` (14-bit) or `0x4000` (15-bit), weights `0x8000`, pixel
weights 0), so no trained table has to be shipped: models are set up by loops. The only data tables are those of
`docs/specs/magic2_data/`.

### 9.1 Core models

Section 7.2. About 1.6 MB.

### 9.2 Typed-word models

**Set A** (types 0..4), about 2.8 MB. All arrays are CDFs of the stated arity (uniform at the start of the segment) or
`u16` probabilities, never reset inside a segment. Index names are those of section 8; unused index combinations exist
(the arrays are rectangular) but are never touched.

| array | kind | dimensions | index |
|---|---|---|---|
| `T2.e0.cls0` | 7-ary | `[7][8][8]` | `[c][bl1][bl2]` |
| `T2.e0.pl0` | 8-ary | `[6][8][8]` | `[cl-1][j][prev]` |
| `T2.e0.cls1` | 7-ary | `[7][7][8][8]` | `[cl0][c][bl1][bl2]` |
| `T2.e0.pl1` | 8-ary | `[6][8][8]` | `[cl-1][j][prev]` |
| `T2.e1.first0` | 32-ary | `[8][8]` | `[bitlen(B(L0))][bitlen((R(Q0)+R(Q1))>>1)]` |
| `T2.e1.first1` | 32-ary | `[32]` | `[B(L1)]` |
| `T2.e1.ghi{0,1}` | 8-ary | `[32]` each | `[v1]` |
| `T2.e1.glo{0,1}` | 8-ary | `[8][32]` each | `[gh][v1]` |
| `T2.e1.last{0,1}` | 32-ary | `[32][64]` each | `[v1][G]` |
| `T2.e2.first0` | 32-ary | `[32][16]` | `[R(L0)][(R(Q0)+R(Q1))>>2]` |
| `T2.e2.first1` | 32-ary | `[32]` | `[R(L1)]` |
| `T2.e2.ghi{0,1}`, `glo{0,1}`, `last{0,1}` | as expert 1 | as expert 1 | as expert 1 |
| `T3[bl][mode]` (`bl` 0..7 = bitlen of the green difference, `mode` 1 if `c0 > c1`) | 4-ary | `.int[4][4][4][4]` and `.edge[9][4]` | `.int[pr][s[p-5]][s[p-4]][s[p-1]]`, `.edge[ctx][sel]` |
| `T4` | 16-ary | `[16][16][16]` | `[a][b][c]` |
| `T0.e0.cls` | 9-ary | `[9][9]` | `[c1][c2]` |
| `T0.e0.node` | `u16` prob, `0x2000` | `[9][8][8][4][4]` | `[c2][cls-1][it][prev][k]` (k = 0..2 used) |
| `T0.e1.mhi` / `mlo` | 16-ary | `[256]` / `[16][256]` | `[cx]` / `[h][cx]` |
| `T0.e1.b` | `u16` prob, `0x4000` | `[8][2]` | `[bitlen(sumLA>>2)][fL]` |
| `T0.e1.vhi` / `vlo` | 16-ary | `[512]` / `[16][512]` | `[cy]` / `[h1][cy]` |
| `T0.e2.b` | `u16` prob, `0x4000` | `[16][2]` | `[bl1][fL]` |
| `T0.e2.vhi` / `vlo` | 16-ary | `[256]` / `[16][256]` | `[cy]` / `[h1][cy]` |
| `T0.e2.mhi` / `mlo` | 16-ary | `[128]` / `[16][128]` | `[cz]` / `[h][cz]` |
| `T0.e3.o0hi` / `o0lo` | 16-ary | `[512]` / `[16][512]` | `[c0]` / `[h][c0]` |
| `T0.e3.o1hi` / `o1lo` | 16-ary | `[512]` / `[16][512]` | `[c1]` / `[h1][c1]` |
| `T1[ctxD]` (0..7) | 8-ary | `.int[8][8][8][8]` and `.edge[17][8]` | `.int[pr][s[p-5]][s[p-4]][s[p-1]]`, `.edge[ctx][sel]` |

(`k` in `T0.e0.node` is the position inside the probability quadruple `nd`: `nd[0]` first decision, `nd[1]`/`nd[2]`
second decision after `b1 = 0`/`1`.)

**Set B** (types 5..8), about 1.4 MB: `CH[t][k]` for `t = 5..8`, `k = 0 .. t-5`: 10 channel models in total. Each:
`w1[8], w2[8], w3[8]` (`s16`, all 0) and `cdf[4096]` (16-ary, uniform).

**Expert states**: `mode2 = 0x2000`, `mode0 = 0x6000` at segment start.

Memory total per segment decoder: about 5.8 MB (core 1.6 + set A 2.8 + set B 1.4).

### 9.3 Byte images (appendix, informative)

The original keeps set A and set B as two flat byte images (`2,784,256` and `2,127,872` bytes) addressed by byte
offsets. An implementation **may** use the logical arrays above (recommended) or reproduce the images; the exact
mapping and layout are in `magic2_data/model_images.json` (`image_base` and the index formula of every array, the
region lists, and the sha256 of both images):

```
set A image sha256  c1932d9c77402a0f1c519cdc867e482b26cb4b81c92f1318a225b5efea64e645   (2,784,256 bytes)
set B image sha256  43611c88125a8a68082bc38ba53624e1f1b0e308c7c447555fa7922422fbcaa2   (2,127,872 bytes)
```

Set A is a gapless sequence of 23 regions of repeated uniform CDFs or probabilities. Set B additionally contains regions
(a 9-ary region, an 8-ary region and `0x8000` words) that no supported command ever reads; they are listed only so the
checksum can be reproduced. In the images a CDF occupies a whole number of 16-bit lanes: 4-ary and 7-ary CDFs 8 lanes
(the terminator lane `0x8000` is lane 4 / lane 7; the unused lanes are 0), 8-ary 9 lanes, 9-ary 16 lanes (lane 9 =
`0x8000`, lanes 10..15 = 0), 16-ary 17, 32-ary 33. The update loops of section 5.3 touch lanes `0 .. N-1` only.

## 10. Errors and robustness

Any failed rule makes the decode fail: the function returns false with a short message; output already written
stays written; no partial-success results are promised. The decoder is fed **hostile** input in tests, so it must
never read or write out of bounds, never loop forever, never allocate from an unchecked length, and report allocation
failure as an error.

**Order of errors and of output (normative).** The observable behaviour of `magic2_decode` (which error is reported, and
what has been written when it fails) must be **as if the stream were processed strictly sequentially**: read the
header and check it; then for every segment in order: read `lenA` (check), read `A`, read `lenB` (check), read `B`,
decode the segment (parse the control block with all its checks, compare the sums, decode the commands in order),
write its output, and only then read the next `lenA`. The first failing step in this order is the error that is
reported; every segment before it has been written completely, and **nothing** of the failing segment is written. So
a segment's own decode error takes precedence over any framing error that follows it; a framing error after segment `k`
(trailing bytes, a short segment that is not the last, a missing terminator, a truncated next pair) is reported only
after segments `0..k` have been decoded and written; a short segment that is not last is itself written, and the call
then fails when the next pair or trailing data is seen. Threaded implementations must reproduce exactly this: the
written prefix and the error message must not depend on the number of threads (work done ahead of the failing step is
discarded).

All of the following are errors (each is subject to the order rule above):

**Framing and header**
1. Input ends inside the header, a length word, a block, or before the terminator ("truncated").
2. Any byte after the terminator.
3. Header values of 3.1 (`d0`, `d1` masked, `d2`).
4. `lenA < 4` or `lenA > 2^26`; `lenB > cap * 65536` or `lenB > 2^30`.
5. A segment shorter than `2^29` bytes that is not the last one.
6. A `write` callback that returns false; failure to allocate memory.

**Control block (section 6)**
7. rANS read past the end of block A; an escaped op; an unsupported op; `rawlen = 0` on a non-marker command;
   `complen < 4` on a modelled command; the running `rawlen` sum above `2^29`; more than `2^22` commands;
   missing end marker (the control stream runs out first).
8. After the marker: `p != lenA` or `x != 0x00800000`.
9. `sum(complen) != lenB`.
10. `magic2_decode_segment` only: `out_cap < sum(rawlen)`.

**Chunk decoding (sections 7, 8)**
11. rANS read past the end of the payload.
12. Pitch of a typed op (1..7) not 0 and outside `[16, 65536]` (4.3), checked at the start of the command.
13. A typed word that would cross the end of its command.
14. Match kind 11.
15. A match that would cross the end of its command; a match distance `D` with `D > pos + 131071` (including newly decoded
    distances of kinds 2 and 3, checked immediately).
16. Type 0 experts 1 or 2 reconstructing an endpoint outside `0..255` (decoded value, before the other experts are
    evaluated).
17. After the last event: `p != complen` or `x != 0x00800000`.

**Why no other check is needed for memory safety.** (a) All model indices are bounded by arithmetic on bounded
values: classes 0..64, states 0..15, decoded symbols below the CDF arity, bit lengths of `D`/`rep0` at most 30
(guaranteed by check 15, since `pos < 2^29`), colour fields of RGB565 words (`R, B < 32`, `G < 64`) and bytes; the
ranges are stated with every array of 7.2 and 9.2. (b) Every window read is at an index in `[-131072, pos)`
(check 12 keeps `pos + 2P >= -131072` and all above-block reads below `pos`; check 15 does the same for matches;
`rep0` is a validated distance, so the expected byte index is in range). (c) All writes are at `pos .. pos + size - 1`
with `pos + size <= end <= total` (checks 13, 15 and the literal case). (d) Bytes of block B are only addressed through
`sum(complen) == lenB`.

*A zero-copy implementation that decodes straight into the caller's output buffer (no zero prefix in memory) must
treat reads at negative indices as 0 (a slow path for the first 131072 + 2 * 65536 bytes or a prefixed internal
buffer).*

## 11. Performance and threading (required)

**Segments are independent** (4.1): decode them in parallel, one worker per segment, while a single writer emits the
outputs in stream order. Inside a segment everything is sequential (adaptive models), so there is no finer
parallelism; the only intra-segment concurrency worth having is I/O pipelining.

**Memory per worker**: the output window `total <= 512 MiB`, plus block B (`lenB <= 536,870,912` in the real data;
B must be buffered completely because payload `i` starts at the sum of the earlier `complen`), plus block A, plus
about 6 MB of models: about 1.05 GiB per in-flight segment for a full segment. A segment must stay in memory from the
moment its block B is read until its output is written, so **bound the number of in-flight segments** by the number of
workers (the reader stalls when `threads` segments are in flight, decoded or waiting for the writer; a slow writer
stalls the reader). With `threads = 0` use `min(hardware threads, 8)` and, where the platform allows it (for example
`/proc/meminfo`), reduce it so that `threads * 1.2 GiB` fits into the available memory; always at least 1. The
`read` and `write` callbacks are each only called from one thread at a time. Output must be written strictly in
segment order; a segment's output may be written in several `write` calls of any size, but only after the segment was
decoded completely and successfully (so that a failing segment writes nothing, section 10). When a failure is
found, segments that are still in flight behind it are abandoned.

**Speed.** A straightforward scalar C++17 decoder runs at about 35 to 80 MB/s per thread (a full 512 MiB segment in 7
to 15 s), and the real data is 368 GB, so the hot loops are worth optimising: the 16-lane CDF search (compare against
`s`, move mask, bit scan), the 16-lane CDF update, the mixing of two CDFs (`pmulhuw`, `paddw`), and the 8-lane
weight/LMS vectors of types 5..8 vectorise directly with SSE2. Every vectorised variant must give **bit-identical**
results to the scalar pseudocode: 16-bit wrapping adds and subtracts (`paddw`, `psubw`), arithmetic shifts
(`psraw`) of the signed 16-bit difference `R - t`, unsigned high-half multiplication (`pmulhuw`) for the mixing, and
32-bit sums of signed 16x16 products (`pmaddwd`) for the LMS filters; no saturating operation is used anywhere in the
decoder. Do not use floating point (the only floating-point formula in this document, the one for `COST` in 8.1, is
informative; use the data file). There are no CPU-dependent paths in the format.

**Tests** run each case with 1 and 4 threads and require identical results (section 14).

## 12. Libraries

None. The decoder is self-contained C++17 (standard library and, for threads, `<thread>`/`<mutex>`/`<condition_variable>`).
SSE2 intrinsics (`<emmintrin.h>`) are allowed behind an `#if` with the scalar code as fallback.

## 13. Interface

```cpp
namespace arcthaw {
// Reads a whole stream (11-byte header, segment pairs, u32 0 terminator, nothing after) with `read` (fills up to n bytes and
// returns the count; fewer than n only at end of input; 0 = end), and writes the concatenation of the segment outputs, in order,
// with `write` (returns false on failure). `threads` = 0 means "default" (section 11). Returns false and sets *err on any error.
bool magic2_decode(const std::function<size_t(void*, size_t)>& read,
                   const std::function<bool(const void*, size_t)>& write,
                   std::string* err, unsigned threads = 0);

// Decodes one segment: block A (control), block B (data) and the 11 header bytes; the output goes to out[0 .. *out_len).
// Fails (false, *err set) if the header is unsupported, if out_cap < the segment's output size, or on any error of section 10.
// Thread-safe, no global mutable state. `out` need not be initialised; its contents are unspecified after a failure.
bool magic2_decode_segment(const uint8_t* A, size_t lenA, const uint8_t* B, size_t lenB,
                           const uint8_t header[11], uint8_t* out, size_t out_cap, size_t* out_len, std::string* err);
}
```

Files to create: `src/codecs/magic2.h`, `src/codecs/magic2.cpp` (plus helper files `src/codecs/magic2_*.{h,cpp}` if wanted),
`tests/magic2_test.cpp`. Do not edit any other file (the integrator wires the build). The runner (like `tests/rpf_test.cpp`):
argument 1 = cases directory, optional argument 2 = name filter (substring); for every `NAME.in` it runs the decode with
1 thread and with 4 threads (through `magic2_decode`, reading the file in blocks and comparing the written data
incrementally with `NAME.out`, because outputs are 512 MiB), requires identical results (success, bytes produced, error
message), prints `PASS`/`FAIL` per case with the time, prints `N passed, M failed` and the peak RSS, and exits non-zero on
any failure. `NAME.in` + `NAME.out`: must succeed with exactly that output. `err-*.in`: must fail. The runner also
runs the composite streams of section 14. (No address-space limit
is needed.) The runner must compile with

`g++ -std=c++17 -O2 -msse2 tests/magic2_test.cpp src/codecs/magic2*.cpp -lpthread`.

## 14. Test vectors

Directory `work/vec-magic2/cases/`. Stand-alone streams: header + one segment pair + terminator (so every `NAME.in`
is a valid stream for `magic2_decode`), the expected output in `NAME.out`. All outputs have exactly 536,870,912 bytes
except `arc02-s239` (101,041,852 bytes, the short last segment of one archive: the end-marker and "short segment"
case) and `empty`. Sizes and sha256 of every output, the ops present, and the number of typed words of each type
decoded in each case are in `magic2_data/vectors_manifest.json`. Families:

| files | content | covers |
|---|---|---|
| `empty.in` / `.out` | header + terminator (15 bytes), empty output | empty stream |
| `arc01-s016 s017 s019 s021 s022 s023 s026 s027 s029 s030 s031 s032 s035 s038 s048 s049 s050` | real segments of the first archive that use only core ops and stored commands (17 segments) | ops 0xC, 0xD, 0xE, 0xF, 0x3F; all match kinds 0..15 except 11; distance coders D2 and D3 incl. the escape and the raw-bit paths; rep-list promotions; zero-prefix matches |
| `arc01-s018`, `s036`, `s044` | op 7 with few typed words | types 0 and 2 (rare), expert switching |
| `arc01-s037` | ops 0, 1, 7 | type 5 (op 1, 101 words), type 0, 2 |
| `arc01-s040` | op 5 | types 2 and 3, all three type-2 experts |
| `arc01-s290`, `s310` | op 2 (with `aux != 0`: the block above) | type 6, 11 M words |
| `arc01-s309` | ops 0, 2, 6, 7 | types 0, 1, 2, 3, 4, 6; all four type-0 experts. Also the base stream of the `err-*` cases |
| `arc01-s314`, `s315` | ops 4 / 4, 7 | type 8 (1 and 10 words), type 2 (29 words, s315) |
| `arc01-s331`, `s335` | ops 3, 4, 6 / 3, 4, 7 | type 7 (60 M words in each), type 8 (3 M), types 2, 3, 4 (s331) and 0, 1, 2, 3 (s335) |
| `arc02-s108` | op 5, `aux != 0` | types 2 and 3 in bulk (6.6 M and 9 M words) |
| `arc02-s229` | op 6 | type 4 (BC2 alpha), 2, 3 |
| `arc02-s239` | the short last segment of the second archive | ops 0, 4, 5, 7; types 0, 1, 2, 3, 8; 101,041,852 bytes; end marker after the last command |
| `arc02-first`, `arc03-first` | the first segment of the second and third archive (full) | ops 0, 4, 5, 6, 7, C..F (arc02) and 0, 6, 7, C, F, 3F (arc03); types 0..4, 8 |

**Composite streams.** All the vectors above are single-segment streams, so with them alone a 4-thread run would
exercise no parallelism, no output ordering, no in-flight bound and no per-segment model reset, and the "written before
the failure" rule of section 10 would be untested. The runner therefore also builds the following composite streams
in memory: a `read` callback that serves the 11 header bytes of the first member, then for every member the bytes
`[11, size - 4)` of its `.in` file (its segment pair, without header and terminator), then `00 00 00 00`. All members of
one composite have the same header bytes (`arc01-*` share one header, `arc02-*` another).

| composite | members | required result |
|---|---|---|
| `multi-arc01-3` | `arc01-s016`, `arc01-s309`, `arc01-s040` | success; output = the three `.out` files concatenated |
| `multi-arc02-short-last` | `arc02-s229`, `arc02-s239` | success; output = the two `.out` files concatenated |
| `multi-arc02-short-first` | `arc02-s239`, `arc02-s229` | failure (a short segment that is not last); exactly `arc02-s239.out` written before the failure |
| `multi-ok-then-corrupt` | `arc01-s016`, then the pair of `err-corrupt-B` | failure; exactly `arc01-s016.out` written |
| `multi-ok-then-trunc` | `arc01-s016`, then the first 1000 bytes of the pair of `arc01-s309` (stream ends there) | failure (truncated); exactly `arc01-s016.out` written |

Every composite is run with 1 and with 4 threads; success flag, number of bytes written and error message must be
identical, and the written bytes are compared incrementally with the expected prefix.

Together the 34 real-data vectors cover every op {0, 1..7, 0xC..0xF, 0x3F} and all nine word types (type 5 only through
`arc01-s037`) with ground truth produced by the original decoder. Failure cases (`err-*.in`, all must fail; all ten are derived from the stream `arc01-s309`, `lenA = 12678`,
`lenB = 21,617,977`):

| file | construction | what must catch it |
|---|---|---|
| `err-trunc-header.in` | first 7 bytes | truncated header |
| `err-trunc-lenA.in` | header + 2 bytes of `lenA` | truncated length |
| `err-trunc-A.in` | cut inside block A | truncated block |
| `err-trunc-B.in` | cut inside block B | truncated block |
| `err-no-terminator.in` | the final `00 00 00 00` removed | missing terminator |
| `err-trailing-byte.in` | one extra byte after the terminator | trailing data |
| `err-bad-d2.in` | header byte 8 changed to 1 | unsupported header |
| `err-lenB-short.in` | `lenB` reduced by 10 and the last 10 payload bytes removed (framing stays consistent) | `sum(complen) != lenB` |
| `err-corrupt-A.in` | one byte of block A flipped | control block: end state, sum or unsupported-op checks |
| `err-corrupt-B.in` | one byte inside a modelled payload flipped | desynchronised decode: payload overrun or the end-state check (7.9) |

A corrupted modelled payload cannot decode "successfully": the chance that a desynchronised decode ends with
`p == complen` and `x == 0x00800000` in every chunk is negligible, so these cases fail because of the end-state and
consumption checks (or an earlier range check). Corruption inside a stored (`0x3F`) payload is undetectable and is
not tested.

## 15. Things this spec does not decide

- Header values other than the supported set: the original supports several variants (non-parallel mode, other
  literal model variants, the "ROLZ" position-table matcher, long-distance matcher with temporary files, fixed-expert
  modes of types 0, 2 and 5..8 with an optional retraining pass). None is described; all are rejected.
- Ops 8, 9, 0xA, 0xB (they carry `aux` in the control grammar), 0x10..0x13, 0x20..0x24 and 0x3E exist in the control
  alphabet but never occur; their meaning is unknown. Match kind 11 (table match) likewise. The second-level op
  alphabet is treated as an error even for symbols that the original maps to op 0 (`escaped op`).
- What the original does on hostile or inconsistent input (stale window bytes, reads before the zero prefix, rANS
  states that do not end at `0x00800000`): not examined; this spec's checks are all derived from properties that hold in
  all 687 real segments (end markers, exact consumption, pitch range `[30, 32776]`, distances inside the window).
  The checks "short segment must be last", "`lenB <= cap * 65536`", "pitch `0` or `16..65536`", "at most `2^22` commands",
  "`2^26` bound for `lenA`" and "`2^30` bound for `lenB`" are decisions of this spec, justified by that data.
- A modelled payload whose `complen >= rawlen` is allowed (never observed). A payload whose first rANS word is below
  `0x00800000` is not specially rejected.
- Stored commands have no checksum. The whole stream has no checksum; integrity is provided by the end-state checks.
- The spec fixes the **observable output only**; allocation strategy, SIMD and the internal layout of models are free.
- The exact original adaptation constants were obtained by analysis of the binary and are validated only by the 34
  ground-truth vectors and the 687-segment self-consistency run (every chunk of every segment ends in the hard
  end state). Contexts that are rare (for example `Bkind` with a huge `rep0`, or extreme type 0 expert contexts) may never
  have been exercised, and a path that never occurs in the three archives is unverified.
- Memory behaviour of the surrounding pipeline (spill to disk, thread-count policy beyond section 11).

## 16. Data files (`docs/specs/magic2_data/`)

| file | content |
|---|---|
| `cost_table.u16le.bin` | `COST[0..8191]` (section 8.1), 16,384 bytes, sha256 `a5bc5fc2640438f4dcd63a386f72bbac7460838090ebfd7bbbfdb4f38e68f5eb` |
| `tables.json` | small constant tables: state transitions, class rows and word types, rep-index maps, number/distance/residual bucket tables, palette tables, control op map |
| `model_images.json` | typed model arrays with the original byte-image layout, region lists and checksums of the two images |
| `vectors_manifest.json` | sizes, sha256 and coverage of the test vectors |
| `README.md` | the description of each file |

## 17. Checklist for the integrator

1. Build with the compile line of section 13; run `tests/magic2_test <cases>`; all **34 real-data vectors exact**, the
   `empty` case, all 10 `err-*` cases failing, and the five composite streams of section 14 with the required results,
   with 1 and 4 threads and identical results.
2. Check that the output sha256 of every vector equals the manifest (`vectors_manifest.json`).
3. Run the **687-segment self-consistency pass** over the three archives (each `.bin` carries the stream at file offset
   31: header, 406 / 240 / 41 segments, terminator, then a trailer of 759 / 1,344 / 194 bytes that is not part of the
   stream): every segment must decode without error and the total output must be 217,733,672,153 + 128,413,189,820 +
   21,839,468,074 = 367,986,330,047 bytes. The per-archive sizes of the last, short segments are 300,952,793,
   101,041,852 and 364,631,594.
4. Full-archive runs with 1, 4 and `threads = 0`: byte-identical output, peak RSS within the section 11 budget, and
   write order verified (for example by hashing the stream).
5. Fuzz: random single-byte flips and truncations of the vectors must never crash, hang or trigger a sanitizer report
   (`-fsanitize=address,undefined`); they must fail cleanly, except that a flip inside a stored (`0x3F`) payload (or a
   flip that only changes a free header bit) succeeds with different output. Run the decoder under the sanitizers on at
   least `arc02-s239` and `arc01-s309`.
