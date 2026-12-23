# Spec: `delta` stage (decode direction only)

Status: written by the spec author from the public FreeArc `delta` filter (Bulat Ziganshin's "binary tables preprocessor"). This document describes behaviour only.
An implementer must be able to write a conforming decoder from this text and the test vectors alone, without reading any upstream source.

## Purpose

`delta` is a reversible filter. The encoder finds tables of fixed-size binary records, reorders the columns and replaces some columns with differences between successive rows. The decoder undoes both steps. All other bytes pass through unchanged.

## Interface

- Input: the encoded byte stream. Output: the restored byte stream. Streaming is allowed, but each block below must be fully read before it is processed.
- No parameters affect decoding. (The encoder has a block size and an "extended tables" switch; neither is needed by the decoder, because everything is carried in the stream.)

## Stream layout

The stream is a sequence of blocks with no header, no trailer and no padding. All integers are **unsigned 32-bit little endian**.

```
block := DataSize  TableSize  Skip[TableSize/4]  Type[TableSize/4]  Rows[TableSize/4]  Data[DataSize]
```

- `DataSize` (u32): number of bytes in `Data`.
- `TableSize` (u32): size in **bytes** of each of the three descriptor arrays. The number of tables in the block is `T = TableSize / 4`. `TableSize` must be a multiple of 4.
- `Skip`, `Type`, `Rows`: three consecutive arrays of `T` u32 values each (all of `Skip`, then all of `Type`, then all of `Rows`; not interleaved).
- `Data`: `DataSize` bytes.

End of stream: reaching end of input exactly at the start of a block (before reading `DataSize`) is the normal end. End of input anywhere else, including a partial `DataSize`, is an error (truncated stream).

An empty input is a valid stream producing empty output. A block with `DataSize = 0` and `TableSize = 0` is valid and produces no output.

## Processing one block

Keep a cursor `pos` into `Data`, starting at 0. For each table `i` in `0 .. T-1`, in order:

1. `pos += Skip[i]`. Those skipped bytes are left as they are.
2. Decode `Type[i]` into the element width `N` and a flag per column:
   - `N` = the index of the highest set bit of `Type[i]` (so `Type = 1` gives `N = 0`, and `Type = 0` is treated the same way, as `N = 0`; `Type = 0b1xxxx` with the top bit at position 4 gives `N = 4`).
   - For each column `c` in `0 .. N-1`: `immutable[c]` = bit `c` of `Type[i]`; `diffed[c]` = not `immutable[c]`.
   - The encoder never produces `N > 30`; reject larger values as corrupt. `N = 0` means an empty table: do nothing (but still apply `Skip`).
3. The table occupies `N * Rows[i]` bytes starting at `pos`. It must lie entirely inside `Data` (`pos <= DataSize` and `N * Rows[i] <= DataSize - pos`, also when `Rows[i] = 0`, for `N > 0`); otherwise the stream is corrupt. For `N = 0` no bounds check is made at that table, but a later table or the end of the block still sees the advanced `pos`.
4. **Un-reorder** the table (below), then **un-diff** it (below). The order matters: un-reorder first.
5. `pos += N * Rows[i]`.

After all tables, the whole of `Data` (restored tables plus all untouched bytes before, between and after them) is output, in order.

Use 64-bit arithmetic for `N * Rows[i]` and for offsets.

### Un-reorder

Let `K` = the number of columns with `immutable = true`.

- If `K = 0` or `K = N`, do nothing.
- Otherwise the encoder stored the table in column-group order: first all bytes of the immutable columns for all rows, then all bytes of the mutable columns for all rows. In each group, bytes appear row by row, and within a row in increasing column order.
  - So the stored table is `[ imm group: Rows * K bytes ][ mut group: Rows * (N-K) bytes ]`.
  - Rebuild row-major order: for each row `r` from 0, for each column `c` from 0 to N-1: if column `c` is immutable, take the next unread byte of the immutable group, otherwise take the next unread byte of the mutable group. Write these in order into the table area.

### Un-diff

For each row `r` from 1 to `Rows-1` (row 0 is left as it is), in increasing order, process the row's columns `c` from 0 to N-1 in increasing order with a running `carry` that starts at 0 for each row:

- If column `c` is diffed: `sum = row[r][c] + row[r-1][c] + carry` (using the already restored previous row); the stored byte becomes `sum mod 256`; `carry = sum div 256` (0 or 1).
- Otherwise (immutable column): leave the byte alone and set `carry = 0`.

So carries propagate only between adjacent diffed columns of the same row, from lower to higher column index (little-endian multi-byte values). A row uses the **restored** previous row, so rows must be processed in increasing order.

## Errors

Treat these as a failed decode (non-zero status). A block is read and processed as a unit, so output is only guaranteed for the blocks before the failing one:
- truncated input (see above),
- `TableSize` not a multiple of 4,
- `N > 30`,
- a table extending beyond `Data`,
- `DataSize` or `TableSize` above the implementation's cap (1 GiB is suggested).

Do not read beyond buffers; do not trust any length without bounds checking. A block may be large (the encoder default block size is 8 MiB of data, but streams in the wild may use bigger blocks), so allocate per block from `DataSize` with a sane upper limit of your choice (for example 1 GiB) and fail cleanly above it.

## Test vectors

See `work/vec-delta/` (not stored in the repo). Each case has `NAME.in` (encoded) and `NAME.out` (expected decoded output), plus `MANIFEST.sha256`. Cases:
- `empty`, `one-block-no-tables` (pass-through),
- hand-built tables covering: all columns diffed, all immutable, mixed, carry propagation across bytes, skip bytes before and between tables, several tables per block, several blocks, `N = 1`, `N = 30`, `Rows = 0`, `Rows = 1`,
- error cases (`err-*.in`, no `.out`): truncated stream, bad `TableSize`, table beyond data,
- real data cases from the repack archives (`real-*.in/.out`), produced by running the genuine decoder.

A conforming decoder must reproduce `.out` byte for byte for every non-error case and report failure for every `err-*` case.
