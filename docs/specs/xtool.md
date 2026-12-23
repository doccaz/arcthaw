# Spec: the `xtool` container decoder (subset)

Behaviour-only specification. It describes what bytes go in and what bytes must come out. It contains no code from
any tool, and an implementer must not look at any upstream source, binary or analysis output; use only this document,
the test vectors, and the two libraries named in section 9.

## 1. Purpose and scope

A stage in an archive pipeline receives a byte stream made by a "precompressor". The precompressor looked for
deflate-compressed streams inside some data, replaced each one by a plainer form (the inflated bytes plus a little
correction data), and left everything else untouched. The stage's job is to reverse that: for every replaced stream,
re-create the exact original deflate bytes, and copy everything else through unchanged.

This spec covers only the subset that the real archive uses. Everything outside the subset must be **rejected**
(decode fails), never guessed. The subset: two codecs (plain zlib re-compression and "preflate" re-encoding), plain,
extended and nested stream records, no resources, no deduplication, no outer compression.

Typical shape of real data: almost all bytes (hundreds of GB) are raw pass-through; only a few tens of thousands of
small records need restoring. So the decoder must be a fast **streaming** filter: never hold more than one chunk's
record payloads in memory, and copy raw bytes in blocks.

## 2. Conventions

- All integers are little-endian. `i32` is signed 32-bit, `u32` unsigned, `i64` signed 64-bit, `u8` a byte.
- "Stream" below means a record inside the container (a precompressed item), not an I/O stream. The I/O streams
  are called input and output.

## 3. Top-level layout

```
FileHeader
Chunk*            (zero or more)
EndMarker
(anything after the end marker is ignored, but must be read and discarded, see section 10)
```

### 3.1 FileHeader

| field | type | rule |
|---|---|---|
| magic | 4 bytes | ASCII `XTL0`; anything else is an error |
| depth | i32 | maximum nesting depth plus one: top-level chunks are level 0, chunks inside a nested stream are level 1, and so on. Nesting is allowed only to levels below `depth` (see 7.3). Must be at least 1. |
| method length | u8 | length of the next field |
| method | bytes | free text naming the codecs used; **ignored** (read and skip) |
| resource count | i32 | must be 0 (otherwise unsupported) |
| dedup flag | i32 | must be `-2` (any other value is unsupported) |
| compressed flag | u8 | must be 0 (1 means an LZMA wrapper and 2 an external compressor; both unsupported, reject) |

In the real data the method text is `zlib+preflate` (13 bytes) and depth is 3, giving a 31-byte header. The decoder
must not depend on those exact values except where a rule above says so.

### 3.2 Chunk (level 0)

```
i32   resource count      must be 0 (otherwise unsupported); present only at level 0, see 7.3
i32   stream count N      0 or more; a negative value is the end marker (see 3.3)
i64   block size          must equal the sum of the `new` sizes of all N stream headers
N x StreamHeader          18 bytes each, see 4
bytes payloads            the payloads of stream 0..N-1, back to back; stream i has `new_i` bytes
N x ( u32 gap length G_i, G_i raw bytes )
u32   tail length T, T raw bytes
```

The chunk's output (in this order) is:

```
for i in 0..N-1:  gap_i bytes, then the restored bytes of stream i (exactly `old_i` bytes)
tail bytes
```

When `N` is 0 the block size is 0 and there are no headers, payloads or gaps; the chunk is just `T` and the tail.

### 3.3 End marker

At the position where a chunk would begin: the resource count (i32, 0) then a **negative** stream count (the real
data uses `-2147483648`; `-1` must also be accepted). Decoding stops there. If the input ends anywhere else (inside a
header, a payload, a gap or a tail, or before the end marker), it is an error.

## 4. StreamHeader (18 bytes)

| offset | type | field |
|---|---|---|
| 0 | u8 | `kind` |
| 1 | i32 | `old` size: number of bytes this stream produces in the output |
| 5 | i32 | `new` size: number of bytes of its payload in the container |
| 9 | i32 | `resource` (ignored; real data has -1 or other values; do not validate) |
| 13 | u8 | `codec` index; the only supported value is **7** |
| 14 | i32 | `option` |

`old` and `new` must be non-negative. `kind` values: 0 plain, 1 extended, 2 nested. Value 4 (a "duplicate" record)
and any value above 2 are unsupported and rejected. A `codec` other than 7 is unsupported and rejected.

### 4.1 Option bits

Bit 0 is the least significant bit.

- bits 0..2: **codec selector**: 0 = zlib, 2 = preflate. Values 1 and 3 and above are unsupported (rejected).
- for zlib only: bits 3..9 hold `lm` (7 bits): `level = lm / 10`, `memlevel = lm % 10` (integer arithmetic);
  bits 10..12 hold `w`; `windowBits = w + 8`.
- for preflate the remaining bits are not used by this decoder (they are ignored).

Supported zlib parameters: level 1..9, memlevel 1..9, windowBits 9..15. Anything else is rejected.

## 5. Payload layouts

Let `P` be the `new` bytes of the stream's payload.

- **plain (kind 0):** `data = P` (all of it), no correction data.
- **extended (kind 1):** the last 4 bytes of `P` are an i32 `E`. Then `E` must satisfy `0 <= E <= new - 4`. The
  correction data is the `E` bytes just before those 4 bytes, and `data` is everything before the correction data:
  `data = P[0 .. new-4-E)`, `diff = P[new-4-E .. new-4)`.
- **nested (kind 2):** `P` is itself a chunk stream (section 7); see 7.

## 6. Restoring one stream

Given `data` (and `diff` for extended and nested streams) and the codec selector, the restored bytes are:

- **zlib (selector 0):** compress `data` as one raw deflate stream (no zlib header and no checksum, i.e. negative
  window bits) with: level and memory level and window size from the option (4.1), compression method
  deflate, default strategy, one single call that flushes to the end. The result is the stream's output. Correction
  data (`diff`) is not used for zlib; if present it is ignored.
- **preflate (selector 2):** re-create the original deflate bytes from `data` (the inflated bytes) and `diff` by
  the preflate re-encoder (section 9). The call may fail; failure is a decode error.

In both cases the produced length must equal `old`; any mismatch is an error (the real data always matches).

## 7. Nested streams

### 7.1 Payload of a nested stream

`P` of a nested stream is a **chunk stream** exactly like the top level, with two differences: it has **no file
header**, and its chunks have **no resource count field** (the `i32` resource count of 3.2 is absent; each chunk
starts directly with the stream count). It ends with the same kind of end marker, but only the negative stream count
(4 bytes, no resource count in front of it). The real data ends nested payloads with `-2147483648`.

### 7.2 Nested decoding result

Decode the chunk stream of `P` (all the rules of section 3 apply, recursively, one level deeper) into memory. The
bytes it outputs have the layout:

```
u32 n, n bytes (the "data"), u32 e, e bytes (the "diff")
```

The total length must be exactly `4 + n + 4 + e`; anything else is an error. Then the nested stream is restored by
section 6 using that `data` and `diff` and the stream's own option (codec selector, zlib parameters). The restored
bytes (`old` of them) go to the output.

### 7.3 Depth

A nested chunk stream decoded inside a top-level stream is level 1; one inside that is level 2; and so on. A chunk
stream may only be decoded at a level strictly below the file header's `depth`; otherwise it is an error. Real data
nests one level (real header depth is 3).

## 8. What the decoder must output

Concatenation, in order, of every chunk's output (3.2). Nothing else is written. Output may be produced
incrementally (after each stream), but bytes written must never be revised.

## 9. Libraries (use them, do not re-implement)

- **zlib** (system, version 1.3.x): `deflateInit2`, `deflate(Z_FINISH)`, `deflateEnd`. Link with `-lz`
  (target `ZLIB::ZLIB` in CMake). The system's output must agree with the original tool; this was checked on
  hundreds of real streams.
- **preflate**, vendored in this repository under `third_party/preflate` (Apache-2.0, compiled as a static library by
  the build): header `preflate_reencoder.h`, function
  `bool preflate_reencode(std::vector<unsigned char>& deflate_raw, const std::vector<unsigned char>& preflate_diff, const std::vector<unsigned char>& unpacked_input);`
  It fills `deflate_raw` with the original deflate bytes and returns false on failure. Treat the library as a black
  box; do not read its implementation files. Do not assume it is thread safe; use it from one thread at a time
  (parallelism, if any, belongs outside it).

## 10. Errors, limits, input draining

- Any violation above makes the decode fail: the function returns false with a short message. Bytes already written
  stay written (the tests only check that the call fails).
- Sizes: every `old`, `new`, gap, tail and block size must be handled without overflow. Reject a `new` or `old`
  that is negative. Reject a stream count above 1,000,000 per chunk and a block size above 2 GiB.
- Allocation failure must be a clean failure, never a crash.
- **After a successful end marker, read and discard all remaining input until it ends** (the process feeding this
  stage would otherwise be blocked writing). On failure no draining is required.
- Memory: the decoder holds at most one chunk's headers and payload block at a time (plus the in-memory results of
  the nested decode, which are small, below 1 MB each in practice). Gaps and tails must be streamed through a
  fixed buffer (at most 1 MiB), never loaded whole; they can be hundreds of MB.

## 11. Interface

```cpp
namespace arcthaw {
// Reads the stream with `read` (returns the number of bytes read; fewer than asked only at end of input) and
// writes the restored stream with `write` (returns false on failure). On failure returns false and sets *err.
bool xtool_decode(const std::function<size_t(void*, size_t)>& read,
                  const std::function<bool(const void*, size_t)>& write,
                  std::string* err);
}
```

Files to create: `src/codecs/xtool.h`, `src/codecs/xtool.cpp`, `tests/xtool_test.cpp` (a runner like the existing
`tests/srep_test.cpp`: argument 1 = cases directory, optional argument 2 = name filter; runs every case, prints
PASS/FAIL, prints peak memory, exits non-zero if any case fails). Do not edit other files, in particular the build
files; the integrator wires the target. The runner must compile with
`g++ -std=c++17 -O2 -Ithird_party/preflate -Ithird_party/preflate/support -include third_party/preflate/pch.h` against the
sources in `third_party/preflate` and `-lz -lpthread`.

## 12. Test vectors

A directory of cases (see the list below); the conventions:

- `NAME.in` with `NAME.out`: decode must succeed and the output must equal `NAME.out`.
- `err-*.in` and `unsup-*.in`: decode must **fail** (return false). There is no expected output.

Cases cover: empty streams and end markers, tail-only chunks, a 3 MiB tail, preflate streams of increasing size
up to about 20 MB, every distinct zlib option seen in the real data, nested streams (small to large, plus two nested
zlib streams and a crafted two-level case), mixed-kind chunks of 60 streams, three chunks in a row, large gaps,
trailing bytes after the end marker, truncation at each structural point, a corrupted payload, a corrupted
correction stream, invalid extended sizes, a nested stream deeper than the header allows, and the unsupported
features (resources, dedup flag, compressed flag, duplicate records, unknown codec index).

## 13. Things this spec does not decide (report them instead of guessing)

If while implementing you meet a case the text above does not settle, stop and list it in your report. Known soft spots:
the exact treatment of a `block size` that disagrees with the headers beyond what is stated; behaviour for stream
counts above the limits in section 10; whether `resource` should ever be validated.
