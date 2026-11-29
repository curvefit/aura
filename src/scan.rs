use std::os::raw::c_int;
use std::path::Path;
use std::ptr;

use crate::error::{check, Error, Result};
use crate::ffi;
use crate::read::File;
use crate::schema::Schema;
use crate::util::unknown_column;

/// Block-by-block reader that decodes into one reusable buffer (no allocation per block).
///
/// Create it with [`scan`] or [`File::into_scanner`], choose columns with [`Scanner::with_columns`] and
/// call [`Scanner::next_block`] until it returns `Ok(None)`:
///
/// ```no_run
/// # fn main() -> aura::Result<()> {
/// let mut sc = aura::scan("trades.aura")?.with_columns(&["ts", "price"])?;
/// let price = sc.schema().column_index("price").unwrap();
/// while let Some(blk) = sc.next_block()? {
///     let px = blk.i64_slice(price).unwrap();
///     println!("{} rows, first price {}", blk.parent_rows(), px[0]);
/// }
/// # Ok(())
/// # }
/// ```
///
/// Slices are indexed by column position (see [`Schema::column_index`]) and borrow the scanner until the
/// next call to `next_block`. Integer columns come as `i64` ticks, float columns as `f64`.
pub struct Scanner {
    file: File,
    schema: Schema,
    scanner: *mut ffi::AuraScanner,
    float_mask: ffi::AuraMask,
    want_mask: ffi::AuraMask,
    end_block: usize,
    verify_crc: bool,
    threads: usize,
    done: bool,
}

unsafe impl Send for Scanner {}

/// One decoded block of a [`Scanner`].
pub struct ScanBlock<'a> {
    buf: &'a ffi::AuraBlockBuf,
    schema: &'a Schema,
    want: ffi::AuraMask,
    index: usize,
}

impl<'a> ScanBlock<'a> {
    /// Position of the block in the file.
    pub fn block_index(&self) -> usize {
        self.index
    }

    /// Number of parent rows in the block.
    pub fn parent_rows(&self) -> usize {
        usize::try_from(self.buf.parent_rows).unwrap_or(0)
    }

    /// Number of child rows in the block.
    pub fn child_rows(&self) -> usize {
        usize::try_from(self.buf.child_rows).unwrap_or(0)
    }

    /// Row count and raw column of column `column` if it was requested.
    fn column(&self, column: usize) -> Option<(usize, &'a ffi::AuraColumn)> {
        if column >= self.schema.num_columns() || !self.want.has(column) {
            return None;
        }
        let sl = &self.schema.raw.columns[column];
        let n = if sl.axis == 0 {
            self.parent_rows()
        } else {
            self.child_rows()
        };
        Some((n, sl))
    }

    fn slice<T>(&self, column: usize, n: usize) -> Option<&'a [T]> {
        let p = self.buf.cols[column] as *const T;
        if p.is_null() {
            None
        } else {
            /* The core sized the buffer for at least this block's rows of this column's kind */
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    /// Values of a requested `Int64` column (ticks for fixed-point columns). For a column with exceptions
    /// these are the low 64 bits of values that may be wider; see [`ScanBlock::hi_slice`] and
    /// [`ScanBlock::i128_at`].
    pub fn i64_slice(&self, column: usize) -> Option<&'a [i64]> {
        let (n, sl) = self.column(column)?;
        if sl.phys_kind != ffi::AURA_KIND_INT64 || self.buf.col_is_f64[column] != 0 {
            return None;
        }
        self.slice(column, n)
    }

    /// High words of a requested `Int64` column with exceptions (128-bit values, as the Python binding
    /// stores a `decimal128`): row `r` is `hi[r] * 2^64 + (lo[r] as u64)` with `lo` from
    /// [`ScanBlock::i64_slice`]. `None` for other columns, whose values all fit `i64`.
    pub fn hi_slice(&self, column: usize) -> Option<&'a [i64]> {
        let (n, sl) = self.column(column)?;
        if sl.phys_kind != ffi::AURA_KIND_INT64 || self.buf.col_is_f64[column] != 0 {
            return None;
        }
        let p = self.buf.hi[column] as *const i64;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    /// Full value (ticks for fixed-point columns) of row `r` of a requested `Int64` column, including
    /// values beyond `i64` in a column with exceptions.
    pub fn i128_at(&self, column: usize, r: usize) -> Option<i128> {
        let lo = *self.i64_slice(column)?.get(r)?;
        Some(match self.hi_slice(column) {
            Some(hi) => (i128::from(hi[r]) << 64) | i128::from(lo as u64),
            None => i128::from(lo),
        })
    }

    /// Values of a requested `Float64` column.
    pub fn f64_slice(&self, column: usize) -> Option<&'a [f64]> {
        let (n, _) = self.column(column)?;
        if self.buf.col_is_f64[column] == 0 {
            return None;
        }
        self.slice(column, n)
    }

    /// Values of a requested `Bool` column, one byte per row (0 or 1).
    pub fn u8_slice(&self, column: usize) -> Option<&'a [u8]> {
        let (n, sl) = self.column(column)?;
        if sl.phys_kind != ffi::AURA_KIND_BOOL {
            return None;
        }
        self.slice(column, n)
    }

    /// Values of a requested `Bytes16` column.
    pub fn bytes16_slice(&self, column: usize) -> Option<&'a [[u8; 16]]> {
        let (n, sl) = self.column(column)?;
        if sl.phys_kind != ffi::AURA_KIND_BYTES16 {
            return None;
        }
        self.slice(column, n)
    }

    /// Dictionary ids of a requested string column; resolve them with [`File::str_dict`] (for a
    /// scanner, [`Scanner::file`]).
    pub fn str_ids(&self, column: usize) -> Option<&'a [i32]> {
        let (n, sl) = self.column(column)?;
        if sl.phys_kind != ffi::AURA_KIND_STR {
            return None;
        }
        self.slice(column, n)
    }

    /// Null mask (1 = null) of a requested nullable column, or `None` for a column that is not
    /// nullable or was not requested.
    pub fn nulls(&self, column: usize) -> Option<&'a [u8]> {
        let (n, sl) = self.column(column)?;
        if sl.column_flags & ffi::AURA_COL_NULLABLE == 0 {
            return None;
        }
        let p = self.buf.nulls[column] as *const u8;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    /// Per-parent-row counts of child group `g` in this block.
    pub fn group_counts(&self, g: usize) -> Option<&'a [i64]> {
        if g >= self.schema.num_groups() {
            return None;
        }
        let p = self.buf.group_counts[g] as *const i64;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, self.parent_rows()) })
        }
    }
}

/// Open `path` for block-by-block reading of all columns.
pub fn scan(path: impl AsRef<Path>) -> Result<Scanner> {
    File::open(path)?.into_scanner()
}

impl File {
    /// Turn the file into a [`Scanner`] over all columns.
    pub fn into_scanner(self) -> Result<Scanner> {
        let schema = self.schema();
        let ncolumns = schema.num_columns();
        let mut float_mask = ffi::AuraMask::default();
        for (i, sl) in schema.raw.columns[..ncolumns].iter().enumerate() {
            if sl.phys_kind == ffi::AURA_KIND_FLOAT64 {
                float_mask.set(i);
            }
        }
        let nb = self.num_blocks();
        Ok(Scanner {
            file: self,
            schema,
            scanner: ptr::null_mut(),
            float_mask,
            want_mask: ffi::AuraMask::first(ncolumns),
            end_block: nb,
            verify_crc: true,
            threads: 0,
            done: false,
        })
    }
}

impl Scanner {
    fn reset_scanner(&mut self) {
        if !self.scanner.is_null() {
            unsafe { ffi::aura_scanner_close(self.scanner) };
            self.scanner = ptr::null_mut();
        }
    }

    /// Decode only these columns (plus whatever the decoder needs internally). Slices of other columns
    /// are `None`. Unknown and repeated names are errors.
    pub fn with_columns(mut self, cols: &[&str]) -> Result<Self> {
        let mut m = ffi::AuraMask::default();
        for (k, &c) in cols.iter().enumerate() {
            if cols[..k].contains(&c) {
                return Err(Error::custom(format!(
                    "column '{c}' is requested more than once"
                )));
            }
            let idx = self
                .schema
                .column_index(c)
                .ok_or_else(|| unknown_column(&self.schema, c))?;
            m.set(idx);
        }
        self.reset_scanner();
        self.want_mask = m;
        Ok(self)
    }

    /// Whether block CRC32s are checked (default `true`).
    pub fn verify_crc(mut self, yes: bool) -> Self {
        self.reset_scanner();
        self.verify_crc = yes;
        self
    }

    /// Decoder prefetch threads: 0 (the default) chooses automatically; 1 decodes synchronously on the
    /// caller thread; > 1 prefetches blocks in background worker threads.
    pub fn threads(mut self, n: usize) -> Self {
        self.reset_scanner();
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
        if self.done || self.end_block == 0 {
            return Ok(None);
        }
        if self.scanner.is_null() {
            check(unsafe {
                ffi::aura_scanner_open(
                    &mut self.scanner,
                    self.file.ptr,
                    0,
                    self.end_block as i64,
                    &self.want_mask,
                    &self.float_mask,
                    self.threads.min(64) as i32,
                    self.verify_crc as c_int,
                )
            })?;
        }
        let mut out_buf: *const ffi::AuraBlockBuf = ptr::null();
        let mut out_idx: i64 = 0;
        let rc = unsafe { ffi::aura_scanner_next(self.scanner, &mut out_buf, &mut out_idx) };
        if rc < 0 {
            return Err(Error::from_code(rc));
        }
        if rc == 0 || out_buf.is_null() {
            self.done = true;
            return Ok(None);
        }
        Ok(Some(ScanBlock {
            buf: unsafe { &*out_buf },
            schema: &self.schema,
            want: self.want_mask,
            index: out_idx as usize,
        }))
    }
}

impl Drop for Scanner {
    fn drop(&mut self) {
        self.reset_scanner();
    }
}
