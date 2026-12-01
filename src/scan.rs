use std::ffi::CString;
use std::os::raw::{c_char, c_void};
use std::path::Path;
use std::ptr;

use crate::error::{check_last, last, Error, Result};
use crate::ffi;
use crate::read::{items, predicates, File, FilterValue};
use crate::schema::Schema;

/// Block-by-block reader: the core decodes the blocks ahead on worker threads and hands out one block at a time.
///
/// Create it with [`scan`] or [`File::into_scanner`], choose columns with [`Scanner::with_columns`] and
/// call [`Scanner::next_block`] until it returns `Ok(None)`:
///
/// ```no_run
/// # fn main() -> aura::Result<()> {
/// let mut sc = aura::scan("trades.aura")?.with_columns(&["ts", "price"])?;
/// let price = sc.schema().column_index("price").unwrap();
/// while let Some(blk) = sc.next_block()? {
///     let px = blk.f64_slice(price).unwrap();
///     println!("{} rows, first price {}", blk.parent_rows(), px[0]);
/// }
/// # Ok(())
/// # }
/// ```
///
/// Slices are indexed by column position (see [`Schema::column_index`]) and borrow the scanner until the
/// next call to `next_block`. Integer, date and time columns come as `i64` (decimals as their unscaled
/// integers), float columns as `f64`, booleans as bytes, text through [`ScanBlock::text`].
pub struct Scanner {
    file: File,
    schema: Schema,
    scan: *mut ffi::AuraScan,
    cols: Option<Vec<CString>>,
    verify_crc: bool,
    threads: usize,
    done: bool,
    filters: Vec<(String, Vec<FilterValue>)>,
}

unsafe impl Send for Scanner {}

/// One decoded block of a [`Scanner`].
pub struct ScanBlock<'a> {
    res: *const ffi::AuraResult,
    /// output column of every stored column (`None`: not read)
    by_column: Vec<Option<&'a ffi::AuraArrayOut>>,
    index: usize,
    parent_rows: usize,
    child_rows: usize,
    groups: usize,
}

impl<'a> ScanBlock<'a> {
    /// Position of the block in the file.
    pub fn block_index(&self) -> usize {
        self.index
    }

    /// Number of parent rows in the block.
    pub fn parent_rows(&self) -> usize {
        self.parent_rows
    }

    /// Number of child rows in the block (0 for a flat file).
    pub fn child_rows(&self) -> usize {
        self.child_rows
    }

    fn out(&self, column: usize) -> Option<&'a ffi::AuraArrayOut> {
        self.by_column.get(column).copied().flatten()
    }

    /// `i64` values of an integer, date, time, timestamp or decimal (of up to 8 bytes) column, `None` otherwise or
    /// when the column was not read.
    pub fn i64_slice(&self, column: usize) -> Option<&'a [i64]> {
        let o = self.out(column)?;
        (o.values_type == ffi::AURA_T_INT64).then(|| items::<i64>(o.values, o.length as usize))
    }

    /// Value of row `r` of an integer or decimal column as `i128` (a decimal of 16 or 32 bytes keeps its high
    /// word), or `None` when the column is not one or `r` is out of range.
    pub fn i128_at(&self, column: usize, r: usize) -> Option<i128> {
        let o = self.out(column)?;
        if r >= o.length as usize {
            return None;
        }
        if o.values_type == ffi::AURA_T_INT64 {
            return Some(i128::from(items::<i64>(o.values, o.length as usize)[r]));
        }
        if o.values_type == ffi::AURA_T_DECIMAL && o.value_bytes >= 16 {
            let w = o.value_bytes as usize / 8; /* the low word, the high word, sign words */
            let words = items::<i64>(o.values, o.length as usize * w);
            return Some((i128::from(words[r * w + 1]) << 64) | i128::from(words[r * w] as u64));
        }
        None
    }

    /// `f64` values of a float column (float16 and float32 widened exactly; decimal floats as their values).
    pub fn f64_slice(&self, column: usize) -> Option<&'a [f64]> {
        let o = self.out(column)?;
        (o.values_type == ffi::AURA_T_FLOAT64).then(|| items::<f64>(o.values, o.length as usize))
    }

    /// Bytes (`0` / `1`) of a bool column.
    pub fn u8_slice(&self, column: usize) -> Option<&'a [u8]> {
        let o = self.out(column)?;
        (o.type_.type_ == ffi::AURA_T_BOOL).then(|| items::<u8>(o.values, o.length as usize))
    }

    /// The 16-byte values of a UUID or 16-byte binary column.
    pub fn bytes16_slice(&self, column: usize) -> Option<&'a [[u8; 16]]> {
        let o = self.out(column)?;
        let t = o.type_.type_;
        (t == ffi::AURA_T_UUID || (t == ffi::AURA_T_FIXED_BINARY && o.type_.fixed_width == 16))
            .then(|| items::<[u8; 16]>(o.values, o.length as usize))
    }

    /// Dictionary ids of a dictionary text column (see [`File::str_dict`]); `None` for text stored as
    /// numbers, which [`ScanBlock::text`] gives.
    pub fn str_ids(&self, column: usize) -> Option<&'a [i32]> {
        let o = self.out(column)?;
        (!o.dict_offsets.is_null()).then(|| items::<i32>(o.values, o.length as usize))
    }

    /// The text of row `r` of a text column (string, binary, fixed binary; dictionary text or text stored as
    /// numbers, which the core formats back); empty for a null row.
    pub fn text(&self, column: usize, r: usize) -> Option<&'a [u8]> {
        let o = self.out(column)?;
        let n = o.length as usize;
        if r >= n {
            return None;
        }
        let span =
            |offs: *const c_void, w: u8, bytes: *const u8, k: usize, cnt: usize| -> &'a [u8] {
                let (a, b) = if w == 4 {
                    let s = items::<i32>(offs, cnt + 1);
                    (s[k] as usize, s[k + 1] as usize)
                } else {
                    let s = items::<i64>(offs, cnt + 1);
                    (s[k] as usize, s[k + 1] as usize)
                };
                &items::<u8>(bytes as *const c_void, b)[a..b]
            };
        if !o.dict_offsets.is_null() {
            let id = items::<i32>(o.values, n)[r] as usize;
            let cnt = o.dict_len as usize;
            return (id < cnt)
                .then(|| span(o.dict_offsets, o.dict_offsets_width, o.dict_bytes, id, cnt));
        }
        if !o.offsets.is_null() {
            return Some(span(
                o.offsets,
                o.offsets_width,
                o.values as *const u8,
                r,
                n,
            ));
        }
        None
    }

    /// Null flags (`1` = null) of a column that holds a null in this block, `None` otherwise.
    pub fn nulls(&self, column: usize) -> Option<&'a [u8]> {
        let o = self.out(column)?;
        (o.null_count > 0).then(|| items::<u8>(o.validity as *const c_void, o.length as usize))
    }

    /// Number of child rows of each parent row in group `g`.
    pub fn group_counts(&self, g: usize) -> Option<&'a [i64]> {
        if g >= self.groups {
            return None;
        }
        let p = unsafe { ffi::aura_result_level_counts(self.res, g as u32) };
        Some(items::<i64>(p as *const c_void, self.parent_rows))
    }
}

/// Open the file at `path` and scan it.
pub fn scan(path: impl AsRef<Path>) -> Result<Scanner> {
    File::open(path)?.into_scanner()
}

impl File {
    /// Turn the file into a [`Scanner`] over all columns.
    pub fn into_scanner(self) -> Result<Scanner> {
        let schema = self.schema();
        Ok(Scanner {
            file: self,
            schema,
            scan: ptr::null_mut(),
            cols: None,
            verify_crc: true,
            threads: 0,
            done: false,
            filters: Vec::new(),
        })
    }
}

impl Scanner {
    fn reset(&mut self) {
        if !self.scan.is_null() {
            unsafe { ffi::aura_scan_close(self.scan) };
            self.scan = ptr::null_mut();
        }
    }

    /// Decode only these columns (plus whatever the decoder needs internally). Slices of other columns
    /// are `None`. Unknown and repeated names are errors.
    pub fn with_columns(mut self, cols: &[&str]) -> Result<Self> {
        for (k, &c) in cols.iter().enumerate() {
            if cols[..k].contains(&c) {
                return Err(Error::custom(format!(
                    "column '{c}' is requested more than once"
                )));
            }
            if self.schema.column_index(c).is_none() {
                return Err(Error::custom(format!(
                    "unknown column '{c}' (the file has: {})",
                    self.schema.column_names().join(", ")
                )));
            }
        }
        self.reset();
        self.cols = Some(
            cols.iter()
                .map(|c| {
                    CString::new(*c).map_err(|_| Error::custom("a column name contains a NUL byte"))
                })
                .collect::<Result<_>>()?,
        );
        Ok(self)
    }

    /// Hand out only the rows whose value of `column` equals one of `values` (as
    /// [`ReadBuilder::filter`](crate::ReadBuilder::filter)); a block without such a row is skipped.
    pub fn filter<V: Into<FilterValue>>(
        mut self,
        column: &str,
        values: impl IntoIterator<Item = V>,
    ) -> Self {
        self.reset();
        self.filters.push((
            column.to_string(),
            values.into_iter().map(Into::into).collect(),
        ));
        self
    }

    /// Whether block CRC32s are checked (default `true`).
    pub fn verify_crc(mut self, yes: bool) -> Self {
        self.reset();
        self.verify_crc = yes;
        self
    }

    /// Decoder prefetch threads: 0 (the default) chooses automatically; 1 decodes synchronously on the
    /// caller thread; > 1 prefetches blocks in background worker threads.
    pub fn threads(mut self, n: usize) -> Self {
        self.reset();
        self.threads = n;
        self
    }

    /// The file's schema.
    pub fn schema(&self) -> &Schema {
        &self.schema
    }

    /// The file being scanned (for example for [`File::str_dict`]).
    pub fn file(&self) -> &File {
        &self.file
    }

    /// Decode the next block, or return `Ok(None)` after the last one.
    pub fn next_block(&mut self) -> Result<Option<ScanBlock<'_>>> {
        if self.done {
            return Ok(None);
        }
        if self.scan.is_null() {
            let ptrs: Vec<*const c_char> = self.cols.iter().flatten().map(|c| c.as_ptr()).collect();
            let preds = predicates(&self.filters)?;
            let opt = ffi::AuraReadOptions {
                columns: if self.cols.is_some() {
                    ptrs.as_ptr()
                } else {
                    ptr::null()
                },
                ncolumns: ptrs.len() as u32,
                start: ptr::null(),
                end: ptr::null(),
                where_: preds.preds.as_ptr(),
                nwhere: preds.preds.len() as u32,
                view: if self.schema.num_groups() > 0 {
                    ffi::AURA_VIEW_LEVELS
                } else {
                    ffi::AURA_VIEW_TABLE
                },
                depth: 0,
                out_flags: ffi::AURA_OUT_WIDE
                    | ffi::AURA_OUT_BOOL_BYTES
                    | ffi::AURA_OUT_NULL_BYTES
                    | ffi::AURA_OUT_TEXT_DICT,
                nthreads: self.threads.min(64) as i32,
                verify_crc: self.verify_crc as u8,
                allocator: ptr::null(),
                rows: ptr::null(),
                nrows: 0,
            };
            check_last(unsafe { ffi::aura_scan_open(&mut self.scan, self.file.ptr, &opt) })?;
        }
        let mut res: *const ffi::AuraResult = ptr::null();
        let mut idx: i64 = 0;
        let rc = unsafe { ffi::aura_scan_next(self.scan, &mut res, &mut idx) };
        if rc < 0 {
            return Err(last(rc));
        }
        if rc == 0 || res.is_null() {
            self.done = true;
            return Ok(None);
        }
        let ncols = self.schema.num_columns();
        let mut by_column = vec![None; ncols];
        let mut child_rows = 0usize;
        for k in 0..unsafe { ffi::aura_result_ncolumns(res) } {
            let p = unsafe { ffi::aura_result_column(res, k) };
            if p.is_null() {
                continue;
            }
            let o: &ffi::AuraArrayOut = unsafe { &*p };
            if (o.column as usize) < ncols {
                if self.schema.raw.columns[o.column as usize].axis != 0 {
                    child_rows = o.length as usize;
                }
                by_column[o.column as usize] = Some(o);
            }
        }
        let parent_rows = unsafe { ffi::aura_result_rows(res) } as usize;
        let groups = self.schema.num_groups();
        if groups > 0
            && by_column
                .iter()
                .flatten()
                .all(|o| self.schema.raw.columns[o.column as usize].axis == 0)
        {
            child_rows = (0..groups)
                .map(|g| {
                    let p = unsafe { ffi::aura_result_level_counts(res, g as u32) };
                    items::<i64>(p as *const c_void, parent_rows)
                        .iter()
                        .map(|&c| c as usize)
                        .sum::<usize>()
                })
                .sum();
        }
        Ok(Some(ScanBlock {
            res,
            by_column,
            index: idx as usize,
            parent_rows,
            child_rows,
            groups,
        }))
    }
}

impl Drop for Scanner {
    fn drop(&mut self) {
        self.reset();
    }
}
