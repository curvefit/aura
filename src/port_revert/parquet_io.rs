//! Tier 3b Parquet / tparquet lossless port + schema/metadata-preserving revert with `ACAN1`
//! canonical content hash verification (enabled via `--features parquet`).

use std::ffi::CString;
use std::io::Cursor;
use std::os::raw::{c_char, c_void};
use std::ptr;
use std::sync::Arc;

use arrow_array::{
    Array, ArrayRef, BinaryArray, BooleanArray, Date32Array, Date64Array, Decimal128Array,
    DurationMicrosecondArray, DurationMillisecondArray, DurationNanosecondArray,
    DurationSecondArray, FixedSizeBinaryArray, Float16Array, Float32Array, Float64Array,
    Int16Array, Int32Array, Int64Array, Int8Array, LargeBinaryArray, LargeStringArray, NullArray,
    RecordBatch, StringArray, Time32MillisecondArray, Time32SecondArray, Time64MicrosecondArray,
    Time64NanosecondArray, TimestampMicrosecondArray, TimestampMillisecondArray,
    TimestampNanosecondArray, TimestampSecondArray, UInt16Array, UInt32Array, UInt64Array,
    UInt8Array,
};
use arrow_buffer::{Buffer, NullBuffer, OffsetBuffer, ScalarBuffer};
use arrow_ipc::reader::StreamReader;
use arrow_ipc::writer::StreamWriter;
use arrow_schema::{DataType, Field, Schema, TimeUnit};
use parquet::arrow::arrow_reader::ParquetRecordBatchReaderBuilder;
use parquet::arrow::ArrowWriter;

use crate::error::{check_last, Error, Result};
use crate::ffi;
use crate::read::File;

use super::{
    hex_sha256, read_bytes, read_u64_le, sha256_bytes, write_bytes, OuterKind, PortOptions,
    RevertEnvelope, RevertReport, Sha256, SourceKind, REVERT_ATTACHMENT_NAME,
};

fn unit_str(u: &TimeUnit) -> &'static str {
    match u {
        TimeUnit::Second => "s",
        TimeUnit::Millisecond => "ms",
        TimeUnit::Microsecond => "us",
        TimeUnit::Nanosecond => "ns",
    }
}

fn canonical_type_str(dt: &DataType) -> String {
    match dt {
        DataType::Null => "null".into(),
        DataType::Boolean => "bool".into(),
        DataType::Int8 => "int8".into(),
        DataType::Int16 => "int16".into(),
        DataType::Int32 => "int32".into(),
        DataType::Int64 => "int64".into(),
        DataType::UInt8 => "uint8".into(),
        DataType::UInt16 => "uint16".into(),
        DataType::UInt32 => "uint32".into(),
        DataType::UInt64 => "uint64".into(),
        DataType::Float16 => "halffloat".into(),
        DataType::Float32 => "float".into(),
        DataType::Float64 => "double".into(),
        DataType::Utf8 => "utf8".into(),
        DataType::LargeUtf8 => "large_utf8".into(),
        DataType::Binary => "binary".into(),
        DataType::LargeBinary => "large_binary".into(),
        DataType::FixedSizeBinary(w) => format!("fixed_size_binary[{w}]"),
        DataType::Date32 => "date32".into(),
        DataType::Date64 => "date64".into(),
        DataType::Time32(u) => format!("time32[{}]", unit_str(u)),
        DataType::Time64(u) => format!("time64[{}]", unit_str(u)),
        DataType::Timestamp(u, Some(tz)) => format!("timestamp[{}, tz={tz}]", unit_str(u)),
        DataType::Timestamp(u, None) => format!("timestamp[{}]", unit_str(u)),
        DataType::Duration(u) => format!("duration[{}]", unit_str(u)),
        DataType::Decimal128(p, s) => format!("decimal128({p}, {s})"),
        DataType::Decimal256(p, s) => format!("decimal256({p}, {s})"),
        other => format!("{other:?}"),
    }
}

fn hash_kv_meta(h: &mut Sha256, meta: &std::collections::HashMap<String, String>) {
    let mut pairs: Vec<(&[u8], &[u8])> = meta
        .iter()
        .map(|(k, v)| (k.as_bytes(), v.as_bytes()))
        .collect();
    pairs.sort_unstable();
    h.update(&(pairs.len() as u32).to_le_bytes());
    for (k, v) in pairs {
        h.update(&(k.len() as u32).to_le_bytes());
        h.update(k);
        h.update(&(v.len() as u32).to_le_bytes());
        h.update(v);
    }
}

/// Compute the `ACAN1` canonical content SHA-256 hash over an Arrow schema and record batches.
pub(crate) fn canonical_hash(schema: &Schema, batches: &[RecordBatch]) -> Result<[u8; 32]> {
    let nrows: u64 = batches.iter().map(|b| b.num_rows() as u64).sum();
    let ncols = schema.fields().len();
    let mut h = Sha256::new();
    h.update(b"ACAN1");
    h.update(&(ncols as u32).to_le_bytes());
    h.update(&nrows.to_le_bytes());
    hash_kv_meta(&mut h, schema.metadata());

    for (ci, field) in schema.fields().iter().enumerate() {
        let nb = field.name().as_bytes();
        h.update(&(nb.len() as u32).to_le_bytes());
        h.update(nb);
        let ts = canonical_type_str(field.data_type());
        h.update(&(ts.len() as u32).to_le_bytes());
        h.update(ts.as_bytes());
        h.update(&[u8::from(field.is_nullable())]);
        hash_kv_meta(&mut h, field.metadata());

        // Pack validity bitmap across all batches (LSB-first, trailing bits masked to 0).
        let nbytes = (nrows as usize).div_ceil(8);
        let mut bitmap = vec![0u8; nbytes];
        let mut bit_idx = 0usize;
        for b in batches {
            let col = b.column(ci);
            for r in 0..col.len() {
                if !col.is_null(r) {
                    bitmap[bit_idx >> 3] |= 1u8 << (bit_idx & 7);
                }
                bit_idx += 1;
            }
        }
        h.update(&bitmap);

        // Hash non-null values in canonical little-endian representation.
        for b in batches {
            let col = b.column(ci);
            hash_array_values(&mut h, col.as_ref())?;
        }
    }
    Ok(h.finalize())
}

fn hash_array_values(h: &mut Sha256, arr: &dyn Array) -> Result<()> {
    macro_rules! hash_prim {
        ($ty:ty) => {{
            let a = arr.as_any().downcast_ref::<$ty>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    h.update(&a.value(i).to_le_bytes());
                }
            }
        }};
    }
    match arr.data_type() {
        DataType::Null => {}
        DataType::Boolean => {
            let a = arr.as_any().downcast_ref::<BooleanArray>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    h.update(&[u8::from(a.value(i))]);
                }
            }
        }
        DataType::Int8 => hash_prim!(Int8Array),
        DataType::Int16 => hash_prim!(Int16Array),
        DataType::Int32 => hash_prim!(Int32Array),
        DataType::Int64 => hash_prim!(Int64Array),
        DataType::UInt8 => hash_prim!(UInt8Array),
        DataType::UInt16 => hash_prim!(UInt16Array),
        DataType::UInt32 => hash_prim!(UInt32Array),
        DataType::UInt64 => hash_prim!(UInt64Array),
        DataType::Float16 => hash_prim!(Float16Array),
        DataType::Float32 => {
            let a = arr.as_any().downcast_ref::<Float32Array>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    h.update(&a.value(i).to_bits().to_le_bytes());
                }
            }
        }
        DataType::Float64 => {
            let a = arr.as_any().downcast_ref::<Float64Array>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    h.update(&a.value(i).to_bits().to_le_bytes());
                }
            }
        }
        DataType::Date32 => hash_prim!(Date32Array),
        DataType::Date64 => hash_prim!(Date64Array),
        DataType::Time32(TimeUnit::Second) => hash_prim!(Time32SecondArray),
        DataType::Time32(TimeUnit::Millisecond) => hash_prim!(Time32MillisecondArray),
        DataType::Time64(TimeUnit::Microsecond) => hash_prim!(Time64MicrosecondArray),
        DataType::Time64(TimeUnit::Nanosecond) => hash_prim!(Time64NanosecondArray),
        DataType::Timestamp(TimeUnit::Second, _) => hash_prim!(TimestampSecondArray),
        DataType::Timestamp(TimeUnit::Millisecond, _) => hash_prim!(TimestampMillisecondArray),
        DataType::Timestamp(TimeUnit::Microsecond, _) => hash_prim!(TimestampMicrosecondArray),
        DataType::Timestamp(TimeUnit::Nanosecond, _) => hash_prim!(TimestampNanosecondArray),
        DataType::Duration(TimeUnit::Second) => hash_prim!(DurationSecondArray),
        DataType::Duration(TimeUnit::Millisecond) => hash_prim!(DurationMillisecondArray),
        DataType::Duration(TimeUnit::Microsecond) => hash_prim!(DurationMicrosecondArray),
        DataType::Duration(TimeUnit::Nanosecond) => hash_prim!(DurationNanosecondArray),
        DataType::Decimal128(_, _) => hash_prim!(Decimal128Array),
        DataType::FixedSizeBinary(_) => {
            let a = arr.as_any().downcast_ref::<FixedSizeBinaryArray>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    h.update(a.value(i));
                }
            }
        }
        DataType::Utf8 => {
            let a = arr.as_any().downcast_ref::<StringArray>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    let b = a.value(i).as_bytes();
                    h.update(&(b.len() as u64).to_le_bytes());
                    h.update(b);
                }
            }
        }
        DataType::LargeUtf8 => {
            let a = arr.as_any().downcast_ref::<LargeStringArray>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    let b = a.value(i).as_bytes();
                    h.update(&(b.len() as u64).to_le_bytes());
                    h.update(b);
                }
            }
        }
        DataType::Binary => {
            let a = arr.as_any().downcast_ref::<BinaryArray>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    let b = a.value(i);
                    h.update(&(b.len() as u64).to_le_bytes());
                    h.update(b);
                }
            }
        }
        DataType::LargeBinary => {
            let a = arr.as_any().downcast_ref::<LargeBinaryArray>().unwrap();
            for i in 0..a.len() {
                if !a.is_null(i) {
                    let b = a.value(i);
                    h.update(&(b.len() as u64).to_le_bytes());
                    h.update(b);
                }
            }
        }
        dt => {
            return Err(Error::custom(format!(
                "unsupported Arrow type {dt:?} for ACAN1 canonical hash"
            )))
        }
    }
    Ok(())
}

fn dt_to_aura_logical(dt: &DataType) -> Result<ffi::AuraLogical> {
    let unit_code = |u: &TimeUnit| match u {
        TimeUnit::Second => 0u8,
        TimeUnit::Millisecond => 1u8,
        TimeUnit::Microsecond => 2u8,
        TimeUnit::Nanosecond => 3u8,
    };
    Ok(match dt {
        DataType::Null => ffi::AuraLogical::of(ffi::AURA_T_NULL),
        DataType::Boolean => ffi::AuraLogical::of(ffi::AURA_T_BOOL),
        DataType::Int8 => ffi::AuraLogical::of(ffi::AURA_T_INT8),
        DataType::Int16 => ffi::AuraLogical::of(ffi::AURA_T_INT16),
        DataType::Int32 => ffi::AuraLogical::of(ffi::AURA_T_INT32),
        DataType::Int64 => ffi::AuraLogical::of(ffi::AURA_T_INT64),
        DataType::UInt8 => ffi::AuraLogical::of(ffi::AURA_T_UINT8),
        DataType::UInt16 => ffi::AuraLogical::of(ffi::AURA_T_UINT16),
        DataType::UInt32 => ffi::AuraLogical::of(ffi::AURA_T_UINT32),
        DataType::UInt64 => ffi::AuraLogical::of(ffi::AURA_T_UINT64),
        DataType::Float16 => ffi::AuraLogical::of(ffi::AURA_T_FLOAT16),
        DataType::Float32 => ffi::AuraLogical::of(ffi::AURA_T_FLOAT32),
        DataType::Float64 => ffi::AuraLogical::of(ffi::AURA_T_FLOAT64),
        DataType::Date32 => ffi::AuraLogical::of(ffi::AURA_T_DATE32),
        DataType::Date64 => ffi::AuraLogical::of(ffi::AURA_T_DATE64),
        DataType::Time32(u) => {
            let mut l = ffi::AuraLogical::of(ffi::AURA_T_TIME32);
            l.unit = unit_code(u);
            l
        }
        DataType::Time64(u) => {
            let mut l = ffi::AuraLogical::of(ffi::AURA_T_TIME64);
            l.unit = unit_code(u);
            l
        }
        DataType::Timestamp(u, tz) => {
            let mut l = ffi::AuraLogical::of(ffi::AURA_T_TIMESTAMP);
            l.unit = unit_code(u);
            if let Some(t) = tz {
                let b = t.as_bytes();
                for (k, &ch) in b.iter().take(ffi::AURA_MAX_TZ).enumerate() {
                    l.tz[k] = ch as c_char;
                }
            }
            l
        }
        DataType::Duration(u) => {
            let mut l = ffi::AuraLogical::of(ffi::AURA_T_DURATION);
            l.unit = unit_code(u);
            l
        }
        DataType::Decimal128(p, s) if *s >= 0 => {
            let mut l = ffi::AuraLogical::of(ffi::AURA_T_DECIMAL);
            l.dec_width = 16;
            l.dec_precision = *p;
            l.dec_scale = *s as u8;
            l
        }
        DataType::FixedSizeBinary(w) => {
            let mut l = ffi::AuraLogical::of(ffi::AURA_T_FIXED_BINARY);
            l.fixed_width = *w as u32;
            l
        }
        DataType::Utf8 => ffi::AuraLogical::of(ffi::AURA_T_STRING),
        DataType::LargeUtf8 => {
            let mut l = ffi::AuraLogical::of(ffi::AURA_T_STRING);
            l.hold = ffi::AURA_HOLD_LARGE;
            l
        }
        DataType::Binary => ffi::AuraLogical::of(ffi::AURA_T_BINARY),
        DataType::LargeBinary => {
            let mut l = ffi::AuraLogical::of(ffi::AURA_T_BINARY);
            l.hold = ffi::AURA_HOLD_LARGE;
            l
        }
        other => {
            return Err(Error::custom(format!(
                "unsupported Parquet/Arrow type {other:?} in Rust parquet port"
            )))
        }
    })
}

fn serialize_arrow_schema_ipc(schema: &Schema) -> Result<Vec<u8>> {
    let mut buf = Vec::new();
    let mut sw = StreamWriter::try_new(&mut buf, schema)
        .map_err(|e| Error::custom(format!("Arrow IPC schema encode failed: {e}")))?;
    sw.finish()
        .map_err(|e| Error::custom(format!("Arrow IPC schema finish failed: {e}")))?;
    Ok(buf)
}

fn deserialize_arrow_schema_ipc(bytes: &[u8]) -> Result<Arc<Schema>> {
    let sr = StreamReader::try_new(Cursor::new(bytes), None)
        .map_err(|e| Error::custom(format!("Arrow IPC schema decode failed: {e}")))?;
    Ok(sr.schema())
}

pub(crate) fn port_parquet(
    payload: &[u8],
    name_hint: Option<&str>,
    opts: &PortOptions,
) -> Result<(Vec<u8>, [u8; 32])> {
    let orig_sha = sha256_bytes(payload);
    let orig_fmt = if name_hint
        .map(|n| n.to_ascii_lowercase().ends_with(".tparquet"))
        .unwrap_or(false)
    {
        "tparquet"
    } else {
        "parquet"
    };
    let builder = ParquetRecordBatchReaderBuilder::try_new(bytes::Bytes::copy_from_slice(payload))
        .map_err(|e| Error::custom(format!("failed to read Parquet file: {e}")))?;
    let schema = builder.schema().clone();
    let reader = builder
        .build()
        .map_err(|e| Error::custom(format!("failed to build Parquet reader: {e}")))?;
    let mut batches = Vec::new();
    for b in reader {
        batches.push(b.map_err(|e| Error::custom(format!("failed to read Parquet batch: {e}")))?);
    }

    let acan_sha = canonical_hash(&schema, &batches)?;
    let schema_ipc = serialize_arrow_schema_ipc(&schema)?;

    let cnames: Vec<CString> = schema
        .fields()
        .iter()
        .map(|f| CString::new(f.name().chars().take(63).collect::<String>()).unwrap())
        .collect();
    let specs: Vec<ffi::AuraColumnSpec> = schema
        .fields()
        .iter()
        .zip(&cnames)
        .map(|(f, cn)| {
            Ok(ffi::AuraColumnSpec {
                name: cn.as_ptr(),
                type_: dt_to_aura_logical(f.data_type())?,
            })
        })
        .collect::<Result<_>>()?;

    let wopt = ffi::AuraWriteOptions {
        flags: 0,
        block_rows: opts.write.block_size.unwrap_or(0),
        profile: opts
            .write
            .profile
            .map(|p| p as u8)
            .unwrap_or(ffi::AURA_PROFILE_DEFAULT),
        meta: ptr::null(),
        nmeta: 0,
        relations: ptr::null(),
        nrelations: 0,
        description: ptr::null(),
        plan: ptr::null(),
        plan_len: 0,
    };
    let mut wptr = ptr::null_mut();
    check_last(unsafe {
        ffi::aura_writer_open(
            &mut wptr,
            ptr::null(),
            specs.as_ptr(),
            specs.len() as u32,
            &wopt,
        )
    })?;
    struct WGuard(*mut ffi::AuraWriter);
    impl Drop for WGuard {
        fn drop(&mut self) {
            unsafe { ffi::aura_writer_close(self.0) };
        }
    }
    let _g = WGuard(wptr);

    let set_m = |k: &str, v: &[u8]| -> Result<()> {
        let ck = CString::new(k).unwrap();
        check_last(unsafe {
            ffi::aura_writer_set_meta(wptr, ck.as_ptr(), v.as_ptr(), v.len() as u32)
        })
    };
    set_m("source.kind", orig_fmt.as_bytes())?;
    set_m("source.canonical_sha256", hex_sha256(&acan_sha).as_bytes())?;
    set_m("source.orig_sha256", hex_sha256(&orig_sha).as_bytes())?;

    for batch in &batches {
        let nrows = batch.num_rows();
        if nrows == 0 {
            continue;
        }
        let mut arrays = Vec::with_capacity(schema.fields().len());
        for ci in 0..schema.fields().len() {
            let col = batch.column(ci);
            let data = col.to_data();
            let validity = data
                .nulls()
                .map(|n| n.buffer().as_ptr())
                .unwrap_or(ptr::null());
            let mut arr = ffi::AuraArrayIn {
                values: ptr::null(),
                offsets: ptr::null(),
                validity,
                offset: data.offset() as i64,
                flags: 0,
                dict_offsets: ptr::null(),
                dict_bytes: ptr::null(),
                dict_len: 0,
            };
            match col.data_type() {
                DataType::Null => {}
                DataType::Utf8 | DataType::Binary => {
                    arr.offsets = data.buffers()[0].as_ptr() as *const c_void;
                    arr.values = data.buffers()[1].as_ptr() as *const c_void;
                }
                DataType::LargeUtf8 | DataType::LargeBinary => {
                    arr.flags |= ffi::AURA_IN_OFFSETS64;
                    arr.offsets = data.buffers()[0].as_ptr() as *const c_void;
                    arr.values = data.buffers()[1].as_ptr() as *const c_void;
                }
                _ => {
                    arr.values = data.buffers()[0].as_ptr() as *const c_void;
                }
            }
            arrays.push(arr);
        }
        check_last(unsafe { ffi::aura_writer_write(wptr, arrays.as_ptr(), nrows as i64) })?;
    }

    let mut recipe = Vec::new();
    write_bytes(&mut recipe, orig_fmt.as_bytes());
    recipe.extend_from_slice(&orig_sha);
    recipe.extend_from_slice(&(payload.len() as u64).to_le_bytes());
    write_bytes(&mut recipe, &schema_ipc);

    let env = RevertEnvelope {
        source_kind: SourceKind::Columnar,
        outer_kind: OuterKind::None,
        canonical_only: true,
        payload_sha256: acan_sha,
        payload_bytes: 0,
        outer_sha256: None,
        outer_bytes: None,
        inner_name: None,
        recipe,
        exceptions: Vec::new(),
    };
    let att_bytes = env.encode();
    let cname = CString::new(REVERT_ATTACHMENT_NAME).unwrap();
    check_last(unsafe {
        ffi::aura_writer_add_attachment(
            wptr,
            cname.as_ptr(),
            ffi::AURA_ATTACH_AUTO,
            att_bytes.as_ptr(),
            att_bytes.len() as i64,
        )
    })?;
    check_last(unsafe { ffi::aura_writer_finish(wptr) })?;
    let mut out_len = 0i64;
    let ptr = unsafe { ffi::aura_writer_buf_data(wptr, &mut out_len) };
    let aura_bytes = unsafe { std::slice::from_raw_parts(ptr, out_len as usize) }.to_vec();

    // Verify lossless round-trip ACAN1 hash on write.
    let f = File::from_bytes(aura_bytes.clone())?;
    let (_, rev_rep) = revert_to_parquet(&f, true)?;
    if rev_rep.sha256 != acan_sha {
        return Err(Error::custom(format!(
            "Parquet port write-side canonical hash mismatch: expected {}, got {}",
            hex_sha256(&acan_sha),
            hex_sha256(&rev_rep.sha256)
        )));
    }
    Ok((aura_bytes, acan_sha))
}

fn aura_col_to_arrow(col: &ffi::AuraArrayOut, dt: &DataType) -> Result<ArrayRef> {
    let n = col.length as usize;
    let nulls = if col.validity.is_null() || col.null_count == 0 {
        None
    } else {
        let nb = n.div_ceil(8);
        let bytes = unsafe { std::slice::from_raw_parts(col.validity, nb) };
        Some(NullBuffer::new(arrow_buffer::BooleanBuffer::new(
            Buffer::from_slice_ref(bytes),
            0,
            n,
        )))
    };

    macro_rules! prim_arr {
        ($arr_ty:ty, $prim:ty) => {{
            let slice = unsafe { std::slice::from_raw_parts(col.values as *const $prim, n) };
            Arc::new(<$arr_ty>::new(ScalarBuffer::from(slice.to_vec()), nulls)) as ArrayRef
        }};
    }

    Ok(match dt {
        DataType::Null => Arc::new(NullArray::new(n)),
        DataType::Boolean => {
            let nb = n.div_ceil(8);
            let bytes = unsafe { std::slice::from_raw_parts(col.values as *const u8, nb) };
            Arc::new(BooleanArray::new(
                arrow_buffer::BooleanBuffer::new(Buffer::from_slice_ref(bytes), 0, n),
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
            let slice = unsafe { std::slice::from_raw_parts(col.values as *const i64, n) };
            let sb = ScalarBuffer::from(slice.to_vec());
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
            let slice = unsafe { std::slice::from_raw_parts(col.values as *const i128, n) };
            Arc::new(
                Decimal128Array::new(ScalarBuffer::from(slice.to_vec()), nulls)
                    .with_precision_and_scale(*p, *s)
                    .map_err(|e| Error::custom(format!("decimal128 restore failed: {e}")))?,
            )
        }
        DataType::FixedSizeBinary(w) => {
            let bytes =
                unsafe { std::slice::from_raw_parts(col.values as *const u8, n * (*w as usize)) };
            Arc::new(
                FixedSizeBinaryArray::try_new(*w, Buffer::from_slice_ref(bytes), nulls)
                    .map_err(|e| Error::custom(format!("fixed_size_binary restore failed: {e}")))?,
            )
        }
        DataType::Utf8 => {
            let offs: Vec<i32> = if col.offsets_width == 4 {
                unsafe { std::slice::from_raw_parts(col.offsets as *const i32, n + 1) }.to_vec()
            } else {
                unsafe { std::slice::from_raw_parts(col.offsets as *const i64, n + 1) }
                    .iter()
                    .map(|&v| v as i32)
                    .collect()
            };
            let blen = *offs.last().unwrap_or(&0) as usize;
            let bytes = if blen > 0 {
                unsafe { std::slice::from_raw_parts(col.values as *const u8, blen) }
            } else {
                &[]
            };
            Arc::new(
                StringArray::try_new(
                    OffsetBuffer::new(ScalarBuffer::from(offs)),
                    Buffer::from_slice_ref(bytes),
                    nulls,
                )
                .map_err(|e| Error::custom(format!("utf8 restore failed: {e}")))?,
            )
        }
        DataType::LargeUtf8 => {
            let offs: Vec<i64> = if col.offsets_width == 8 {
                unsafe { std::slice::from_raw_parts(col.offsets as *const i64, n + 1) }.to_vec()
            } else {
                unsafe { std::slice::from_raw_parts(col.offsets as *const i32, n + 1) }
                    .iter()
                    .map(|&v| v as i64)
                    .collect()
            };
            let blen = *offs.last().unwrap_or(&0) as usize;
            let bytes = if blen > 0 {
                unsafe { std::slice::from_raw_parts(col.values as *const u8, blen) }
            } else {
                &[]
            };
            Arc::new(
                LargeStringArray::try_new(
                    OffsetBuffer::new(ScalarBuffer::from(offs)),
                    Buffer::from_slice_ref(bytes),
                    nulls,
                )
                .map_err(|e| Error::custom(format!("large_utf8 restore failed: {e}")))?,
            )
        }
        DataType::Binary => {
            let offs: Vec<i32> = if col.offsets_width == 4 {
                unsafe { std::slice::from_raw_parts(col.offsets as *const i32, n + 1) }.to_vec()
            } else {
                unsafe { std::slice::from_raw_parts(col.offsets as *const i64, n + 1) }
                    .iter()
                    .map(|&v| v as i32)
                    .collect()
            };
            let blen = *offs.last().unwrap_or(&0) as usize;
            let bytes = if blen > 0 {
                unsafe { std::slice::from_raw_parts(col.values as *const u8, blen) }
            } else {
                &[]
            };
            Arc::new(
                BinaryArray::try_new(
                    OffsetBuffer::new(ScalarBuffer::from(offs)),
                    Buffer::from_slice_ref(bytes),
                    nulls,
                )
                .map_err(|e| Error::custom(format!("binary restore failed: {e}")))?,
            )
        }
        DataType::LargeBinary => {
            let offs: Vec<i64> = if col.offsets_width == 8 {
                unsafe { std::slice::from_raw_parts(col.offsets as *const i64, n + 1) }.to_vec()
            } else {
                unsafe { std::slice::from_raw_parts(col.offsets as *const i32, n + 1) }
                    .iter()
                    .map(|&v| v as i64)
                    .collect()
            };
            let blen = *offs.last().unwrap_or(&0) as usize;
            let bytes = if blen > 0 {
                unsafe { std::slice::from_raw_parts(col.values as *const u8, blen) }
            } else {
                &[]
            };
            Arc::new(
                LargeBinaryArray::try_new(
                    OffsetBuffer::new(ScalarBuffer::from(offs)),
                    Buffer::from_slice_ref(bytes),
                    nulls,
                )
                .map_err(|e| Error::custom(format!("large_binary restore failed: {e}")))?,
            )
        }
        other => {
            return Err(Error::custom(format!(
                "unsupported Arrow type {other:?} on revert to Parquet"
            )))
        }
    })
}

fn aura_logical_to_dt(l: &ffi::AuraLogical) -> Result<DataType> {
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
        ffi::AURA_T_FIXED_BINARY => DataType::FixedSizeBinary(l.fixed_width as i32),
        ffi::AURA_T_UUID => DataType::FixedSizeBinary(16),
        ffi::AURA_T_STRING => {
            if l.hold == ffi::AURA_HOLD_LARGE {
                DataType::LargeUtf8
            } else {
                DataType::Utf8
            }
        }
        ffi::AURA_T_BINARY => {
            if l.hold == ffi::AURA_HOLD_LARGE {
                DataType::LargeBinary
            } else {
                DataType::Binary
            }
        }
        t => return Err(Error::custom(format!("unsupported Aura logical type {t}"))),
    })
}

pub(crate) fn revert_to_parquet(file: &File, verify: bool) -> Result<(Vec<u8>, RevertReport)> {
    // Check if source.revert carries a saved Arrow Schema + ACAN1 hash.
    let mut saved_schema: Option<Arc<Schema>> = None;
    let mut saved_acan: Option<[u8; 32]> = None;
    if let Ok(raw_att) = file.read_attachment(REVERT_ATTACHMENT_NAME) {
        if let Ok(env) = RevertEnvelope::decode(&raw_att) {
            if env.source_kind == SourceKind::Columnar {
                let mut pos = 0usize;
                let _orig_fmt = read_bytes(&env.recipe, &mut pos)?;
                if pos + 32 <= env.recipe.len() {
                    pos += 32; // orig_sha256
                    let _orig_bytes = read_u64_le(&env.recipe, &mut pos)?;
                    let schema_ipc = read_bytes(&env.recipe, &mut pos)?;
                    saved_schema = Some(deserialize_arrow_schema_ipc(schema_ipc)?);
                    saved_acan = Some(env.payload_sha256);
                }
            }
        }
    }

    let mut rptr = ptr::null_mut();
    let opt = ffi::AuraReadOptions {
        columns: ptr::null(),
        ncolumns: 0,
        start: ptr::null(),
        end: ptr::null(),
        where_: ptr::null(),
        nwhere: 0,
        view: ffi::AURA_VIEW_TABLE,
        depth: 0,
        out_flags: 0,
        nthreads: 0,
        verify_crc: 1,
        allocator: ptr::null(),
        rows: ptr::null(),
        nrows: 0,
    };
    check_last(unsafe { ffi::aura_read(file.raw_ptr(), &opt, &mut rptr) })?;
    struct RGuard(*mut ffi::AuraResult);
    impl Drop for RGuard {
        fn drop(&mut self) {
            unsafe { ffi::aura_result_free(self.0) };
        }
    }
    let _rg = RGuard(rptr);

    let ncols = unsafe { ffi::aura_result_ncolumns(rptr) } as usize;
    let schema = match saved_schema {
        Some(s) => s,
        None => {
            let mut fields = Vec::with_capacity(ncols);
            for i in 0..ncols {
                let col = unsafe { &*ffi::aura_result_column(rptr, i as u32) };
                let name = unsafe { std::ffi::CStr::from_ptr(col.name) }
                    .to_string_lossy()
                    .into_owned();
                let dt = aura_logical_to_dt(&col.type_)?;
                fields.push(Field::new(name, dt, true));
            }
            Arc::new(Schema::new(fields))
        }
    };

    let mut cols: Vec<ArrayRef> = Vec::with_capacity(ncols);
    for (i, field) in schema.fields().iter().enumerate() {
        let col = unsafe { &*ffi::aura_result_column(rptr, i as u32) };
        cols.push(aura_col_to_arrow(col, field.data_type())?);
    }
    let rb = RecordBatch::try_new(schema.clone(), cols)
        .map_err(|e| Error::custom(format!("failed to construct Arrow RecordBatch: {e}")))?;

    let mut pq_bytes = Vec::new();
    {
        let mut pw = ArrowWriter::try_new(&mut pq_bytes, schema.clone(), None)
            .map_err(|e| Error::custom(format!("failed to create Parquet writer: {e}")))?;
        pw.write(&rb)
            .map_err(|e| Error::custom(format!("failed to write Parquet batch: {e}")))?;
        pw.close()
            .map_err(|e| Error::custom(format!("failed to finalize Parquet file: {e}")))?;
    }

    // Read back the written Parquet bytes and verify ACAN1 canonical content hash!
    let check_builder =
        ParquetRecordBatchReaderBuilder::try_new(bytes::Bytes::copy_from_slice(&pq_bytes))
            .map_err(|e| Error::custom(format!("failed to verify written Parquet: {e}")))?;
    let check_schema = check_builder.schema().clone();
    let check_batches: Vec<RecordBatch> = check_builder
        .build()
        .map_err(|e| Error::custom(format!("failed to verify written Parquet: {e}")))?
        .collect::<std::result::Result<_, _>>()
        .map_err(|e| Error::custom(format!("failed to read back Parquet: {e}")))?;
    let got_acan = canonical_hash(&check_schema, &check_batches)?;

    if verify {
        if let Some(expected) = saved_acan {
            if got_acan != expected {
                return Err(Error::custom(format!(
                    "Parquet revert canonical hash mismatch: expected {}, got {}",
                    hex_sha256(&expected),
                    hex_sha256(&got_acan)
                )));
            }
        }
    }

    let rep = RevertReport {
        source_kind: SourceKind::Columnar,
        outer_kind: OuterKind::None,
        sha256: got_acan,
        bytes_written: pq_bytes.len() as u64,
        outer_sha256: None,
        inner_name: None,
        verified: saved_acan.map(|e| e == got_acan).unwrap_or(true),
    };
    Ok((pq_bytes, rep))
}
