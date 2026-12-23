# bink_data - constant tables of `docs/specs/bink.md`

All files describe *constants of the format* or *test-vector facts* (no code, no addresses of any program). The spec text is
normative; these files hold the data that would be error-prone to retype. Every table is also defined (or derived by formula) in
the spec. JSON files: keys starting with `_` are comments.

## `tables.json`

| key | content (spec section) |
|---|---|
| `ac_symbol_codes_hi` | 14 entries of the AC symbol code table used when `(state & 0xFFFF0000) != 0` (9.9). Each entry: `index`, `meaning`, `len` (bits), `code` (written with `put(len, code)`, least significant bit first), `packed = (code << 4) \| len` |
| `ac_symbol_codes_lo` | the same layout for the table used when `(state & 0xFFFF0000) == 0` |
| `ac_value_small_codes` | `codes = [0, 0, 1, 3]`: `put(a, codes[a])` for an AC magnitude `a < 4` (9.9) |
| `mv_component_codes` | 15 entries for the motion vector component `v = -7 .. 7` (index `v + 7`): `len`, `code`, `packed = (code << 8) \| len` (9.10) |
| `chroma_pattern_map` | 16 values indexed by `chroma_state & 15` (9.8) |
| `slice_count_by_header_flags_low2` | `[2, 3, 4, 8]` indexed by `header_flags & 3` (only 4 and 8 are supported) (section 6) |
| `initial_block_type_list` | `[2, 3, 1, 0]`, the writer's block-type list at the start of every row (9.4) |
| `model` | `cells = 0x2A24930` (decimal 44,190,000), `bytes = 0x5449260` (88,380,000), `initial_probability = 0x8000` |

AC symbol table index convention (both tables): index 0 = the seven-non-zero-coefficients marker, index `1 + s` = "skip `s` zeros then a value" for `s = 0 .. 10`,
index 12 = skip of more than 10 zeros (followed by `put(6, run)`), index 13 = end of block. The code of an entry is the `code` field, its length `len`.

## `model_layout.json`

Byte offsets (hex strings, parse with base 16) into the flat probability table of spec 7.1; the cell index is `offset / 2`. Contains: `table_bytes`, `table_cells`; the bases of
the block-type decisions (`0`), frame flags (`0x2000`), the embedded number coder of the slice offsets (`0x2080`), the row and column flag arrays (`first_decision`, `data_base`);
the quantiser-delta tables (`intra_base = 0`, `inter_base = 0x29000` plus the sub-offsets `zero`, `sign`, `class_tree`, `mantissa`); the six plane-group sets
(`plane_group_sets`: `intra_luma`, `intra_chroma`, `intra_alpha`, `inter_luma`, `inter_chroma`, `inter_alpha`) with the eleven sub-table offsets common to every set
(`plane_group_sub_offsets`); the prelude decision bases derived from the sets (`plane_group_prelude`: luma-like `D1 = S - 0x20200`, `D2 = S - 0x20400`; chroma
`b1 base = S - 0x20000`, `f cell = S - 0x20400`); the chroma-present flag of inter macroblocks; the motion tables (`split_flag_base`, `x_base`, `y_base` with the component
sub-offsets). The logical tables **overlap** in the flat table (spec 7.1): always use the flat table, never one array per logical table.

## `observed_extents.json` (informative)

For every logical table of the model: the smallest and largest byte offset any decision reached over the 93 real vectors, and the number of decisions. It documents how
far each table's index formula actually ranges (and where tables alias). Nothing in the decoder depends on it.

## `vectors_manifest.json`

- `real_streams`: for each of the 93 vectors `sNNN`: input/output size, sha256 of both, the decoded header fields (revision, width, height, frame count, header flags, audio
  tracks), the byte length of the header part of the output (`header_block_out_bytes`) and its sha256.
- `other_cases`: the `err-*` (must fail) and `robust-*` (only terminate) cases with size and sha256.
- `debug_checkpoints.streams`: for `s028`, `s058`, `s059`: `frame_end_offsets` (output offset after each frame) and `frame_sha256` (sha256 of each frame), to find the first
  wrong frame while debugging.
