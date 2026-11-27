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

use std::collections::HashMap;
use std::ffi::{CStr, CString};
use std::fmt;
use std::ops::{Bound, RangeBounds};
use std::os::raw::{c_char, c_int, c_void};
use std::path::Path;
use std::ptr;

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Error {
    code: i32,
    message: String,
}

impl Error {
    fn from_code(code: c_int) -> Self {
        let msg = unsafe {
            let p = ffi::aura_strerror(code);
            if p.is_null() {
                "aura error".to_string()
            } else {
                CStr::from_ptr(p).to_string_lossy().into_owned()
            }
        };
        Self { code, message: msg }
    }

    pub fn custom(msg: impl Into<String>) -> Self {
        Self {
            code: -100,
            message: msg.into(),
        }
    }

    /// The C error code (`ffi::AURA_ERR_*`), or -100 for errors raised by the Rust layer.
    pub fn code(&self) -> i32 {
        self.code
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "{} (code {})", self.message, self.code)
    }
}

impl std::error::Error for Error {}

pub type Result<T> = std::result::Result<T, Error>;

fn check(rc: c_int) -> Result<()> {
    if rc == ffi::AURA_OK {
        Ok(())
    } else {
        Err(Error::from_code(rc))
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Axis {
    Parent = 0,
    Child = 1,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Profile {
    Fast = 0,
    Default = 1,
    Small = 2,
}

/// Plain-English column definition for streaming or custom schemas.
#[derive(Debug, Clone)]
pub struct Col {
    pub name: String,
    pub axis: Axis,
    pub phys_kind: u8,
    pub scale: u8,
    pub flags: u8,
    pub pred_op: u8,
    pub ref_a: Option<u8>,
    pub ref_b: Option<u8>,
    pub ctx_mode: u8,
    pub ctx_slot: Option<u8>,
    pub cond_slot: Option<u8>,
    pub domain: u8,
}

impl Col {
    fn base(name: &str, phys_kind: u8, scale: u8, domain: u8) -> Self {
        Self {
            name: name.to_string(),
            axis: Axis::Parent,
            phys_kind,
            scale,
            flags: 0,
            pred_op: ffi::AURA_OP_AUTO,
            ref_a: None,
            ref_b: None,
            ctx_mode: ffi::AURA_CTX_AUTO,
            ctx_slot: None,
            cond_slot: None,
            domain,
        }
    }

    pub fn timestamp(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 1);
        c.pred_op = ffi::AURA_OP_STEP;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    pub fn grid_timestamp(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 1);
        c.pred_op = ffi::AURA_OP_GRID;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    pub fn side(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_BOOL, 0, 0)
    }

    pub fn flag(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_BOOL, 0, 0)
    }

    pub fn price(name: &str, decimals: u8) -> Self {
        Self::base(name, ffi::AURA_KIND_INT64, decimals, 2)
    }

    pub fn qty(name: &str, decimals: u8) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, decimals, 3);
        c.flags |= ffi::AURA_SF_UNSIGNED;
        c
    }

    pub fn count(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 5);
        c.flags |= ffi::AURA_SF_UNSIGNED;
        c
    }

    pub fn seq(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 4);
        c.pred_op = ffi::AURA_OP_STEP;
        c
    }

    pub fn int(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_INT64, 0, 0)
    }

    pub fn float(name: &str, decimals: u8) -> Self {
        Self::base(name, ffi::AURA_KIND_FLOAT64, decimals, 0)
    }

    pub fn float_raw(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_FLOAT64, 255, 0)
    }

    pub fn uuid(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_BYTES16, 0, 0);
        c.pred_op = ffi::AURA_OP_RAW;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    pub fn string(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_STR, 0, 0)
    }

    pub fn child(mut self) -> Self {
        self.axis = Axis::Child;
        self
    }

    pub fn nullable(mut self) -> Self {
        self.flags |= ffi::AURA_SF_NULLABLE;
        self
    }

    pub fn snapshot_flag(mut self) -> Self {
        self.flags |= ffi::AURA_SF_SNAP_CLEAR;
        self
    }
}

/// Logical & physical schema (can be built from presets, custom `Col`s, or inferred automatically).
#[derive(Clone)]
pub struct Schema {
    raw: ffi::AuraSchema,
}

impl Schema {
    pub fn new(cols: impl IntoIterator<Item = Col>) -> Result<Self> {
        let mut raw = unsafe {
            let mut s = std::mem::zeroed::<ffi::AuraSchema>();
            ffi::aura_schema_init(&mut s);
            s
        };
        for c in cols {
            let cname =
                CString::new(c.name.as_str()).map_err(|_| Error::custom("invalid column name"))?;
            let idx = unsafe {
                ffi::aura_schema_add_slot(
                    &mut raw,
                    cname.as_ptr(),
                    c.phys_kind,
                    c.axis as u8,
                    c.scale,
                    c.flags,
                    c.pred_op,
                    c.ref_a.unwrap_or(0xFF),
                    c.ref_b.unwrap_or(0xFF),
                    c.ctx_mode,
                    c.ctx_slot.unwrap_or(0xFF),
                )
            };
            if idx < 0 {
                return Err(Error::from_code(idx));
            }
            let u = idx as usize;
            raw.slots[u].cond_slot = c.cond_slot.unwrap_or(0xFF);
            raw.slots[u].unit_domain = c.domain;
            if raw.ts_slot < 0 && c.axis == Axis::Parent && c.domain == 1 {
                raw.ts_slot = idx as i16;
            }
        }
        Ok(Self { raw })
    }

    pub fn with_groups(mut self, groups: &[(&str, i8)]) -> Result<Self> {
        if groups.len() > ffi::AURA_MAX_GROUPS {
            return Err(Error::custom("too many child groups"));
        }
        self.raw.num_groups = groups.len() as u8;
        for (i, (name, dir)) in groups.iter().enumerate() {
            let bytes = name.as_bytes();
            if bytes.is_empty() || bytes.len() >= ffi::AURA_MAX_NAME {
                return Err(Error::custom("invalid group name"));
            }
            for (j, &b) in bytes.iter().enumerate() {
                self.raw.group_names[i][j] = b as c_char;
            }
            self.raw.group_dirs[i] = *dir;
        }
        Ok(self)
    }

    pub fn with_block_size(mut self, rows: u32) -> Self {
        self.raw.block_target = rows;
        self
    }

    pub fn with_profile(mut self, profile: Profile) -> Self {
        self.raw.profile = profile as u8;
        self
    }

    /// Standard Trades preset (`ts`, `side`, `price`, `qty`, optional `seq`).
    pub fn trades(price_decimals: u8, qty_decimals: u8, with_seq: bool) -> Result<Self> {
        let mut s = Self::new([
            Col::timestamp("ts"),
            Col {
                pred_op: ffi::AURA_OP_FLIP,
                ctx_mode: ffi::AURA_CTX_DT6,
                ctx_slot: Some(0),
                ..Col::side("side")
            },
            Col {
                pred_op: ffi::AURA_OP_SIGNED_STEP,
                ref_a: Some(1),
                ctx_mode: ffi::AURA_CTX_DT_FLIP4,
                ctx_slot: Some(0),
                ..Col::price("price", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_RAW,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::qty("qty", qty_decimals)
            },
        ])?;
        if with_seq {
            let c = CString::new("seq").unwrap();
            let idx = unsafe {
                ffi::aura_schema_add_slot(
                    &mut s.raw,
                    c.as_ptr(),
                    ffi::AURA_KIND_INT64,
                    0,
                    0,
                    0,
                    ffi::AURA_OP_STEP,
                    0xFF,
                    0xFF,
                    ffi::AURA_CTX_DT6,
                    0,
                )
            };
            s.raw.slots[idx as usize].unit_domain = 4;
        }
        Ok(s)
    }

    /// Standard OHLCV Candles preset (`ts`, `open`, `close`, `high`, `low`, `volume`).
    pub fn candles(price_decimals: u8, qty_decimals: u8) -> Result<Self> {
        Self::new([
            Col::grid_timestamp("ts"),
            Col {
                pred_op: ffi::AURA_OP_STEP,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("open", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_DIFF,
                ref_a: Some(1),
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("close", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_CLAMP_HI,
                ref_a: Some(1),
                ref_b: Some(2),
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("high", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_CLAMP_LO,
                ref_a: Some(1),
                ref_b: Some(2),
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("low", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_RAW,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::qty("volume", qty_decimals)
            },
        ])
    }

    /// Standard Top-of-Book Quotes (BBO) preset (`ts`, `bid_px`, `ask_px`, `bid_qty`, `ask_qty`).
    pub fn quotes(price_decimals: u8, qty_decimals: u8) -> Result<Self> {
        Self::new([
            Col::timestamp("ts"),
            Col {
                pred_op: ffi::AURA_OP_STEP,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("bid_px", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_DIFF,
                ref_a: Some(1),
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("ask_px", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_RAW,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::qty("bid_qty", qty_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_RAW,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::qty("ask_qty", qty_decimals)
            },
        ])
    }

    /// Standard 2-Axis L2 Order Book preset (`ts`, `is_snapshot`, child `bids`/`asks`: `price`, `qty`).
    pub fn book(price_decimals: u8, qty_decimals: u8) -> Result<Self> {
        let mut s = Self::new([
            Col::timestamp("ts"),
            Col {
                pred_op: ffi::AURA_OP_FLIP,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::flag("is_snapshot").snapshot_flag()
            },
            Col {
                pred_op: ffi::AURA_OP_LADDER,
                ctx_mode: ffi::AURA_CTX_DEPTH8,
                ..Col::price("price", price_decimals).child()
            },
            Col {
                pred_op: ffi::AURA_OP_STATE,
                ref_a: Some(2),
                ctx_mode: ffi::AURA_CTX_DEPTH8,
                ..Col::qty("qty", qty_decimals).child()
            },
        ])?
        .with_groups(&[("bids", -1), ("asks", 1)])?;
        s.raw.key_mode = ffi::AURA_KEY_GROUP_PRICE;
        Ok(s)
    }

    pub fn num_slots(&self) -> usize {
        self.raw.num_slots as usize
    }

    pub fn num_groups(&self) -> usize {
        self.raw.num_groups as usize
    }

    pub fn slot_name(&self, idx: usize) -> &str {
        if idx >= self.num_slots() {
            return "";
        }
        unsafe {
            CStr::from_ptr(self.raw.slots[idx].name.as_ptr())
                .to_str()
                .unwrap_or("")
        }
    }

    pub fn raw(&self) -> &ffi::AuraSchema {
        &self.raw
    }
}

/// Column data container for in-memory reading and writing.
#[derive(Debug, Clone, PartialEq)]
pub enum Column {
    Int64(Vec<i64>),
    Fixed64 {
        values: Vec<i64>,
        scale: u8,
    },
    Float64 {
        values: Vec<f64>,
        scale: u8,
    },
    Bool(Vec<bool>),
    Bytes16(Vec<[u8; 16]>),
    /// Dictionary-coded strings: row `r` is `dict[ids[r]]`.
    ///
    /// - Writing: `dict` is local to the batch. [`Writer::write_batch`] interns it into the file's dictionary
    ///   (equal strings share one entry across batches, new strings may appear in any batch) and rewrites
    ///   `ids` accordingly; an id outside `0..dict.len()` on a non-null row is an error. Strings may hold
    ///   any UTF-8, including NUL and the empty string.
    /// - Reading: `dict` is the file's whole dictionary (all batches, first-seen order) and `ids` index it,
    ///   so `ids` usually differ from the ones written. An entry that is not valid UTF-8 (possible in files
    ///   written through the C API) is reported as an error; use [`File::str_dict`] for the raw bytes.
    Str {
        ids: Vec<i32>,
        dict: Vec<String>,
    },
}

impl Column {
    pub fn len(&self) -> usize {
        match self {
            Column::Int64(v) => v.len(),
            Column::Fixed64 { values, .. } => values.len(),
            Column::Float64 { values, .. } => values.len(),
            Column::Bool(v) => v.len(),
            Column::Bytes16(v) => v.len(),
            Column::Str { ids, .. } => ids.len(),
        }
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    pub fn as_i64(&self) -> Option<&[i64]> {
        match self {
            Column::Int64(v) | Column::Fixed64 { values: v, .. } => Some(v),
            _ => None,
        }
    }

    pub fn as_f64(&self) -> Option<&[f64]> {
        match self {
            Column::Float64 { values, .. } => Some(values),
            _ => None,
        }
    }

    pub fn as_bool(&self) -> Option<&[bool]> {
        match self {
            Column::Bool(v) => Some(v),
            _ => None,
        }
    }

    pub fn as_bytes16(&self) -> Option<&[[u8; 16]]> {
        match self {
            Column::Bytes16(v) => Some(v),
            _ => None,
        }
    }
}

/// A 1-axis or 2-axis batch of named columns.
#[derive(Debug, Clone)]
pub struct Batch {
    pub parent_rows: usize,
    pub child_rows: usize,
    pub groups: Vec<(String, i8, Vec<i64>)>,
    pub columns: Vec<(String, Axis, Column, Option<Vec<u8>>)>,
}

impl Batch {
    /// Construct a flat (1-axis) batch from `(name, Column)` pairs.
    pub fn new(cols: impl IntoIterator<Item = (impl Into<String>, Column)>) -> Result<Self> {
        let mut columns = Vec::new();
        let mut nrows: Option<usize> = None;
        for (name, col) in cols {
            let n = col.len();
            if let Some(exp) = nrows {
                if n != exp {
                    return Err(Error::custom("column row count mismatch"));
                }
            } else {
                nrows = Some(n);
            }
            columns.push((name.into(), Axis::Parent, col, None));
        }
        Ok(Self {
            parent_rows: nrows.unwrap_or(0),
            child_rows: 0,
            groups: Vec::new(),
            columns,
        })
    }

    /// Construct a 2-axis (`Parent -> Child`) batch (e.g. L2 Order Book messages + level items).
    pub fn new_grouped(
        parent_cols: impl IntoIterator<Item = (impl Into<String>, Column)>,
        groups: impl IntoIterator<Item = (impl Into<String>, i8, Vec<i64>)>,
        child_cols: impl IntoIterator<Item = (impl Into<String>, Column)>,
    ) -> Result<Self> {
        let mut columns = Vec::new();
        let mut p_rows: Option<usize> = None;
        for (name, col) in parent_cols {
            if let Some(exp) = p_rows {
                if col.len() != exp {
                    return Err(Error::custom("parent column row count mismatch"));
                }
            } else {
                p_rows = Some(col.len());
            }
            columns.push((name.into(), Axis::Parent, col, None));
        }
        let grp_vec: Vec<(String, i8, Vec<i64>)> = groups
            .into_iter()
            .map(|(n, d, v)| (n.into(), d, v))
            .collect();
        let pr = p_rows.unwrap_or_else(|| grp_vec.first().map(|g| g.2.len()).unwrap_or(0));
        let mut sum_c = 0usize;
        for g in &grp_vec {
            if g.2.len() != pr {
                return Err(Error::custom("group count length mismatch"));
            }
            sum_c += g.2.iter().map(|&x| x as usize).sum::<usize>();
        }
        for (name, col) in child_cols {
            if col.len() != sum_c {
                return Err(Error::custom("child column row count mismatch"));
            }
            columns.push((name.into(), Axis::Child, col, None));
        }
        Ok(Self {
            parent_rows: pr,
            child_rows: sum_c,
            groups: grp_vec,
            columns,
        })
    }

    pub fn column(&self, name: &str) -> Option<&Column> {
        self.columns
            .iter()
            .find(|(n, _, _, _)| n == name)
            .map(|(_, _, c, _)| c)
    }

    pub fn infer_schema(&self) -> Result<Schema> {
        let cols: Vec<Col> = self
            .columns
            .iter()
            .map(|(name, axis, col, nulls)| {
                let (pk, sc) = match col {
                    Column::Int64(_) => (ffi::AURA_KIND_INT64, 0),
                    Column::Fixed64 { scale, .. } => (ffi::AURA_KIND_INT64, *scale),
                    Column::Float64 { scale, .. } => (ffi::AURA_KIND_FLOAT64, *scale),
                    Column::Bool(_) => (ffi::AURA_KIND_BOOL, 0),
                    Column::Bytes16(_) => (ffi::AURA_KIND_BYTES16, 0),
                    Column::Str { .. } => (ffi::AURA_KIND_STR, 0),
                };
                let mut c = Col::base(name, pk, sc, 0);
                c.axis = *axis;
                if nulls.is_some() {
                    c.flags |= ffi::AURA_SF_NULLABLE;
                }
                c
            })
            .collect();
        let mut s = Schema::new(cols)?;
        if !self.groups.is_empty() {
            let gspec: Vec<(&str, i8)> = self
                .groups
                .iter()
                .map(|(n, d, _)| (n.as_str(), *d))
                .collect();
            s = s.with_groups(&gspec)?;
        }
        Ok(s)
    }
}

/// Streaming writer for `.aura` files or in-memory buffers.
pub struct Writer {
    ptr: *mut ffi::AuraWriter,
}

unsafe impl Send for Writer {}

impl Writer {
    pub fn create(path: impl AsRef<Path>, schema: &Schema) -> Result<Self> {
        let cpath = CString::new(path.as_ref().to_string_lossy().as_bytes())
            .map_err(|_| Error::custom("invalid path"))?;
        let mut ptr = ptr::null_mut();
        check(unsafe { ffi::aura_writer_open_file(&mut ptr, cpath.as_ptr(), &schema.raw) })?;
        Ok(Self { ptr })
    }

    pub fn create_memory(schema: &Schema) -> Result<Self> {
        let mut ptr = ptr::null_mut();
        check(unsafe { ffi::aura_writer_open_buf(&mut ptr, &schema.raw) })?;
        Ok(Self { ptr })
    }

    pub fn set_metadata(&mut self, key: &str, value: &[u8]) -> Result<()> {
        let ckey = CString::new(key).map_err(|_| Error::custom("invalid metadata key"))?;
        check(unsafe {
            ffi::aura_writer_set_meta(self.ptr, ckey.as_ptr(), value.as_ptr(), value.len() as u32)
        })
    }

    /// Intern `strings` into the dictionary of string column `slot_idx` and return their file-wide ids.
    fn intern(&mut self, slot_idx: usize, strings: &[String]) -> Result<Vec<i32>> {
        let total: usize = strings.iter().map(|s| s.len()).sum();
        let mut bytes = Vec::with_capacity(total);
        let mut offsets = Vec::with_capacity(strings.len() + 1);
        offsets.push(0i64);
        for s in strings {
            bytes.extend_from_slice(s.as_bytes());
            offsets.push(bytes.len() as i64);
        }
        let mut ids = vec![0i32; strings.len()];
        check(unsafe {
            ffi::aura_writer_intern(
                self.ptr,
                slot_idx as u32,
                bytes.as_ptr(),
                offsets.as_ptr(),
                strings.len() as i64,
                ids.as_mut_ptr(),
            )
        })?;
        Ok(ids)
    }

    /// Write one batch. String columns are interned first (see [`Column::Str`]); interned strings stay in
    /// the file's dictionary even if the batch itself is then rejected.
    pub fn write_batch(&mut self, batch: &Batch) -> Result<()> {
        /* Intern each string column's batch-local dictionary and rewrite its ids to file-wide ids */
        let mut str_ids: Vec<Option<Vec<i32>>> = vec![None; batch.columns.len()];
        for (idx, (_, _, col, _)) in batch.columns.iter().enumerate() {
            if let Column::Str { ids, dict } = col {
                let map = self.intern(idx, dict)?;
                let identity = map.iter().enumerate().all(|(i, &g)| g as usize == i);
                let in_range = ids.iter().all(|&id| (id as u32 as usize) < map.len());
                if !(identity && in_range) {
                    /* -1 marks an id outside the batch dictionary: the core rejects it on a non-null row */
                    let remapped = ids
                        .iter()
                        .map(|&id| map.get(id as u32 as usize).copied().unwrap_or(-1))
                        .collect();
                    str_ids[idx] = Some(remapped);
                }
            }
        }

        let mut bool_scratch: Vec<Vec<u8>> = Vec::new();
        let mut cin: Vec<ffi::AuraColIn> = Vec::with_capacity(batch.columns.len());
        for (idx, (_, _, col, nulls)) in batch.columns.iter().enumerate() {
            let nptr = nulls.as_ref().map(|n| n.as_ptr()).unwrap_or(ptr::null());
            match col {
                Column::Int64(v) | Column::Fixed64 { values: v, .. } => cin.push(ffi::AuraColIn {
                    data: v.as_ptr() as *const c_void,
                    nulls: nptr,
                    input_is_f64: 0,
                }),
                Column::Float64 { values, .. } => cin.push(ffi::AuraColIn {
                    data: values.as_ptr() as *const c_void,
                    nulls: nptr,
                    input_is_f64: 1,
                }),
                Column::Bool(v) => {
                    let bytes: Vec<u8> = v.iter().map(|&b| b as u8).collect();
                    bool_scratch.push(bytes);
                    let bptr = bool_scratch.last().unwrap().as_ptr();
                    cin.push(ffi::AuraColIn {
                        data: bptr as *const c_void,
                        nulls: nptr,
                        input_is_f64: 0,
                    });
                }
                Column::Bytes16(v) => cin.push(ffi::AuraColIn {
                    data: v.as_ptr() as *const c_void,
                    nulls: nptr,
                    input_is_f64: 0,
                }),
                Column::Str { ids, .. } => cin.push(ffi::AuraColIn {
                    data: str_ids[idx].as_ref().unwrap_or(ids).as_ptr() as *const c_void,
                    nulls: nptr,
                    input_is_f64: 0,
                }),
            }
        }

        let g_ptrs: Vec<*const i64> = batch.groups.iter().map(|(_, _, v)| v.as_ptr()).collect();
        let gp = if g_ptrs.is_empty() {
            ptr::null()
        } else {
            g_ptrs.as_ptr()
        };

        check(unsafe {
            ffi::aura_writer_write_batch(
                self.ptr,
                batch.parent_rows as i64,
                batch.child_rows as i64,
                gp,
                cin.as_ptr(),
            )
        })
    }

    pub fn finish(self) -> Result<()> {
        check(unsafe { ffi::aura_writer_finish(self.ptr) })
    }

    pub fn finish_into_vec(self) -> Result<Vec<u8>> {
        check(unsafe { ffi::aura_writer_finish(self.ptr) })?;
        let mut len: i64 = 0;
        let p = unsafe { ffi::aura_writer_buf_data(self.ptr, &mut len) };
        if p.is_null() || len < 0 {
            return Err(Error::custom("not an in-memory writer"));
        }
        let slice = unsafe { std::slice::from_raw_parts(p, len as usize) };
        Ok(slice.to_vec())
    }
}

impl Drop for Writer {
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            unsafe { ffi::aura_writer_close(self.ptr) };
        }
    }
}

/// Write a `Batch` to a file path with zero-configuration `AUTO` discovery.
pub fn write(path: impl AsRef<Path>, batch: &Batch) -> Result<()> {
    let schema = batch.infer_schema()?;
    let mut w = Writer::create(path, &schema)?;
    w.write_batch(batch)?;
    w.finish()
}

/// Write a `Batch` to an in-memory `Vec<u8>` with zero-configuration `AUTO` discovery.
pub fn write_to_vec(batch: &Batch) -> Result<Vec<u8>> {
    let schema = batch.infer_schema()?;
    let mut w = Writer::create_memory(&schema)?;
    w.write_batch(batch)?;
    w.finish_into_vec()
}

/// Materialized Top-K L2 Order Book snapshot view.
#[derive(Debug, Clone)]
pub struct DepthBook {
    pub rows: usize,
    pub depth: usize,
    pub ts: Vec<i64>,
    pub bid_px: Vec<f64>,
    pub bid_qty: Vec<f64>,
    pub ask_px: Vec<f64>,
    pub ask_qty: Vec<f64>,
}

/// Borrowed view of one string column's dictionary in Arrow layout: entry `i` is
/// `bytes()[offsets()[i] as usize..offsets()[i + 1] as usize]`. Entries are arbitrary bytes.
#[derive(Debug, Clone, Copy)]
pub struct StrDict<'a> {
    offsets: &'a [i64],
    bytes: &'a [u8],
}

impl<'a> StrDict<'a> {
    pub fn len(&self) -> usize {
        self.offsets.len() - 1
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Entry `id`, or `None` if out of range.
    pub fn get(&self, id: usize) -> Option<&'a [u8]> {
        if id >= self.len() {
            return None;
        }
        Some(&self.bytes[self.offsets[id] as usize..self.offsets[id + 1] as usize])
    }

    /// `len() + 1` offsets into [`StrDict::bytes`], starting at 0.
    pub fn offsets(&self) -> &'a [i64] {
        self.offsets
    }

    /// All entries concatenated.
    pub fn bytes(&self) -> &'a [u8] {
        self.bytes
    }

    pub fn iter(&self) -> impl Iterator<Item = &'a [u8]> + 'a {
        let (offsets, bytes) = (self.offsets, self.bytes);
        offsets
            .windows(2)
            .map(move |w| &bytes[w[0] as usize..w[1] as usize])
    }

    /// The entries as UTF-8 strings; an entry that is not valid UTF-8 is an error.
    pub fn to_strings(&self) -> Result<Vec<String>> {
        self.iter()
            .enumerate()
            .map(|(i, b)| {
                std::str::from_utf8(b).map(str::to_owned).map_err(|e| {
                    Error::custom(format!(
                        "string dictionary entry {i} is not valid UTF-8 ({e})"
                    ))
                })
            })
            .collect()
    }
}

/// Opened `.aura` file (mmap-backed or borrowed memory).
pub struct File {
    ptr: *mut ffi::AuraFile,
    _owned_bytes: Option<Vec<u8>>,
}

unsafe impl Send for File {}
unsafe impl Sync for File {}

impl File {
    pub fn open(path: impl AsRef<Path>) -> Result<Self> {
        let cpath = CString::new(path.as_ref().to_string_lossy().as_bytes())
            .map_err(|_| Error::custom("invalid path"))?;
        let mut ptr = ptr::null_mut();
        check(unsafe { ffi::aura_file_open_path(&mut ptr, cpath.as_ptr(), 1) })?;
        Ok(Self {
            ptr,
            _owned_bytes: None,
        })
    }

    pub fn from_bytes(bytes: Vec<u8>) -> Result<Self> {
        Self::from_bytes_opts(bytes, true)
    }

    /// Like [`File::from_bytes`], choosing whether the header and footer CRC32s are checked at open.
    /// (Block CRCs are chosen per read with [`ReadBuilder::verify_crc`]; a string dictionary's own CRC32 is
    /// always checked when it is first decoded.)
    pub fn from_bytes_opts(bytes: Vec<u8>, verify_crc: bool) -> Result<Self> {
        let mut ptr = ptr::null_mut();
        check(unsafe {
            ffi::aura_file_open_mem(
                &mut ptr,
                bytes.as_ptr(),
                bytes.len() as i64,
                verify_crc as c_int,
            )
        })?;
        Ok(Self {
            ptr,
            _owned_bytes: Some(bytes),
        })
    }

    /// Raw dictionary of string column `slot_idx` (decoded on first use, shared by later calls and threads).
    pub fn str_dict(&self, slot_idx: usize) -> Result<StrDict<'_>> {
        if slot_idx >= ffi::AURA_MAX_SLOTS {
            return Err(Error::from_code(ffi::AURA_ERR_ARGS));
        }
        let mut count = 0i64;
        let mut offs: *const i64 = ptr::null();
        let mut bytes: *const u8 = ptr::null();
        check(unsafe {
            ffi::aura_file_str_dict(self.ptr, slot_idx as u32, &mut count, &mut offs, &mut bytes)
        })?;
        if count < 0 || offs.is_null() || bytes.is_null() {
            return Err(Error::from_code(ffi::AURA_ERR_CORRUPT));
        }
        /* The core guarantees offsets[0] == 0, non-decreasing offsets and offsets[count] bytes behind `bytes`;
        both buffers live until aura_file_close, i.e. until this File is dropped. */
        let offsets = unsafe { std::slice::from_raw_parts(offs, count as usize + 1) };
        let nbytes = offsets[count as usize] as usize;
        let bytes = unsafe { std::slice::from_raw_parts(bytes, nbytes) };
        Ok(StrDict { offsets, bytes })
    }

    pub fn schema(&self) -> Schema {
        let raw = unsafe { *ffi::aura_file_schema(self.ptr) };
        Schema { raw }
    }

    pub fn num_blocks(&self) -> usize {
        unsafe { ffi::aura_file_num_blocks(self.ptr) as usize }
    }

    pub fn parent_rows(&self) -> usize {
        unsafe { ffi::aura_file_parent_rows(self.ptr) as usize }
    }

    pub fn child_rows(&self) -> usize {
        unsafe { ffi::aura_file_child_rows(self.ptr) as usize }
    }

    pub fn block_info(&self, idx: usize) -> Option<ffi::AuraBlockInfo> {
        let p = unsafe { ffi::aura_file_block_info(self.ptr, idx as i64) };
        if p.is_null() {
            None
        } else {
            Some(unsafe { *p })
        }
    }

    pub fn metadata(&self) -> HashMap<String, Vec<u8>> {
        let mut map = HashMap::new();
        let n = unsafe { ffi::aura_file_meta_count(self.ptr) };
        for i in 0..n {
            unsafe {
                let kp = ffi::aura_file_meta_key(self.ptr, i);
                let mut vlen: u32 = 0;
                let vp = ffi::aura_file_meta_val(self.ptr, i, &mut vlen);
                if !kp.is_null() {
                    let k = CStr::from_ptr(kp).to_string_lossy().into_owned();
                    let v = if vp.is_null() || vlen == 0 {
                        Vec::new()
                    } else {
                        std::slice::from_raw_parts(vp, vlen as usize).to_vec()
                    };
                    map.insert(k, v);
                }
            }
        }
        map
    }

    pub fn query(&self) -> ReadBuilder<'_> {
        ReadBuilder {
            file: Some(self),
            path: None,
            cols: None,
            start_ts: None,
            end_ts: None,
            as_float: false,
            threads: 0,
            verify_crc: true,
        }
    }
}

impl Drop for File {
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            unsafe { ffi::aura_file_close(self.ptr) };
        }
    }
}

/// Ergonomic query builder returned by `aura::read(path)` or `file.query()`.
pub struct ReadBuilder<'a> {
    file: Option<&'a File>,
    path: Option<std::path::PathBuf>,
    cols: Option<Vec<String>>,
    start_ts: Option<i64>,
    end_ts: Option<i64>,
    as_float: bool,
    threads: i32,
    verify_crc: bool,
}

pub fn read(path: impl AsRef<Path>) -> ReadBuilder<'static> {
    ReadBuilder {
        file: None,
        path: Some(path.as_ref().to_path_buf()),
        cols: None,
        start_ts: None,
        end_ts: None,
        as_float: false,
        threads: 0,
        verify_crc: true,
    }
}

impl<'a> ReadBuilder<'a> {
    pub fn columns(mut self, cols: &[&str]) -> Self {
        self.cols = Some(cols.iter().map(|s| (*s).to_string()).collect());
        self
    }

    pub fn range(mut self, range: impl RangeBounds<i64>) -> Self {
        self.start_ts = match range.start_bound() {
            Bound::Included(&t) => Some(t),
            Bound::Excluded(&t) => Some(t.saturating_add(1)),
            Bound::Unbounded => None,
        };
        self.end_ts = match range.end_bound() {
            Bound::Included(&t) => Some(t),
            Bound::Excluded(&t) => Some(t.saturating_sub(1)),
            Bound::Unbounded => None,
        };
        self
    }

    pub fn floats(mut self, yes: bool) -> Self {
        self.as_float = yes;
        self
    }

    pub fn threads(mut self, n: i32) -> Self {
        self.threads = n;
        self
    }

    pub fn verify_crc(mut self, yes: bool) -> Self {
        self.verify_crc = yes;
        self
    }

    /// Materialize a dense Top-K L2 Order Book snapshot (`depth = 1` for BBO, `depth = 10` for Top-10).
    pub fn depth(self, k: usize) -> Result<DepthBook> {
        let owned;
        let f = match self.file {
            Some(f) => f,
            None => {
                owned = File::open(self.path.as_ref().unwrap())?;
                &owned
            }
        };
        let (mut b0, mut b1, mut pr, mut cr) = (0i64, 0i64, 0i64, 0i64);
        check(unsafe {
            ffi::aura_file_select_blocks(
                f.ptr,
                self.start_ts.is_some() as c_int,
                self.start_ts.unwrap_or(0),
                self.end_ts.is_some() as c_int,
                self.end_ts.unwrap_or(0),
                &mut b0,
                &mut b1,
                &mut pr,
                &mut cr,
            )
        })?;
        let rows = pr as usize;
        let mut ts = vec![0i64; rows];
        let mut bid_px = vec![0.0f64; rows * k];
        let mut bid_qty = vec![0.0f64; rows * k];
        let mut ask_px = vec![0.0f64; rows * k];
        let mut ask_qty = vec![0.0f64; rows * k];
        check(unsafe {
            ffi::aura_file_read_depth(
                f.ptr,
                b0,
                b1,
                k as i32,
                1,
                ts.as_mut_ptr(),
                bid_px.as_mut_ptr() as *mut c_void,
                bid_qty.as_mut_ptr() as *mut c_void,
                ask_px.as_mut_ptr() as *mut c_void,
                ask_qty.as_mut_ptr() as *mut c_void,
                self.threads,
                self.verify_crc as c_int,
            )
        })?;

        /* Exact row-level timestamp trim if start_ts / end_ts specified */
        if self.start_ts.is_some() || self.end_ts.is_some() {
            let mut keep = Vec::new();
            for (i, &t) in ts.iter().enumerate() {
                if let Some(lo) = self.start_ts {
                    if t < lo {
                        continue;
                    }
                }
                if let Some(hi) = self.end_ts {
                    if t > hi {
                        continue;
                    }
                }
                keep.push(i);
            }
            if keep.len() < rows {
                let nr = keep.len();
                let mut nts = Vec::with_capacity(nr);
                let mut nbp = Vec::with_capacity(nr * k);
                let mut nbq = Vec::with_capacity(nr * k);
                let mut nap = Vec::with_capacity(nr * k);
                let mut naq = Vec::with_capacity(nr * k);
                for i in keep {
                    nts.push(ts[i]);
                    nbp.extend_from_slice(&bid_px[i * k..(i + 1) * k]);
                    nbq.extend_from_slice(&bid_qty[i * k..(i + 1) * k]);
                    nap.extend_from_slice(&ask_px[i * k..(i + 1) * k]);
                    naq.extend_from_slice(&ask_qty[i * k..(i + 1) * k]);
                }
                return Ok(DepthBook {
                    rows: nr,
                    depth: k,
                    ts: nts,
                    bid_px: nbp,
                    bid_qty: nbq,
                    ask_px: nap,
                    ask_qty: naq,
                });
            }
        }

        Ok(DepthBook {
            rows,
            depth: k,
            ts,
            bid_px,
            bid_qty,
            ask_px,
            ask_qty,
        })
    }

    pub fn finish(self) -> Result<Batch> {
        let owned;
        let f = match self.file {
            Some(f) => f,
            None => {
                owned = File::open(self.path.as_ref().unwrap())?;
                &owned
            }
        };
        let schema = f.schema();
        let nslots = schema.num_slots();

        let mut want_mask = ffi::AuraMask::default();
        let mut order: Vec<usize> = Vec::new();
        if let Some(ref names) = self.cols {
            for nm in names {
                let mut found = None;
                for i in 0..nslots {
                    if schema.slot_name(i) == nm {
                        found = Some(i);
                        break;
                    }
                }
                let idx = found.ok_or_else(|| Error::custom(format!("unknown column: {nm}")))?;
                want_mask.set(idx);
                order.push(idx);
            }
        } else {
            for i in 0..nslots {
                want_mask.set(i);
                order.push(i);
            }
        }

        /* If row-level timestamp filtering is active, ensure ts_slot is also decoded */
        let need_ts_filter = self.start_ts.is_some() || self.end_ts.is_some();
        let ts_idx = if schema.raw.ts_slot >= 0 {
            Some(schema.raw.ts_slot as usize)
        } else {
            None
        };
        let mut decode_mask = want_mask;
        if need_ts_filter {
            if let Some(ti) = ts_idx {
                decode_mask.set(ti);
            }
        }

        let (mut b0, mut b1, mut pr, mut cr) = (0i64, 0i64, 0i64, 0i64);
        check(unsafe {
            ffi::aura_file_select_blocks(
                f.ptr,
                self.start_ts.is_some() as c_int,
                self.start_ts.unwrap_or(0),
                self.end_ts.is_some() as c_int,
                self.end_ts.unwrap_or(0),
                &mut b0,
                &mut b1,
                &mut pr,
                &mut cr,
            )
        })?;
        let p_rows = pr as usize;
        let c_rows = cr as usize;

        /* Allocate output buffers only for columns in decode_mask */
        let mut i64_bufs: Vec<Option<Vec<i64>>> = (0..nslots).map(|_| None).collect();
        let mut f64_bufs: Vec<Option<Vec<f64>>> = (0..nslots).map(|_| None).collect();
        let mut u8_bufs: Vec<Option<Vec<u8>>> = (0..nslots).map(|_| None).collect();
        let mut b16_bufs: Vec<Option<Vec<[u8; 16]>>> = (0..nslots).map(|_| None).collect();
        let mut i32_bufs: Vec<Option<Vec<i32>>> = (0..nslots).map(|_| None).collect();
        let mut null_bufs: Vec<Option<Vec<u8>>> = (0..nslots).map(|_| None).collect();

        let mut c_outs = [ffi::AuraColOut {
            data: ptr::null_mut(),
            nulls: ptr::null_mut(),
            out_is_f64: 0,
        }; ffi::AURA_MAX_SLOTS];

        for i in 0..nslots {
            if !decode_mask.has(i) {
                continue;
            }
            let sl = &schema.raw.slots[i];
            let n = if sl.axis == 0 { p_rows } else { c_rows };
            if (sl.slot_flags & ffi::AURA_SF_NULLABLE) != 0 {
                let mut nb = vec![0u8; n];
                c_outs[i].nulls = nb.as_mut_ptr();
                null_bufs[i] = Some(nb);
            }
            let want_f64 = sl.phys_kind == ffi::AURA_KIND_FLOAT64
                || (self.as_float && sl.phys_kind == ffi::AURA_KIND_INT64 && sl.scale > 0);
            /* Keep ts_slot as i64 if only decoded for filtering */
            let want_f64 = if Some(i) == ts_idx && !want_mask.has(i) {
                false
            } else {
                want_f64
            };

            match sl.phys_kind {
                ffi::AURA_KIND_INT64 | ffi::AURA_KIND_FLOAT64 => {
                    if want_f64 {
                        let mut v = vec![0.0f64; n];
                        c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                        c_outs[i].out_is_f64 = 1;
                        f64_bufs[i] = Some(v);
                    } else {
                        let mut v = vec![0i64; n];
                        c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                        c_outs[i].out_is_f64 = 0;
                        i64_bufs[i] = Some(v);
                    }
                }
                ffi::AURA_KIND_BOOL => {
                    let mut v = vec![0u8; n];
                    c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                    u8_bufs[i] = Some(v);
                }
                ffi::AURA_KIND_BYTES16 => {
                    let mut v = vec![[0u8; 16]; n];
                    c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                    b16_bufs[i] = Some(v);
                }
                ffi::AURA_KIND_STR => {
                    let mut v = vec![0i32; n];
                    c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                    i32_bufs[i] = Some(v);
                }
                _ => {}
            }
        }

        let ng = schema.num_groups();
        let mut g_vecs: Vec<Vec<i64>> = (0..ng).map(|_| vec![0i64; p_rows]).collect();
        let mut g_ptrs: Vec<*mut i64> = g_vecs.iter_mut().map(|v| v.as_mut_ptr()).collect();
        let gp = if g_ptrs.is_empty() {
            ptr::null_mut()
        } else {
            g_ptrs.as_mut_ptr()
        };

        check(unsafe {
            ffi::aura_file_read_blocks(
                f.ptr,
                b0,
                b1,
                &decode_mask,
                c_outs.as_mut_ptr(),
                gp,
                self.threads,
                self.verify_crc as c_int,
            )
        })?;

        /* Exact row-level timestamp filtering if start_ts / end_ts specified */
        let mut p_keep: Option<Vec<bool>> = None;
        let mut c_keep: Option<Vec<bool>> = None;
        let mut out_p_rows = p_rows;
        let mut out_c_rows = c_rows;

        if need_ts_filter && p_rows > 0 {
            if let Some(ti) = ts_idx {
                let mut pm = vec![true; p_rows];
                let mut kept_p = 0usize;
                if let Some(ref tv) = i64_bufs[ti] {
                    for (r, &t) in tv.iter().enumerate() {
                        if let Some(lo) = self.start_ts {
                            if t < lo {
                                pm[r] = false;
                            }
                        }
                        if let Some(hi) = self.end_ts {
                            if t > hi {
                                pm[r] = false;
                            }
                        }
                        if pm[r] {
                            kept_p += 1;
                        }
                    }
                } else if let Some(ref tv) = f64_bufs[ti] {
                    let scale = schema.raw.slots[ti].scale;
                    let mul = 10f64.powi(scale as i32);
                    for (r, &tf) in tv.iter().enumerate() {
                        let t = (tf * mul).round() as i64;
                        if let Some(lo) = self.start_ts {
                            if t < lo {
                                pm[r] = false;
                            }
                        }
                        if let Some(hi) = self.end_ts {
                            if t > hi {
                                pm[r] = false;
                            }
                        }
                        if pm[r] {
                            kept_p += 1;
                        }
                    }
                }
                if kept_p < p_rows {
                    out_p_rows = kept_p;
                    if ng > 0 && c_rows > 0 {
                        let mut cm = Vec::with_capacity(c_rows);
                        let mut kept_c = 0usize;
                        for r in 0..p_rows {
                            let msg_c: usize = g_vecs.iter().map(|gv| gv[r] as usize).sum();
                            if pm[r] {
                                kept_c += msg_c;
                            }
                            cm.extend(std::iter::repeat(pm[r]).take(msg_c));
                        }
                        out_c_rows = kept_c;
                        c_keep = Some(cm);
                    }
                    for gv in &mut g_vecs {
                        let mut idx = 0usize;
                        gv.retain(|_| {
                            let k = pm[idx];
                            idx += 1;
                            k
                        });
                    }
                    p_keep = Some(pm);
                }
            }
        }

        fn filter_vec<T>(v: Vec<T>, keep: &Option<Vec<bool>>) -> Vec<T> {
            match keep {
                Some(m) => v
                    .into_iter()
                    .zip(m.iter())
                    .filter_map(|(x, &k)| if k { Some(x) } else { None })
                    .collect(),
                None => v,
            }
        }

        let mut columns = Vec::with_capacity(order.len());
        for idx in order {
            let sl = &schema.raw.slots[idx];
            let axis = if sl.axis == 0 {
                Axis::Parent
            } else {
                Axis::Child
            };
            let mask_ref = if sl.axis == 0 { &p_keep } else { &c_keep };
            let name = schema.slot_name(idx).to_string();
            let col = if let Some(v) = f64_bufs[idx].take() {
                Column::Float64 {
                    values: filter_vec(v, mask_ref),
                    scale: sl.scale,
                }
            } else if let Some(v) = i64_bufs[idx].take() {
                let fv = filter_vec(v, mask_ref);
                if sl.scale > 0 {
                    Column::Fixed64 {
                        values: fv,
                        scale: sl.scale,
                    }
                } else {
                    Column::Int64(fv)
                }
            } else if let Some(v) = u8_bufs[idx].take() {
                let fv = filter_vec(v, mask_ref);
                Column::Bool(fv.into_iter().map(|b| b != 0).collect())
            } else if let Some(v) = b16_bufs[idx].take() {
                Column::Bytes16(filter_vec(v, mask_ref))
            } else if let Some(ids) = i32_bufs[idx].take() {
                let dict = f
                    .str_dict(idx)?
                    .to_strings()
                    .map_err(|e| Error::custom(format!("column '{name}': {}", e.message)))?;
                Column::Str {
                    ids: filter_vec(ids, mask_ref),
                    dict,
                }
            } else {
                return Err(Error::custom("missing decoded buffer"));
            };
            let nb = null_bufs[idx].take().map(|n| filter_vec(n, mask_ref));
            columns.push((name, axis, col, nb));
        }

        let groups = (0..ng)
            .map(|g| {
                let gname = unsafe {
                    CStr::from_ptr(schema.raw.group_names[g].as_ptr())
                        .to_string_lossy()
                        .into_owned()
                };
                (gname, schema.raw.group_dirs[g], g_vecs[g].clone())
            })
            .collect();

        Ok(Batch {
            parent_rows: out_p_rows,
            child_rows: out_c_rows,
            groups,
            columns,
        })
    }
}

/// Zero-allocation L2-resident block scanner (`for blk in aura::scan("trades.aura")?`).
pub struct Scanner {
    file: File,
    buf: *mut ffi::AuraBlockBuf,
    want_mask: ffi::AuraMask,
    cur_block: i64,
    end_block: i64,
    verify_crc: bool,
}

unsafe impl Send for Scanner {}

pub struct ScanBlock<'a> {
    buf: &'a ffi::AuraBlockBuf,
    schema: ffi::AuraSchema,
}

impl<'a> ScanBlock<'a> {
    pub fn parent_rows(&self) -> usize {
        self.buf.parent_rows as usize
    }

    pub fn child_rows(&self) -> usize {
        self.buf.child_rows as usize
    }

    pub fn i64_slice(&self, slot_idx: usize) -> Option<&[i64]> {
        if slot_idx >= self.schema.num_slots as usize || self.buf.col_is_f64[slot_idx] != 0 {
            return None;
        }
        let sl = &self.schema.slots[slot_idx];
        if sl.phys_kind != ffi::AURA_KIND_INT64 && sl.phys_kind != ffi::AURA_KIND_FLOAT64 {
            return None;
        }
        let n = if sl.axis == 0 {
            self.buf.parent_rows as usize
        } else {
            self.buf.child_rows as usize
        };
        let p = self.buf.cols[slot_idx] as *const i64;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    pub fn f64_slice(&self, slot_idx: usize) -> Option<&[f64]> {
        if slot_idx >= self.schema.num_slots as usize || self.buf.col_is_f64[slot_idx] == 0 {
            return None;
        }
        let sl = &self.schema.slots[slot_idx];
        let n = if sl.axis == 0 {
            self.buf.parent_rows as usize
        } else {
            self.buf.child_rows as usize
        };
        let p = self.buf.cols[slot_idx] as *const f64;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    pub fn u8_slice(&self, slot_idx: usize) -> Option<&[u8]> {
        if slot_idx >= self.schema.num_slots as usize {
            return None;
        }
        let sl = &self.schema.slots[slot_idx];
        if sl.phys_kind != ffi::AURA_KIND_BOOL {
            return None;
        }
        let n = if sl.axis == 0 {
            self.buf.parent_rows as usize
        } else {
            self.buf.child_rows as usize
        };
        let p = self.buf.cols[slot_idx] as *const u8;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }
}

pub fn scan(path: impl AsRef<Path>) -> Result<Scanner> {
    let file = File::open(path)?;
    let schema = file.schema();
    let nslots = schema.num_slots();
    let want_mask = ffi::AuraMask::first(nslots);
    let buf = unsafe { ffi::aura_block_buf_create(&schema.raw, ptr::null()) };
    if buf.is_null() {
        return Err(Error::custom("failed to allocate scan buffer"));
    }
    let nb = file.num_blocks() as i64;
    Ok(Scanner {
        file,
        buf,
        want_mask,
        cur_block: 0,
        end_block: nb,
        verify_crc: false,
    })
}

impl Scanner {
    pub fn with_columns(mut self, cols: &[&str]) -> Result<Self> {
        let schema = self.file.schema();
        let mut m = ffi::AuraMask::default();
        for &c in cols {
            let mut found = None;
            for i in 0..schema.num_slots() {
                if schema.slot_name(i) == c {
                    found = Some(i);
                    break;
                }
            }
            let idx = found.ok_or_else(|| Error::custom(format!("unknown column: {c}")))?;
            m.set(idx);
        }
        self.want_mask = m;
        Ok(self)
    }

    pub fn verify_crc(mut self, yes: bool) -> Self {
        self.verify_crc = yes;
        self
    }

    pub fn next_block(&mut self) -> Result<Option<ScanBlock<'_>>> {
        if self.cur_block >= self.end_block {
            return Ok(None);
        }
        let b = self.cur_block;
        self.cur_block += 1;
        check(unsafe {
            ffi::aura_file_scan_block(
                self.file.ptr,
                b,
                &self.want_mask,
                self.buf,
                self.verify_crc as c_int,
            )
        })?;
        Ok(Some(ScanBlock {
            buf: unsafe { &*self.buf },
            schema: self.file.schema().raw,
        }))
    }
}

impl Drop for Scanner {
    fn drop(&mut self) {
        if !self.buf.is_null() {
            unsafe { ffi::aura_block_buf_destroy(self.buf) };
        }
    }
}
