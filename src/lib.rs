//! **Aura** is a columnar file format for sequential event data such as trades, quotes, candles and L2
//! order books. Each column is predicted from earlier rows and earlier columns (a causal predictor
//! graph) and only the residuals are entropy coded; order-book quantities are predicted from a seeded
//! book state. This crate wraps the C core (`csrc/aura.c`) and adds a command-line tool, `aura`.
//!
//! # Quick start
//!
//! ```
//! use aura::{read, write, Batch, Column};
//!
//! # fn main() -> aura::Result<()> {
//! let batch = Batch::new(vec![
//!     ("ts", Column::Int64(vec![1000, 1004, 1008])),
//!     ("side", Column::Bool(vec![false, true, false])),
//!     // fixed point: 5000.00, 4999.75, 5000.25
//!     ("price", Column::Fixed64 { values: vec![500_000, 499_975, 500_025], scale: 2 }),
//!     ("qty", Column::Fixed64 { values: vec![10, 25, 15], scale: 0 }),
//! ])?;
//!
//! let path = std::env::temp_dir().join("aura_doc_quickstart.aura");
//! write(&path, &batch)?;
//!
//! // Read two columns of the rows with ts in 1004..=1008, prices as f64
//! let got = read(&path).columns(&["ts", "price"]).range(1004..=1008).floats(true).finish()?;
//! assert_eq!(got.parent_rows(), 2);
//! assert_eq!(got.column("price").unwrap().as_f64().unwrap(), &[4999.75, 5000.25]);
//! # std::fs::remove_file(&path).ok();
//! # Ok(())
//! # }
//! ```
//!
//! # Concepts
//!
//! - **Schema** ([`Schema`], [`Col`]): column names, kinds, decimal scales, nullability, the time column
//!   and, for 2-axis tables, child groups. [`write()`] infers one from the batch; presets such as
//!   [`Schema::trades`] and [`Schema::book`] pick good predictors by hand.
//! - **Batch** ([`Batch`], [`Column`]): the rows of one write or the result of one read. Columns are
//!   matched to the schema by name. Null masks are attached with [`Batch::with_nulls`] and need a
//!   nullable schema column ([`Col::nullable`]).
//! - **Scales**: integers can be fixed point ([`Column::Fixed64`], value = ticks / 10^scale). Floats are
//!   stored either as raw IEEE bits ([`RAW_FLOAT_SCALE`], [`Column::raw_f64`]) or as decimal fixed point
//!   ([`Column::decimal_f64`]); decimal storage refuses values that are not exact at the scale unless
//!   [`Writer::set_float_rounding`] allows rounding.
//! - **Blocks**: a file is a sequence of independently decodable blocks (about 65,536 parent rows each,
//!   [`Schema::with_block_size`]) with a directory that records each block's time range, so
//!   [`ReadBuilder::range`] skips blocks outside the range. [`Writer::write_batch`] gathers rows, so every
//!   block but the last is full however small the batches are.
//! - **Time column**: the column [`ReadBuilder::range`] filters on. By default the first
//!   [`Col::timestamp`] column, or a parent integer column named like a time (`ts`, `time`, ...);
//!   choose it with [`Schema::with_time_column`] or [`WriteOptions::time_column`].
//! - **Order books**: a 2-axis table whose parent rows are messages and whose child rows are level
//!   updates in two groups, `bids` then `asks` (each message lists its bid updates, then its ask
//!   updates). A child row sets the quantity resting at a price; quantity 0 removes the level. A message
//!   whose snapshot flag ([`Col::snapshot_flag`]) is set replaces both sides with the levels it lists.
//!   [`ReadBuilder::depth`] rebuilds the top-k book after every message; it needs a file written with
//!   [`Schema::book`] (or a batch that [`Batch::infer_schema`] recognises as a book). Prices cannot be
//!   `i64::MIN` and quantities cannot be negative.
//! - **Types the Python binding adds**: Python stores its own type details (time zones, unsigned and
//!   narrow types, decimals, column order, text stored as numbers) as JSON metadata (`aura:types`),
//!   described in section 9 of `docs/SPEC.md`. By default [`ReadBuilder`] and `aura head` interpret
//!   `aura:types`: columns are returned in the order written, text columns stored as numbers (integer
//!   strings, clock templates, UUIDs) come back as [`Column::Str`], `float32`/`float16` bit lanes as
//!   [`Column::Float64`], and decimal float NaN markers as `f64::NAN` (a Python `uint64` column still
//!   reads as [`Column::Int64`] with the same bits, and `aura head` prints it unsigned). A `decimal128`
//!   whose values go beyond `i64` reads as [`Column::Fixed128`] ([`ScanBlock::i128_at`] when scanning). Pass
//!   [`ReadBuilder::raw_columns`] to skip `aura:types` and read the underlying columns directly.
//!
//! Streaming writes go through [`Writer`]; block-by-block reads without per-block allocation through
//! [`Scanner`]. The `examples/` directory has complete programs for both, for nullable and string
//! columns, and for order books.
//!
//! # Building
//!
//! The C core is compiled by `build.rs` with the `cc` crate (`CC`, `CFLAGS` and cross-compilation
//! settings are honoured), without instruction-set flags: the library holds every variant of its CPU
//! family (scalar, AVX2 and AVX-512 on x86-64; scalar and NEON, with CRC32 and PMULL where the CPU has
//! them, on aarch64) and uses the best one at run time, or the one the `AURA_ISA` environment variable
//! names. Only x86_64 and aarch64 targets are supported; every build and variant reads and writes the same
//! bytes.

#![warn(missing_docs)]

/// Raw bindings to the C API in `csrc/aura.h`. Not covered by semver; the safe API does not need it.
#[doc(hidden)]
pub mod ffi;
/// Internal `aura:types` metadata helpers shared with the `aura` CLI.
#[doc(hidden)]
pub mod py_types;

mod batch;
mod error;
mod read;
mod scan;
mod schema;
mod time_order;
mod util;
mod writer;

pub use batch::{Batch, BatchColumn, Column, Group};
pub use error::{Error, ErrorKind, Result};
pub use read::{read, BlockInfo, DepthBook, File, ReadBuilder, StrDict, MAX_DEPTH};
pub use scan::{scan, ScanBlock, Scanner};
pub use schema::{
    plan_f64_scale, Axis, Col, ColumnInfo, Kind, Profile, Schema, MAX_COLUMNS, MAX_GROUPS,
    MAX_NAME_LEN, MAX_SCALE, RAW_FLOAT_SCALE,
};
pub use writer::{
    write, write_to_vec, write_to_vec_with, write_with, TimeColumn, WriteOptions, Writer,
    MAX_METADATA, MAX_METADATA_KEY, MAX_METADATA_VALUE,
};
