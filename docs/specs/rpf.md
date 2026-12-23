# Spec: the `rpf` container decoder (subset)

Behaviour-only specification. It describes bytes in and bytes out. It contains no code from any tool, and the
implementer must not look at any upstream source, binary or analysis output; use only this document, the test
vectors, the two libraries named in section 9, and the interface style of the existing codec headers.

## 1. Purpose and scope

A stage in an archive pipeline receives a byte stream produced by a "precompressor" for one family of container
files. The precompressor split the data into **frames**. Inside a frame, deflate-compressed regions were replaced by
their inflated bytes (plus, rarely, a little correction data); everything else was kept as is, and long runs of zero
bytes were turned into a count. This stage reverses that: it re-creates every original byte and writes the
frames one after another.

The original compressed regions were produced by a deterministic compressor, so for most regions **nothing but the
inflated bytes is stored**: the decoder re-compresses them with a fixed library at a fixed setting and must get the
exact original bytes back (a CRC proves it).

Scope: stream version 2, stage 2 only. Anything else is rejected, never guessed. The real data is hundreds of GB
(over the whole archive the input is about 2.5 times the output; in some regions it is 5 to 11 times), so the decoder must be a fast, **multi-threaded streaming filter**.

## 2. Conventions

- All integers are little-endian. `u32` is unsigned 32-bit, `u8` a byte.
- A **varint** is an unsigned LEB128 number: 7 value bits per byte, least significant group first, bit 7 set on every
  byte except the last. Values must fit in 32 bits (at most 5 bytes); a longer or truncated varint is an error. A
  varint that is not in shortest form (for example `80 00` for zero) is an error.
- `CRC-32` is the ordinary CRC-32 (polynomial 0xEDB88320 reflected, initial value 0, final xor as in zlib's `crc32`).
- `Adler-32` is the ordinary Adler-32 as in zlib.

## 3. Stream layout

```
Header (9 bytes)
Frame*
Terminator (u32 0)
(end of input; any further byte is an error)
```

### 3.1 Header

| bytes | rule |
|---|---|
| 0..6 | the 7 bytes `52 50 46 39 50 43 1A` (ASCII `RPF9PC` then 0x1A) |
| 7 | version: must be **2** |
| 8 | stage: must be **2** |

### 3.2 Frame

```
u32 L        body length; L = 0 is the terminator (see above); L = 0xFFFFFFFF (a key record) is unsupported
u32 f1       length of the record map
u32 f2       number of output bytes this frame produces
u32 f3       CRC-32 of the L body bytes
u32 f4       CRC-32 of the "expanded frame" (see 5.2)
u32 f5       total size of the plaintext of all coded records (see 4)
L bytes      body
```

Size rules (a frame violating any of them is an error): `f1 <= 0x1000`; `f2 <= 0x800000`; `f5 <= 0x1000000`;
`L <= f1 + f2 + f5 + 0xA00`; the map holds at most 512 records. A **wide** frame, that is one with `f2 > 0x80000`
or `f5 > 0x200000`, must hold exactly one record, and that record must be a coded record (type 2); a wide frame made
of one raw record, one zero run or several records is an error. The CRC of the body must equal `f3` (check it before using the body).

## 4. Frame body

```
map          f1 bytes
raw lane     sum of A over all type-0 records
recipe sizes one varint per coded record, in record order
recipe lane  for each coded record with recipe size r >= 3, r bytes, in record order
plaintext lane  for each coded record in order: B bytes if r >= 1, or A bytes if r = 0
```

The four lanes must exactly fill the body (`L` bytes); leftover or missing bytes are an error.

### 4.1 Map

The map is a sequence of records, each starting with a varint `v`: `type = v & 3`, `A = v >> 2`; `A` must not be 0,
`A <= 0x800000`.

| type | meaning |
|---|---|
| 0 | **raw**: `A` bytes taken from the raw lane |
| 1 | **zero run**: `A` zero bytes; nothing is stored |
| 2 | **coded**: a second varint `B` follows (the plaintext size, `1 <= B <= 0x1000000`); the original is `A` bytes that must be re-created from `B` plaintext bytes (section 5.1). `A` must be at least 8 (smaller coded records are an error, whatever their recipe size) |
| 3 | unsupported (reject) |

The map must end exactly at `f1` bytes. The sum of all `A` must equal `f2`. The sum of `B` over all coded records
must equal `f5` (type-2 records with recipe size 0 also count their `B`; for those `B = A` is expected but only the
sum rule is checked). Reading the map from the body and every lane must stay inside the body.

## 5. Decoding a frame

### 5.1 Re-creating a coded record

Let `r` be its recipe size (the varint from the recipe-size lane).

- **r = 0:** the original bytes are the next `A` bytes of the plaintext lane (stored verbatim; `B` is not used to read).
- **r = 1:** compress the `B` plaintext bytes with the **libdeflate zlib compressor at level 12** (library function
  `libdeflate_zlib_compress`, which produces a 2-byte zlib header, the deflate data and a big-endian Adler-32). The
  result must be exactly `A` bytes long; otherwise error. This is by far the most common case.
- **r = 2:** unsupported (reject).
- **r >= 3:** the recipe is `r` bytes: the first 2 bytes are a zlib header `H0 H1` and the remaining `r - 2`
  bytes are "preflate correction data". Check the header: `H0 & 0x0F = 8`, `H0 >> 4 <= 7`, `H1 & 0x20 = 0` (no
  preset dictionary), and `(H0 * 256 + H1)` divisible by 31; otherwise error. Re-create the original deflate bytes by
  the preflate re-encoder from the `B` plaintext bytes and the correction data (section 9). The record is
  `H0 H1`, then those deflate bytes, then the Adler-32 of the plaintext as 4 bytes **big-endian**. Its length must
  be exactly `A` bytes. The re-encoder may fail; failure is an error.

Plaintext bytes for a record are consumed from the plaintext lane in order (`B` bytes for `r >= 1`, `A` for `r = 0`),
and recipe bytes from the recipe lane in order (`r` bytes each for `r >= 3`).

### 5.2 Expanded frame and output

The **expanded frame** is the concatenation of: the map bytes (`f1`), then the raw lane, then the re-created coded
records in order (each `A` bytes). Its CRC-32 must equal `f4`; otherwise error.

The frame's output (`f2` bytes) is built by walking the map in order: a type-0 record copies the next `A` bytes of
the raw lane; a type-1 record emits `A` zero bytes; a type-2 record copies the next `A` bytes of the re-created
records. After the walk, every lane byte must have been used.

## 6. Output

The concatenation of the frames' outputs, in frame order. Nothing is written for the header or terminator.

## 7. Errors

Any rule above that fails makes the decode fail: the function returns false with a short message. Output already
written stays written; tests only check that the call fails. Input that ends anywhere before the terminator, or has
any byte after the terminator, is an error. Allocation failure is a clean failure, never a crash. The decoder must not
read or write out of bounds on hostile input; every size is checked before it is used, with overflow-safe arithmetic.

## 8. Performance and threading (required)

Frames are independent of each other, so they must be decoded **in parallel** by a worker pool (default: the number
of hardware threads, at most 32) while a single writer emits the outputs **in input order**. The `read` and `write`
callbacks (section 10) are only ever called from one thread at a time each. Bound the memory: at most about 1 GiB of
frame data may be in flight at once (decoded or waiting); a slow writer must stall the reader. The compression step
(libdeflate level 12) is the cost; reading and CRC-checking must not be the bottleneck. The decoder must also
work with one thread (a parameter, see 10).

## 9. Libraries (use them, do not re-implement)

- **libdeflate** (system, version 1.19 or newer): `libdeflate_alloc_compressor(12)`, `libdeflate_zlib_compress`,
  `libdeflate_zlib_compress_bound`, `libdeflate_free_compressor`. Header `<libdeflate.h>`, link `-ldeflate`. A
  compressor object is not shared between threads: use one per worker.
- **zlib** (system): `crc32`, `adler32`. Link `-lz`.
- **preflate**, vendored under `third_party/preflate` (Apache-2.0, built as a static library): header
  `preflate_reencoder.h`, function
  `bool preflate_reencode(std::vector<unsigned char>& deflate_raw, const std::vector<unsigned char>& preflate_diff, const std::vector<unsigned char>& unpacked_input);`
  Treat it as a black box and do not read its implementation. It is not known to be thread safe: serialize calls to
  it with a mutex. It can fail, crash or use very large amounts of memory on corrupted correction data; the process
  running this decoder is limited externally, so do not try to guard against that beyond catching exceptions.

## 10. Interface

```cpp
namespace arcthaw {
// Reads the stream with `read` (fills up to n bytes, returns the count; fewer than n only at end of input), writes
// the restored data with `write` (returns false on failure). `threads` = 0 means one per hardware thread (at most 32).
bool rpf_decode(const std::function<size_t(void*, size_t)>& read,
                const std::function<bool(const void*, size_t)>& write,
                std::string* err, unsigned threads = 0);
}
```

Files to create: `src/codecs/rpf.h`, `src/codecs/rpf.cpp`, `tests/rpf_test.cpp` (a runner like the existing
`tests/xtool_test.cpp`: argument 1 = cases directory, optional argument 2 = name filter; runs every case, prints PASS/FAIL
and a summary line `N passed, M failed`, prints peak RSS, exits non-zero on any failure; it should run each case with
both 1 thread and 4 threads and require identical results). Do not edit any other file (the integrator wires the build).
The runner must compile with
`g++ -std=c++17 -O2 -Ithird_party/preflate -Ithird_party/preflate/support -include third_party/preflate/pch.h tests/rpf_test.cpp src/codecs/rpf.cpp third_party/preflate/*.cpp third_party/preflate/support/*.cpp -ldeflate -lz -lpthread`.
To limit memory on corrupted preflate input, the runner should set an address-space limit of 8 GiB at start.

## 11. Test vectors

- `NAME.in` with `NAME.out`: decode must succeed and the output must equal `NAME.out`.
- `err-*.in` and `unsup-*.in`: decode must **fail**.

The cases cover: an empty stream; single frames from the real data (smallest, median, largest, a frame made only of
raw and zero-run records, a frame with a very large single record); runs of 10, 100 and 500 real frames; crafted
frames with verbatim records (recipe size 0), preflate records (recipe size 3 or more) and wide frames; size-rule violations;
body and expanded-frame CRC mismatches; a corrupted plaintext lane; wrong record sums; truncation at each structural
point; a missing terminator; trailing bytes after the terminator; and the unsupported features (version, stage, key
record, record type 3, recipe size 2).

## 12. Things this spec does not decide (report them)

If you meet a case the text above does not settle, stop and list it in your report instead of guessing.
