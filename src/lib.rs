//! **Aura** — Causal-DAG and seeded-state columnar event format for sequential & market data.
//!
//! ### Quick Start
//! ```no_run
//! use aura::{Batch, Column, read, write};
//!
//! let batch = Batch::new(vec![
//!     ("ts",    Column::Int64(vec![1000, 1004, 1008])),
//!     ("side",  Column::Bool(vec![false, true, false])),
//!     ("price", Column::Fixed64 { values: vec![500_000, 499_975, 500_025], scale: 2 }),
//!     ("qty",   Column::Fixed64 { values: vec![10, 25, 15], scale: 0 }),
//! ]).unwrap();
//!
//! write("trades.aura", &batch).unwrap();
//! let loaded = read("trades.aura").columns(&["ts", "price"]).finish().unwrap();
//! ```

pub mod ffi;

mod batch;
mod error;
mod read;
mod scan;
mod schema;
mod util;
mod writer;

pub use batch::{Batch, BatchColumn, Column, Group};
pub use error::{Error, ErrorKind, Result};
pub use read::{read, BlockInfo, DepthBook, File, ReadBuilder, StrDict, MAX_DEPTH};
pub use scan::{scan, ScanBlock, Scanner};
pub use schema::{
    Axis, Col, ColumnInfo, Kind, Profile, Schema, MAX_COLUMNS, MAX_GROUPS, MAX_NAME_LEN, MAX_SCALE,
    RAW_FLOAT_SCALE,
};
pub use writer::{
    write, write_to_vec, write_to_vec_with, write_with, TimeColumn, WriteOptions, Writer,
    MAX_METADATA, MAX_METADATA_KEY, MAX_METADATA_VALUE,
};
