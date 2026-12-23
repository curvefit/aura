# One-Shot `aura port` and Byte-Exact `aura revert`

Aura v1.0 stores an optional named attachment called `source.revert` (section 3.8 of
`docs/SPEC.md`) so source files can be converted into compact, queryable `.aura` files with a
single command (`aura port`) and later restored with cryptographic verification (`aura revert`).
Normal readers skip the attachment section entirely with zero open-time overhead.

## Verification Tiers

| Tier | Source Formats | Revert Guarantee | Verified Hash |
| --- | --- | --- | --- |
| **Tier 1** | CSV / TSV; JSON / NDJSON (flat records and nested order-book feeds: Bybit `ob500`, Binance depth, Tardis book) | Byte-exact reconstruction of the original source file | SHA-256 of source bytes (`reconstructed == source` asserted on write and on revert) |
| **Tier 2** | Raw DBN (Databento Binary Encoding v1/v2/v3); Uncompressed Arrow IPC (File & Stream) | Byte-exact reconstruction of the original source file | SHA-256 of source bytes (`reconstructed == source` asserted on write and on revert) |
| **Tier 3a** | Compressed wrappers: `.csv.gz`, `.tsv.gz`, `.json.gz`, `.ndjson.gz`, `.csv.zst`, `.tsv.zst`, `.json.zst`, `.ndjson.zst`, `.dbn.zst`, `.zip` | Byte-exact reconstruction of the inner payload; outer archive SHA-256 recorded in metadata and attachment | SHA-256 of inner payload (asserted on write & revert); outer archive SHA-256 stored in `source.outer_sha256` |
| **Tier 3b** | Columnar formats: Parquet, `tparquet`, Vortex | Lossless schema- and metadata-preserving export via `aura revert --to parquet\|vortex` | Canonical content hash (`ACAN1` SHA-256) over logical schema, metadata, validity bitmaps, and column values |

## `source.revert` Attachment Schema (v1)

The attachment is stored under the exact name `source.revert` with codec `AURA_ATTACH_AUTO`
(typically compressed with Aura's native chunked rANS coder). All multi-byte integers are
little-endian; `uv` denotes an unsigned LEB128 varint.

### Envelope

```
0..4      magic            "SRVT" (0x53 0x52 0x56 0x54)
4         schema_ver       u8 = 1
5         source_kind      u8:
                             1 = CSV / TSV
                             2 = JSON / NDJSON (flat records)
                             3 = JSON / NDJSON (nested order book: Bybit ob500, Binance, Tardis)
                             4 = Raw DBN
                             5 = Uncompressed Arrow IPC (File or Stream)
                             6 = Lossless columnar (Parquet / tparquet / Vortex)
6         outer_kind       u8:
                             0 = none (uncompressed input)
                             1 = gzip (.gz)
                             2 = zstd (.zst)
                             3 = zip (.zip)
7         flags            u8:
                             bit 0 (0x01): has_outer_meta (set iff outer_kind != 0)
                             bit 1 (0x02): canonical_hash_only (set for source_kind == 6)
                             bits 2..7: reserved (must be 0)
8..40     payload_sha256   [u8; 32] (exact inner payload SHA-256 for kinds 1..5; ACAN1 hash for kind 6)
40..48    payload_bytes    u64 (inner payload byte length for kinds 1..5; 0 for kind 6)
```

When `flags & 0x01` is set (`outer_kind != 0`), the outer archive record follows immediately:

```
          outer_sha256     [u8; 32] (exact SHA-256 of outer .gz / .zst / .zip bytes)
          outer_bytes      u64      (byte length of outer archive)
          inner_name_len   uv
          inner_name       [u8; inner_name_len] (UTF-8 name inside archive or stripped stem)
```

Followed by the format-specific recipe and sparse exceptions stream:

```
          recipe_len       uv
          recipe_bytes     [u8; recipe_len]
          exceptions_len   uv
          exceptions_bytes [u8; exceptions_len]
```

### User Metadata Keys

In addition to the `source.revert` attachment, `aura port` records human-readable summary keys
in the `.aura` file's user metadata (visible in `aura info` without reading the attachment):

- `source.kind`: `"csv"`, `"tsv"`, `"ndjson"`, `"json"`, `"book-ndjson"`, `"dbn"`, `"arrow-ipc"`, `"parquet"`, `"tparquet"`, `"vortex"`
- `source.sha256`: 64-character lowercase hex `payload_sha256` (kinds 1..5)
- `source.canonical_sha256`: 64-character lowercase hex `ACAN1` hash (kind 6)
- `source.orig_sha256`: 64-character lowercase hex original file SHA-256 (kind 6)
- `source.outer`: `"gzip"`, `"zstd"`, or `"zip"` (when `outer_kind != 0`)
- `source.outer_sha256`: 64-character lowercase hex `outer_sha256` (when `outer_kind != 0`)
- `source.inner_name`: UTF-8 inner entry name (when `outer_kind != 0` and known)

## Per-Kind Recipe & Sparse Exception Formats

### Kind 1: CSV / TSV

**Recipe:**
```
delimiter: u8            (',', '\t', ';', '|', etc.)
quote_char: u8           ('"' or 0 if unquoted)
has_bom: u8              (0 or 1; 1 prepends EF BB BF)
line_ending: u8          (0 = "\n", 1 = "\r\n")
trailing_newline: u8     (0 or 1)
has_header: u8           (0 or 1)
header_line_len: uv      (verbatim raw header bytes without line ending, when has_header == 1)
header_line: [u8; ...]
num_cols: uv
for each column 0..num_cols:
  fmt_kind: u8           (0 = raw string, 1 = int decimal, 2 = float fixed(decimals),
                          3 = float trimmed(max_decimals, keep_dot0), 4 = float shortest,
                          5 = bool pair)
  fmt_arg0: u8           (decimals for kind 2/3)
  fmt_arg1: u8           (keep_dot0 flag for kind 3)
  quote_policy: u8       (0 = never, 1 = minimal, 2 = always)
  null_tok_len: uv + null_tok_bytes
  true_tok_len: uv + true_tok_bytes    (only when fmt_kind == 5)
  false_tok_len: uv + false_tok_bytes  (only when fmt_kind == 5)
```

**Exceptions:**
```
num_cell_exc: uv
for each cell exception (sorted by row, then col):
  row_delta: uv          (delta from previous exception's row)
  col_idx: uv
  raw_len: uv + raw_bytes  (verbatim raw cell bytes, including any quotes)
num_row_exc: uv
for each row exception (sorted by row; overrides full raw line + its own line ending):
  row_delta: uv
  raw_len: uv + raw_line_bytes (full line bytes including its terminator)
```

### Kind 2: Flat JSON / NDJSON

**Recipe:**
```
json_style: u8           (0 = NDJSON, 1 = JSON array)
has_bom: u8              (0 or 1)
prefix_len: uv + prefix_bytes
line_sep_len: uv + line_sep_bytes
suffix_len: uv + suffix_bytes
kv_sep_len: uv + kv_sep_bytes         (e.g. ":" or ": ")
item_sep_len: uv + item_sep_bytes     (e.g. "," or ", ")
num_cols: uv
for each column 0..num_cols:
  key_len: uv + key_bytes             (verbatim JSON object key text, without outer quotes)
  fmt_kind: u8                        (0 = int, 1 = float fixed, 2 = float trimmed, 3 = float shortest,
                                       4 = string, 5 = bool, 6 = raw JSON token)
  fmt_arg0: u8                        (decimals for 1/2)
  fmt_arg1: u8                        (keep_dot0 for 2)
  quoted: u8                          (1 if numeric/bool value is emitted as a JSON string, e.g. "42150.50")
  omit_if_null: u8                    (1 to omit key when value is null; 0 to emit null)
```

**Exceptions:**
```
num_cell_exc: uv
for each cell exception (sorted by row, then col):
  row_delta: uv
  col_idx: uv
  raw_len: uv + raw_json_value_bytes
num_line_exc: uv
for each line exception (sorted by row; overrides the entire JSON record bytes):
  row_delta: uv
  raw_len: uv + raw_record_bytes
```

### Kind 3: Nested Order-Book JSON / NDJSON (Bybit `ob500`, Binance, Tardis)

Each input line is a JSON order-book message with scalar fields (top-level and/or inside a nested
object such as `"data"`) plus bid and ask arrays (`"b"`/`"a"` or `"bids"`/`"asks"`) of `[price, qty]`
pairs. Aura stores one row per level update with a `msg_idx: i64` column, all message scalar
columns, `side: bool` (`false` = bid, `true` = ask), `price: f64`, and `qty: f64`.

**Recipe:**
```
has_bom: u8
line_sep_len: uv + line_sep_bytes
trailing_sep: u8
kv_sep_len: uv + kv_sep_bytes
item_sep_len: uv + item_sep_bytes
nested_key_len: uv + nested_key_bytes  (empty if bids/asks are top-level; e.g. "data" for Bybit)
bids_key_len: uv + bids_key_bytes      (e.g. "b" or "bids")
asks_key_len: uv + asks_key_bytes      (e.g. "a" or "asks")
level_quoted: u8                       (bit 0: price quoted as string, bit 1: qty quoted as string)
price_fmt: (fmt_kind: u8, arg0: u8, arg1: u8)
qty_fmt:   (fmt_kind: u8, arg0: u8, arg1: u8)
level_sep_len: uv + level_sep_bytes    (separator inside [px,qty], e.g. "," or ", ")
num_messages: uv                       (total input messages including empty messages)
num_top_slots: uv                      (ordered top-level JSON keys; slot_kind: 0=scalar col, 1=nested obj, 2=bids, 3=asks)
  for each slot: slot_kind: u8, key_len: uv + key_bytes, [if kind==0: col_idx: uv, fmt...]
num_nested_slots: uv                   (ordered keys inside nested object, when nested_key_len > 0)
  for each slot: slot_kind: u8 (0=scalar col, 2=bids, 3=asks), key_len: uv + key_bytes, [if kind==0: col_idx: uv, fmt...]
```

**Exceptions:**
```
num_empty_msgs: uv
for each empty message (0 bids and 0 asks; sorted by msg_idx):
  msg_idx_delta: uv
  raw_len: uv + raw_line_bytes
num_level_exc: uv
for each level formatting exception (sorted by level_row, then field):
  row_delta: uv
  field: u8              (0 = price token, 1 = qty token)
  raw_len: uv + raw_token_bytes
num_msg_exc: uv
for each full message line exception (sorted by msg_idx):
  msg_idx_delta: uv
  raw_len: uv + raw_line_bytes
```

### Kind 4: Raw DBN

**Recipe:**
```
dbn_layout: u8           (1 = Trades/MBP-0, 2 = MBO, 3 = MBP-1/TBBO, 4 = MBP-10, 5 = OHLCV, 6 = Generic)
has_ts_out: u8           (0 or 1: trailing 8-byte ts_out field per record)
default_len_words: u8    (default RecordHeader.length in 32-bit words)
default_rtype: u8        (default RecordHeader.rtype)
header_len: uv + raw_dbn_header_bytes (exact bytes 0 .. 8 + metadata.length)
```

**Exceptions:**
```
num_rec_exc: uv
for each record exception (sorted by row; overrides full raw record bytes):
  row_delta: uv
  raw_len: uv + raw_record_bytes
```

### Kind 5: Uncompressed Arrow IPC

**Recipe:**
```
is_file: u8              (1 = Arrow IPC File "ARROW1\0\0" .. footer .. "ARROW1", 0 = Arrow IPC Stream)
num_segments: uv         (ordered list of file/stream segments)
for each segment:
  seg_kind: u8
    0 = raw_bytes (header, Schema/DictionaryBatch message, RecordBatch metadata header, EOS, footer)
          len: uv + raw_bytes
    1 = record_batch_body
          batch_rows: uv
          body_len: uv
          num_buffers: uv
          for each buffer:
            col_idx: uv      (index into Aura table columns, or 0xFFFF for unmapped/dictionary buffer)
            buf_role: u8     (0 = validity bitmap, 1 = fixed values / bool bitmap, 2 = offsets32,
                              3 = offsets64, 4 = var data bytes, 5 = verbatim buffer)
            offset: uv       (byte offset within record batch body)
            length: uv       (byte length declared in Buffer metadata)
            [if buf_role == 5: raw_len: uv + raw_bytes]
```

**Exceptions:**
```
num_patch_exc: uv        (sparse byte patches for non-zero inter-buffer padding or unused validity trailing bits)
for each patch (sorted by batch_idx, then byte_offset):
  batch_idx: uv
  byte_offset: uv
  patch_len: uv + patch_bytes
```

### Kind 6: Lossless Columnar (Parquet / `tparquet` / Vortex)

**Recipe:**
```
orig_format_len: uv + orig_format_bytes   ("parquet", "tparquet", or "vortex")
orig_sha256: [u8; 32]                     (SHA-256 of the original columnar file)
orig_bytes: u64                           (byte length of the original columnar file)
arrow_schema_ipc_len: uv + arrow_schema_ipc_bytes (Arrow IPC Schema message preserving exact types & KV metadata)
nothing more, or:
num_lists: uv                             (the schema's list columns)
only when num_lists > 0:
groups: u8                                (groups of child rows: 1, or 2 for the sides of a book)
for each list column, in the schema's order:
  group: u8                               (0 or 1: the group its items are in)
  length_name: uv + bytes                 (the parent column with the number of items, null for a null list; empty: none)
  valid_name: uv + bytes                  (the child column that is false where a struct item is null; empty: none)
  num_items: uv                           (1, or the number of fields of a struct item)
  for each: item_name: uv + bytes         (the child column that holds them)
only when some metadata key is not in both the footer and the embedded Arrow schema with one value:
num_keys: uv                              (those keys, at least 1)
for each:
  key: uv + bytes
  place: u8                               (1 = only the footer, 2 = only the embedded schema, 3 = both, with two values)
  only when place == 3: value: uv + bytes (the embedded schema's; the saved schema has the footer's)
```

The saved schema holds the keys of both places. Without the last part a revert writes every key to both, which is also
right for a source without an embedded schema: Arrow takes the footer's keys for the schema's there.

The other columns of the source are the parent columns of the file ("Parquet: list columns" below).

**Exceptions:** empty (`0` bytes).

### Canonical Content Hash (`ACAN1`)

For Tier 3b columnar formats (Parquet, `tparquet`, Vortex), physical file bytes depend on encoder
version, page splits, and compression settings. Instead of hashing container bytes, `aura port`
and `aura revert --to parquet|vortex` verify the logical table using `ACAN1` (SHA-256):

1. Feed ASCII `"ACAN1"` (`5` bytes).
2. Feed `num_columns: u32` (LE) and `num_rows: u64` (LE).
3. Feed schema key-value metadata sorted ascending by `(key_bytes, val_bytes)`:
   `count: u32`, then for each entry `u32(key_len) || key || u32(val_len) || val`.
4. For each column `0..num_columns`:
   - `u32(name_len) || name_utf8`
   - `u32(type_str_len) || canonical_arrow_type_str` (e.g. `"int64"`, `"double"`, `"timestamp[ns, tz=UTC]"`, `"decimal128(18, 4)"`, `"utf8"`, `"binary"`, `"fixed_size_binary[16]"`, `"bool"`, `"null"`)
   - `nullable: u8` (`0` or `1`)
   - Field key-value metadata sorted ascending by `(key_bytes, val_bytes)`
   - Validity bitmap: `ceil(num_rows / 8)` bytes, LSB-first (`1` = valid, `0` = null), unused trailing bits masked to `0`.
   - For each valid (non-null) row `0..num_rows`:
     - Fixed-width primitives (`int*`, `uint*`, `float*`, `date*`, `time*`, `timestamp`, `duration`, `decimal*`, `fixed_size_binary`): exact little-endian bytes (`bool` as `0x00`/`0x01`).
     - Variable-width (`string`/`large_string`/`string_view`, `binary`/`large_binary`/`binary_view`): `u64(byte_len) || bytes`.
     - Dictionary-encoded columns: hashed over their decoded logical values in their value type, `"utf8"` for
       dictionaries of `large_string` and `"binary"` for `large_binary` (Arrow C++ reads them from Parquet so).
     - Columns of the extension types `arrow.uuid`, `arrow.json` and `arrow.bool8`: the type string is
       `"extension<arrow.uuid>"` and so on, the `ARROW:extension:` entries are not part of the field metadata, and the
       values are those of the storage type.
     - Columns of type `null`: every row is null, so the bitmap is zero.
     - Lists: `u64(number of items)`, then the items as if they were a column of their own: their validity bitmap
       (padded to whole bytes for every list), then the valid ones. A struct item is its fields one after the other,
       each as such a column of the list's valid structs: a null struct has no bit and no value in it.

A nested type spells its fields as `name: type`, with ` not null` when they are not nullable: `"list<item: int64>"`,
`"large_list<item: struct<px: double not null, n: int32> not null>"`. The key-value metadata of the fields inside a type is
hashed after the column's own, depth first.

## Verification Contract

- **On `aura port`**: After writing `.aura`, the writer reconstructs the target payload from the
  written `.aura` file + `source.revert` attachment (or computes `ACAN1` for Tier 3b) and asserts
  the hash equals `payload_sha256`. Any mismatch aborts and removes the output file.
  A Parquet file is ported by the CLI and `port_file` this way: hash the source, write the `.aura` file under a
  temporary name, then read it back, its `source.revert` attachment too, and hash its columns after sending them
  through Parquet files in memory, written and read as the revert writes and reads them. That hash and the one in the
  attachment must both be the source's.
- **On `aura revert`**: The reverter verifies the `source.revert` attachment CRC-32, reconstructs
  the payload, computes its SHA-256 (or `ACAN1` hash for `--to parquet|vortex`), and refuses to
  land the output file if the hash differs.
- **Landing**: the output is written under a temporary name in its folder, synced to the disk, renamed into place, and
  the folder synced. A failed port or revert leaves nothing behind and the old file, if any, as it was, except when
  only that last sync fails: the new file is then in place, and the error says that the folder could not be synced.
- **`verified`** in the report (and in the line the CLI prints) is true only when the restored file was held to a
  recorded hash and matched. An export to Parquet or Vortex of a file without a `source.revert` attachment, or of one
  ported from another format, has no hash to be held to: it is written and says `verified=false`. An attachment that
  is there and damaged is an error.
- `ACAN1` covers the metadata's keys and values, not where they are. That the footer and the embedded Arrow schema each
  have their own keys again is checked against what the attachment says of it (its CRC-32 finds accidental damage),
  and with it the embedded schema's value of a key that has two.

## Options of the CLI

`aura port --help` and `aura revert --help` list them; the same fields are in `PortOptions` and `RevertOptions`.

- `aura port --ts C`: the time column (otherwise the first timestamp column, else the first integer or date column
  named like a time). `--no-ts`: no time column, for a table where that choice would be wrong and no column is a time.
  `--key C` (may repeat): per-block key statistics for `C`, which make the file Format 1.2.
- `--threads N` for both: work on about `N` CPUs (default: every CPU the process may run on). With 1 everything runs
  on the calling thread. The file does not depend on it. (Two ports of a source with several metadata entries can
  differ in the saved schema's bytes, whatever the threads: it lists the entries in no fixed order.)
- `aura revert --compression CODEC` for a Parquet target: `zstd`, `gzip` or `brotli` (each with an optional
  `:LEVEL`), `snappy`, `lz4` or `none`. The default is `zstd`: the attachment does not record the codec of the source,
  and with zstd the restored file does not come out much larger than a compressed source.
- `aura port --level NAME=BIDS,ASKS` (may repeat), `--price NAME`, `--qty NAME`, `--snapshot C`, `--no-snapshot`: the two
  sides of an order book in list columns, next section. The same in `PortOptions`: `levels`, and `write` with a `Book`.

## Parquet: list columns

The Rust port takes `List` and `LargeList` columns of values, or of structs of values, with null lists, empty lists and
null items. A list of lists, a map, a fixed-size list, a list view and a struct outside a list are refused with the
column's name. The Python port takes no nested column, and the Python revert sends a file with list columns to this one.

A row of the source is a parent row of the file (`docs/SPEC.md` section 1.2) and the items of its lists are its child rows:

- Without options the lists of a row lie side by side in one group, `items`. A list of values is a child column with the
  list's name, a list of structs one child column per field, `list.field`. A row owns as many child rows as its longest
  list has items; where a shorter list has none its columns are null.
- A list column with nulls somewhere (a null list or a null item) gets a parent column `list.length`: its number of
  items, null for a null list. One with null structs gets a child column `list.valid`. Without nulls neither is there.
- `--level NAME=BIDS,ASKS` pairs the list with the bids' values and the list with the asks' values (of one type) as the
  level column `NAME`: bids are the group `bids`, asks the group `asks`. Every list needs a pair then.
- With `--price` and `--qty` (level columns), and `--snapshot C` or `--no-snapshot`, the file is an order book as of
  section 7.9: `depth` reads and the replay work on it. The rows of the source are its messages, so the source must be
  one instrument's one feed; the price must be the price itself (an offset from another column is not one), and price
  and quantity must be there for every level (no nulls, both lists of one length), with quantities of 0 or more. The
  time column (`--ts`) must have no nulls. Without these options nothing is assumed: the levels are plain columns.

Memory stays bounded as below: a block holds at most `max(4 * block size, 262144)` child rows, or one row's.

## Parquet: what comes back, and memory

The restored file has the columns, types, field metadata and rows, in order, that Arrow C++ (pyarrow) reads from the
source, and the source's footer key-values, sorted by key. It has its own row groups (up to 1,048,576 rows, fewer when
their encoded columns reach 256 MB or their values 1 GiB), pages, encodings and codec. A column with a text or
fixed-width value of more than 4 KiB has no statistics in the Rust revert's file.

- What only the embedded Arrow schema (`ARROW:schema`) says comes back with it: a duration, the zone of a timestamp, a
  dictionary of text or binary (stored as its values, in Aura and in the hash), a UUID or JSON extension type.
- A dictionary of any other type comes back as the plain column that Arrow C++ reads it as.
- Arrow C++ reads seconds as the milliseconds, and a `date64` as the `date32`, that Parquet stores: so does the port.
- A key-value that only the footer or only the embedded schema has is there again, so that Arrow C++, which reads only
  the embedded schema's when there is one, sees the same metadata. A file ported before the attachment recorded this, and
  the Python revert, give it back in both. A key without a value has an empty one.
- INT96 timestamps come back as 64-bit nanoseconds.
- A dictionary comes back with its entries in the order the rows first use them, in both languages, and without unused
  ones. The rows' values are the same, and the hash is of those; the ranking that the entry order of an *ordered*
  dictionary states is lost.

The port refuses, naming the column, what it could not give back: an INT96 timestamp outside 1677 to 2262, a footer
with one key twice and different values, and in Rust the types `decimal32`, `decimal64`, `decimal256`, `string_view`,
`binary_view` and nested types other than the lists above.

Files travel between the Rust and the Python functions, with these exceptions, each an error and not a silent change:

- Python cannot port the extension types `arrow.json` and `arrow.bool8` (it does revert a Rust port of the first);
  Rust cannot revert a Python port with a type of the list above.
- `aura` 1.0.0 in Rust hashed a `null` column as if its rows were valid, and a UUID as its bytes, and it saved a duration
  as `int64`, a `date64` that Parquet stores as days as `date64`, and lost the zone of a timestamp in seconds. The Rust
  revert takes those files by their hash, with the types they were saved with; Python refuses the ones with `null`, UUID
  or `date64` columns. The Rust `aura` 1.0.0 in turn refuses newer files with `null`, UUID or duration columns.
- A `date64` that Parquet stores as 64-bit milliseconds (the Rust Parquet library writes it so) ports and reverts in
  Rust; Python refuses to revert it.

The Rust port and revert of a Parquet file on disk hold a few batches of a row group and a few blocks at a time, not
the file. The hash wants a column's whole validity bitmap before its values, so the table is hashed column by column,
each column in one pass, or two when it has nulls. Long texts are bounded in bytes: a batch is about 32 MiB, a block
ends when its rows hold 64 MiB of text, and a dictionary of more than 256 MiB is kept in files beside the output while
the command runs (when it writes `.aura`, its journal, and when it reads `.aura`, a scratch file without a name, each as
large as the column's distinct values; on Windows the reading side keeps it in memory). At its peak a port needs room
beside the output for the output itself, the distinct values of its text columns, and a second coded copy of such a
large dictionary: 328 MB of random text that became a file of 260 MB took 847 MB. A row takes as many child rows as its longest list has items, in the
columns of every list. Many list columns that are filled on different rows cost little in the file, where the padding is
nulls, but the port holds the padded rows of a batch: 60 columns with 5 million integers in all, each filled on rows of
its own (a Parquet file of 3.7 MB), took 2.3 GB.

What still grows with the data:

- some tens of bytes for every distinct value of a text column;
- a single value, several times its size;
- a block of a file written before blocks ended with their text;
- a Parquet file inside a `.gz`, `.zst` or `.zip`, `port_bytes`, `revert_bytes`, the export of an order book that was
  not ported from list columns, and the Python functions hold everything.
