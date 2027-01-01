# Changelog

Notable changes to the file format, the C core and the Python and Rust bindings.

## 1.1.0

### Parallel OHLCV bar synthesis

- **On-the-fly OHLCV at any arbitrary timeframe (`docs/ohlcv.md`):** synthesize `ts`, `open`, `high`, `low`, `close`,
  `volume`, and `count` bars directly from raw trade `.aura` files at any duration (`"100ms"`, `"1s"`, `"5s"`, `"1m"`,
  `"7m"`, `"4h"`, `"1d"`, `"1w"`, or native integer ticks) without pre-materializing candle tables and with no format
  change.
  - C API: `aura_ohlcv` / `aura_ohlcv_free` (`AuraOhlcvOptions`, `AuraOhlcv`).
  - Python: `aura.ohlcv(source, interval, *, price, qty=None, ts=None, start=None, end=None, where=None, as_arrow=False, as_float=True, threads=0, verify_crc=True)`.
  - Rust: `aura::ohlcv` / `File::ohlcv` (`OhlcvBuilder`, `OhlcvBars`, `OhlcvInterval`, `OhlcvValues`).
  - CLI: `aura ohlcv <file> <interval> --price COL [--qty COL] [--ts COL] [--start T] [--end T] [--where COL=V1|V2] [--ticks] [--threads N] [--no-verify] [--out FILE.aura]`.
  - Projects only `(ts, price[, qty])` plus filter/predictor dependencies, skips blocks outside `[start, end]` or
    excluded by Format 1.2 `key_stats`, folds contiguous per-worker block ranges across Aura's thread pool using a
    division-free bucket check and 128-bit fast reciprocal multiply, handles out-of-order and tied timestamps by exact
    `(ts, row_idx)`, and provides a direct `int64` tick fast path (`AURA_OUT_TICKS` / `as_float=False` / `--ticks`).
  - Reproducible benchmark script in `bench/ohlcv.py`.

### Format 1.1 (wire version 12)

Files keep the version byte 11 (Format 1.0, readable by Aura 1.0) byte for byte unless they use one of these
features; a file that does gets the version byte 12, which Aura 1.0 refuses instead of misreading (`docs/SPEC.md`
section 10). This release reads both.

- **Messages without levels:** a row of a flat book whose price, side and quantity are null is a message with no
  level rows (an empty update, or with the snapshot flag an empty snapshot that empties the book); the table view,
  `rows=`, `where=` and time windows give it back (`book_flags` bit `0x04`, 7.9).
- **Gap marker:** a stated boolean gap column (Python `gap=`, Rust `Book::gap`) clears the book at the first message
  after a recording gap; a hidden per-message flag marks the book unknown until the next snapshot, which the depth
  view (`book_unknown`, no levels) and the replay (`read(..., replay=True)["unknown"]`) honour (7.10).
- **Not-null columns:** an Arrow field with `nullable=False` (Rust `WriteOptions::not_null`) reads back non-nullable;
  a null in it is refused (bit `0x80` of the column's hold byte, 3.3).
- **LZ text dictionaries:** a dictionary chunk may store its bytes as LZ sequences over the column's earlier values
  (byte mode 2, 8.3). Funding and liquidation files with raw JSON payloads went from 1.2–9.5x the size of their
  Parquet to 0.28–0.61x.

### Format 1.2 (wire version 13)

- **Per-block key statistics:** up to 8 stated parent-axis integer, date/time or dictionary text/binary columns
  (Python `key=`, Rust `WriteOptions::key`, CLI `--key`) record an exact sorted value set (up to 32 distinct values) or
  an inclusive `[min, max]` range plus a null flag in each block directory entry (`AURA_COL_KEY_STATS`, 3.7, 5.3,
  11.7). `read` and `scan` check `where=` predicates against those directory entries and skip non-matching blocks
  before reading, verifying or decoding their bytes. A file gets the version byte 13 only when it has a key column.

### Format 1.3 (wire version 14)

- **Decimals of many places:** a decimal column whose values need fewer places than its type has, and do not all fit
  `int64` at the scale of the type, is stored at the places each block needs, with the rest of a value that needs more
  as an exception (4.7). Values of 3 places in a `decimal(38, 18)` take the bytes of a `decimal(18, 3)`, give or take
  a few. The writer decides on the rows it holds before it plans (2^23 values over the columns, or a block): a first
  value beyond `int64` after them is an exception, as before. The doubles a decimal column reads as do not depend on
  how it is stored (4.6).
- **Scales above 18:** decimals of up to 76 places are written and read (values up to 128 bits, as before). A book's
  price and quantity still need a scale of at most 18.

A file gets the version byte 14 only when a column is stored so; every other file is as before, and this release reads
versions 11 to 14.

### Writing and maintenance

- **Values with many different numbers of places:** a lane that would need more than 192 escape classes with every
  decimal exponent used to be coded without any; the writer now keeps the exponents that save most (6.3). No change
  of format: every release that reads version 11 reads these lanes.

- **Books in bounded memory:** with every role and column stated, `write_book` / `aura.BookWriter` / Rust `Book`
  write the book as its messages complete, holding the first rows (for the plan) and one message; a book whose
  roles are found holds at most 2^30 values and refuses more with what to state. `level_columns=` in Python;
  `Schema::book_with_columns` adds message columns to the Rust book preset.
- **Join and append:** `aura.join` / `aura.append`, Rust `join` / `append`, `aura join` / `aura append` combine files
  coded alike block by block, without re-encoding (3.12).
- **Metadata known at the end:** `aura_writer_update_meta`, Rust `Writer::update_metadata` replace a metadata value by
  one of the same length until the file is finished, for a hash of the rows that are being written (3.4).
- **Repair:** `aura.repair`, Rust `repair`, `aura repair` write what can be read of a damaged file, or of the file a
  killed writer left, as a new file (3.13).
- `docs/SPEC.md` section 10 no longer says the version byte is 10.

### Port and revert

- **Ported Parquet files need this release to be reverted:** a Parquet (or Vortex) source is now ported with a recipe of
  version 2 in the `source.revert` attachment and the new content hash `ACAN2`. `aura` 1.0.0 reads the table of such a file
  as before, and refuses to revert it with an error that says "ported by a later release of aura: revert this file with
  that one". This release reverts files of both versions, and holds the older ones to their `ACAN1` hash. Ports of CSV, JSON, DBN and Arrow IPC files stay version 1 and
  revert in either release. The metadata entry `source.canonical_sha256` is `source.acan2_sha256` in the new files.
- **Parquet read once and written once:** `aura port` of a Parquet file reads the source once, front to back, and writes
  the output once; the check reads the output back once. `ACAN1` took a pass over the file for every column, and the
  SHA-256 of the file another.
- **Checks that write nothing:** `aura verify FILE --against SOURCE` restores the source in memory and compares every row
  with `SOURCE`, warns when `SOURCE` is another file than the one ported, and refuses it with `--require-same-file`;
  `aura revert FILE --check` holds what a revert would write to the recorded hash. Rust `check_file`,
  `CheckReport`. Help and output say what each proves (docs/port-revert.md). `aura port --no-verify`
  (`PortOptions::no_verify`) leaves the port's own check out for a caller that runs one of them next.
- `aura.content_hash` (Python) is the `ACAN2` hash of a Parquet file or a table, read with pyarrow a batch at a time: a
  check of a port by another reader.
- **Parquet in bounded memory:** the Rust `aura port` / `aura revert --to parquet` of a file on disk stream row group by
  row group and block by block, checks included.
- **Long texts in bounded memory:** the values of a row group no longer have to fit in memory. A batch, the rows held for
  the plan and a block are bounded in bytes of text too (a block ends with 64 MiB of it, so a file whose texts take more
  than 1 KB a row on average has more blocks), and the distinct values of a column beyond 256 MiB stay in a file beside
  the output while the command runs. C API: `aura_set_text_memory`, `aura_file_spill`. The format is unchanged.
- Dictionary columns port and revert in Rust as they do in Python. Reverted Parquet files carry the source's footer
  key-values and are compressed (`--compression`, default zstd).
- **List columns:** the Rust port and revert take Parquet columns that are lists of values or of structs of values. The
  items are child rows; `--level NAME=BIDS,ASKS` with `--price` and `--qty` makes a file whose lists are the two sides of
  a book an order book (`PortOptions::levels`, a new field; docs/port-revert.md, "Parquet: list columns"). C API:
  `aura_writer_write_book_grouped` without `AURA_W_BOOK` writes parent rows with child rows that are no book.
- A metadata key that only the footer, or only the embedded Arrow schema, of the source had comes back there and not in
  both, so pyarrow sees the source's schema metadata. `source.revert` records it when there is such a key; older files
  revert as before.
- `aura port --ts`, `--no-ts` (no time column; `aura write` has it too), `--key`, and `--threads` for both; `--description` works for Parquet and Arrow IPC sources too.
  C API: `aura_set_threads`.
- **Breaking for Rust callers that list every field:** `PortOptions` gained the public fields `threads` and `no_verify`,
  `RevertOptions` `threads` and `compression`. `..Default::default()` keeps such code compiling.

### Fixed

- `aura port X X` and `aura revert X X`, and the same in Rust and Python, replaced their input by their output. They are
  refused.
- **Decimals beyond `int64` read as doubles:** the unscaled integer was rounded twice before the division by
  `10^scale`, so up to one value in seven came out as a neighbouring double. It is rounded once now, like a smaller
  one (4.6).
- `aura revert --to parquet` of a column with a value of more than about 16 MB printed `verified=true` for a file that
  pyarrow could not open: the largest value of a page was in the page's header too, and in the footer. Columns with a
  value of more than 4 KiB have no statistics now, as in Arrow C++; the statistics of other columns are as before.
- A write that ran out of disk said "I/O error" at some places; it says which file and what the system said.
- The Rust port changed some Parquet columns and printed `verified=true`: durations and `date64` came back as `int64`, a
  timestamp in seconds lost its zone, an INT96 timestamp beyond 64-bit nanoseconds became another date. They come back
  as pyarrow reads them from the source; such an INT96 value is refused. `null` and UUID columns and dictionaries of
  large text hash as in Python, so either language reverts the other's files (docs/port-revert.md lists what is left).
- A port and a revert sync the output and its folder to the disk before they report success, and two calls in one
  process no longer share a temporary name.
- `aura revert --to parquet` of a file without a recorded hash said `verified=true`; it says `verified=false`. A damaged
  `source.revert` attachment is an error there, no longer taken for a missing one, and so is a saved schema that does
  not match the file's columns (it was read past the columns' buffers).
- Text of more than 2^31 - 1 bytes in one Arrow array with 32-bit offsets came out wrong without an error (Rust
  `arrow_bridge`, `aura revert --to parquet`); it is refused, and the revert no longer makes such arrays. A decimal
  column of 4 or 8 bytes a value was read as 16 bytes a value.
- A level column that takes two values (a side beside a price) could crash the writer in a block whose messages have no
  levels, and reading such a block, alone or with others, could fail as damaged. Files written with such blocks read now.
- Writing float columns with NaN on some rows could crash, or plan from memory nobody had written: the search for a
  float as an expression of two others took one row's number of candidates for every sampled row.
- **Windows:** a written file kept the hidden attribute of the temporary file it was written as, so it did not show
  in Explorer and `open(path, "wb")` (and other programs replacing it) failed with "access denied". It is cleared
  before the rename.
- An error message that quotes the one before it (a book's saved plan, join, repair) was formatted into the buffer
  it read from: on aarch64 its prefix came out repeated and the reason was cut off.
- **DuckDB extension:** a value beyond 64 bits in a decimal column of more than 38 digits came out as another number
  without an error (12.5 in a `decimal(76, 18)` as -5.95). Such a column is a `DOUBLE`, as before, and every value is now
  the nearest double. A decimal column with more places than digits was left out and the columns after it held each
  other's values; it is a `DECIMAL` wide enough for the places. A value with more digits than its decimal type, and a
  zoned timestamp in seconds or milliseconds beyond DuckDB's range, were cut to other values; they are an error.

## 1.0.0

### Format 1.0 (wire version 11)

- **Format 1.0 freeze & backwards-compatibility guarantee:** Updated wire version `10 -> 11` (`format 1.0 (v11)` in the 512-byte plaintext notes header) and froze Format 1.0 with the guarantee that all v1.0+ files remain readable by future versions (`docs/SPEC.md`). Pre-1.0 files (versions 1..10) are refused cleanly.
- **Optional named attachment section:** Added an optional `(name, codec, crc32, bytes)` attachment directory between the block directory and the footer, supporting `raw` (0), `rans` (1), and `auto` codecs with per-attachment CRC-32 verification and strict hostile-input bounds checks. Skipped completely by normal readers (`aura_writer_add_attachment`, `aura_file_num_attachments`, `aura_file_find_attachment`, `aura_file_read_attachment`; Python `attachments=` / `aura.attachments()` / `aura.read_attachment()`; Rust `WriteOptions::attach` / `File::attachments()` / `File::read_attachment()`; CLI `aura info` / `aura verify`).

### One-shot `aura port` and byte-exact SHA-256 `aura revert`

- Defined the `source.revert` v1 binary attachment schema and `ACAN1` canonical content hash (`docs/port-revert.md`).
- **Tier 1 (byte-exact SHA-256):** CSV / TSV, flat JSON / NDJSON, and nested order-book NDJSON (Bybit `ob500`, Binance `depthUpdate`, Tardis `book_change`). Reconstructed bytes are verified against `source_sha256` on write and on `aura revert`.
- **Tier 2 (byte-exact SHA-256):** Raw DBN (v1/v2/v3: Trades, MBO, MBP-1, MBP-10, OHLCV, Generic + `ts_out`) and uncompressed Arrow IPC (File & Stream).
- **Tier 3:** Compressed archives (`.csv.gz`, `.csv.zst`, `.dbn.zst`, `.zip`) restore the byte-exact inner payload with inner SHA-256 verification and record outer archive SHA-256 in metadata; Parquet / `tparquet` / Vortex port losslessly and revert via `aura revert --to parquet|vortex` preserving Arrow schema and metadata with `ACAN1` canonical hash verification.
- Exposed in CLI (`aura port`, `aura revert`), Rust (`aura::port_file`, `aura::revert_file`, `--features parquet`), and Python (`aura.port`, `aura.revert`, `aura.canonical_content_hash`) with wire-compatible cross-language interop.

### Native engine integrations

- **DuckDB C Extension (`integrations/duckdb/`):** Pure C11 loadable extension wrapping `dist/aura.c` exposing `read_aura(path_or_glob [, start, end, where, verify_crc])` and `read_aura_book(path_or_glob [, depth, start, end, as_ticks, verify_crc])` with projection, time-range, and equality pushdown, CMake build, standalone C/ASan test suite, and Community Extensions `description.yml`.
- **Polars IO plugin (`python/aura/polars.py`):** `aura.scan_polars` / `aura.read_polars` built on `polars.io.plugins.register_io_source` with projection pushdown, early `n_rows` block termination, metadata-only `pl.len()`, `start`/`end`/`where` pushdown, globs, and `depth=N` fixed-size `Array` snapshots.
- **Apache DataFusion (`integrations/datafusion/` + `aura::arrow_bridge`):** Added optional `--features arrow` streaming `AuraArrowScanner` and standalone `aura-datafusion` crate implementing DataFusion `TableProvider` and `ExecutionPlan` (`AuraTableProvider`).

### Windows support

- Added native Win32 OS abstraction (`csrc/core/os.h`: `SRWLOCK`, `CONDITION_VARIABLE`, `INIT_ONCE`, `_beginthreadex`, FLS TLS, UTF-16 `CreateFileW`/`CreateFileMappingW`/`MoveFileExW`/`FlushFileBuffers`, paired `_aligned_malloc`/`_aligned_free`), `AURA_API` DLL exports across all 106 public C functions, Win32 x86-64 `cpuid`/`xgetbv` and ARM64 ISA detection, Windows `setup.py`/`build.rs`/`_core.py` builds (`clang-cl`/`clang`/MinGW-w64), and Windows CI jobs.

### Documentation

- Overhauled `README.md` and `bench/report.py` to present fair, like-for-like benchmark comparisons (compressed vs compressed, in-memory vs in-memory, cold disk end-to-end, write throughput, and 1% time-window reads), fixed the stale column-limit note (`255 -> 1,024`), and documented Format 1.0, attachments, `aura port`/`revert`, engine integrations, and Windows support.

### Earlier pre-1.0 format milestones

- Format version 10: a notes area, the plan as text, saved plans. Every file has a 512-byte notes area after the
  prefix: lines of text that say what the file is, where the format lives, how to read it, a description the
  writer's caller gives (`description=`), the rows, the columns, the time range and a one-line plan summary, for
  a person who meets the file in a hex dump. It has its own checksum line and no other checksum covers it, so
  `aura notes edit FILE --description TEXT` (`aura.edit_notes`, `aura_notes_edit`) rewrites it in place and
  nothing else in the file changes; a damaged notes area never stops a read and is reported (`aura info`,
  `aura notes show`). The plan follows as text (not for the small profile) before the header; the header gains
  the profile byte and the planned form of `FLOAT_EXPR` and `FOLLOW` columns. A plan can be exported
  (`aura plan export FILE`, `aura.plan`, `aura_file_plan` / `aura_plan_text`), parsed back (`aura_plan_parse`)
  and used to write other tables with the same columns without discovery (`aura write --plan`, `plan=`,
  `WriteOptions::plan`): the same table gives the same bytes, a table the plan does not suit is stored exactly
  and only larger. A book's plan carries the book decision (the roles, the side values, a folded wide table):
  writing with it gives that book again, its columns coded as the plan says. A stored name
  with a zero byte is refused when a file is opened. Relations can be stated per column (`relations=`, `--relation`, `WriteOptions::predict`:
  a predictor with its reference columns, plain, a scale, the time column), discovery can be switched off
  (`discover=False`, `--no-discover`: stated relations and plain columns only), and `aura suggest` /
  `aura.suggest` show what discovery finds, with the bytes per row each relation saves and the decode work it
  adds, without writing. The CLI writes from CSV and from `.aura` files through the library's writer. Files of
  versions 1 to 9 are refused.
- Format version 9: order books in the core. The typed writer takes a book as ordinary typed columns with the
  roles the caller knows (`AURA_W_BOOK`, `AURA_REL_ROLE`: side, price, quantity, snapshot flag, message columns,
  level fields) and finds the others from the types and values (names only as the last tie-break); it groups
  the rows into messages and stores columns constant within each message once per message. A role the values
  and names do not decide is an error naming what to state (`aura_writer_book_suggest`, Python
  `aura.suggest_book`, shows the decision without writing); a found role carries a found bit that `info`
  prints. Wide snapshot tables (one price and one quantity column per level) are plain columns by default; the
  opt-in `AURA_W_FOLD_SNAPSHOTS` (Python `fold=True`, CLI `--fold`, Rust `fold_snapshots()`) stores them as a
  book against the previous snapshot: smaller, slower to read. Every column description ends with its role byte; the header
  lists the book's derived columns (the side, a wide table's level columns), which the table view rebuilds,
  and row filters take them by name. The Python binding's `aura:book` JSON is gone, and so are the public
  `AURA_PRED_GROUP` / `AURA_PRED_LEVEL` filters. Rust writes books (`WriteOptions::book`), and the CLI gained
  `aura write` (`--book`, `--side`, ...). Files of versions 1 to 8 are refused.
- Format version 8: a `CODER_IL32` stream (the 32-way rANS coder) may hold up to 1024 symbols when its table
  log is 11 or below (256 at table log 12, as before). A lane with more than 256 symbols used to fall back to
  the single-stream coder without contexts (about 28 cycles per item against about 4); the writer now writes
  both and keeps the smaller. The reader's table entry keeps the symbol in the top `32 - 2 * table_log` bits.
  Files of versions 1 to 7 are refused.
- Format version 6: text stored as numbers, in the core. A text column whose values are canonical integers,
  UUIDs (one spelling) or fixed-width text that differs only in digits (clock times, zero-padded ids) is
  stored as those numbers (`INT64` or `BYTES16`), chosen by the typed writer from the shape of the plan
  sample; the column description has a `text_form` field (the template layout, the UUID spelling). A value
  that is not of the form is an exception kept in the column's dictionary, so a later batch that breaks the
  layout round-trips exactly and costs only its exceptions (it used to be refused). The reader checks the new
  fields and every exception id. `aura_file_text` formats a text column (dictionary ids or a text form) for
  the bindings and `aura_file_text_value` converts a filter value; `aura_template_format`, `aura_int64_text*`
  and `aura_dict_text*` are gone from the public header. An empty dictionary record is the single byte
  `count = 0`. Files of versions 1 to 5 are refused.
- Format version 5: logical types in the column descriptions, two-byte column numbers. Every column
  description holds the caller's position, the logical type (24 types with their parameters: unit, zone,
  decimal width/precision, fixed width) and how Arrow held it; `aura:types` JSON is gone. `ts_column`,
  `ref_a`, `ref_b`, `ctx_column` and `cond_column` are `u16` (`0xFFFF` none); this build holds 1024 columns.
  The reader refuses descriptions that do not fit their stored kind and values outside narrow types. NaN in
  decimal float columns is an exception (the NaN mark and NaN-as-null are gone); text stored as numbers is
  dictionary text until it returns in the core. Files of versions 1 to 4 are refused.
- Format version 4: order books by price level number. Every block of a book stores a table of the prices it
  uses (its rows' and its starting book's) and its rows' prices as level numbers, ranks in that table, coded
  against the previous message's own levels in one of two modes chosen per block; the starting book is stored
  by level number. Nothing is coded against the book, so prices read without the replay, and the reader replays
  into arrays indexed by level number (no hash table; a depth view's cost no longer grows with the number of
  resting levels). The ladder modes and prefix flags `0x04` / `0x08` of version 3 are gone. Files of versions
  1 to 3 are refused with an error that says to write the data again from its source.

### API

- Calls for backtest logic on the replay book (docs/replay.md, "Calls for backtest logic"; no format change).
  `aura_replay_book_messages` writes the top of the book (both best indexes and the sizes there; for a read with
  several values also the sources) once per message, at the message's end. `aura_replay_book_changes` writes the
  packed list of rows after which the top changed, with the new top (best indexes only on request; the message of
  each row if asked). `aura_replay_book_at` gives the top as of each of a sorted list of times, against one time
  per message of the read. The three write into arrays the caller owns (`AuraTops`), allocate nothing per call,
  work on the same book object as the stepping calls (calls of any kind can be mixed in one pass), stay inside one
  block per call, and give the same answers with every instruction set. Python: `aura.ReplayBook(rep)` with
  `messages()`, `changes()` and `at()`; Rust: `Replay::book()` gives a `ReplayBook`, answers in a reusable `Tops`.
  Measured on the public update book t12 (cycles per update row, loaded machine): the calls alone 5.7 per
  message, 7.2 to 7.5 for the changed rows (9.6 with the message of each row), 6.3 to 8.5 at times (an ask every
  8 messages to every message). With the scenarios' toy strategy on top, the per-message form runs 8.4 to 8.5
  against 12.1 to 13.0 for the inline-step loop it replaces, the changed-rows form 13.2 to 13.4 against 18.2 to
  19.0, and the at-times form wins at asks every 1 s and 100 ms and loses at 1 ms, where the asks outnumber the
  update rows. `aura_replay_book_rows` and the inline step are unchanged in instructions. Benchmarks:
  `bench/book_step.c` times the calls; `bench/replay_scenarios.c` has them as library forms of scenarios 3c, 3d
  and 3f, and the many-symbols scenario gains merged and prefetching forms (docs/replay.md, "Many symbols in one
  pass"; its optimised DBN loop with offsets started every symbol at the first message, now at its own);
  `bench/mca.py` covers the new loops (`--only`). A library call for a merged stream of many symbols is not built.
- What a first user tripped over (blind test 1). A book's time candidates include a float column of seconds
  with fractions; two candidates the names do not decide are an error naming both (before, a rising id was
  taken as the time). A plain write without a time column says so in the report and names the columns that
  would qualify if stated. A book whose rows never remove a level, or that ends crossed, says so in one sentence
  (`suggest_book`'s `note`, the report's `# book:` line, the notes area's `book:` line, `aura.info`'s
  `book_note`, `aura info`). A book's saved plan codes its columns as it says, or the write is an error that
  names the column (edits were silently planned again). An invalid plan names its column and the rule it breaks.
  The report (`aura.suggest`, `report=True`, `aura suggest`) lists every column's predictor, context and bytes
  per row. CLI: `aura write --help` shows the write options; `--names a,b,c` / `--no-header` read CSV without a
  header line; booleans may be `True`, `TRUE`, `1` / `0` beside a word. New page `docs/planner-hints.md`: every
  predictor and context by its plan-text name, how to state them, the rules of a plan, where the planner misses.

- Read by row numbers: `aura.read(..., rows=[5, 17, 90])` (`AuraReadOptions.rows`, Rust `ReadBuilder::rows`)
  returns exactly those rows of the table the same read gives without the list, in the order asked; a number
  may repeat, a number past the end is an error that names it. The core finds the blocks of the rows in the
  footer and decodes only those, each once, for the asked columns, on the reader's threads; a block is decoded
  whole, and the asked rows are copied out of it as it is decoded, so the memory of the read is the rows and one
  block per thread. 1,000 random rows of the benchmark's files now take 24 to 84 ms on one thread where the 1,000
  point reads by time that stood in for them took 1.3 to 25.6 s (`bench/README.md`, "Random rows and block size"). It combines with `columns` (and `as_arrow`, `as_float`, `nested`, where the numbers count messages) and
  is refused with a time range, a row filter, the depth view and a scan, whose rows are not the rows of the
  table. Blocks that a row filter keeps and that do not touch are now decoded side by side as well. No format
  change. `aura_blocks_decoded` counts the blocks the reads of a process decoded (for tests).
- Replay arrays with several values per level (docs/replay.md, "Several values per level"; no format change):
  every level column a book file stores per level (the `STATE` columns: the quantity and, say, an order count or a
  second quantity, up to 8) is a value of the arrays, each with its own width per block. With two or more values
  each value's starting book sits in front of its rows, a level's values are read through one 32-bit *source*
  per level, and a row is one store whatever the number of values. `aura_replay_book_rows_src` gives the source
  of each best after every row, `aura_replay_book_rows_values` every value at both bests as arrays, the inline
  `aura_stepv` (`AuraStepV`) steps one row at a time; `AURA_REPLAY_FIRST_VALUE` / `AURA_REPLAY_SKIP_VALUE(c)`
  choose the values, `aura_replay_column_state` says why a column is or is not one. Python
  `aura.read(replay=True)` returns `value_columns`, `values`, `value_start` and `not_carried`; Rust has `Value`,
  `StepV`, `File::replay_first_value` and `Schema::book_with_values`. A book with one value per level has the same
  arrays and the same code as before. `bench/book_step.c` measures the forms; `bench/book_values.py` builds a
  book with generated value columns from an update book.
- One row at a time in the caller's loop: `aura.h` has an inline step over a small state struct (`AuraStep`,
  `AuraStep64`: the block's book, both bests and their sizes, the side boundary): `aura_step_start`, `aura_step`,
  `aura_step_levels`, `aura_step_clear`, all inline (C11 and C++17); the library's own one-row loop is the same
  step. `bench/book_step.c` (with `bench/book_step.py`) measures batched, one-by-one and apply-only replays and
  DBN loops with cycle counters. `aura_file_read_replay` takes a `flags` argument: the message columns are
  decoded only with `AURA_REPLAY_GROUP_COLUMNS` (Python asks for them). The book decode stages cost less: the
  sizes from the state items by two slot loads per row (no selects), and the level numbers of a replay that
  reads no prices go straight to the replay's index with the check in one function. Same bytes on disk.
- Replay arrays (docs/replay.md): `aura_file_read_replay` decodes a book into per-row level numbers (bids
  mirrored) and sizes, 16/32-bit indexes and 32/64-bit sizes chosen per block, with per block the price of every
  level number, the starting book and the snapshot clears; `aura_replay_book_*` step through them row by row or
  group by group with the core's apply and answer best bid/ask and top N; Python `aura.read(path, replay=True)`.
  The book replay now runs in two passes (sizes from the state items, then the apply on the arrays); the apply
  keeps both best levels in AVX2 lanes with one branch, for a row that empties a best; the depth-1 view runs on it.
  Snapshot messages that list exactly the levels of the snapshot before them replay with no search. Level
  contexts (DEPTH8) are built once per block. Same bytes on disk.
- The core decides how columns are stored: `aura_writer_open` / `aura_writer_write` take column names, logical
  types (`AuraColumnSpec`, `AuraLogical`) and Arrow-layout buffers (`AuraArrayIn`), plan from the first
  `block_rows` rows (one-shot and streamed writes give the same bytes), and report errors through
  `aura_last_error()`. Python and Rust write byte-identical files (`tests/type_matrix.json`).
- Removed from Python: `Schema`, the presets `trades` / `quotes` / `candles` / `book`, `lossy=`, `schema=`,
  `groups=`, `child_data=`, `group_by=`, the binding's planner and type metadata. Removed from Rust: the
  presets `trades` / `quotes` / `candles`, `plan_f64_scale`, `Writer::set_float_rounding`,
  `WriteOptions::round_floats`; new `Writer::open` / `Writer::open_memory` (typed writes).
- Removed with the book format: `write_book(..., price_coding=)` (and on `aura.write` / `aura.write_bytes`),
  `AURA_LADDER_LEAD`, `AURA_LADDER_LEAD_AUTO`, `AURA_LADDER_PREV`, `AURA_F_LADDER_LEAD`, `AURA_F_LADDER_PREV`
  and `AURA_KEY_DIRECT` (a `STATE` column now belongs to the price-level book and refers to its `LADDER`
  column). New: `aura_writer_book_counts`, what left the common book path per file.
- "Slot" is now "column" everywhere it meant a column: the C API (`AuraColumn`, `AuraSchema.columns`,
  `num_columns`, `column_flags`, `ctx_column`, `cond_column`, `ts_column`, `AURA_MAX_COLUMNS`, the column
  flags `AURA_COL_*`, `aura_schema_add_column`, `aura_file_column_bytes`), the Rust crate
  (`Schema::num_columns`, `Schema::column_name`, `Schema::time_column_index`) and the Python package's
  ctypes layer, the spec and the docs. No aliases; files are unchanged.
- The C core is split into modules under `csrc/core/`, built as one translation unit through
  `csrc/aura.c`; `tools/amalgamate.py` writes the single-file `dist/aura.c`.

### Fixes

Reported by @lainlarp in #13 to #28.

- Range reads (`start=` / `end=`) and `time_range` compare times in the time column's own order. Raw
  float64, float32 and float16 time columns with negative values, and uint64 times at or above 2^63, no
  longer skip every block or report an inverted range (#14).
- Null times are left out of block ranges, an all-null block never matches a range, and `depth=` range
  reads drop rows whose time is null (new `aura_file_read_depth_ex`) (#15).
- The Rust reader and the CLI read values wider than 64 bits (`Column::Fixed128`, `ScanBlock::i128_at`):
  `aura verify` passes and `aura head` prints the exact decimal (#16).
- Nulls on absent rows of a string slot with `OMIT_WHEN_ZERO | NULLABLE` are kept (#17).
- The book seed's key gaps no longer overflow a signed integer (#19).
- `write_batch` refuses NaN and infinite book prices and quantities at once instead of failing in
  `finish` (#28).
- `write_book` keeps decimal128 high words and outer types (`arrow.uuid`, `string_view`) (#13).
- `where=` on wide-book level columns compares values in their own units with `as_float=False` (#18).
- float16 columns with NaN under an explicit schema no longer crash the writer (#20).
- Streamed integer, UUID and digit-template text accepts all-null and empty batches (#21).
- `write_book(side_values=...)` accepts bytes on binary side columns (#22).
- `write_book(lossy=True)` rounds extra level columns onto their decimal grid like price and quantity
  (#23).
- The `depth=` docs say that with `as_float=False` a missing level's price is `INT64_MIN` (#27).
- `aura_read` with `AURA_OUT_BOOL_BYTES` but without `AURA_OUT_NULL_BYTES` described a nullable boolean column's
  values as one byte per row while the buffer held a bitmap, so a C caller read past it. Found by the
  hostile-file fuzzer that now lives in the repo (`tests/fuzz/`, run nightly in the slow CI set); the values are
  bytes whenever bytes are asked for.

### Compression

- The planner's decisions are priced at the scale they apply to. Its sample (4,096 rows of the first block) still
  screens the candidates; a second stage prices a short list per column with the lane coder on the first block
  and on the last full block the writer holds (the typed writer now holds 2^23 values before it plans when it
  discovers the plan, the same rows however the batches split them): the sample's choice, the choice on a sample
  of the later block, the best keyed candidate, the best contexts, and the order of a two-value column and its
  reference. It replaces the sample's choice only when 1% cheaper there with its decode work and not larger. A
  first block unlike the rest (an opening snapshot) no longer plans the table alone, and keyed predictors and
  contexts that pay only over a block are taken. No format change; a saved plan writes exactly as before. Tables
  of fewer than 8 blocks held (small or wide ones) keep the sample's plan: the stage's work would cost them more
  write time than allowed.
- Level-column `DIFF` and omit-when-zero are chosen by estimated cost, not by the sign of the residual or
  the column's name (#24). A book with a derived notional level column: 37.4 MB -> 10.7 MB.
- A further level column can be a `STATE` column of the book, up to `MAX_STATE_COLS` (#25).
- Copy symbols stay on in lanes that also carry special codes, and run-length coding is tried for runs of
  two rows.

### Speed

- The calls for backtest logic run in fewer instructions (docs/replay.md, "Calls for backtest logic"; no format
  change, the same answers). `aura_replay_book_changes`: the pack of the changed rows keeps every address in
  registers (the scratch's arrays at fixed offsets from one base), loads each array once and makes the row numbers
  without a permute; the message of each row comes from a byte per row marking where a message starts, counted
  in the pack, instead of a second pass with a running sum (messages without rows fall back to a fill per
  message). `aura_replay_book_at` with about as many asks as messages places them in 4 lanes that run side by
  side, exact when the message times rise (checked; the one-chain walk otherwise). The run of messages behind the
  per-message and at-times calls is found 8 messages a step. On t12, instructions per update row: the changed rows
  with the message of each row 23.50 to 20.30 (cycles 9.8 to 10.3 to 7.4 to 7.5 in two of three passes at load 17
  to 20), at-times with an ask every message 24.47 to 20.05 (8.7 to 10.6 to 7.8 to 8.3), the changed rows alone
  18.81 to 17.21, per message 16.39 to 15.85; `aura_replay_book_rows` and the inline step unchanged.
  `bench/mca.py` covers the new loops.
- Writing a small table costs in proportion to its size. The planner's sample is one row in 16 of the table's
  rows (at least 512, at most the 4,096 of a full block; a table whose size is not known when the plan is made
  keeps the full sample), where it was 4,096 rows whatever the size; and the lane coder selects the at most
  128 values of its dictionary instead of sorting every distinct value. Tables of a block or more are byte for
  byte what they were; smaller ones may get a different plan (the three small tuning tables: -0.6%, -0.2%,
  +1.7% bytes; 5 to 7 times fewer instructions to write).
- `AuraReadOptions.allocator` (`AuraAllocator`): the buffers of a result can come from the caller's allocator.
  The Python binding passes pyarrow's memory pool, so a read reuses the memory of results that were dropped
  instead of faulting in fresh pages (more than half of a full read of a wide table).
- Text columns given as Arrow string or binary arrays go to the core as they are (offsets and bytes) instead of
  being dictionary-encoded by the Python binding first. The core gives a row that repeats the row before it its
  id after one compare, and accepts bytes that are all ASCII as UTF-8 without a walk per row. A text column
  costs 40 to 70 instructions a row more than the same column given as a dictionary (it was 170 to 320), and a
  row that is not UTF-8 is reported by its row number. Files are unchanged.
- A read of level columns alone from an update book no longer builds the message of every row; a time window
  decodes only the blocks that can hold its rows (times out of order made it decode the span between the first
  and the last such block); the level columns of a folded wide table are filled together, tile by tile, by the
  read's threads.
- Decimal columns read as doubles are scaled with an FMA sequence (`q0 = t * inv; r = t - q0 * 10^s;
  q = q0 + r * inv`, `inv` = the rounded reciprocal of 10^s) instead of a vector division, where the CPU has
  FMA. It gives exactly the correctly rounded quotient `t / 10^s` for every tick `|t| <= 2^51` and scale
  0 to 18 (larger ticks still divide); `python/tests/test_scale_exact.py` checks the hard cases.
  Scale 0 skips the division.
- AVX-512 kernels (`AVX512F/BW/DQ/VL/VBMI`, chosen at run time on CPUs that have them) for the 32-way rANS
  decoder (`VPSHUFB` for up to 32 symbols, `VPERMT2W` for up to 64 and for 8x8 / 4x16 context tables, a
  16-wide gather otherwise), 32-wide dictionary lookups and the decimal scaling above. The rANS table of the
  gather path lives in a per-thread buffer (up to 65,536 entries) instead of on the stack.
- `aura.read(..., as_arrow=True)` gets boolean values and validity masks as 1-bit Arrow bitmaps written by
  the core (`AURA_OUT_BITMAP_VALS`, `AURA_OUT_BITMAP_NULLS`, allowed when the blocks hold whole bytes of
  rows: `aura_file_blocks_aligned`) and builds each Arrow dictionary once per open file. Flip-coded boolean
  columns are decoded straight into the caller's buffer (bytes or bitmap) without an `int64` copy.
- Prefetching block scanner (`aura_scanner_open` / `next` / `close`): worker threads decode the next blocks
  into a ring of `threads + 2` block buffers while the caller works through the current one.
  `aura.scan(..., threads=)` and `Scanner::threads` (0, the default: one thread per CPU; 1: decode on the
  calling thread) use it, and `aura bench` times the block scan with the given threads. An error stays: every
  later `next` returns it.

### Order books

- Blocks whose messages are all snapshots (top-N snapshot tables, snapshot runs of `write_book`) are replayed
  by merging each snapshot with the previous one; the levels that stop resting are kept in the flat
  price-indexed arrays of the flat replay, not in the hash table. Same bytes, same results. Reads of the
  20- and 25-level snapshot books: 45-55% fewer instructions per level than the flat replay.
- Ladder mode 3 (`price_coding="previous"` for `write_book`, and for top-N snapshot tables through
  `aura.write` / `aura.write_bytes`, which now take `price_coding` too): prices are coded without the book,
  walking the levels the side listed in the block's previous message, so price columns read without the
  quantities at about the size of the book coding on snapshots (25-level books +0.02% / +0.03%; mode 2 costs
  +65% / +166% there). `"auto"` takes it on snapshot books where it is an eighth cheaper than mode 2. New prefix
  flag `AURA_F_LADDER_PREV` (0x08, SPEC 3.1, 7.5), set only when a block uses mode 3, as `AURA_F_LADDER_LEAD`
  is for mode 2; a `"previous"` file whose first block takes mode 2 is the file `"lead"` writes. Default
  files are unchanged.

### Benchmarks

- `bench/compare.py` and `bench/datasets.md` compare Aura with Parquet, Arrow IPC, DBN and CSV.gz on
  public data (Binance trades and best bid/offer, Bybit 500-level book updates, UCI household power).

### Platforms

- arm64 is supported: Apple Silicon (macOS) and Linux arm64 (aarch64), for the Python package, the Rust
  crate and the `aura` tool. The file format is unchanged; every build writes and reads the same bytes.
- `setup.py` and the Python package's build-on-import honour `CFLAGS` and key their build cache by
  compiler and flags.
- NEON kernels next to the AVX2 ones in the core: the interleaved rANS decoder (every alphabet, branch-free
  renormalization), the context check, `L_CDE` item resolution with and without special and copy symbols
  (any 64-bit dictionary, not only those that fit `int32`), prefix sums, the prefix XOR of flip lanes and the encoder's decimal rounding (`FCVTAS`
  instead of a libm `llround` call). CRC32 uses PMULL folding and the CRC32 instructions: always on Apple
  Silicon, on Linux when the CPU reports them. On the CI runners (`python/tests/simd_bench.py`: 2M-row
  synthetic tables, every column decoded with checksums on one thread, median of 5 rounds) the NEON build
  reads trades 2.24x and 2.25x as fast as the portable code on the macOS 15 and 26 runners and 1.34x on
  the Linux arm64 runner, quotes 1.60x, 1.92x and 1.22x, and order-book updates 1.22x, 1.24x and 1.12x;
  CRC32 runs at 20-24 GB/s on Apple Silicon and 16-17 GB/s on Linux arm64, against 1.5-2.3 GB/s.
  (Measured with the then build-time choice of kernels; `python/tests/isa_bench.py` now compares the
  variants of one build.)
- `aura_simd()` (and `aura bench`) names the kernels a build uses on the running CPU.
- Instruction sets are chosen at run time, not at build time: one build holds every variant of its CPU
  family (x86-64: scalar, AVX2, AVX-512; arm64: scalar, NEON with CRC32 / PMULL where the CPU has them; on
  macOS read with `sysctlbyname`) and uses the best one the CPU has. The kernels carry target attributes,
  so `build.rs`, `setup.py` and the build-on-import pass no `-m` flags, and a plain
  `cc -std=c11 -O2 csrc/aura.c` builds a library that dispatches. `AURA_ISA=scalar|avx2|avx512|neon`
  forces a variant; an unknown or unavailable one makes every open fail with the new `AURA_ERR_ISA`.
  `aura_simd()` names the variant in use, `aura_isa_list()` the ones available. `AURA_NO_SIMD` and
  `AURA_NO_AVX512` are gone. The encoder's decimal rounding (`f64_to_ticks`) is the same portable code on
  every CPU, and the 16-byte lanes use BMI2 `PDEP` / `PEXT` in the x86 SIMD variants.
- `python/tests/test_isa.py` writes the same tables (trades, quotes, flat and wide books, text, floats with
  exceptions, nulls, every decimal scale, lane mixes) under every variant the machine runs and requires
  byte-identical files and identical reads for every (writer, reader) pair, damaged files included;
  `tests/isa.rs` does the same through the Rust binding. They replace the build-twice tests `test_simd.py`
  and `test_simd_parity.py`; CI runs them on x86-64, Linux arm64 and macOS arm64, and the sanitizer jobs run
  the suite under each `AURA_ISA`.
- CI tests macOS 15 and 26 on Apple Silicon and Linux arm64 (gcc and clang, the Python suite, sanitizers)
  and builds arm64 wheels with cibuildwheel (not published). The x86-64 jobs are unchanged.
- Fixed on the way: the Rust crate failed `clippy -D warnings` on Linux aarch64, where `c_char` is
  unsigned, and the non-UTF-8 path test failed on APFS, which refuses such names. The core defines
  `_DARWIN_C_SOURCE` on macOS, where `sysconf(_SC_NPROCESSORS_ONLN)` is outside POSIX.

## 0.3.0

### File format

- The format version is now **2**. Version 1 files are refused with a clear error; rewrite them from
  their source data.
- Columns that are omitted while a condition column is zero (`OMIT_WHEN_ZERO`) carry one flag byte per
  block, so a block that breaks the rule is stored in full instead of being rejected.
- Order-book blocks carry one mode byte for the price ladder. In the new mode a level's price is coded
  against the next level already resting in the book, which makes repeated snapshots of the same levels
  almost free.
- Lead prices are reset at every block, so a block never depends on the one before it.
- New lane mode `L_SPLIT` (7): a lane of IEEE bit patterns (float32 patterns of an `F32` slot, raw
  doubles) is stored as a lane of the sign and exponent bits plus the 23 or 52 mantissa bits packed raw,
  when that is smaller than `L_CDE`. The coder's size classes saw a float pattern as one 30-bit number and
  kept most of its exponent as raw bits; now the exponent is entropy coded and only the mantissa, which is
  close to random in computed statistics, is stored as is.
- New lane mode `L_RLE` (6): a lane of long runs (at most one run per three items) is stored as a lane of
  run values and a lane of run lengths, when that is smaller than `L_CDE`. Run lanes do not nest. The 26
  sample files: 53.00 MB -> 52.98 MB (funding -5.1%, NYSE trades -0.4%), all exact.
- New predictor `FLOAT_EXPR` (15): a computed float is predicted as one of 12 elementary expressions of
  one or two earlier columns (ratio, share, difference, percentage change, ...) and stored as its exact
  distance in ULPs under an order-preserving map of the bits, bit for bit for every value. New slot flag
  `F32` (`0x40`) marks float32 bit patterns so the core can read them as numbers. The 19 metric files:
  5.73 MB -> 4.52 MB (flow -51%, derivative price -55%, trade size -39%), all exact.
- New predictors `KEY_STEP` (12), `KEY_STATE` (13) and `DELTA_DIFF` (14). The keyed ones predict a value
  from the last row of the same key (any column: a symbol, an id) within the block, so a table that
  interleaves hundreds of instruments is coded per instrument; `DELTA_DIFF` predicts a column's step from
  another column's step (a receive time from the exchange time it follows). NYSE quotes 34.4 MB -> 20.9 MB,
  NYSE trades 4.47 MB -> 3.12 MB, the 26 sample files 69.97 MB -> 54.19 MB, all exact.
- Every predictor that combines reference columns (`DIFF`, `DIFF_PREV`, `CLAMP_HI`, `CLAMP_LO`,
  `PRODUCT`) carries a per-block decimal shift: references are moved into the column's units by a power
  of ten first. Notionals stored as integer ticks (`quote_qty = price * qty / 10^k`), timestamps in
  different units and prices at different decimals now relate without anyone declaring scales.
- New lane mode `L_RAW64` (4): stores 64-bit items (and optional special codes) verbatim in little-endian
  order, both at top level and inside `L_RLE` or `L_SPLIT`. The writer emits `L_RAW64` automatically
  whenever an `L_CDE` lane would exceed verbatim size or hit an internal symbol/escape-class limit.
- New slot flag `EXCEPTIONS` (`0x20`): a decimal float column keeps the few values that miss its grid
  (an average one ULP off `x.x5`, a sub-penny print, `-0.0`, an infinity) bit for bit as per-block
  exceptions, instead of falling back to raw bits or a finer scale for the whole column. Such a column
  is always read as doubles. On an integer column the same flag keeps 128-bit values beyond `int64`
  (a `decimal128` with a few big notionals) as exceptions with their high word, instead of refusing the
  column or widening every value.

### Core

- The planner prices upstream causal dependencies, per-row key hash tables and multi-context rANS state
  tables directly in its MDL objective instead of hardcoding a dependency cap, naturally forming shallow
  dependency trees on wide correlated tables while preserving multi-column relations such as `PRODUCT`.
- Encoding discovers per-slot lane modes (`L_CDE`, `L_RLE`, `L_SPLIT`), copy/decimal flags, reference
  shifts and ladder walk modes on Block 0 and reuses them across later blocks unless `AURA_PROFILE_SMALL`
  requests per-block search; flat multi-block writes encode in parallel waves across the worker pool; and
  rANS encoding uses 64-bit reciprocal multiplication instead of per-row integer division.
- Decoding keeps the 16-wide AVX2 `VPSHUFB` (`int16`) and 8-wide `VPERMD` (`int32`) hot-symbol dictionary
  fast paths active even when `K > 16`, keeps zero-copy `col_direct` active alongside aligned non-temporal
  streaming stores, vectorizes `DELTA_DIFF` and zero-shift reference predictors, and avoids 128-bit
  software division in `PRODUCT` and `scale10`.
- Added `aura_f64_round_scale` and `aura_f32_round_scale` for O(n) single-pass near-decimal grid probing,
  four-window stratified Block-0 sampling to spot late key interleaving, stack Boyer-Moore sparse-lane
  screening, and once-per-snapshot BBO rebuilds on order books.
- The planner always prices its own-history candidates (raw, step, grid) with the real lane coder; the
  order-0 estimate, which cannot see runs and copies, now only thins out the candidates that refer to other
  columns. The estimate itself codes rare values as the lane coder does (size class plus raw bits, not a
  symbol each) and knows `L_SPLIT`. With `L_SPLIT`, the 26 sample files: 52.82 MB -> 52.69 MB, all exact;
  the float metric files impact and returns are now 1.0% and 1.1% smaller than tparquet's.
- Fixed every memory-safety and undefined-behaviour finding from a fuzzing pass over the reader and the
  writer: out-of-bounds reads on damaged files, signed overflow in the predictors and the book state,
  unchecked row and child counts, and missing schema checks. The test suite runs under AddressSanitizer
  and UndefinedBehaviorSanitizer in CI, for the AVX2 and the portable build.
- The writer validates the schema when it is opened and reports exactly what is wrong.
- Small batches are gathered into full blocks, so the file no longer depends on batch size.
- Book state costs time and memory in proportion to the live levels, not to every level ever seen.
- `aura_file_slot_bytes` reports the stored size of every column.
- A book schema is limited to one price ladder and eight state columns with nothing between them;
  state columns can be read one at a time; the writer applies the reader's metadata limits; the reader
  refuses unknown prefix flags, an out-of-range block size and an unresolved plan.
- The build without AVX2 compiles without warnings.
- In a price-keyed order book the writer refuses a price of `INT64_MIN` (the depth view's mark for a
  missing level) and a negative quantity, which the depth view would misread.
- The planner treats every column alike: its own history, every earlier column as a reference, pairs of
  the best references, products, and every context mode against every earlier column are candidates for
  every column, and the real lane coder prices the finalists under one 1% rule. Column names no longer
  steer predictors, references or contexts; the lane coder may use copy symbols on any lane. On the
  26 sample files plus the order-book files: all exact, 2.4% smaller in total (NYSE trades -6.5%, futures
  trades -7.5%, NYSE quotes -3.8%); the only file that grew did so by 4 bytes.
- `aura_f64_plan_scale` picks a double column's scale by estimated size when values off the grid can be
  exceptions; `aura_f64_count_inexact` counts the values that miss a scale.
- A block's book seed may hold at most as many levels as there are child rows in earlier blocks. A 3 KB
  damaged file could claim 2^24 levels and take 4 GB before it was refused; it is now refused at once.

### Python

- `read()`, `read_table()`, `read_pandas()` and `scan()` accept `where={column: value_or_values}` row
  equality and membership filters, resolving dictionary strings up front and pruning non-matching blocks
  before decoding remaining columns.
- Streamed `float32` columns keep later off-grid values, `-0.0`, infinities and `NaN` as per-block
  exceptions instead of refusing the batch; `write_book(..., lossy=True)` rounds near-decimal IEEE-754
  tick multiples (`ticks * 0.01`), and `lossy=False` names the scale and `np.round` fix.
- Wide order-book snapshot reads (`fold=True`) open and decode the file in a single pass and transpose
  deep level grids once when unfolding.
- The streaming `Writer` also stores integer, UUID and digit-template text (ids, clock times) as numbers,
  judged on every batch held before the plan (`block_size` rows), not just the first one. Later batches
  are converted against the chosen layout instead of being judged again, so a batch whose hour or minute
  digits happen not to change, or whose UUIDs have no letters, still fits; one with other text is refused
  with a message naming the schema to declare. A template now takes every position that is a digit in all
  values when they fit 18 digits, not only the ones that change. The conversion done while planning is
  reused instead of being computed again for the write.

- Digit-template string columns (clock times such as `09:30:00.123456789`, zero-padded ids) are formatted
  back in the core (`aura_template_format`) instead of with one NumPy pass per digit: NYSE quotes read in
  0.27 s instead of 0.79 s (tparquet: 0.44 s), NYSE trades in 44 ms (tparquet: 61 ms).

- Without a schema, message columns are stored in an order found from the data, and read back in the
  caller's order (`aura:types`): the time column, then booleans, strings, 16-byte ids and integer codes of a
  few values, then integers and decimals (a column lying between others of its series, an open or a close,
  before the ones that bound it, a high or a low), then raw floats. Predictors refer only to earlier
  columns, so what they find no longer depends on how the caller ordered the table: an OHLC table written
  high-first is 7% smaller. The 26 sample files: 52.98 MB -> 52.82 MB, all exact.
- A float32 column whose values need 8 or more significant decimal digits (computed ratios) is stored as
  its 32-bit pattern instead of as decimal ticks; on the sample metric files that is 14% smaller.
- Double columns choose their scale by size and keep values off the grid as exceptions. A median column
  with 29 interpolated values one ULP off its 2-decimal grid went from raw bits (47,778 bytes) to 15,048
  bytes; NYSE trade prices with 0.09% sub-penny prints no longer need 5 decimals. Double columns that fit
  the same scale exactly keep one scale, so ask-from-bid prediction keeps working. `info()` reports
  `exceptions` per column.
- A streamed decimal double column accepts later values that are off its grid (kept as exceptions)
  instead of failing the write.
- `decimal128` (and `decimal256` within 128 bits) columns whose values do not all fit 64 bits are stored
  as 64-bit ticks plus exceptions instead of being refused. A bybit trade bundle with `decimal128(38, 9)`
  notionals that the writer used to refuse now writes and reads back exactly. Reading with
  `as_float=False` gives Python ints for values beyond `int64`.
- Floats are exact by default. Columns of short decimals are stored as scaled integers, all other
  floats as raw bits; float16 and float32 keep their type; NaN, infinities and -0.0 survive.
- Nulls work in every column type and in every batch of a streamed write.
- Arrow schemas, column order, time zones, timestamp units, dates, times, durations, decimals,
  dictionary-encoded columns and binary columns round-trip.
- Text columns of canonical integers, fixed-layout digit strings (clock times, padded ids) and UUIDs are
  stored as numbers and restored byte for byte.
- `write_book` stores a flat table of level updates as an order book and returns the same table on read.
- A wide table of book snapshots (`bid_0_price`, `bid_0_size`, ...) is stored as an order book
  automatically and read back as the same wide table (`fold=False` turns this off).
- `info()` reports compressed bytes per column, file size and overhead.
- `scan()` takes `start=` and `end=`, reports a missing file or column at once, and no longer fails on
  book blocks without level rows.
- decimal32, decimal64, string views and dictionary-encoded numeric columns keep their Arrow type. A
  NumPy read of a decimal column returns exact `decimal.Decimal` objects.
- Integers written into a `float` or `float(d)` column of an explicit schema are values, not ticks.
- A streaming `Writer` without a schema plans each column from the first block of rows rather than the
  first batch, so a small or empty first batch no longer fixes a float column's decimal places.
- Order books: a snapshot spread over several messages (bids and asks interleaved, or asks first)
  replaces the book once; `depth=` handles float time columns and files without a time column; values an
  order book cannot hold (uint64 at 2^63 and above, -0.0, negative quantities) are refused clearly.
- Lists of row dicts keep keys that first appear in later rows; Python ints of 2^63 and more are stored
  as uint64; `uuid.UUID` objects are stored as 16 bytes.
- `start=` rounds up and `end=` down between ticks; `end=<date>` means the end of that day.
- Clear errors for truncated, damaged and other-version files, metadata values that are not text or
  bytes, and a directory given as the output path.
- `Writer` writes to a temporary file and renames it on finish.

### Rust

- `ReadBuilder` and `aura head` interpret Python `aura:types` metadata by default: columns come back in
  the order written, integer/template/UUID text columns as `Column::Str`, `float32`/`float16` bit lanes as
  `Column::Float64`, decimal NaN markers as `f64::NAN`, and `uint64` columns formatted unsigned in `head`
  (`ReadBuilder::raw_columns(true)` opts out).
- Batch columns are matched to the schema by name and validated before anything is written.
- Errors have kinds, carry the file path and the OS error, and the command-line tool prints a message
  and exits with status 1 instead of panicking.
- Float values that are not exact at their decimal scale are refused unless rounding is switched on,
  or the column opts into exceptions with `Col::with_exceptions` (scale from `aura::plan_f64_scale`);
  `ColumnInfo::exceptions` and the CLI's decimals column (`2+exc`) show it.
- `range()` on a file without a time column is an error; the time column can be chosen explicitly.
- The writer writes to a temporary file and renames it on finish. `finish` on an in-memory writer is an
  error (it used to drop the bytes); use `finish_into_vec`.
- `Column::Binary` writes byte strings, and a dictionary column with an entry that is not valid UTF-8
  (a Python binary column) reads as `Column::Binary` instead of failing the whole read.
  `Column::bytes_at` reads either kind. `Column` is `#[non_exhaustive]`.
- `range()` with an excluded bound at `i64::MIN` or `i64::MAX` selects nothing; rows with a null time
  are never in a range.
- A batch shaped like an order book (groups `bids`, `asks`; child `price` then `qty`) gets the book plan
  from `write()`, so `depth()` works on it.
- `File::column_bytes` gives the stored size of every column; `aura info` prints them.
- The scanner returns only the requested columns and exposes null masks and group counts.
- The C core is compiled with the `cc` crate; `AURA_NO_SIMD=1` builds without AVX2.
- The unused `parquet-io` feature and its dependencies are gone.
- New `aura head`, `aura --version` and a fuller `aura info`.

## Earlier versions

See the git history.
