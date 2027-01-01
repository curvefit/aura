# Aura File Format Specification (Format 1.3, wire versions 11 to 14)

This document describes the bytes of an `.aura` file as written and read by the reference implementation
in `csrc/` (`AURA_VERSION 11`, `AURA_VERSION_11 12`, `AURA_VERSION_12 13`, `AURA_VERSION_MAX 14`, `AURA_FORMAT_STR "1.0"`,
`AURA_FORMAT_MAX_STR "1.3"` in `csrc/aura.h`; the code is in the modules under `csrc/core/`). It is meant to
be precise enough to write an independent reader. Names in `code` are the constant and function names used in
the C core, so each statement can be checked against the source.

**Compatibility guarantee:** Format 1.0 (wire version 11) is the first stable format. Every future Aura release
will remain able to read valid Format 1.0 to 1.3 files. Pre-1.0 files (wire versions 1 to 10) are refused.
Format 1.1 (wire version 12), Format 1.2 (13) and Format 1.3 (14) add features a file uses only when its data or
caller asks for them (section 10 lists them); a writer gives every file the lowest version byte that covers its
features (`11` for plain files, `12` for Format 1.1 features, `13` for 1.2, `14` for 1.3), so older readers read
every file that does not use newer features and refuse (`AURA_ERR_VERSION`) files that do instead of misreading them.

Sections 1 to 8 and 10 define the core format. Section 9 is empty: no binding stores metadata of its own (an
order book's roles are part of the column descriptions, 7.9).

---

## 1. Overview and data model

### 1.1 Columns and kinds

A file stores a table of up to 65,535 columns, numbered `0 .. num_columns - 1` in *stored order* (the order
the columns are decoded in). Column numbers are `u16`; `0xFFFF` (`AURA_NO_COLUMN`) means "no column" wherever
a column reference is stored. The reference implementation holds at most `AURA_MAX_COLUMNS` (1024) columns in
memory and refuses a file with more (`AURA_ERR_CORRUPT`). Every column carries the caller's *logical type*
and its *position* in the caller's table (3.3); the writer chooses the stored order and how each column is
stored (1.5). Each column has a physical kind:

| Code | Kind | Row value | Notes |
|---:|---|---|---|
| 0 | `AURA_KIND_INT64` | `int64` | Optional decimal scale `k`: the logical value is `v * 10^-k`. |
| 1 | `AURA_KIND_FLOAT64` | `int64` | Scale `0..18`: fixed-point ticks, value `= ticks / 10^k`. Scale `255`: the raw IEEE-754 bit pattern of a double, stored as `int64`. |
| 2 | `AURA_KIND_BOOL` | `0` or `1` | |
| 3 | `AURA_KIND_BYTES16` | 16 bytes | Fixed 16-byte value (for example a UUID). Not an integer; only `RAW` is allowed. |
| 4 | `AURA_KIND_STR` | `int32` id | Index into the column's string dictionary (section 8). Stored in lanes as an integer. |

Every kind except `BYTES16` is handled as a sequence of `int64` values by the predictors and lane coders.
All arithmetic on these values wraps modulo 2^64 (two's complement), as in `wadd` and `wdiff`.

When the container writer is given doubles for a scaled column, it converts each one with `f64_to_ticks`:
`ticks = llround(x * 10^scale)`, accepted only when `|x * 10^scale| <= 2^53`; NaN, infinity and larger
values are refused (`AURA_ERR_OVERFLOW`) unless the row is null. The reader returns `ticks / 10^scale` as
a correctly rounded division (the reference reader divides, or, in its SIMD variants and for
`|ticks| <= 2^51`, computes `q0 = ticks * RN(10^-scale)`, `r = ticks - q0 * 10^scale`,
`q = q0 + r * RN(10^-scale)` with fused multiply-adds, which gives the same quotient bit for bit; see
11.3). The typed writer (1.5) chooses the scale and keeps every value it does not hold exactly as an
exception (4.6), so nothing is rounded; a caller of the explicit-schema writer chooses it itself
(`aura_f64_decimal_scale` and `aura_f64_first_inexact` exist for that).

### 1.2 Two axes and groups

Every column lives on one of two axes:

- Axis 0, the *parent* axis: one row per message (a trade, a bar, an order-book message).
- Axis 1, the *child* axis: rows owned by parent rows. It exists only when `num_groups >= 1`.

Each parent row `m` owns `count[g][m] >= 0` child rows in each group `g = 0 .. num_groups - 1`
(`num_groups <= 8`). Child rows are ordered message by message and, inside a message, group by group:
all group-0 rows of message 0, then all group-1 rows of message 0, ..., then message 1, and so on. Inside a
group the rows keep the order the writer was given. Each group has a name and a direction (`-1`, `0`,
`+1`) used by the `LADDER` predictor.

### 1.3 The time column

The header names at most one *time column* (`ts_column`): a parent-axis column of kind `INT64` or `FLOAT64`
whose logical type is an integer, a float, a date or a timestamp.
The block directory stores the minimum and maximum of its stored values for every block, which lets a
reader select blocks by time range (inclusive overlap test; `aura_read` turns time bounds of every kind into
values of the column, 11.6).

Times compare in the column's *order*, which is not always the order of the stored `int64` values:

The order follows from the column's logical type and kind alone:

| Order | Time column | Stored values compare as |
|---|---|---|
| `INT64` | `INT64` kind (any other type), or `FLOAT64` with a decimal scale | the `int64` values (ticks) |
| `F64` | `FLOAT64` with `scale == 255` | the doubles of the bit patterns |
| `F32` | `INT64` with `F32` (logical type `FLOAT32`) | the floats of the bit patterns |
| `UINT64` | logical type `UINT64` | unsigned 64-bit integers |
| `F16` | logical type `FLOAT16` | the halves of the bit patterns |

In the float orders `+0.0` equals `-0.0` and a NaN time is in no range. A block whose stored values all
have the same sign bit (float orders) or the same top bit (`UINT64`) has its range in that order at the two
ends of the directory's `int64` range (swapped for negative floats). A block with both has only one end
there: the largest positive value (`F64`) or the most negative one (`F32`, `F16`); `UINT64` has neither.
For such a block a reader that needs the other end looks at the block's times
(`aura_read` does), or keeps the block.

### 1.4 Blocks

Rows are stored in blocks. A block holds a run of consecutive parent rows together with all of their
child rows. Every block decodes on its own: predictor state and the order book start fresh at each block, from
values stored in the block itself (an order book from the block's level table and starting book, 7.4).

The reference writer gathers rows into blocks so that block boundaries do not depend on how the input
was split into batches (`writer_emit`, `stage_append`, `writer_flush_stage`). A block is closed when it
holds `block_target` parent rows, or, in a schema with groups, when adding the next message would bring
the block's child rows above `max(4 * block_target, 262144)` (a block always takes at least one message), or
with the parent row that brings the text of its rows (the bytes of every row's strings, child rows too, as a reader
hands them out) to 64 MiB, so that reading a block is bounded whatever its values are (`block_text_cut`; a quarter of
`aura_set_text_memory`).
The last block holds what is left. A batch whose input representation differs from the staged rows
(`int64` input versus `double` input for any column) also closes the open block early. So every block has
`1 ..= block_target` parent rows, and blocks other than the last can be shorter than `block_target`.

---

### 1.5 Logical types and the typed writer

A binding describes each column by a name and a logical type (`AuraLogical`, `AuraType` `0 ..= 23`) and passes
Arrow-layout buffers (`AuraArrayIn`: values, a validity bitmap or a byte mask, offsets or dictionary indices)
to `aura_writer_open` / `aura_writer_write`. The core decides how every column is stored from the first
`block_rows` rows the writer receives, however the caller sliced them (the *plan sample*). When it discovers
the plan (no saved plan, discovery on, not a book) it holds more rows than that before it plans, 2^23 values
over its columns (64 MiB as int64, a memory bound) or one block if that is more, so the planner's second stage
(5.4) can price on a block past the first, but no more than up to the row that brings their strings to 256 MiB
(`aura_set_text_memory`); the representation below still comes from the first `block_rows`
of them. The plan is made once a row beyond the held rows arrives, otherwise at `aura_writer_finish`. So a
one-shot write and any streamed write of the same rows give the same bytes. `more` below is true when the
plan was made because rows beyond the sample arrived.

| Logical type | Input layout | Stored as |
|---|---|---|
| `NULL` (0) | none | `BOOL`, `NULLABLE`, every row null |
| `BOOL` (1) | Arrow bits, or bytes (`AURA_IN_BOOL_BYTES`) | `BOOL` |
| `INT8`..`INT64` (2..5) | own width | `INT64` |
| `UINT8`..`UINT32` (6..8) | own width | `INT64`, `UNSIGNED` |
| `UINT64` (9) | 8 bytes | `INT64`, the same bits |
| `FLOAT16` (10) | 2 bytes | `INT64` of the 16-bit pattern, `UNSIGNED` |
| `FLOAT32` (11) | 4 bytes | `FLOAT64` at a decimal scale (values on the float32 grid as the exact double `ticks / 10^s`), or `INT64` of the 32-bit pattern with `UNSIGNED` and `F32` |
| `FLOAT64` (12) | 8 bytes | `FLOAT64` at a decimal scale, or raw bits (`scale 255`) |
| `DECIMAL` (13) | `dec_width` bytes, two's complement little-endian (4, 8, 16, 32) | `INT64` at the decimal's scale, with `EXCEPTIONS` for values beyond int64; or `INT64` at each block's own places (Format 1.3, 4.7) |
| `TIMESTAMP` (14), `DATE32` (15), `DATE64` (16), `TIME32` (17), `TIME64` (18), `DURATION` (19) | int32 (`DATE32`, `TIME32`) or int64 | `INT64` |
| `STRING` (20), `BINARY` (21) | offsets (int32, or int64 with `AURA_IN_OFFSETS64`) and bytes, or int32 indices into a dictionary (`AURA_IN_DICT`) | `STR`, or a text form (1.6) |
| `FIXED_BINARY` (22) | `fixed_width` bytes | `BYTES16` when 16 bytes, else `STR` or a text form (1.6) |
| `UUID` (23) | 16 bytes | `BYTES16` |

The representation step, per column, on the plan sample:

- `NULLABLE` when the sample holds a null, or `more`; never for a column declared not null (Format 1.1, 3.3), whose
  nulls are refused (`AURA_ERR_TYPE`) in every batch.
- `FLOAT64`: the scale is `aura_f64_plan_scale` over the non-null, non-NaN rows (the decimal scale with the
  smallest estimated size when the few values off its grid are exceptions; 255 for raw bits). At a decimal
  scale the column has `EXCEPTIONS` when some sample value is off the grid, the sample holds a NaN, or
  `more`: NaN (any payload), `-0.0`, infinities and every value off the grid are kept bit for bit (4.6).
- `FLOAT32`: the smallest scale at which every non-null, non-NaN sample value is exact as a float32
  (`aura_f32_decimal_scale`); it is kept when the first sample rows (four times the planner's sample of 5.4: 16,384 for a table of a block
  or more), planned (5.4) and coded as one
  block of that column alone, take no more bytes that way than as 32-bit patterns (`price_column`), else the
  column stores the patterns. `EXCEPTIONS` as for `FLOAT64`. A NaN is widened to the double with the same
  payload bits.
- `DECIMAL`: `EXCEPTIONS` when a sample value is beyond int64, or `more` and the precision is above 18.
  A 32-byte value whose upper 16 bytes are not the sign of the lower ones is refused (`AURA_ERR_OVERFLOW`).
  A column with a value beyond int64 among the held rows, or with a type scale above 18, is a places column (4.7) when
  the places chosen on at most 4,096 rows of the sample (all, or four even runs), at most 18, are fewer than its
  type's; those places are its `scale`, and it has `EXCEPTIONS`. In any other column a value beyond int64 that comes
  after the held rows is an exception of 4.6. Places columns of one type scale then take the largest `scale` among
  them where their sampled values fit int64 at it, so the planner can compare their ticks.
- Then scales are harmonised: `FLOAT64` columns whose smallest exact scale on the sample is the same, but
  whose planned scales differ, all move to the smallest planned scale when at most 1 value in 16 of each
  misses that grid (those values are exceptions), else all go back to their exact scale.
- The time column: the one stated (`AURA_REL_TIME`); else none with `AURA_W_NO_TIME`; else the first
  `TIMESTAMP` column; else the first integer, `DATE32` or `DATE64` column whose name holds a time word (`ts`,
  `time`, `timestamp`, `datetime`, `date`, or a word ending in `time` or `timestamp`, words split at
  punctuation, digits and lower-to-upper case changes). A float time column is stored raw (its block range
  stays exact), never with exceptions; a decimal, text or time-of-day column is never the time column.
- Stored order: the time column; then booleans, text, 16-byte columns and integer columns with at most 8
  distinct values on a sample of 256 rows spread evenly over the plan sample; then the other number columns,
  ordered by how many others of their series they bound (two columns of one scale are one series when they
  are within 1/16 of each other on 3 of 4 sample rows where both are valid, and one is always `>=` or `<=`
  the other); raw floats and float bit patterns last. Ties go to the column whose own history costs less on
  the first 257 rows (the bits of each step in its stored units: ticks at its scale, for raw floats units of
  the last place; for other columns the rows that differ from the row before), then to the caller's order.
  The planner may then move a column behind another for a relation between the two (5.4).
- `STRING`, `BINARY` and `FIXED_BINARY` (stored as `STR`): a text form when the sample fits one (1.6).
- `AURA_REL_SCALE` states a float column's scale (`0..18`, values off it are exceptions; or 255, raw).
- Then the predictors and contexts are planned (5.4) on the converted sample.

Each later batch is converted to these lanes: a value under a null is replaced by zero (or id 0), text is
interned in row order (8.1), and a value the plan cannot hold is kept by the column's fallback.

**Parent rows with child rows.** `aura_writer_write_book_grouped` without `AURA_W_BOOK` writes a table with a child
axis that is no order book (`key_mode` `AURA_KEY_NONE`, no roles): one group named `items`, or the two groups `bids`
and `asks` (1.2), of direction 0: nothing says that their rows are in an order. Parent columns are represented as
above on the first rows, child columns on theirs (no text form); the time column is found among the parent columns;
columns keep the caller's order, and a child column's name never makes it a price or a quantity. The plan is made on
the first `max(block_rows, 65536)` rows of either axis.

### 1.6 Text stored as numbers (text forms)

A `STRING`, `BINARY` or `FIXED_BINARY` (not 16 bytes) column whose values are numbers spelled one way is
stored as those numbers, with a *text form* in its description (3.3). Three forms exist:

| Form | `text_form` | Stored as | A text has the form when |
|---|---:|---|---|
| integer | 1 | `INT64` | it is the canonical base-10 spelling of an `int64`: 1 to 20 bytes, an optional `-`, digits, no leading zero (except `0` itself), not `-0`, within `INT64_MIN ..= INT64_MAX` |
| template | 2 | `INT64` | it has the template's width, the template's bytes at every position that is not a digit position, and a digit `0`-`9` at every digit position; the value is the digits read as one decimal number (first position most significant) |
| UUID | 3 | `BYTES16` | it is 16 bytes spelled in the form's spelling: `0` lower-case and `1` upper-case 36 characters with `-` after hex digits 8, 12, 16 and 20, `2` lower-case and `3` upper-case 32 hex digits; digits only fit either case; the value is the 16 bytes the hex digits spell, first digit the high nibble of byte 0 |

Formatting back: an integer is its canonical spelling; a template is its bytes with the decimal digits of
the value written into the digit positions, the last position the least significant, by floor division (a
value of more digits keeps its low ones; a negative value, which only a damaged file holds, gives the digits
of floor division too); a UUID is its 16 bytes as hex in the form's spelling. The test above is exactly
"formats back to the same bytes", so every text of the form reads back byte for byte.

Every column with a text form has `EXCEPTIONS` (4.6): a row whose text does not have the form is an
exception whose text is an entry of the column's dictionary (8). Its lane value is the value of the last
row of the form before it (0 when there is none), so the lane stays smooth; that value is never read. A
reader hands out the dictionary entry for an exception row and the formatted value for every other non-null
row.

The typed writer chooses the form on the plan sample (1.5), from the non-null values alone, with no name or
source involved: none when the sample's distinct values are fewer than a quarter of its non-null rows (the
dictionary is then already compact); else the first of integer, UUID (the spelling that most values have,
the first on a tie), template whose misses are at most one value in 16 of the non-null rows. The template is
built from the sample: the most common width `w` (1 ..= 64; the smallest on a tie); a position is a digit
position when at least 15 in 16 of the values of width `w` hold a digit there; when there are more than 18
such positions, only those where at least two different digits occur; 1 ..= 18 digit positions, at least
one where two digits occur; every other position holds the byte most of the values of width `w` have there.
These bounds are planner rules (they decide only size, never what a value reads back as). Every later value
is tested with the form and becomes an exception when it does not have it, so a batch that breaks the layout
costs only its exceptions. The explicit-schema writer (`aura_writer_open_file` / `_buf`) refuses a column
with a text form (`AURA_ERR_SCHEMA`).

## 2. Primitive encodings

### 2.1 Fixed-width integers

All fixed-width integers (`u16`, `u32`, `u64`) are little-endian. `u8` is one byte. Where a byte holds a
signed value (group direction) it is two's complement.

### 2.2 Varints

- `uv`: unsigned LEB128. Seven value bits per byte, least significant group first, bit 7 set on every
  byte except the last. Writers emit the shortest form (`bw_uv`). The reference reader (`br_uv`) accepts
  up to 10 bytes and ignores bits above bit 63; more than 10 bytes is an error.
- `sv`: signed, as `uv` of the zigzag value: `zz(x) = (x << 1) ^ (x >> 63)` (arithmetic shift),
  inverse `unzz(u) = (u >> 1) ^ -(u & 1)`.

### 2.3 Bit streams

Where bits are packed (lane escape bits, `L_BYTES16` packed rows) the stream is little-endian and
least-significant-bit first: bit `j` of the stream is bit `j % 8` of byte `j / 8`. A value of `nb` bits
occupies the next `nb` stream bits, its least significant bit first. The stream is padded with zero bits
to a whole byte.

### 2.4 CRC-32

All checksums are CRC-32 as in zlib (`aura_crc32`): reflected polynomial `0xEDB88320` (normal form
`0x04C11DB7`), initial value `0xFFFFFFFF`, final XOR `0xFFFFFFFF`. The check value of the ASCII string
`123456789` is `0xCBF43926`. The file has these checksums:

| Checksum | Stored in | Covers |
|---|---|---|
| `header_crc32` | prefix bytes 12..15 | prefix bytes 0..11, then the `header_len` bytes at offset 528: the plan text and the header (not the notes area) |
| notes checksum | the last line of the notes area (3.1.1) | the first 496 bytes of the notes area |
| `block_crc32` | block directory entry | the block's `byte_len` bytes |
| `rec_crc32` | end of each dictionary record | the record from `count` through the end of `body` |
| `attach_crc32` | attachment directory entry (3.8) | the attachment's `stored_len` payload bytes |
| `footer_crc32` | trailer | `[dict_offset, file_len - 32)`: dictionary section, block directory, and optional attachment directory |

The reference reader checks `header_crc32` and `footer_crc32` at open, and each `block_crc32` when the
block is read, only when the caller asks for verification (`verify_crc`). It always checks a dictionary
record's `rec_crc32` when it decodes that record. The notes checksum is never a reason to refuse a file
(3.1.1).

---

## 3. Container layout

```text
offset 0                 prefix (16 bytes)
offset 16                notes area (512 bytes of text, 3.1.1)
offset 528               plan text, then the header (header_len bytes together, 3.1.2 and 3.2)
offset 528 + header_len  block 0, block 1, ..., block B-1
[optional]               attachment payloads (3.8): skipped by normal readers
dict_offset              dictionary section: one record per STR column, in column order
index_offset             block directory: one entry per block
attach_dir_offset        optional attachment directory (attach_dir_len bytes, 3.8; 0 when none)
file_len - 32            trailer (32 bytes)
```

The plan text and the header are written before the first block and never rewritten. Everything known only at
the end (the dictionaries and the block directory) follows the blocks and is written by `aura_writer_finish`,
which then fills the notes area. The smallest valid file is 560 bytes (`AURA_MIN_FILE`: prefix, notes area and
trailer).

A file under its final name is complete. The core's writer (every binding writes through it) writes a file on a
path as a hidden temporary file in the same folder, `.<name>.aura-tmp-<16 hex digits>`, and only
`aura_writer_finish` syncs it to the disk and renames it over the name in one step (POSIX `rename`), then syncs
the folder. A reader may therefore assume that a file it opens by its name was finished; a writer that was
abandoned or failed removed its temporary file, and one that was killed leaves its temporary file (a partial file
under the hidden name, never under the target's) and the target as it was. Files whose names start with `.` and
contain `.aura-tmp-` are such leftovers and are not Aura files.

### 3.1 Prefix (16 bytes)

| Offset | Field | Type | Meaning |
|---:|---|---|---|
| 0 | magic | 4 bytes | `"AURA"` |
| 4 | version | `u8` | `11` (`AURA_VERSION`, Format 1.0), `12` (`AURA_VERSION_11`, Format 1.1) when the file uses a Format 1.1 feature, `13` (`AURA_VERSION_12`, Format 1.2) when it uses a Format 1.2 feature, or `14` (`AURA_VERSION_MAX`, Format 1.3) when it uses a Format 1.3 feature (10) |
| 5 | flags | `u8` | `0x01` (`AURA_F_CHILD_AXIS`): `num_groups > 0`. `0x02` (`AURA_F_HAS_META`): at least one metadata entry. Other bits are 0; a reader refuses a file with any other bit set (`AURA_ERR_VERSION`), so a later feature can be marked here, and a reader older than a feature refuses files that use it instead of misreading them. |
| 6 | `num_columns` | `u16` | `1 ..= 65535` (the reference reader: `..= AURA_MAX_COLUMNS`) |
| 8 | `header_len` | `u32` | Length of the plan text and the header together (they start at offset 528, after the notes area) |
| 12 | `header_crc32` | `u32` | See 2.4 |

### 3.1.1 Notes area (512 bytes)

Bytes 16 to 527 (`AURA_NOTES_OFFSET`, `AURA_NOTES_BYTES`) are text for a person who meets the file without the
library, in a hex dump or with `head -c 600`: lines of UTF-8 of the form `key: value`, each ended by a line
feed, then spaces (`0x20`) up to byte 495 of the area, a line feed at byte 495, and the 16 bytes
`crc32: xxxxxxxx` plus a line feed, where `xxxxxxxx` is the CRC-32 (2.4) of the first 496 bytes of the area as
eight lower-case hex digits. The reference writer writes these lines, in this order, each only if it fits whole
(`description`, `time` and `plan` are cut at a character boundary and end in `...` when they do not):

```text
file: Aura columnar market data, format 1.0 (v11)
about: https://github.com/curvefit/aura
read: Python aura.read(path) (pip install aura-format), Rust crate aura, or shell: aura head FILE
description: <the writer's caller's text: one line, at most 160 bytes of UTF-8, no control characters; may be empty>
rows: <rows>                          (a book: "<messages> messages, <level rows> level rows (an order book)";
                                       child rows without a book: "<rows>, with <child rows> child rows")
columns: <stored and derived columns>
time: <smallest> .. <largest> (column <name>)    (only with a time column; ISO 8601 UTC for timestamps and dates)
book: <what the rows say about a book>     (only for a book that is not one of levels, when it fits whole: "no row
      removes a level (no quantity is 0)" without a snapshot flag, "the book ends crossed (best bid above best
      ask)" when the writer's book after the last block has its best bid above its best ask, or both)
plan: <columns per predictor, as "2 raw, 2 step, 1 diff"> (its text follows this block)
```

A file of version 12 has `file: Aura columnar market data, format 1.1 (v12)` as its first line, and a file of
version 13 has `file: Aura columnar market data, format 1.2 (v13)`; version 14 has `format 1.3 (v14)`.

The notes area is information only:

- No checksum of the file covers it except its own, so it can be rewritten in place (`aura_notes_edit`, which
  rebuilds the area from the file's own facts with a new description, keeping the `book` line of an area whose
  checksum holds, and writes exactly these 512 bytes) without
  touching the header, a block, the footer or their checksums.
- A reader must not use anything in it to decode: the row counts, the time range, the columns and the plan are
  in the header, the block directory and the blocks. The reference reader never parses it.
- A reader must not refuse a file because the area is damaged, whatever it holds, with or without checksum
  verification. `aura_file_notes` returns the 512 bytes and tells whether the checksum line holds
  (`AURA_ERR_CRC` with the bytes when it does not); `aura info` and `aura notes show` report the damage.

### 3.1.2 Plan text

At offset 528: a `uv` length `L`, then `L` bytes of UTF-8, the file's plan as text (5.5): what
`aura_plan_text` gives for the file's column descriptions, written so that a person reading the bytes after the
notes area sees how every column is stored. The reference writer stores it for the `fast` and `default`
profiles and stores `L = 0` for `small`. It is covered by `header_crc32`. It is information only: a reader skips
it (`L` must fit inside `header_len`), and `aura plan export` derives the text from the column descriptions of
3.3, never from these bytes, so the two cannot disagree in what a saved plan does.

### 3.2 Header

The header follows the plan text. Its fields, in order:

| Field | Type | Meaning |
|---|---|---|
| `block_target` | `uv` | Maximum parent rows per block, `1 ..= 2^24` (default 65536) |
| `num_groups` | `u8` | `0 ..= 8` |
| groups | | `num_groups` times: name (`uv` length `0 ..= 63`, then the bytes, none of them zero), direction (`u8`, read as `int8`) |
| `ts_column` | `u16` | Time column number, or `0xFFFF` for none |
| `key_mode` | `u8` | The book type (7.1): `AURA_KEY_NONE` = 0 (no book), `AURA_KEY_GROUP_PRICE` = 1 (L2 price-level book) |
| `profile` | `u8` | The encoder profile the file was written with: `0` fast, `1` default, `2` small. A reader does not need it (every lane states its coder); a saved plan carries it so that a table written with the plan gets the same bytes (5.5) |
| `meta_count` | `uv` | `0 ..= 32` |
| metadata | | `meta_count` times: key (`uv` length `0 ..= 4096`, then the bytes), value (`uv` length `0 ..= 2^26`, then the bytes) |
| columns | | `num_columns` column descriptors (3.3) |
| `num_derived` | `uv` | `0 ..= AURA_MAX_COLUMNS`: the derived columns of a book (7.9) |
| derived columns | | `num_derived` derived column descriptors (7.9) |
| `book_flags` | `u8` | only when `num_derived > 0`: bit `0x01` the caller stated the book has no snapshot flag, `0x02` no time column (information for `info`, 7.9); bit `0x04` (`AURA_BOOK_EMPTY_ROWS`, Format 1.1, only in a book of level updates): a message without levels is a row of the table (7.9); other bits `0` |

The header must be consumed exactly (`header_len` is the plan text's length field, the plan text and these
fields). Metadata keys and values are arbitrary bytes to the core. The
reference reader keeps a key as a NUL-terminated string, so a key should not contain a NUL byte. Keys are
not required to be unique. The header holds no string-dictionary data.

### 3.3 Column descriptor

| Field | Type | Meaning |
|---|---|---|
| `name` | `uv` length `1 ..= 63`, then the bytes | Column name; no zero byte (a reader refuses the file) |
| `position` | `uv` | The column's place in the caller's table, `0 .. num_columns - 1`; the positions are a permutation |
| `type` | `u8` | Logical type, `0 ..= 23` (1.5) |
| type parameters | | `TIMESTAMP`: unit `u8` (`0` s, `1` ms, `2` us, `3` ns), zone (`uv` length `0 ..= 63`, then UTF-8 bytes, no NUL). `TIME32`, `TIME64`, `DURATION`: unit `u8`. `DECIMAL`: width `u8` (bytes), precision `u8`; the decimal's scale is the `scale` field. Format 1.3: with bit `0x80` of the width byte (`AURA_DEC_PLACES`) the column is a places column (4.7) and the decimal's scale follows as a `u8`, greater than the `scale` field; `FIXED_BINARY`: width `uv`. Other types: none |
| `hold` | `u8` | How the caller's Arrow array held the column: `0` plain, `1` large (64-bit offsets), `2` view, `3` dictionary, then the index type `u8` (`INT8` .. `UINT64`) and `ordered` `u8`. Only for a reader that rebuilds the same Arrow container; the values do not depend on it. Format 1.1: bit `0x80` (`AURA_HOLD_NOT_NULL`, `AuraLogical.not_null`) the caller declared that the column holds no null (an Arrow field with `nullable=False`): the writer refuses a null in it and never makes it `NULLABLE`, and a reader gives the field back non-nullable; the holding is the other seven bits |
| `text_form` | `u8` | Text stored as numbers (1.6): `0` none; `1` integer; `2` template, then its width `u8` (`1 ..= 64`), the template's `width` bytes (`0x30` at every digit position), the number of digit positions `u8` (`1 ..= 18`) and the positions, one `u8` each, strictly increasing, each `< width`; `3` UUID, then the spelling `u8` (`0 ..= 3`) |
| `phys_kind` | `u8` | 1.1 |
| `axis` | `u8` | `0` parent, `1` child |
| `scale` | `u8` | `0 ..= 18`, or `255` for raw IEEE-754 bits. Of a places column (4.7): the places the writer planned with; every block states its own, so a reader of blocks does not use this field |
| `column_flags` | `u8` | 5.3 |
| `pred_op` | `u8` | Predictor, `0 ..= 16` (5.1) |
| `pred_param` | `u8` | Only for `FLOAT_EXPR` and `FOLLOW`: the form the writer planned, `0 ..= 11` for `FLOAT_EXPR` (the expression, 4.3) and `0 ..= 3` for `FOLLOW` (`0` steps, `1` changes, `2` gaps, `3` flags). Every block states the form it uses (4.3), so a reader of blocks does not use this field; a saved plan carries it (5.5) |
| `ref_a` | `u16` | Reference column A, or `0xFFFF` |
| `ref_b` | `u16` | Reference column B, or `0xFFFF` |
| `ctx_mode` | `u8` | Context mode, `0 ..= 6` (5.2) |
| `ctx_column` | `u16` | Context source column, or `0xFFFF` |
| `cond_column` | `u16` | Condition column for `OMIT_WHEN_ZERO`, or `0xFFFF` |
| `role` | `u8` | The column's book role (7.9): `0` none; `2` price, `3` quantity, `4` snapshot flag, `5` message column, `6` level field, `7` clear flag, `9` time; Format 1.1: `10` gap flag, `11` unknown flag (7.10); bit `0x80` (`AURA_ROLE_HIDDEN`): the column is the book's own, not a column of the caller's table; bit `0x40` (`AURA_ROLE_FOUND`): the writer found the role, nobody stated it (information only: no reader decision depends on it) |

`u16` fields are little-endian.

The `AuraColumn` struct also has `unit_domain`, a writer-side planning hint that is not stored.

### 3.4 Schema rules (`validate_schema`)

The writer checks these rules when it is opened (`writer_init_common`) and again before it writes the
header. The reader checks the same rules on the header it parsed and refuses the file
(`AURA_ERR_CORRUPT`) if one fails. Column `i` below is the column being checked. `REF_OK(r)` means: `r` is
not `0xFFFF`, column `r` is on the same axis as column `i`, and column `r` is not `BYTES16`.

1. `1 <= num_columns <= AURA_MAX_COLUMNS`, `num_groups <= 8`.
2. For every column: `phys_kind <= 4`; `axis <= 1`; `scale <= 18` or `scale == 255`; `pred_op <= 16` or
   `pred_op == 255` (AUTO); `ctx_mode <= 6` or `ctx_mode == 255` (AUTO); no flag bits other than `0x7F`; `F32` only on `INT64`.
3. `ref_a`, `ref_b`, `ctx_column` and `cond_column` are each `0xFFFF` or less than `i`. A column only refers to
   earlier columns, so columns can be decoded in index order.
4. `NULLABLE` is not allowed on a `LADDER` or `STATE` column.
5. A child column requires `num_groups >= 1`. (Groups without child columns are allowed.)
6. `key_mode <= 1`. The writer also requires `profile <= 2`. `1 <= block_target <= 2^24`.
7. At most one column has `SNAP_CLEAR`. That column is on the parent axis, has kind `BOOL` or `INT64`, and
   comes before the first child column.
8. `REF_OK(ref_a)` for `SIGNED_STEP`, `DIFF`, `DIFF_PREV`, `CLAMP_HI`, `CLAMP_LO`, `PRODUCT`, `STATE`,
   `KEY_STEP`, `KEY_STATE`, `DELTA_DIFF` and `FLOAT_EXPR`; `REF_OK(ref_b)` for `FLOAT_EXPR` when `ref_b` is
   set. A `FLOAT_EXPR` column is a `FLOAT64` with `scale == 255` or an `INT64` with `F32`.
   `REF_OK(ref_b)` for `CLAMP_HI`, `CLAMP_LO` and `PRODUCT`.
9. `LADDER` and `STATE` columns are on the child axis, and `num_groups >= 1`.
10. A `BYTES16` column has `pred_op` `RAW` (or AUTO before planning).
11. A `FLIP` column has kind `BOOL`.
12. If `ctx_mode` is not `NONE`, AUTO or `DEPTH8` and `ctx_column != 0xFFFF`, then `REF_OK(ctx_column)`.
13. If `ctx_mode` is `DT_FLIP4` and `ref_a != 0xFFFF`, then `REF_OK(ref_a)`. A `FOLLOW` column has `ref_b == 0xFFFF`
    and `ref_a == 0xFFFF` or `REF_OK(ref_a)`.
14. An `OMIT_WHEN_ZERO` column has `REF_OK(cond_column)`, `pred_op` `RAW` or `DIFF` (or AUTO before
    planning), and a kind other than `BYTES16`.
15. If there is a time column, it is a valid column index, on the parent axis, of kind `INT64` or `FLOAT64`,
    and its logical type is an integer, `FLOAT16`, `FLOAT32`, `FLOAT64`, `TIMESTAMP`, `DATE32` or `DATE64`.
16. At most one `LADDER` column and at most 8 `STATE` columns (`MAX_STATE_COLS`). The `LADDER` and `STATE`
    columns are contiguous: every column between the first and the last of them is itself `LADDER` or
    `STATE`. The book is replayed once, at the last of these columns (7.6), so a column in between could not
    read the values it would refer to. A schema with a `LADDER` column has `key_mode == AURA_KEY_GROUP_PRICE`,
    and every `STATE` column has `ref_a` = the `LADDER` column (7.1).
17. An `EXCEPTIONS` column has kind `FLOAT64` with `scale <= 18`, kind `INT64`, or kind `BYTES16` with the
    UUID text form; no `OMIT_WHEN_ZERO`, a
    `pred_op` other than `LADDER` and `STATE`, and it is not the time column. These all read the column's
    ticks, which do not carry the exceptions (4.6).

18. Logical types (`validate_logical`): the positions of the stored and the derived columns (7.9) together are a
    permutation of `0 .. num_columns + num_derived - 1`; `type <= 23`; the not-null bit (Format 1.1, 3.3) not on
    `NULL` and not on a `NULLABLE` column;
    `hold <= 3`, index type and `ordered` set only with `hold 3` (index type an integer type, `ordered <= 1`),
    `hold` 1 or 2 only on `STRING` and `BINARY`; a unit only on `TIMESTAMP` (`0..3`), `TIME32` (`0..1`), `TIME64`
    (`2..3`) and `DURATION` (`0..3`); a zone only on `TIMESTAMP`; decimal width 4, 8, 16 or 32, precision
    `1..76`, scale the column's `scale`, or for a places column (Format 1.3, 4.7), which has `EXCEPTIONS`, above it
    and `<= 76`, only on `DECIMAL`; fixed width `1..2^24`, only on `FIXED_BINARY`. The kind fits the
    type: `NULL` is `BOOL` and `NULLABLE`; `BOOL` is `BOOL`; `FLOAT32` is `FLOAT64` at `scale <= 18`, or `INT64`
    at scale 0 with `F32`; `FLOAT64` is `FLOAT64`; `DECIMAL` is `INT64`; `STRING` and `BINARY` are `STR`;
    `FIXED_BINARY` is `BYTES16` at width 16, else `STR`; `UUID` is `BYTES16`; every other type is `INT64` at
    scale 0. `F32` only on `FLOAT32`.
19. Text forms (1.6): `text_form <= 3`, and not `0` only on a `STRING`, `BINARY` or `FIXED_BINARY` column whose
    width is not 16, on the parent axis, with `EXCEPTIONS`, no flag but `EXCEPTIONS` and `NULLABLE`, scale 0,
    kind `INT64` (integer, template) or `BYTES16` (UUID) in place of the kind rule 18 gives; a template's
    width `1 ..= 64` (equal to the fixed width of a `FIXED_BINARY` column), `1 ..= 18` digit positions strictly
    increasing below the width, `0x30` in the template at each; a UUID spelling `<= 3`.
20. Roles (7.9): a column with a role (`role != 0`) is in a book with `key_mode == AURA_KEY_GROUP_PRICE` and
    `num_groups == 2`; role (without `0x80` and `0x40`) `2` only on the `LADDER` column, `3` only on a `STATE`
    column, `4` and `5` only on the parent axis, `6` only on the child axis, `7` only on the `SNAP_CLEAR` column,
    `9` only on the time column, `10` and `11` (Format 1.1) only on `BOOL` columns of the parent axis, `11` hidden
    and `10` not; no other role value (`0x40` alone is none); `0x80` only with roles `2`, `3`, `7` and `11`; a
    book with a role-`10` column has exactly one, exactly one role-`11` column and a `SNAP_CLEAR` column (7.10).
    `book_flags` has no bit but `0x01`, `0x02` and (Format 1.1) `0x04`, and is `0` without derived columns.
21. Derived columns (7.9): as given there.
22. Key statistics (Format 1.2, 3.7, 5.3): at most 8 (`AURA_MAX_KEY_COLS`) columns carry `AURA_COL_KEY_STATS` (`0x80`).
    Each such column is on the parent axis (`axis == 0`), has none of `OMIT_WHEN_ZERO`, `F32` or `EXCEPTIONS`, has
    `text_form == 0`, and is either an `INT64` column at `scale == 0` whose logical type is an integer (`INT8` ..
    `UINT64`), `TIMESTAMP`, `DATE32`, `DATE64`, `TIME32`, `TIME64` or `DURATION`, or a `STR` column (dictionary text,
    binary or non-16-byte fixed binary).

`aura_schema_add_column` (the explicit-schema writer) gives a column the plain type of its kind: `INT64`
(`DECIMAL` of width 8, precision 18 at a scale above 0), `FLOAT64`, `BOOL`, `FIXED_BINARY(16)`, `STRING`.

A written file never contains the AUTO value `255` (5.4). The reader refuses a header in which any
`pred_op` or `ctx_mode` is AUTO (`AURA_ERR_CORRUPT`).

`aura_writer_set_meta` applies the reader's metadata limits of 3.2 (key at most 4096 bytes, value at most
2^26 bytes, at most 32 entries) and returns `AURA_ERR_ARGS` beyond them.
`aura_writer_update_meta` replaces a value by one of the same length until the file is finished; the header, when it
is written already, is then written once more in its place, so the file is the one that had the value from the start.

### 3.5 Block framing

A block is the byte range `[offset, offset + byte_len)` given by its directory entry. Its content is
defined in section 4. There is no separator or length inside the file around a block; the directory is
the only index. The reference writer stores the blocks back to back, in order, from `528 + header_len` to
`dict_offset`; the reference reader only requires each block to lie inside that range.

### 3.6 Dictionary section

`[dict_offset, index_offset)` holds one dictionary record for each `STR` column and each column with a text
form (its exceptions, 1.6), in column order, and nothing else. It is empty when the schema has neither. The
record format is in section 8.

### 3.7 Block directory

`[index_offset, file_len - 32 - attach_dir_len)` holds `num_blocks` entries. Offsets and minimum timestamps are delta-coded
against the previous entry; both start from 0.

| Field | Type | Meaning |
|---|---|---|
| `offset_delta` | `uv` | `offset(b) - offset(b-1)`, with `offset(-1) = 0` |
| `byte_len` | `uv` | Block length in bytes |
| `parent_rows` | `uv` | Parent rows in the block, `<= block_target` |
| `child_rows` | `uv` | Child rows in the block; present only when `num_groups > 0` |
| `min_ts_delta` | `sv` | `min_ts(b) - min_ts(b-1)` (wrapping), with `min_ts(-1) = 0` |
| `ts_span` | `uv` | `max_ts(b) - min_ts(b)` (wrapping) |
| `block_crc32` | `u32` | CRC-32 of the block bytes |
| `key_stats` | per key column | Format 1.2: one record per column with `AURA_COL_KEY_STATS` (`0x80`), in stored column order (below) |

With a time column, `min_ts` and `max_ts` are the smallest and largest stored values of that column in the
block, compared as `int64` whatever the column's order (1.3), over the rows whose time is not null. A block
in which every time is null has `min_ts = INT64_MAX` and `max_ts = INT64_MIN`: a reader treats
`min_ts > max_ts` as a block without a time, which no time bound selects. (Older writers counted a null
row with its stored fill value, 4.4; their ranges can only be wider than the block's times, so a reader
still selects every block it should.) Without a time column both are 0, and a time window
refuses a time bound (`AURA_ERR_ARGS`). A row whose time is null is in no time range.

**Per-block key statistics (Format 1.2, version 13).** When one or more columns carry `AURA_COL_KEY_STATS`
(at most 8, 3.4 item 22), each directory entry is immediately followed by one record per such column in stored
column order. A column's domain is ordered as unsigned `uint64` when its logical type is `UINT64` or its physical
kind is `STR` (dictionary ids in `[0, count)`), and as signed `int64` otherwise (`INT8` .. `INT64`, `UINT8` ..
`UINT32`, `TIMESTAMP`, `DATE32`, `DATE64`, `TIME32`, `TIME64`, `DURATION`). Each record starts with a `u8` tag:

- bit 0 (`0x01`): `has_null` — the block holds at least one null in this column (valid only when `AURA_COL_NULLABLE`
  is set).
- bit 1 (`0x02`): `is_range` — `0` for an exact sorted set of distinct non-null values, `1` for an inclusive
  `[min, max]` range.
- bits 2..7 (`tag >> 2`): `count` — number of distinct non-null values in the set (`0 ..= 32`, `AURA_KEY_SET_MAX`)
  when `is_range == 0`; must be `0` when `is_range == 1`.

Payload after `tag` (values written as `uv` in unsigned order, `sv` in signed order):

- `is_range == 0` and `count == 0`: no payload bytes (an empty block, or a block where every row is null, in which
  case `has_null` must be `1` when `parent_rows > 0`).
- `is_range == 0` and `1 <= count <= 32`: `v[0]` (`uv` or `sv`), followed by `count - 1` strictly-increasing gaps
  `gap` (`uv`), where `v[j] = v[j - 1] + gap + 1` in the column's order without overflow (and `< count` of the
  column's dictionary for `STR`).
- `is_range == 1`: `min` (`uv` or `sv`), followed by `span` (`uv`), where `max = min + span` in the column's order
  without overflow (and `< count` of the column's dictionary for `STR`).

For an empty block (`parent_rows == 0`), `tag` must be `0`. The reference writer emits the exact set whenever a
block holds at most 32 distinct non-null values and switches to `[min, max]` above 32. Readers validate every rule
above at open (`AURA_ERR_CORRUPT`) and use these records to skip non-matching blocks under `where` predicates (11.7).

Parent and child row offsets of a block are the sums of `parent_rows` and `child_rows` of the blocks
before it.

### 3.8 Optional named attachments

A file may carry up to `AURA_MAX_ATTACHMENTS` (64) named optional payloads (for example `source.revert` recipes,
provenance, or secondary indexes) without changing how table data is read. Normal readers skip attachment
payloads completely, and unknown attachment codecs are accepted at open so future attachment formats never break
Format 1.0 readers. What a payload means is not part of this format: `docs/port-revert.md` has the layout of
`source.revert`, the two versions of its recipe for Parquet sources, and the content hashes `ACAN1` and `ACAN2`.

When `attach_dir_len == 0` in the trailer, the file has no attachments and zero bytes are added. When
`attach_dir_len > 0`, the attachment directory occupies `[file_len - 32 - attach_dir_len, file_len - 32)` (covered
by `footer_crc32`) and contains:

| Field | Type | Meaning |
|---|---|---|
| `num_attachments` | `uv` | `1 ..= 64` |
| entries | | `num_attachments` entries in non-overlapping payload offset order |

Each attachment directory entry has:

| Field | Type | Meaning |
|---|---|---|
| `name` | `uv` length `1 ..= 63`, then UTF-8 bytes | Unique within the file; no NUL byte |
| `codec` | `u8` | `0` (`AURA_ATTACH_RAW`): raw bytes (`stored_len == raw_len`). `1` (`AURA_ATTACH_RANS`): chunked Aura integer lanes (`uv chunk_raw_len` in `1 ..= 65536` followed by one section-6 integer lane of `chunk_raw_len` byte values `0 ..= 255`; empty payload has `stored_len == 0`). Other values are reserved for future codecs and skipped unless explicitly read. |
| `flags` | `u8` | Reserved (`0` for v1.0 writers; ignored by normal readers) |
| `offset` | `uv` | Absolute byte offset of payload; must satisfy `offset >= prev_end` (starting from the end of the last block, or `528 + header_len` when `num_blocks == 0`) and `offset + stored_len <= dict_offset` |
| `stored_len` | `uv` | Payload length on disk |
| `raw_len` | `uv` | Uncompressed payload length; for `AURA_ATTACH_RANS` with `raw_len > 0`, bounded by `DICT_SLACK + DICT_RATIO * stored_len` |
| `crc32` | `u32` | CRC-32 of the `stored_len` payload bytes at `[offset, offset + stored_len)`, checked lazily on read or `aura verify` |

The attachment directory must be consumed exactly.

### 3.9 Trailer (32 bytes)

| Offset in trailer | Field | Type | Meaning |
|---:|---|---|---|
| 0 | `index_offset` | `u64` | Absolute offset of the block directory |
| 8 | `dict_offset` | `u64` | Absolute offset of the dictionary section (start of the footer) |
| 16 | `num_blocks` | `u32` | Number of directory entries |
| 20 | `footer_crc32` | `u32` | See 2.4 |
| 24 | `attach_dir_len` | `u32` | Byte length of the optional attachment directory immediately preceding the trailer (`0` when no attachments) |
| 28 | magic | 4 bytes | `"AIX1"` |

### 3.10 Worked example

A file with one `INT64` column `v` (`STEP`, no metadata, no attachments, no time column, no description) and the rows 5, 6, 7 is
705 bytes: 16 of prefix, 512 of notes, 98 of plan text, 31 of header, 6 of block, 10 of directory, 32 of trailer.

```text
000  41 55 52 41 0b 00 01 00 81 00 00 00 ...           "AURA", version 11 (Format 1.0), flags 0, 1 column, header_len 129, header CRC
010  "file: Aura columnar market data, format 1.0 (v11)\n"      the notes area, 512 bytes of text:
042  "about: https://github.com/curvefit/aura\n"
06a  "read: Python aura.read(path) (pip install aura-format), Rust crate aura, or shell: aura head FILE\n"
0cc  "description: \n"
0da  "rows: 3\n"
0e2  "columns: 1\n"
0ed  "plan: 1 step (its text follows this block)\n"
118  20 20 ... 20                                      spaces up to byte 495 of the area
1ff  0a                                                a line feed
200  "crc32: ........\n"                               CRC-32 of the 496 bytes 0x010 .. 0x1ff
210  61                                                plan text length 97
211  "aura-plan version=11 block_rows=65536 profile=default time=-\n"
24e  "v: int64 kind=int64 pred=step pos=0\n"
272  80 80 04                                          block_target = 65536
275  00 ff ff 00 01 00                                 0 groups, ts_column none (u16), key_mode 0, profile 1, 0 metadata entries
27b  01 76 00 05 00 00                                 column "v": position 0, type INT64, hold plain, no text form
281  00 00 00 00 01 ff ff ff ff 00 ff ff ff ff 00      INT64, axis 0, scale 0, flags 0, STEP, refs none (u16 each),
                                                       no context, no context column, no condition column, role 0
290  00                                                0 derived columns
291  03 0a 03 01 00 02                                 block 0: 3 parent rows, seed sv(5),
                                                       lane of 3 bytes: L_CONST, special 0, sv(1)
297  91 05 06 03 00 00 59 6f 9f 80                     directory: offset 657, len 6, 3 rows, min_ts 0, span 0
                                                       (no time column), block CRC
2a1  97 02 00 00 00 00 00 00 97 02 00 00 00 00 00 00   trailer: index_offset 663, dict_offset 663
2b1  01 00 00 00 34 04 1c 9e 00 00 00 00 41 49 58 31   1 block, footer CRC, attach_dir_len 0, "AIX1"
```

`header_len` 129 counts the plan text's length byte, its 97 bytes and the 31 header bytes; the header CRC covers
bytes 0x000 .. 0x00b and 0x210 .. 0x290.

### 3.11 Opening a file (reader behavior)

`aura_file_open_path` opens the path, checks that it is a regular file (a symlink to one is followed; a
directory, FIFO, device or socket fails with `AURA_ERR_IO` and a message that says it is not a regular file) and
maps it read-only. The magic and the version are checked first, on the first 16 bytes, so a file of another
format version is reported as that (`AURA_ERR_VERSION`) whatever its length. A file shorter than 560 bytes
(prefix, notes area and trailer) or cut anywhere else fails with
`AURA_ERR_CORRUPT` and a message that says it is truncated; nothing is read past the mapping. The file must not
change while it is open: bytes changed in place are caught by the block checksums, but a file that another
process shrinks after it was mapped makes a read of a page past the new end raise `SIGBUS` (a property of
`mmap`; the reader does not try to guard against it). `aura_file_open_mem` takes a buffer the caller owns and
keeps stable.

### 3.12 Joining files block by block

Nothing in a block depends on the blocks before it (1.4: predictor state, an order book's level table and starting
book are the block's own) or on where it lies in the file (3.5: the directory is the only index; the level-table
bound of 7.4 only grows with the child rows before a block). So a file can be made of the blocks of other files.
`aura_join` (Python `aura.join` / `aura.append`, Rust `join` / `append`, `aura join` / `aura append`) writes files
`F0, F1, ...` as one file whose every read gives the rows of their reads one after the other:

- the files must be compatible in shape and carry equal metadata; files with attachments (3.8) are refused.
  Compatible in shape means the same container kind (groups, names, directions, key mode, book flags other than
  `AURA_BOOK_EMPTY_ROWS`), the same columns by name, caller position, axis, logical type (including holding hint
  and `not_null`), order-book role (ignoring the information-only `AURA_ROLE_FOUND` bit), time column, and
  matching derived columns (same bid/ask values or wide-snapshot mapping, compatible missing-level markers).
  Differences in predictors, contexts, stored column order, `block_target`, profile, nullability, exceptions,
  text forms, or float scales are unified into a target schema derived from `F0` (widening `block_target`,
  nullability, exceptions, or book decimal scale when exact, falling back mixed text forms to dictionary `STR`
  and mixed non-book float scales to raw float bits);
- the header is the unified schema, with `AURA_BOOK_EMPTY_ROWS` when any file has it (and so the version it needs);
- each dictionary (8) is merged: `F0`'s entries, then the entries of `F1` not in it, in `F1`'s order, and so on;
- the blocks follow in file order, each copied byte for byte with its checksum, row counts and time range whenever
  the file's block coding matches the unified schema and every dictionary of the file is a prefix of the merged
  one in the same order; otherwise that file's blocks are decoded and coded again under the unified schema with
  their dictionary ids mapped (and for an order book, each block initialised from its own decoded starting book
  seed), one block for each;
- a block whose checksum does not hold is an error.

An order book joined this way starts every file's book where that file's book started (each block from its own
starting book), so a depth view of the joined file is the depth views of the files one after the other.

### 3.13 Repairing a damaged file

`aura_repair` (Python `aura.repair`, Rust `repair`, `aura repair`) writes what can be read of a damaged file as a
new file, by the same means as 3.12, and reports what it kept and dropped. It never invents a value:

- the header's checksum must hold (nothing can be read safely without the header);
- when the file opens and the checksums of its header and footer hold (the directory is whole), every block whose
  checksum holds and that decodes whole (sections 4 to 8 for every column) is copied byte for byte and every other
  block is dropped; attachments whose checksum holds are kept;
- otherwise (a file whose writer was killed: the hidden temporary file of 3, with the header and the blocks it wrote;
  or a file cut short, or whose directory is damaged) the blocks are found one after the other from
  `528 + header_len`: a block carries no length of its own, so each is decoded whole (`decode_block` then gives where
  it ends) and the first that does not decode ends the search; each block found gets its checksum and its time range
  computed again. Text columns need their dictionaries, which are written last: when the trailer still names a
  dictionary section whose records hold, it is used; otherwise, for an unfinished temporary file whose writer wrote a
  sibling hidden dictionary journal (`<tmp>.dict`, flushed with CRC-checked delta records before each block and
  deleted on finish or close; a writer whose dictionary outgrows its text memory reads the older entries back from it and
  fails when one is not what it wrote),
  `aura_repair` recovers the dictionaries from the journal's valid records; else a file
  with text columns is refused, naming them;
- a book whose kept blocks hold a message without levels gets `AURA_BOOK_EMPTY_ROWS` (a killed writer may not have
  set it yet).

---

## 4. Block body

### 4.1 Notation

- `P` = parent rows of the block, `C` = child rows; `n(i)` = `P` for a parent column, `C` for a child column.
- `L` = the first column with `pred_op == LADDER`, if any.
- `ST[0..S-1]` = the first 8 columns with `pred_op == STATE`, in column order; `S` is their number. They are
  the *state columns*; `ST[0]` is the primary one.
- `SN` = the column with `SNAP_CLEAR`, if any.
- A *lane* is an integer lane (section 6): `uv byte_len` followed by `byte_len` payload bytes. Its item
  count is never stored; the reader always knows it from context.

### 4.2 Layout

The sections appear in exactly this order (`encode_block`, `decode_block`):

```text
block :=
  uv P                                         (must equal the directory's parent_rows)
  if P == 0: end of block                      (the reference writer never writes an empty block)
  if num_groups > 0:
      uv C                                     (must equal the directory's child_rows)
      for g in 0 .. num_groups-1:
          lane count[g][0..P)                  (P items, no contexts)
  if L exists (a book, 7.1):
      book                                     (level table and starting book, 7.4)
  for each column i in index order, skipping BYTES16 columns and columns with n(i) == 0:
      if column i is a places column:
          u8 places                            (Format 1.3, 4.7)
      if column i has OMIT_WHEN_ZERO:
          u8 omit_flags                        (4.5)
      seed values of column i                    (4.3)
  for each column i in index order:
      payload of column i                        (4.4)
```

The block must be consumed exactly. The group counts must be non-negative and add up to `C`. The book section
is present in every block of a book, also when the block has no child rows (its starting book and its snapshot
messages still decide the book of the next block).

### 4.3 Seeds

| `pred_op` | Seed bytes |
|---|---|
| `STEP`, `SIGNED_STEP`, `DIFF_PREV`, `DELTA_DIFF` | `sv x[0]` |
| `FLIP` | `u8 x[0]` (0 or 1) |
| `GRID` | `sv x[0]`, then `sv x[1]` if `n(i) >= 2` |
| `FOLLOW` | `u8 form` (`0 ..= 3`, 5.1), then by form: 0 `sv x[0]`; 1 `sv x[0]`, `sv y`; 2 `sv up`, `sv down`, `sv x[0]`, `uv m` (`m <= n(i) - 1`); 3 `sv up`, `sv down`, `sv x[0]`. Forms 2 and 3 need `ref_a != 0xFFFF` |
| others | none |

After them, a column whose `pred_op` is `DIFF`, `DIFF_PREV`, `CLAMP_HI`, `CLAMP_LO`, `PRODUCT` or
`DELTA_DIFF` stores `sv k`, its reference shift for this block, `-18 <= k <= 18` (5.1). A `FLOAT_EXPR` column
stores `u8 e`, its expression for this block, `e <= 11`, and `e <= 3` when `ref_b == 0xFFFF` (5.1).

`x[k]` is the stored value of row `k` of the column inside the block, after null filling (4.4).

### 4.4 Column payloads and nulls

| Column | Payload |
|---|---|
| `BYTES16` | `uv byte_len`, then: `u8 has_null_lane` if the column is `NULLABLE` (the reference writer sets it exactly when the block holds a null); an integer lane of `n` 0/1 null flags if `has_null_lane == 1`; the `BYTES16` lane (6.5); with the UUID text form, the exception section (4.6). The `uv byte_len` covers all of it. |
| `L` (`LADDER`) | one lane of `n` level-number residuals, with contexts (7.5) |
| `ST[k]` (`STATE`) | one lane of `n` items with 3 special codes, with contexts (7.6) |
| `OMIT_WHEN_ZERO` | one lane of the present rows only, 1 special code (null), no contexts (4.5) |
| any other column | the null lane if the column has one (below), then the value lane (5.1), then the exception section if the column has `EXCEPTIONS` (4.6) |

Each non-`BYTES16` column thus has exactly one lane, or two when it has a null lane (plus the exception
section of 4.6). A lane is present even when it has no items (it is then `L_EMPTY`). A reader that does not need a column skips its lane(s) using
the length prefixes.

How nulls are stored depends on the predictor (`column_null_lane`):

- `NULLABLE` and `pred_op` one of `STEP`, `GRID`, `SIGNED_STEP`, `FLIP`, `DIFF_PREV`, `CLAMP_HI`,
  `CLAMP_LO`, `PRODUCT`, `KEY_STEP`, `KEY_STATE`, `DELTA_DIFF`, `FLOAT_EXPR`, `FOLLOW` (and not `OMIT_WHEN_ZERO`): a separate
  *null lane* of `n` items, each 0 (valid) or
  1 (null), comes right before the value lane. It has no contexts.
- `RAW` and `DIFF` (not `OMIT_WHEN_ZERO`): nulls are in-band. The value lane is coded with one special
  code (6.1); a row with special code 1 is null. The reference reader accepts the special code in any
  `RAW` or `DIFF` lane and ignores it when the column is not `NULLABLE`.
- `OMIT_WHEN_ZERO`: in-band, special code 1 in the omit lane (4.5).
- `BYTES16`: the null lane inside the payload, as above.
- `LADDER` and `STATE` cannot be `NULLABLE`.

Under a null, the stored value is defined so that the column is a well-defined reference and context for
later columns: for a column without `OMIT_WHEN_ZERO` it is the last non-null value earlier in the block, or 0
if there is none (forward fill, `null_fill`). The predictor of the column itself runs over these filled
values. For an `OMIT_WHEN_ZERO` column, a null row has stored value 0.

### 4.5 `OMIT_WHEN_ZERO` and the omit flag byte

An `OMIT_WHEN_ZERO` column stores only the rows where its condition holds. Row `k` is *absent* when the
condition column `cond_column` is null at row `k` or its stored value is 0; otherwise it is *present*.

`omit_flags` is one byte per block for each such column (with rows in the block):

| Bit | Meaning |
|---|---|
| 0 | `SHIFT_M1` is active: present values are stored minus one. Allowed only if the column has `SHIFT_M1`. |
| 1 | Dense: this block breaks the omit rule, so the lane holds every row, not only the present ones. |

Valid values are 0, 1 and 2. The writer sets bit 1 when some absent row has a non-zero value or is null
(the rule is checked on the data of every block). The id a caller passes on an absent row of a `STR` column
is ignored: the writer codes it as 0, the value the reader rebuilds there, so a `STR` block becomes dense
only for a null on an absent row. It sets bit 0 when the column has `SHIFT_M1`, the block is not dense, and
every present non-null value is at least 1.

The lane has one item per present row (every row when dense), in row order, coded with one special code.
Item decoding, for each row `k` that the lane covers:

- special code 1: the row is null, stored value 0;
- else, with `pred_op == DIFF`: `x[k] = S(x_ref_a[k]) + r` (5.1; bit 0 of `omit_flags` is then not applied);
- else, with bit 0 set: `x[k] = r + 1`;
- else: `x[k] = r`.

Rows the lane does not cover have stored value 0 and are not null.

### 4.6 Exceptions (`EXCEPTIONS`)

Some values do not fit the lane a column is stored in. An `EXCEPTIONS` column keeps them, per block, next to
the lane instead of forcing a wider or rawer representation on the whole column.

**`FLOAT64`.** A `FLOAT64` column with a decimal scale stores integer ticks, and a reader turns tick `t` into the double
`grid(t) = (double)t / 10^scale` (one correctly rounded IEEE-754 division). Most columns of computed
prices are exact on such a grid except for a few values: an average that lands one ULP off `x.x5`, a
sub-penny print in a penny column, a `-0.0`, an infinity. With the `EXCEPTIONS` flag those values are kept
bit for bit as exceptions instead of forcing the whole column to raw bits or a finer scale.

The exception section follows the column's value lane in every block (also when the block has no rows):

```text
uv m                     exceptions in this block, <= n (the column's rows in the block)
if m > 0:
    lane gap[0 .. m-1]   row of exception e = row(e-1) + 1 + gap[e], with row(-1) = -1
    lane delta[0 .. m-1] bits(value) = bits(grid(x[row])) + delta (wrapping uint64 addition)
```

**`INT64`.** The values are 128-bit integers (at the column's scale, so a `decimal128` with a few values
beyond `int64` fits): a value that fits `int64` is its own tick; one that does not is an exception. Its
section has a third lane:

```text
    lane hi[0 .. m-1]    INT64 only: the high word; the value is hi:(x[row] + delta), with delta (in the
                         lane above) the low word minus the tick, wrapping
```

The writer gives such a row the previous row's tick. A reader that wants `int64` values receives the low
words and, through `AuraColOut.hi`, the high word of every row (the sign of the low word where the value
fits); without that buffer the reference reader refuses a block holding a value beyond `int64`
(`AURA_ERR_OVERFLOW`).

**Decimals as doubles.** Read as a double, any decimal is `(double)value / (double)10^D`, with `value` its 128-bit
integer and `D` its type's scale: both are rounded to the nearest double (ties to even), then divided once. Equal
decimals of one type are therefore equal doubles, however they are stored. Up to 2^53 (and `D <= 22`) that is the double
nearest to the decimal; beyond, it can be the double next to it.

**Text forms (1.6).** A column with a text form (`INT64` or `BYTES16`) keeps the rows whose text does not
have the form. Its section has two lanes:

```text
uv m
if m > 0:
    lane gap[0 .. m-1]   as above
    lane id[0 .. m-1]    the row's text is entry id of the column's dictionary, 0 <= id < count
```

For `INT64` the section follows the value lane as for other columns; for `BYTES16` it follows the 16-byte
lane inside the column's length-prefixed bytes (4.4), which end with it. A reader that hands out the stored
values gives each row an exception word: 0 for a row of the form, `id + 1` for an exception row
(`AuraColOut.hi`; without that buffer a block with an exception cannot be read, `AURA_ERR_ARGS`), and
`aura_read` turns both into text (11.5).

All lanes of the section have no contexts and no special codes. Every gap is non-negative and every row
is less than `n`, so rows rise strictly. No exception is on a null row. The stored ticks `x[k]` are what predictors,
contexts and references see, exactly as without the flag; the exceptions only change the doubles a
reader hands out. A `FLOAT64` column with `EXCEPTIONS` can therefore only be read as doubles: the reference
reader returns `AURA_ERR_ARGS` when a caller asks for its raw ticks.

A places column (Format 1.3) has the section of 4.7 instead.

Writer side (for reference): with `EXCEPTIONS`, a value whose `grid(llround(v * 10^scale))` is not `v`
bit for bit becomes an exception; its tick is the nearest one, or the previous row's tick when `v` has
no tick (NaN, an infinity, or beyond 2^53 ticks), so the tick column stays smooth for the predictor. A
writer may set the flag on any qualifying column; a block without exceptions costs one byte (`m = 0`).
`aura_f64_plan_scale` is how the reference bindings choose the scale: the one with the smallest
estimated size when at most 1 value in 16 misses the grid and the saving is at least 2%, never finer than
the smallest scale that fits every value. The Python binding keeps one scale for double columns that fit
the same scale exactly, so predictors across columns (ask from bid) keep working, and turns the flag on
for every decimal double column of a streamed file, so later batches may hold values off the grid.

### 4.7 Decimals at the block's own places (Format 1.3)

A decimal type of 18 or 38 places usually holds values of a few. As ticks of the type's scale they are full of zeros:
the lanes strip those (6.3), but only from values that fit `int64`, and at 18 places nothing beyond 9.22 does. Such a
column is stored as a *places column*: a `DECIMAL` column whose `scale` is below its type's scale `D` (3.3), with
`EXCEPTIONS`. Each block states the number of places `p` of its ticks, so the symbols or the days of one column can
each have their own:

```text
u8 places                p, with p <= D and D - p <= 38, before the column's other seeds (4.2)
```

The value of row `k` in units of the type's last place is `x[k] * 10^(D - p)`, plus the rest of an exception. Everywhere
in the block that a column's scale is used, that of a places column is `p` and not the header's `scale`: the implied
shift of `PRODUCT` and the number that `FLOAT_EXPR` reads (5.1). The lanes, seeds, predictors and contexts see the
ticks `x[k]` as they see any `INT64` column's. A reference shift (4.3) bridges two columns whose places differ.

The exception section follows the value lane in every block, as in 4.6, with other contents:

```text
uv m                     rows whose value is not x[row] * 10^(D - p), <= n
if m > 0:
    lane gap[0 .. m-1]   as in 4.6
    lane lo[0 .. m-1]    the low word of the rest, value - x[row] * 10^(D - p), a 128-bit integer
    lane hi[0 .. m-1]    its high word minus the sign of lo (-1 when lo < 0, else 0), wrapping: 0 when it fits int64
```

All of this arithmetic wraps modulo 2^128. A reader hands out the 128-bit value, or its double, as in 4.6: the double
does not depend on `p`. The reference reader takes `(double)x[k] * 10^(D - p)` for `(double)value` when `x[k]` is at most
2^53 and `D - p` at most 22: both factors are then exact doubles, so their product is rounded once, like the value.

Writer side (for reference): a tick is the nearest one, half away from zero, so a value that a computation left one
unit of the last place off its grid has a rest of 1; a value whose tick does not fit `int64` has the previous row's
tick. `plan_places` chooses `p` on at most 4,096 rows of the block: among the most places a value needs, the most at
which all values fit `int64`, and every number of places that more than 1 value in 8 needs, the fewest whose estimated
size of ticks and exceptions, with the fixed cost of the exceptions' lanes, is within 0.1% of the smallest. The two
references of `CLAMP_HI` and `CLAMP_LO` are compared by their ticks, so the writer gives them the same places where their
values fit. A column that gains nothing (1.5: a type of at most 18 places whose held rows all fit `int64`, or a sample
that needs every place of the type) is stored as before 1.3.

---

## 5. Predictors, contexts and column flags

### 5.1 Predictors (`pred_op`)

`x[k]` is the stored value of row `k` of the column within the block, `a[k]` and `b[k]` are those of `ref_a`
and `ref_b`. All operations wrap modulo 2^64. The *lane items* are the residuals `r` in order; the
*items* column gives their number for a column with `n` rows.

| Code | Name | Items | Residual (writer) | Reconstruction (reader) |
|---:|---|---|---|---|
| 0 | `RAW` | `n` | `r[k] = x[k]` | `x[k] = r[k]` |
| 1 | `STEP` | `n-1` | `r[k-1] = x[k] - x[k-1]`, `k >= 1` | `x[0]` = seed; `x[k] = x[k-1] + r[k-1]` |
| 2 | `GRID` | `n-2` | `r[k-2] = (x[k] - x[k-1]) - (x[k-1] - x[k-2])`, `k >= 2` | `x[0], x[1]` = seeds; `d = x[1] - x[0]`; for `k >= 2`: `d += r[k-2]`, `x[k] = x[k-1] + d` |
| 3 | `SIGNED_STEP` | `n-1` | `t = x[k] - x[k-1]`; `r[k-1] = (a[k] != 0) ? -t : t` | `x[k] = x[k-1] + ((a[k] != 0) ? -r[k-1] : r[k-1])` |
| 4 | `FLIP` | `n-1` | `r[k-1] = (x[k] != 0) XOR (x[k-1] != 0)` | `x[0]` = seed; `x[k] = x[k-1] XOR (r[k-1] AND 1)` |
| 5 | `DIFF` | `n` | `r[k] = x[k] - S(a[k])` | `x[k] = S(a[k]) + r[k]` |
| 6 | `DIFF_PREV` | `n-1` | `r[k-1] = x[k] - S(a[k-1])`, `k >= 1` | `x[0]` = seed; `x[k] = S(a[k-1]) + r[k-1]` |
| 7 | `CLAMP_HI` | `n` | `r[k] = x[k] - S(max(a[k], b[k]))` | `x[k] = S(max(a[k], b[k])) + r[k]` |
| 8 | `CLAMP_LO` | `n` | `r[k] = S(min(a[k], b[k])) - x[k]` | `x[k] = S(min(a[k], b[k])) - r[k]` |
| 9 | `PRODUCT` | `n` | `r[k] = x[k] - prod(a[k], b[k])` | `x[k] = prod(a[k], b[k]) + r[k]` |
| 10 | `LADDER` | `n` | section 7.5 | section 7.5 |
| 11 | `STATE` | `n` | section 7.6 | section 7.6 |
| 12 | `KEY_STEP` | `n` | `r[k] = x[k] - last(a[k])` | `x[k] = last(a[k]) + r[k]` |
| 13 | `KEY_STATE` | `n` | per key, as `STATE` (below) | per key, as `STATE` (below) |
| 14 | `DELTA_DIFF` | `n-1` | `r[k-1] = (x[k] - x[k-1]) - (S(a[k]) - S(a[k-1]))`, `k >= 1` | `x[0]` = seed; `x[k] = x[k-1] + S(a[k]) - S(a[k-1]) + r[k-1]` |
| 15 | `FLOAT_EXPR` | `n` | `r[k] = ord(x[k]) - ord(pred_e(k))` | `x[k] = unord(ord(pred_e(k)) + r[k])` |
| 16 | `FOLLOW` | by form | below | below |

Item counts are never negative: `n-1` and `n-2` mean `max(n-1, 0)` and `max(n-2, 0)`. `max` and `min`
compare signed `int64` values. Seeded predictors restart at every block from the seeds of 4.3.

**Keyed predictors.** `KEY_STEP` and `KEY_STATE` treat `ref_a` as a key: rows that share a key form one
series, so a table that interleaves many instruments is predicted from each instrument's own last row
rather than from the previous row of the table. Within a block, in row order, each key `a[k]` keeps `curr`
(its last value) and `prev` (the one before). The first time a key occurs in the block its `curr` is the
previous row's value `x[k-1]` (0 on row 0) and its `prev` is 0; nothing is carried between blocks. Keys are
compared as 64-bit values, so any column can be one (a string column's ids, an integer, a flag).

- `KEY_STEP`: `last(a[k])` is that key's `curr`; after the row, `curr = x[k]`.
- `KEY_STATE`: the lane has three special codes with the meanings of 7.6: code 1 (wipe) means
  `x[k] = 0`, then `prev = curr`, `curr = 0`; code 3 (same) means `x[k] = curr`; code 2 (undo) means
  `x[k] = prev`, then `prev = curr`, `curr = x[k]`; a normal item `r` means `x[k] = curr + r`, then
  `prev = curr`, `curr = x[k]`. The writer uses wipe for every value 0, same for a value equal to `curr`,
  undo for a non-zero `prev` equal to the value, and a delta otherwise.

`DELTA_DIFF` predicts the step of `x` from the step of `ref_a`: a receive time from the exchange time it
follows, so the residual is the change in latency rather than the latency itself. It carries the reference
shift below.

**Float expressions.** `FLOAT_EXPR` predicts a computed float (a ratio of two volumes, a share, a
percentage change) from the columns it was computed from, and stores the distance in ULPs. The column is a
raw double (`FLOAT64`, `scale == 255`) or float32 bit patterns (`INT64` with `F32`: unsigned 32-bit values).
Each reference value is read as a double: raw double bits, float32 bits widened, or `(double)ticks / 10^scale`, with
the double nearest to `10^scale` (of a places column the block's ticks and places, 4.7, so up to `10^76`).
With `a`, `b` the values of `ref_a`, `ref_b` on row `k` and `ap` the value of `ref_a` on row `k-1` (NaN on
row 0), the block's expression `e` gives, evaluated in IEEE double in exactly this order:

| `e` | Expression | `e` | Expression | `e` | Expression |
|---:|---|---:|---|---:|---|
| 0 | `a` | 4 | `a + b` | 8 | `a / b` |
| 1 | `(a - ap) / ap` | 5 | `a - b` | 9 | `b / a` |
| 2 | `((a - ap) / ap) * 100.0` | 6 | `0.5 * (a + b)` | 10 | `a / (a + b)` |
| 3 | `((a - ap) / ap) * 10000.0` | 7 | `a * b` | 11 | `(a - b) / (a + b)` |

A NaN result is replaced by `+0.0`, so the prediction does not depend on a platform's NaN. For an `F32`
column the result is then rounded to float. `ord` maps the bit pattern `u` of the target width to an integer
in numeric order: `ord(u) = ~u` if the sign bit is set, else `u` with the sign bit set (`unord` is the
inverse); for `F32` the ordinals are 32-bit and the residual is their difference as a 64-bit integer. The
mapping is a bijection on all bit patterns, so every value, `-0.0`, infinities and NaN payloads included,
comes back exactly.

**Two values (`FOLLOW`).** A column that holds at most two values in a block (a trade's side, a flag, a
dictionary column of two entries) is stored in one of four forms, chosen per block and named by the block's
`form` seed (4.3). With `u(k)` the *rule* on row `k >= 1`: `up` if `a[k] > a[k-1]`, `down` if `a[k] < a[k-1]`,
else `x[k-1]` (signed `int64` compares of `ref_a`'s stored values):

| Form | Items | Residual (writer) | Reconstruction (reader) |
|---:|---|---|---|
| 0 steps | `n-1` | `r[k-1] = x[k] - x[k-1]` | as `STEP` |
| 1 changes | `n-1` | `r[k-1] = (x[k] != x[k-1])` | `x[0]` = seed; `x[k] = x[k-1] XOR ((r[k-1] AND 1) ? x[0] XOR y : 0)` |
| 2 gaps | `m` | the rows `k >= 1` with `x[k] != u(k)`, as gaps: `row(e) = row(e-1) + 1 + r[e]`, `row(-1) = 0` | `x[0]` = seed; `x[k] = u(k) XOR (f(k) ? up XOR down : 0)`, `f(k)` = row `k` is listed |
| 3 flags | `n-1` | `r[k-1] = (x[k] != u(k))` | as form 2 with `f(k) = r[k-1] AND 1` |

Every value of a block in forms 1 to 3 is one of two (`x[0]` and `y`; `up` and `down`), so a changed or listed
row takes the other one. A form-2 gap is non-negative and every listed row is below `n`; the reader refuses a
lane that breaks this. The lane of forms 0, 1 and 3 takes the column's contexts (5.2); the gap lane has none.
Forms 2 and 3 decode no lane item per row of a block where the rule holds: the reader fills the column with
compares on the already decoded reference and patches the listed rows.

The reference writer (`follow_block`) takes form 0 when the block holds more than two values. Otherwise it
takes the planned form (2 or 3 with a reference, else 1), with `up` and `down` the assignment of the two
values that fails on fewer rows, when the rule fails on fewer rows than the column changes on; else form 1.

**Reference shift.** Related columns are often related up to a power of ten: a notional is price times size
at whatever tick sizes the source used, one timestamp is in milliseconds and another in microseconds. Each
block therefore stores, for these five predictors, a decimal shift `k` (4.3) that moves the references into
the column's units. `S(v)` is `v * 10^k` (wrapping) when `k > 0`, `v` when `k == 0`, and, when `k < 0`, `v`
divided by `D = 10^-k` rounding half away from zero: `(v + D/2) / D` for `v >= 0` and
`-((|v| + D/2) / D)` otherwise, in unsigned 64-bit arithmetic on `|v|`. The writer chooses `k` per block
(`choose_ref_shift`: the typical gap in decimal digits between value and prediction, +-1, or 0, whichever
gives the smallest residuals, where a nonzero `k` must bring the prediction within 1/16 of the value on 3
rows in 4: a unit change keeps a relation tight, while any column scaled far enough matches another's
magnitude); `k = 0` is the plain predictor.

`prod(a, b)` is `eval_product_pred(a, b, shift)` with
`shift = scale(ref_a) + scale(ref_b) - scale(column) - k`, using the stored `scale` bytes (of a places column the
places `p` of the block, 4.7) and the block's reference shift `k`:

1. Compute `p = a * b` exactly (128-bit).
2. If `shift > 0`: if `shift > 19` the prediction is 0. Otherwise divide by `10^shift`, rounding half away
   from zero: `p = (p >= 0) ? (p + h) / D : (p - h) / D` with `D = 10^shift`, `h = D / 2`, and `/`
   truncating toward zero.
3. If `shift < 0`: if `-shift > 19` the prediction is 0. Otherwise multiply by `10^-shift`; if that
   overflows a signed 128-bit integer the prediction is 0.
4. If `p < INT64_MIN / 2` or `p > INT64_MAX / 2` (C integer division), the prediction is 0. Otherwise it
   is `p`.

### 5.2 Context modes (`ctx_mode`)

A context mode splits a lane's items into a small number of classes, and the lane coder may keep separate
statistics per class (6.6). Contexts depend only on values the reader has already decoded, so they can
always be rebuilt before the lane is decoded.

The context of lane item `j` is computed from row `idx = j + seeded`, where `seeded` is 1 for `STEP`, `FOLLOW`,
`SIGNED_STEP`, `FLIP`, `DIFF_PREV` and `DELTA_DIFF`, 2 for `GRID` and 0 otherwise. `c[k]` is the stored value of
`ctx_column` at row `k` (after null filling). `build_column_ctx` defines the modes:

| Code | Name | Classes | Context of item `j` |
|---:|---|---:|---|
| 0 | `NONE` | 1 | 0 |
| 1 | `ZERO2` | 2 | `idx > 0` ? `(c[idx] - c[idx-1]) != 0` : `c[0] != 0` |
| 2 | `DT6` | 6 | `dt_class(idx > 0 ? c[idx] - c[idx-1] : 0)` |
| 3 | `DT_FLIP4` | 4 | `2 * (idx > 0 and c[idx] == c[idx-1]) + (idx > 0 and ((a[idx] != 0) XOR (a[idx-1] != 0)))`, with `a` = `ref_a` |
| 4 | `SIGN3` | 3 | `c[idx] < 0` -> 0, `c[idx] == 0` -> 1, `c[idx] > 0` -> 2 |
| 5 | `DEPTH8` | 8 | child columns only: `4 * snap(m) + depth_bucket(q)` for child row `j` (see below) |
| 6 | `PRICE_PATH5` | 5 | price path code of row `idx` (see below) |

`dt_class(d)`: 0 if `d == 0`; 1 if `d == 1`; 2 if `2 <= d <= 3`; 3 if `4 <= d <= 15`; 4 if
`16 <= d <= 127`; 5 otherwise (including negative `d`). Differences wrap.

`DEPTH8`: walk the child rows of the block in order; child row number `j` belongs to message `m`, group
`g`, and is the `q`-th row (from 0) of that group in that message. `snap(m)` is 1 when the `SNAP_CLEAR`
column exists and its value at row `m` is non-zero, else 0. `depth_bucket(q)` is 0 for `q == 0`, 1 for
`1..2`, 2 for `3..7`, 3 for `q >= 8`. Unlike the other modes, `DEPTH8` uses child row `j` itself for lane
item `j` (no `seeded` shift). On a parent column `DEPTH8` gives one class.

`PRICE_PATH5`: over the rows of the block, the code of row 0 is 4. Keep `last`, starting at 4. For row
`k >= 1`: if `c[k] > c[k-1]`, set `last = 0` and the code is 0; if `c[k] < c[k-1]`, set `last = 2` and the
code is 2; otherwise the code is `last + 1` if `last < 4`, else 4. So the codes mean up, flat after up,
down, flat after down, and no move yet (`td_step`).

A lane gets one class (no contexts) when its mode needs `ctx_column` and `ctx_column == 0xFFFF`, when
`DT_FLIP4` has `ref_a == 0xFFFF`, or when the lane has no items. A `FOLLOW` lane in form 2 has no contexts. Group-count lanes, null lanes, omit lanes,
book seeds, `BYTES16` lanes and dictionary lanes never use contexts.

### 5.3 Column flags (`column_flags`)

| Bit | Name | Effect |
|---|---|---|
| `0x01` | `AURA_COL_UNSIGNED` | A hint that values are non-negative. The core does not use it for coding (lanes decide signedness from the data, `CF_UNSIGNED`). |
| `0x02` | `AURA_COL_NULLABLE` | The column may hold nulls (4.4). Without it, the writer refuses null rows. |
| `0x04` | `AURA_COL_OMIT_WHEN_ZERO` | Store only rows whose condition column is non-zero and not null (4.5). |
| `0x08` | `AURA_COL_SHIFT_M1` | With `OMIT_WHEN_ZERO`: allows the per-block "stored minus one" flag (4.5). No effect otherwise. |
| `0x10` | `AURA_COL_SNAP_CLEAR` | Marks the snapshot column: a non-zero value starts a book snapshot (7.7) and feeds `DEPTH8`. |
| `0x20` | `AURA_COL_EXCEPTIONS` | Per-block exceptions (4.6): a decimal `FLOAT64` column keeps values off its grid bit for bit; an `INT64` column keeps 128-bit values beyond `int64`; a places column (4.7) keeps the values with more places than the block's. |
| `0x40` | `AURA_COL_F32` | An `INT64` column of float32 bit patterns (unsigned 32-bit values; the writer refuses others). `FLOAT_EXPR` reads them as float32. |
| `0x80` | `AURA_COL_KEY_STATS` | Format 1.2: record per-block key statistics (exact set of up to 32 distinct values, or `[min, max]` range, plus `has_null`) in the block directory (3.7) so `where` filters skip non-matching blocks (11.7). |

### 5.4 AUTO planning

`pred_op == 255` (`AURA_OP_AUTO`) and `ctx_mode == 255` (`AURA_CTX_AUTO`) are requests to the writer. The
writer resolves them once, with `aura_plan_auto`, when it codes the first block, on a sample taken from the
first rows (at most 4096 parent rows and their child rows; when the writer holds the whole table as it plans,
one row in 16 of the table's rows, at least 512, so the search costs a small table in proportion to its size). With no rows at all, AUTO becomes `RAW` and
`NONE` at `aura_writer_finish`. The writer stores the resolved plan in the header, so the file holds only
concrete values and a reader never plans anything. Planning may also set `ref_a`, `ref_b`, `ctx_column`, `cond_column`, the flags
`OMIT_WHEN_ZERO` and `SHIFT_M1`, `key_mode`, and the time column (when it was left as `AURA_TS_AUTO`).

The reference planner (`plan_column_unified`) gives every column the same candidates and the same rule,
whatever the column is called: its own history (`RAW`, `STEP`, `GRID`; `FLIP` for booleans), every earlier
column on its axis as a reference (`DIFF`, `DIFF_PREV`, `DELTA_DIFF`, and `SIGNED_STEP` against a column
holding only 0 and 1; a number column never uses a string column's ids as values), every earlier column
with between 2 and n/2 distinct values on the sample as a key (`KEY_STEP`, `KEY_STATE`), `FLOAT_EXPR` for raw
float targets with an expression over an earlier number column or ordered pair that comes within 64 ULP on at
least 4 of 8 rows spread over the sample (the product `a * b` also when it lands within 1/16 of the value on 4
of the 8, so the coder prices a wide residual; 64 at most), `CLAMP_HI` and `CLAMP_LO` over pairs of the six
references whose `DIFF` screens best, and `PRODUCT` over pairs of earlier decimal columns whose product lands
within 1/16 of the value on 3 of the first 64 rows in 4.

The search is bounded in the number of columns. Every column has a sketch, made once: its values on 64 rows
spread over the sample and on the row before each. Every candidate that reads another column is first priced on
the sketches (its residual on those rows, by the lane coder's escape classes with repeated values as symbols),
and a column estimates on the whole sample only the 16 that are cheapest there, and of those only the ones that,
with their decode charge, are cheaper there than the column on its own. Products are tried only with the six
columns whose ratio to the value varies least over 8 sketch rows, and only for a value that varies by more than
1/16 there (a log test on those rows comes first); an expression of two columns finds its second column in an
index of the columns' values on 5 of the 8 expression rows (the expression solved for it, the 8 nearest per row:
a pair within 64 ULP on 4 of the 8 rows matches on one of any 5). Contexts are ranked on the sketch rows by how
much the context code tells about the bit length of the residual, and the 24 best are estimated. The work for a
table of N columns is then N times a constant per column, plus a constant number of values per pair of columns.
An order-0 estimate (`score_residuals`) ranks the estimated candidates; the real lane coder prices the
own-history ones and the six best others whose estimate is within 15% of the best, and a candidate replaces the
current choice only when it is at least 1% smaller with its decode work, simpler predictors first. Contexts are
then estimated the same way per context class, the six best priced by the coder.

The sample sees 4,096 rows of the first block, and some decisions do not hold at the scale they apply to: a
lane's frequency tables are paid once per block, so on the sample a context's per-class tables weigh sixteen
times what they weigh in a block of 65,536 rows; a keyed predictor finds an earlier row of most keys in a block
and of few in a window of 1,024 rows; a first block unlike the rest (an opening snapshot) is planned for itself.
So a second stage prices a short list with the same lane coder on real blocks: the first block and, when the
writer holds two blocks or more, the last full block it holds, which stands for every held row after the first.
Per column the short list is the sample's choice, the choice on a second sample laid the same way over the later
block (its predictor only), the keyed candidate the coder priced cheapest on the sample within 15% of the choice
(else the keyed candidate whose sketch residual is smallest) and, for the chosen predictor, the sample's context
and the two contexts with the best estimates (within 15% of none). The order of a two-value column and its
reference is decided on the blocks the same way, the reference proposed by either sample. A choice replaces the
sample's only when it is at least 1% cheaper on the blocks with its decode work, at the same rate, and not larger
in bytes there. The stage's work is bounded: a column prices at most as many lanes as half a pass over the held
rows allows (a lane costs one pass over the priced blocks), in that order of the list, and a column that cannot
price its choice and one other keeps the sample's choice; so tables of fewer than 8 blocks held (a small table, a
wide one: 2^23 values hold about one block) are planned on the sample alone. The blocks' prices are independent
and run on the writer's thread pool; the result does not depend on the thread count.

Decode work is weighed against size at one exchange rate, the planner's one knob between the two: 0.02 bits per
row for one instruction per row of decode work (0.005 in the small profile, which values size four times more).
A candidate's work is the sum of three entries of a measured table (`aura_plan_decode_ins`, instructions per row on
x86-64 in the AVX2 pass; `python/tests/test_decode_cost.py` measures them again): its predictor form (DIFF -1.2,
DIFF_PREV -1.3, DELTA_DIFF 1.5, CLAMP -0.5, FLOAT_EXPR 2.1, SIGNED_STEP 13.0, PRODUCT 13.9, KEY_STEP 16.6,
KEY_STATE 28.3, FOLLOW changes 0.6, gaps 2.5, flags 9.4; the own history 0), its context mode (ZERO2 2.9, SIGN3 3.8,
DT_FLIP4 6.6, DT6 12.2, PRICE_PATH5 20.9; DEPTH8 25, not measured) and every column a read of it alone decodes
(25.3 for a number column, 10.1 for a dictionary-id or boolean one). The lane coder's choice of rANS coder for a lane
of more than 256 symbols (6.4) is made at the same rate. The residual lane's own decode cost is not
charged: it goes with its size. At 0.02 a number reference costs half a bit per row, the charge made by hand
before. One form keeps its old charge because the rate disagrees with it: FOLLOW's gap form is charged no
reference (its column read alone decodes it, 27 instructions per row more than the changes form, for the 0.2 to
0.4 bits per row it saves on the trade files' side columns: kept only at rates up to 0.0066). A further level
column of an order book (after its `LADDER` price and `STATE` quantity) that is 0 wherever the book
quantity is 0 also gets `OMIT_WHEN_ZERO` candidates, its values (`RAW`, with `SHIFT_M1` when they are all
at least 1) or their difference from the book quantity (`DIFF`, of either sign); and, when it directly
follows the book's columns and is not nullable, one more `STATE` column (replayed with the book, 7.6, so it
is charged the decode work it adds to reads of the book quantity). These are priced by the coder against
the plan above (`plan_child_level`).

A column with at most two distinct values on the sample also gets `FOLLOW` candidates: its changes (form 1),
and the rule on a reference (forms 2 and 3) found from values alone (`follow_partner`): every number column on
its axis with more than two values is screened on 64 rows spread over the sample (the rule is checked against
the row before, so each row can be checked alone) and kept when the rule fails on fewer of them than the
column changes on; the 6 with the fewest failures are counted on the whole sample and the one with the fewest
exceptions is the reference. Form 2 is charged its form's work but not the reference (see the decode work above):
it is chosen when its lane is smaller on the sample than the changes form, and the writer's per-block rule guards
every block. Form 3 is charged as usual.

A relation can be used in one direction only (a column refers to earlier columns), so before the columns are
planned the reference planner sets the stored order of related pairs (`plan_relation_order`), when the writer
owns the order (the typed writer, every column AUTO, no groups): for a two-value column `X` and its reference
`P` stored after it, it prices on the sample `X` by the rule after `P` against `X` on its own before `P`, with
`P` on its own or as `SIGNED_STEP(X)`, and moves `X` directly behind `P` when the first total is smaller by at
least 1% of `X`'s own cost. Two number columns of one series (the same kind and scale, within 1/16 of each other
on 12 of 16 spread rows; an open and a close) are priced in both orders the same way: column `i`, its next
series column `j` and the series column `h` before `i`, as `i` (alone or from `h`) plus `j` (alone or from `i`,
by `DIFF` or `DIFF_PREV`) against `j` (alone or from `h`) plus `i` (alone or from `j`); `i` moves directly behind
`j` when that is cheaper by at least 1% of `i`'s own cost (an order-0 estimate first, then the lane coder). A
column moves at most once and never behind a column that moves. A number column `x` with a pair of number
columns `(a, b)` whose product lands within 1/16 of `x` on 6 of 8 spread rows (`PRODUCT` at the writer's scale
shift for a decimal `x`, `FLOAT_EXPR a * b` for a raw float `x`), `a` or `b` stored after `x`: the 6 nearest pairs
are priced and `x` moves behind the later of the two when the product is cheaper than `x` on its own by at least
1% (the pairs found as the column planner's screens find them: a factor among the six whose ratio to `x` varies
least, after a log test on the 8 rows; an `x` that varies by less than 1/16 there is not tried). The file keeps every column's caller position (3.3), so the order is invisible to
a reader of the table. Column names are
used only to pick the time column when it is `AURA_TS_AUTO`, and, for a child column left on AUTO, to
recognise an order-book price and quantity (`infer_domain`). All of this is writer behaviour, not part of
the format; any plan that satisfies 3.4 is valid.

### 5.5 Saved plans, stated relations and writing without discovery

A **plan** is everything the writer decides before the first block: the block size, the profile, the time
column, and for every stored column its type, kind, scale, text form, flags, predictor with its references and
form, context, and its place in the stored order and in the caller's table. It is exactly the header of 3.2
without metadata. `aura_file_plan` gives a file's plan as bytes (`"APLN"`, the format version, `num_columns` as
`u16`, then the header fields of 3.2 with `meta_count` 0); `aura_plan_text` turns plan bytes into text and
`aura_plan_parse` reads that text back into the same bytes.

**Plan text.** UTF-8 lines. A line that is empty or starts with `#` is a comment. The first other line is the
file line, then one line per stored column in stored order, then one line per derived column of a book (7.9):

```text
aura-plan version=11 block_rows=65536 profile=default time=ts
ts: timestamp(ns) kind=int64 pred=step flags=nullable pos=0
bid: float64 kind=float64 scale=2 pred=step flags=nullable,exceptions pos=1
ask: float64 kind=float64 scale=2 pred=diff(bid) flags=nullable,exceptions pos=2
mid: float64 kind=float64 scale=raw pred=float_expr(bid,ask) form=6 flags=nullable pos=3
```

- File line: `aura-plan`, then `version=` (must be this format version), `block_rows=`, `profile=fast|default|small`,
  `time=<column>` or `time=-` for none; a book adds `book=price`, `groups=<name>:<direction>,...` and
  `book_flags=no_snapshot,no_time`.
- Column line: `<name>: <type>` then fields `key=value` separated by spaces. Needed: `kind=` (`int64`, `float64`,
  `bool`, `bytes16`, `str`), `pred=<predictor>` with its references by column name in parentheses
  (`pred=diff(bid)`, `pred=clamp_hi(a,b)`, `-` for an absent first reference), `pos=<place in the caller's table>`.
  Optional: `scale=<0..18>` or `scale=raw` (of a decimal its type's scale, or a smaller one with the flag
  `exceptions`: a places column, 4.7); `form=` (the `pred_param` of 3.3: a number for `float_expr`, `steps`,
  `changes`, `gaps` or `flags` for `follow`); `ctx=<mode>` with its source column in parentheses; `flags=` (a
  comma list of `unsigned`, `nullable`, `omit_when_zero`, `shift_m1`, `snap_clear`, `exceptions`, `f32`,
  `key_stats`);
  `cond=<column>`; `text=int`, `text=uuid(lower|upper|hex_lower|hex_upper)` or
  `text=template("<layout>",<digit positions>)`; `axis=1`; `role=<role>[,hidden][,found]`;
  `hold=large|view|dict(<index type>[,ordered])`. The predictor and context names are those of 5.1 and 5.2 in
  lower case (`aura_code_name`).
- Types: the names of 1.5 in lower case, with parameters: `timestamp(ns)` or `timestamp(us,"Europe/Paris")`,
  `time32(ms)`, `time64(ns)`, `duration(us)`, `decimal(<precision>,<scale>,<width in bytes>)`,
  `fixed_binary(<width>)`.
- Derived column line: `derived <name>: <type> role=side[,found] pos=N values=<bid>,<ask>` (text values in
  double quotes) or `derived <name>: <type> role=level_value[,found] pos=N column=<stored column> group=G level=N
  missing=null|nan|none`.
- A name made of letters, digits, `_`, `.`, and `-` or `+` after the first character is written bare; any other
  name is in double quotes with `\\`, `\"` and `\xHH` escapes.
- A column may only refer to a column on an earlier line: the line order is the storage order. After parsing, the plan must satisfy the schema rules
  of 3.4 exactly as a header must; `aura_plan_parse` fails with `AURA_ERR_PLAN` and names the line.

`aura_plan_parse` accepts exactly what `aura_plan_text` writes (and comments, blank lines, fields in any
order); `aura_plan_text(aura_plan_parse(text))` is `text` for every text `aura_plan_text` wrote.

**Writing with a saved plan** (`AuraWriteOptions.plan`, Python `plan=`, Rust `WriteOptions::plan`, CLI
`aura write --plan`). The writer checks at its first batch that the plan names exactly the table's columns with
exactly their logical types (in any order of the caller's columns; the file keeps the caller's order) and
fails with `AURA_ERR_PLAN` naming the first column that differs. It then writes the header from the plan and
discovers nothing: kind, scale, text form, stored order, time column, predictors, forms and contexts are the
plan's; block size and profile are the plan's. Two flags are widened from the table so that no value can be
lost whatever the data: `NULLABLE` is set when the first block has a null or more rows may follow, and
`EXCEPTIONS` when a value of the first block is off the plan's decimal scale (or beyond int64 for a wide
decimal) or more rows may follow (`OMIT_WHEN_ZERO` and `SHIFT_M1` are dropped from a column that gains
`EXCEPTIONS`, 3.4). For the table the plan was exported from both are already the plan's, so the file is the
same, byte for byte. The writer refuses (`AURA_ERR_PLAN`) a plan that a table writer cannot make safe for any
data: `omit_when_zero` on a text column (the text of the rows it omits would be lost, 4.5), a float time
column at a decimal scale (a time column takes no exceptions, 3.4), and book columns in a table plan.

**A book's plan** (a plan with groups and derived columns) carries the book decision, not the coding. Its
roles are taken as stated, whoever decided them when the plan's file was written: the time column (or that
there is none), the side with the two values that mean bid and ask (the derived column's `values`), the price,
the quantity, the snapshot flag (or that there is none), the message and level columns; a plan with derived
level columns folds a wide snapshot table (7.9). The table must have the plan's columns, the derived ones
included and the hidden ones not, by name and type. The file is a book whatever the write call says (as a
table's plan gives a table whatever the call says about a book or a fold), and the
book's rules hold as for stated roles (a value that is not one of the two side values, a negative quantity:
an error, nothing written). The book's columns are coded as the plan says: every column but the time, the
price and the quantity takes the plan's kind, scale, flags, predictor, references and context
(as a table's saved plan, a value off its grid is an exception); the time, the price and the quantity take a
scale of the plan only when every value is exact at it (a book stores them exactly; a smaller scale or another
kind is an error), and their predictor and context are the book's own (`step`; `ladder` with `depth8`;
`state` with `depth8`): a plan that says otherwise is an error, never ignored. A reference the book does not
store before its column is an error. The found marks of the roles (3.3) and the book flags are the plan's, so
the plan's own table gives the plan's file, byte for byte, with one exception: a flat book written with a saved
plan is coded as its rows arrive (7.9), so when it has more rows than the sample of 7.9 it takes `NULLABLE` and
`EXCEPTIONS` as a streamed book does; the plan of a book that was held whole (roles found from all its rows) and
that has more rows than that sample then gives the same rows read back the same, in a file that is not byte for
byte the plan's. Block size and profile are the plan's.

**A wrong plan costs size, never data.** Every predictor is verified by the encoder per block or codes a
residual that is exact whatever the reference holds (5.1); a scale that does not fit a value sends it to the
exception section (4.6); a text form that does not fit a string sends it there too (1.6); a `FOLLOW` whose
column does not follow its reference falls back per block (4.3). `python/tests/test_plans.py` writes every
kind of wrong plan and wrong relation and reads each file back bit for bit.

**Stated relations** (`AuraWriteOptions.relations`, Python `relations=` / `key=`, Rust `WriteOptions::predict`,
`plain`, `scale`, `key`, CLI `--key`). Per column the caller may state: `AURA_REL_TIME` (it is the time column),
`AURA_REL_SCALE` (a float column's decimal scale), `AURA_REL_PLAIN` (store it as it is: raw float bits, dictionary
text, `RAW`, no context), `AURA_REL_KEY` (Format 1.2: record per-block key statistics in the block directory; for a
text column this keeps dictionary storage instead of a text form) or `AURA_REL_PREDICT` (a predictor of 5.1 other
than `LADDER` and `STATE`, with its reference columns by name). A stated predictor is taken as given: the planner only chooses its form (`FLOAT_EXPR`'s
expression, `FOLLOW`'s form) and its context, the column is stored after its references, and the planner's
own reordering of columns (5.4) is skipped. References in a circle, a predictor that the column's type or its
references' kinds cannot carry (3.4), and a second predictor for a column fail at open or at the first batch
with `AURA_ERR_PLAN` naming the relation. Precedence: a saved plan, then stated relations, then discovery; with
a saved plan the relations are not used.

**No discovery** (`AURA_W_NO_DISCOVER`, Python `discover=False`, CLI `--no-discover`). Columns without a
stated relation are stored plain, in the caller's order; the time column is still chosen (1.3). Discovery is
on by default: the default of the core and of every binding is the one definition `AURA_W_DEFAULT_FLAGS` in
`csrc/aura.h` (a binding passes a flag only when its caller chose), and `AURA_W_DISCOVER` (`discover=True`,
`--discover`) asks for discovery whatever the default is.

**What discovery found** (`aura_writer_suggest`, Python `aura.suggest`, CLI `aura suggest`): the plan text,
then `#` comment lines, one per column: its predictor with its references and form, its context, the bytes per
row of that choice on the planner's sample (for a column that reads another column or has a context, the bytes
per row that saves against the column coded from its own history; the planner's pricing, 5.4), and the
instructions per row the predictor's form and the context add to a read (the planner's decode-work table, 5.4). For a book it also lists the roles (7.9), each with who decided it (`found` by the writer,
`stated` by the caller). A plain table written without a time column gets a `# time:` line that says so and
names the columns that would qualify if stated (no nulls, values that rise as in 7.9 item 1). The whole text is
a valid plan text. A book that is not one of levels gets a `# book:` line with the notes area's `book` text
(3.1.1).

---

## 6. Lane encodings

### 6.1 Integer lane framing and special codes

An integer lane (`enc_lane_int`, `dec_lane_int_ex`) is:

```text
uv byte_len
payload (byte_len bytes): u8 mode, then the mode's body
```

The body must use the payload exactly. A lane decodes to `n` items. Each item is either a normal `int64`
value or, when the lane is allowed `n_spec` special codes, one of the specials `1 .. n_spec` (with value
0). Which columns allow specials, and how many, is fixed by the context of the lane (sections 4 and 7). The
mode is chosen by the writer; a reader must accept every mode the context allows.

| Mode | Name | Body |
|---:|---|---|
| 0 | `L_EMPTY` | empty; only valid when `n == 0` (and `n == 0` requires this mode) |
| 1 | `L_CONST` | `u8 sp`; if `sp == 0`, `sv v`. All `n` items are the value `v` (`sp == 0`) or the special `sp` (`1 <= sp <= n_spec`) |
| 2 | `L_SPARSE` | 6.2 |
| 3 | `L_BYTES16` | only in `BYTES16` payloads, 6.5 |
| 4 | `L_RAW64` | 6.10 |
| 5 | `L_CDE` | 6.3 |
| 6 | `L_RLE` | 6.8; never inside another lane |
| 7 | `L_SPLIT` | 6.9; never inside another lane |

### 6.2 `L_SPARSE`

```text
u8 nc                    1 ..= 8
sv default[nc]
uv n_exc                 <= n
n_exc times: uv gap, sv value
```

Every item starts as `default[ctx[i]]` (or `default[0]` when `nc == 1`; when `nc > 1` the lane must have
contexts and every `ctx[i] < nc`). Exceptions follow in increasing row order: exception `e` is at row
`prev + 1 + gap` (with `prev = -1` before the first), which must be `< n`, and replaces that item with
`value`. `L_SPARSE` carries no special codes. The writer uses it when fewer than 1 in 64 items differ from
the most common value of their context, with `nc` equal to the lane's context count when that is 2..8.

### 6.3 `L_CDE` (dictionary, escape, copy)

```text
u8  cflags
u8  nsp                  only if cflags & CF_SENTINEL; 1 ..= n_spec
uv  g                    1 ..= 2^63 - 1, common divisor
uv  K                    dictionary entries, <= 256 (the writer uses <= 128)
K x (uv if CF_UNSIGNED else sv) dict_value
uv  E                    escape classes, <= 512
E x u16 class
u8  coder                6.4
coder body
uv  raw_len              must equal the bytes left in the lane
raw_len bytes            escape bit stream (2.3)
```

`cflags`:

| Bit | Name | Meaning |
|---|---|---|
| `0x01` | `CF_UNSIGNED` | Dictionary values are `uv`; escape classes must have sign bit 0; values are reconstructed as unsigned. |
| `0x02` | `CF_SENTINEL` | `nsp` special codes occupy the first symbols. |
| `0x04` | `CF_DECIMAL` | Informational: the writer stripped trailing decimal zeros into escape classes. The reader does not consult it (the exponent is always read from the class). |
| `0x08` | `CF_SUB2` | Informational: classes carry two mantissa bits. The reference writer always sets it; the reader does not consult it. |
| `0x10` | `CF_COPY` | Eight copy symbols follow the special codes. |

Symbols `0 .. S_tot - 1`, with `S_pre = nsp + (CF_COPY ? 8 : 0)` and `S_tot = S_pre + K + E`
(`1 <= S_tot <= 1024`, `CDE_SMAX`), mean:

| Symbol `s` | Item `i` |
|---|---|
| `s < nsp` | special code `s + 1` |
| `nsp <= s < S_pre` | copy: the same value as item `i - d`, `d = s - nsp + 1` (`1..8`, `d <= i` required) |
| `S_pre <= s < S_pre + K` | normal value `dict_value[s - S_pre] * g` (wrapping) |
| `S_pre + K <= s` | escape with class `class[s - S_pre - K]` |

An escape class (`cde_class`, `cde_unclass`) is a `u16`:

| Bits | Field |
|---|---|
| 0..6 | `bl`, bit length `0 ..= 64` |
| 7 | sign (0 positive, 1 negative) |
| 8..9 | `mant`, the two bits below the leading 1 |
| 10..14 | `e`, decimal exponent `0 ..= 18` |
| 15 | unused, written as 0 |

To decode an escape, read `nb = max(bl - 3, 0)` bits `raw` from the escape bit stream (items in order)
and form `u`: 0 if `bl == 0`; 1 if `bl == 1`; `2 | mant` if `bl == 2`; `((4 | mant) << nb) | raw` if
`bl >= 3`. The magnitude is `m = (u * 10^e * g) mod 2^64`. The value is `m` reinterpreted as `int64` when
`CF_UNSIGNED` is set, otherwise `m` or `-m` (wrapping) by the sign bit. A class with `bl > 64`, `e > 18`,
or a sign bit under `CF_UNSIGNED` is invalid, and a lane that lists one is corrupt whether or not an item
uses it. After all items, `ceil(bits_read / 8)` must equal `raw_len`.

Writer side (for reference): `g` is the GCD of the absolute normal values (1 if any is `INT64_MIN` or
there are none); dictionary values and escapes code `x / g`. Dictionary entries are ordered by descending
frequency. With `CF_DECIMAL` the writer divides an escape's `u` by 10 while it is a multiple of 10 (at
most 18 times) and records the count in `e`. Values with many different numbers of zeros
can need more than 192 classes this way; the writer then keeps fewer exponents, dropping first those that save the
fewest bits (a value with 7 zeros takes the largest exponent kept that is at most 7), or none when that is estimated
to be smaller. `CF_COPY` is considered for lanes of at least 128 items and
profiles other than `AURA_PROFILE_FAST`; a copy is the distance to the most recent earlier equal value,
if within 8, and the writer only copies from items that are not special codes (a copy of a special
item would read its value 0).

### 6.4 Symbol coders

The `coder` byte selects how the `n` symbols are stored:

| Value | Name | Body |
|---:|---|---|
| 0 | `CODER_SHUF32` | hot/cold split, below |
| 1 | `CODER_IL32` | one interleaved rANS stream over `S_tot` symbols (6.6), with the lane's contexts; `S_tot` within the limit of 6.6 for the stream's table log |
| 2 | `CODER_STATIC` | one byte-wise rANS stream over `S_tot` symbols (6.7), no contexts |
| 3 | (single symbol) | no body; valid only when `S_tot == 1`: every symbol is 0 |

`CODER_SHUF32` body:

```text
u8  H                    1 ..= 15, H < S_tot
IL32 stream over H + 1 symbols, with the lane's contexts (6.6)
uv  ncold                <= n
if ncold > 0:
    u8 cold_coder        3 (only if S_tot - H == 1), 1 (IL32, no contexts) or 2 (static)
    cold stream of ncold symbols over S_tot - H symbols
```

In the hot stream, symbol `H` means "cold". The cold stream lists, in item order, `s - H` for every item
whose symbol `s >= H`. The number of hot symbols equal to `H` must be exactly `ncold`.

The reference writer uses `CODER_SHUF32` when `n >= 64`, `S_tot > 16`, the lane has at most 4 contexts,
and at most a quarter of the items fall outside the `H` hottest symbols (`H = 15` with one context, 3 with
2..4 contexts). Its hot stream always uses table log 11 (`SHUF_TL`). It uses `CODER_IL32` when
`n >= 64`, `S_tot <= 256` and the lane has at most 64 contexts; when `n >= 64`, `S_tot > 256` and the lane has
at most 64 contexts it writes both `CODER_IL32` (table log at most 11) and `CODER_STATIC` and keeps
`CODER_STATIC` only when it is smaller by more than its extra decode work is worth at the writer's rate (5.4: 25.6
instructions per item more than `CODER_IL32`, measured), else `CODER_IL32`; in the other cases `CODER_STATIC`. A cold stream of at least 64 symbols is chosen the same way
(without contexts). These choices are not part of the format.

### 6.5 `L_BYTES16`

Inside a `BYTES16` payload (4.4), after the optional null lane, the values are coded as (`enc_lane_bytes16`,
`dec_lane_bytes16`):

```text
u8 tag                   0 (L_EMPTY, only for n == 0) or 3 (L_BYTES16, only for n > 0)
u8 mode                  0 = raw, 1 = masked
mode 0: 16 * n bytes, the values in row order
mode 1: u64 mask_lo, u64 mask_hi, u64 tmpl_lo, u64 tmpl_hi,
        then ceil(n * F / 8) bytes of packed bits, F = popcount(~mask_lo) + popcount(~mask_hi)
```

A 16-byte value is read as two little-endian words: `lo` = bytes 0..7, `hi` = bytes 8..15. In mode 1 a
set mask bit means that bit is the same in every row; `tmpl` holds those bits (and zeros elsewhere). For
each row, in order, the bit stream (2.3) holds `popcount(~mask_lo)` bits for `lo`, then
`popcount(~mask_hi)` bits for `hi`; they are deposited into the clear mask positions from the lowest bit
position upward (as `_pdep_u64`) and ORed with `tmpl`. The `BYTES16` payload must be consumed exactly.

The writer picks mode 0 when fewer than 6 bits are shared or the masked form would not be smaller.

### 6.6 `CODER_IL32`: 32-way interleaved rANS

Used by `enc_rans_il32` and `dec_rans_il32`. Parameters: alphabet size `S` (`1 ..= min(1024, 2^(32 - 2 tl))`:
at most 256 symbols at table log 12, at most 1024 at table log 9 to 11), context count
`nct` (the lane's context count if it has more than one, else 1; at most 64).
The alphabet limit lets a reader keep a table slot's symbol, frequency and offset in one 32-bit word
(`symbol << 2 tl | (f - 1) << tl | offset`, the reference reader's table); a stream with a larger `S` for its
table log is corrupt.

Stream layout:

```text
u8  tl                    table log, 9 ..= 12; total frequency T = 2^tl
nct frequency tables      one per context c = 0 .. nct-1 (format below), each summing to T or unused
32 x u32 X[0..31]         final encoder states
4 x uv nw[0..3]           word counts of the four word streams
4 word streams            stream q: nw[q] little-endian u16 words
```

Frequency table (`write_freq_table`, `read_freq_table`), for `S` symbols:

| First byte | Meaning | Rest |
|---:|---|---|
| 0 | context unused | nothing; all frequencies 0 |
| 1 | dense | `S` times `uv f[s]` (each `<= T`) |
| 2 | sparse | `uv nz` (`1 ..= S`), then `nz` times `uv gap`, `uv f` (`1 <= f <= T`); symbol = previous symbol + 1 + gap, starting from -1, `< S` |

A used table's frequencies must sum to exactly `T`. Cumulative frequencies are `C[s] = f[0] + ... + f[s-1]`.
Every context that occurs in the lane must have a used table; context 0 must be used when `n` is not a
multiple of 32.

Decoding: let `n2 = ceil(n / 32) * 32`. Items `n .. n2-1` are padding: they use context 0 and their
symbols are discarded. State `k` (0..31) handles rows `k, k + 32, k + 64, ...`, and draws its words from
stream `k / 8` (integer division). Process rows in groups of 32, and inside a group states `k = 0..31` in
order:

```text
for base in 0, 32, 64, ... < n2:
    for k in 0 .. 31:
        row  = base + k
        c    = (nct > 1 and row < n) ? ctx[row] : 0
        slot = X[k] & (T - 1)
        s    = the symbol with C_c[s] <= slot < C_c[s] + f_c[s]
        X[k] = f_c[s] * (X[k] >> tl) + slot - C_c[s]
        if X[k] < 2^16:
            X[k] = (X[k] << 16) | next u16 word of stream k / 8
        symbol[row] = s
```

At the end every word stream must be consumed exactly and every `X[k]` must equal `2^16`.

Encoding (for reference): states start at `2^16`; rows are encoded from `n2 - 1` down to 0, padding rows
with the most frequent symbol of context 0. Before encoding symbol `s` with frequency `f` into state
`x`: if `x >= f << (32 - tl)`, emit the low 16 bits of `x` to the front of stream `k / 8` and shift `x`
right by 16. Then `x = ((x / f) << tl) + (x % f) + C[s]`. Frequencies are counts scaled to `T` by
`quantize_freqs` (every symbol that occurs gets at least 1).

### 6.7 `CODER_STATIC`: byte-wise rANS

Used by `enc_rans_static` and `dec_rans_static`, for `S <= 1024` symbols and no contexts:

```text
frequency table          as in 6.6, with T = 2^15 (STATIC_L = 15); must be used (not 0)
uv  blen                 >= 4
blen bytes:              u32 initial state x, then renormalisation bytes
```

Decoding:

```text
x = first 4 bytes (little-endian); p = 4
repeat n times:
    slot = x & 0x7FFF
    s    = the symbol with C[s] <= slot < C[s] + f[s]
    x    = f[s] * (x >> 15) + slot - C[s]
    while x < 2^23: x = (x << 8) | byte[p]; p += 1
    output s
```

At the end `p` must equal `blen` and `x` must equal `2^23`. (Encoder: state starts at `2^23`; symbols are
encoded from last to first; before each one, while `x >= f << 16`, emit the low byte of `x` to the front
and shift right by 8; then `x = ((x / f) << 15) + (x % f) + C[s]`; finally the state is prepended as
4 bytes.)

### 6.8 `L_RLE`: runs

```text
uv  R                    1 ..= n
lane run_value[R]        6.1, with the lane's specials (n_spec); no contexts
lane run_len_m1[R]       6.1, no specials, no contexts; each >= 0
```

Both inner lanes are complete integer lanes (`uv byte_len`, mode, body) of `R` items, and must use modes 0
to 5: a reader refuses `L_RLE` inside `L_RLE`. Run `j` repeats `run_value[j]` (a normal value or a
special) `run_len_m1[j] + 1` times; the runs fill the `n` items in order, so with `pos` items filled before
run `j`, `run_len_m1[j] < n - pos`, and after the last run `pos == n`. The outer lane's contexts, if any,
are not used.

The writer considers `L_RLE` when `n >= 32` and the lane has `R <= n / 2` runs (an item and its
predecessor are in one run when both carry the same special, or both are normal with the same value), and
writes it only when it is strictly smaller than the `L_CDE` encoding of the same items.

### 6.9 `L_SPLIT`: IEEE bit patterns

```text
u8  B                    23 or 52
lane hi[n]               6.1, no specials, the outer lane's contexts; each hi < 2^(64 - B)
ceil(n * B / 8) bytes    the low B bits of every item, LSB-first (item i at bit i * B)
```

Item `i` is `(hi[i] << B) | low_i` as a 64-bit pattern. The inner lane uses modes 0 to 5, the low bits
fill the rest of the payload exactly, and the lane carries no specials (a reader that passes specials gets
all zero). Bit patterns of floats (an `F32` column, raw doubles) have a sign and exponent
worth a few bits and a mantissa that is close to random: this codes the first and stores the second as is.

The writer considers `L_SPLIT` for a lane of `n >= 64` items without specials when the OR of all items
has bit length 30 to 32 and no item is negative (`B = 23`, float32 patterns), or bit length 61 to 64
(`B = 52`), and writes it only when it is strictly smaller than both `L_CDE` and, if considered, `L_RLE`.

### 6.10 `L_RAW64`: verbatim 64-bit items

```text
u8  has_spec              0 or 1 (1 requires n_spec >= 1)
8 * n bytes               vals[0..n) in little-endian two's-complement order (0 where spec[i] != 0)
if has_spec == 1:
    n bytes               spec[0..n), each 0 ..= n_spec
```

The payload must be consumed exactly (`2 + 8 * n` bytes when `has_spec == 0`, `2 + 9 * n` bytes when
`has_spec == 1`). `L_RAW64` may appear both at top level and inside `L_RLE` or `L_SPLIT`. The writer
emits `L_RAW64` as a zero-overhead verbatim fallback whenever an `L_CDE` lane would exceed the verbatim
size or hit an internal symbol/escape-class limit.

---

## 7. Order books

### 7.1 The book type and its columns

`key_mode` in the header is the *book type*. `AURA_KEY_NONE` (0): the file holds no book. `AURA_KEY_GROUP_PRICE`
(1): an L2 price-level book, in which each child row of a message is an update of one price level of one group:
its `LADDER` column holds the price (ticks), its `STATE` columns the values of that level after the update (the
first one, `ST[0]`, is the quantity: a level *rests* while that value is above 0). Groups 0 and 1 are the two
sides of a book: group 0 the bids (best = highest resting price), group 1 the asks (best = lowest). Further
groups are allowed and are replayed the same way; they have no best price and no depth view. Other book types
(order by order) can be added as new values of this byte.

A schema with a `LADDER` column has book type 1 and `num_groups >= 1`; every `STATE` column has the `LADDER`
column as `ref_a` (3.4). Nothing in a block is stored relative to the book: a block's prices decode from its own
bytes (7.4, 7.5), and the book is needed only to rebuild the `STATE` values (7.6) and for the depth view (7.8).

### 7.2 Rules of the book-event stream

The core codes what it is given, message by message and row by row, and keeps every update (nothing is dropped
or merged). The book input (7.9) turns a caller's table into this stream by these rules, for every binding.

- **Messages.** A message is one parent row. A flat table of updates (one row per level) is cut into messages
  wherever the time, the snapshot flag (a null flag is different from false) or any message column changes,
  and wherever the side goes from ask back to bid; inside a message the bids come first, then the asks, each in
  the order given. A row whose price is null (its side, its quantity and its level columns null too) is a message
  of its own without levels: an update that changes no level, or, with the snapshot flag, an empty snapshot,
  which empties the book (7.7).
- **Which snapshot message clears the book.** A message whose `SNAP_CLEAR` value is non-zero replaces the book
  (7.7). A snapshot that a feed sends as a run of several snapshot messages with the same time clears the book
  once: only the first message of such a run has a non-zero `SNAP_CLEAR` value (the book input stores the flag
  the caller gave as a column of its own and this one as the hidden clear flag of 7.9).
- **A level listed twice.** Rows apply in order, so when a message lists one level twice the later row is the
  level's value after the message; both rows are stored and read back. In a snapshot a level listed twice is
  one listed level. In a wide table (one price and one quantity column per level and side) a price that appears
  in two level columns of a row is the same: the later column wins, and a level with quantity 0 does not rest.

### 7.3 Groups and their direction

For group `g`, `dir(g)` is its direction from the header, and if that is 0, `-1` for group 0 when
`num_groups >= 2`, else `+1`. A negative direction means prices fall along the group's rows of a message (bids
listed best first), a positive one that they rise (asks).

### 7.4 The level table and the starting book

Every block of a book has a *level table*: per group, the distinct prices that the group's rows of the block
use, together with the prices of the group's levels that rest at the start of the block (its starting book),
sorted ascending. The *price level number* of a price is its rank in the table: group 0's prices are numbers
`0 .. cnt[0]-1`, group 1's follow from `off[1] = cnt[0]`, and so on (`off[g] = cnt[0] + ... + cnt[g-1]`). The
two sides of a book therefore never share a level number. `T = off[G-1] + cnt[G-1]` is the size of the table
(`G = num_groups`). The book section of a block (4.2):

```text
book :=
  u8 level_mode                (2 or 3: how the LADDER lane codes level numbers, 7.5)
  u8 level_width               (16 if T <= 65536, else 32: the width of a level number in the reader)
  for g in 0 .. G-1:
      uv cnt[g]
      if cnt[g] > 0:
          sv price[off[g]]                         the group's lowest price
          lane gap[0 .. cnt[g]-2]                  (cnt[g] - 1 items)
  for sc in 0 .. S-1:
      lane start_sc[0 .. T-1]                      the starting book of ST[sc], by level number
```

`price[off[g] + j] = price[off[g] + j - 1] + gap[j-1] + 1`, computed in two's complement; the prices of a group
are strictly increasing in signed order, so each sum stays below 2^63 when taken as an offset from `INT64_MIN`
(the reference reader checks this with the unsigned values `p + 2^63`: `gap + 1` is not 0 and does not pass
`2^64 - 1 - (p + 2^63)`). Level number `n` of the starting book has value `start_sc[n]` in state column `sc`
and previous value 0; a level that does not rest at the start of the block has 0 in every column. All of
these lanes have no contexts and no special codes. A block that starts the file has an empty starting book.

So that a few bytes cannot claim a huge table, `T <= C + min(child_before, 2^24)`, where `C` is the block's
child rows and `child_before` the child rows of the earlier blocks (3.7): every price of the table is a price
of one of the block's rows or of a level that rests from before, and at most `2^24` levels rest at the start of
a block (the reference writer refuses to write a block whose starting book is larger, `AURA_ERR_OVERFLOW`).
`level_width` must be the one `T` implies.

### 7.5 Level numbers (`LADDER`)

The lane of the `LADDER` column holds one residual per child row, with contexts (`DEPTH8`, 5.2). For group `g`
let `dir = dir(g)`. Each group keeps a *lead* level number, which at the start of every block is the best end of
its range: `off[g] + cnt[g] - 1` when `dir < 0`, `off[g]` otherwise. For the rows `n[0 .. cnt-1]` (level
numbers) and residuals `r[0 .. cnt-1]` of group `g` in message `m`:

- First row (both modes): `n[0] = lead - r[0]` if `dir < 0`, else `lead + r[0]`; then `lead = n[0]`.
- Later rows, mode 2: `n[k] = n[k-1] - (r[k] + 1)` if `dir < 0`, else `n[k-1] + (r[k] + 1)`. A message that
  lists consecutive levels of the table, in its direction, has residual 0 on every later row; the level
  numbers of a run are a running sum.
- Later rows, mode 3: `n[k] = n[k-1] - (r[k] + G)` if `dir < 0`, else `n[k-1] + (r[k] + G)`, where `G` is
  `prev_gap(n[k-1])`: let `R` be the level numbers of the rows of group `g` in the most recent earlier message of
  this block that has rows of group `g` (none in the block's first such message); `prev_gap(q)` is the distance
  from `q` to the nearest number of `R` strictly beyond `q` in the group's direction (`q - x` for the largest
  `x < q` if `dir < 0`, `x - q` for the smallest `x > q` otherwise), or 1 if there is none. A snapshot that lists
  the levels it listed before, in order, gets residual 0 on every later row.

All arithmetic wraps. Every row's level number must lie in its group's range `off[g] .. off[g] + cnt[g] - 1`; a
block with any other number is damaged (the reference reader checks every row once per block, before any loop
uses the numbers, `book_lvl_check`). The row's price is `price[n]`. The writer codes the block's level numbers
in both modes with the lane coder and keeps the shorter lane (mode 2 when they are equal); that choice is not
part of the format.

### 7.6 `STATE` values and the replay

Each `STATE` column `ST[sc]` keeps, per level number of the block, a current value `cur` and a previous value
`prv`, set from the starting book (7.4). The lane of `ST[sc]` has 3 special codes. For a child row with level
number `n`, true value `v`, `cur = cur_sc[n]` and `prv = prv_sc[n]`, the writer emits:

| Case (checked in this order) | Item | Update |
|---|---|---|
| `v == 0` | special 1, wipe | `prv = cur`, `cur = 0` |
| `v == cur` | special 3, same | none |
| `prv != 0` and `v == prv` | special 2, undo | `prv = cur`, `cur = v` |
| otherwise | normal value `v - cur` (delta) | `prv = cur`, `cur = v` |

The reader rebuilds `v` as 0 (special 1), `prv` (special 2), `cur` (special 3) or `cur + r` (normal `r`), and
updates the level the same way: for every item except special 3, `prv = cur` and `cur = v`. The rows are applied
in order, message by message, with the snapshot rule of 7.7 after each snapshot message. Nothing is carried from
one block to the next except the starting book: the writer's book after a block is the levels whose `cur` of
`ST[0]` is above 0, with their current values, and the next block starts from it (previous values 0).

Decoding the `STATE` columns needs the `LADDER` column's level numbers and, since a snapshot clears a level in
every state column where `ST[0]` rests, all `STATE` columns together (`compute_deps_masks`). The `LADDER`
column decodes without them.

### 7.7 Snapshots (`SNAP_CLEAR`)

A message whose `SNAP_CLEAR` column value is non-zero replaces the book. After all of its rows are applied, every
level that rests (`cur` of `ST[0]` above 0) and was not listed by a row of this message is cleared: in every
state column, `prv = cur` and `cur = 0`. This happens also when the message has no rows, so an empty snapshot
message empties the book. Levels that do not rest are left as they are.

### 7.8 Depth view

The depth view of `aura_read` derives a per-message view from the replay; it is not stored in the file. It needs a
`LADDER` column, a `STATE` column and book type 1. After each parent message (including its snapshot clearing),
for `depth` in `1..64`, it outputs the `depth` best resting levels of group 0 (highest prices first) and of
group 1 (lowest prices first): price = `price[n]`, quantity = `cur` of `ST[0]`. Missing levels are price
`INT64_MIN` and quantity 0, or NaN and 0.0 when floats are requested; float output divides prices by `10^scale`
of `L` and quantities by `10^scale` of `ST[0]`.

The reference reader decodes the sizes of every row first (7.6, 7.7, with the levels a snapshot cleared listed),
then applies them (the replay arrays of 11.3), keeping the best bid and the best ask as level numbers; it walks
the array of current values from them: what a view costs follows the depth and the empty level numbers it crosses in the
block's own table, never the number of resting levels.

In a book with gaps (7.10) the view gives every level of a message whose unknown flag is set as missing, and one
more column, `book_unknown`, with that flag of every message.

So that this view is never ambiguous, the reference writer (`aura_writer_write_batch`) refuses, in a
schema with book type 1, a `LADDER` value of `INT64_MIN` and a negative value in the first `STATE` column
(`AURA_ERR_ARGS`). The file format itself does not forbid them.

### 7.9 Book input: roles, messages and derived columns

A binding writes a book through the typed writer (1.5) with `AURA_W_BOOK`: the caller's table of level updates
(one row per level of one side) as ordinary typed columns, and the roles it knows as stated relations
(`AURA_REL_ROLE` with `AURA_ROLE_SIDE`, `_PRICE`, `_QTY`, `_SNAPSHOT`, `_MESSAGE`, `_LEVEL`; the time as
`AURA_REL_TIME`). The writer builds the book stream of 7.2 and stores, per column, its role (3.3). Nothing about the
book is metadata; a reader needs no binding convention.

**When the rows are coded.** When every role is stated (the time, or `AURA_W_NO_TIME`; the side, the price and the
quantity; the snapshot flag, or that there is none; and every other column as a `MESSAGE` or a `LEVEL` column), or
when a saved plan of a flat book is given, nothing is found from all the rows: the writer holds the first
`max(block_rows, 65536)` rows (the
sample of item 2 below), plans every column on them as 1.5 does for a streamed table (with rows to follow: `NULLABLE`
on every column but the time, the price and the quantity, `EXCEPTIONS` on decimal floats; message columns on the
messages of those rows, level columns on the rows, the price and the quantity at their smallest exact scale, the
stated one `AURA_REL_SCALE`, or the saved plan's scale), and from then on codes each message once the next one starts
(the message of the
last row given may go on in the next batch). It holds those rows and one message, whatever the batches; the same rows
give the same bytes however they were split, and every batch is checked as the first rows were (a later price or
quantity that is not exact at the planned scale is an error that names the scale to state). Otherwise the writer
holds every row until `aura_writer_finish` and decides there; it holds at most `2^30` values (rows times columns,
`BOOK_HOLD_VALUES`, a memory bound: 8 GiB as int64), and a batch that would pass that is refused before any of its
rows is read (`AURA_ERR_ARGS`, with what to state). A wide snapshot table (below) is held the same way.

**Roles nobody stated.** A book call (`AURA_W_BOOK`) states the roles it knows; the writer decides the others on
the whole table, from the types and values first and the names last (the name words are one table in `planner.c`,
general words only). A role neither the values nor the names decide is an error that names the candidates and
what to state; a book call never stores a plain table. `aura_writer_book_suggest` returns the same decision
without writing: per role the column, its evidence (stated, by values, by name) and the candidates of a role left
open. A role decided by the writer carries the found bit (`0x40`, 3.3; for a wide table, every role).

1. Time: the stated one, or none stated (`AURA_W_NO_TIME`); else the candidates: `TIMESTAMP` columns, integer
   or date columns without nulls that rise (fewer than one fall per two rises between rows) and float columns
   without nulls of finite values that never fall, rise at least once and hold a value with a fraction (seconds
   with fractions), judged on the
   sample of item 2. One candidate is the
   time; of several (or, with none, of the integer, date and timestamp columns without nulls), the one whose
   whole name is a time word (`ts`, `time`, `timestamp`, `datetime`, `date`, or a word ending in `time` or
   `timestamp`), else the one with such a word in its name, each when there is exactly one; else not decided.
   While the time is not decided, its candidates are not prices or quantities.
2. Side, price and quantity, together: a side candidate is a `BOOL`, integer, `STRING` or `BINARY` column without
   nulls that holds two values; a price candidate is a number column without nulls (integers, uint64 below 2^63,
   exact decimal floats, decimals within int64); a quantity candidate one whose values are all `>= 0`; judged on
   the first `max(block_rows, 65536)` rows (the default block; what is chosen is then checked on every row). An
   assignment (side, price, quantity) holds by the values when (a) the prices split the side's values: each row
   compared with the price of the latest row of the other side value (equal prices skipped), more of the
   comparisons of one value put it below, and more of the other's put it above, than a fair coin would, by more
   than three of its standard deviations (`k / 2 + 1.5 * sqrt(k)` of `k` comparisons), and (b) the book those
   three columns build stays uncrossed: of the rows after which both sides rest, most have the best bid below the
   best ask. Exactly one assignment that holds decides all three, unless its price column has two values and its
   side is a number (the side and the price could be read the other way round): then a side word or a price word
   in their names decides, else nothing does. Of several that hold, the one whose three columns all have their
   role's word (side `side`, `bid`, `ask`, `buy`, `sell`; price `price`, `px`; quantity `qty`, `size`, `amount`,
   `quantity`, `volume`, `sz`; stated columns count as the best match) and the best such match, when exactly
   one; of none, a side, a price and a quantity candidate each with its word, each when exactly one (a book of
   one side, a book that crosses throughout).
3. Which side value is bid: the stated pair; else text values that are a bid word (`bid`, `bids`, `b`, `buy`,
   `buys`) and an ask word (`ask`, `asks`, `a`, `sell`, `sells`, `s`, `offer`, `offers`), case-insensitive; else a
   `BOOL` column whose name has an ask word (`True` = ask) or a bid word (`True` = bid); else integers `0` and `1`
   (`0` = bid); else the prices as in 2 (the lower side is the bid). A one-valued side gives the other side the
   word `ask` or `bid` (text), or the other value of `0` / `1` (`BOOL`, integers). A side found by the prices whose
   values say the other way round is an error.
4. Snapshot flag: the candidates are the `BOOL` columns other than the side (a flag that is never true cannot be
   told from a column that is not the flag); one true on some row whose true messages hold more rows on average
   than its false ones (a snapshot lists whole sides; the messages cut as in 7.2 with it as one more message
   column) is the flag when it is the only one; of several (or, when none passes, of all candidates), the one
   with the word `snapshot`; no candidate: none (by the values); else not decided. `AURA_ROLE_SNAPSHOT` with no column states that there is none.

A plain write (neither `AURA_W_BOOK` nor `AURA_W_FOLD_SNAPSHOTS`) runs no role search and stores every table as
plain columns, a wide snapshot table included (its level columns are ordinary columns, read directly). The table view always gives back the caller's
table exactly; the depth view follows the roles the file holds, and stated roles are what guarantees it.

**What a book needs.** Side: no nulls, at most two values (or the two stated ones; others are refused), the bid
and ask values different and, for text, at most 63 bytes. Price and quantity: no nulls; integers, uint64 below
2^63, decimals within int64, or floats that are exact decimals (no NaN, infinity or `-0.0`); quantities `>= 0`.
Time: no nulls; not a decimal, time of day or duration. The one exception to "no nulls" is a message without
levels (7.2): a row whose price is null, with a null side and quantity and null level columns (anything else on
it is an error); the side, the price and the quantity must then be stated, since a column with nulls is not a
candidate for them. A book that has such a message gets `AURA_BOOK_EMPTY_ROWS` (3.2) and the version byte 12; a
writer that finds one only after it wrote the header writes the header again at finish (it differs in that byte,
the plan text leaves the flag out: it is a fact of the rows, not a coding a saved plan carries).

**Messages and columns.** Rows are cut into messages as 7.2 says (the time, the snapshot flag and the `MESSAGE`
columns are its message columns). Every other column but the side, price, quantity and `LEVEL` columns that is
constant within every message is stored once per message. Stored order: the time (`STEP`, no context), the
snapshot flag, the `MESSAGE` columns, the other message columns (caller's order), the clear flag (a `BOOL`
`SNAP_CLEAR` column named `_snapshot_start`, or `_snapshot_start_<k>` when the caller has that name, role `7` and
hidden, its position after the caller's columns; only with a snapshot flag, 7.2); then the price (`LADDER`, `DEPTH8`), the
quantity (`STATE` on the price, `DEPTH8`) and the other level columns (caller's order). Groups `bids` (direction
-1) and `asks` (+1), book type 1. Message columns are planned on their message rows, level columns on all rows
(1.5's representation step; no text form on the child axis), the price and the quantity at their smallest exact
decimal scale without exceptions, the time without exceptions; the planner (5.4) chooses the rest, without
reordering columns.

**Wide snapshot tables.** An opt-in: a typed write with `AURA_W_FOLD_SNAPSHOTS`, or with `AURA_W_BOOK` stating no
side, price or quantity, whose column names lay out one price and one quantity column per level and side is
folded into a book coded against the previous snapshot (smaller files; every read replays the book): names (lower case) of the form
`<side>[s][sep]<n><seps><word>` (`bid_0_price`, `bids[0].price`, `bid0px`) or `<side>[s][sep]<word>[sep]<n>`
(`bid_price_0`, `bp1`), side `bid`, `ask`, `b` or `a`, separators `[`, `]`, `.`, `_`, price words `price`, `px`,
`p`, quantity words `size`, `qty`, `amount`, `quantity`, `volume`, `vol`, `sz`, `q`, `s`, `v`; the first form that
covers, per side, at least 2 levels with consecutive numbers, each with one price and one quantity column, all
prices of one type and all quantities of one type (`FLOAT64` or `INT64`, held plainly). Its rows are held until
finish and folded when every missing level is null in price and quantity together (or, without any null, the
canonical NaN `0x7FF8000000000000` in both), missing only at the deep end of its side, the quantities `>= 0`, and
the present prices and quantities fit a book (as above; no price `INT64_MIN`); else, or when the columns do not lay
out such a table, the write is an error (never a plain table instead).
Then every row is a message: its other columns are message columns (in the caller's order; the time by 1.5's rule
among them), then a hidden `BOOL` `SNAP_CLEAR` column `is_snapshot` (role `7`, true on every row), and on the
child axis the present levels, bids then asks, best first, in a hidden price (`price`, role `2`) and quantity
(`qty`, role `3`) column of the level columns' types (names made free of the caller's with `_<k>`; positions
after the caller's).

**Derived columns.** A column of the caller's table that the book does not store as a column is a derived column,
listed in the header after the column descriptors (3.2):

| Field | Type | Meaning |
|---|---|---|
| `name` | `uv` length `1 ..= 63`, then the bytes | unique among all columns; no zero byte |
| `position` | `uv` | its place in the caller's table (3.4 rule 18) |
| type | | the logical type, its parameters and `hold`, as in 3.3 (no text form) |
| `role` | `u8` | `1` side, `8` level value; with bit `0x40` when found (3.3) |
| side: values | 2 times `uv` length `0 ..= 63`, then the bytes | the bid value, then the ask value, in the column's type: `BOOL` one byte `0` / `1`, integers 8 bytes little-endian, `STRING` / `BINARY` their bytes |
| level value: `column` | `u16` | the stored column it comes from: the price (role `2`) or the quantity (role `3`) |
| level value: `group` | `u8` | `0` bids, `1` asks |
| level value: `level` | `uv` | the level's number on its side, `0` the best, `< 2^26` |
| level value: `missing` | `u8` | a level a message does not have reads as `0` a null, `1` NaN (a float output; as ticks a null), `2` never (the table had every level: a message with fewer is damaged) |

Rules (checked by the writer and, before any use, by the reader; a file that breaks one is damaged): derived
columns only in a book with two groups; at most one side, of type `BOOL`, an integer type or `STRING` / `BINARY`,
with two different values that fit the type; no file with both a side and level values; a level value is of type
`INT64` or `FLOAT64`, held plainly; per side, the level values of the price and of the quantity column each name
the levels `0 .. L-1` once (the same `L`, at least 1).

**Reading.** The table view (11.5) gives the caller's table in its order: a book with a side gives its level rows,
the message columns repeated, and the side from each row's group (group 0 the bid value), and, with
`AURA_BOOK_EMPTY_ROWS`, one row for each message without levels where its level rows would be: its message columns,
and nulls in the side, the price, the quantity and the level columns (row numbers, `rows=`, the row filter and
time windows count it; `rows=` then takes ascending numbers, each once); a wide snapshot table
gives one row per message, every level column from its message's levels (a message with more levels on a side than
the table has columns is damaged). Hidden columns are not in the table view; the levels view lists every stored
column.

### 7.10 Gaps in the recording (Format 1.1)

A recorder that was down for a while lost the updates of that time, so the book it rebuilds after the gap is wrong
until the feed sends a snapshot. The caller states a `BOOL` column as the *gap flag* (`AURA_REL_ROLE` with
`AURA_ROLE_GAP`; Python `gap=`, Rust `Book::gap`), true on the first message after a gap. It is a message column and
a key of the message cut (7.2), stored with role `10`. The writer then

- sets the clear flag (the `SNAP_CLEAR` column, which a book with a gap flag has also without a snapshot flag) on
  every message whose gap flag is true, so the book is cleared there (7.7) and nothing of it is carried past the gap;
- stores a hidden `BOOL` column `_book_unknown` (role `11` with `0x80`, named free of the caller's names like the clear
  flag, its position after the caller's and after the clear flag's), true on the messages whose book is unknown:
  `unknown[m] = 0` when message `m` is a snapshot message (its snapshot flag true), else `1` when its gap flag is
  true, else `unknown[m - 1]` (`0` before the first message). So a message after a gap is unknown until the next
  snapshot message, and a book without a snapshot flag stays unknown after its first gap.

The unknown flag is stored per message, not derived from earlier blocks, so every block keeps decoding on its own
(1.4). Readers honour it: the depth view gives no levels for an unknown message and the flag as `book_unknown`
(7.8); the replay arrays (11.3) clear the book at a gap (the clear flag) and carry the flag with the message columns
(Python: `read(path, replay=True)["unknown"]`). A file with a gap flag gets the version byte 12.

---

## 8. String dictionaries

### 8.1 Interning

Each `STR` column has its own dictionary of byte strings, and so has each column with a text form: the texts of
its exception rows (1.6, 4.6), interned the same way. Strings are arbitrary bytes (NUL bytes and the
empty string included; UTF-8 by convention, not checked). The writer assigns ids densely in first-seen
order (`aura_writer_intern`): an equal string gets its existing id. At most `INT32_MAX` entries. Rows store
the id as an integer in the column's lanes.

On every row that is neither null nor absent (`OMIT_WHEN_ZERO` with a null or zero condition) the id must
be in `[0, count)`. A null or absent row stores a filled value (4.4) that must be in `[0, max(count, 1))`.
Both writer and reader check this. A column whose rows are all null can have `count = 0`.

### 8.2 Record format

One record per `STR` or text-form column, in column order, in the dictionary section (3.6):

| Field | Type | Meaning |
|---|---|---|
| `count` | `uv` | Entries; ids are `0 .. count-1`. A record with `count = 0` (an empty dictionary) ends here: it is this one byte |
| `total_bytes` | `uv` | Sum of the entry lengths |
| `body_len` | `uv` | Length of `body` |
| `body` | `body_len` bytes | Chunks (8.3) |
| `rec_crc32` | `u32` | CRC-32 of the record from `count` through the end of `body` |

### 8.3 Chunks and front coding

The entries, in id order, are split into chunks (`wdict_encode`, `rdict_decode`). The writer starts a new
chunk after 65,536 entries (`DICT_CHUNK_MAX`) or once the chunk's suffix bytes reach 4 MiB
(`DICT_CHUNK_BYTES`; 1 MiB in Aura 1.0: the size of a chunk is the writer's choice, a reader of either reads both),
or its entries, shared prefixes included, 64 MiB (`DICT_CHUNK_SPAN`).
A chunk:

| Field | Type | Meaning |
|---|---|---|
| `n` | `uv` | Entries in the chunk, `1 ..= 65536` and no more than are left |
| `byte_mode` | `u8` | `0` raw suffix bytes, `1` suffix bytes as differences, Format 1.1: `2` LZ sequences (below) |
| `prefix_len` | lane of `n` items | `P[j]`: bytes entry `j` shares with entry `j-1` |
| `len_delta` | lane of `n` items | `D[j] = len(j) - len(j-1)` |
| `suffix_bytes` | lane of `sum(len(j) - P[j])` items | the bytes `P[j] .. len(j)-1` of each entry, entry after entry |

Inside a chunk, entry `-1` is the empty string, so `P[0] = 0` and `D[0] = len(0)`. Entry `j` is the
first `P[j]` bytes of entry `j-1` followed by its suffix bytes. With `byte_mode = 0`, suffix byte `q` of
entry `j` is stored as its value. With `byte_mode = 1`, it is stored as
`e_j[q] - (q < len(j-1) ? e_{j-1}[q] : 0)`. The writer codes the suffix lane both ways and keeps the
shorter. All three lanes are integer lanes (section 6) without contexts or special codes; the writer does
not use copy symbols in them.

**Byte mode 2 (Format 1.1, version >= 12).** The chunk is not front coded (every `P[j]` is 0) and its bytes, the
entries one after the other (`sum(len(j))` bytes), are stored as LZ sequences instead of the suffix lane:

| Field | Type | Meaning |
|---|---|---|
| `nseq` | `uv` | sequences, at most `floor(bytes / 4)` |
| `ll` | lane of `nseq + 1` items | literal bytes before each sequence, and after the last one |
| `ml` | lane of `nseq` items | each sequence's match length minus 4 (`DICT_LZ_MIN`) |
| `of` | lane of `nseq` items | each sequence's offset code |
| `lit` | lane of `sum(ll)` items | the literal bytes, `0..255` |

The bytes are written in order: `ll[k]` literals, then `ml[k] + 4` bytes copied one by one from `o` bytes back
(so a copy may overlap what it writes: a run), then after the last sequence `ll[nseq]` literals. A copy reaches back
into every byte of the record written before it, in earlier chunks too. The offset `o` of code `c`: codes `0 .. 2`
take the offset `rep[c]` and move it to the front of `rep`; a code `c >= 3` is the offset `c - 2`, which goes to the
front (`rep[2] = rep[1]`, `rep[1] = rep[0]`). `rep` starts as `1, 4, 8` in every chunk. A reader refuses a negative
item, an offset of 0 or beyond the bytes written, a length or literal count beyond the chunk's bytes, and a chunk
whose sequences do not write exactly its bytes. The writer (`lz_encode_chunk`) finds matches with a hash chain over
the record (at most `LZ_WINDOW` = 16 MiB back, a memory bound of the writer) and parses as zstd's lazy parser does
(each candidate priced at 4 a byte copied less the bits of its offset code, a repeat offset about 1; a candidate one
or two bytes on taken when it gains more than a literal costs). A match from a new offset is at least 8 bytes long in
one parse of the chunk and at least 16 in another (`LZ_MIN_NEW`), and the smaller one is kept: a short match from far
away costs about what its bytes cost as literals and moves the repeat offsets away from where later matches are, so
text that repeats earlier entries field by field gains from the longer minimum. Byte mode 2 is kept for a chunk only
when it takes fewer bytes than byte modes 0 and 1; the `fast` profile does not try it. None of these choices is part
of the format. A file with a chunk of byte
mode 2 has the version byte 12 (the writer sets it at finish, when the dictionaries are coded, as for
`AURA_BOOK_EMPTY_ROWS`).

### 8.4 Compression bound and validation

At open the reader requires, for each record (`parse_aura_container`):

- `body_len` fits in the section, and the record and its CRC lie inside the section;
- `count <= 2^31 - 1` and `count <= floor(body_len / 8) * 65536` (a chunk takes at least 8 bytes,
  `DICT_MIN_CHUNK`);
- `total_bytes + 8 * count <= 2^26 + 4096 * body_len` (`DICT_SLACK`, `DICT_RATIO`), which bounds the memory
  a record can make the reader allocate; the writer refuses (`AURA_ERR_OVERFLOW`) a dictionary that breaks
  it;
- the records consume the section exactly.

When it decodes a record that is not empty (lazily, on first use), the reader requires that `rec_crc32` matches; that every
chunk has `1 <= n <= count - (entries so far)` and `byte_mode <= 1` (`<= 2` in a file of version >= 12, with the checks of
byte mode 2 in 8.3); that every length is `>= 0`, every
`P[j] <= min(len(j-1), len(j))`, the lengths never exceed what is left of `total_bytes` and add up to it
exactly; that every decoded byte is in `0..255`; and that the chunks consume `body` exactly.

The decoded dictionary is exposed in Arrow layout: `int64 offsets[count + 1]` with `offsets[0] = 0`, and
the concatenated bytes (`aura_file_str_dict`).

---

## 9. (removed)

Format versions 4 to 8 kept binding metadata in the header: logical types in an `aura:types` JSON entry (until
version 5, now fields of the column descriptions, 3.3) and an order book's layout in an `aura:book` JSON entry of
the Python binding (until version 8, now the roles and derived columns of 7.9). Metadata keys starting with `aura:`
stay reserved: the writer refuses them.

---

## 10. Versioning, compatibility and reader validation

The version byte is 11 (Format 1.0), 12 (Format 1.1), 13 (Format 1.2) or 14 (Format 1.3). A reader refuses any other value with
`AURA_ERR_VERSION`: files of versions 1 to 10 are not readable by this implementation and must be written again from
their source (re-encoded). Versions 12 to 14 extend version 11 with features used only when the data or caller
asks for them, so the writer gives each file the lowest version byte that covers its features (`schema_version`,
`writer_version`), and a reader refuses a file whose version byte is below what its features require (`AURA_ERR_CORRUPT`):

Format 1.1 (version >= 12):
- `book_flags` bit `0x04`, `AURA_BOOK_EMPTY_ROWS`: messages without levels are rows of the table (3.2, 7.9).
- the column roles `10` (gap flag) and `11` (unknown flag) of a book with gaps (3.3, 7.10).
- bit `0x80` of a column's or a derived column's `hold` byte: declared not null (3.3).
- byte mode 2 of a dictionary chunk: LZ sequences (8.3).

Format 1.2 (version >= 13):
- column flag `0x80` (`AURA_COL_KEY_STATS`): per-block key statistics (exact set or `[min, max]` range plus null
  flag) appended to each block directory entry (3.4, 3.7, 5.3, 11.7).

Format 1.3 (version >= 14):
- places columns: bit `0x80` of a `DECIMAL` type's width byte with the type's scale after the precision (3.3), the
  `places` byte of every block and the exception section of 4.7. A decimal type of more than 18 places is always one.

A saved plan (5.5) carries the version its coding needs, which a fact of the rows such as `AURA_BOOK_EMPTY_ROWS`
does not raise. Version 11 freezes Format 1.0 and adds the optional named attachments (3.8, the trailer's
`attach_dir_len`). Version 10
puts the 512-byte notes area after the prefix (3.1.1) and the plan text before the header (3.1.2), so the header
starts later and `header_len` and `header_crc32` cover the plan text and the header; the header gains the
`profile` byte (3.2) and the column description of a `FLOAT_EXPR` or `FOLLOW` column its `pred_param` byte (3.3).
Blocks, dictionaries, the block directory and the trailer are those of version 9. Version 9
moves order books into the core (7.9): every column description ends with its `role` (3.3, with the found bit
`0x40` for a role the writer found), the header lists the derived columns of a book and its `book_flags` after the
columns (3.2), and the `aura:book` JSON of the Python binding is gone. Version 8
lets a `CODER_IL32` stream hold up to 1024 symbols at table log 11 or below (6.6; version 7 allowed 256), so a
lane with more than 256 symbols can use the 32-way coder and its contexts. Version 7
adds the predictor `FOLLOW` (16, 5.1) with its seeds (4.3). Version 6
adds the `text_form` field to every column description (3.3), text stored as numbers (1.6) with its exception
section (4.6), and a dictionary record for every text-form column (3.6). Version 4
stores order books by price level number (section 7: a level table and a starting book by level number in every
block, level numbers in mode 2 or 3 chosen per block); version 3 coded prices against the book and had the
prefix flags `0x04` and `0x08`, which no longer exist. Version 5 adds the caller position, the logical type and
the holding hint to every column description, and makes column numbers (`num_columns` was already `u16`) two
bytes: `ts_column`, `ref_a`, `ref_b`, `ctx_column` and `cond_column` (3.2, 3.3). The reader accepts exactly one
version, and refuses a
prefix flags byte with a bit other than `0x01` and `0x02` set (`AURA_ERR_VERSION`).

A reader must reject (`AURA_ERR_CORRUPT` unless stated) a file that breaks any of the following. The
reference reader checks all of them.

Container:

- magic `"AURA"`; version 11 to 14 (`AURA_ERR_VERSION`), and no feature beyond the file's version byte; file length at least 560; no prefix flag beyond the two of
  3.1 (`AURA_ERR_VERSION`); `1 <= num_columns <= AURA_MAX_COLUMNS`;
  `528 + header_len + 32 <= file_len`;
- trailer magic `"AIX1"`, `528 + header_len <= dict_offset <= index_offset <= file_len - 32`,
  `attach_dir_len <= file_len - 32 - index_offset`;
- if `attach_dir_len > 0`: attachment directory of 3.8 well formed, `1 <= num_attachments <= 64`, unique UTF-8 names
  of `1..63` bytes without NUL, non-overlapping payloads inside `[blocks_end, dict_offset)`, memory-budget and length
  rules for known codecs, directory consumed exactly;
- the plan text's length inside `header_len`; `profile <= 2`; a `pred_param` in its range (3.3);
- never the notes area (3.1.1): no content of it is a reason to refuse the file;
- with verification: `header_crc32` and `footer_crc32` (`AURA_ERR_CRC`);
- header limits of 3.2 and 3.3, header consumed exactly, schema rules of 3.4 (the logical types, the roles and
  the derived columns of 7.9 included);
- dictionary records as in 8.4;
- directory: `num_blocks <= directory_bytes / (9 + (groups ? 1 : 0) + num_key_cols)`; for each entry
  `parent_rows <= block_target`; `child_rows <= max(4 * block_target, 262144)` when `parent_rows > 1`,
  `child_rows <= 2^26` (`AURA_MAX_MSG_LEVELS`) when `parent_rows == 1`, and `child_rows == 0` when
  `parent_rows == 0` (these are the blocks the reference writer can produce: it closes a block before a
  message that would take it over the level budget, and refuses a message with more than 2^26 levels);
  no overflow of the running row totals,
  `offset >= 528 + header_len`, `offset + byte_len <= dict_offset`; every per-block key-statistics record (3.7)
  well formed and within range (and within `[0, count)` for `STR` columns); the directory consumed exactly.

Block (when decoded):

- with verification, `block_crc32` (`AURA_ERR_CRC`);
- stored `P` and `C` equal the directory values; group counts non-negative and summing to `C` (checked
  whenever the counts are decoded, also when no child column is requested);
- every lane well formed as in section 6, with item counts as in sections 4, 5 and 7; seeds and flag
  bytes in range (`FLIP` seed `<= 1`, `omit_flags <= 2` and bit 0 only with `SHIFT_M1`,
  reference shifts within `-18 ..= 18`, `FLOAT_EXPR` expressions as in 4.3); null-lane items 0 or 1;
- a book's level section as in 7.4: `level_mode` 2 or 3, `level_width` the one the table size implies, the
  table size at most `C + min(child_before, 2^24)`, each group's prices strictly increasing without passing
  `INT64_MAX`; every row's level number inside its group's range (7.5);
- exception sections as in 4.6: `m <= n`, gaps non-negative, rows inside the block and not null, a
  third lane exactly for `INT64` columns without a text form; a text-form exception's id inside the column's
  dictionary; the `places` of a places column within `D - 38 ..= D` (4.7);
- the block consumed exactly;
- `STR` ids in range (8.1);
- the values of an `INT64` column whose logical type is narrower fit that type: `INT8`, `INT16`, `INT32`,
  `DATE32`, `TIME32` their signed range, `UINT8`, `UINT16`, `UINT32` and `FLOAT16` (bit patterns) their
  unsigned range, on every row of the block (the typed writer stores 0 under a null).

The reference reader does not check that the two defined prefix flag bits agree with the header, that a
starting book holds only levels that rest, the
order and contiguity of blocks, or `parent_rows >= 1`. Other readers should not depend on any of them.

---

## 11. Reference reader outputs (not stored in the file)

How the C core hands decoded values to a caller. None of this changes the bytes of a file.

### 11.1 Output buffers

`aura_file_read_blocks` writes each requested column into the caller's buffer (`AuraColOut`): `int64` values, or
doubles for a scaled or raw-float column when `out_is_f64` asks for them (`AURA_OUT_F64`, any of the low six
bits), bytes `0` / `1` for `BOOL`, 16 bytes for `BYTES16`, `int32` dictionary ids for `STR`, and a null byte
per row (`1` = null). With `AURA_OUT_BITMAP_VALS` a `BOOL` column is written as an LSB-first bitmap (row `r` is
bit `r & 7` of byte `r >> 3`, the Arrow layout), and with `AURA_OUT_BITMAP_NULLS` the nulls as an LSB-first
validity bitmap (`1` = valid) whose unused bits in the last byte are `1`. A bitmap is written in whole bytes,
so it is allowed only when every block of the range but the last holds a multiple of 8 rows on the column's
axis; otherwise the read fails with `AURA_ERR_ARGS`.

### 11.2 Text

`aura_read` writes the text of a text column as Arrow offsets (`int32` or `int64`) and bytes from what the decode
gave: the strings of `STR` ids, and for a column with a text form the formatted values and, on exception rows, the
dictionary entries (1.6). `aura_scan_*` decodes the blocks ahead of the caller on worker threads, into a ring of
one block buffer per worker plus two, and hands them out in block order.

### 11.3 Replay arrays

`aura_file_read_replay` decodes book blocks into replay arrays (per row a level number and the size after the
row, per block the price of every level number, the starting book and the snapshot clears), and
`aura_replay_book_*` replay them; the depth-1 view of 7.8 runs on the same arrays. A book with further `STATE`
columns (7.1) gives each of them as a further value of every level. The arrays exist only in memory and are
described in `docs/replay.md`.

### 11.4 Instruction sets

One build of the reference implementation holds every instruction-set variant of its CPU family (x86-64:
`scalar`, `avx2`, `avx512`; arm64: `scalar`, `neon`) and uses the best one the CPU has, or the one the
`AURA_ISA` environment variable names; an unknown or unavailable name makes every file and writer open fail
with `AURA_ERR_ISA`. The variant never changes a byte written or a value read: every variant produces exactly
the output of the scalar C code (`python/tests/test_isa.py`, `tests/isa.rs`).

### 11.5 Typed results

`aura_read` is the read call of the bindings: it decodes the columns asked for (by name, in the order asked; all of
them in the caller's order by default; the columns they are coded from are decoded too) into stored form with
`aura_file_read_blocks`, then gives every column back in its logical type's own layout, in 64-byte aligned buffers
the result owns (`AuraResult`, `AuraArrayOut`), so a binding wraps them without a copy:

| Logical type | Values |
|---|---|
| `INT8` .. `UINT64`, `DATE32`, `TIME32` | the type's width (the lane narrowed; the reader has checked the range, 10) |
| `TIMESTAMP`, `DATE64`, `TIME64`, `DURATION` | `int64` |
| `FLOAT16`, `FLOAT32` stored as bits | the bit pattern in the type's width |
| `FLOAT32` at a decimal scale | the float, bit exact (a NaN keeps its payload: the narrowing is done on the bits) |
| `FLOAT64` | doubles; `AURA_OUT_TICKS`: the `int64` ticks of a column at a decimal scale without exceptions |
| `DECIMAL(w)` | `w` bytes two's complement (low word, high word, sign words); `AURA_OUT_DEC_F64`: doubles (4.6) |
| `BOOL` | an LSB-first bitmap, or bytes with `AURA_OUT_BOOL_BYTES` |
| `STRING`, `BINARY` | Arrow offsets (`int32` when the bytes fit `2^31 - 1` and the column was not held with large offsets, else `int64`) and bytes; with `AURA_OUT_TEXT_DICT` `int32` ids and the dictionary |
| `FIXED_BINARY(w)`, `UUID` | `w` (16) bytes per row |
| `NULL` | none (every row null) |

Validity is an Arrow bitmap (`1` = valid), or one byte per row (`1` = null) with `AURA_OUT_NULL_BYTES`, and absent
when the column holds no null. A text form (1.6) is formatted back to its text, exception rows from the column's
dictionary. `AURA_OUT_WIDE` (for bindings with only wide value types) gives every integer, date and time as `int64`
and the float bit lanes as the equal doubles. Views: the table (a book of level updates: its level rows with the
message columns repeated, the side rebuilt and the group of each row; a wide snapshot table: one row per message
with its level columns unfolded; never a hidden column, 7.9), the levels (the stored message and level columns
apart, the level counts per group) and the depth view of 7.8. A derived column's output names column
`num_columns + k` (derived column `k`). A scan of a book gives the levels view of each block, except for a wide
snapshot table: its table view. `where` filters the rows (11.7). `aura_scan_*` gives the same outputs one block at a time.

### 11.6 Time windows

`start` and `end` (`AuraValue`) bound the time column inclusively; the core turns them into values of the column's
own domain: integers for integer, date and timestamp columns (a bound between two of them rounded toward the range:
a start up, an end down; a bound beyond what the column can hold bounds nothing, or leaves nothing), doubles for
float columns (the smallest double at or above a start, the largest at or below an end). A moment (`AURA_V_TIME`
seconds and nanoseconds, or ISO 8601 text: `YYYY-MM-DD[(T| )HH:MM[:SS[.fraction]]][Z|(+|-)HH[[:]MM]]`, no zone
being UTC, fraction digits beyond the ninth dropped) counts the column's unit: a timestamp's, milliseconds for
`DATE64`, days for `DATE32`, and for a plain integer or float column the unit its values suggest (the smallest time
of the first block that has one: below `1e11` seconds, below `1e14` milliseconds, below `1e17` microseconds, else
nanoseconds; milliseconds when no block has one). A date alone (`AURA_V_DATE`, or `YYYY-MM-DD`) is its midnight as
a start and the whole day (everything before the next midnight) as an end. Blocks are chosen by the directory's
ranges in the column's order (1.3), rows by their decoded times; a null or NaN time is in no window.

### 11.7 Row filter

`where` (`AuraPredicate[]`) keeps the rows on which every predicate holds; a predicate holds when the row's value
equals one of its values. The caller gives each value in its own type (`AuraValue`); the core converts it once per
read against the column's logical type: integers take an integer, or an integral float or decimal text, in the
type's range; floats take any number, cast to the column's width (a value that overflows the width matches
nothing; NaN matches NaN rows; `-0.0` equals `0.0`); decimals take integers, decimal text, and floats as their
shortest decimal text, exact at the column's scale; timestamp, date, time and duration columns take their own
integer value, or a moment, a day or ISO 8601 text the column holds exactly (11.6's units); strings take text,
binary columns bytes, UUID and 16-byte fixed binary columns 16 bytes; bool columns a bool. Text is compared as the
bytes a read returns (a text form, 1.6, by its formatted text, so `"007"` does not match the stored number 7).
`AURA_V_NULL` matches null rows; a null row matches nothing else. A value of a kind the column cannot take is an
error (`AURA_ERR_TYPE`, text `where['<column>']: expected ...`). In a book's table view a predicate may name its
derived columns (7.9): the side, by the side's values, and a wide table's level columns, by their unfolded values
(a level a message does not have is null, or NaN where the table marked it so); a predicate on a level column
needs the table view. The filter columns are read first; the other columns are decoded only for the blocks that keep a row, and a scan
skips such blocks. When a filtered column carries `AURA_COL_KEY_STATS` (Format 1.2, 3.7), both `aura_read` and
`aura_scan` test every block's key statistics before reading or verifying that block: a block whose set or
`[min, max]` range and `has_null` flag cannot satisfy every predicate is skipped completely without reading,
verifying or decoding any of its bytes. Files without `AURA_COL_KEY_STATS` store no per-block filter statistics
besides the time ranges and filter as before.
