# Reference files

Small `.aura` files, the inputs they were written from and what a read of them gives, one case per format feature. A new implementation of the format (a reader, a writer, or both) must reproduce them exactly; `python/tests/test_reference.py` and `tests/reference.rs` hold this implementation to them. Everything here is synthetic, made by `tools/make_reference.py` from fixed seeds; this file is written by it too.

Format version 11: 36 cases, 3 files that must be refused, 210 of 212 format items covered (table below).

## Folder

| Path | What it is |
| :--- | :--- |
| `manifest.json` | Every case: what it covers, the write call and its options, the tables and their buffers, the SHA-256 of every file, the format features its file holds. |
| `index.txt` | The same facts as lines of words, for a reader without a JSON parser (the Rust test). |
| `<case>/input.bin` | The input table's buffers (layout below). |
| `<case>/file.aura` | The file the writer makes from the input with the case's call. |
| `<case>/expected.bin` | Buffers of expected read results that are not the input itself (time windows, row lists). |
| `<case>/book.bin` | Order books: the replay arrays, the best bid and ask after every message, the book after the last message. |
| `<case>/plan.txt` | The saved plan the case is written with (docs/SPEC.md 5.5). |
| `<case>/notes.bin` | The 512 bytes of the notes area as written (3.1.1). |
| `refused/*.aura` | Files a reader must refuse, with the error class in the manifest. |

## Tables: JSON and raw buffers

A table in the manifest is `{"rows", "blob", "columns"}`; `blob` is a file of this folder and every buffer is `[offset, length]` in bytes into it. All numbers are little-endian. Per column:

| Field | Meaning |
| :--- | :--- |
| `name` | the column name |
| `type` | `{"type": t, ...}`: `t` is a logical type of docs/SPEC.md 1.5 in lower case (`int8`, `float32`, `timestamp`, `fixed_binary`, ...), with `unit` (`s`, `ms`, `us`, `ns`) and `tz` for timestamps, `unit` for `time32`, `time64` and `duration`, `width` (bytes), `precision` and `scale` for `decimal`, `fixed_width` for `fixed_binary`, and `hold` (`large`, `view`, `dict` with `index_type` and `ordered`; absent: plain) |
| `null_count` | rows that are null |
| `validity` | absent (`null`) when no row is null, else a bitmap of `ceil(rows / 8)` bytes, row `r` in bit `r % 8` of byte `r / 8`, 1 = valid, unused bits 0 |
| `values` | fixed-width types: `rows * width` bytes in the type's own width (`bool`: a bitmap like `validity`, 1 = true; `float16`/`float32`/`float64`: the IEEE bits; `decimal`: `width` bytes of two's complement; `fixed_binary`, `uuid`: the bytes); text (`string`, `binary`): the bytes of all rows back to back; `null`: no buffer |
| `offsets` | text only: `rows + 1` offsets of `offset_width` bytes (8 for `hold: large`, else 4) into `values` |

Canonical form: a null row has zero bytes in `values` (an empty string for text), so the buffers say nothing a reader is free to choose. A column held as a dictionary or a view is given as its plain values; the hold only goes into the file's column description. A read is reduced to this form before it is compared.

Example: column `i32` of case `types_integers` is `{"name": "i32", "type": {"type": "int32"}, "null_count": 5, "values": [128, 160], "validity": [288, 5], "offsets": null, "offset_width": null}`: 40 rows; its values start `3e 2f 1c 65 00 00 00 00 d2 2c dd 5c` (int32 1696345918, 0, 1557998802, ...), its validity bitmap is `bd ff f7 ff 7e` (rows 1, 6, 19, 32, 39 are null, their values 0).

## A case

`manifest.json` holds `cases` and `refused`. A case has `name`, `covers` (docs/SPEC.md sections), `why`, `call` (`write` or `write_book`), `python_options` (the keyword arguments of `aura.write_bytes` / `aura.write_book`; `plan` names `plan.txt`), `core_options` (the same call as the core's `AuraWriteOptions`: `flags`, `block_rows`, `profile`, `description`, `meta`, `relations` with `kind`, `code`, `column`, `ref_a`, `ref_b` and side `values`, `plan`), `rows`, `columns`, `blocks`, `input` (a table), `expected` (`"input"`: a full read gives the input table exactly, bit for bit; it does for every case, since the core's read gives every logical type back as written and in the caller's column order), `reads` (further reads: `window` with inclusive `start` and `end` in the time column's own values, `rows` with row numbers; each with its expected `table`), `book` (order books), `files` (bytes and SHA-256 of every file of the case) and `features` (what `tools/aura_walk.py` found in the file, with counts).

Checks for an implementation: (a) writing `input` with the case's call gives `file.aura` byte for byte; (b) reading `file.aura` (every column, the caller's order, no window) gives `expected`, and each of `reads` gives its table; (c) each file of `refused` is refused with its `error` at its `stage` (`open`, or `read` with checksum verification).

Order books (`book`): `best_after_each_message` holds `bid_px`, `bid_qty`, `ask_px`, `ask_qty` (int64, prices in ticks of the price column, quantities in ticks of the quantity column; an empty side is price `INT64_MIN` and quantity 0) after every message; `book_after_last_message` holds `side` (0 bid, 1 ask), `price` and `qty` of every resting level, each side best first; `replay_blocks` holds per block the replay arrays of docs/replay.md (`index`, `size`, `price`, `start`, `clear_group`, `clear_index`, and `value:<column>`, `value_start:<column>` for a book with several values per level) with their NumPy dtype, and `group_rows` the rows of every message. All three were checked against `python/tests/book_naive.py` (the slow, obviously correct book) when the files were made: the best prices after every message from the replay arrays applied as docs/replay.md says, the core's depth-1 view, and the book after the last message from its depth-64 view.

## Cases

| Case | Rows | Blocks | Bytes | What it reaches |
| :--- | ---: | ---: | ---: | :--- |
| `types_integers` | 40 | 1 | 4307 | every integer width, signed and unsigned, their extreme values and nulls |
| `types_floats` | 64 | 1 | 4768 | float16 bits, float32 at a decimal scale and as bit patterns, float64 at a decimal scale with exceptions (-0.0, inf, NaN, a value off the grid) and as raw bits |
| `types_decimals` | 24 | 1 | 3257 | decimals of 4, 8, 16 and 32 bytes; 128-bit values beyond int64 as exceptions |
| `decimal_places` | 128 | 4 | 14037 | Format 1.3 (version 14): decimals of 18 and 30 places stored at the places each block needs (2, 5, 0 and 3), rests (a value off its grid, the largest and smallest value of 38 digits), nulls, and a PRODUCT of two such columns |
| `types_times` | 20 | 1 | 5402 | timestamps of every unit with and without a zone (the first one is the time column), dates, times of day and durations of every unit |
| `types_text` | 32 | 1 | 5427 | text and bytes in every holding (plain, large, view, dictionary), fixed binary of 5 and 16 bytes, UUIDs, the NULL type, booleans; few distinct values: dictionaries |
| `text_forms` | 64 | 1 | 17809 | text stored as numbers: integer, template and the four UUID spellings, each with rows that do not have the form (exceptions in the column's dictionary) and nulls |
| `predictors_stated` | 96 | 1 | 18241 | stated relations (5.5): every predictor of 5.1 but LADDER, STATE and FLOAT_EXPR (own case) on columns it fits, with a non-zero reference shift (us from ms) |
| `float_expressions` | 64 | 1 | 10416 | FLOAT_EXPR with each of the twelve expressions of 5.1 (one column computed by each), on raw doubles and on float32 bit patterns |
| `follow_forms` | 64 | 4 | 3771 | FOLLOW in its four block forms (steps in a block of three values, changes, gaps, flags), written from a saved plan that names the forms |
| `contexts` | 256 | 1 | 24509 | every context mode of 5.2 on a lane long enough to be coded with its classes (DEPTH8 on a parent column: one class), from a saved plan |
| `omit_when_zero` | 48 | 3 | 3235 | OMIT_WHEN_ZERO with SHIFT_M1 (omit flag 1), a block with a present 0 (flag 0) and a block that breaks the rule (flag 2, dense); DIFF under omit |
| `lanes` | 512 | 1 | 84105 | one RAW column per lane mode and coder of section 6, written from a saved plan so that the predictor does not hide the shape |
| `lanes_wide_alphabet` | 2048 | 1 | 52824 | a lane of more than 256 symbols (escape classes of every bit length, sign and mantissa: the 32-way coder at table log 11 or less, or the static coder) and one that would need more escape classes than there are with every decimal exponent, with nulls *Large:* more than 512 escape classes need more than 512 rows. |
| `lanes_small_blocks` | 34 | 3 | 2388 | blocks of 16, 16 and 2 rows: a GRID lane with no items (L_EMPTY), seeds of a two-row block, and a last block of one null and one 64-bit value (L_RAW64 with special codes) |
| `dictionary_chunks` | 65537 | 2 | 594431 | 65,537 distinct entries: a dictionary of two chunks (8.3 starts a chunk after 65,536 entries) *Large:* a second dictionary chunk needs more than 65,536 distinct entries. |
| `book_flat` | 128 | 4 | 14805 | a flat book of level updates: text side stated, time, price, quantity and snapshot flag found, a message column, a further level column (a second STATE value), snapshot messages, several blocks with starting books |
| `book_empty_messages` | 80 | 5 | 5949 | Format 1.1 (version 12): book_flags AURA_BOOK_EMPTY_ROWS, messages without level rows that read back as rows with a null side, price and quantity; an empty snapshot empties the book |
| `book_gaps` | 102 | 3 | 5776 | Format 1.1 (version 12): the gap role (10) on a message column, the hidden unknown flag (role 11) and the clear flag set on every message after a gap |
| `dictionary_lz` | 3000 | 1 | 442458 | Format 1.1 (version 12): a dictionary whose chunk takes byte mode 2, LZ sequences with repeat offsets reaching back over earlier entries |
| `book_no_time_no_snapshot` | 91 | 1 | 5949 | a book stated to have no time column and no snapshot flag (book_flags), a boolean side found by its name; without a time every row of a side run is one message |
| `book_wide_fold_nulls` | 24 | 1 | 8230 | a wide snapshot table folded into a book (fold=True): level 0 always present (missing none), deeper levels missing as nulls (missing null); hidden price, quantity and clear flag columns |
| `book_wide_fold_nan` | 24 | 1 | 6267 | a wide snapshot table whose missing levels are the canonical NaN (missing nan) |
| `book_wide_fold_full` | 8 | 1 | 3758 | a wide snapshot table with every level on every row (missing none) |
| `book_from_plan` | 70 | 2 | 8940 | a book written with a plain write call and the saved plan of another book: the plan carries the roles and the integer side values, states a second STATE column (orders: two values per level in the replay arrays) and a level field |
| `windows_and_rows` | 80 | 5 | 3555 | five blocks of 16 rows: a time-window read (inclusive, in the column's unit) and a read by row numbers (repeated and out of order); the expected rows of both are stored |
| `time_float64` | 48 | 3 | 2444 | a float64 time column (stored raw, order F64): negative and positive times in one block |
| `time_float32` | 48 | 3 | 2186 | a float32 time column (order F32: float bit patterns), signs mixed |
| `time_float16` | 48 | 3 | 1717 | a float16 time column (order F16) |
| `time_uint64` | 48 | 3 | 2769 | a uint64 time column (order UINT64): values with and without the top bit in one block |
| `notes_and_metadata` | 12 | 1 | 1582 | the notes area with a description and a time line (its 512 bytes stored as notes.bin), metadata entries (prefix flag 0x02), a time column found by its name |
| `saved_plan` | 300 | 1 | 11117 | a table written with the saved plan of another table of the same columns: nothing is discovered |
| `profile_small` | 200 | 1 | 4396 | the small profile: the plan text is not stored (L = 0) |
| `profile_fast` | 200 | 1 | 2590 | the fast profile (no copy symbols) |
| `no_discovery` | 50 | 1 | 2946 | discover=False: every column plain in the caller's order (raw float bits, dictionary text), the time column still chosen |
| `key_stats` | 140 | 4 | 8105 | Format 1.2 (v13) per-block key statistics on dictionary string, signed int64 and uint64 columns (exact set, >32 range, nulls, all-null block) |
| `refused/old_version.aura` | | | 990 | refused with `AURA_ERR_VERSION` at open: the version byte says 9 (10.0: refused) |
| `refused/bad_checksum.aura` | | | 990 | refused with `AURA_ERR_CRC` at read: one bit of block 0 flipped: its block_crc32 fails |
| `refused/truncated.aura` | | | 983 | refused with `AURA_ERR_CORRUPT` at open: the last 7 bytes cut off (3.10: truncated) |

## Coverage

210 of 212 items covered. "Contains" is what `tools/aura_walk.py` found in each file's bytes (it walks a file by docs/SPEC.md alone, to the coder byte of every lane, and checks that every section is consumed exactly), or for the last rows the reads the manifest holds.

| Section | Item | Cases |
| :--- | :--- | :--- |
| 1.1 | kind int64 | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 31 more |
| 1.1 | kind float64 | `types_floats`, `predictors_stated`, `float_expressions`, `lanes` and 12 more |
| 1.1 | kind bool | `types_text`, `predictors_stated`, `book_flat`, `book_empty_messages` and 5 more |
| 1.1 | kind bytes16 | `types_text`, `text_forms`, `lanes` |
| 1.1 | kind str | `types_text`, `dictionary_chunks`, `dictionary_lz`, `book_from_plan` and 3 more |
| 1.1 | float64 at a decimal scale | `types_floats`, `predictors_stated`, `book_flat`, `book_empty_messages` and 8 more |
| 1.1 | float64 raw bits (scale 255) | `types_floats`, `float_expressions`, `lanes`, `time_float64` and 1 more |
| 1.1 | int64 at a decimal scale | `types_decimals`, `decimal_places` |
| 1.3 | time column order INT64 | `types_times`, `book_flat`, `book_empty_messages`, `book_gaps` and 9 more |
| 1.3 | time column order F64 | `time_float64` |
| 1.3 | time column order F32 | `time_float32` |
| 1.3 | time column order UINT64 | `time_uint64` |
| 1.3 | time column order F16 | `time_float16` |
| 1.5, 3.3 | logical type null | `types_text` |
| 1.5, 3.3 | logical type bool | `types_text`, `predictors_stated`, `book_flat`, `book_empty_messages` and 5 more |
| 1.5, 3.3 | logical type int8 | `types_integers`, `predictors_stated` |
| 1.5, 3.3 | logical type int16 | `types_integers` |
| 1.5, 3.3 | logical type int32 | `types_integers` |
| 1.5, 3.3 | logical type int64 | `types_integers`, `types_text`, `predictors_stated`, `follow_forms` and 22 more |
| 1.5, 3.3 | logical type uint8 | `types_integers` |
| 1.5, 3.3 | logical type uint16 | `types_integers` |
| 1.5, 3.3 | logical type uint32 | `types_integers`, `lanes` |
| 1.5, 3.3 | logical type uint64 | `types_integers`, `time_uint64`, `key_stats` |
| 1.5, 3.3 | logical type float16 | `types_floats`, `time_float16` |
| 1.5, 3.3 | logical type float32 | `types_floats`, `float_expressions`, `lanes`, `time_float32` |
| 1.5, 3.3 | logical type float64 | `types_floats`, `predictors_stated`, `float_expressions`, `lanes` and 12 more |
| 1.5, 3.3 | logical type decimal | `types_decimals`, `decimal_places` |
| 1.5, 3.3 | logical type timestamp | `types_times`, `book_flat`, `book_empty_messages`, `book_gaps` and 4 more |
| 1.5, 3.3 | logical type date32 | `types_times` |
| 1.5, 3.3 | logical type date64 | `types_times` |
| 1.5, 3.3 | logical type time32 | `types_times` |
| 1.5, 3.3 | logical type time64 | `types_times` |
| 1.5, 3.3 | logical type duration | `types_times` |
| 1.5, 3.3 | logical type string | `types_text`, `text_forms`, `dictionary_lz`, `book_from_plan` and 3 more |
| 1.5, 3.3 | logical type binary | `types_text`, `text_forms`, `dictionary_chunks` |
| 1.5, 3.3 | logical type fixed_binary | `types_text`, `text_forms` |
| 1.5, 3.3 | logical type uuid | `types_text`, `lanes` |
| 3.3 | timestamp unit s | `types_times`, `no_discovery` |
| 3.3 | timestamp unit ms | `types_times`, `book_flat`, `book_empty_messages`, `book_gaps` and 1 more |
| 3.3 | timestamp unit us | `types_times`, `saved_plan` |
| 3.3 | timestamp unit ns | `types_times`, `key_stats` |
| 3.3 | timestamp zone | `types_times` |
| 3.3 | time32 unit s | `types_times` |
| 3.3 | time32 unit ms | `types_times` |
| 3.3 | time64 unit us | `types_times` |
| 3.3 | time64 unit ns | `types_times` |
| 3.3 | duration unit s | `types_times` |
| 3.3 | duration unit ms | `types_times` |
| 3.3 | duration unit us | `types_times` |
| 3.3 | duration unit ns | `types_times` |
| 3.3 | decimal of 4 bytes | `types_decimals` |
| 3.3 | decimal of 8 bytes | `types_decimals` |
| 3.3 | decimal of 16 bytes | `types_decimals`, `decimal_places` |
| 3.3 | decimal of 32 bytes | `types_decimals`, `decimal_places` |
| 3.3 | hold large | `types_text` |
| 3.3 | hold view | `types_text` |
| 3.3 | hold dict | `types_text` |
| 1.6 | text form integer | `text_forms` |
| 1.6 | text form template | `text_forms` |
| 1.6 | text form uuid | `text_forms` |
| 1.6 | UUID spelling lower | `text_forms` |
| 1.6 | UUID spelling upper | `text_forms` |
| 1.6 | UUID spelling hex_lower | `text_forms` |
| 1.6 | UUID spelling hex_upper | `text_forms` |
| 3.1 | prefix flag 0x01 (child axis) | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 3.1 | prefix flag 0x02 (metadata) | `notes_and_metadata` |
| 3.1.1 | notes area | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 32 more |
| 3.1.1 | notes line time | `types_times`, `book_flat`, `book_empty_messages`, `book_gaps` and 13 more |
| 3.1.1 | notes line book | `book_flat`, `book_gaps`, `book_no_time_no_snapshot`, `book_from_plan` |
| 3.1.2 | plan text | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 31 more |
| 3.1.2 | plan text empty (L = 0, small profile) | `profile_small` |
| 3.2 | profile fast | `profile_fast` |
| 3.2 | profile default | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 30 more |
| 3.2 | profile small | `profile_small` |
| 3.2 | metadata entries | `notes_and_metadata` |
| 3.2, 7.9 | book_flags no snapshot | `book_no_time_no_snapshot` |
| 3.2, 7.9 | book_flags no time | `book_no_time_no_snapshot` |
| 3.7 | several blocks | `decimal_places`, `follow_forms`, `omit_when_zero`, `lanes_small_blocks` and 11 more |
| 4.4 | null lane | `types_integers`, `types_floats`, `decimal_places`, `types_times` and 8 more |
| 4.4 | nulls in-band (special code 1) | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 12 more |
| 4.5 | omit flags byte 0 | `omit_when_zero` |
| 4.5 | omit flags byte 1 | `omit_when_zero`, `book_flat` |
| 4.5 | omit flags byte 2 | `omit_when_zero` |
| 4.6 | exception section (m = 0) | `types_floats`, `types_decimals`, `decimal_places`, `text_forms` and 2 more |
| 4.6 | exceptions of a FLOAT64 column | `types_floats` |
| 4.6 | exceptions of an INT64 column (high words) | `types_decimals` |
| 4.6 | exceptions of a text form (dictionary ids) | `text_forms` |
| 4.7 | places of a decimal column | `decimal_places` |
| 4.7 | places that differ between blocks | `decimal_places` |
| 4.7 | exceptions of a places column | `decimal_places` |
| 4.3, 5.1 | FOLLOW block form 0 | `follow_forms` |
| 4.3, 5.1 | FOLLOW block form 1 | `follow_forms`, `book_flat`, `book_empty_messages`, `book_from_plan` |
| 4.3, 5.1 | FOLLOW block form 2 | `predictors_stated`, `follow_forms`, `book_flat`, `book_empty_messages` and 2 more |
| 4.3, 5.1 | FOLLOW block form 3 | `follow_forms` |
| 4.3, 5.1 | reference shift 0 | `types_integers`, `types_floats`, `decimal_places`, `types_times` and 4 more |
| 4.3, 5.1 | reference shift not 0 | `types_times`, `predictors_stated` |
| 4.3, 5.1 | FLOAT_EXPR expression 0 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 1 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 2 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 3 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 4 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 5 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 6 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 7 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 8 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 9 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 10 | `float_expressions` |
| 4.3, 5.1 | FLOAT_EXPR expression 11 | `float_expressions` |
| 5.1 | pred_op 0 RAW | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 27 more |
| 5.1 | pred_op 1 STEP | `types_integers`, `types_floats`, `decimal_places`, `types_times` and 17 more |
| 5.1 | pred_op 2 GRID | `types_integers`, `types_floats`, `types_decimals`, `types_times` and 6 more |
| 5.1 | pred_op 3 SIGNED_STEP | `predictors_stated` |
| 5.1 | pred_op 4 FLIP | `types_text`, `predictors_stated`, `book_gaps` |
| 5.1 | pred_op 5 DIFF | `types_times`, `types_text`, `predictors_stated`, `omit_when_zero` and 1 more |
| 5.1 | pred_op 6 DIFF_PREV | `types_integers`, `types_floats`, `types_times`, `predictors_stated` |
| 5.1 | pred_op 7 CLAMP_HI | `predictors_stated` |
| 5.1 | pred_op 8 CLAMP_LO | `predictors_stated` |
| 5.1 | pred_op 9 PRODUCT | `decimal_places`, `predictors_stated` |
| 5.1 | pred_op 10 LADDER | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 5.1 | pred_op 11 STATE | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 5.1 | pred_op 12 KEY_STEP | `predictors_stated` |
| 5.1 | pred_op 13 KEY_STATE | `predictors_stated` |
| 5.1 | pred_op 14 DELTA_DIFF | `predictors_stated` |
| 5.1 | pred_op 15 FLOAT_EXPR | `float_expressions` |
| 5.1 | pred_op 16 FOLLOW | `predictors_stated`, `follow_forms`, `book_flat`, `book_empty_messages` and 2 more |
| 5.2 | ctx_mode 0 NONE | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 31 more |
| 5.2 | ctx_mode 1 ZERO2 | `contexts` |
| 5.2 | ctx_mode 2 DT6 | `types_integers`, `contexts` |
| 5.2 | ctx_mode 3 DT_FLIP4 | `contexts` |
| 5.2 | ctx_mode 4 SIGN3 | `contexts` |
| 5.2 | ctx_mode 5 DEPTH8 | `contexts`, `book_flat`, `book_empty_messages`, `book_gaps` and 5 more |
| 5.2 | ctx_mode 6 PRICE_PATH5 | `types_times`, `contexts` |
| 5.2, 6.6 | ZERO2 classes in a coded lane | `contexts` |
| 5.2, 6.6 | DT6 classes in a coded lane | `types_integers`, `contexts` |
| 5.2, 6.6 | DT_FLIP4 classes in a coded lane | `contexts` |
| 5.2, 6.6 | SIGN3 classes in a coded lane | `contexts` |
| 5.2, 6.6 | DEPTH8 classes in a coded lane | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 5.2, 6.6 | PRICE_PATH5 classes in a coded lane | `types_times`, `contexts` |
| 5.3 | column flag unsigned | `types_integers`, `types_floats`, `float_expressions`, `lanes` and 2 more |
| 5.3 | column flag nullable | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 15 more |
| 5.3 | column flag omit_when_zero | `omit_when_zero`, `book_flat` |
| 5.3 | column flag shift_m1 | `omit_when_zero`, `book_flat` |
| 5.3 | column flag snap_clear | `book_flat`, `book_empty_messages`, `book_gaps`, `book_wide_fold_nulls` and 3 more |
| 5.3 | column flag exceptions | `types_floats`, `types_decimals`, `decimal_places`, `text_forms` and 2 more |
| 5.3 | column flag f32 | `types_floats`, `float_expressions`, `lanes`, `time_float32` |
| 5.3 | column flag key_stats | `key_stats` |
| 3.7 | block key stats (set) | `key_stats` |
| 3.7 | block key stats (range) | `key_stats` |
| 3.7 | block key stats (nulls) | `key_stats` |
| 3.7 | block key stats (all null) | `key_stats` |
| 6.1 | lane mode L_EMPTY | `follow_forms`, `lanes_small_blocks`, `book_flat`, `book_empty_messages` and 1 more |
| 6.1 | lane mode L_CONST | `decimal_places`, `types_times`, `types_text`, `text_forms` and 20 more |
| 6.1 | lane mode L_SPARSE | `contexts`, `lanes`, `dictionary_chunks` |
| 6.1 | lane mode L_RAW64 | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 9 more |
| 6.1 | lane mode L_CDE | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 31 more |
| 6.1 | lane mode L_RLE | `types_floats`, `text_forms`, `predictors_stated`, `lanes` and 2 more |
| 6.1 | lane mode L_SPLIT | `float_expressions`, `lanes` |
| 6.2 | L_SPARSE with contexts (nc > 1) | `contexts` |
| 6.5 | L_BYTES16 raw | `text_forms` |
| 6.5 | L_BYTES16 masked | `types_text`, `lanes` |
| 6.9 | L_SPLIT B = 23 | `lanes` |
| 6.9 | L_SPLIT B = 52 | `float_expressions`, `lanes` |
| 6.10 | L_RAW64 with special codes | `lanes_small_blocks` |
| 6.3 | CDE flag CF_UNSIGNED | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 29 more |
| 6.3 | CDE flag CF_SENTINEL | `types_integers`, `types_floats`, `types_decimals`, `types_times` and 13 more |
| 6.3 | CDE flag CF_DECIMAL | `types_integers`, `types_floats`, `decimal_places`, `types_times` and 17 more |
| 6.3 | CDE flag CF_SUB2 | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 31 more |
| 6.3 | CDE flag CF_COPY | `lanes` |
| 6.3 | CDE common divisor g > 1 | `decimal_places`, `types_text`, `book_flat`, `book_empty_messages` and 8 more |
| 6.3 | CDE escape with a decimal exponent | `types_floats`, `types_times`, `types_text`, `text_forms` and 12 more |
| 6.4 | coder CODER_SHUF32 | `predictors_stated`, `lanes`, `dictionary_lz`, `saved_plan` and 1 more |
| 6.4 | coder CODER_IL32 | `types_floats`, `predictors_stated`, `contexts`, `lanes` and 10 more |
| 6.4 | coder CODER_STATIC | `types_integers`, `types_floats`, `types_decimals`, `decimal_places` and 26 more |
| 6.4 | coder single symbol | `lanes`, `notes_and_metadata` |
| 6.4 | CODER_SHUF32 cold stream CODER_IL32 | `lanes`, `dictionary_lz` |
| 6.4 | CODER_SHUF32 cold stream CODER_STATIC | `predictors_stated`, `lanes`, `dictionary_lz`, `saved_plan` and 1 more |
| 6.4 | CODER_SHUF32 cold stream single symbol | **not covered** |
| 6.6 | CODER_IL32 with contexts | `contexts`, `book_no_time_no_snapshot`, `book_wide_fold_nulls`, `book_wide_fold_nan` |
| 6.6 | CODER_IL32 over more than 256 symbols | `lanes_wide_alphabet` |
| 7.1 | book type 1 (key_mode) | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 7.1 | two groups | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 7.4 | starting book not empty | `book_flat`, `book_empty_messages`, `book_gaps`, `book_from_plan` |
| 7.4 | level_width 16 | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 7.4 | level_width 32 | **not covered** |
| 7.5 | level_mode 2 | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 3 more |
| 7.5 | level_mode 3 | `book_wide_fold_nulls` |
| 7.6 | several STATE columns | `book_from_plan` |
| 3.3, 7.9 | role price | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 3.3, 7.9 | role quantity | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 4 more |
| 3.3, 7.9 | role snapshot flag | `book_flat`, `book_empty_messages`, `book_gaps`, `book_from_plan` |
| 3.3, 7.9 | role message column | `book_flat`, `book_empty_messages` |
| 3.3, 7.9 | role level field | `book_from_plan` |
| 3.3, 7.9 | role clear flag | `book_flat`, `book_empty_messages`, `book_gaps`, `book_wide_fold_nulls` and 3 more |
| 3.3, 7.9 | role time | `book_flat`, `book_empty_messages`, `book_gaps`, `book_wide_fold_nulls` and 3 more |
| 3.3, 7.9 | role bit hidden (0x80) | `book_flat`, `book_empty_messages`, `book_gaps`, `book_wide_fold_nulls` and 3 more |
| 3.3, 7.9 | role bit found (0x40) | `book_flat`, `book_wide_fold_nulls`, `book_wide_fold_nan`, `book_wide_fold_full` |
| 7.9 | derived column: side | `book_flat`, `book_empty_messages`, `book_gaps`, `book_no_time_no_snapshot` and 1 more |
| 7.9 | derived column: level value | `book_wide_fold_nulls`, `book_wide_fold_nan`, `book_wide_fold_full` |
| 7.9 | derived side or level found (0x40) | `book_no_time_no_snapshot`, `book_wide_fold_nulls`, `book_wide_fold_nan`, `book_wide_fold_full` |
| 7.9 | level value missing null | `book_wide_fold_nulls` |
| 7.9 | level value missing nan | `book_wide_fold_nan` |
| 7.9 | level value missing none | `book_wide_fold_full` |
| 8.2 | dictionary record | `types_text`, `text_forms`, `dictionary_chunks`, `dictionary_lz` and 4 more |
| 8.2 | empty dictionary record | `text_forms` |
| 8.3 | dictionary byte_mode 0 | `types_text`, `text_forms`, `dictionary_chunks`, `book_from_plan` and 2 more |
| 8.3 | dictionary byte_mode 1 | `dictionary_chunks`, `key_stats` |
| 8.3 | dictionary of several chunks | `dictionary_chunks` |
| 1.6, 3.6 | dictionary of text-form exceptions | `text_forms` |
| 11.3 | replay arrays of a book | `book_flat`, `book_no_time_no_snapshot`, `book_wide_fold_nulls`, `book_wide_fold_nan` and 2 more |
| 11.6 | time-window read | `windows_and_rows`, `time_float64`, `time_float32`, `time_float16` and 1 more |
| 11.5 | read by row numbers | `windows_and_rows` |
| 3.10, 10 | refused files | `refused/old_version.aura`, `refused/bad_checksum.aura`, `refused/truncated.aura` |

### Not covered

- CODER_SHUF32 cold stream single symbol (6.4): the reference writer never makes it: it uses CODER_SHUF32 only when S_tot > 16, with H = 15 (one context) or H = 3 (2..4 contexts), so S_tot - H is never 1 (6.4). A reader must still accept it.
- level_width 32 (7.4): needs more than 65,536 distinct prices in one block's level table, so more than 65,536 level rows (several MB of input); over the size limit of this folder.

## Regenerating

The files change when the format changes (bump `AURA_VERSION` and update `docs/SPEC.md` first) or when the writer makes other choices for the same input (a planner or coder change: no version bump). Then run `python3 tools/make_reference.py tests/reference` from the repository root and commit the folder. The output does not depend on the machine, the instruction set (`AURA_ISA`) or the number of threads.
