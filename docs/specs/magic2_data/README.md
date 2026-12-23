# magic2_data - constant tables of `docs/specs/magic2.md`

All files describe *constants of the format* (no addresses, no code). Everything is little-endian. The spec text is
normative; these files are the data that would be tedious or error-prone to retype. Every table here is also
reproduced (or defined by formula) in the spec.

## `cost_table.u16le.bin`

16,384 bytes = 8192 little-endian `u16`: `COST[i]`, the cost estimate used by the adaptive expert choice of word types 0
and 2 (spec 8.1). `COST[0] = 65535`; for `i >= 1`, `COST[i] = round(4096 * (13 - log2(i)))` (the formula is informative
only: it needs a floating-point `log2`; **use the file**). First values: 65535, 53248, 49152, 46756, 45056, ...; the last
four: 3, 2, 1, 1. sha256 `a5bc5fc2640438f4dcd63a386f72bbac7460838090ebfd7bbbfdb4f38e68f5eb`.

## `tables.json`

Plain JSON. Keys starting with `_note` are comments. Op numbers used as JSON object keys are **decimal** strings
(`"12"` is op 0xC, `"15"` is op 0xF). Content:

| key | meaning (spec section) |
|---|---|
| `state_after_literal`, `state_after_new_match`, `state_after_rep_match`, `state_after_short_rep` | the four 16-entry state transition tables (7.1); `state_after_typed_word` = 15 |
| `period_mask_by_op` | period mask `M` of ops 0..7 and 0xC..0xF (4.3) |
| `class_row_by_op.rows` | the class of position `p` of a command is `rows[op][(p - cmd_start) & M]` (4.3); rows have `M+1` entries |
| `class_word_type.by_class` | class -> word type (classes not listed have no word type) (4.3) |
| `pitch_multiplier_by_op` | `k` of the pitch formula (4.3) |
| `rep_index_direct_kinds_4_to_9`, `rep_index_coded_symbols_0_to_15` | distance-list index of match kinds 4..9 and of the 16 symbols of kind 10 (7.5) |
| `number_coder_extra_bits`, `number_coder_base`, `number_coder_total` | 16 buckets of the number coder (7.6): extra bits, base values (prefix sums of `2^bits`), their sum |
| `distance_extra_bits`, `distance_base`, `distance_total` | 31 buckets of the distance coders (7.7) |
| `pixel_residual_extra_bits`, `pixel_residual_base`, `pixel_residual_total` | 16 buckets of the pixel residual symbol of types 5..8 (8.5) |
| `control_op_map_symbols_0_to_14`, `control_ops_that_carry_aux` | control block op alphabet (6.3) |
| `bc1_green_rank` | rank tables of the BC1 green palette (8.3) |
| `bc3_alpha_palette`, `bc3_alpha_rank` | multipliers and ranks of the BC3 alpha palette (8.6, 8.7) |
| `type_word_bytes` | word type -> size in bytes (4.3) |
| `cdf_update_parameter_sets.list` | the nine `[N, step c, shift S]` parameter sets of the adaptive CDFs (5.4) |
| `cdf_uniform_init` | text of the uniform initial CDF formula |

The CDF update rows are *not* stored: they are the closed form `R[sym][i] = c*i` (`i <= sym`) or `0x8000 + c*i - 1`
(`i > sym`) of spec 5.3.

## `model_images.json`

Describes the typed-word model arrays (set A: word types 0..4; set B: types 5..8). The **logical arrays** (names,
element kind, dimensions, index formula) are the normative layout; the fields `image_base` (hex byte offset) and
`index` describe where the same array lives in the original flat byte image, which an implementation *may*
reproduce but need not.

- `set_A_logical`: one entry per logical array: `name` (as in the spec, e.g. `t2.e0.cls0` = `T2.e0.cls0`), `element`
  (`C<N>` = adaptive N-symbol CDF initialised uniformly, `P14` = `u16` probability `0x2000`, `P15` = `0x4000`),
  `dims`, `image_base`, `index`. The element size in the image: `C4`: 16 bytes (8 lanes: the 5 entries, then 3 zero
  lanes), `C7`: 16 (8 lanes), `C8`: 18, `C9`: 32 (16 lanes: 10 entries, then 6 zero lanes), `C16`: 34, `C32`: 66,
  `P14`/`P15`: 2.
- `set_B_logical`: the four pixel word types and their channel counts and image bases; channel stride 0x22030; inside a
  channel block: `w1, w2, w3` (8 x `s16`, zero) at +8, +0x18, +0x28 and 4096 `C16` CDFs from +0x38 (spec 9.2).
- `images.set_A`, `images.set_B`: total size, sha256 and the region list (`kind`, `offset`, `count`, `unit_bytes`, `end`) from
  which the byte image is rebuilt exactly by concatenation (checked: rebuilding from the regions gives images with the
  stated sha256). Region kinds are explained in `region_kinds`. Set B contains regions that no supported command
  reads (kinds `C9`, `C8`, `W8000`); they are only there so the checksum can be reproduced.

To rebuild an image: for each region in order, write `count` copies of the unit given by its kind; the offset of every
region equals the end of the previous one.

## `vectors_manifest.json`

For each of the 34 real-data vectors (`work/vec-magic2/cases/NAME.in/.out`): sizes, sha256 of the expected output,
the set of ops present in the segment, the command count per op and the number of typed words decoded per word type.
Use it to see which vector exercises which path (spec 14).
