use std::collections::HashMap;
use std::ffi::CStr;
use std::ops::{Bound, RangeBounds};
use std::os::raw::{c_int, c_void};
use std::path::Path;
use std::ptr;

use crate::batch::{Batch, Column};
use crate::error::{check, check_last, last, Error, Result};
use crate::ffi;
use crate::schema::{Axis, Schema};
use crate::util::{check_openable, path_cstring};

/// Directory entry of one optional named attachment ([`File::attachments`]).
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct AttachmentInfo {
    /// Attachment name (unique UTF-8 string within the file).
    pub name: String,
    /// Storage codec (`0` = raw, `1` = Aura rANS, others reserved).
    pub codec: u8,
    /// Reserved per-attachment flags byte.
    pub flags: u8,
    /// CRC-32 of the stored payload bytes.
    pub crc32: u32,
    /// Absolute byte offset of the stored payload in the file.
    pub offset: u64,
    /// Stored (compressed) byte length in the file.
    pub stored_len: u64,
    /// Uncompressed byte length.
    pub raw_len: u64,
}

impl AttachmentInfo {
    fn from_raw(a: &ffi::AuraAttachmentInfo) -> Self {
        let name = unsafe { CStr::from_ptr(a.name.as_ptr()) }
            .to_string_lossy()
            .into_owned();
        Self {
            name,
            codec: a.codec,
            flags: a.flags,
            crc32: a.crc32,
            offset: a.offset,
            stored_len: a.stored_len,
            raw_len: a.raw_len,
        }
    }
}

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
    /// A book with gaps (Format 1.1, [`Book::gap`](crate::Book::gap)): per message, whether the book is unknown
    /// (from a gap to the next snapshot; its levels are then missing). Empty for a book without gaps.
    pub book_unknown: Vec<bool>,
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
            return Err(last(rc).with_path(path)); /* the core's text names the file and says why */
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
        check_last(rc)?;
        Ok(Self {
            ptr,
            _owned_bytes: Some(bytes),
        })
    }

    /// Open a borrowed in-memory file for the duration of `f`, closing the C handle before
    /// `bytes` can be dropped. Callers must not return any buffer borrowing from `File`.
    pub(crate) fn with_bytes<T>(bytes: &[u8], f: impl FnOnce(&File) -> Result<T>) -> Result<T> {
        let mut ptr = ptr::null_mut();
        let rc = unsafe {
            ffi::aura_file_open_mem(&mut ptr, bytes.as_ptr(), bytes.len() as i64, 1 as c_int)
        };
        check_last(rc)?;
        let file = Self {
            ptr,
            _owned_bytes: None,
        };
        f(&file)
    }

    /// The bytes of a file opened from memory.
    #[cfg(feature = "parquet")]
    pub(crate) fn into_bytes(mut self) -> Vec<u8> {
        if !self.ptr.is_null() {
            unsafe { ffi::aura_file_close(self.ptr) };
            self.ptr = ptr::null_mut();
        }
        self._owned_bytes.take().unwrap_or_default()
    }

    /// Decode the file's large dictionaries into scratch files beside `path` instead of into memory.
    #[cfg(feature = "parquet")]
    pub(crate) fn spill_beside(self, path: &Path) -> Result<Self> {
        let beside = path_cstring(path)?;
        crate::error::check(unsafe { ffi::aura_file_spill(self.ptr, beside.as_ptr()) })?;
        Ok(self)
    }

    pub(crate) fn raw_ptr(&self) -> *const ffi::AuraFile {
        self.ptr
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

    /// The roles of a book (docs/SPEC.md 7.9) with how each came to be: `("time", "'ts' found")`,
    /// `("side", "'side' stated")`, ..., `("snapshot flag", "none found")`; empty for a file that is not a
    /// book written from a table (`write_book`, a folded wide snapshot table).
    pub fn book_roles(&self) -> Vec<(&'static str, String)> {
        let schema = self.schema();
        let raw = schema.raw();
        let mut out = Vec::new();
        if raw.num_derived == 0 {
            return out;
        }
        let how = |role: u8| {
            if role & ffi::AURA_ROLE_FOUND != 0 {
                "found"
            } else {
                "stated"
            }
        };
        // SAFETY: 0 < num_derived; the core's derived columns live as long as the file
        let d0 = unsafe { &*ffi::aura_file_derived(self.ptr, 0) };
        let ncol = schema.num_columns();
        let col = |r: u8| (0..ncol).find(|&i| raw.columns[i].role & ffi::AURA_ROLE_MASK == r);
        let named = |i: usize| format!("'{}' {}", schema.column_name(i), how(raw.columns[i].role));
        out.push(match schema.time_column_index() {
            Some(i) => ("time", named(i)),
            None if raw.book_flags & ffi::AURA_BOOK_NO_TIME != 0 => ("time", "none stated".into()),
            None => ("time", "none found".into()),
        });
        if d0.role & ffi::AURA_ROLE_MASK == ffi::AURA_ROLE_SIDE {
            out.push((
                "side",
                format!("'{}' {}", crate::schema::fixed_name(&d0.name), how(d0.role)),
            ));
            for (r, k) in [
                (ffi::AURA_ROLE_PRICE, "price"),
                (ffi::AURA_ROLE_QTY, "quantity"),
            ] {
                if let Some(i) = col(r) {
                    out.push((k, named(i)));
                }
            }
            out.push(match col(ffi::AURA_ROLE_SNAPSHOT) {
                Some(i) => ("snapshot flag", named(i)),
                None if raw.book_flags & ffi::AURA_BOOK_NO_SNAPSHOT != 0 => {
                    ("snapshot flag", "none stated".into())
                }
                None => ("snapshot flag", "none found".into()),
            });
        } else {
            out.push((
                "levels",
                format!("{} level columns {}", raw.num_derived, how(d0.role)),
            ));
        }
        out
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

    /// List optional named attachments stored in the file without decoding their payloads.
    pub fn attachments(&self) -> Vec<AttachmentInfo> {
        let n = unsafe { ffi::aura_file_num_attachments(self.ptr) };
        let mut out = Vec::with_capacity(n as usize);
        for i in 0..n {
            let mut raw = std::mem::MaybeUninit::<ffi::AuraAttachmentInfo>::uninit();
            let rc = unsafe { ffi::aura_file_attachment_info(self.ptr, i, raw.as_mut_ptr()) };
            if rc == ffi::AURA_OK {
                out.push(AttachmentInfo::from_raw(unsafe { &raw.assume_init() }));
            }
        }
        out
    }

    /// Look up one attachment's metadata by name.
    pub fn attachment_info(&self, name: &str) -> Result<Option<AttachmentInfo>> {
        let cname = std::ffi::CString::new(name)
            .map_err(|_| Error::custom(format!("attachment name '{name}' contains a NUL byte")))?;
        let mut raw = std::mem::MaybeUninit::<ffi::AuraAttachmentInfo>::uninit();
        let rc =
            unsafe { ffi::aura_file_find_attachment(self.ptr, cname.as_ptr(), raw.as_mut_ptr()) };
        if rc == ffi::AURA_ERR_NOT_FOUND {
            return Ok(None);
        }
        check_last(rc)?;
        Ok(Some(AttachmentInfo::from_raw(unsafe {
            &raw.assume_init()
        })))
    }

    /// Zero-copy slice of an attachment's stored (possibly compressed) bytes, verifying its CRC-32.
    pub fn attachment_stored(&self, name: &str, verify_crc: bool) -> Result<&[u8]> {
        let cname = std::ffi::CString::new(name)
            .map_err(|_| Error::custom(format!("attachment name '{name}' contains a NUL byte")))?;
        let mut ptr: *const u8 = ptr::null();
        let mut len: i64 = 0;
        let rc = unsafe {
            ffi::aura_file_attachment_stored(
                self.ptr,
                cname.as_ptr(),
                verify_crc as c_int,
                &mut ptr,
                &mut len,
            )
        };
        check_last(rc)?;
        let len = usize::try_from(len).map_err(|_| Error::from_code(ffi::AURA_ERR_CORRUPT))?;
        if len == 0 || ptr.is_null() {
            return Ok(&[]);
        }
        Ok(unsafe { std::slice::from_raw_parts(ptr, len) })
    }

    /// Read and decode a named attachment, verifying its CRC-32.
    pub fn read_attachment(&self, name: &str) -> Result<Vec<u8>> {
        self.read_attachment_opts(name, true)
    }

    /// Like [`File::read_attachment`], choosing whether to verify its CRC-32.
    pub fn read_attachment_opts(&self, name: &str, verify_crc: bool) -> Result<Vec<u8>> {
        let cname = std::ffi::CString::new(name)
            .map_err(|_| Error::custom(format!("attachment name '{name}' contains a NUL byte")))?;
        let mut ptr: *mut u8 = ptr::null_mut();
        let mut len: i64 = 0;
        let rc = unsafe {
            ffi::aura_file_read_attachment(
                self.ptr,
                cname.as_ptr(),
                verify_crc as c_int,
                &mut ptr,
                &mut len,
            )
        };
        check_last(rc)?;
        let n = usize::try_from(len).map_err(|_| Error::from_code(ffi::AURA_ERR_CORRUPT))?;
        let out = if n == 0 || ptr.is_null() {
            Vec::new()
        } else {
            unsafe { std::slice::from_raw_parts(ptr, n) }.to_vec()
        };
        if !ptr.is_null() {
            unsafe { ffi::aura_free(ptr as *mut c_void) };
        }
        Ok(out)
    }

    /// The notes area: the 512 bytes of text at the start of the file that say what the file is (what a hex
    /// dump shows), and whether its own checksum holds. A damaged notes area never stops a read of the data:
    /// nothing a reader needs lives there.
    pub fn notes(&self) -> (String, bool) {
        let (mut p, mut n) = (ptr::null(), 0u32);
        let rc = unsafe { ffi::aura_file_notes(self.ptr, &mut p, &mut n) };
        let bytes = unsafe { std::slice::from_raw_parts(p.cast::<u8>(), n as usize) };
        (
            String::from_utf8_lossy(bytes).into_owned(),
            rc == ffi::AURA_OK,
        )
    }

    /// The description line of the notes area ([`WriteOptions::description`](crate::WriteOptions::description),
    /// [`edit_notes`]); `None` when there is none or the notes area is damaged.
    pub fn description(&self) -> Option<String> {
        self.note(c"description")
    }

    /// The `book:` line of the notes area: what the rows say about an order book that is not a book of levels
    /// (no row removes a level, or the book ends crossed); `None` when there is none.
    pub fn book_note(&self) -> Option<String> {
        self.note(c"book")
    }

    fn note(&self, key: &std::ffi::CStr) -> Option<String> {
        let (mut p, mut n) = (ptr::null(), 0u32);
        let (mut np, mut nn) = (ptr::null(), 0u32);
        unsafe {
            if ffi::aura_file_notes(self.ptr, &mut np, &mut nn) != ffi::AURA_OK
                || ffi::aura_file_note(self.ptr, key.as_ptr(), &mut p, &mut n) != ffi::AURA_OK
                || n == 0
            {
                return None;
            }
            let bytes = std::slice::from_raw_parts(p.cast::<u8>(), n as usize);
            Some(String::from_utf8_lossy(bytes).into_owned())
        }
    }

    /// The plan of the file as text: one line for the file (block rows, profile, time column), then one line
    /// per stored column (type, kind, scale, predictor with the columns it reads by name, context, flags,
    /// text form, position). [`WriteOptions::plan`](crate::WriteOptions::plan) takes it.
    pub fn plan(&self) -> Result<String> {
        let (mut p, mut n) = (ptr::null_mut(), 0i64);
        check_last(unsafe { ffi::aura_file_plan(self.ptr, &mut p, &mut n) })?;
        let mut t = ptr::null_mut();
        let rc = unsafe { ffi::aura_plan_text(p, n, &mut t) };
        unsafe { ffi::aura_free(p as *mut c_void) };
        check_last(rc)?;
        Ok(crate::writer::take_text(t))
    }

    /// Smallest and largest value of the time column over all blocks, or `None` when the file has no
    /// time column or no rows. Null (and NaN) times are left out. The values are values of the column:
    /// integers (unsigned for a `uint64` column), or floats for a float column, compared as such.
    pub fn time_range(&self) -> Option<(TimeValue, TimeValue)> {
        let info = self.info().ok()?;
        if info.has_time_range == 0 {
            return None;
        }
        Some((TimeValue::of(&info.time_min), TimeValue::of(&info.time_max)))
    }

    fn info(&self) -> Result<ffi::AuraFileInfo> {
        let mut out = std::mem::MaybeUninit::<ffi::AuraFileInfo>::zeroed();
        check(unsafe { ffi::aura_file_info(self.ptr, out.as_mut_ptr()) })?;
        Ok(unsafe { out.assume_init() })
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
            threads: 0,
            verify_crc: true,
            filters: Vec::new(),
            rows: None,
        }
    }

    /// Synthesize OHLCV bars from this open file at any arbitrary `interval` (duration text such as
    /// `"100ms"`, `"1s"`, `"5s"`, `"1m"`, `"7m"`, `"1h"`, `"1d"`, or a positive tick count in the
    /// time column's native unit).
    pub fn ohlcv(&self, interval: impl Into<crate::OhlcvInterval>) -> crate::OhlcvBuilder<'_> {
        crate::OhlcvBuilder::from_file(self, interval.into())
    }
}

/// Rewrite the notes area of the file at `path` in place with a new description (one line of at most 160
/// bytes of UTF-8; `None` removes it). Only the 512 bytes of the notes area change: the data, the plan and
/// every other checksum stay as they are.
pub fn edit_notes(path: impl AsRef<Path>, description: Option<&str>) -> Result<()> {
    let path = path.as_ref();
    let cpath = path_cstring(path)?;
    let d = description
        .map(std::ffi::CString::new)
        .transpose()
        .map_err(|_| Error::custom("the description contains a NUL byte"))?;
    let rc = unsafe {
        ffi::aura_notes_edit(
            cpath.as_ptr(),
            d.as_ref().map_or(ptr::null(), |x| x.as_ptr()),
        )
    };
    if rc != ffi::AURA_OK {
        return Err(last(rc).with_path(path));
    }
    Ok(())
}

/// Join Aura files into one, block by block: every read of the result gives the rows of the files one after the
/// other. The files must be coded alike (the same saved plan, [`File::plan`], and the same metadata: write the
/// others with [`WriteOptions::plan`](crate::WriteOptions::plan) of the first). Blocks are copied byte for byte,
/// nothing is re-encoded, except the blocks of a later file whose text column numbers its values differently from
/// the merged dictionary (a table; for an order book that is an error). The result is written like any file (a
/// hidden temporary file renamed over `out`), so `out` may be one of `inputs`. Files with attachments are refused.
pub fn join<P: AsRef<Path>>(out: impl AsRef<Path>, inputs: &[P]) -> Result<()> {
    let out = out.as_ref();
    join_impl(Some(out), inputs).map_err(|e| e.with_path(out))?;
    Ok(())
}

/// [`join`] into memory: the joined file's bytes.
pub fn join_to_vec<P: AsRef<Path>>(inputs: &[P]) -> Result<Vec<u8>> {
    join_impl(None, inputs)
}

/// Append Aura files to the file at `path` block by block (`join(path, [path, more...])`): the file is replaced by
/// the joined one in one step.
pub fn append<P: AsRef<Path>>(path: impl AsRef<Path>, more: &[P]) -> Result<()> {
    let path = path.as_ref();
    let mut all: Vec<&Path> = vec![path];
    all.extend(more.iter().map(|p| p.as_ref()));
    join(path, &all)
}

/// What [`repair`] kept and dropped (`AuraRepairReport` of aura.h).
pub type RepairReport = ffi::AuraRepairReport;

/// Write what can be read of the damaged file at `input` as a new file at `output`, and say what was kept and
/// dropped. When its directory holds, every block whose checksum holds and that decodes whole is copied byte for
/// byte and the others are dropped; an unfinished or cut file (no directory) has its blocks found one after the
/// other until one does not decode. A damaged header, or lost dictionaries of text columns, are errors: nothing is
/// invented.
pub fn repair(input: impl AsRef<Path>, output: impl AsRef<Path>) -> Result<RepairReport> {
    let (input, output) = (input.as_ref(), output.as_ref());
    let (ci, co) = (path_cstring(input)?, path_cstring(output)?);
    let mut rep = RepairReport::default();
    let (mut buf, mut len) = (ptr::null_mut(), 0i64);
    let rc = unsafe { ffi::aura_repair(co.as_ptr(), ci.as_ptr(), &mut rep, &mut buf, &mut len) };
    if rc != ffi::AURA_OK {
        return Err(last(rc).with_path(input));
    }
    Ok(rep)
}

fn join_impl<P: AsRef<Path>>(out: Option<&Path>, inputs: &[P]) -> Result<Vec<u8>> {
    if inputs.is_empty() {
        return Err(Error::custom("join needs at least one file"));
    }
    let cins = inputs
        .iter()
        .map(|p| path_cstring(p.as_ref()))
        .collect::<Result<Vec<_>>>()?;
    let ptrs: Vec<*const std::ffi::c_char> = cins.iter().map(|c| c.as_ptr()).collect();
    let cout = out.map(path_cstring).transpose()?;
    let (mut buf, mut len) = (ptr::null_mut(), 0i64);
    let rc = unsafe {
        ffi::aura_join(
            cout.as_ref().map_or(ptr::null(), |c| c.as_ptr()),
            ptrs.as_ptr(),
            ptrs.len() as u32,
            &mut buf,
            &mut len,
        )
    };
    if rc != ffi::AURA_OK {
        return Err(last(rc));
    }
    if buf.is_null() {
        return Ok(Vec::new());
    }
    let v = unsafe { std::slice::from_raw_parts(buf, len as usize) }.to_vec();
    unsafe { ffi::aura_free(buf as *mut std::ffi::c_void) };
    Ok(v)
}

impl Drop for File {
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            unsafe { ffi::aura_file_close(self.ptr) };
        }
    }
}

/// A value of a time column, from [`File::time_range`].
#[derive(Debug, Clone, Copy, PartialEq)]
pub enum TimeValue {
    /// An integer, date or timestamp column (in its own unit).
    Int(i64),
    /// A `uint64` column.
    UInt(u64),
    /// A float column.
    Float(f64),
}

impl std::fmt::Display for TimeValue {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            TimeValue::Int(x) => write!(f, "{x}"),
            TimeValue::UInt(x) => write!(f, "{x}"),
            TimeValue::Float(x) => write!(f, "{x}"),
        }
    }
}

impl TimeValue {
    fn of(v: &ffi::AuraValue) -> Self {
        match v.kind {
            ffi::AURA_V_UINT => TimeValue::UInt(v.u),
            ffi::AURA_V_FLOAT => TimeValue::Float(v.f),
            _ => TimeValue::Int(v.i),
        }
    }

    /// The value as an `i64` (the integer of an integer column; `None` for a float or a `uint64` beyond `i64`)
    pub fn as_i64(self) -> Option<i64> {
        match self {
            TimeValue::Int(x) => Some(x),
            TimeValue::UInt(x) => i64::try_from(x).ok(),
            TimeValue::Float(_) => None,
        }
    }

    /// The value as an `f64` (exact for a float column)
    pub fn as_f64(self) -> f64 {
        match self {
            TimeValue::Int(x) => x as f64,
            TimeValue::UInt(x) => x as f64,
            TimeValue::Float(x) => x,
        }
    }
}

/// A bound of [`ReadBuilder::range`]: a value of the time column in its own unit (an integer, or a float for a
/// float column), a moment as ISO 8601 text (`"2026-01-07T14:30:00Z"`; no zone is UTC; `"2026-01-07"` alone is
/// that day, the whole day as an end), seconds and nanoseconds since the Unix epoch, or days since it. The core
/// turns it into a value of the column, rounding toward the range (docs/SPEC.md 11.6).
#[derive(Debug, Clone, PartialEq)]
pub enum TimeBound {
    /// A signed number in the column's unit.
    Int(i64),
    /// An unsigned number in the column's unit.
    UInt(u64),
    /// A number in the column's unit (finite).
    Float(f64),
    /// ISO 8601 text.
    Text(String),
    /// Seconds and nanoseconds since the Unix epoch.
    Moment {
        /// Whole seconds.
        secs: i64,
        /// Nanoseconds, `0..1_000_000_000`.
        nanos: u32,
    },
    /// Days since the Unix epoch.
    Date(i64),
}

impl From<i64> for TimeBound {
    fn from(v: i64) -> Self {
        TimeBound::Int(v)
    }
}
impl From<u64> for TimeBound {
    fn from(v: u64) -> Self {
        TimeBound::UInt(v)
    }
}
impl From<f64> for TimeBound {
    fn from(v: f64) -> Self {
        TimeBound::Float(v)
    }
}
impl From<&str> for TimeBound {
    fn from(v: &str) -> Self {
        TimeBound::Text(v.to_string())
    }
}
impl From<String> for TimeBound {
    fn from(v: String) -> Self {
        TimeBound::Text(v)
    }
}

/// The next double above (`up`) or below `x`
fn next_f64(x: f64, up: bool) -> f64 {
    if x.is_nan() || (x.is_infinite() && (x > 0.0) == up) {
        return x;
    }
    if x == 0.0 {
        let tiny = f64::from_bits(1);
        return if up { tiny } else { -tiny };
    }
    let b = x.to_bits();
    let away = (x > 0.0) == up;
    f64::from_bits(if away { b + 1 } else { b - 1 })
}

impl TimeBound {
    /// The inclusive bound an excluded one is (`start`: the first value after it)
    pub(crate) fn included(self, start: bool) -> Result<TimeBound> {
        Ok(match self {
            TimeBound::Int(x) => {
                let y = i128::from(x) + if start { 1 } else { -1 };
                if let Ok(v) = i64::try_from(y) {
                    TimeBound::Int(v)
                } else if let Ok(v) = u64::try_from(y) {
                    TimeBound::UInt(v)
                } else {
                    TimeBound::Float(-1e19) /* below every value a column holds */
                }
            }
            TimeBound::UInt(x) => {
                if start {
                    match x.checked_add(1) {
                        Some(v) => TimeBound::UInt(v),
                        None => TimeBound::Float(1e20),
                    }
                } else if x == 0 {
                    TimeBound::Int(-1)
                } else {
                    TimeBound::UInt(x - 1)
                }
            }
            TimeBound::Float(x) => TimeBound::Float(next_f64(x, start)),
            other => {
                return Err(Error::custom(format!(
                    "an excluded time bound must be a number, not {other:?}"
                )))
            }
        })
    }

    pub(crate) fn value(&self, keep: &mut Vec<std::ffi::CString>) -> Result<ffi::AuraValue> {
        let mut v = ffi::AuraValue {
            kind: ffi::AURA_V_NONE,
            nanos: 0,
            i: 0,
            u: 0,
            f: 0.0,
            text: ptr::null(),
            len: 0,
        };
        match self {
            TimeBound::Int(x) => (v.kind, v.i) = (ffi::AURA_V_INT, *x),
            TimeBound::UInt(x) => (v.kind, v.u) = (ffi::AURA_V_UINT, *x),
            TimeBound::Float(x) => (v.kind, v.f) = (ffi::AURA_V_FLOAT, *x),
            TimeBound::Moment { secs, nanos } => {
                (v.kind, v.i, v.nanos) = (ffi::AURA_V_TIME, *secs, *nanos)
            }
            TimeBound::Date(d) => (v.kind, v.i) = (ffi::AURA_V_DATE, *d),
            TimeBound::Text(t) => {
                let c = std::ffi::CString::new(t.as_str())
                    .map_err(|_| Error::custom("a time bound contains a NUL byte"))?;
                v.kind = ffi::AURA_V_TEXT;
                v.text = c.as_ptr();
                v.len = t.len() as i64;
                keep.push(c);
            }
        }
        Ok(v)
    }
}

/// A value of a row filter ([`ReadBuilder::filter`], [`Scanner::filter`](crate::Scanner::filter)) in Rust's
/// types. The core converts it to the column's type: numbers to integer, float (cast to the column's width) and
/// decimal columns (exactly, at the column's scale), text to string columns, bytes to binary, fixed binary and
/// UUID columns, a bool to bool columns, a moment, a day or ISO 8601 text to timestamp and date columns (the
/// value the moment is exactly), an integer to a time column as its own value. [`FilterValue::Null`] matches
/// nulls; a value of a kind the column cannot take is an error.
#[derive(Debug, Clone, PartialEq)]
pub enum FilterValue {
    /// Matches the rows whose value is null.
    Null,
    /// A bool.
    Bool(bool),
    /// A signed integer.
    Int(i64),
    /// An unsigned integer.
    UInt(u64),
    /// A float (NaN matches NaN rows).
    Float(f64),
    /// Text.
    Text(String),
    /// Bytes.
    Bytes(Vec<u8>),
    /// An exact number as decimal text (`"12.50"`).
    Decimal(String),
    /// Seconds and nanoseconds since the Unix epoch (for time and duration columns: a duration).
    Moment {
        /// Whole seconds.
        secs: i64,
        /// Nanoseconds, `0..1_000_000_000`.
        nanos: u32,
    },
    /// Days since the Unix epoch.
    Date(i64),
}

impl From<i64> for FilterValue {
    fn from(x: i64) -> Self {
        FilterValue::Int(x)
    }
}
impl From<u64> for FilterValue {
    fn from(x: u64) -> Self {
        FilterValue::UInt(x)
    }
}
impl From<f64> for FilterValue {
    fn from(x: f64) -> Self {
        FilterValue::Float(x)
    }
}
impl From<bool> for FilterValue {
    fn from(x: bool) -> Self {
        FilterValue::Bool(x)
    }
}
impl From<&str> for FilterValue {
    fn from(x: &str) -> Self {
        FilterValue::Text(x.to_string())
    }
}
impl From<String> for FilterValue {
    fn from(x: String) -> Self {
        FilterValue::Text(x)
    }
}
impl From<Vec<u8>> for FilterValue {
    fn from(x: Vec<u8>) -> Self {
        FilterValue::Bytes(x)
    }
}

/// The filters of a read or scan as the core's predicates; `keep` holds what the pointers point into
pub(crate) struct Predicates {
    _names: Vec<std::ffi::CString>,
    _values: Vec<Vec<ffi::AuraValue>>,
    pub(crate) preds: Vec<ffi::AuraPredicate>,
}

pub(crate) fn predicates(filters: &[(String, Vec<FilterValue>)]) -> Result<Predicates> {
    let mut names = Vec::new();
    let mut values = Vec::new();
    for (name, vals) in filters {
        names.push(
            std::ffi::CString::new(name.as_str())
                .map_err(|_| Error::custom("a column name contains a NUL byte"))?,
        );
        values.push(
            vals.iter()
                .map(|v| {
                    let mut a = ffi::AuraValue {
                        kind: ffi::AURA_V_NULL,
                        nanos: 0,
                        i: 0,
                        u: 0,
                        f: 0.0,
                        text: ptr::null(),
                        len: 0,
                    };
                    let bytes = |a: &mut ffi::AuraValue, kind: u8, b: &[u8]| {
                        a.kind = kind;
                        a.text = b.as_ptr() as *const std::os::raw::c_char;
                        a.len = b.len() as i64;
                    };
                    match v {
                        FilterValue::Null => {}
                        FilterValue::Bool(x) => (a.kind, a.i) = (ffi::AURA_V_BOOL, *x as i64),
                        FilterValue::Int(x) => (a.kind, a.i) = (ffi::AURA_V_INT, *x),
                        FilterValue::UInt(x) => (a.kind, a.u) = (ffi::AURA_V_UINT, *x),
                        FilterValue::Float(x) => (a.kind, a.f) = (ffi::AURA_V_FLOAT, *x),
                        FilterValue::Text(t) => bytes(&mut a, ffi::AURA_V_TEXT, t.as_bytes()),
                        FilterValue::Bytes(b) => bytes(&mut a, ffi::AURA_V_BYTES, b),
                        FilterValue::Decimal(t) => bytes(&mut a, ffi::AURA_V_DECIMAL, t.as_bytes()),
                        FilterValue::Moment { secs, nanos } => {
                            (a.kind, a.i, a.nanos) = (ffi::AURA_V_TIME, *secs, *nanos)
                        }
                        FilterValue::Date(d) => (a.kind, a.i) = (ffi::AURA_V_DATE, *d),
                    }
                    a
                })
                .collect::<Vec<_>>(),
        );
    }
    let preds = names
        .iter()
        .zip(&values)
        .map(|(n, v)| ffi::AuraPredicate {
            column: n.as_ptr(),
            values: v.as_ptr(),
            nvalues: v.len() as u32,
        })
        .collect();
    Ok(Predicates {
        _names: names,
        _values: values,
        preds,
    })
}

/// A read of a file, configured with chained calls and run with [`ReadBuilder::finish`] (columns) or
/// [`ReadBuilder::depth`] (order-book view). Returned by [`read`] and [`File::query`].
pub struct ReadBuilder<'a> {
    file: Option<&'a File>,
    path: Option<std::path::PathBuf>,
    cols: Option<Vec<String>>,
    lo: Bound<TimeBound>,
    hi: Bound<TimeBound>,
    as_float: bool,
    threads: usize,
    verify_crc: bool,
    filters: Vec<(String, Vec<FilterValue>)>,
    rows: Option<Vec<u64>>,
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
        threads: 0,
        verify_crc: true,
        filters: Vec::new(),
        rows: None,
    }
}

/// A core result, freed on drop
pub(crate) struct CoreResult(pub(crate) *mut ffi::AuraResult);

impl Drop for CoreResult {
    fn drop(&mut self) {
        unsafe { ffi::aura_result_free(self.0) };
    }
}

/// Output column `i` of a result
pub(crate) fn result_column(
    r: *const ffi::AuraResult,
    i: u32,
) -> Result<&'static ffi::AuraArrayOut> {
    let p = unsafe { ffi::aura_result_column(r, i) };
    if p.is_null() {
        return Err(Error::from_code(ffi::AURA_ERR_ARGS));
    }
    Ok(unsafe { &*p })
}

/// `n` items of T at p (an empty slice for none)
pub(crate) fn items<'a, T>(p: *const c_void, n: usize) -> &'a [T] {
    if n == 0 || p.is_null() {
        &[]
    } else {
        unsafe { std::slice::from_raw_parts(p as *const T, n) }
    }
}

/// Borrow the contiguous byte buffer and per-item offset slices of an offset+bytes array.
enum OffsetSlice<'a> {
    I32(&'a [i32]),
    I64(&'a [i64]),
}

impl<'a> OffsetSlice<'a> {
    fn from_raw(offs: *const c_void, w: u8, cnt: usize) -> Self {
        if w == 4 {
            Self::I32(items::<i32>(offs, cnt + 1))
        } else {
            Self::I64(items::<i64>(offs, cnt + 1))
        }
    }

    #[inline(always)]
    fn span(&self, k: usize) -> (usize, usize) {
        match self {
            Self::I32(s) => (s[k] as usize, s[k + 1] as usize),
            Self::I64(s) => (s[k] as usize, s[k + 1] as usize),
        }
    }

    fn total(&self, cnt: usize) -> usize {
        if cnt == 0 {
            return 0;
        }
        match self {
            Self::I32(s) => s[cnt] as usize,
            Self::I64(s) => s[cnt] as usize,
        }
    }
}

/// Build a `Column::Str` or `Column::Binary` directly from borrowed `(offsets, values)` without
/// allocating `N` intermediate `Vec<u8>`s or double-validating UTF-8.
fn text_column_from_out(o: &ffi::AuraArrayOut, binary: bool) -> Column {
    let n = o.length as usize;
    let offs = OffsetSlice::from_raw(o.offsets, o.offsets_width, n);
    let total = offs.total(n);
    let data = items::<u8>(o.values, total);

    if !binary {
        let mut map: std::collections::HashMap<&[u8], i32> = std::collections::HashMap::new();
        let mut dict: Vec<String> = Vec::new();
        let mut ids: Vec<i32> = Vec::with_capacity(n);
        let mut all_utf8 = true;

        for k in 0..n {
            let (a, b) = offs.span(k);
            let slice = &data[a..b];
            if let Some(&id) = map.get(slice) {
                ids.push(id);
                continue;
            }
            match std::str::from_utf8(slice) {
                Ok(s) => {
                    let id = i32::try_from(dict.len()).expect("more than 2^31 distinct strings");
                    map.insert(slice, id);
                    dict.push(s.to_owned());
                    ids.push(id);
                }
                Err(_) => {
                    all_utf8 = false;
                    break;
                }
            }
        }
        if all_utf8 {
            return Column::Str { ids, dict };
        }
    }

    let mut dict = Vec::with_capacity(n);
    for k in 0..n {
        let (a, b) = offs.span(k);
        dict.push(data[a..b].to_vec());
    }
    Column::Binary {
        ids: (0..n as i32).collect(),
        dict,
    }
}

/// One output column of the core as a [`Column`] and its null bytes (`Some` when the column may hold nulls)
fn column_of(
    o: &ffi::AuraArrayOut,
    nullable: bool,
    scale: u8,
) -> Result<(Column, Option<Vec<u8>>)> {
    let n = o.length as usize;
    let t = o.type_.type_;
    let nulls = if o.null_count > 0 {
        Some(items::<u8>(o.validity as *const c_void, n).to_vec())
    } else if nullable {
        Some(vec![0u8; n])
    } else {
        None
    };
    let binary = t == ffi::AURA_T_BINARY || t == ffi::AURA_T_FIXED_BINARY;
    let col = if t == ffi::AURA_T_NULL {
        Column::Bool(vec![false; n])
    } else if t == ffi::AURA_T_BOOL {
        Column::Bool(items::<u8>(o.values, n).iter().map(|&b| b != 0).collect())
    } else if t == ffi::AURA_T_UUID || (t == ffi::AURA_T_FIXED_BINARY && o.type_.fixed_width == 16)
    {
        Column::Bytes16(items::<[u8; 16]>(o.values, n).to_vec())
    } else if !o.dict_offsets.is_null() || !o.offsets.is_null() {
        if !o.dict_offsets.is_null() {
            let ids = items::<i32>(o.values, n).to_vec();
            let cnt = o.dict_len as usize;
            let offs = OffsetSlice::from_raw(o.dict_offsets, o.dict_offsets_width, cnt);
            let total = offs.total(cnt);
            let data = items::<u8>(o.dict_bytes as *const c_void, total);
            if !binary {
                let mut str_dict = Vec::with_capacity(cnt);
                let mut all_utf8 = true;
                for k in 0..cnt {
                    let (a, b) = offs.span(k);
                    match std::str::from_utf8(&data[a..b]) {
                        Ok(s) => str_dict.push(s.to_owned()),
                        Err(_) => {
                            all_utf8 = false;
                            break;
                        }
                    }
                }
                if all_utf8 {
                    Column::Str {
                        ids,
                        dict: str_dict,
                    }
                } else {
                    let dict = (0..cnt)
                        .map(|k| {
                            let (a, b) = offs.span(k);
                            data[a..b].to_vec()
                        })
                        .collect();
                    Column::Binary { ids, dict }
                }
            } else {
                let dict = (0..cnt)
                    .map(|k| {
                        let (a, b) = offs.span(k);
                        data[a..b].to_vec()
                    })
                    .collect();
                Column::Binary { ids, dict }
            }
        } else {
            text_column_from_out(o, binary)
        }
    } else {
        match o.values_type {
            ffi::AURA_T_FLOAT64 => Column::Float64 {
                values: items::<f64>(o.values, n).to_vec(),
                scale,
            },
            ffi::AURA_T_DECIMAL => {
                /* a decimal of 16 or 32 bytes: its low and high words */
                let w = o.value_bytes as usize / 8; /* the low word, the high word, sign words */
                let words = items::<i64>(o.values, n * w);
                let vals: Vec<i128> = (0..n)
                    .map(|r| (i128::from(words[r * w + 1]) << 64) | i128::from(words[r * w] as u64))
                    .collect();
                if vals.iter().all(|&v| i64::try_from(v).is_ok()) {
                    let values = vals.into_iter().map(|v| v as i64).collect();
                    if scale > 0 {
                        Column::Fixed64 { values, scale }
                    } else {
                        Column::Int64(values)
                    }
                } else {
                    Column::Fixed128 {
                        values: vals,
                        scale,
                    }
                }
            }
            _ => {
                let values = items::<i64>(o.values, n).to_vec();
                if scale > 0 && scale != crate::RAW_FLOAT_SCALE {
                    Column::Fixed64 { values, scale }
                } else {
                    Column::Int64(values)
                }
            }
        }
    };
    Ok((col, nulls))
}

/// The scale a column reads back with: a decimal's, the raw-float scale for float16 / float32 bit lanes, else the
/// stored one
pub(crate) fn column_scale(sl: &ffi::AuraColumn) -> u8 {
    match sl.logical.type_ {
        ffi::AURA_T_DECIMAL => sl.logical.dec_scale,
        ffi::AURA_T_FLOAT16 | ffi::AURA_T_FLOAT32 if sl.phys_kind == ffi::AURA_KIND_INT64 => {
            crate::RAW_FLOAT_SCALE
        }
        _ => sl.scale,
    }
}

impl<'a> ReadBuilder<'a> {
    /// Read only these columns, in this order (default: all, in the order they were written). An unknown or
    /// repeated name makes the read fail.
    pub fn columns(mut self, cols: &[&str]) -> Self {
        self.cols = Some(cols.iter().map(|s| (*s).to_string()).collect());
        self
    }

    /// Read only the rows whose time lies in `range` (for example `t0..t1` or `t0..=t1`): integers in the time
    /// column's own unit (see [`ReadBuilder::range_of`] for floats, text and moments). Blocks outside the range
    /// are skipped without decoding; rows whose time is null (or NaN) are never in a range. The read fails if
    /// the file has no time column (see [`Schema::time_column`]).
    pub fn range(self, range: impl RangeBounds<i64>) -> Self {
        self.range_of(range)
    }

    /// [`ReadBuilder::range`] with bounds of any kind ([`TimeBound`]): a number in the column's own unit (an
    /// `f64` for a float column), ISO 8601 text (`"2026-01-07T14:30:00Z"`..=`"2026-01-08"`), seconds and
    /// nanoseconds since the epoch, or days. The core turns them into values of the column, rounding toward the
    /// range (docs/SPEC.md 11.6). An excluded bound must be a number.
    pub fn range_of<T: Into<TimeBound> + Clone>(mut self, range: impl RangeBounds<T>) -> Self {
        let conv = |b: Bound<&T>| match b {
            Bound::Included(x) => Bound::Included(x.clone().into()),
            Bound::Excluded(x) => Bound::Excluded(x.clone().into()),
            Bound::Unbounded => Bound::Unbounded,
        };
        self.lo = conv(range.start_bound());
        self.hi = conv(range.end_bound());
        self
    }

    /// Return columns stored at a decimal scale as `Column::Float64` (`ticks as f64 / 10^scale`) instead of
    /// `Column::Fixed64` ticks (default `false`; float columns are always floats). Ticks beyond 2^53 are
    /// rounded to a double before the division, so such a value can be the double next to the nearest one.
    pub fn floats(mut self, yes: bool) -> Self {
        self.as_float = yes;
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

    /// Keep only the rows whose value of `column` equals one of `values` (see [`FilterValue`]); several
    /// filters must all hold. Blocks without a matching row are not decoded for the other columns. A book is
    /// filtered on its message columns.
    pub fn filter<V: Into<FilterValue>>(
        mut self,
        column: &str,
        values: impl IntoIterator<Item = V>,
    ) -> Self {
        self.filters.push((
            column.to_string(),
            values.into_iter().map(Into::into).collect(),
        ));
        self
    }

    /// Read exactly the rows with these numbers (counted from 0 in the table the read gives without them), in
    /// the order asked; a number may repeat. Only the blocks that hold an asked row are decoded, each once and
    /// whole. A number past the end is an error that names it. Combines with [`columns`](ReadBuilder::columns);
    /// the core refuses it with a [`range`](ReadBuilder::range), a [`filter`](ReadBuilder::filter) and
    /// [`depth`](ReadBuilder::depth), whose rows are not the rows of the table.
    pub fn rows(mut self, rows: impl IntoIterator<Item = u64>) -> Self {
        self.rows = Some(rows.into_iter().collect());
        self
    }

    fn bound(b: &Bound<TimeBound>, start: bool) -> Result<Option<TimeBound>> {
        Ok(match b {
            Bound::Included(x) => Some(x.clone()),
            Bound::Excluded(x) => Some(x.clone().included(start)?),
            Bound::Unbounded => None,
        })
    }

    /// The core's read of the options (view, output flags) on file f
    fn run(&self, f: &File, view: u8, depth: u32, flags: u32) -> Result<CoreResult> {
        let mut keep = Vec::new();
        let names: Vec<std::ffi::CString> = match &self.cols {
            Some(c) => c
                .iter()
                .map(|n| {
                    std::ffi::CString::new(n.as_str())
                        .map_err(|_| Error::custom("a column name contains a NUL byte"))
                })
                .collect::<Result<_>>()?,
            None => Vec::new(),
        };
        let ptrs: Vec<*const std::os::raw::c_char> = names.iter().map(|c| c.as_ptr()).collect();
        let lo = Self::bound(&self.lo, true)?
            .map(|b| b.value(&mut keep))
            .transpose()?;
        let hi = Self::bound(&self.hi, false)?
            .map(|b| b.value(&mut keep))
            .transpose()?;
        let preds = predicates(&self.filters)?;
        let opt = ffi::AuraReadOptions {
            columns: if self.cols.is_some() {
                ptrs.as_ptr()
            } else {
                ptr::null()
            },
            ncolumns: ptrs.len() as u32,
            start: lo.as_ref().map_or(ptr::null(), |v| v as *const _),
            end: hi.as_ref().map_or(ptr::null(), |v| v as *const _),
            where_: preds.preds.as_ptr(),
            nwhere: preds.preds.len() as u32,
            view,
            depth,
            out_flags: flags,
            nthreads: self.threads.min(64) as i32,
            verify_crc: self.verify_crc as u8,
            allocator: ptr::null(),
            // an empty list is still a list: a pointer that is not null
            rows: self.rows.as_ref().map_or(ptr::null(), |r| {
                if r.is_empty() {
                    ptr::NonNull::dangling().as_ptr()
                } else {
                    r.as_ptr()
                }
            }),
            nrows: self.rows.as_ref().map_or(0, |r| r.len() as u64),
        };
        let mut r = ptr::null_mut();
        check_last(unsafe { ffi::aura_read(f.ptr, &opt, &mut r) })?;
        Ok(CoreResult(r))
    }

    fn open_file(&self) -> Result<Option<File>> {
        match self.file {
            Some(_) => Ok(None),
            None => Ok(Some(File::open(self.path.as_ref().unwrap())?)),
        }
    }

    /// Rebuild the top-`k` order book after every message (`k = 1` gives best bid and offer). `k` must be
    /// in `1..=`[`MAX_DEPTH`] and the file must be an order book ([`Schema::is_order_book`]); a
    /// [`range`](ReadBuilder::range) selects the messages.
    pub fn depth(self, k: usize) -> Result<DepthBook> {
        let owned = self.open_file()?;
        let f = owned.as_ref().or(self.file).unwrap();
        if !(1..=MAX_DEPTH).contains(&k) {
            return Err(Error::custom(format!(
                "depth must be between 1 and {MAX_DEPTH}, got {k}"
            )));
        }
        let r = self.run(
            f,
            ffi::AURA_VIEW_DEPTH,
            k as u32,
            ffi::AURA_OUT_WIDE | ffi::AURA_OUT_NULL_BYTES | ffi::AURA_OUT_BOOL_BYTES,
        )?;
        let rows = unsafe { ffi::aura_result_rows(r.0) } as usize;
        let ncols = unsafe { ffi::aura_result_ncolumns(r.0) };
        let mut ts = vec![0i64; rows];
        /* the time column comes first when there is one; the levels are lists */
        let first = if ncols > 0 && result_column(r.0, 0)?.list_size == 0 {
            let o = result_column(r.0, 0)?;
            ts = if o.values_type == ffi::AURA_T_FLOAT64 {
                /* a float time column: the stored form the view always gave (raw bits) */
                items::<f64>(o.values, rows)
                    .iter()
                    .map(|x| x.to_bits() as i64)
                    .collect()
            } else {
                items::<i64>(o.values, rows).to_vec()
            };
            1
        } else {
            0
        };
        let list = |j: u32| -> Result<Vec<f64>> {
            let o = result_column(r.0, first + j)?;
            Ok(items::<f64>(o.values, rows * k).to_vec())
        };
        let book_unknown = if ncols > first + 4 {
            let o = result_column(r.0, first + 4)?;
            items::<u8>(o.values, rows)
                .iter()
                .map(|&b| b != 0)
                .collect()
        } else {
            Vec::new()
        };
        Ok(DepthBook {
            rows,
            depth: k,
            ts,
            bid_px: list(0)?,
            bid_qty: list(1)?,
            ask_px: list(2)?,
            ask_qty: list(3)?,
            book_unknown,
        })
    }

    /// Run the read and return the selected rows and columns.
    pub fn finish(self) -> Result<Batch> {
        let owned = self.open_file()?;
        let f = owned.as_ref().or(self.file).unwrap();
        let schema = f.schema();
        let ng = schema.num_groups();
        let view = if ng > 0 {
            ffi::AURA_VIEW_LEVELS
        } else {
            ffi::AURA_VIEW_TABLE
        };
        let flags = ffi::AURA_OUT_WIDE
            | ffi::AURA_OUT_BOOL_BYTES
            | ffi::AURA_OUT_NULL_BYTES
            | ffi::AURA_OUT_TEXT_DICT
            | if self.as_float {
                ffi::AURA_OUT_DEC_F64
            } else {
                0
            };
        let r = self.run(f, view, 0, flags)?;
        let rows = unsafe { ffi::aura_result_rows(r.0) } as usize;
        let mut columns = Vec::new();
        let mut child_rows = 0usize;
        for k in 0..unsafe { ffi::aura_result_ncolumns(r.0) } {
            let o = result_column(r.0, k)?;
            let i = o.column as usize;
            let sl = &schema.raw.columns[i];
            let name = unsafe { CStr::from_ptr(o.name) }
                .to_string_lossy()
                .into_owned();
            let axis = if sl.axis == 0 {
                Axis::Parent
            } else {
                Axis::Child
            };
            if sl.axis != 0 {
                child_rows = o.length as usize;
            }
            let scale = column_scale(sl);
            let (col, nulls) =
                column_of(o, (sl.column_flags & ffi::AURA_COL_NULLABLE) != 0, scale)?;
            columns.push((name, axis, col, nulls));
        }
        let mut groups = Vec::new();
        for g in 0..ng {
            let counts = items::<i64>(
                unsafe { ffi::aura_result_level_counts(r.0, g as u32) } as *const c_void,
                rows,
            )
            .to_vec();
            if columns.iter().all(|c| c.1 != Axis::Child) {
                child_rows += counts.iter().map(|&c| c as usize).sum::<usize>();
            }
            let gname = unsafe {
                CStr::from_ptr(schema.raw.group_names[g].as_ptr())
                    .to_string_lossy()
                    .into_owned()
            };
            groups.push((gname, schema.raw.group_dirs[g], counts));
        }
        Ok(Batch::from_parts(rows, child_rows, groups, columns))
    }
}
