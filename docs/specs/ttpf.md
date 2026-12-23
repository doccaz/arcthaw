# Spec: the `ttpf` container decoder (subset)

Behaviour-only specification (the pseudocode below states exact rules; it is not code taken from any tool). The
implementer must not look at any upstream source, binary, analysis output or other files in the repository; use only this
document, `docs/specs/ttpf_tables.json`, the test vectors, the libraries named in section 10, and the interface style of
the existing codec headers.

## 1. Purpose and scope

A stage in an archive pipeline receives a byte stream produced by a "precompressor" for one family of game-resource
files. The precompressor cut the original file into **records**: literal bytes, runs of zero bytes, deflate-compressed
regions (replaced by their inflated bytes plus a checksum), and texture regions that were compressed with a custom
entropy-coded texture format (replaced by a re-organised form plus a checksum). This stage re-creates the original file:
literals are copied, zero runs are written, deflate regions are re-compressed by a fixed library at a fixed setting, and
texture regions are re-encoded by the algorithm in section 7. Every re-created region has a CRC-32 in its record header and
is checked against it, so a wrong result is always detected.

Scope: stream header `A = 2`, `B = 2`; record tags 1, 2, 4 and 6; texture modes 1, 3, 4, 5, 6, 7. Anything else is rejected,
never guessed. The real data is tens of GB of output, so the decoder must be a fast, **multi-threaded streaming filter**.

## 2. Conventions

- All integers are little-endian; `u8`, `u32` as usual. `crc32` is the ordinary CRC-32 (as zlib's `crc32` function).
- A **varint** is an unsigned LEB128 number of at most 5 bytes: 7 value bits per byte, least significant first, bit 7 set on
  all but the last byte; in the 5th byte only the low 4 bits may be used (value must fit 32 bits: a 5th byte above 0x0F is an
  error). The shortest-form rule does not apply here (a non-shortest varint is accepted). A truncated varint is an error.
- `size_t`-safe arithmetic everywhere: every size read from the input must be checked before use.

## 3. Stream layout

```
Header (9 bytes): 54 54 50 46 50 43 1A  A  B        ("TTPFPC", 0x1A, then A and B)
Record*                                              (zero or more)
Terminator (one byte 00)
(end of input; any further byte is an error)
```

`A` and `B` must both equal 2; otherwise the stream is unsupported (error). A stream that ends anywhere before the terminator
(including inside a record, or with no terminator at all), a stream shorter than 10 bytes, and a stream with **any byte after
the terminator** are all errors. A stream with only the 9 header bytes and the terminator is valid and produces no output.

### 3.1 Records

Each record starts with a tag byte. The tag byte 0 is the terminator, not a record. Any tag other than 0, 1, 2, 4 or 6 is an error.

| tag | layout after the tag byte | output |
|---|---|---|
| 1 | `u32 n`, then `n` bytes | the `n` bytes (literal) |
| 2 | `u32 n` (at most 0x40000) | `n` zero bytes |
| 4 | `u32 clen`, `u32 rawlen`, `u32 crc`, then `rawlen` bytes | re-compressed region (section 6) |
| 6 | `u32 clen`, `u32 rawlen`, `u8 mode`, `u32 plen`, `u32 crc`, then `plen` bytes | texture region (section 7) |

Limits: `n` is at most `0x40000000` for tag 1 and at most `0x40000` for tag 2 (records with `n = 0` are accepted and
produce nothing); for tags 4 and 6, `1 <= clen <= 0x4000000`, `1 <= rawlen <= 0x2000000`; for tag 6,
`1 <= plen <= 0x8000000`. A record whose declared sizes exceed these limits is an error even if the input has the bytes.

The output of the stage is the concatenation of the record outputs in record order.

## 4. Tag 4: re-compressed region

The `rawlen` payload bytes are re-compressed with the **libdeflate zlib compressor at level 12** (function
`libdeflate_zlib_compress`; it writes a 2-byte zlib header, the deflate data, and a big-endian Adler-32). The result must be
exactly `clen` bytes long and its `crc32` must equal `crc`; otherwise error. The result is the record's output.

## 5. Parallelism and memory (required)

Records are independent, so they must be restored in parallel by a worker pool (default: one worker per hardware thread,
at most 32; a parameter allows 1). A single writer emits record outputs strictly **in input order**. A reader thread
parses record headers and reads payloads. The `read` and `write` callbacks (section 11) are each called from one thread at
a time. Bound memory: at most about 1 GiB of record data (inputs not yet restored plus restored outputs not yet written)
in flight; a slow writer must stall the reader. Always admit at least one record when nothing is in flight. Tag 1 and tag 2
records need no worker (the writer or reader may handle them, still in order). Tag 4 costs libdeflate level 12 (slow, about
5 MB/s per core) and is what the pool parallelises; one libdeflate compressor object per worker (not shared between
threads).

## 6. Texture mode parameters

From `docs/specs/ttpf_tables.json`: `modes[mode]` has `nstreams` (12 or 16), `block_size` (8 or 16) and `widths` (symbol
bit width of each stream, one entry per stream). `mode` must be one of 1, 3, 4, 5, 6, 7 (any other value is an error).
`rawlen` must be a multiple of `block_size`. Let `nsym = rawlen / 8`.

## 7. Tag 6: restoring a texture region

Inputs: `mode`, `rawlen`, `clen`, `payload` (`plen` bytes), the expected `crc`. Output: exactly `clen` bytes whose crc32 equals
`crc`; otherwise error. The restoration has four steps: parse the payload (7.1), build static probability models (7.2),
rANS-encode every chunk of every stream (7.3), and merge the per-stream byte strings into one output by replaying a
lock-step decoder (7.4). Then append `V0` zero bytes (7.5).

### 7.1 Payload grammar

```
payload      := varint V0
                stream[0] ... stream[nstreams-1]
stream[s]    := varint nchunks
                chunk_desc * nchunks
                raw[s]                       ; nsym bytes, the symbols of this stream, in order
chunk_desc   := u8 flags, varint L, varint N, u8 E          ; bit 4 of flags must be set (see below)
```

Rules (any violation is an error):
- `V0 < clen`.
- `total` starts at `V0`. For every stream: `nchunks >= 1`, `nchunks <= (payload bytes left after reading nchunks) / 4`
  (integer division) and `nchunks <= (clen - total) / 3` (integer division).
- For every chunk: `1 <= L <= 0x10100`; bit 5 of `flags` (`0x20`) is set **exactly when** `L > 0x100`; `E <= 8`; bit 4 of
  `flags` (`0x10`) must be **set**: a chunk with an explicit initial state (bit 4 clear, followed by a varint `X`) is
  **unsupported** and is an error; the running symbol count of the stream plus `N` must not exceed `nsym`. Then
  `total += L + 2 + (1 if flags & 0x20 else 0)`.
- After the chunks of a stream, the sum of their `N` must equal `nsym`, and `nsym` raw bytes follow (the stream's symbols).
- After the last stream the payload must be fully consumed (`plen` exact), and `total` must equal `clen`.
- Chunk `c` of stream `s` consists of the next `N` symbols of `raw[s]`. Its symbol width is `bits = widths[s] - (flags >> 6)`;
  `bits` must be in 1..8 and every symbol of the chunk must be `< 2^bits`. The model group is `g = bits - 1` and the
  model number is `m = flags & 0x0F`.
- Chunk flags summary: bits 0..3 model number; bit 4 "default initial state" (always set); bit 5 long length header;
  bits 6..7 width reduction `d`.
- The initial rANS state of every chunk is `2^24`.

### 7.2 Static models

For group `g` (0..7) and model `m` (0..15), the row `p[0..10]` = `model_params[g][m]` (u32). The model assigns to every
symbol `s` in `0 .. 2^(g+1)-1` a frequency `freq[s]` and a start `start[s]` in a table of 65536 slots, and a reverse map
`slot2sym[0..65535]`:

```
cum = p[0]
freq[0] = p[0] - 1 ; start[0] = 1                # symbol 0 (slot 0 itself is never valid)
sym = 1
for j in 0..g:                                    # class j holds symbols 2^j .. 2^(j+1)-1
    for k in 1..2^j:
        freq[sym] = p[j+1] ; start[sym] = cum
        if p[j+1] != 0: cum += p[j+1]
        sym += 1
slot2sym[0 .. p[0]-1] = 0                         # the first p[0] slots map to symbol 0
for every symbol s >= 1 with freq[s] != 0: slot2sym[start[s] .. start[s]+freq[s]-1] = s
```
Symbols with `freq = 0` cannot be encoded (error if met). Symbols `>= 2^(g+1)` have `freq = 0`. (A row always satisfies
`p[0] + sum_j 2^j p[j+1] = 65536`.) Models are constants: build each on first use (only 128 exist).

### 7.3 Chunk encoding

For every chunk, with symbols `sym[0..N-1]`, model `(g, m)` and descriptor values `flags, L, E` (initial state `x = 2^24`):

```
cap = L + E ; out = [] (byte list, "emission order") ; x = 2^24
for t = N-1 downto 0:                              # symbols are encoded in reverse order
    f = freq[sym[t]]  (error if 0) ; xmax = f * 65536
    while x >= xmax:
        error if len(out) == cap ; out.append(x & 0xFF) ; x = x >> 8
    x = (x / f) * 65536 + (x % f) + start[sym[t]]  # integer division; error if the result is <= 2^24
left = x
if x != 0 and len(out) != cap:                     # flush the state, low byte first, while room is left
    n0 = len(out) ; k = 0 ; st = x
    loop:
        out.append(st & 0xFF) ; left = st >> 8
        if cap - n0 <= k + 1: break                # buffer full: `left` is what did not fit
        st = st >> 8 ; k = k + 1 ; left = 0
        if st == 0: break
pad `out` with zero bytes until len(out) == cap
check: left == 0
check: out[0 .. E-1] are all zero (error otherwise)
header = [flags, L-1]                    if (flags & 0x20) == 0
         [flags, (L-0x101) & 0xFF, (L-0x101) >> 8]   otherwise
chunk bytes = header followed by reverse(out[E ..])   # exactly L body bytes
```
Failed checks are errors. The **byte string of a stream** is the concatenation of its chunk bytes in chunk order. With
default states `left` is always 0 and the first 4 body bytes of a chunk are its final state, big-endian.

### 7.4 Merging the streams: lock-step decoder replay

The stream byte strings are not simply concatenated. The original format interleaves them in the order in which a decoder
that decodes all streams in lock step would fetch their bytes. Replay that decoder, appending to the output every byte that
any stream fetches at the moment it fetches it.

Constants: `L24 = 2^24`, `FETCH_BUDGET = 8`, 32-bit unsigned arithmetic (`mod 2^32`) for all decoder states.
Per stream `i` (0..nstreams-1) keep:
`kind` (FLAGS, LEN1, LEN2, DECODE; initially FLAGS), `model`, `rem` (body bytes of the current chunk not yet consumed),
`x`, `x2` (decoder states, initially 0), `cnt` (symbols looked up so far, over the whole stream, initially 0), `zc`
(virtual zero bytes shifted in at the end of a chunk), `width`, `flags`, `byte` and `hasbyte` (a one-byte holding register),
`sym` and `pend` (a symbol that was looked up and is waiting to be applied), `fin` (stream finished), `applied` (already
stepped in the current epoch), `skip`, and `pos` (read position in this stream's byte string). `nfin` counts finished
streams. `out` is the output byte vector. Let `limit = ((nstreams + 1) * nsym + 1 + clen) * 16`; if the number of rounds
reaches `limit`, error. A fetch beyond the end of a stream's byte string is an error.

Repeat **rounds** until the end condition. One round is phase A, phase B, the epoch barrier:

**Phase A** — `budget = FETCH_BUDGET`; for `i` in 0..nstreams-1, with `S = stream i`:
```
if S.fin: S.skip = 1 ; continue
fetch = false ; pair = false
if S.pend == 0:
    S.skip = 0
    if S.kind == DECODE: S.x2 = S.x ; fetch = (S.hasbyte == 0 and S.rem != 0)
    else:                              fetch = (S.hasbyte == 0)
else:                                  # a symbol is waiting
    S.skip = S.applied
    if S.applied: continue             # already stepped this epoch: stall
    if S.kind == DECODE:
        f = model.freq[S.sym] ; st = model.start[S.sym]
        error if f == 0 or (S.x & 0xFFFF) < st
        S.x2 = ((S.x >> 16) * f + (S.x & 0xFFFF) - st) mod 2^32       # rANS decode step
        if S.hasbyte: pair = true
        elif S.rem != 0: fetch = true
        else: pair = true
    else:                              # (cannot normally happen: no symbol is pending in header phases)
        if S.hasbyte: pair = true else fetch = true
if fetch:
    if budget == 0: S.skip = 1 ; continue                # out of bytes for this round: starve
    b = bytestring[i][S.pos] ; S.pos += 1 ; out.append(b) ; budget -= 1
    S.byte = b ; S.hasbyte = 1
    if S.pend: pair = true
if pair: S.pend = 0 ; S.applied = 1
```

**Phase B** — for `i` in 0..nstreams-1 (skip if `S.fin` or `S.skip`):
```
if S.kind == DECODE: nfin += decode_step(S)            # see below; returns 1 when the stream finishes
elif S.hasbyte:                                         # a header byte arrived
    S.hasbyte = 0
    if S.kind == FLAGS:  S.zc = 0 ; S.kind = LEN1 ; S.flags = S.byte ; S.width = widths[i] - (S.byte >> 6)
    elif S.kind == LEN1:
        error if S.width not in 1..8
        S.model = model(g = S.width - 1, m = S.flags & 15)
        if S.flags & 0x20: S.rem = S.byte ; S.kind = LEN2
        else:              S.rem = S.byte + 1 ; S.kind = DECODE
    else:                                               # LEN2
        S.rem = S.byte * 256 + 0x101 + S.rem ; S.kind = DECODE
```

**Epoch barrier**:
```
if there is no stream with (applied == 0 and (fin == 0 or pend != 0)):  set applied = 0 for all streams
for every stream with fin and pend and not applied: pend = 0 ; applied = 1
rounds += 1 ; error if rounds >= limit
end condition: nfin == nstreams and no stream has applied or pend set  ->  the replay is done
```

**decode_step(S)** (phase B for a stream in kind DECODE; every chunk has a default initial state). `x = S.x2`. First decide
an initial action `act`:

```
if x > 0xFFFFFF:                                  # state >= 2^24
    if x != L24: act = LOOKUP(x)
    else:        S.pend = 0 ; S.x = L24 ; error if S.rem != 0 ; act = END_CHUNK
elif S.rem == 0:                                  # body exhausted, state < 2^24
    act = ZERO_FILL(x)
elif S.hasbyte == 0:                              # need a byte, none held
    S.pend = 0 ; S.x = x ; return 0
else:                                             # consume the held byte
    x = ((x << 8) mod 2^32) | S.byte ; S.hasbyte = 0 ; S.rem -= 1
    if S.rem != 0:
        if x > L24: act = LOOKUP(x)
        else: S.pend = 0 ; S.x = x ; error if x == L24 ; return 0
    else:                                         # that was the last body byte
        if x == 0 or x >= L24:
            if x > L24: act = LOOKUP(x)
            else: S.pend = 0 ; S.x = x ; if x != L24: return 0 ; act = END_CHUNK
        elif S.zc <= 7: act = ZERO_FILL_SHIFT(x)
        else: S.pend = 0 ; S.x = x ; return 0
```
Then run actions until one returns:
```
LOOKUP(x):
    if S.cnt < nsym: S.sym = model.slot2sym[x & 0xFFFF] ; S.cnt += 1 ; S.pend = 1 ; S.x = x ; return 0
    S.pend = 0 ; S.x = x
    if S.rem != 0: error if S.cnt == nsym ; return 0
    error                                         # state is not 2^24 at the end of the last chunk
END_CHUNK:
    if S.cnt >= nsym: S.fin = 1 ; return 1        # the stream is finished
    S.kind = FLAGS ; S.x = 0 ; return 0           # next chunk starts from a fresh state, read as 4 body bytes
ZERO_FILL(x):  error if x == 0 or S.zc > 7 ; act = ZERO_FILL_SHIFT(x)
ZERO_FILL_SHIFT(x0): # shift up to 3 virtual zero bytes into the state; S.zc counts them (at most 8 per chunk)
    zc = S.zc ; x1 = (x0 << 8) mod 2^32 ; S.zc = zc + 1
    if x1 == 0 or x1 >= L24:
        if x1 == L24: S.pend = 0 ; S.x = L24 ; act = END_CHUNK
        else: act = LOOKUP(x1)
    elif zc + 1 == 8: S.pend = 0 ; S.x = x1 ; return 0
    else:
        x2' = (x0 << 16) mod 2^32 ; S.zc = zc + 2
        if x2' == 0 or x2' >= L24:
            if x2' == L24: S.pend = 0 ; S.x = L24 ; act = END_CHUNK
            else: act = LOOKUP(x2')
        elif zc + 2 == 8: S.pend = 0 ; S.x = x2' ; return 0
        else:
            x3 = (x0 << 24) mod 2^32 ; S.zc = zc + 3
            if x3 != L24: act = LOOKUP(x3)
            else: S.pend = 0 ; S.x = L24 ; act = END_CHUNK
```
(In `LOOKUP` the symbol is `slot2sym[x & 0xFFFF]` even when `x` is not a normalised state; that case only arises on corrupt
data and ends in an error at the next decoder step, because the looked-up symbol's `freq` would put the state out of range.)
The replay result is the byte vector `out`.

### 7.5 Final assembly

The record output is `out` followed by `V0` zero bytes. Its length must equal `clen`, and `crc32(output)` must equal `crc`
(otherwise error). Tag 6 never uses correction data: the result is correct by construction and the CRC is only a check.

## 8. Errors

Any rule above that fails makes the decode fail: return false with a short message. Output already written stays written
(tests only check that the call fails). Allocation failure and thread-creation failure are clean failures, never crashes. All
reads of the input stay inside it; all sizes are checked with overflow-safe arithmetic. All threads must stop cleanly on failure
(no hangs, no leaks), and the error reported is the first one in stream order.

## 9. Performance notes

Tag 4 (libdeflate level 12) dominates for plain data. Tag 6 costs one table lookup per symbol (about 69 million lookups for
342 sample records); build the `slot2sym` tables once per `(g, m)` and share them read-only between workers (they are
constants). A single record is processed by one worker (the replay is sequential).

## 10. Libraries

- **libdeflate** (system, 1.19 or newer): `libdeflate_alloc_compressor(12)`, `libdeflate_zlib_compress`,
  `libdeflate_zlib_compress_bound`, `libdeflate_free_compressor`; `<libdeflate.h>`, link `-ldeflate`.
- **zlib** (system): `crc32`; link `-lz`.
- Nothing else. The tables come from `docs/specs/ttpf_tables.json` (embed them in the source as constant arrays).

## 11. Interface

```cpp
namespace arcthaw {
// Reads the stream with `read` (fills up to n bytes, returns the count; fewer than n only at end of input), writes the
// restored data with `write` (returns false on failure). `threads` = 0 means one per hardware thread (at most 32).
bool ttpf_decode(const std::function<size_t(void*, size_t)>& read,
                 const std::function<bool(const void*, size_t)>& write,
                 std::string* err, unsigned threads = 0);
}
```

Files to create: `src/codecs/ttpf.h`, `src/codecs/ttpf.cpp`, `tests/ttpf_test.cpp` (a runner like `tests/rpf_test.cpp`: argument 1 =
cases directory, optional argument 2 = name filter; runs every case with 1 thread and with 4 threads, requiring identical
results; prints PASS/FAIL, a summary `N passed, M failed`, and peak RSS; exits non-zero on any failure; sets an address-space
limit of 8 GiB at start). Do not edit other files. The runner must compile with
`g++ -std=c++17 -O2 tests/ttpf_test.cpp src/codecs/ttpf.cpp -ldeflate -lz -lpthread`.

## 12. Test vectors

- `NAME.in` with `NAME.out`: decode must succeed and the output must equal `NAME.out`.
- `err-*.in` and `unsup-*.in`: decode must **fail**.

Cases cover: the empty stream (header and terminator), literal and zero-run records, plain regions, texture records of every mode seen in real data
(many real records, smallest to largest), mixed streams of thousands of records, crafted texture records exercising rarely
used features (dropped bytes `E` up to 8, a non-zero `V0`, modes 4 and 6, chunks with no symbols), and failures: truncation at
each structural point, bad checksums, bad sizes, unknown tags, wrong `A` or `B`, corrupted texture payloads.

## 13. Things this spec does not decide (report them)

If you meet a case the text above does not settle, stop and list it in your report instead of guessing.
