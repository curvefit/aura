use std::collections::HashMap;
use std::ffi::CStr;
use std::ops::{Bound, RangeBounds};
use std::os::raw::{c_int, c_void};
use std::path::Path;
use std::ptr;

use crate::batch::{Batch, Column};
use crate::error::{check, Error, Result};
use crate::ffi;
use crate::schema::{Axis, Schema};
use crate::time_order::KeyRange;
use crate::util::unknown_column;
use crate::util::{check_openable, open_error, path_cstring, try_zeroed_vec};

/// Directory entry of one block, from [`File::block_info`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct BlockInfo {
    /// Byte offset of the block in the file.
    pub offset: u64,
    /// Length of the block in bytes.
    pub len: u64,
    /// Parent rows in the block.
    pub parent_rows: u64,
    /// Child rows in the block.
    pub child_rows: u64,
    /// Index of the block's first parent row in the file.
    pub first_parent_row: u64,
    /// Index of the block's first child row in the file.
    pub first_child_row: u64,
    /// Smallest stored time-column value of the block's rows whose time is not null, compared as `i64`
    /// (0 when the file has no time column, `i64::MAX` when every time in the block is null).
    pub min_ts: i64,
    /// Largest stored time-column value of those rows (0 without a time column, `i64::MIN` when every
    /// time in the block is null). For raw float, float32, float16 and `uint64` time columns the `i64`
    /// order is not the values' order; [`File::time_range`] compares them as values.
    pub max_ts: i64,
    /// CRC32 of the block's bytes.
    pub crc32: u32,
}

/// Largest `k` accepted by [`ReadBuilder::depth`].
pub const MAX_DEPTH: usize = 64;

/// Top-k order book after every message, from [`ReadBuilder::depth`].
///
/// The level arrays are row-major with `depth` entries per message: level `l` (0 = best) after message
/// `m` is at index `m * depth + l`. Prices are `f64` (ticks / 10^scale); a level the book does not have
/// is `NaN` in the price arrays and `0.0` in the quantity arrays.
#[derive(Debug, Clone)]
pub struct DepthBook {
    /// Number of messages.
    pub rows: usize,
    /// Levels per side (`k`).
    pub depth: usize,
    /// Time of each message (0 when the file has no time column; the stored fill value for a message
    /// whose time is null, which a [`ReadBuilder::range`] never selects).
    pub ts: Vec<i64>,
    /// Bid prices, best (highest) first.
    pub bid_px: Vec<f64>,
    /// Bid quantities.
    pub bid_qty: Vec<f64>,
    /// Ask prices, best (lowest) first.
    pub ask_px: Vec<f64>,
    /// Ask quantities.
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
    /// Number of entries.
    pub fn len(&self) -> usize {
        self.offsets.len() - 1
    }

    /// Whether the dictionary has no entries.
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

    /// The entries in id order.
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

/// An opened `.aura` file, memory-mapped from disk ([`File::open`]) or held in memory
/// ([`File::from_bytes`]). Header and footer CRCs are checked at open; reads go through
/// [`File::query`]. A `File` can be shared between threads.
pub struct File {
    pub(crate) ptr: *mut ffi::AuraFile,
    _owned_bytes: Option<Vec<u8>>,
}

impl std::fmt::Debug for File {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("File")
            .field("parent_rows", &self.parent_rows())
            .field("child_rows", &self.child_rows())
            .field("num_blocks", &self.num_blocks())
            .finish_non_exhaustive()
    }
}

unsafe impl Send for File {}
unsafe impl Sync for File {}

impl File {
    /// Open and memory-map the file at `path`, checking its header and footer.
    pub fn open(path: impl AsRef<Path>) -> Result<Self> {
        let path = path.as_ref();
        check_openable(path)?;
        let cpath = path_cstring(path)?;
        let mut ptr = ptr::null_mut();
        let rc = unsafe { ffi::aura_file_open_path(&mut ptr, cpath.as_ptr(), 1) };
        if rc != ffi::AURA_OK {
            return Err(open_error(rc, path));
        }
        Ok(Self {
            ptr,
            _owned_bytes: None,
        })
    }

    /// Open a file held in memory, checking its header and footer CRCs.
    pub fn from_bytes(bytes: Vec<u8>) -> Result<Self> {
        Self::from_bytes_opts(bytes, true)
    }

    /// Like [`File::from_bytes`], choosing whether the header and footer CRC32s are checked at open.
    /// (Block CRCs are chosen per read with [`ReadBuilder::verify_crc`]; a string dictionary's own CRC32 is
    /// always checked when it is first decoded.)
    pub fn from_bytes_opts(bytes: Vec<u8>, verify_crc: bool) -> Result<Self> {
        let mut ptr = ptr::null_mut();
        let rc = unsafe {
            ffi::aura_file_open_mem(
                &mut ptr,
                bytes.as_ptr(),
                bytes.len() as i64,
                verify_crc as c_int,
            )
        };
        if rc == ffi::AURA_ERR_CORRUPT {
            let tail = &bytes[bytes.len().saturating_sub(4)..];
            let why = crate::util::corrupt_reason(&bytes, tail, bytes.len() as u64);
            return Err(Error::new(crate::ErrorKind::from_code(rc), why));
        }
        check(rc)?;
        Ok(Self {
            ptr,
            _owned_bytes: Some(bytes),
        })
    }

    /// Raw dictionary of string column `column_idx` (decoded on first use, shared by later calls and threads).
    pub fn str_dict(&self, column_idx: usize) -> Result<StrDict<'_>> {
        if column_idx >= ffi::AURA_MAX_COLUMNS {
            return Err(Error::from_code(ffi::AURA_ERR_ARGS));
        }
        let mut count = 0i64;
        let mut offs: *const i64 = ptr::null();
        let mut bytes: *const u8 = ptr::null();
        check(unsafe {
            ffi::aura_file_str_dict(
                self.ptr,
                column_idx as u32,
                &mut count,
                &mut offs,
                &mut bytes,
            )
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

    /// The file's schema (with the predictors the writer chose).
    pub fn schema(&self) -> Schema {
        let mut raw = ffi::AuraSchema::boxed();
        // SAFETY: the core's schema lives as long as the file; one plain struct copy into the box
        unsafe { std::ptr::copy_nonoverlapping(ffi::aura_file_schema(self.ptr), &mut *raw, 1) };
        Schema { raw }
    }

    /// Number of blocks.
    pub fn num_blocks(&self) -> usize {
        unsafe { ffi::aura_file_num_blocks(self.ptr) as usize }
    }

    /// Stored (compressed) bytes of each column, in schema order, with a string column's dictionary
    /// included, and the bytes inside blocks that belong to no column (row counts, group counts,
    /// order-book seeds). Found without decoding any values. The rest of the file is header, block
    /// directory and trailer: file size minus the sum of both.
    pub fn column_bytes(&self) -> Result<(Vec<u64>, u64)> {
        let n = self.schema().num_columns();
        let mut out = vec![0i64; n + 1];
        check(unsafe { ffi::aura_file_column_bytes(self.ptr, out.as_mut_ptr()) })?;
        let to_u = |v: i64| u64::try_from(v).map_err(|_| Error::from_code(ffi::AURA_ERR_CORRUPT));
        let overhead = to_u(out[n])?;
        let cols = out[..n]
            .iter()
            .map(|&v| to_u(v))
            .collect::<Result<Vec<u64>>>()?;
        Ok((cols, overhead))
    }

    /// Number of parent rows.
    pub fn parent_rows(&self) -> usize {
        unsafe { ffi::aura_file_parent_rows(self.ptr) as usize }
    }

    /// Number of child rows (0 for a flat file).
    pub fn child_rows(&self) -> usize {
        unsafe { ffi::aura_file_child_rows(self.ptr) as usize }
    }

    /// Directory entry of block `idx`, or `None` if out of range.
    pub fn block_info(&self, idx: usize) -> Option<BlockInfo> {
        let idx = i64::try_from(idx).ok()?;
        let p = unsafe { ffi::aura_file_block_info(self.ptr, idx) };
        if p.is_null() {
            return None;
        }
        let b = unsafe { *p };
        Some(BlockInfo {
            offset: b.offset,
            len: b.len,
            parent_rows: u64::try_from(b.parent_rows).ok()?,
            child_rows: u64::try_from(b.child_rows).ok()?,
            first_parent_row: u64::try_from(b.parent_row0).ok()?,
            first_child_row: u64::try_from(b.child_row0).ok()?,
            min_ts: b.min_ts,
            max_ts: b.max_ts,
            crc32: b.crc32,
        })
    }

    /// User metadata written with [`Writer::set_metadata`](crate::Writer::set_metadata). For a key set
    /// twice, the later value.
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

    /// Smallest and largest value of the time column over all blocks, or `None` when the file has no
    /// time column or no rows. Null (and NaN) times are left out. The values are stored values, compared
    /// as the column's values compare: see [`ReadBuilder::range`] for raw float, float32, float16 and
    /// `uint64` time columns.
    pub fn time_range(&self) -> Option<(i64, i64)> {
        crate::time_order::time_range(self)
    }

    /// Start a read of this file.
    pub fn query(&self) -> ReadBuilder<'_> {
        ReadBuilder {
            file: Some(self),
            path: None,
            cols: None,
            lo: Bound::Unbounded,
            hi: Bound::Unbounded,
            as_float: false,
            raw_columns: false,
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

/// A read of a file, configured with chained calls and run with [`ReadBuilder::finish`] (columns) or
/// [`ReadBuilder::depth`] (order-book view). Returned by [`read`] and [`File::query`].
pub struct ReadBuilder<'a> {
    file: Option<&'a File>,
    path: Option<std::path::PathBuf>,
    cols: Option<Vec<String>>,
    lo: Bound<i64>,
    hi: Bound<i64>,
    as_float: bool,
    raw_columns: bool,
    threads: usize,
    verify_crc: bool,
}

/// Start a read of the file at `path`; the file is opened when the read runs.
pub fn read(path: impl AsRef<Path>) -> ReadBuilder<'static> {
    ReadBuilder {
        file: None,
        path: Some(path.as_ref().to_path_buf()),
        cols: None,
        lo: Bound::Unbounded,
        hi: Bound::Unbounded,
        as_float: false,
        raw_columns: false,
        threads: 0,
        verify_crc: true,
    }
}

impl<'a> ReadBuilder<'a> {
    /// Read only these columns, in this order (default: all, in file order). An unknown or repeated
    /// name makes the read fail.
    pub fn columns(mut self, cols: &[&str]) -> Self {
        self.cols = Some(cols.iter().map(|s| (*s).to_string()).collect());
        self
    }

    /// Read only the rows whose time column value lies in `range` (for example `t0..t1` or `t0..=t1`).
    /// Blocks outside the range are skipped without decoding. Rows whose time is null are never in a
    /// range. The read fails if the file has no time column (see [`Schema::time_column`]).
    ///
    /// The bounds are stored values of the time column: integers or fixed-point ticks. A raw float time
    /// column takes the bit pattern of an `f64` (`t.to_bits() as i64`), a `float32` / `float16` one
    /// (written by the Python binding) its `u32` / `u16` bit pattern, and a Python `uint64` one the bits of
    /// the `u64` (`t as i64`); rows and bounds then compare as those values do (`-0.0 == 0.0`, a NaN time
    /// is never in a range), and an excluded bound moves to the next value.
    pub fn range(mut self, range: impl RangeBounds<i64>) -> Self {
        self.lo = range.start_bound().cloned();
        self.hi = range.end_bound().cloned();
        self
    }

    /// Return fixed-point integer columns (scale > 0) as `Column::Float64` with values
    /// `ticks as f64 / 10^scale` instead of `Column::Fixed64` ticks (default `false`).
    pub fn floats(mut self, yes: bool) -> Self {
        self.as_float = yes;
        self
    }

    /// Skip the logical types (float bit lanes, binary text, the caller's order) and return the stored
    /// columns as stored, in schema column order
    /// (default `false`).
    pub fn raw_columns(mut self, yes: bool) -> Self {
        self.raw_columns = yes;
        self
    }

    /// Decoder threads: 0 (the default) uses one per CPU; the core uses at most 64 and never more than
    /// there are blocks to decode.
    pub fn threads(mut self, n: usize) -> Self {
        self.threads = n;
        self
    }

    /// Check each block's CRC32 before decoding it (default `true`).
    pub fn verify_crc(mut self, yes: bool) -> Self {
        self.verify_crc = yes;
        self
    }

    fn has_range(&self) -> bool {
        self.lo != Bound::Unbounded || self.hi != Bound::Unbounded
    }

    /// The range resolved for the file's time column `ts`: `None` without a range, `Some(None)` when no
    /// row can be in it.
    fn key_range(
        &self,
        f: &File,
        schema: &Schema,
        ts: Option<usize>,
    ) -> Result<Option<Option<KeyRange>>> {
        match ts {
            Some(ti) if self.has_range() => {
                let order = crate::time_order::ts_order(f, schema, ti);
                Ok(Some(KeyRange::new(order, self.lo, self.hi)?))
            }
            _ => Ok(None),
        }
    }

    /// Blocks `[b0, b1)` that may hold rows of the range, with their parent and child rows.
    fn select(f: &File, range: &Option<Option<KeyRange>>) -> Result<(i64, i64, i64, i64)> {
        match range {
            Some(Some(r)) => r.select(f),
            Some(None) => Ok((0, 0, 0, 0)),
            None => KeyRange::unbounded().select(f),
        }
    }

    /// The file's time column, or an error when a range was requested and the file has none.
    fn time_column_index(&self, schema: &Schema) -> Result<Option<usize>> {
        let ts = schema.time_column_index();
        if ts.is_none() && self.has_range() {
            return Err(Error::custom(
                "range() needs a time column and this file has none (name one when writing with \
                 Schema::with_time_column or WriteOptions::time_column)",
            ));
        }
        Ok(ts)
    }

    /// Rebuild the top-`k` order book after every message (`k = 1` gives best bid and offer). `k` must be
    /// in `1..=`[`MAX_DEPTH`] and the file must be an order book ([`Schema::is_order_book`]); a
    /// [`range`](ReadBuilder::range) selects the messages.
    pub fn depth(self, k: usize) -> Result<DepthBook> {
        let owned;
        let f = match self.file {
            Some(f) => f,
            None => {
                owned = File::open(self.path.as_ref().unwrap())?;
                &owned
            }
        };
        if !(1..=MAX_DEPTH).contains(&k) {
            return Err(Error::custom(format!(
                "depth must be between 1 and {MAX_DEPTH}, got {k}"
            )));
        }
        let schema = f.schema();
        if !schema.is_order_book() {
            return Err(Error::custom(
                "depth() needs an order-book file (child groups, a ladder price column and a state \
                 quantity column, as written with Schema::book)",
            ));
        }
        let ts_idx = self.time_column_index(&schema)?;
        let range = self.key_range(f, &schema, ts_idx)?;
        let (b0, b1, pr, _) = Self::select(f, &range)?;
        let rows = usize::try_from(pr).map_err(|_| Error::from_code(ffi::AURA_ERR_CORRUPT))?;
        let cells = rows.checked_mul(k).ok_or_else(|| {
            Error::custom(format!("depth view of {rows} rows x {k} is too large"))
        })?;
        let mut ts = try_zeroed_vec(rows)?;
        let mut ts_nulls = try_zeroed_vec(rows)?;
        let mut bid_px = try_zeroed_vec(cells)?;
        let mut bid_qty = try_zeroed_vec(cells)?;
        let mut ask_px = try_zeroed_vec(cells)?;
        let mut ask_qty = try_zeroed_vec(cells)?;
        check(unsafe {
            ffi::aura_file_read_depth_ex(
                f.ptr,
                b0,
                b1,
                k as i32, /* k <= MAX_DEPTH */
                1,
                ts.as_mut_ptr(),
                ts_nulls.as_mut_ptr(),
                bid_px.as_mut_ptr() as *mut c_void,
                bid_qty.as_mut_ptr() as *mut c_void,
                ask_px.as_mut_ptr() as *mut c_void,
                ask_qty.as_mut_ptr() as *mut c_void,
                self.threads.min(64) as i32,
                self.verify_crc as c_int,
            )
        })?;

        /* Exact row-level timestamp trim if a range is given */
        if let Some(Some(r)) = range {
            let mut keep = Vec::new();
            for (i, &t) in ts.iter().enumerate() {
                if ts_nulls[i] == 0 && r.contains(t) {
                    keep.push(i);
                }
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

    /// Run the read and return the selected rows and columns.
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
        let ncolumns = schema.num_columns();
        let py_types = if self.raw_columns {
            None
        } else {
            crate::py_types::PyTypes::from_file(f, &schema)?
        };

        let mut want_mask = ffi::AuraMask::default();
        let mut order: Vec<usize> = Vec::new();
        if let Some(ref names) = self.cols {
            for (k, nm) in names.iter().enumerate() {
                if names[..k].contains(nm) {
                    return Err(Error::custom(format!(
                        "column '{nm}' is requested more than once"
                    )));
                }
                let mut found = None;
                for i in 0..ncolumns {
                    if schema.column_name(i) == nm {
                        found = Some(i);
                        break;
                    }
                }
                let idx = found.ok_or_else(|| unknown_column(&schema, nm))?;
                want_mask.set(idx);
                order.push(idx);
            }
        } else if let Some(ref pt) = py_types {
            order = pt.column_order(&schema);
            for &i in &order {
                want_mask.set(i);
            }
        } else {
            for i in 0..ncolumns {
                want_mask.set(i);
                order.push(i);
            }
        }

        /* If row-level timestamp filtering is active, ensure ts_column is also decoded */
        let need_ts_filter = self.has_range();
        let ts_idx = self.time_column_index(&schema)?;
        let mut decode_mask = want_mask;
        if need_ts_filter {
            if let Some(ti) = ts_idx {
                decode_mask.set(ti);
            }
        }

        let range = self.key_range(f, &schema, ts_idx)?;
        let (b0, b1, pr, cr) = Self::select(f, &range)?;
        let corrupt = || Error::from_code(ffi::AURA_ERR_CORRUPT);
        let p_rows = usize::try_from(pr).map_err(|_| corrupt())?;
        let c_rows = usize::try_from(cr).map_err(|_| corrupt())?;

        /* Allocate output buffers only for columns in decode_mask */
        let mut i64_bufs: Vec<Option<Vec<i64>>> = (0..ncolumns).map(|_| None).collect();
        let mut f64_bufs: Vec<Option<Vec<f64>>> = (0..ncolumns).map(|_| None).collect();
        let mut u8_bufs: Vec<Option<Vec<u8>>> = (0..ncolumns).map(|_| None).collect();
        let mut b16_bufs: Vec<Option<Vec<[u8; 16]>>> = (0..ncolumns).map(|_| None).collect();
        let mut i32_bufs: Vec<Option<Vec<i32>>> = (0..ncolumns).map(|_| None).collect();
        let mut null_bufs: Vec<Option<Vec<u8>>> = (0..ncolumns).map(|_| None).collect();
        /* High words of Int64 columns with exceptions, which may hold values beyond i64 */
        let mut hi_bufs: Vec<Option<Vec<i64>>> = (0..ncolumns).map(|_| None).collect();

        let mut c_outs = [ffi::AuraColOut {
            data: ptr::null_mut(),
            nulls: ptr::null_mut(),
            out_is_f64: 0,
            hi: ptr::null_mut(),
        }; ffi::AURA_MAX_COLUMNS];

        for i in 0..ncolumns {
            if !decode_mask.has(i) {
                continue;
            }
            let sl = &schema.raw.columns[i];
            let n = if sl.axis == 0 { p_rows } else { c_rows };
            if (sl.column_flags & ffi::AURA_COL_NULLABLE) != 0 {
                let mut nb = try_zeroed_vec(n)?;
                c_outs[i].nulls = nb.as_mut_ptr();
                null_bufs[i] = Some(nb);
            }
            let want_f64 = sl.phys_kind == ffi::AURA_KIND_FLOAT64
                || (self.as_float && sl.phys_kind == ffi::AURA_KIND_INT64 && sl.scale > 0);
            /* Keep ts_column as i64 if only decoded for filtering */
            let want_f64 = if Some(i) == ts_idx && !want_mask.has(i) {
                false
            } else {
                want_f64
            };

            match sl.phys_kind {
                ffi::AURA_KIND_INT64 | ffi::AURA_KIND_FLOAT64 => {
                    if want_f64 {
                        let mut v = try_zeroed_vec(n)?;
                        c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                        c_outs[i].out_is_f64 = 1;
                        f64_bufs[i] = Some(v);
                    } else {
                        let mut v = try_zeroed_vec(n)?;
                        c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                        c_outs[i].out_is_f64 = 0;
                        i64_bufs[i] = Some(v);
                        if sl.phys_kind == ffi::AURA_KIND_INT64
                            && (sl.column_flags & ffi::AURA_COL_EXCEPTIONS) != 0
                        {
                            let mut h = try_zeroed_vec(n)?;
                            c_outs[i].hi = h.as_mut_ptr();
                            hi_bufs[i] = Some(h);
                        }
                    }
                }
                ffi::AURA_KIND_BOOL => {
                    let mut v = try_zeroed_vec(n)?;
                    c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                    u8_bufs[i] = Some(v);
                }
                ffi::AURA_KIND_BYTES16 => {
                    let mut v = try_zeroed_vec(n)?;
                    c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                    b16_bufs[i] = Some(v);
                    if sl.text_form != ffi::AURA_TEXT_DICT {
                        /* UUID text: the exception word of every row */
                        let mut h = try_zeroed_vec(n)?;
                        c_outs[i].hi = h.as_mut_ptr();
                        hi_bufs[i] = Some(h);
                    }
                }
                ffi::AURA_KIND_STR => {
                    let mut v = try_zeroed_vec(n)?;
                    c_outs[i].data = v.as_mut_ptr() as *mut c_void;
                    i32_bufs[i] = Some(v);
                }
                _ => {}
            }
        }

        let ng = schema.num_groups();
        let mut g_vecs: Vec<Vec<i64>> = (0..ng)
            .map(|_| try_zeroed_vec(p_rows))
            .collect::<Result<_>>()?;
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
                self.threads.min(64) as i32,
                self.verify_crc as c_int,
            )
        })?;

        /* Group counts come from the file: each must be non-negative and together they must cover the
        child rows exactly, or the per-row filtering below would index out of range */
        let mut child_total: u64 = 0;
        for gv in &g_vecs {
            for &c in gv {
                let c = u64::try_from(c).map_err(|_| corrupt())?;
                child_total = child_total.checked_add(c).ok_or_else(corrupt)?;
            }
        }
        if ng > 0 && child_total != c_rows as u64 {
            return Err(corrupt());
        }

        /* Exact row-level timestamp filtering if start_ts / end_ts specified */
        let mut p_keep: Option<Vec<bool>> = None;
        let mut c_keep: Option<Vec<bool>> = None;
        let mut out_p_rows = p_rows;
        let mut out_c_rows = c_rows;

        if let (Some(Some(range)), Some(ti)) = (range, ts_idx) {
            if p_rows > 0 {
                let mut pm = vec![true; p_rows];
                let mut kept_p = 0usize;
                if let Some(ref tv) = i64_bufs[ti] {
                    for (r, &t) in tv.iter().enumerate() {
                        pm[r] = range.contains(t);
                        kept_p += pm[r] as usize;
                    }
                } else if let Some(ref tv) = f64_bufs[ti] {
                    /* back to the stored value: the bits of a raw double, else ticks */
                    let scale = schema.raw.columns[ti].scale;
                    let raw = scale == crate::RAW_FLOAT_SCALE;
                    let mul = if raw {
                        1.0
                    } else {
                        10f64.powi(i32::from(scale))
                    };
                    for (r, &tf) in tv.iter().enumerate() {
                        let t = if raw {
                            tf.to_bits() as i64
                        } else {
                            (tf * mul).round() as i64
                        };
                        pm[r] = range.contains(t);
                        kept_p += pm[r] as usize;
                    }
                }
                if let Some(ref nb) = null_bufs[ti] {
                    for (r, &is_null) in nb.iter().enumerate() {
                        if is_null != 0 && pm[r] {
                            pm[r] = false;
                            kept_p -= 1;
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
            let sl = &schema.raw.columns[idx];
            let axis = if sl.axis == 0 {
                Axis::Parent
            } else {
                Axis::Child
            };
            let mask_ref = if sl.axis == 0 { &p_keep } else { &c_keep };
            let name = schema.column_name(idx).to_string();
            let col = if sl.text_form != ffi::AURA_TEXT_DICT {
                /* text stored as numbers: the core writes the text back */
                let exc = hi_bufs[idx].take();
                let (values, n) = if let Some(ref v) = i64_bufs[idx] {
                    (v.as_ptr() as *const c_void, v.len())
                } else if let Some(ref v) = b16_bufs[idx] {
                    (v.as_ptr() as *const c_void, v.len())
                } else {
                    return Err(Error::custom("missing decoded buffer"));
                };
                let rows = form_text(
                    f,
                    idx,
                    values,
                    exc.as_deref(),
                    null_bufs[idx].as_deref(),
                    n,
                    self.threads,
                )?;
                text_column(filter_vec(rows, mask_ref))
            } else if let Some(v) = f64_bufs[idx].take() {
                Column::Float64 {
                    values: filter_vec(v, mask_ref),
                    scale: sl.scale,
                }
            } else if let Some(v) = i64_bufs[idx].take() {
                /* Some row needs its high word: the column is 128-bit */
                let wide = hi_bufs[idx]
                    .take()
                    .filter(|h| h.iter().zip(&v).any(|(&hw, &lw)| hw != lw >> 63));
                if let Some(h) = wide {
                    let vals = v
                        .iter()
                        .zip(&h)
                        .map(|(&lw, &hw)| (i128::from(hw) << 64) | i128::from(lw as u64))
                        .collect();
                    Column::Fixed128 {
                        values: filter_vec(vals, mask_ref),
                        scale: sl.scale,
                    }
                } else {
                    let fv = filter_vec(v, mask_ref);
                    if sl.scale > 0 {
                        Column::Fixed64 {
                            values: fv,
                            scale: sl.scale,
                        }
                    } else {
                        Column::Int64(fv)
                    }
                }
            } else if let Some(v) = u8_bufs[idx].take() {
                let fv = filter_vec(v, mask_ref);
                Column::Bool(fv.into_iter().map(|b| b != 0).collect())
            } else if let Some(v) = b16_bufs[idx].take() {
                Column::Bytes16(filter_vec(v, mask_ref))
            } else if let Some(ids) = i32_bufs[idx].take() {
                let sd = f.str_dict(idx)?;
                let ids = filter_vec(ids, mask_ref);
                match sd.to_strings() {
                    Ok(dict) => Column::Str { ids, dict },
                    Err(_) => Column::Binary {
                        ids,
                        dict: sd.iter().map(<[u8]>::to_vec).collect(),
                    },
                }
            } else {
                return Err(Error::custom("missing decoded buffer"));
            };
            let mut nb = null_bufs[idx].take().map(|n| filter_vec(n, mask_ref));
            let col = if let Some(ref pt) = py_types {
                pt.convert_column(idx, sl.scale, col, &mut nb)?
            } else {
                col
            };
            columns.push((name, axis, col, nb));
        }

        let groups = g_vecs
            .into_iter()
            .enumerate()
            .map(|(g, counts)| {
                let gname = unsafe {
                    CStr::from_ptr(schema.raw.group_names[g].as_ptr())
                        .to_string_lossy()
                        .into_owned()
                };
                (gname, schema.raw.group_dirs[g], counts)
            })
            .collect();

        Ok(Batch::from_parts(out_p_rows, out_c_rows, groups, columns))
    }
}

/// Rows `0..n` of text-form column `idx` as text, formatted by the core from the decoded numbers and exception
/// words (`aura_file_text`); a null row is empty.
fn form_text(
    f: &File,
    idx: usize,
    values: *const c_void,
    exc: Option<&[i64]>,
    nulls: Option<&[u8]>,
    n: usize,
    threads: usize,
) -> Result<Vec<Vec<u8>>> {
    let ep = exc.map_or(ptr::null(), <[i64]>::as_ptr);
    let np = nulls.map_or(ptr::null(), <[u8]>::as_ptr);
    let col = u32::try_from(idx).map_err(|_| Error::from_code(ffi::AURA_ERR_ARGS))?;
    let nt = threads.min(64) as i32;
    let total = unsafe {
        ffi::aura_file_text(
            f.ptr,
            col,
            values,
            ep,
            np,
            n as i64,
            ptr::null_mut(),
            ptr::null_mut(),
            ptr::null_mut(),
            nt,
        )
    };
    let len = usize::try_from(total).map_err(|_| Error::from_code(total as c_int))?;
    let mut offs: Vec<i64> = try_zeroed_vec(n + 1)?;
    let mut bytes: Vec<u8> = try_zeroed_vec(len.max(1))?;
    let wrote = unsafe {
        ffi::aura_file_text(
            f.ptr,
            col,
            values,
            ep,
            np,
            n as i64,
            ptr::null_mut(),
            offs.as_mut_ptr(),
            bytes.as_mut_ptr(),
            nt,
        )
    };
    if wrote != total {
        return Err(Error::from_code(ffi::AURA_ERR_CORRUPT));
    }
    Ok(offs
        .windows(2)
        .map(|w| bytes[w[0] as usize..w[1] as usize].to_vec())
        .collect())
}

/// Text rows as a string column (a binary one when a row is not UTF-8)
fn text_column(rows: Vec<Vec<u8>>) -> Column {
    if rows.iter().all(|r| std::str::from_utf8(r).is_ok()) {
        Column::strings(
            rows.iter()
                .map(|r| std::str::from_utf8(r).unwrap_or_default()),
        )
    } else {
        Column::Binary {
            ids: (0..rows.len() as i32).collect(),
            dict: rows,
        }
    }
}
