//! **Aura** is a columnar file format for sequential event data such as trades, quotes, candles and L2
//! order books. Each column is predicted from earlier rows and earlier columns (a causal predictor
//! graph) and only the residuals are entropy coded; order-book quantities are predicted from a seeded
//! book state. This crate wraps the C core (`csrc/`) and adds a command-line tool, `aura`.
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
//! - **Typed writes** ([`write()`], [`Writer::open`]): a flat batch's columns are passed to the core with
//!   their types, and the core decides how each one is stored (decimal scale, exceptions, nulls, the time
//!   column, the column order, the predictors) from the first rows, as for the Python binding: both
//!   write the same file for the same data.
//! - **Schema** ([`Schema`], [`Col`]): an explicit physical layout (column kinds, decimal scales,
//!   nullability, the time column and, for 2-axis tables, child groups), used for order books
//!   ([`Schema::book`]) and hand-tuned files through [`Writer::create`].
//! - **Batch** ([`Batch`], [`Column`]): the rows of one write or the result of one read. Columns are
//!   matched to the schema by name. Null masks are attached with [`Batch::with_nulls`] and need a
//!   nullable schema column ([`Col::nullable`]).
//! - **Scales**: integers can be fixed point ([`Column::Fixed64`], value = ticks / 10^scale). Floats are
//!   stored either as raw IEEE bits ([`RAW_FLOAT_SCALE`], [`Column::raw_f64`]) or as decimal fixed point
//!   ([`Column::decimal_f64`]); nothing is ever rounded: the typed writer keeps values off a decimal
//!   grid as exceptions, and an explicit decimal schema column refuses them (or keeps them with
//!   [`Col::with_exceptions`]).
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
//! - **Logical types**: every column description holds the caller's type and position (section 3.3 of
//!   `docs/SPEC.md`). By default [`ReadBuilder`] and `aura head` follow them: columns are returned in the
//!   order written, `float32`/`float16` bit lanes come back as [`Column::Float64`], binary text as
//!   [`Column::Binary`] (a `uint64` column reads as [`Column::Int64`] with the same bits, and `aura head`
//!   prints it unsigned). A decimal whose values go beyond `i64` reads as [`Column::Fixed128`]
//!   ([`ScanBlock::i128_at`] when scanning). The core does this (`aura_read`, docs/SPEC.md 11.5): the
//!   crate converts arguments and wraps what it returns.
//!
//! Streaming writes go through [`Writer`]; block-by-block reads through [`Scanner`]. The `examples/` directory has complete programs for both, for nullable and string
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

/// Arrow schema inference and streaming `RecordBatch` scanner over Aura files
/// (enabled with the `arrow` feature).
#[cfg(feature = "arrow")]
pub mod arrow_bridge;

mod batch;
mod error;
mod ohlcv;
mod port_revert;
mod read;
mod replay;
mod scan;
mod schema;
mod util;
mod writer;

pub use batch::{Batch, BatchColumn, Column, Group};
pub use error::{Error, ErrorKind, Result};
pub use ohlcv::{ohlcv, OhlcvBars, OhlcvBuilder, OhlcvInterval, OhlcvValues};
pub use port_revert::{
    check_file, hex_sha256, port_bytes, port_file, revert_bytes, revert_file, sha256_bytes,
    CheckReport, LevelColumn, OuterKind, PortOptions, PortReport, RevertOptions, RevertReport,
    SourceKind, REVERT_ATTACHMENT_NAME,
};
pub use read::{
    append, edit_notes, join, join_to_vec, read, repair, AttachmentInfo, BlockInfo, DepthBook,
    File, FilterValue, ReadBuilder, RepairReport, StrDict, TimeBound, TimeValue, MAX_DEPTH,
};
pub use replay::{
    Indexes, Replay, ReplayBlock, ReplayBook, Sizes, Step, Step64, StepV, Tops, Value,
};
pub use scan::{scan, ScanBlock, Scanner};
pub use schema::{
    Axis, Col, ColumnInfo, Kind, Profile, Schema, MAX_COLUMNS, MAX_GROUPS, MAX_NAME_LEN, MAX_SCALE,
    RAW_FLOAT_SCALE,
};
pub use writer::{
    suggest, write, write_report, write_to_vec, write_to_vec_with, write_with, AttachmentCodec,
    Book, Report, SideValue, TimeColumn, WriteOptions, Writer, MAX_ATTACHMENTS, MAX_METADATA,
    MAX_METADATA_KEY, MAX_METADATA_VALUE,
};
