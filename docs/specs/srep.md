# Spec: `srep` stage (decode direction only), stream format version 3

Status: written by the spec author from static analysis of the helper executable in the repack, **plus black-box experiments** (a model of the format was validated byte for byte against the real decoder on four large real streams and on 18 crafted ones; the real decoder was also probed with malformed streams). It describes behaviour only; an implementer must be able to write a conforming decoder from this text and the test vectors alone.

## Purpose

`srep` removes long-range repeats. The encoder finds a range of bytes that occurs twice; it stores the first occurrence once (as ordinary bytes) and records "the same bytes appear again later at distance X". The decoder reproduces the output block by block and copies the repeated ranges from the earlier occurrence. Because the second occurrence can be far ahead (hundreds of MB), a decoder must remember the source range until the output position reaches it.

## Stream layout

```
stream := FileHeader  Block*  [terminator]
```

All integers are **little endian**.

### FileHeader (16 bytes plus optional extra)

| Offset | Size | Field |
|---|---|---|
| 0 | u32 | magic `0x26351817` |
| 4 | u32 | `0x50455253` (the ASCII bytes "SREP") |
| 8 | u32 | `W8`: byte 0 = **format version** (must be 3); byte 1 = ignored (observed 1); byte 2 = `XLEN`, the number of extra header bytes that follow the 16-byte header (observed 0; skip them); byte 3 = `HX` (observed 0), used for the block header size below |
| 12 | u32 | `W12`: the "minimum match length" parameter. Observed 0 in every real stream. Added to every record length (see below). |

If the magic or signature is wrong the stream is not srep: error. Versions other than 3 are an error (this decoder supports version 3 only; the helper shipped with the repack also refuses 1, 2 and 4, and 5 and above are unknown).

### Blocks

Each block starts with a **block header** of `HB = ((HX + 0x10) & 0xFF) + 0x0C` bytes (28 for `HX = 0`). Only its first three u32 fields are used; the rest is ignored (observed 0):

| Offset | Field |
|---|---|
| 0 | `A`: number of literal bytes in this block |
| 4 | `B`: number of output bytes this block produces |
| 8 | `C`: size in bytes of the record area |
| 12.. | ignored |

Then come, in this order: **`C` bytes of records**, then **`A` bytes of literals**. The next block header follows immediately.

Limits (the real decoder rejects larger values): `B <= 8 MiB` (8388608). `A + C` and `A`, `C` individually must be below `0x1000411`. Real streams use `B = 8 MiB` for every block except possibly the last; shorter blocks (down to 1 byte) are legal.

**End of stream.** The stream ends at end of input exactly after a block's last literal byte, or at a block header with `A = 0` and `B = 0` (a terminator: anything after it is ignored). A header cut short by end of input, or a block whose records or literals are cut short, is an error (truncated).

### Records

The record area is a sequence of **16-byte records**; `C` must be a multiple of 16:

```
record := Gap (u32)   X (u64)   Len (u32)
```

Let `O` be the absolute output offset of this block's first byte (0 for the first block, then the sum of all earlier `B`). Process the records in order with a running value `cur`, initially `O`:

- `s = cur + Gap`; then set `cur = s`. (`s` never decreases, so records are sorted by source.)
- The source range is `[s, s + n)` where `n = W12 + Len`.
- The destination range is `[s + X, s + X + n)`.

Rules (each violation is an error):
- `n >= 1`, `X >= 1`.
- The source range lies entirely inside this block: `O <= s` and `s + n <= O + B`.
- The destination range lies entirely inside a single **later or same** block (it must not cross a block boundary), and the destination ranges of all records of the whole stream are pairwise disjoint.

A record means: "the bytes of the destination range are the same as the bytes of the source range". When `X < n` the ranges overlap and the copy is **sequential** (like `memmove` byte by byte, forward: destination byte `i` is read after it was written when `s + i` falls inside the destination), so `X = 1` produces a run of one repeated byte.

### Reconstructing a block

The `B` output bytes of a block are made of two kinds of bytes, in output order:
1. bytes inside a destination range (of any record, from this block or from earlier blocks): copied from the source;
2. every other byte: the next unused byte of this block's literal area, in order.

All literal bytes must be consumed exactly (`A` = number of bytes of kind 2 in the block), otherwise the stream is corrupt.

A copy reads its source from **final output**: the source bytes may themselves lie in an earlier destination range (chained copies), so a decoder must save the source bytes only after they have been finally produced (after the block that contains them has been completed, or as the copy proceeds for overlapping ranges).

### End conditions

After the last block, every destination range of every record must have been produced. If some destination lies beyond the end of the output, the decoder reports an error **after** having produced all output that precedes the end (the real decoder does exactly this: it writes everything it could, then exits with an error).

## Resource notes (informative)

- A decoder must not keep the whole output: real streams expand to many GB. It needs the current block, the literal and record areas, and a store of source bytes whose destinations are still in the future. How large that store gets depends on the stream: in the real data it stays small for most streams but reaches hundreds of MB in heavily deduplicated ones.
- Offsets and lengths use 64 bits: `X` can exceed 4 GiB.

## Test vectors

`work/vec-srep/cases/`. For `NAME.in`:
- `NAME.out` present, no `NAME.fail`: decode must succeed and equal `NAME.out`.
- `NAME.fail` and `NAME.out` present: decode must **fail**, and the output produced before failing must equal `NAME.out`.
- `err-*.in` only: decode must fail (no output is required).

Real streams are cut at block boundaries (for the success cases at boundaries where no destination is still pending); the real decoder's output on every case is the reference.
