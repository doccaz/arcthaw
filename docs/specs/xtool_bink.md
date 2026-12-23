# Spec: the `xtool` container, video-recompressor variant (arc-04 form)

Behaviour-only addendum to `docs/specs/xtool.md`. The container framing (chunks, stream headers, gaps, tails, the end marker) is
the same as there; read that spec first. This one lists only the differences and the new record restoration. The implementer
uses only these two specs, the vectors, and the interfaces named below.

## 1. Differences from the base container

File header (the base spec's layout, with these values):

| field | value here |
|---|---|
| depth | 2 (nested streams are not used here; a nested record, kind 2, is unsupported) |
| method text | `bink` (ignored) |
| **resource count** | **1** (the base spec requires 0). One resource: `u8 name length`, the name bytes, `i32 size`, `size` bytes of data. Read and **ignore** it (any content; the size must be between 0 and 1 MiB; more than one resource is unsupported) |
| dedup flag | -2 (as before) |
| compressed byte | 0 (as before) |

Chunks: unchanged (a chunk starts with `i32` resource count which must be 0, then the stream count, block size, stream headers,
payloads, gaps and tail; the end marker is a negative stream count after a zero resource count).

Stream header: the 18 bytes of the base spec. Supported here: `kind = 1` (extended) only; `codec = 4`; `option = 0xBCBA7B89`
(as an unsigned 32-bit number; bit 31 set means "patch mode", which is the only mode supported); any other combination is
unsupported (error). `old` and `new` are as in the base spec; `resource` is ignored.

## 2. Payload of a stream and its restoration

The payload of `new` bytes is laid out as in the base spec for kind 1: `data`, then `diff`, then an `i32 E` (the size of `diff`,
`0 <= E <= new - 4`); `data = payload[0 .. new-4-E)`, `diff = payload[new-4-E .. new-4)`.

To restore the `old` output bytes:

1. `base = bink_decode(data)`: the project's native decoder for the compressed video stream (interface below); it returns a byte
   string of any length (typically within a few thousand bytes of `old`, and can be shorter or longer).
2. Build the **prefix** `base` followed by **24 zero bytes**.
3. `diff` is one zstd frame (a "patch") that was made by compressing the original `old` bytes against `prefix` used as a
   reference (zstd "prefix" mode). Decompress it with the system libzstd: `ZSTD_DCtx_setParameter(ctx, ZSTD_d_windowLogMax, w)` with
   `w = floor(log2(len(prefix) - 24)) + 2` (any larger value up to 31 is also accepted), then `ZSTD_DCtx_refPrefix(ctx, prefix, len(prefix))`,
   then `ZSTD_decompressStream` until the input is consumed. The result must be exactly `old` bytes. Any error or any other length is an
   error. (Feeding all of `diff` in one call is fine; the frame may lack the final empty block, so stop when the input is consumed.)

Everything else (gaps, tails, output order) is as in the base spec.

## 3. Interfaces

```cpp
namespace arcthaw {
// provided elsewhere (the Bink decoder); thread-safe; returns false with a message on a malformed stream
bool bink_decode(const uint8_t* in, size_t n, std::vector<uint8_t>* out, std::string* err);
// this unit:
bool xtool_bink_decode(const std::function<size_t(void*, size_t)>& read,
                       const std::function<bool(const void*, size_t)>& write,
                       std::string* err, unsigned threads = 0);
}
```
`xtool_bink_decode` is a streaming filter like the base `xtool_decode`: streams are restored in parallel by a worker
pool (default one per hardware thread, at most 32); output strictly in order; bounded memory (real streams reach 330 MB of
input and 374 MB of output, and `bink_decode` needs a few times that; the 93 streams of the first vector set stayed below
70 MB and 75 MB); gaps and tails streamed through a fixed buffer; the input is drained after the end marker; all the base
spec's error rules apply (truncation, bad sizes, unsupported fields, failures of any step; no hangs, no crashes, clean thread
shutdown).

**Scheduling across chunks.** The streams of different chunks are independent of each other, and real files have many chunks
that hold a single large stream (a stream of 300 MB takes about 15 s of one core). Processing one chunk after the other
therefore leaves most cores idle. A conforming implementation keeps the workers busy across chunk boundaries: it reads the
next chunk (headers, payloads, gaps, tail) and queues its streams while earlier streams are still being restored or written,
within a bounded amount of memory (a budget on payload bytes read ahead and on restored output not yet written; at least one
chunk is always allowed). Observable behaviour must not change: output strictly in the order of the input, the same error
message and the same bytes written before a failure for every worker count and every read-ahead depth (the error reported is
the one of the first failing step in input order; bytes of everything before it are written, nothing after it).

Files to create: `src/codecs/xtool_bink.h`, `src/codecs/xtool_bink.cpp`, `tests/xtool_bink_test.cpp`. The test runner links a
**stand-in** for `bink_decode` defined in the test (not in the codec): it looks the decoder output up in a manifest, see section 5.
Compile: `g++ -std=c++17 -O2 tests/xtool_bink_test.cpp src/codecs/xtool_bink.cpp -lzstd -lpthread`.

## 4. Libraries

System libzstd only (and the standard library). No other code.

## 5. Test vectors

Directory `work/vec-xtool-bink/cases/`. `NAME.in` / `NAME.out`: decode must succeed and equal `NAME.out`. `err-*.in` and `unsup-*.in`:
decode must fail. The stand-in: `work/vec-xtool-bink/bink_stub.tsv` has one line per real compressed stream, tab separated: the ordinary CRC-32
(as zlib's `crc32`, 8 hex digits) of the `data` bytes, their length in decimal, and the path of the file holding the real decoder output for
them; the test's stand-in computes the CRC-32 and length of its input, looks them up, and returns the file's bytes (fails if not found).
Implement the CRC-32 yourself (a table is fine). Cases: an empty stream, single real streams
(smallest, median, largest of the sample), several streams in one chunk with and without gaps and tails, a whole real chunk of 93
streams (large), several chunks, and failures: truncations, bad option/codec/kind, a corrupted patch, a corrupted data block (the
stand-in then fails), a patch that yields the wrong length, extra resources, a nested record.
