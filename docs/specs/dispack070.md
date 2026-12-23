# Spec: `dispack070` stage (decode direction only)

Status: written by the spec author from static analysis of the decoder inside the repack's `unarc.dll` (analysis output is not stored in the repo).
It describes behaviour only. An implementer must be able to write a conforming decoder from this text and the test vectors alone.

## Purpose

`dispack070` is a reversible filter for 32-bit x86 machine code. The encoder walks the code with a small instruction-length table, and splits each instruction into
its opcode bytes and its operands. The operands are put into separate sub-streams (so similar values sit together), and call/jump targets are turned from
relative into absolute addresses and coded through a move-to-front cache. The decoder re-assembles the original bytes. Data that is not code is passed through unchanged
in whole blocks.

All multi-byte numbers in the *framing* are **little endian**. The operand sub-streams hold numbers **big endian** (most significant byte first); the restored
machine code is little endian, as usual for x86.

## Stage framing

The stage input is a byte stream:

```
stream := BlockSize  item*
item   := raw | stored | packed
```

- `BlockSize` (u32 LE): the size of a *raw* block. Observed value: 0x4000. A decoder may reject values of 0 or above 1 GiB. A completely empty input is a valid empty stream (empty output); 1 to 3 bytes of input is truncated (error).
- Items follow until the input ends. End of input exactly at an item boundary (before the first tag byte) is the normal end. A partial tag (1 to 3 bytes) is an error.
- Each item starts with 4 bytes, `tag` (u32 LE):
  - **packed**: `tag = 0xC71B3AE2`. Then `OutSize` (u32 LE), `CompSize` (u32 LE), then `CompSize` bytes of packed data (layout below).
    A decoder should reject `OutSize` above a limit it chooses (suggested: 1 GiB) and `CompSize` above `OutSize + OutSize/4 + 0x400`. Observed `OutSize` values reach at least 288 KiB, and every real `CompSize` is below its `OutSize`.
    The output of the item is the `OutSize` bytes produced by the packed-block decoder below.
  - **stored**: `tag = 0xC71B3AE1`. Then `Len` (u32 LE) and `Len` bytes that are copied unchanged to the output.
  - Any other tag with `(tag XOR 0xC71B3AE1) < 16` (that is, `0xC71B3AE0..0xC71B3AEF` except the two above) is an error.
  - **raw**: any tag that is not in the range above. The item is a raw block of exactly `BlockSize` bytes **including these first 4 bytes** (so read `BlockSize - 4` more bytes, then copy
    all `BlockSize` bytes to the output). If fewer than `BlockSize` bytes remain at the end of input, the stream is truncated: error. (Real streams never end with a short raw block.)
    If `BlockSize < 4` a raw block cannot be formed: error.
- Zero-length items (`OutSize = 0`, `Len = 0`) are legal and produce nothing.

### Virtual address base

Each item is decoded with a virtual address `V` for its first output byte, used only by packed blocks.
- `V` starts at `0x40000000`.
- After every item, in 32-bit unsigned arithmetic: `V = V + (number of output bytes of that item)`; then if `V > 0xBFFFFFFF`, `V = V + 0x80000000` (wrap-around, so `V` stays inside `0x40000000 .. 0xBFFFFFFF`).
- This applies to raw and stored items too (they advance `V` by their length).

## Packed block layout

`CompSize` must be at least 76 (0x4C). The block is:

```
Sizes[19]  (u32 LE each)  then  stream 0, stream 1, ..., stream 18 laid out back to back
```

`Sizes[j]` is the length in bytes of sub-stream `j`. The sum of all 19 sizes plus 76 must equal `CompSize` exactly; otherwise the block is corrupt.

Reading `n` bytes from sub-stream `j` consumes them from the front of that sub-stream; if fewer than `n` remain, the block is corrupt.
Writing `n` bytes to the output beyond `OutSize` is corrupt. When the decode finishes, exactly `OutSize` bytes must have been produced (a decoder should treat any other count as corrupt).

Sub-stream roles (index: content):

| # | Content |
|---|---|
| 0 | the main stream: opcode bytes, ModRM bytes, prefix/escape follow-up bytes, literal escapes, and the control bytes `0xCE`. The decode loop runs while this stream has bytes left. |
| 1 | SIB bytes |
| 2 | address codes (see move-to-front cache) |
| 3..10 | 8-bit displacements, selected by the ModRM `rm` field: stream `3 + rm` |
| 11 (0x0B) | 8-bit relative branch operands |
| 12 (0x0C) | 8-bit immediates |
| 13 (0x0D) | 16-bit values (big endian) |
| 14 (0x0E) | 32-bit immediates (big endian) |
| 15 (0x0F) | 32-bit displacements, general (big endian) |
| 16 (0x10) | 32-bit displacements for the absolute `[disp32]` form, and one class of 32-bit operands (big endian) |
| 17 (0x11) | new absolute addresses for the cache (big endian) |
| 18 (0x12) | 32-bit operands of one other class, and non-call branch targets (absolute, big endian) |

## Decoder state (per packed block)

- Output position `p` (starts at 0) and the virtual address `V` of output byte 0 (from above).
- `fnstart` (boolean), initially **true**.
- A cache `A[0..255]` of u32, all zero at the start of each block.
- Cache operations:
  - `insert(v)`: shift `A[0..254]` up by one (`A[i+1] = A[i]`, i from 254 down to 0), then `A[0] = v`. The old `A[255]` is dropped.
  - `use(code)` for `code` in 1..255: let `v = A[code-1]`; shift `A[0..code-2]` up by one; set `A[0] = v`; the result is `v` (move to front).
  - `getaddr()`: read one byte `code` from sub-stream 2. If `code = 0`, read 4 bytes (big endian) from sub-stream 17 as `v`, call `insert(v)`, and the result is `v`. Otherwise the result is `use(code)`.
- `field_va(p)` = the virtual address of output position `p` = `V + p` (u32 arithmetic).

## The decode loop

Repeat while sub-stream 0 has unread bytes. Read one byte `op` from sub-stream 0, then:

1. **`op = 0xCE` (word run).** Read one more byte `n` from sub-stream 0 (it must exist). Then repeat `n + 1` times (1 to 256 times): `v = getaddr()`; write `v` as 4 bytes little endian to the output.
   No other state changes (`fnstart` is not touched). Go to the next iteration.
2. Otherwise, if `fnstart` is true and `op != 0xCC`: `insert(V + p)` (the virtual address of the first byte of this instruction), then `fnstart = false`.
3. **`op = 0xF1` (literal escape).** Read one byte `x` from sub-stream 0 and write it to the output as it is. Next iteration.
4. Otherwise this byte is the first byte of an instruction. Write `op` to the output. Let `opc = op`, `has66 = false`.
   - If `op = 0x66`: `has66 = true`; read one byte from sub-stream 0, write it to the output, and let `opc` be that byte.
   - If `opc` is `0xC2`, `0xC3` or `0xCC`: `fnstart = true`.
   - If `opc = 0x0F`: read one byte `b2` from sub-stream 0, write it to the output, and let `flags = T0F[b2]`. Otherwise `flags = T1[opc]`. (Tables below.)
   - If `flags = 0x0F` at this point, the stream is corrupt (invalid opcode) and the decode fails.
5. **Far-pointer segment word.** If `opc` is `0x9A`, `0xEA` or `0xC8`: read 2 bytes from sub-stream 13 (`b0` then `b1`) and write them to the output as `b1`, `b0` (big endian in the stream, little endian in the output).
6. **ModRM.** If `flags & 2`:
   - Read `m` from sub-stream 0 and write it to the output.
   - If `flags = 3` exactly: replace `flags` with `TA[ ((m >> 3) & 7) | ((opc & 1) << 3) | ((opc & 8) << 1) ]`. (`opc` is the opcode byte, which is `0x0F` for two-byte opcodes.)
   - `sib = 0`. If `m < 0xC0` and `(m & 7) = 4`: read `sib` from sub-stream 1 and write it to the output.
   - If `(m & 0xC0) = 0x40`: read one byte from sub-stream `3 + (m & 7)` and write it (8-bit displacement).
   - If `(m & 0xC0) = 0x80`, or `(m & 0xC7) = 5`, or (`m < 0x40` and `(sib & 7) = 5`): read 4 bytes (big endian) from sub-stream `0x10` if `(m & 0xC7) = 5`, else from sub-stream `0x0F`, and write them little endian (32-bit displacement).
7. **Operands.** Let `f = flags & 0x0C` (using the possibly replaced `flags`).
   - If `(flags & 3) = 1` (a "direct operand" class, no ModRM):
     - `f = 0x04`: read 4 bytes (big endian) from sub-stream 0x12, write them little endian.
     - `f = 0x00`: read 4 bytes (big endian) from sub-stream 0x10, write them little endian.
     - `f = 0x08`: read 1 byte from sub-stream 0x0B and write it.
     - `f = 0x0C`:
       - if `opc = 0xE8` (call): `target = getaddr()`;
       - otherwise: read 4 bytes (big endian) from sub-stream 0x12 as `target`.
       - Write `target - field_va(q) - 4` (u32 arithmetic, little endian) where `q` is the output position where these 4 bytes are written.
   - Otherwise (`(flags & 3) != 1`):
     - `f = 0x08`: read 2 bytes (big endian) from sub-stream 0x0D, write little endian.
     - `f = 0x04`: read 1 byte from sub-stream 0x0C and write it.
     - `f = 0x0C`: if `has66`, read 2 bytes (big endian) from sub-stream 0x0D and write little endian; otherwise read 4 bytes (big endian) from sub-stream 0x0E and write little endian.
     - `f = 0x00`: nothing.

Notes:
- The two-byte opcode path (`0F xx`) and the `0x66` prefix path both use only one extra opcode byte; no other prefixes exist (other prefix bytes are plain opcodes with `flags = 0` in `T1`, so they are written alone and the next byte starts a new "instruction").
- `fnstart` is set by `RET`-like opcodes (`C2`, `C3`) and by `CC`, and the next non-`CC` instruction after such a point inserts its own address into the cache.
- A `flags` value of 0x0F coming out of `TA` is legal (it means "ModRM, 32-bit immediate"); only a 0x0F **before** the ModRM step is an error.

## Tables

All entries are bytes in hex. `flags` bits: bit 1 (`0x02`) = has ModRM; bit 0 (`0x01`) with bit 1 clear = "direct operand" class; bits 2-3 select the operand kind (see above); the value `0x03` (ModRM, group opcode) selects through `TA`.

## Table T1 (primary opcode, 256 entries)

| base | +0 +1 +2 +3 +4 +5 +6 +7 +8 +9 +a +b +c +d +e +f |
|---|---|
| 00 | 02 02 02 02 04 0c 00 00 02 02 02 02 04 0c 00 00 |
| 10 | 02 02 02 02 04 0c 00 00 02 02 02 02 04 0c 00 00 |
| 20 | 02 02 02 02 04 0c 00 00 02 02 02 02 04 0c 00 00 |
| 30 | 02 02 02 02 04 0c 00 00 02 02 02 02 04 0c 00 00 |
| 40 | 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 |
| 50 | 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 00 |
| 60 | 00 00 02 02 00 00 00 00 0c 0e 04 06 00 00 00 00 |
| 70 | 09 09 09 09 09 09 09 09 09 09 09 09 09 09 09 09 |
| 80 | 06 0e 06 06 02 02 02 02 02 02 02 02 02 02 02 02 |
| 90 | 00 00 00 00 00 00 00 00 00 00 05 00 00 00 00 00 |
| a0 | 01 01 01 01 00 00 00 00 04 0c 00 00 00 00 00 00 |
| b0 | 04 04 04 04 04 04 04 04 0c 0c 0c 0c 0c 0c 0c 0c |
| c0 | 06 06 08 00 02 02 06 0e 04 00 08 00 00 04 0f 00 |
| d0 | 02 02 02 02 04 04 00 00 02 02 02 02 02 02 02 02 |
| e0 | 09 09 09 09 04 04 04 04 0d 0d 01 09 00 00 00 00 |
| f0 | 00 0f 00 00 00 00 03 03 00 00 00 00 00 00 03 03 |

## Table T0F (opcode byte after 0F, 256 entries)

| base | +0 +1 +2 +3 +4 +5 +6 +7 +8 +9 +a +b +c +d +e +f |
|---|---|
| 00 | 0f 0f 0f 0f 0f 0f 00 0f 00 00 0f 0f 0f 0f 0f 0f |
| 10 | 02 02 02 02 02 02 02 02 02 0f 0f 0f 0f 0f 0f 0f |
| 20 | 02 02 02 02 0f 0f 0f 0f 02 02 02 02 02 02 02 02 |
| 30 | 00 00 00 00 00 00 0f 00 0f 0f 0f 0f 0f 0f 0f 0f |
| 40 | 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 |
| 50 | 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 |
| 60 | 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 |
| 70 | 06 06 06 06 02 02 02 00 0f 0f 0f 0f 0f 0f 02 02 |
| 80 | 0d 0d 0d 0d 0d 0d 0d 0d 0d 0d 0d 0d 0d 0d 0d 0d |
| 90 | 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 |
| a0 | 00 00 00 02 06 02 02 02 0f 0f 0f 02 06 02 0f 02 |
| b0 | 02 02 02 02 02 02 02 02 0f 0f 0f 02 02 02 02 02 |
| c0 | 02 02 02 02 02 02 02 02 00 00 00 00 00 00 00 00 |
| d0 | 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 |
| e0 | 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 |
| f0 | 02 02 02 02 02 02 02 02 02 02 02 02 02 02 02 0f |

## Table TA (32 entries)

| base | +0 +1 +2 +3 +4 +5 +6 +7 +8 +9 +a +b +c +d +e +f |
|---|---|
| 00 | 06 0f 02 02 02 02 02 02 0e 0f 02 02 02 02 02 02 |
| 10 | 02 02 0f 0f 0f 0f 0f 0f 02 02 02 0f 02 0f 02 0f |

## Errors

Treat these as a failed decode (non-zero status); items before the failing one have been output:
- truncated input (partial tag, partial item),
- a bad magic tag in `0xC71B3AE0..0xC71B3AEF`,
- `OutSize`/`CompSize`/`Len`/`BlockSize` above the chosen limits,
- packed block: size mismatch, read beyond a sub-stream, write beyond `OutSize`, output shorter than `OutSize` at the end, invalid opcode (`flags = 0x0F`).

Bound-check everything; inputs are untrusted. Use u32 arithmetic for virtual addresses and 64-bit for buffer sizes.

## Test vectors

See `work/vec-dispack/cases/` (not stored in the repo). `real-arc06-prefix-N.in` is the first N items of the real stage input and `real-arc06-prefix-N.out` the matching expected output (a prefix of the real stage output); `real-arc06.in/.out` is the whole thing (11,436,594 bytes in, 11,604,229 out). `err-*.in` must fail.
Because `V` advances with each item, a prefix starts at the same address base as the full stream.
