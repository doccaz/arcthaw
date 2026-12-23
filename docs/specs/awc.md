# Spec: the `awc` container decoder (subset)

Behaviour-only specification of a container format, plus integration notes for one vendored public library. The container
rules below were established by studying the original tool and were checked against it as an oracle; they contain no tool code.
The implementer must use only this document, the test vectors, the system libraries named in section 10, and the **public
source of the vendored library** named in section 9 (which may be read freely). Do not look at anything else in the repository.

## 1. Purpose and scope

A stage in an archive pipeline receives a stream made by a "recompressor" for a family of game audio containers. Large parts
of such containers are sectors of 2048 bytes holding Opus audio packets. The recompressor split the data into **blocks**; in a
block, the Opus packets were taken out, entropy-coded with a context-mixing model (the public project "balrogg", GPL-3.0), and
the rest (literals, sector padding, packet sizes) was kept as a small "layout". Identical byte ranges that occur again later in
the stream were replaced by references to earlier ranges ("dedup"). This stage reverses all of that and writes the original
bytes. Everything is protected by CRC-32C checksums, so a wrong result is always detected.

Scope: stream signature `OPUSBLR3`; block kinds raw (1) and dedup (3) whose inner block is raw or solid (2) with an Opus archive
(`cfg` ids 245 and 372 occur in the real data; any valid archive is accepted); layout operations 0 and 2. Everything else is
rejected, never guessed. The real data is tens of GB of output, so the decoder must be a fast, **multi-threaded streaming filter**.

## 2. Conventions

- All integers are little-endian. A **varint** is an unsigned LEB128 number of at most 5 bytes (7 bits per byte, least
  significant first, bit 7 set on all but the last byte; the value must fit 32 bits; a truncated or longer varint is an error).
- `CRC-32C` is the Castagnoli CRC (reflected polynomial 0x82F63B78, initial value and final xor 0xFFFFFFFF).
- Every size is checked before use with overflow-safe arithmetic.

## 3. Stream layout

```
Signature (16 bytes):  4F 50 55 53 42 4C 52 33  AB D7 62 86 2E 92 39 CA        ("OPUSBLR3" and 8 fixed bytes)
Block*                 (zero or more)
End marker             (32 zero bytes)
(end of input; any further byte is an error)
```

`OPUSBLR1` and `OPUSBLR2` (same 8 trailing bytes) are other variants the original tool accepts; they are **unsupported** here
(error). A stream that ends before the end marker, or has any byte after it, is an error. Signature plus end marker alone is a
valid empty stream.

## 4. Outer block header (32 bytes = 8 u32: h0..h7)

The low byte of `h0` is the kind; the upper 24 bits are ignored for kinds 1 and 3. Kind 0 is the end marker (all 32 bytes zero).

| kind | meaning | rules |
|---|---|---|
| 1 | raw block | `h1 = h2 = L` with `1 <= L <= 268435456`; `h3` = CRC-32C of the data; `h4..h7 = 0`; body = `L` bytes; output = those bytes |
| 3 | dedup block | `h1 = A` (output length, `1 <= A <= 2^28`); `h2 = T` (body length); `h3` = CRC-32C of the A output bytes; `h4 = I` (length of the decoded inner block, may be 0); `h5 = E` (bytes of dedup entries, a multiple of 16); `h6 = h7 = 0` |
| anything else | | error (kind 2 as an outer block is unsupported) |

A dedup block body is `[inner header, 32 bytes][inner payload, P bytes][E bytes of dedup entries]`, with
`T = 32 + P + E`. If `I = 0` there is no inner header and no payload, and `T = E`. If `I > 0` then `P` comes from the inner header.
A header whose declared body extends past the end of the input, a wrong `T`, or any violated rule is an error.

## 5. Inner block (dedup blocks with `I > 0`)

Inner header `i0..i7` (u32 each). The low byte of `i0` is the kind: 1 raw, 2 solid; anything else is an error.

- **Raw inner block:** `i0` must equal exactly 1; `i1 = i2 = I`; `i4 = i5 = i6 = i7 = 0`; `i3` = CRC-32C of the `I` payload
  bytes. The inner block is those bytes.
- **Solid inner block:** `i0 = 2 | (W << 8)` where `W` is a working-memory hint in MiB (28, 29 or 32 in real data); any value is accepted and it may be ignored; `i1 = I`; `i2 = P`;
  `i3` = CRC-32C of the **decoded inner block**; `i4` = length of the Ogg stream the Opus archive decodes to; `i5` = decoded layout
  length; `i6` = compressed layout length; `i7` = CRC-32C of the whole payload (all `P` bytes). If `i5 == i6` the layout would be stored uncompressed; that never occurs and is unsupported (error); `i6` must be at least 6.
  The payload is `[layout: i6 bytes][Opus archive: P - i6 bytes]`. Check `i7` first; a mismatch is an error.

Decoding a solid inner block gives `I` bytes (section 7). The CRC-32C of those bytes must equal `i3`.

## 6. The two parts of a solid payload

- **Layout.** A standard LZMA stream ("LZMA alone" without the 8-byte uncompressed-size field): 5 property bytes (real data:
  `5D 00 00 01 00`, i.e. lc 3, lp 0, pb 2, dictionary 64 KiB), then the range-coded data; it decodes to exactly `i5` bytes. A
  corrupted or short stream is an error. (The project already has a raw LZMA1 decoder, `src/lzma_raw.h`; liblzma would also do.)
- **Opus archive.** A "BALROGG" archive as produced by the public balrogg project: 22-byte header (`"BALROGG" 00`, kind byte `04` =
  Opus, a config byte, a u64 length, a u32 CRC-32C), then chunk data. It decodes (section 9) to an **Ogg stream** of exactly `i4`
  bytes whose CRC-32C equals the archive header's value (the library checks this itself). Treat any failure as an error.

The Ogg stream consists of consecutive **links** (logical streams, "chained Ogg"): each starts with a page with the
beginning-of-stream flag, whose first packet is `OpusHead` (at least 19 bytes), then a page set whose first packet is
`OpusTags` (at least 16 bytes; synthetic, never output), then audio packets; the last page of the link has the end-of-stream
flag. Packets are reassembled from page segments in the usual Ogg way (lacing values; a segment of 255 continues the packet,
possibly into the next page). Page checksums need not be verified.

## 7. The layout interpreter: producing the inner block

The layout (decoded, `i5` bytes) is read from the start. The inner block is built by a loop. `ogg` is the Ogg stream, positioned
at the first link.

```
loop:
    n = varint ; copy n bytes from the layout to the output (literals)
    op = next layout byte
    op 0: end. The output must now be exactly I bytes, the layout fully consumed, and all links of the Ogg stream consumed. Done.
    op 2: an Opus link:
        sectors = varint                      (1 <= sectors <= remaining output space / 2048)
        take the next link of the Ogg stream; skip its OpusHead and OpusTags packets
        repeat `sectors` times (one 2048-byte sector each):
            k = varint                        (0 <= k <= 682)
            if k == 0: copy the next 2048 bytes of the layout to the output (a raw sector)
            else:
                used = 0
                repeat k times:
                    packet = next audio packet of the link (length s, 1 <= s <= 2046 - used)
                    output u16 (s) little-endian, then the packet bytes ; used += 2 + s
                copy (2048 - used) bytes from the layout to the output (padding)      (used <= 2048)
        afterwards the link must be exhausted exactly: no audio packet left over, and the end-of-stream page reached.
        Running out of packets inside the sectors is an error.
    any other op (including 1 and 3, which the original format defines but which do not occur in the data): error.
```

Any read past the end of the layout, the output limit `I`, or the Ogg stream is an error.

## 8. Dedup entries and the block output (kind 3)

The `E/16` entries are 16 bytes each: `u64 w`, `u64 id`; the entry's `offset` is the low 32 bits of `w` and its `size` the high 32 bits.
Let `count` be the number of definitions registered so far in the whole stream (all earlier blocks, starting at 0) and `prev = 0`.
For each entry in order:

```
require prev <= offset <= I
output the inner bytes [prev, offset)                       (a literal gap)
if id == 0:                                                 (a definition)
    require size >= 64 and offset + size <= I
    output inner[offset, offset + size) ; register it as definition number ++count ; prev = offset + size
else:                                                       (a reference)
    require 1 <= id <= count and size == (size of definition id)
    output the bytes of definition id ; prev = offset
after the last entry: output the inner bytes [prev, I)
```
Violations of the `require` lines (an entry that goes backwards, an entry outside the inner block, a size below 64, an unknown or
forward id, a size that differs from the definition's size) are errors. The total output must equal `A` bytes and its CRC-32C
must equal `h3`. With `I = 0` the inner block is empty and only references (and no definitions) can occur.

Definitions are numbered globally across blocks, so references may name definitions made hundreds of blocks earlier (in real data
up to about 12,000 definitions back). The decoder must therefore keep the bytes of **every** definition: store them in a scratch file
in a caller-given directory (append in order; keep an index of offset and size in memory; read back for references), with a RAM cache
as it sees fit. Never read a pre-existing scratch file: create it new (and remove it when done, also on failure).

## 9. The vendored library (balrogg) and integration

The Opus archive is decoded by the public project **balrogg** (Kamila Szewczyk, GPL-3.0; its Opus parser derives from libopus
and is BSD-3, with its notice). Vendor the release **1.7** source (a copy of the public source is at `work/ref/balrogg-1.7`; releases 1.6, 1.7 and
the development trunk have identical Opus code, and 1.6 and trunk were verified to decode the real archives exactly) into
`third_party/balrogg/`, keeping only the parts the Opus decode path needs, with `COPYING`, every copyright header, and a
`README.md` listing the origin, version, the files kept, and every change made. Changes are allowed where needed to use it as a
library (for example, an entry function that takes the archive bytes and returns the Ogg stream bytes, no `exit`, no use of
standard output), but keep them small and documented. You may read the whole library source.

The library keeps **process-global model state**, so two decodes must not run at the same time in one process. Either run each
block's Opus decode in its own child process (a pool of long-lived worker processes fed through pipes is fine; the project's own
process helpers are in `src/process.h`), or make the state per-thread; the first is simpler and must be robust (a crashing child
is an error, not a hang). Use the portable scalar kernels (the library selects SIMD kernels by itself; they are bit-identical).
Compile the vendored C sources with `-std=gnu99 -O2` and without warnings noise.

## 10. Parallelism, memory, libraries

Blocks are independent up to the dedup stage. Required pipeline: a reader parses block headers and reads bodies; workers decode inner
blocks (CRC checks, layout decompression, Opus decode, layout replay) in parallel; **one writer** (the dedup stage) resolves entries,
updates the scratch store, checks the final CRC and writes block outputs **strictly in stream order**. Bound memory: at most about
2 GiB of block data in flight; a slow writer stalls the reader. A raw block of up to 256 MiB must stream through without a copy
beyond what the CRC needs. Default workers: one per hardware thread, at most 32 (a parameter allows fewer); each decode needs a
few hundred MB.

System libraries: zlib is not needed; CRC-32C needs your own table or `crc32c` instruction (check `__builtin_ia32_crc32` availability
or use a table; the result is just the Castagnoli CRC). The LZMA layout can use `src/lzma_raw.h` (read its header; it is part of this
repository and decodes raw LZMA1 with given properties). Nothing else.

## 11. Errors

Any failure returns false with a short message; output already written stays written; tests only check that the call fails. All
threads and child processes must stop cleanly on failure (no hangs, no zombies, no leaked scratch file), and the reported error is
the first one in stream order. Allocation failure is a clean failure. Hostile sizes never cause huge up-front allocation.

## 12. Interface

```cpp
namespace arcthaw {
// Reads the stream with `read` (fills up to n bytes, returns the count; fewer than n only at end of input), writes the restored
// data with `write` (returns false on failure). `scratch_dir` must be an existing writable directory. `threads` = 0 means one per
// hardware thread (at most 32).
bool awc_decode(const std::function<size_t(void*, size_t)>& read,
                const std::function<bool(const void*, size_t)>& write,
                std::string* err, const std::string& scratch_dir, unsigned threads = 0);
}
```

Files to create: `src/codecs/awc.h`, `src/codecs/awc.cpp` (plus any helper `.cpp`/`.h` under `src/codecs/awc_*`), the vendored tree
under `third_party/balrogg/`, a build script `work/tmp/awc_impl/build.sh` that compiles everything for the tests (the integrator will
write the CMake rules), and `tests/awc_test.cpp` (a runner like `tests/rpf_test.cpp`: argument 1 = cases directory, optional argument 2
= name filter; runs every case with 1 thread and with 4 threads requiring identical results; per case uses a fresh scratch directory
under the system temp dir; prints PASS/FAIL, `N passed, M failed` and peak RSS; exits non-zero on any failure). Do not edit any other
file.

## 13. Test vectors

- `NAME.in` with `NAME.out`: decode must succeed and the output must equal `NAME.out` (some are large real prefixes).
- `err-*.in` and `unsup-*.in`: decode must **fail**.

Cases: empty stream; raw blocks; dedup blocks with raw inner data covering definitions, references in the same block and in later
blocks, reference-only blocks, literal gaps and tails; a mixed stream; real prefixes of 1, 2, 4 and 8 blocks of the real stream
(solid inner blocks, with real references); and failures: bad signature, other signatures, truncation at each structural point,
missing end marker, trailing bytes, bad checksums at every level, wrong sizes, bad dedup entries, and corrupted real solid blocks.

## 14. Things this spec does not decide (report them)

If you meet a case the text above does not settle, stop and list it in your report instead of guessing.
