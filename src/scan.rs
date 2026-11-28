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
/// let price = sc.schema().slot_index("price").unwrap();
/// while let Some(blk) = sc.next_block()? {
///     let px = blk.i64_slice(price).unwrap();
///     println!("{} rows, first price {}", blk.parent_rows(), px[0]);
/// }
/// # Ok(())
/// # }
/// ```
///
/// Slices are indexed by column position (see [`Schema::slot_index`]) and borrow the scanner until the
/// next call to `next_block`. Integer columns come as `i64` ticks, float columns as `f64`.
pub struct Scanner {
    file: File,
    schema: Schema,
    buf: *mut ffi::AuraBlockBuf,
    want_mask: ffi::AuraMask,
    cur_block: usize,
    end_block: usize,
    verify_crc: bool,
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

    /// Row count and raw slot of column `slot` if it was requested.
    fn slot(&self, slot: usize) -> Option<(usize, &'a ffi::AuraSlot)> {
        if slot >= self.schema.num_slots() || !self.want.has(slot) {
            return None;
        }
        let sl = &self.schema.raw.slots[slot];
        let n = if sl.axis == 0 {
            self.parent_rows()
        } else {
            self.child_rows()
        };
        Some((n, sl))
    }

    fn slice<T>(&self, slot: usize, n: usize) -> Option<&'a [T]> {
        let p = self.buf.cols[slot] as *const T;
        if p.is_null() {
            None
        } else {
            /* The core sized the buffer for at least this block's rows of this slot's kind */
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    /// Values of a requested `Int64` column (ticks for fixed-point columns). For a column with exceptions
    /// these are the low 64 bits of values that may be wider; see [`ScanBlock::hi_slice`] and
    /// [`ScanBlock::i128_at`].
    pub fn i64_slice(&self, slot: usize) -> Option<&'a [i64]> {
        let (n, sl) = self.slot(slot)?;
        if sl.phys_kind != ffi::AURA_KIND_INT64 || self.buf.col_is_f64[slot] != 0 {
            return None;
        }
        self.slice(slot, n)
    }

    /// High words of a requested `Int64` column with exceptions (128-bit values, as the Python binding
    /// stores a `decimal128`): row `r` is `hi[r] * 2^64 + (lo[r] as u64)` with `lo` from
    /// [`ScanBlock::i64_slice`]. `None` for other columns, whose values all fit `i64`.
    pub fn hi_slice(&self, slot: usize) -> Option<&'a [i64]> {
        let (n, sl) = self.slot(slot)?;
        if sl.phys_kind != ffi::AURA_KIND_INT64 || self.buf.col_is_f64[slot] != 0 {
            return None;
        }
        let p = self.buf.hi[slot] as *const i64;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    /// Full value (ticks for fixed-point columns) of row `r` of a requested `Int64` column, including
    /// values beyond `i64` in a column with exceptions.
    pub fn i128_at(&self, slot: usize, r: usize) -> Option<i128> {
        let lo = *self.i64_slice(slot)?.get(r)?;
        Some(match self.hi_slice(slot) {
            Some(hi) => (i128::from(hi[r]) << 64) | i128::from(lo as u64),
            None => i128::from(lo),
        })
    }

    /// Values of a requested `Float64` column.
    pub fn f64_slice(&self, slot: usize) -> Option<&'a [f64]> {
        let (n, _) = self.slot(slot)?;
        if self.buf.col_is_f64[slot] == 0 {
            return None;
        }
        self.slice(slot, n)
    }

    /// Values of a requested `Bool` column, one byte per row (0 or 1).
    pub fn u8_slice(&self, slot: usize) -> Option<&'a [u8]> {
        let (n, sl) = self.slot(slot)?;
        if sl.phys_kind != ffi::AURA_KIND_BOOL {
            return None;
        }
        self.slice(slot, n)
    }

    /// Values of a requested `Bytes16` column.
    pub fn bytes16_slice(&self, slot: usize) -> Option<&'a [[u8; 16]]> {
        let (n, sl) = self.slot(slot)?;
        if sl.phys_kind != ffi::AURA_KIND_BYTES16 {
            return None;
        }
        self.slice(slot, n)
    }

    /// Dictionary ids of a requested string column; resolve them with [`File::str_dict`] (for a
    /// scanner, [`Scanner::file`]).
    pub fn str_ids(&self, slot: usize) -> Option<&'a [i32]> {
        let (n, sl) = self.slot(slot)?;
        if sl.phys_kind != ffi::AURA_KIND_STR {
            return None;
        }
        self.slice(slot, n)
    }

    /// Null mask (1 = null) of a requested nullable column, or `None` for a column that is not
    /// nullable or was not requested.
    pub fn nulls(&self, slot: usize) -> Option<&'a [u8]> {
        let (n, sl) = self.slot(slot)?;
        if sl.slot_flags & ffi::AURA_SF_NULLABLE == 0 {
            return None;
        }
        let p = self.buf.nulls[slot] as *const u8;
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
        let nslots = schema.num_slots();
        let mut float_mask = ffi::AuraMask::default();
        for (i, sl) in schema.raw.slots[..nslots].iter().enumerate() {
            if sl.phys_kind == ffi::AURA_KIND_FLOAT64 {
                float_mask.set(i);
            }
        }
        let buf = unsafe { ffi::aura_block_buf_create(&schema.raw, &float_mask) };
        if buf.is_null() {
            return Err(Error::from_code(ffi::AURA_ERR_NOMEM));
        }
        let nb = self.num_blocks();
        Ok(Scanner {
            file: self,
            schema,
            buf,
            want_mask: ffi::AuraMask::first(nslots),
            cur_block: 0,
            end_block: nb,
            verify_crc: true,
        })
    }
}

impl Scanner {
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
                .slot_index(c)
                .ok_or_else(|| unknown_column(&self.schema, c))?;
            m.set(idx);
        }
        self.want_mask = m;
        Ok(self)
    }

    /// Whether block CRC32s are checked (default `true`).
    pub fn verify_crc(mut self, yes: bool) -> Self {
        self.verify_crc = yes;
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
        if self.cur_block >= self.end_block {
            return Ok(None);
        }
        let b = self.cur_block;
        self.cur_block += 1;
        check(unsafe {
            ffi::aura_file_scan_block(
                self.file.ptr,
                b as i64,
                &self.want_mask,
                self.buf,
                self.verify_crc as c_int,
            )
        })?;
        Ok(Some(ScanBlock {
            buf: unsafe { &*self.buf },
            schema: &self.schema,
            want: self.want_mask,
            index: b,
        }))
    }
}

impl Drop for Scanner {
    fn drop(&mut self) {
        if !self.buf.is_null() {
            unsafe { ffi::aura_block_buf_destroy(self.buf) };
        }
        self.buf = ptr::null_mut();
    }
}
