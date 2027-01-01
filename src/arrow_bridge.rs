//! Arrow schema inference and streaming [`RecordBatch`] scanning over Aura files.
//!
//! Enabled via the `arrow` Cargo feature (also implied by `parquet`). Used directly by Rust
//! callers and by the DataFusion `TableProvider` in `integrations/datafusion/`.

use std::ffi::{CStr, CString};
use std::os::raw::{c_char, c_void};
use std::panic::{RefUnwindSafe, UnwindSafe};
use std::path::PathBuf;
use std::ptr::{self, NonNull};
use std::sync::Arc;

use arrow_array::{
    ArrayRef, BinaryArray, BooleanArray, Date32Array, Date64Array, Decimal128Array,
    DurationMicrosecondArray, DurationMillisecondArray, DurationNanosecondArray,
    DurationSecondArray, FixedSizeBinaryArray, FixedSizeListArray, Float16Array, Float32Array,
    Float64Array, Int16Array, Int32Array, Int64Array, Int8Array, LargeBinaryArray,
    LargeStringArray, NullArray, RecordBatch, StringArray, Time32MillisecondArray,
    Time32SecondArray, Time64MicrosecondArray, Time64NanosecondArray, TimestampMicrosecondArray,
    TimestampMillisecondArray, TimestampNanosecondArray, TimestampSecondArray, UInt16Array,
    UInt32Array, UInt64Array, UInt8Array,
};
use arrow_buffer::alloc::Allocation;
use arrow_buffer::{
    ArrowNativeType, BooleanBuffer, Buffer, NullBuffer, OffsetBuffer, ScalarBuffer,
};
use arrow_schema::{DataType, Field, Schema, SchemaRef, TimeUnit};

use crate::error::{check_last, Error, Result};
use crate::ffi;
use crate::read::{predicates, File, FilterValue, TimeBound, MAX_DEPTH};

/// Convert an Aura logical type descriptor into an Arrow [`DataType`].
pub fn aura_logical_to_arrow(l: &ffi::AuraLogical) -> Result<DataType> {
    let unit = match l.unit {
        0 => TimeUnit::Second,
        1 => TimeUnit::Millisecond,
        2 => TimeUnit::Microsecond,
        _ => TimeUnit::Nanosecond,
    };
    Ok(match l.type_ {
        ffi::AURA_T_NULL => DataType::Null,
        ffi::AURA_T_BOOL => DataType::Boolean,
        ffi::AURA_T_INT8 => DataType::Int8,
        ffi::AURA_T_INT16 => DataType::Int16,
        ffi::AURA_T_INT32 => DataType::Int32,
        ffi::AURA_T_INT64 => DataType::Int64,
        ffi::AURA_T_UINT8 => DataType::UInt8,
        ffi::AURA_T_UINT16 => DataType::UInt16,
        ffi::AURA_T_UINT32 => DataType::UInt32,
        ffi::AURA_T_UINT64 => DataType::UInt64,
        ffi::AURA_T_FLOAT16 => DataType::Float16,
        ffi::AURA_T_FLOAT32 => DataType::Float32,
        ffi::AURA_T_FLOAT64 => DataType::Float64,
        ffi::AURA_T_DATE32 => DataType::Date32,
        ffi::AURA_T_DATE64 => DataType::Date64,
        ffi::AURA_T_TIME32 => DataType::Time32(unit),
        ffi::AURA_T_TIME64 => DataType::Time64(unit),
        ffi::AURA_T_TIMESTAMP => {
            let tz_bytes: Vec<u8> =
                l.tz.iter()
                    .take_while(|&&c| c != 0)
                    .map(|&c| c as u8)
                    .collect();
            let tz = if tz_bytes.is_empty() {
                None
            } else {
                Some(Arc::from(String::from_utf8_lossy(&tz_bytes).as_ref()))
            };
            DataType::Timestamp(unit, tz)
        }
        ffi::AURA_T_DURATION => DataType::Duration(unit),
        ffi::AURA_T_DECIMAL => DataType::Decimal128(l.dec_precision, l.dec_scale as i8),
        ffi::AURA_T_STRING => DataType::Utf8,
        ffi::AURA_T_BINARY => DataType::Binary,
        ffi::AURA_T_FIXED_BINARY => DataType::FixedSizeBinary(l.fixed_width as i32),
        ffi::AURA_T_UUID => DataType::FixedSizeBinary(16),
        _ => DataType::Binary,
    })
}

/// Infer the Arrow [`SchemaRef`] of an open Aura [`File`] without decoding any data blocks.
///
/// When `depth` is `Some(k)` (`1..=64`), returns the top-`k` order-book snapshot schema
/// (the time column if present, plus fixed-size list columns `bid_px`, `bid_qty`, `ask_px`, `ask_qty`).
pub fn file_arrow_schema(file: &File, depth: Option<usize>) -> Result<SchemaRef> {
    let sc = unsafe { ffi::aura_file_schema(file.raw_ptr()) };
    if sc.is_null() {
        return Err(Error::custom("aura_file_schema returned null"));
    }
    let sc_ref = unsafe { &*sc };

    if let Some(k) = depth {
        if k == 0 || k > MAX_DEPTH {
            return Err(Error::custom(format!(
                "depth must be between 1 and {MAX_DEPTH}, got {k}"
            )));
        }
        if sc_ref.num_groups == 0 {
            return Err(Error::custom(
                "depth= requires an Aura order-book file (written with Schema::book / write_book)",
            ));
        }
        let mut fields = Vec::with_capacity(5);
        if sc_ref.ts_column >= 0 && (sc_ref.ts_column as usize) < sc_ref.num_columns as usize {
            let tc = &sc_ref.columns[sc_ref.ts_column as usize];
            let tname = unsafe { CStr::from_ptr(tc.name.as_ptr()) }
                .to_string_lossy()
                .into_owned();
            let tdt = aura_logical_to_arrow(&tc.logical)?;
            fields.push(Field::new(
                tname,
                tdt,
                (tc.column_flags & ffi::AURA_COL_NULLABLE) != 0,
            ));
        }
        let item = Arc::new(Field::new("item", DataType::Float64, false));
        let list_dt = DataType::FixedSizeList(item, k as i32);
        for name in ["bid_px", "bid_qty", "ask_px", "ask_qty"] {
            fields.push(Field::new(name, list_dt.clone(), false));
        }
        /* a book with gaps (Format 1.1): whether each message's book is unknown */
        let gaps = sc_ref
            .columns
            .iter()
            .take(sc_ref.num_columns as usize)
            .any(|c| c.role & ffi::AURA_ROLE_MASK == ffi::AURA_ROLE_UNKNOWN);
        if gaps {
            fields.push(Field::new("book_unknown", DataType::Boolean, false));
        }
        return Ok(Arc::new(Schema::new(fields)));
    }

    let ncols = sc_ref.num_columns as usize;
    let nderived = sc_ref.num_derived as usize;
    /* a book whose messages without levels are rows of the table: those rows are null in its level columns and
    its side (Format 1.1) */
    let empty_rows = (sc_ref.book_flags & ffi::AURA_BOOK_EMPTY_ROWS) != 0;
    let mut entries: Vec<(u32, Field)> = Vec::with_capacity(ncols + nderived);
    for c in sc_ref.columns.iter().take(ncols) {
        if (c.role & ffi::AURA_ROLE_HIDDEN) != 0 {
            continue;
        }
        let name = unsafe { CStr::from_ptr(c.name.as_ptr()) }
            .to_string_lossy()
            .into_owned();
        let dt = aura_logical_to_arrow(&c.logical)?;
        let nullable =
            (c.column_flags & ffi::AURA_COL_NULLABLE) != 0 || (empty_rows && c.axis == 1);
        entries.push((c.position, Field::new(name, dt, nullable)));
    }
    for i in 0..nderived {
        let d_ptr = unsafe { ffi::aura_file_derived(file.raw_ptr(), i as u32) };
        if d_ptr.is_null() {
            continue;
        }
        let d = unsafe { &*d_ptr };
        let name = unsafe { CStr::from_ptr(d.name.as_ptr()) }
            .to_string_lossy()
            .into_owned();
        let (dt, nullable) = if (d.role & ffi::AURA_ROLE_MASK) == ffi::AURA_ROLE_SIDE {
            (aura_logical_to_arrow(&d.logical)?, empty_rows)
        } else {
            let src = &sc_ref.columns[d.column as usize];
            (aura_logical_to_arrow(&src.logical)?, d.missing == 1)
        };
        entries.push((d.position, Field::new(name, dt, nullable)));
    }
    entries.sort_by_key(|(pos, _)| *pos);
    let fields: Vec<Field> = entries.into_iter().map(|(_, f)| f).collect();
    Ok(Arc::new(Schema::new(fields)))
}

/// Name of the file's designated time column (the column `start`/`end` range pushdown applies to).
pub fn file_time_column(file: &File) -> Option<String> {
    let sc = unsafe { ffi::aura_file_schema(file.raw_ptr()) };
    if sc.is_null() {
        return None;
    }
    let sc_ref = unsafe { &*sc };
    if sc_ref.ts_column < 0 || (sc_ref.ts_column as usize) >= sc_ref.num_columns as usize {
        return None;
    }
    let tc = &sc_ref.columns[sc_ref.ts_column as usize];
    Some(
        unsafe { CStr::from_ptr(tc.name.as_ptr()) }
            .to_string_lossy()
            .into_owned(),
    )
}

fn col_name(col: &ffi::AuraArrayOut) -> std::borrow::Cow<'_, str> {
    if col.name.is_null() {
        return "?".into();
    }
    unsafe { CStr::from_ptr(col.name) }.to_string_lossy()
}

/// Owned C-core `AuraResult` kept alive as the backing [`Allocation`] of zero-copy Arrow buffers.
///
/// For streaming scans (`aura_scan_take`), each `OwnedAuraResult` holds one decoded block
/// (at most `block_rows` rows of only the scan's requested columns, packed in a 64-byte-aligned
/// C slab owned independently of `AuraFile`), matching standard Arrow `RecordBatch` buffer sharing.
/// Every `Buffer` derived from this result holds an `Arc<OwnedAuraResult>`, and `aura_result_free`
/// runs once the last derived `Buffer` is dropped.
pub(crate) struct OwnedAuraResult {
    ptr: *mut ffi::AuraResult,
}

// SAFETY: After `aura_read` / `aura_scan_take` returns an `AuraResult`, its buffers are immutable,
// independent of `AuraFile`, and freed solely by `aura_result_free` when the last `Arc` drops.
unsafe impl Send for OwnedAuraResult {}
unsafe impl Sync for OwnedAuraResult {}
impl UnwindSafe for OwnedAuraResult {}
impl RefUnwindSafe for OwnedAuraResult {}

impl OwnedAuraResult {
    pub(crate) fn new(ptr: *mut ffi::AuraResult) -> Arc<Self> {
        Arc::new(Self { ptr })
    }

    pub(crate) fn as_ptr(&self) -> *const ffi::AuraResult {
        self.ptr as *const ffi::AuraResult
    }
}

impl Drop for OwnedAuraResult {
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            unsafe { ffi::aura_result_free(self.ptr) };
        }
    }
}

#[inline]
fn checked_byte_len(len: usize, elem_size: usize) -> Result<usize> {
    let bytes = len
        .checked_mul(elem_size)
        .ok_or_else(|| Error::custom("AuraArrayOut buffer byte length overflow"))?;
    if bytes > isize::MAX as usize {
        return Err(Error::custom(format!(
            "AuraArrayOut buffer byte length {bytes} exceeds isize::MAX"
        )));
    }
    Ok(bytes)
}

fn byte_buffer(ptr: *const u8, len: usize, owner: Option<&Arc<OwnedAuraResult>>) -> Result<Buffer> {
    if len == 0 {
        return Ok(Buffer::from(&[][..]));
    }
    if len > isize::MAX as usize {
        return Err(Error::custom(format!(
            "AuraArrayOut byte buffer length {len} exceeds isize::MAX"
        )));
    }
    if ptr.is_null() {
        return Err(Error::custom(format!(
            "AuraArrayOut has null buffer pointer for non-empty length {len}"
        )));
    }
    if let Some(o) = owner {
        let owner_arc: Arc<dyn Allocation> = o.clone();
        // SAFETY: `ptr` is non-null, `len <= isize::MAX`, and `ptr` points to `len` immutable
        // bytes owned by `o` (`AuraResult`) that stay valid until `o` is dropped (`csrc/aura.h:1295`).
        Ok(unsafe {
            Buffer::from_custom_allocation(NonNull::new_unchecked(ptr as *mut u8), len, owner_arc)
        })
    } else {
        let bytes = unsafe { std::slice::from_raw_parts(ptr, len) };
        Ok(Buffer::from_slice_ref(bytes))
    }
}

#[inline]
unsafe fn read_unaligned_elem<T: Copy>(ptr: *const c_void, i: usize) -> T {
    unsafe { ptr::read_unaligned((ptr as *const u8).add(i * std::mem::size_of::<T>()) as *const T) }
}

fn scalar_buffer<T: ArrowNativeType>(
    ptr: *const c_void,
    len: usize,
    owner: Option<&Arc<OwnedAuraResult>>,
) -> Result<ScalarBuffer<T>> {
    if len == 0 {
        return Ok(ScalarBuffer::from(Vec::<T>::new()));
    }
    let byte_len = checked_byte_len(len, std::mem::size_of::<T>())?;
    if ptr.is_null() {
        return Err(Error::custom(format!(
            "AuraArrayOut has null buffer pointer for non-empty length {len}"
        )));
    }
    if let Some(o) = owner {
        if (ptr as usize) % std::mem::align_of::<T>() == 0 {
            let buf = byte_buffer(ptr as *const u8, byte_len, Some(o))?;
            return Ok(ScalarBuffer::new(buf, 0, len));
        }
    }
    // Copy raw bytes into a fresh 64-byte-aligned Arrow Buffer so unaligned caller pointers
    // never form an unaligned `&[T]` slice reference.
    let raw = unsafe { std::slice::from_raw_parts(ptr as *const u8, byte_len) };
    let buf = Buffer::from_slice_ref(raw);
    Ok(ScalarBuffer::new(buf, 0, len))
}

fn checked_offset_buffer<O: ArrowNativeType + Ord + Default>(
    offs: ScalarBuffer<O>,
    col: &ffi::AuraArrayOut,
) -> Result<OffsetBuffer<O>> {
    if offs.is_empty() {
        return Err(Error::custom(format!(
            "column '{}': empty offsets buffer",
            col_name(col)
        )));
    }
    if offs[0] < O::default() {
        return Err(Error::custom(format!(
            "column '{}': negative starting offset",
            col_name(col)
        )));
    }
    if !offs.windows(2).all(|w| w[0] <= w[1]) {
        return Err(Error::custom(format!(
            "column '{}': offsets must be monotonically non-decreasing",
            col_name(col)
        )));
    }
    // SAFETY: verified non-empty, non-negative start, and monotonically non-decreasing above.
    Ok(unsafe { OffsetBuffer::new_unchecked(offs) })
}

/// The offsets of a text column of `n` rows for an Arrow type with 32-bit offsets, refused when its bytes do not fit.
fn offsets32(
    col: &ffi::AuraArrayOut,
    n: usize,
    n_plus_1: usize,
    owner: Option<&Arc<OwnedAuraResult>>,
) -> Result<ScalarBuffer<i32>> {
    if col.offsets.is_null() {
        if n == 0 {
            return Ok(ScalarBuffer::from(vec![0i32; 1]));
        }
        return Err(Error::custom(format!(
            "column '{}': null offsets pointer for {n} rows",
            col_name(col)
        )));
    }
    match col.offsets_width {
        4 => scalar_buffer::<i32>(col.offsets, n_plus_1, owner),
        8 => {
            checked_byte_len(n_plus_1, std::mem::size_of::<i64>())?;
            let end = unsafe { read_unaligned_elem::<i64>(col.offsets, n) };
            if end < 0 {
                return Err(Error::custom(format!(
                    "column '{}': negative 64-bit offset {end}",
                    col_name(col)
                )));
            }
            if end > i64::from(i32::MAX) {
                return Err(Error::custom(format!(
                    "column '{}': {end} bytes in one read do not fit a string or binary array with 32-bit offsets \
                     (at most {}); read fewer rows at once, or use the large type",
                    col_name(col),
                    i32::MAX
                )));
            }
            let mut out = Vec::with_capacity(n_plus_1);
            for i in 0..n_plus_1 {
                let v = unsafe { read_unaligned_elem::<i64>(col.offsets, i) };
                let v32 = i32::try_from(v).map_err(|_| {
                    Error::custom(format!(
                        "column '{}': offset {v} at index {i} does not fit a 32-bit offset",
                        col_name(col)
                    ))
                })?;
                if v32 < 0 {
                    return Err(Error::custom(format!(
                        "column '{}': negative offset {v} at index {i}",
                        col_name(col)
                    )));
                }
                out.push(v32);
            }
            Ok(ScalarBuffer::from(out))
        }
        w => Err(Error::custom(format!(
            "column '{}': invalid offsets_width {w} (expected 4 or 8)",
            col_name(col)
        ))),
    }
}

/// The offsets of a text/binary column of `n` rows for an Arrow type with 64-bit offsets.
fn offsets64(
    col: &ffi::AuraArrayOut,
    n: usize,
    n_plus_1: usize,
    owner: Option<&Arc<OwnedAuraResult>>,
) -> Result<ScalarBuffer<i64>> {
    if col.offsets.is_null() {
        if n == 0 {
            return Ok(ScalarBuffer::from(vec![0i64; 1]));
        }
        return Err(Error::custom(format!(
            "column '{}': null offsets pointer for {n} rows",
            col_name(col)
        )));
    }
    match col.offsets_width {
        8 => scalar_buffer::<i64>(col.offsets, n_plus_1, owner),
        4 => {
            checked_byte_len(n_plus_1, std::mem::size_of::<i64>())?;
            let mut out = Vec::with_capacity(n_plus_1);
            for i in 0..n_plus_1 {
                let v = unsafe { read_unaligned_elem::<i32>(col.offsets, i) };
                if v < 0 {
                    return Err(Error::custom(format!(
                        "column '{}': negative offset {v} at index {i}",
                        col_name(col)
                    )));
                }
                out.push(i64::from(v));
            }
            Ok(ScalarBuffer::from(out))
        }
        w => Err(Error::custom(format!(
            "column '{}': invalid offsets_width {w} (expected 4 or 8)",
            col_name(col)
        ))),
    }
}

/// Convert one Aura C output column (`AuraArrayOut`) into an Arrow [`ArrayRef`], copying its buffers.
pub fn aura_col_to_arrow(col: &ffi::AuraArrayOut, dt: &DataType) -> Result<ArrayRef> {
    aura_col_to_arrow_inner(col, dt, None)
}

/// Convert one Aura C output column into an Arrow [`ArrayRef`] backed zero-copy by `owner`.
///
/// UTF-8 validation on `Utf8`/`LargeUtf8` remains enforced via `StringArray::try_new` /
/// `LargeStringArray::try_new` because the C reader does not validate string bytes on decode.
pub(crate) fn aura_col_to_arrow_owned(
    col: &ffi::AuraArrayOut,
    dt: &DataType,
    owner: &Arc<OwnedAuraResult>,
) -> Result<ArrayRef> {
    aura_col_to_arrow_inner(col, dt, Some(owner))
}

fn aura_col_to_arrow_inner(
    col: &ffi::AuraArrayOut,
    dt: &DataType,
    owner: Option<&Arc<OwnedAuraResult>>,
) -> Result<ArrayRef> {
    let n = usize::try_from(col.length).map_err(|_| {
        Error::custom(format!(
            "column '{}': negative length {}",
            col_name(col),
            col.length
        ))
    })?;
    if n > isize::MAX as usize {
        return Err(Error::custom(format!(
            "column '{}': length {n} exceeds isize::MAX",
            col_name(col)
        )));
    }
    let n_plus_1 = n.checked_add(1).ok_or_else(|| {
        Error::custom(format!("column '{}': length {n} overflows", col_name(col)))
    })?;
    let nulls = if col.validity.is_null() || col.null_count == 0 {
        None
    } else {
        let nb = n.div_ceil(8);
        Some(NullBuffer::new(BooleanBuffer::new(
            byte_buffer(col.validity, nb, owner)?,
            0,
            n,
        )))
    };

    if col.list_size > 0 {
        let list_i32 = i32::try_from(col.list_size).map_err(|_| {
            Error::custom(format!(
                "column '{}': list_size {} exceeds i32::MAX",
                col_name(col),
                col.list_size
            ))
        })?;
        let k = col.list_size as usize;
        let total = n.checked_mul(k).ok_or_else(|| {
            Error::custom(format!(
                "column '{}': fixed_size_list element count overflow ({n} * {k})",
                col_name(col)
            ))
        })?;
        let child: ArrayRef = if col.values_type == ffi::AURA_T_FLOAT64 {
            Arc::new(Float64Array::new(
                scalar_buffer::<f64>(col.values, total, owner)?,
                None,
            ))
        } else {
            Arc::new(Int64Array::new(
                scalar_buffer::<i64>(col.values, total, owner)?,
                None,
            ))
        };
        let field = Arc::new(Field::new("item", child.data_type().clone(), false));
        return Ok(Arc::new(
            FixedSizeListArray::try_new(field, list_i32, child, nulls)
                .map_err(|e| Error::custom(format!("fixed_size_list build failed: {e}")))?,
        ));
    }

    macro_rules! prim_arr {
        ($arr_ty:ty, $prim:ty) => {{
            Arc::new(<$arr_ty>::new(
                scalar_buffer::<$prim>(col.values, n, owner)?,
                nulls,
            )) as ArrayRef
        }};
    }

    Ok(match dt {
        DataType::Null => Arc::new(NullArray::new(n)),
        DataType::Boolean => {
            let nb = n.div_ceil(8);
            Arc::new(BooleanArray::new(
                BooleanBuffer::new(byte_buffer(col.values as *const u8, nb, owner)?, 0, n),
                nulls,
            ))
        }
        DataType::Int8 => prim_arr!(Int8Array, i8),
        DataType::Int16 => prim_arr!(Int16Array, i16),
        DataType::Int32 => prim_arr!(Int32Array, i32),
        DataType::Int64 => prim_arr!(Int64Array, i64),
        DataType::UInt8 => prim_arr!(UInt8Array, u8),
        DataType::UInt16 => prim_arr!(UInt16Array, u16),
        DataType::UInt32 => prim_arr!(UInt32Array, u32),
        DataType::UInt64 => prim_arr!(UInt64Array, u64),
        DataType::Float16 => prim_arr!(Float16Array, half::f16),
        DataType::Float32 => prim_arr!(Float32Array, f32),
        DataType::Float64 => prim_arr!(Float64Array, f64),
        DataType::Date32 => prim_arr!(Date32Array, i32),
        DataType::Date64 => prim_arr!(Date64Array, i64),
        DataType::Time32(TimeUnit::Second) => prim_arr!(Time32SecondArray, i32),
        DataType::Time32(TimeUnit::Millisecond) => prim_arr!(Time32MillisecondArray, i32),
        DataType::Time64(TimeUnit::Microsecond) => prim_arr!(Time64MicrosecondArray, i64),
        DataType::Time64(TimeUnit::Nanosecond) => prim_arr!(Time64NanosecondArray, i64),
        DataType::Timestamp(u, tz) => {
            let sb = scalar_buffer::<i64>(col.values, n, owner)?;
            match u {
                TimeUnit::Second => {
                    Arc::new(TimestampSecondArray::new(sb, nulls).with_timezone_opt(tz.clone()))
                }
                TimeUnit::Millisecond => Arc::new(
                    TimestampMillisecondArray::new(sb, nulls).with_timezone_opt(tz.clone()),
                ),
                TimeUnit::Microsecond => Arc::new(
                    TimestampMicrosecondArray::new(sb, nulls).with_timezone_opt(tz.clone()),
                ),
                TimeUnit::Nanosecond => {
                    Arc::new(TimestampNanosecondArray::new(sb, nulls).with_timezone_opt(tz.clone()))
                }
            }
        }
        DataType::Duration(u) => match u {
            TimeUnit::Second => prim_arr!(DurationSecondArray, i64),
            TimeUnit::Millisecond => prim_arr!(DurationMillisecondArray, i64),
            TimeUnit::Microsecond => prim_arr!(DurationMicrosecondArray, i64),
            TimeUnit::Nanosecond => prim_arr!(DurationNanosecondArray, i64),
        },
        DataType::Decimal128(p, s) => {
            macro_rules! widen {
                ($prim:ty) => {{
                    checked_byte_len(n, std::mem::size_of::<i128>())?;
                    if col.values.is_null() {
                        return Err(Error::custom(format!(
                            "column '{}': null values pointer for {n} Decimal128 rows",
                            col_name(col)
                        )));
                    }
                    let mut out = Vec::with_capacity(n);
                    for i in 0..n {
                        out.push(i128::from(unsafe {
                            read_unaligned_elem::<$prim>(col.values, i)
                        }));
                    }
                    ScalarBuffer::from(out)
                }};
            }
            // a decimal comes in the width it was written with
            let vals: ScalarBuffer<i128> = match col.value_bytes {
                _ if n == 0 => ScalarBuffer::from(Vec::new()),
                4 => widen!(i32),
                8 => widen!(i64),
                16 => scalar_buffer::<i128>(col.values, n, owner)?,
                w => {
                    return Err(Error::custom(format!(
                        "column '{}': a decimal of {w} bytes does not fit Decimal128",
                        col_name(col)
                    )))
                }
            };
            Arc::new(
                Decimal128Array::new(vals, nulls)
                    .with_precision_and_scale(*p, *s)
                    .map_err(|e| Error::custom(format!("decimal128 build failed: {e}")))?,
            )
        }
        DataType::FixedSizeBinary(w) => {
            let width = usize::try_from(*w).map_err(|_| {
                Error::custom(format!(
                    "column '{}': negative FixedSizeBinary width {}",
                    col_name(col),
                    *w
                ))
            })?;
            let blen = checked_byte_len(n, width)?;
            let vals = byte_buffer(col.values as *const u8, blen, owner)?;
            Arc::new(
                FixedSizeBinaryArray::try_new(*w, vals, nulls)
                    .map_err(|e| Error::custom(format!("fixed_size_binary build failed: {e}")))?,
            )
        }
        DataType::Utf8 => {
            let offs = checked_offset_buffer(offsets32(col, n, n_plus_1, owner)?, col)?;
            let blen = usize::try_from(*offs.last().unwrap_or(&0))
                .map_err(|_| Error::custom("negative utf8 offset"))?;
            let vals = byte_buffer(col.values as *const u8, blen, owner)?;
            Arc::new(
                StringArray::try_new(offs, vals, nulls)
                    .map_err(|e| Error::custom(format!("utf8 build failed: {e}")))?,
            )
        }
        DataType::LargeUtf8 => {
            let offs = checked_offset_buffer(offsets64(col, n, n_plus_1, owner)?, col)?;
            let blen = usize::try_from(*offs.last().unwrap_or(&0))
                .map_err(|_| Error::custom("negative large_utf8 offset"))?;
            let vals = byte_buffer(col.values as *const u8, blen, owner)?;
            Arc::new(
                LargeStringArray::try_new(offs, vals, nulls)
                    .map_err(|e| Error::custom(format!("large_utf8 build failed: {e}")))?,
            )
        }
        DataType::Binary => {
            let offs = checked_offset_buffer(offsets32(col, n, n_plus_1, owner)?, col)?;
            let blen = usize::try_from(*offs.last().unwrap_or(&0))
                .map_err(|_| Error::custom("negative binary offset"))?;
            let vals = byte_buffer(col.values as *const u8, blen, owner)?;
            Arc::new(
                BinaryArray::try_new(offs, vals, nulls)
                    .map_err(|e| Error::custom(format!("binary build failed: {e}")))?,
            )
        }
        DataType::LargeBinary => {
            let offs = checked_offset_buffer(offsets64(col, n, n_plus_1, owner)?, col)?;
            let blen = usize::try_from(*offs.last().unwrap_or(&0))
                .map_err(|_| Error::custom("negative large_binary offset"))?;
            let vals = byte_buffer(col.values as *const u8, blen, owner)?;
            Arc::new(
                LargeBinaryArray::try_new(offs, vals, nulls)
                    .map_err(|e| Error::custom(format!("large_binary build failed: {e}")))?,
            )
        }
        other => {
            return Err(Error::custom(format!(
                "unsupported Arrow DataType {other:?}"
            )))
        }
    })
}

/// Pushdown and execution options for [`AuraArrowScanner`].
#[derive(Debug, Clone, Default)]
pub struct ArrowScanOptions {
    /// Column indices into the table schema to project (`None` = all columns).
    pub projection: Option<Vec<usize>>,
    /// Inclusive lower bound on the file's time column.
    pub start: Option<TimeBound>,
    /// Inclusive upper bound on the file's time column.
    pub end: Option<TimeBound>,
    /// Row equality / IN filters (`(column_name, allowed_values)`), ANDed across entries.
    pub filters: Vec<(String, Vec<FilterValue>)>,
    /// Maximum number of rows to emit across all files (stops decoding remaining blocks early).
    pub limit: Option<usize>,
    /// Optional order-book depth (`1..=64`) to materialize top-K book snapshots.
    pub depth: Option<usize>,
    /// Verify block CRC-32 checksums on read (default `true`).
    pub verify_crc: bool,
    /// Decoder threads (`0` = automatic; `1` = single-threaded streaming).
    pub threads: i32,
}

impl ArrowScanOptions {
    /// Default options with CRC verification enabled and single-threaded block scanning.
    pub fn new() -> Self {
        Self {
            projection: None,
            start: None,
            end: None,
            filters: Vec::new(),
            limit: None,
            depth: None,
            verify_crc: true,
            threads: 1,
        }
    }
}

/// Result of converting an owned `AuraResult` into a zero-copy [`RecordBatch`].
fn result_to_record_batch(
    owner: Arc<OwnedAuraResult>,
    target_schema: &SchemaRef,
) -> Result<RecordBatch> {
    let res = owner.as_ptr();
    let ncols = unsafe { ffi::aura_result_ncolumns(res) } as usize;

    if target_schema.fields().is_empty() {
        let mut nrows = 0usize;
        for i in 0..ncols {
            let out = unsafe { ffi::aura_result_column(res, i as u32) };
            if !out.is_null() {
                nrows = unsafe { (*out).length as usize };
                break;
            }
        }
        return RecordBatch::try_new_with_options(
            target_schema.clone(),
            Vec::new(),
            &arrow_array::RecordBatchOptions::new().with_row_count(Some(nrows)),
        )
        .map_err(|e| Error::custom(format!("empty-projection RecordBatch failed: {e}")));
    }

    let fields = target_schema.fields();
    let mut arrays = Vec::with_capacity(fields.len());
    // Fast path: C core returns columns in the exact requested order; compare CStr bytes directly
    // with zero String/HashMap allocations. Fall back to a borrowed &[u8] lookup if reordered.
    let mut fallback: Option<std::collections::HashMap<&[u8], *const ffi::AuraArrayOut>> = None;
    for (idx, field) in fields.iter().enumerate() {
        let want = field.name().as_bytes();
        let col_ptr = if idx < ncols {
            let p = unsafe { ffi::aura_result_column(res, idx as u32) };
            if !p.is_null()
                && !unsafe { (*p).name.is_null() }
                && unsafe { CStr::from_ptr((*p).name) }.to_bytes() == want
            {
                Some(p)
            } else {
                None
            }
        } else {
            None
        };
        let col_ptr = match col_ptr {
            Some(p) => p,
            None => {
                let map = fallback.get_or_insert_with(|| {
                    let mut m = std::collections::HashMap::with_capacity(ncols);
                    for i in 0..ncols {
                        let out = unsafe { ffi::aura_result_column(res, i as u32) };
                        if !out.is_null() && !unsafe { (*out).name.is_null() } {
                            let bytes = unsafe { CStr::from_ptr((*out).name) }.to_bytes();
                            m.insert(bytes, out);
                        }
                    }
                    m
                });
                *map.get(want).ok_or_else(|| {
                    Error::custom(format!(
                        "column '{}' missing from Aura result",
                        field.name()
                    ))
                })?
            }
        };
        let col = unsafe { &*col_ptr };
        arrays.push(aura_col_to_arrow_owned(col, field.data_type(), &owner)?);
    }
    RecordBatch::try_new(target_schema.clone(), arrays)
        .map_err(|e| Error::custom(format!("RecordBatch build failed: {e}")))
}

struct ActiveScan {
    _file: File,
    scan: *mut ffi::AuraScan,
}

impl Drop for ActiveScan {
    fn drop(&mut self) {
        if !self.scan.is_null() {
            unsafe { ffi::aura_scan_close(self.scan) };
        }
    }
}

// ActiveScan owns the File and AuraScan exclusively and is only polled sequentially.
unsafe impl Send for ActiveScan {}

/// Streaming block-by-block Arrow [`RecordBatch`] iterator over one or more Aura files.
///
/// Supports projection pushdown, block-level time-range pushdown (`start`/`end`), row equality
/// pushdown (`filters`), early `limit` termination (skipping remaining blocks and files), and
/// top-K L2 order-book snapshots (`depth`).
pub struct AuraArrowScanner {
    paths: Vec<PathBuf>,
    file_idx: usize,
    full_schema: SchemaRef,
    projected_schema: SchemaRef,
    opts: ArrowScanOptions,
    rows_emitted: usize,
    active: Option<ActiveScan>,
    blocks_decoded: usize,
}

impl AuraArrowScanner {
    /// Open a streaming Arrow scanner across `paths` with the given schema and pushdown options.
    pub fn try_new(
        paths: Vec<PathBuf>,
        full_schema: SchemaRef,
        opts: ArrowScanOptions,
    ) -> Result<Self> {
        let projected_schema = match &opts.projection {
            Some(indices) => Arc::new(
                full_schema
                    .project(indices)
                    .map_err(|e| Error::custom(format!("invalid projection: {e}")))?,
            ),
            None => full_schema.clone(),
        };
        Ok(Self {
            paths,
            file_idx: 0,
            full_schema,
            projected_schema,
            opts,
            rows_emitted: 0,
            active: None,
            blocks_decoded: 0,
        })
    }

    /// The output Arrow schema after applying projection.
    pub fn schema(&self) -> SchemaRef {
        self.projected_schema.clone()
    }

    /// Number of Aura blocks decoded so far (useful for verifying pushdown and early limit stop).
    pub fn blocks_decoded(&self) -> usize {
        self.blocks_decoded
    }

    fn read_whole_file_as_batch(&mut self, path: &PathBuf) -> Result<Option<RecordBatch>> {
        let file = File::open(path)?;
        let mut keep_cstr: Vec<CString> = Vec::new();
        let mut col_ptrs: Vec<*const c_char> = Vec::new();

        let is_depth = self.opts.depth.is_some();
        if !is_depth {
            if self.projected_schema.fields().is_empty() {
                if let Some(first) = self.full_schema.fields().first() {
                    let c = CString::new(first.name().as_str())
                        .map_err(|_| Error::custom("column name contains NUL"))?;
                    col_ptrs.push(c.as_ptr());
                    keep_cstr.push(c);
                }
            } else {
                for f in self.projected_schema.fields() {
                    let c = CString::new(f.name().as_str())
                        .map_err(|_| Error::custom("column name contains NUL"))?;
                    col_ptrs.push(c.as_ptr());
                    keep_cstr.push(c);
                }
            }
        }

        let start_val = self
            .opts
            .start
            .as_ref()
            .map(|b| b.value(&mut keep_cstr))
            .transpose()?;
        let end_val = self
            .opts
            .end
            .as_ref()
            .map(|b| b.value(&mut keep_cstr))
            .transpose()?;
        let preds = if !is_depth && !self.opts.filters.is_empty() {
            Some(predicates(&self.opts.filters)?)
        } else {
            None
        };

        let ro = ffi::AuraReadOptions {
            columns: if col_ptrs.is_empty() {
                ptr::null()
            } else {
                col_ptrs.as_ptr()
            },
            ncolumns: col_ptrs.len() as u32,
            start: start_val.as_ref().map_or(ptr::null(), |v| v as *const _),
            end: end_val.as_ref().map_or(ptr::null(), |v| v as *const _),
            view: if is_depth {
                ffi::AURA_VIEW_DEPTH
            } else {
                ffi::AURA_VIEW_TABLE
            },
            depth: self.opts.depth.unwrap_or(0) as u32,
            out_flags: 0,
            nthreads: self.opts.threads,
            verify_crc: u8::from(self.opts.verify_crc),
            allocator: ptr::null(),
            where_: preds.as_ref().map_or(ptr::null(), |p| p.preds.as_ptr()),
            nwhere: preds.as_ref().map_or(0, |p| p.preds.len() as u32),
            rows: ptr::null(),
            nrows: 0,
        };

        let mut res = ptr::null_mut();
        check_last(unsafe { ffi::aura_read(file.raw_ptr(), &ro, &mut res) })?;
        self.blocks_decoded += file.num_blocks();
        let batch = result_to_record_batch(OwnedAuraResult::new(res), &self.projected_schema)?;
        if batch.num_rows() == 0 {
            return Ok(None);
        }
        Ok(Some(batch))
    }

    fn open_streaming_scan(&self, path: &PathBuf) -> Result<Option<ActiveScan>> {
        let file = File::open(path)?;
        let sc = unsafe { ffi::aura_file_schema(file.raw_ptr()) };
        if sc.is_null() {
            return Err(Error::custom("aura_file_schema returned null"));
        }
        // Flat order books (num_groups > 0 with non-wide layout) need aura_read(AURA_VIEW_TABLE).
        let sc_ref = unsafe { &*sc };
        let first_derived_is_side = if sc_ref.num_derived > 0 {
            let d0 = unsafe { ffi::aura_file_derived(file.raw_ptr(), 0) };
            !d0.is_null() && unsafe { (*d0).role & ffi::AURA_ROLE_MASK } == ffi::AURA_ROLE_SIDE
        } else {
            true
        };
        let is_flat_book = sc_ref.num_groups > 0 && first_derived_is_side;
        if is_flat_book {
            return Ok(None);
        }

        let mut keep_cstr: Vec<CString> = Vec::new();
        let mut col_ptrs: Vec<*const c_char> = Vec::new();
        if self.projected_schema.fields().is_empty() {
            if let Some(first) = self.full_schema.fields().first() {
                let c = CString::new(first.name().as_str())
                    .map_err(|_| Error::custom("column name contains NUL"))?;
                col_ptrs.push(c.as_ptr());
                keep_cstr.push(c);
            }
        } else {
            for f in self.projected_schema.fields() {
                let c = CString::new(f.name().as_str())
                    .map_err(|_| Error::custom("column name contains NUL"))?;
                col_ptrs.push(c.as_ptr());
                keep_cstr.push(c);
            }
        }

        let start_val = self
            .opts
            .start
            .as_ref()
            .map(|b| b.value(&mut keep_cstr))
            .transpose()?;
        let end_val = self
            .opts
            .end
            .as_ref()
            .map(|b| b.value(&mut keep_cstr))
            .transpose()?;
        let preds = if !self.opts.filters.is_empty() {
            Some(predicates(&self.opts.filters)?)
        } else {
            None
        };

        let ro = ffi::AuraReadOptions {
            columns: if col_ptrs.is_empty() {
                ptr::null()
            } else {
                col_ptrs.as_ptr()
            },
            ncolumns: col_ptrs.len() as u32,
            start: start_val.as_ref().map_or(ptr::null(), |v| v as *const _),
            end: end_val.as_ref().map_or(ptr::null(), |v| v as *const _),
            view: ffi::AURA_VIEW_TABLE,
            depth: 0,
            out_flags: 0,
            nthreads: self.opts.threads,
            verify_crc: u8::from(self.opts.verify_crc),
            allocator: ptr::null(),
            where_: preds.as_ref().map_or(ptr::null(), |p| p.preds.as_ptr()),
            nwhere: preds.as_ref().map_or(0, |p| p.preds.len() as u32),
            rows: ptr::null(),
            nrows: 0,
        };

        let mut scan_ptr = ptr::null_mut();
        check_last(unsafe { ffi::aura_scan_open(&mut scan_ptr, file.raw_ptr(), &ro) })?;
        Ok(Some(ActiveScan {
            _file: file,
            scan: scan_ptr,
        }))
    }

    fn apply_limit(&mut self, batch: RecordBatch) -> RecordBatch {
        if let Some(lim) = self.opts.limit {
            let rem = lim.saturating_sub(self.rows_emitted);
            if batch.num_rows() > rem {
                self.rows_emitted += rem;
                return batch.slice(0, rem);
            }
        }
        self.rows_emitted += batch.num_rows();
        batch
    }
}

impl Iterator for AuraArrowScanner {
    type Item = Result<RecordBatch>;

    fn next(&mut self) -> Option<Self::Item> {
        loop {
            if let Some(lim) = self.opts.limit {
                if self.rows_emitted >= lim {
                    self.active = None;
                    return None;
                }
            }

            if let Some(active) = &mut self.active {
                let mut res: *mut ffi::AuraResult = ptr::null_mut();
                let mut blk = 0i64;
                let rc = unsafe { ffi::aura_scan_take(active.scan, &mut res, &mut blk) };
                if rc < 0 {
                    self.active = None;
                    return Some(Err(check_last(rc).unwrap_err()));
                }
                if rc == 0 {
                    self.active = None;
                    continue;
                }
                self.blocks_decoded += 1;
                let batch =
                    match result_to_record_batch(OwnedAuraResult::new(res), &self.projected_schema)
                    {
                        Ok(b) => b,
                        Err(e) => return Some(Err(e)),
                    };
                if batch.num_rows() == 0 {
                    continue;
                }
                return Some(Ok(self.apply_limit(batch)));
            }

            if self.file_idx >= self.paths.len() {
                return None;
            }
            let path = self.paths[self.file_idx].clone();
            self.file_idx += 1;

            if self.opts.depth.is_some() {
                match self.read_whole_file_as_batch(&path) {
                    Ok(Some(b)) => return Some(Ok(self.apply_limit(b))),
                    Ok(None) => continue,
                    Err(e) => return Some(Err(e)),
                }
            }

            match self.open_streaming_scan(&path) {
                Ok(Some(scan)) => {
                    self.active = Some(scan);
                }
                Ok(None) => match self.read_whole_file_as_batch(&path) {
                    Ok(Some(b)) => return Some(Ok(self.apply_limit(b))),
                    Ok(None) => continue,
                    Err(e) => return Some(Err(e)),
                },
                Err(e) => return Some(Err(e)),
            }
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn text_col(offsets: &[i64], bytes: &[u8]) -> ffi::AuraArrayOut {
        ffi::AuraArrayOut {
            name: c"note".as_ptr(),
            column: 0,
            type_: ffi::AuraLogical::of(ffi::AURA_T_STRING),
            values_type: ffi::AURA_T_STRING,
            offsets_width: 8,
            dict_offsets_width: 0,
            list_size: 0,
            value_bytes: 0,
            length: offsets.len() as i64 - 1,
            null_count: 0,
            values: bytes.as_ptr() as *const _,
            offsets: offsets.as_ptr() as *const _,
            validity: ptr::null(),
            dict_offsets: ptr::null(),
            dict_bytes: ptr::null(),
            dict_len: 0,
        }
    }

    /// 64-bit offsets past 2^31 - 1 were cut to 32 bits: here 2^32 + 3 read as 3, a wrong value without an error
    #[test]
    fn text_beyond_32_bit_offsets_is_refused() {
        let col = text_col(&[0, (1 << 32) + 3], b"abc");
        for dt in [DataType::Utf8, DataType::Binary] {
            let e = aura_col_to_arrow(&col, &dt).unwrap_err().to_string();
            assert!(e.contains("'note'") && e.contains("4294967299"), "{e}");
        }
        let col = text_col(&[0, 1, 3], b"abc");
        let a = aura_col_to_arrow(&col, &DataType::Utf8).unwrap();
        let want: ArrayRef = Arc::new(StringArray::from(vec!["a", "bc"]));
        assert_eq!(&a, &want);
    }

    /// A decimal column of 8 bytes a value was read as 16 bytes a value, past the end of its buffer
    #[test]
    fn narrow_decimals_are_widened() {
        let ticks = vec![1234i64, -5, 0];
        let batch = crate::Batch::new(vec![(
            "px".to_string(),
            crate::Column::Fixed64 {
                values: ticks.clone(),
                scale: 2,
            },
        )])
        .unwrap();
        let dir = std::env::temp_dir().join(format!("aura_dec_{}", std::process::id()));
        crate::write(&dir, &batch).unwrap();
        let schema = file_arrow_schema(&File::open(&dir).unwrap(), None).unwrap();
        let got: Vec<RecordBatch> =
            AuraArrowScanner::try_new(vec![dir.clone()], schema, ArrowScanOptions::new())
                .unwrap()
                .collect::<Result<_>>()
                .unwrap();
        std::fs::remove_file(&dir).unwrap();
        let a = got[0].column(0).as_any().downcast_ref::<Decimal128Array>();
        let want: Vec<i128> = ticks.iter().map(|&v| i128::from(v)).collect();
        assert_eq!(a.unwrap().values().to_vec(), want);
    }
}
