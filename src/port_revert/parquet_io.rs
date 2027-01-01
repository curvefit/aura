//! Tier 3b Parquet / tparquet lossless port + schema/metadata-preserving revert, held to a hash of the table's content
//! (enabled via `--features parquet`).
//!
//! A port reads its source once, front to back, and writes its output once; the check of it reads the output once, a
//! revert and its check likewise ([`super::one_pass`]). Memory is bounded in bytes, whatever the row groups, the blocks
//! and the values are: rows move in batches of about [`BATCH_BYTES`], the core ends a block with its text
//! (`aura_set_text_memory`) and keeps a large dictionary in a file beside the output.
//!
//! Files with a recipe of version 1 are still held to `ACAN1`. That hash wants a column's whole validity bitmap
//! before its values, so the table is read column by column, twice for a column with nulls.
//!
//! Inside, every column has its *wide* type ([`wide_type`]): text with 64-bit offsets, and a dictionary column as
//! its values. The caller's types live in the schema only. List columns are stored as [`super::lists`] says.

use std::borrow::Cow;
use std::collections::{BTreeMap, HashMap, VecDeque};
use std::ffi::CString;
use std::fs;
use std::io::{Read, Write};
use std::os::raw::{c_char, c_void};
use std::path::Path;
use std::ptr;
use std::sync::Arc;

use arrow_array::cast::AsArray;
use arrow_array::{Array, ArrayRef, RecordBatch};
use arrow_buffer::{BooleanBuffer, BooleanBufferBuilder, Buffer, NullBuffer, OffsetBuffer};
use arrow_ipc::writer::StreamWriter;
use arrow_schema::{DataType, Field, Schema, SchemaRef, TimeUnit};
use base64::prelude::{Engine, BASE64_STANDARD};
use bytes::Bytes;
use parquet::arrow::arrow_reader::{
    ArrowReaderMetadata, ArrowReaderOptions, ParquetRecordBatchReaderBuilder,
};
use parquet::arrow::arrow_writer::ArrowWriterOptions;
use parquet::arrow::{
    add_encoded_arrow_schema_to_metadata, parquet_to_arrow_schema, ArrowSchemaConverter,
    ArrowWriter, ProjectionMask, ARROW_SCHEMA_META_KEY, PARQUET_FIELD_ID_META_KEY,
};
use parquet::basic::{
    BrotliLevel, Compression, GzipLevel, LogicalType, Repetition, Type as PhysicalType, ZstdLevel,
};
use parquet::column::page::{Page, PageReader};
use parquet::column::reader::ColumnReader;
use parquet::data_type::Int96;
use parquet::file::metadata::{
    FileMetaData, KeyValue, ParquetMetaData, ParquetMetaDataReader, RowGroupMetaData,
};
use parquet::file::properties::{EnabledStatistics, ReaderProperties, WriterProperties};
use parquet::file::reader::{ChunkReader, RowGroupReader};
use parquet::file::serialized_reader::{SerializedPageReader, SerializedRowGroupReader};
use parquet::format::PageHeader;
use parquet::schema::types::Type as ParquetType;
use parquet::thrift::TSerializable;
use sha2::{Digest, Sha256};
use thrift::protocol::TCompactInputProtocol;

use crate::arrow_bridge::{aura_col_to_arrow_owned, OwnedAuraResult};
use crate::error::{check_last, Error, Result};
use crate::ffi;
use crate::read::File;
use crate::writer::{AttachmentCodec, Writer};

use super::content_hash::ContentHash;
use super::lists::{facts, item_of, Layout, NULL_ITEMS, NULL_LISTS, NULL_STRUCTS};
use super::one_pass::{hashed, same_schema, Compared, FileHash, Front, Spare, Step};
use super::{
    hex_sha256, read_bytes, read_u64_le, read_u8, read_uv, write_bytes, write_uv, LevelColumn,
    OuterKind, RevertEnvelope, RevertOptions, RevertReport, SourceKind, REVERT_ATTACHMENT_NAME,
};

/// About how many bytes of column values a batch holds (a memory bound; at least one row).
const BATCH_BYTES: usize = 32 << 20;
/// Most rows of a batch: a default Aura block.
const BATCH_ROWS: usize = ffi::AURA_DEFAULT_BLOCK as usize;
/// Rows of a column checked through one Parquet file in memory.
const TRIP_ROWS: usize = 1 << 20;
/// A row group being written is closed when its encoded columns hold this much (a memory bound).
const ROW_GROUP_BYTES: usize = 256 << 20;
/// ... or when its values took this much: the library keeps a compressed page in a buffer as large as the page was.
const ROW_GROUP_VALUES: usize = 1 << 30;

pub(super) fn pq<E: std::fmt::Display>(what: &'static str) -> impl Fn(E) -> Error {
    move |e| Error::custom(format!("failed to {what}: {e}"))
}

fn unit_str(u: &TimeUnit) -> &'static str {
    match u {
        TimeUnit::Second => "s",
        TimeUnit::Millisecond => "ms",
        TimeUnit::Microsecond => "us",
        TimeUnit::Nanosecond => "ns",
    }
}

pub(super) fn canonical_type_str(dt: &DataType) -> String {
    let child = |f: &Field| {
        let not_null = if f.is_nullable() { "" } else { " not null" };
        format!(
            "{}: {}{not_null}",
            f.name(),
            canonical_type_str(f.data_type())
        )
    };
    match dt {
        // Arrow reads the values of a dictionary with 32-bit offsets, whatever the embedded schema says
        DataType::Dictionary(_, value) => match value.as_ref() {
            DataType::LargeUtf8 => "utf8".into(),
            DataType::LargeBinary => "binary".into(),
            value => canonical_type_str(value),
        },
        DataType::List(f) => format!("list<{}>", child(f)),
        DataType::LargeList(f) => format!("large_list<{}>", child(f)),
        DataType::Struct(fields) => {
            let fields: Vec<_> = fields.iter().map(|f| child(f)).collect();
            format!("struct<{}>", fields.join(", "))
        }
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

pub(super) fn hash_kv_meta(h: &mut Feed, meta: &HashMap<String, String>) {
    let mut pairs: Vec<(&[u8], &[u8])> = meta
        .iter()
        .map(|(k, v)| (k.as_bytes(), v.as_bytes()))
        .collect();
    pairs.sort_unstable();
    h.push(&(pairs.len() as u32).to_le_bytes());
    for (k, v) in pairs {
        h.push(&(k.len() as u32).to_le_bytes());
        h.push(k);
        h.push(&(v.len() as u32).to_le_bytes());
        h.push(v);
    }
}

/// The metadata of the fields inside a list column's type, depth first.
fn hash_child_meta(h: &mut Feed, dt: &DataType) {
    let mut each = |f: &Field| {
        hash_kv_meta(h, f.metadata());
        hash_child_meta(h, f.data_type());
    };
    match dt {
        DataType::Struct(fields) => fields.iter().for_each(|f| each(f)),
        _ => item_of(dt).into_iter().for_each(|f| each(f)),
    }
}

/// Whether the port takes a column of this type.
fn check_type(dt: &DataType) -> Result<()> {
    let Some(item) = item_of(dt) else {
        return dt_to_aura_logical(dt).map(|_| ());
    };
    match item.data_type() {
        DataType::Struct(fields) => fields
            .iter()
            .try_for_each(|f| dt_to_aura_logical(f.data_type()).map(|_| ())),
        dt => dt_to_aura_logical(dt).map(|_| ()),
    }
    .map_err(|e| Error::custom(format!("in a list: {e}")))
}

/// The name of a source column in the file.
pub(super) fn short_name(name: &str) -> String {
    name.chars().take(63).collect()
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
        // held as a dictionary: the column is its values, the type remembers the dictionary
        DataType::Dictionary(index, value) => {
            let mut l = dt_to_aura_logical(value)?;
            l.hold = ffi::AURA_HOLD_DICT;
            l.dict_index = dt_to_aura_logical(index)?.type_;
            l
        }
        other => {
            return Err(Error::custom(format!(
                "unsupported Parquet/Arrow type {other:?} in Rust parquet port (nested types: a list of values, or of \
                 structs of values)"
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

/// The Arrow schema of an IPC schema message, as an attachment and a Parquet footer hold it. The library's own
/// conversion ends the process on types it does not know, so those are refused before it runs.
fn deserialize_arrow_schema_ipc(bytes: &[u8]) -> Result<SchemaRef> {
    let bad =
        |e: &dyn std::fmt::Display| Error::custom(format!("Arrow IPC schema decode failed: {e}"));
    let message = match bytes {
        [0xff, 0xff, 0xff, 0xff, _, _, _, _, m @ ..] => m, // the format's marker and length
        m => m,
    };
    let message = arrow_ipc::root_as_message(message).map_err(|e| bad(&e))?;
    let fb = message
        .header_as_schema()
        .ok_or_else(|| bad(&"not a schema message"))?;
    for f in fb.fields().iter().flatten() {
        check_ipc_field(f).map_err(|what| {
            Error::custom(format!(
                "column '{}': the Rust Parquet port does not support Arrow type {what}",
                f.name().unwrap_or("")
            ))
        })?;
    }
    std::panic::catch_unwind(|| arrow_ipc::convert::fb_to_schema(fb))
        .map(Arc::new)
        .map_err(|_| bad(&"a field's type is damaged"))
}

fn is_text(dt: &DataType) -> bool {
    use DataType::{Binary, LargeBinary, LargeUtf8, Utf8};
    matches!(dt, Utf8 | LargeUtf8 | Binary | LargeBinary)
}

/// The type of an IPC field, or of one inside it, that the library's conversion does not know or the port does not take.
fn check_ipc_field(f: arrow_ipc::Field) -> std::result::Result<(), String> {
    use arrow_ipc::Type;
    match f.type_type() {
        Type::Decimal => {
            let bits = f.type_as_decimal().map_or(0, |d| d.bitWidth());
            if bits != 128 && bits != 256 {
                return Err(format!("decimal{bits}"));
            }
        }
        Type::Null | Type::Bool | Type::Int | Type::FloatingPoint | Type::FixedSizeBinary => {}
        Type::Binary | Type::LargeBinary | Type::Utf8 | Type::LargeUtf8 => {}
        Type::Date | Type::Time | Type::Timestamp | Type::Duration => {}
        Type::List | Type::LargeList | Type::Struct_ => {
            return f
                .children()
                .into_iter()
                .flatten()
                .try_for_each(check_ipc_field);
        }
        t => {
            let name = t.variant_name().unwrap_or("?");
            return Err(name.trim_end_matches('_').to_string());
        }
    }
    Ok(())
}

/// The type names of Arrow's canonical extension types that pyarrow gives a column of its own type for.
const EXTENSIONS: [&str; 3] = ["arrow.uuid", "arrow.json", "arrow.bool8"];
const EXTENSION_NAME: &str = "ARROW:extension:name";
const EXTENSION_METADATA: &str = "ARROW:extension:metadata";

/// [`own_schema`] for one field, and the fields inside it: `parquet` as the file has it, `f` as the library reads it,
/// `bare` as it reads it without the embedded schema, `origin` as that has it when there is one.
fn own_field(parquet: &ParquetType, f: &Field, bare: &Field, origin: Option<&Field>) -> Field {
    let info = parquet.get_basic_info();
    let physical = parquet.is_primitive().then(|| parquet.get_physical_type());
    // Arrow C++ reads a dictionary from Parquet for text and binary only: the embedded type of any other says
    // nothing to it, not of the values either, and the column is what Parquet alone makes it
    let other = |dt: &DataType| matches!(dt, DataType::Dictionary(_, v) if !is_text(v));
    let (read, origin) = match origin {
        Some(o) if other(o.data_type()) => (bare.data_type(), None),
        _ => (f.data_type(), origin),
    };
    let item = |f: &Arc<Field>| {
        // the repeated group with the item in it, or the item itself, repeated (older writers)
        let itself = info.has_repetition() && info.repetition() == Repetition::REPEATED;
        let repeated = match parquet.get_fields().first() {
            Some(r) if !itself => r,
            _ => parquet,
        };
        let within = !repeated.is_primitive() && repeated.get_fields().len() == 1;
        let within = within.then(|| &*repeated.get_fields()[0]);
        let of = within.filter(|p| p.name() == f.name()).unwrap_or(repeated);
        let bare = item_of(bare.data_type()).unwrap_or(f);
        let origin = origin.and_then(|o| item_of(o.data_type()));
        Arc::new(own_field(of, f, bare, origin.map(|o| &**o)))
    };
    let dt = match (read, origin.map(|o| o.data_type())) {
        // the zone is not in Parquet for INT96; elsewhere Parquet says only that there is one
        (DataType::Timestamp(u, _), _) if physical == Some(PhysicalType::INT96) => {
            DataType::Timestamp(*u, None)
        }
        (DataType::Timestamp(u, Some(_)), Some(DataType::Timestamp(_, Some(tz)))) => {
            DataType::Timestamp(*u, Some(tz.clone()))
        }
        (DataType::Int64, Some(d @ DataType::Duration(_))) => d.clone(),
        // written as days
        (DataType::Date64, _) if physical == Some(PhysicalType::INT32) => DataType::Date32,
        (DataType::List(f), _) if !parquet.is_primitive() => DataType::List(item(f)),
        (DataType::LargeList(f), _) if !parquet.is_primitive() => DataType::LargeList(item(f)),
        (DataType::Struct(fields), origin) if !parquet.is_primitive() => {
            let inside = |dt: Option<&'_ DataType>, name: &str| match dt {
                Some(DataType::Struct(o)) => o.iter().find(|o| o.name() == name).cloned(),
                _ => None,
            };
            let field = |(p, f): (&Arc<ParquetType>, &Arc<Field>)| {
                let bare = inside(Some(bare.data_type()), f.name());
                let origin = inside(origin, f.name());
                own_field(p, f, bare.as_deref().unwrap_or(f), origin.as_deref())
            };
            DataType::Struct(parquet.get_fields().iter().zip(fields).map(field).collect())
        }
        (dt, _) => dt.clone(),
    };
    let mut meta = f.metadata().clone();
    if info.has_id() {
        meta.entry(PARQUET_FIELD_ID_META_KEY.to_string())
            .or_insert_with(|| info.id().to_string());
    }
    let extension = match info.logical_type() {
        Some(LogicalType::Uuid) => Some("arrow.uuid"),
        Some(LogicalType::Json) => Some("arrow.json"),
        _ => None,
    };
    if let (Some(name), None) = (extension, origin) {
        meta.insert(EXTENSION_NAME.into(), name.into());
        meta.insert(EXTENSION_METADATA.into(), String::new());
    }
    f.clone().with_data_type(dt).with_metadata(meta)
}

/// The schema of a Parquet file as Arrow C++ (and so pyarrow, and the Python port) reads it. `read` is the Rust
/// library's reading, which leaves out some of what the embedded schema says and so would change the column's type.
fn own_schema(
    file: &ParquetMetaData,
    read: &Schema,
    embedded: Option<&Schema>,
) -> Result<SchemaRef> {
    let columns = file
        .file_metadata()
        .schema_descr()
        .root_schema()
        .get_fields();
    let bare = parquet_to_arrow_schema(file.file_metadata().schema_descr(), None)
        .map_err(pq("read the Parquet file's schema"))?;
    let field = |(i, f): (usize, &Arc<Field>)| {
        let origin = embedded.and_then(|s| s.fields().get(i));
        own_field(&columns[i], f, bare.field(i), origin.map(|o| &**o))
    };
    let fields: Vec<_> = read.fields().iter().enumerate().map(field).collect();
    // the footer's key-values, and those only the embedded schema has
    let mut meta = read.metadata().clone();
    let mut seen = HashMap::new();
    let footer = file.file_metadata().key_value_metadata();
    for kv in footer.into_iter().flatten() {
        let value = kv.value.clone().unwrap_or_default();
        if seen
            .insert(&kv.key, value.clone())
            .is_some_and(|v| v != value)
        {
            return Err(Error::custom(format!(
                "the footer has key '{}' twice with different values, which an Arrow schema cannot hold",
                kv.key
            )));
        }
        if kv.key != ARROW_SCHEMA_META_KEY {
            meta.insert(kv.key.clone(), value);
        }
    }
    Ok(Arc::new(Schema::new_with_metadata(fields, meta)))
}

/// Where a key of the schema's metadata is, when it is not in the footer and the embedded schema with one value.
#[derive(Debug, Clone, PartialEq)]
pub(super) enum Place {
    /// Only the footer has it: Arrow C++ passes over it, as the file has an embedded schema.
    Footer,
    /// Only the embedded schema has it.
    Schema,
    /// Both have it; the metadata holds the footer's value and this is the embedded schema's.
    Differs(String),
}

pub(super) type Places = BTreeMap<String, Place>;

/// The keys that the metadata of [`own_schema`] puts together from two places.
fn places(file: &ParquetMetaData, embedded: Option<&Schema>) -> Places {
    let Some(embedded) = embedded.map(|s| s.metadata()) else {
        return Places::new(); // Arrow takes the footer's for the schema's
    };
    let footer = file.file_metadata().key_value_metadata();
    let footer = footer.into_iter().flatten();
    let mut footer: HashMap<&str, &str> = footer
        .map(|kv| (kv.key.as_str(), kv.value.as_deref().unwrap_or("")))
        .collect();
    footer.remove(ARROW_SCHEMA_META_KEY);
    let mut out = Places::new();
    for (k, v) in embedded.iter().filter(|(k, _)| *k != ARROW_SCHEMA_META_KEY) {
        match footer.remove(k.as_str()) {
            None => out.insert(k.clone(), Place::Schema),
            Some(f) if f != v => out.insert(k.clone(), Place::Differs(v.clone())),
            Some(_) => None,
        };
    }
    out.extend(footer.keys().map(|k| (k.to_string(), Place::Footer)));
    out
}

/// What the recipe of `source.revert` has after the schema (docs/port-revert.md, kind 6): nothing, for a table without
/// list columns whose metadata is in both places.
fn write_extras(out: &mut Vec<u8>, lists: Option<&Layout>, places: &Places) {
    match lists {
        Some(l) => l.encode(out),
        None if places.is_empty() => {}
        None => write_uv(out, 0),
    }
    if places.is_empty() {
        return;
    }
    write_uv(out, places.len() as u64);
    for (key, place) in places {
        write_bytes(out, key.as_bytes());
        match place {
            Place::Footer => out.push(1),
            Place::Schema => out.push(2),
            Place::Differs(v) => {
                out.push(3);
                write_bytes(out, v.as_bytes());
            }
        }
    }
}

fn read_extras(
    schema: &Schema,
    recipe: &[u8],
    pos: &mut usize,
) -> Result<(Option<Layout>, Places)> {
    let bad = || Error::custom("the metadata keys of 'source.revert' are damaged");
    let lists = Layout::decode(schema, recipe, pos)?;
    let mut places = Places::new();
    if *pos == recipe.len() {
        return Ok((lists, places));
    }
    for _ in 0..read_uv(recipe, pos)? {
        let mut text = || {
            let b = read_bytes(recipe, pos)?.to_vec();
            String::from_utf8(b).map_err(|_| bad())
        };
        let key = text()?;
        let place = match read_u8(recipe, pos)? {
            1 => Place::Footer,
            2 => Place::Schema,
            3 => {
                let b = read_bytes(recipe, pos)?.to_vec();
                Place::Differs(String::from_utf8(b).map_err(|_| bad())?)
            }
            _ => return Err(bad()),
        };
        if !schema.metadata().contains_key(&key) || places.insert(key, place).is_some() {
            return Err(bad());
        }
    }
    if places.is_empty() || *pos != recipe.len() {
        return Err(bad());
    }
    Ok((lists, places))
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

/// The type a column's values are read, coded and written in (see the module's comment).
pub(super) fn wide_type(dt: &DataType) -> DataType {
    match dt {
        DataType::List(f) | DataType::LargeList(f) => DataType::LargeList(Arc::new(wide_field(f))),
        DataType::Struct(fields) => {
            DataType::Struct(fields.iter().map(|f| wide_field(f)).collect())
        }
        DataType::Dictionary(_, value) => wide_type(value),
        DataType::Utf8 => DataType::LargeUtf8,
        DataType::Binary => DataType::LargeBinary,
        DataType::Duration(_) => DataType::Int64, // as Parquet has it
        other => other.clone(),
    }
}

fn wide_field(f: &Field) -> Field {
    Field::new(f.name(), wide_type(f.data_type()), f.is_nullable())
        .with_metadata(f.metadata().clone())
}

pub(super) fn wide_schema(schema: &Schema) -> SchemaRef {
    let wide = schema.fields().iter().map(|f| wide_field(f));
    Arc::new(Schema::new(wide.collect::<Vec<_>>()))
}

pub(super) type Stream<'a, T> = Box<dyn Iterator<Item = Result<T>> + Send + 'a>;

/// Run `f` on `work` of every item, in order. The items are made and the work is done ahead of `f`, as far as the
/// threads go, by `workers` at most.
fn each<T: Send, U: Send>(
    threads: usize,
    workers: usize,
    items: Stream<'_, T>,
    work: impl Fn(T) -> Result<U> + Send + Sync,
    mut f: impl FnMut(U) -> Result<()>,
) -> Result<()> {
    std::thread::scope(|s| {
        let mut done = Spare::of(threads).spread(s, workers, items, work);
        done.try_for_each(|x| f(x?))
    })
}

/// Rows of a batch when `rows` rows hold `bytes` bytes.
fn batch_rows(rows: usize, bytes: usize) -> usize {
    let per_batch = rows as u128 * BATCH_BYTES as u128 / bytes.max(1) as u128;
    per_batch.clamp(1, BATCH_ROWS as u128) as usize
}

/// Bytes of a wide text array or of the items of a list, 0 for another type.
fn text_bytes(a: &dyn Array) -> usize {
    let offsets = match a.data_type() {
        DataType::LargeList(_) => {
            let l = a.as_list::<i64>();
            let (from, to) = (l.value_offsets()[0], l.value_offsets()[l.len()]);
            let items = l.values().slice(from as usize, (to - from) as usize);
            return match items.as_struct_opt() {
                Some(s) => s
                    .columns()
                    .iter()
                    .map(|c| 8 * c.len() + text_bytes(c))
                    .sum(),
                None => 8 * items.len() + text_bytes(&items),
            };
        }
        DataType::LargeUtf8 => a.as_string::<i64>().offsets(),
        DataType::LargeBinary => a.as_binary::<i64>().offsets(),
        _ => return 0,
    };
    (offsets[a.len()] - offsets[0]) as usize
}

/// About how many bytes the values of a batch take.
fn value_bytes(batch: &RecordBatch) -> usize {
    let columns = batch.columns().iter();
    columns.map(|a| 8 * a.len() + text_bytes(a)).sum()
}

/// `batch` cut into pieces of at most about [`BATCH_BYTES`] of text.
fn pieces(batch: RecordBatch) -> impl Iterator<Item = RecordBatch> {
    let n = batch.num_rows();
    let text = batch.columns().iter().map(|a| text_bytes(a)).sum();
    let step = batch_rows(n, text);
    (0..n)
        .step_by(step)
        .map(move |at| batch.slice(at, step.min(n - at)))
}

// ---- ACAN1 ----------------------------------------------------------------------------------------

/// SHA-256 behind a buffer: the hash is fed values of a few bytes.
#[derive(Clone)]
pub(super) struct Feed {
    sha: Sha256,
    buf: Vec<u8>,
}

impl Feed {
    pub(super) fn new() -> Self {
        Self {
            sha: Sha256::new(),
            buf: Vec::with_capacity(1 << 16),
        }
    }

    pub(super) fn finish(mut self) -> [u8; 32] {
        self.sha.update(&self.buf);
        self.sha.finalize().into()
    }

    pub(super) fn push(&mut self, b: &[u8]) {
        if self.buf.len() + b.len() > 1 << 16 {
            self.sha.update(&self.buf);
            self.buf.clear();
            if b.len() >= 1 << 12 {
                self.sha.update(b);
                return;
            }
        }
        self.buf.extend_from_slice(b);
    }
}

/// A table the hash reads column by column, a column as often as it needs.
trait Columns: Sync {
    /// A run of a column's rows as it comes, and what it takes to make its arrays, which may run on several threads.
    type Part: Send;
    fn rows(&self) -> u64;
    /// The column's parts in row order.
    fn parts(&self, c: usize) -> Result<Stream<'_, Self::Part>>;
    /// A part's arrays, in the column's wide type.
    fn arrays(&self, c: usize, part: Self::Part) -> Result<Vec<ArrayRef>>;
    /// Threads worth giving to [`Columns::arrays`].
    fn workers(&self) -> usize;
    /// Arrays with the validity of the column's rows; the values are not looked at.
    fn validity(&self, c: usize) -> Result<Stream<'_, ArrayRef>>;
    /// Whether the column is known to hold nulls: a hint, a wrong one costs one more pass over the column.
    fn has_nulls(&self, c: usize) -> bool;
}

/// Which reading of `ACAN1` a hash follows. Earlier Rust ports differed from the specification and the Python port: the
/// rows of a column of type `null` counted as valid, an extension type hashed as its storage, and a dictionary of
/// `large_string` or `large_binary` with that name.
#[derive(Clone, Copy, PartialEq)]
pub(super) enum Rules {
    Acan1,
    Earlier,
}

impl Rules {
    /// Whether a table with this schema hashes differently under the two.
    fn differ(schema: &Schema) -> bool {
        let named = |f: &Field| Rules::Acan1.names(f) != Rules::Earlier.names(f);
        let mut fields = schema.fields().iter();
        fields.any(|f| f.data_type() == &DataType::Null || named(f))
    }

    /// The type name and metadata a field is hashed with.
    pub(super) fn names(self, f: &Field) -> (String, HashMap<String, String>) {
        let mut meta = f.metadata().clone();
        match (self, meta.get(EXTENSION_NAME), f.data_type()) {
            (Rules::Acan1, Some(name), _) if EXTENSIONS.contains(&name.as_str()) => {
                let name = format!("extension<{name}>");
                meta.remove(EXTENSION_NAME);
                meta.remove(EXTENSION_METADATA);
                (name, meta)
            }
            (Rules::Earlier, _, DataType::Dictionary(_, value)) => {
                (canonical_type_str(value), meta)
            }
            (_, _, dt) => (canonical_type_str(dt), meta),
        }
    }

    fn nulls(self, a: &ArrayRef) -> Option<NullBuffer> {
        match self {
            Rules::Acan1 => a.logical_nulls(),
            Rules::Earlier => a.nulls().cloned(),
        }
    }
}

/// Hash what a column's field says: its name, type and metadata.
fn hash_field(h: &mut Feed, field: &Field, rules: Rules) {
    let name = field.name().as_bytes();
    h.push(&(name.len() as u32).to_le_bytes());
    h.push(name);
    let (ts, meta) = rules.names(field);
    h.push(&(ts.len() as u32).to_le_bytes());
    h.push(ts.as_bytes());
    h.push(&[u8::from(field.is_nullable())]);
    hash_kv_meta(h, &meta);
    hash_child_meta(h, field.data_type());
}

/// Compute the `ACAN1` canonical content SHA-256 hash (docs/port-revert.md) of a table with this schema.
fn canonical_hash(
    schema: &Schema,
    table: &impl Columns,
    rules: Rules,
    threads: usize,
) -> Result<[u8; 32]> {
    let nrows = table.rows();
    let mut h = Feed::new();
    h.push(b"ACAN1");
    h.push(&(schema.fields().len() as u32).to_le_bytes());
    h.push(&nrows.to_le_bytes());
    hash_kv_meta(&mut h, schema.metadata());

    for (c, field) in schema.fields().iter().enumerate() {
        hash_field(&mut h, field, rules);

        // The bitmap comes before the values. Without nulls it is known, so one pass over the column does; the
        // first null met ends that pass and the hash goes back to here.
        let start = h.clone();
        let mut bits = Validity::default();
        bits.append_n(&mut h, nrows);
        bits.finish(&mut h);
        if table.has_nulls(c) || !hash_values(&mut h, table, c, None, rules, threads)? {
            h = start;
            // hashed on its own too: the values must come with the same bitmap
            let (mut bits, mut own_bits) = (Validity::default(), Validity::default());
            let mut own = Feed::new();
            each(threads, 0, table.validity(c)?, Ok, |a| {
                let nulls = rules.nulls(&a);
                bits.append(&mut h, a.len(), nulls.as_ref());
                own_bits.append(&mut own, a.len(), nulls.as_ref());
                Ok(())
            })?;
            bits.finish(&mut h);
            own_bits.finish(&mut own);
            hash_values(&mut h, table, c, Some(own.finish()), rules, threads)?;
        }
    }
    Ok(h.finish())
}

/// Packs a validity bitmap (LSB-first, 1 = valid) into the hash as it comes.
pub(super) struct Validity(BooleanBufferBuilder);

impl Default for Validity {
    fn default() -> Self {
        Self(BooleanBufferBuilder::new(0))
    }
}

impl Validity {
    /// `n` rows that are not null
    fn append_n(&mut self, h: &mut Feed, mut n: u64) {
        while n > 0 {
            let k = n.min(1 << 19);
            self.0.append_n(k as usize, true);
            self.drain(h);
            n -= k;
        }
    }

    pub(super) fn append(&mut self, h: &mut Feed, rows: usize, nulls: Option<&NullBuffer>) {
        match nulls {
            Some(n) => {
                self.0.append_buffer(n.inner());
                if self.0.len() >= 1 << 16 {
                    self.drain(h);
                }
            }
            None => self.append_n(h, rows as u64),
        }
    }

    /// Hash the whole bytes, keep the bits after them.
    fn drain(&mut self, h: &mut Feed) {
        let full = self.0.finish();
        let bytes = full.len() / 8;
        h.push(&full.values()[..bytes]);
        self.0
            .append_buffer(&full.slice(bytes * 8, full.len() - bytes * 8));
    }

    pub(super) fn finish(mut self, h: &mut Feed) {
        let rest = self.0.finish();
        h.push(&rest.values()[..rest.len().div_ceil(8)]);
    }
}

/// Hash the non-null values of column `c`, which must come with the validity bitmap whose hash is `bitmap`, or
/// without nulls when that is `None`: `false` when there is one after all.
fn hash_values(
    h: &mut Feed,
    table: &impl Columns,
    c: usize,
    bitmap: Option<[u8; 32]>,
    rules: Rules,
    threads: usize,
) -> Result<bool> {
    let (mut rows, mut null_met) = (0u64, false);
    let (mut bits, mut own) = (Validity::default(), Feed::new());
    let make = |part| table.arrays(c, part);
    let done = each(threads, table.workers(), table.parts(c)?, make, |arrays| {
        for a in &arrays {
            rows += a.len() as u64;
            let nulls = rules.nulls(a);
            if bitmap.is_some() {
                bits.append(&mut own, a.len(), nulls.as_ref());
            } else if nulls.is_some_and(|n| n.null_count() > 0) {
                null_met = true;
                return Err(Error::custom("a null")); // ends the pass, no more
            }
            Values::of(a)?.hash(h, &[(0, a.len())]);
        }
        Ok(())
    });
    if null_met {
        return Ok(false);
    }
    done?;
    bits.finish(&mut own);
    if rows != table.rows() || bitmap.is_some_and(|b| b != own.finish()) {
        return Err(Error::custom(format!(
            "column {c} read back differently the second time ({rows} rows of {})",
            table.rows()
        )));
    }
    Ok(true)
}

/// The buffers of a wide array, to hash any run of its rows.
pub(super) struct Values {
    pub(super) nulls: Option<NullBuffer>,
    pub(super) of: ValuesOf,
}

pub(super) enum ValuesOf {
    Null,
    Bool(BooleanBuffer),
    Text(OffsetBuffer<i64>, Buffer),
    /// Bytes per value.
    Fixed(Buffer, usize),
    List(OffsetBuffer<i64>, Box<Values>),
    Struct(Vec<Values>),
}

impl Values {
    pub(super) fn of(a: &ArrayRef) -> Result<Self> {
        let of = match a.data_type() {
            DataType::Null => ValuesOf::Null,
            DataType::Boolean => ValuesOf::Bool(a.as_boolean().values().clone()),
            DataType::LargeUtf8 => {
                let v = a.as_string::<i64>();
                ValuesOf::Text(v.offsets().clone(), v.values().clone())
            }
            DataType::LargeBinary => {
                let v = a.as_binary::<i64>();
                ValuesOf::Text(v.offsets().clone(), v.values().clone())
            }
            DataType::LargeList(_) => {
                let v = a.as_list::<i64>();
                ValuesOf::List(v.offsets().clone(), Box::new(Self::of(v.values())?))
            }
            DataType::Struct(_) => {
                let fields = a.as_struct().columns().iter();
                ValuesOf::Struct(fields.map(Self::of).collect::<Result<_>>()?)
            }
            dt => {
                let (bytes, w) = fixed_values(a, dt)?;
                ValuesOf::Fixed(bytes, w)
            }
        };
        Ok(Self {
            nulls: a.logical_nulls(), // of type null: every row
            of,
        })
    }

    /// The rows of `runs` that are not null, as runs.
    pub(super) fn valid_runs<'r>(&self, runs: &'r [(usize, usize)]) -> Cow<'r, [(usize, usize)]> {
        let Some(nulls) = &self.nulls else {
            return Cow::Borrowed(runs);
        };
        let mut valid = Vec::new();
        for &(s, e) in runs {
            let of_run = nulls.slice(s, e - s);
            valid.extend(of_run.valid_slices().map(|(a, b)| (s + a, s + b)));
        }
        Cow::Owned(valid)
    }

    /// Hash the values of the rows of `runs` that are not null.
    fn hash(&self, h: &mut Feed, runs: &[(usize, usize)]) {
        self.hash_valid(h, &self.valid_runs(runs));
    }

    fn hash_valid(&self, h: &mut Feed, runs: &[(usize, usize)]) {
        let rows = || runs.iter().flat_map(|&(s, e)| s..e);
        match &self.of {
            ValuesOf::Null => {}
            ValuesOf::Bool(v) => rows().for_each(|i| h.push(&[u8::from(v.value(i))])),
            ValuesOf::Text(offsets, bytes) => {
                for i in rows() {
                    let b = &bytes[offsets[i] as usize..offsets[i + 1] as usize];
                    h.push(&(b.len() as u64).to_le_bytes());
                    h.push(b);
                }
            }
            ValuesOf::Fixed(bytes, w) => {
                for (s, e) in runs {
                    h.push(&bytes.as_slice()[s * w..e * w]);
                }
            }
            ValuesOf::List(offsets, items) => {
                for i in rows() {
                    let (s, e) = (offsets[i] as usize, offsets[i + 1] as usize);
                    h.push(&((e - s) as u64).to_le_bytes());
                    items.hash_rows(h, &[(s, e)]);
                }
            }
            // a field is a column of the structs that are not null, all of them
            ValuesOf::Struct(fields) => fields.iter().for_each(|f| f.hash_rows(h, runs)),
        }
    }

    /// Hash the rows of `runs` as a column of their own: the validity bitmap, then the values.
    fn hash_rows(&self, h: &mut Feed, runs: &[(usize, usize)]) {
        let (mut byte, mut bits) = (0u8, 0);
        for i in runs.iter().flat_map(|&(s, e)| s..e) {
            let valid = self.nulls.as_ref().is_none_or(|n| n.is_valid(i));
            byte |= u8::from(valid) << bits;
            bits += 1;
            if bits == 8 {
                h.push(&[byte]);
                (byte, bits) = (0, 0);
            }
        }
        if bits > 0 {
            h.push(&[byte]);
        }
        self.hash(h, runs);
    }
}

/// The values of a fixed-width array as they are in memory (little-endian on every platform the crate builds for), and
/// the bytes of each.
fn fixed_values(a: &ArrayRef, dt: &DataType) -> Result<(Buffer, usize)> {
    let w = match dt {
        DataType::FixedSizeBinary(w) => *w as usize,
        _ => dt
            .primitive_width()
            .ok_or_else(|| Error::custom(format!("unsupported Arrow type {dt:?}")))?,
    };
    let d = a.to_data();
    let values = d.buffers()[0].slice_with_length(d.offset() * w, a.len() * w);
    Ok((values, w))
}

// ---- Parquet in and out ---------------------------------------------------------------------------

/// Parquet bytes, which a reader opens.
pub(crate) trait Input: Sync {
    type Reader: ChunkReader + 'static;
    fn open(&self) -> Result<Self::Reader>;
}

impl Input for Bytes {
    type Reader = Bytes;
    fn open(&self) -> Result<Bytes> {
        Ok(self.clone())
    }
}

impl Input for Path {
    type Reader = fs::File;
    fn open(&self) -> Result<fs::File> {
        fs::File::open(self).map_err(|e| Error::io("cannot open", self, e))
    }
}

/// A Parquet file read in wide types, row group by row group.
pub(super) struct Source<'a, I: ?Sized> {
    input: &'a I,
    /// The file's own Arrow schema: its embedded one, with the footer's key-values as metadata.
    pub(super) schema: SchemaRef,
    /// Where the keys of its metadata are.
    pub(super) places: Places,
    meta: ArrowReaderMetadata,
}

/// How the library is to read a file with this schema.
fn wide_options(schema: &Schema) -> ArrowReaderOptions {
    ArrowReaderOptions::new().with_schema(wide_schema(schema))
}

impl<'a, I: Input + ?Sized> Source<'a, I> {
    fn open(input: &'a I) -> Result<Self> {
        Self::of(input, &input.open()?)
    }

    /// The file of `input`, whose footer `reader` has.
    pub(super) fn of(input: &'a I, reader: &impl ChunkReader) -> Result<Self> {
        let file = ParquetMetaDataReader::new()
            .parse_and_finish(reader)
            .map_err(pq("read Parquet file"))?;
        let chunks = file.row_groups().iter().flat_map(|g| g.columns());
        for c in chunks {
            let start = c.dictionary_page_offset().unwrap_or(c.data_page_offset());
            if start < 0 || c.compressed_size() < 0 || c.num_values() < 0 {
                return Err(Error::custom(
                    "failed to read Parquet file: a negative place or size in the footer", // the library would panic
                ));
            }
        }
        let file = Arc::new(file);
        let kv = file.file_metadata().key_value_metadata();
        let embedded = kv
            .and_then(|kv| kv.iter().find(|kv| kv.key == ARROW_SCHEMA_META_KEY))
            .and_then(|kv| kv.value.as_deref())
            .map(|v| {
                let bytes = BASE64_STANDARD
                    .decode(v)
                    .map_err(pq("read the Parquet file's Arrow schema"))?;
                deserialize_arrow_schema_ipc(&bytes)
            })
            .transpose()?;
        let read = ArrowReaderMetadata::try_new(file.clone(), ArrowReaderOptions::new())
            .map_err(pq("read Parquet file"))?;
        let schema = own_schema(&file, read.schema(), embedded.as_deref())?;
        let places = places(&file, embedded.as_deref());
        for f in schema.fields() {
            check_type(f.data_type())
                .map_err(|e| Error::custom(format!("column '{}': {e}", f.name())))?;
        }
        let meta = ArrowReaderMetadata::try_new(file, wide_options(&schema));
        Ok(Self {
            input,
            places,
            schema,
            meta: meta.map_err(pq("read Parquet file"))?,
        })
    }

    /// A file of the one row group `group`, in `input` where it says, of a table with this schema.
    pub(super) fn of_group(
        input: &'a I,
        schema: SchemaRef,
        group: RowGroupMetaData,
    ) -> Result<Self> {
        let columns = group.schema_descr_ptr();
        let file = FileMetaData::new(1, group.num_rows(), None, None, columns, None);
        let file = Arc::new(ParquetMetaData::new(file, vec![group]));
        let meta = ArrowReaderMetadata::try_new(file, wide_options(&schema));
        Ok(Self {
            input,
            places: Places::new(),
            schema,
            meta: meta.map_err(pq("read Parquet file"))?,
        })
    }

    pub(super) fn groups(&self) -> &[RowGroupMetaData] {
        self.meta.metadata().row_groups()
    }

    fn rows(&self) -> u64 {
        self.groups().iter().map(|g| g.num_rows() as u64).sum()
    }

    /// The batches of row group `g`. INT96 timestamps are read as 64-bit nanoseconds, which wrap around without a word
    /// outside the years 1677 to 2262: a row group that has such a value is refused.
    pub(super) fn checked_group(&self, g: usize) -> Result<Stream<'static, RecordBatch>> {
        let file = self.meta.metadata();
        let leaves = file.file_metadata().schema_descr();
        let int96 = |c: &usize| leaves.column(*c).physical_type() == PhysicalType::INT96;
        let columns: Vec<_> = (0..leaves.num_columns()).filter(int96).collect();
        if columns.is_empty() {
            return self.row_group(g, None);
        }
        let input = Arc::new(self.input.open()?);
        let props = Arc::new(ReaderProperties::builder().build());
        let group = SerializedRowGroupReader::new(input, &self.groups()[g], None, props)
            .map_err(pq("read Parquet file"))?;
        for &c in &columns {
            let ColumnReader::Int96ColumnReader(mut r) = group
                .get_column_reader(c)
                .map_err(pq("read Parquet file"))?
            else {
                continue;
            };
            loop {
                let (mut nulls, mut lists, mut values) = (Vec::new(), Vec::new(), Vec::new());
                let levels = (Some(&mut nulls), Some(&mut lists));
                let (rows, _, _) = r
                    .read_records(BATCH_ROWS, levels.0, levels.1, &mut values)
                    .map_err(pq("read Parquet file"))?;
                if rows == 0 {
                    break;
                }
                let fits = |v: &Int96| {
                    let (s, ns) = v.to_seconds_and_nanos();
                    i64::try_from(i128::from(s) * 1_000_000_000 + i128::from(ns)).is_ok()
                };
                if let Some(v) = values.iter().find(|v| !fits(v)) {
                    return Err(Error::custom(format!(
                        "column '{}': an INT96 timestamp {} days from 1970-01-01 is outside what 64-bit nanoseconds hold \
                         (the years 1677 to 2262)",
                        self.schema.field(leaves.get_column_root_idx(c)).name(),
                        v.to_seconds_and_nanos().0 / 86_400
                    )));
                }
            }
        }
        self.row_group(g, None)
    }

    /// What the lists of every column hold ([`facts`]), by the counts of definition levels that the footer may have:
    /// nothing where it has none. A hint, held against the rows when they are there.
    fn list_hints(&self) -> Vec<u8> {
        let parquet = self.meta.parquet_schema();
        let mut seen = vec![0; self.schema.fields().len()];
        for leaf in 0..parquet.num_columns() {
            let column = parquet.get_column_root_idx(leaf);
            let field = self.schema.field(column);
            let Some(item) = item_of(field.data_type()) else {
                continue;
            };
            let lists = usize::from(field.is_nullable());
            let structs = item.is_nullable() && matches!(item.data_type(), DataType::Struct(_));
            let whole = usize::try_from(parquet.column(leaf).max_def_level()).unwrap_or(0);
            for g in self.groups() {
                let levels = g.column(leaf).definition_level_histogram();
                for (level, n) in levels
                    .into_iter()
                    .flat_map(|h| h.values().iter().enumerate())
                {
                    seen[column] |= match level {
                        _ if *n == 0 || level >= whole => 0,
                        _ if level < lists => NULL_LISTS,
                        _ if level == lists => 0, // a list without items
                        _ if level == lists + 1 && structs => NULL_STRUCTS | NULL_ITEMS,
                        _ => NULL_ITEMS,
                    };
                }
            }
        }
        seen
    }

    /// The table's batches, of one column or of all.
    fn batches(&self, column: Option<usize>) -> Stream<'_, RecordBatch> {
        let groups = 0..self.groups().len();
        Box::new(groups.flat_map(move |g| match self.row_group(g, column) {
            Ok(batches) => batches,
            Err(e) => Box::new(std::iter::once(Err(e))),
        }))
    }

    pub(super) fn row_group(
        &self,
        g: usize,
        column: Option<usize>,
    ) -> Result<Stream<'static, RecordBatch>> {
        let b = ParquetRecordBatchReaderBuilder::new_with_metadata(
            self.input.open()?,
            self.meta.clone(),
        );
        let mask = match column {
            Some(c) => ProjectionMask::roots(b.parquet_schema(), [c]),
            None => ProjectionMask::all(),
        };
        let rows = self.group_batch_rows(g, &mask)?;
        let reader = b
            .with_batch_size(rows)
            .with_row_groups(vec![g])
            .with_projection(mask)
            .build()
            .map_err(pq("build Parquet reader"))?;
        Ok(Box::new(
            reader.map(|b| b.map_err(pq("read Parquet batch"))),
        ))
    }

    /// Rows of a batch of row group `g`: as many as take [`BATCH_BYTES`] decoded, by its metadata on average and by
    /// the pages of its long texts where they are longest.
    fn group_batch_rows(&self, g: usize, columns: &ProjectionMask) -> Result<usize> {
        let group = &self.groups()[g];
        let rows = group.num_rows() as usize;
        let (mut bytes, mut texts) = (0, Vec::new());
        for (i, c) in group.columns().iter().enumerate() {
            if !columns.leaf_included(i) {
                continue;
            }
            let coded = c.uncompressed_size().max(0) as usize;
            let values = c.unencoded_byte_array_data_bytes().unwrap_or(0).max(0) as usize;
            bytes += 8 * rows.max(c.num_values() as usize) + coded + values;
            // of a dictionary any row may be the longest entry
            let times = c.dictionary_page_offset().map_or(1, |_| rows);
            if c.column_type() == PhysicalType::BYTE_ARRAY
                && coded.saturating_mul(times) > BATCH_BYTES
            {
                texts.push(i);
            }
        }
        let mut most = batch_rows(rows, bytes);
        for &i in &texts {
            most = most.min(self.text_batch_rows(g, i, BATCH_BYTES / texts.len())?);
        }
        Ok(most.max(1))
    }

    /// The most rows of row group `g` whose texts in leaf column `c` take about `budget` bytes wherever they lie: the
    /// sizes in the page headers say so, and the lengths in the dictionary.
    fn text_batch_rows(&self, g: usize, c: usize, budget: usize) -> Result<usize> {
        let (group, input) = (&self.groups()[g], self.input.open()?);
        let chunk = group.column(c);
        let mut most = BATCH_ROWS;
        if chunk.dictionary_page_offset().is_some() {
            let pages = SerializedPageReader::new(
                Arc::new(self.input.open()?),
                chunk,
                group.num_rows() as usize,
                None,
            );
            let first = pages
                .and_then(|mut p| p.get_next_page())
                .map_err(pq("read Parquet page"))?;
            if let Some(Page::DictionaryPage { buf, .. }) = first {
                most = most.min(budget / longest_plain(&buf).max(1));
            }
        }
        let (start, len) = chunk.byte_range();
        let (mut at, end) = (start, start + len);
        // the pages that fit in the budget one after the other, with their items and bytes
        let mut run = VecDeque::new();
        let (mut items, mut bytes) = (0, 0);
        let per_row = chunk.num_values().max(1) as f64 / group.num_rows().max(1) as f64;
        let mut fits = |items: usize| most = most.min((items as f64 / per_row) as usize);
        while at < end {
            let mut r = Counted(input.get_read(at).map_err(pq("read Parquet page"))?, 0);
            let mut protocol = TCompactInputProtocol::new(&mut r);
            let h = PageHeader::read_from_in_protocol(&mut protocol)
                .map_err(pq("read Parquet page"))?;
            let sizes = (
                usize::try_from(h.uncompressed_page_size),
                u64::try_from(h.compressed_page_size),
            );
            let (Ok(size), Ok(stored)) = sizes else {
                return Err(Error::custom(
                    "failed to read Parquet page: a negative size",
                ));
            };
            drop(protocol);
            at += r.1 + stored;
            let v1 = h.data_page_header.map(|h| h.num_values);
            let Some(n) = v1.or(h.data_page_header_v2.map(|h| h.num_values)) else {
                continue; // not a page of rows
            };
            let n = n.max(0) as usize;
            run.push_back((n, size));
            while bytes + size > budget {
                // from the run's first page on: all of the pages before this one, and as much of it as there is room
                let part = n as u128 * (budget - bytes) as u128 / size as u128;
                fits(items + part as usize);
                let Some((n, size)) = run.pop_front().filter(|_| !run.is_empty()) else {
                    break;
                };
                (items, bytes) = (items - n, bytes - size);
            }
            if !run.is_empty() {
                (items, bytes) = (items + n, bytes + size);
            }
        }
        Ok(most.max(1))
    }
}

/// The longest of the texts of a dictionary page, each behind its length.
fn longest_plain(mut buf: &[u8]) -> usize {
    let mut longest = 0;
    while let Some((len, rest)) = buf.split_first_chunk() {
        let len = u32::from_le_bytes(*len) as usize;
        longest = longest.max(len);
        buf = rest.get(len..).unwrap_or_default();
    }
    longest
}

/// Counts the bytes read.
struct Counted<R>(R, u64);

impl<R: Read> Read for Counted<R> {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        let n = self.0.read(buf)?;
        self.1 += n as u64;
        Ok(n)
    }
}

impl<I: Input + ?Sized> Columns for Source<'_, I> {
    type Part = ArrayRef;
    fn rows(&self) -> u64 {
        Source::rows(self)
    }
    fn parts(&self, c: usize) -> Result<Stream<'_, ArrayRef>> {
        Ok(Box::new(
            self.batches(Some(c)).map(|b| Ok(b?.column(0).clone())),
        ))
    }
    fn arrays(&self, _: usize, part: ArrayRef) -> Result<Vec<ArrayRef>> {
        Ok(vec![part])
    }
    fn workers(&self) -> usize {
        1
    }
    fn validity(&self, c: usize) -> Result<Stream<'_, ArrayRef>> {
        self.parts(c)
    }
    fn has_nulls(&self, c: usize) -> bool {
        let field = self.schema.field(c);
        if !field.is_nullable() || item_of(field.data_type()).is_some() {
            return false; // the statistics of a list's items count its empty rows
        }
        let parquet = self.meta.parquet_schema();
        let leaf = (0..parquet.num_columns()).find(|l| parquet.get_column_root_idx(*l) == c);
        let nulls = |g: &RowGroupMetaData| g.column(leaf?).statistics()?.null_count_opt();
        self.groups()
            .iter()
            .any(|g| nulls(g).is_some_and(|n| n > 0))
    }
}

/// Longest value whose column gets statistics: as in Arrow C++. The library puts the smallest and the largest value
/// whole into every page header and into the footer, and readers refuse a page header of more than 16 MiB.
const STATISTICS_BYTES: usize = 4096;

/// A Parquet writer that takes batches in wide types and writes a file of the caller's types: `schema` is embedded
/// as Arrow writers do, and its metadata goes to the footer too, but for the keys whose place `places` says. The
/// columns that `longest` gives a value of more than [`STATISTICS_BYTES`] have no statistics.
fn parquet_writer<W: Write + Send>(
    w: W,
    schema: &Schema,
    places: &Places,
    compression: Compression,
    longest: &[usize],
) -> Result<ArrowWriter<W>> {
    let mut kv: Vec<KeyValue> = schema
        .metadata()
        .iter()
        .filter(|(k, _)| places.get(*k) != Some(&Place::Schema))
        .map(|(k, v)| KeyValue::new(k.clone(), v.clone()))
        .collect();
    kv.sort_by(|a, b| a.key.cmp(&b.key));
    let wide = wide_schema(schema);
    let parquet = ArrowSchemaConverter::new()
        .convert(&wide)
        .map_err(pq("create Parquet writer"))?;
    let mut props = WriterProperties::builder()
        .set_compression(compression)
        .set_key_value_metadata(Some(kv));
    for leaf in 0..parquet.num_columns() {
        if longest[parquet.get_column_root_idx(leaf)] > STATISTICS_BYTES {
            let path = parquet.column(leaf).path().clone();
            props = props.set_column_statistics_enabled(path, EnabledStatistics::None);
        }
    }
    let mut props = props.build();
    let mut embedded = schema.metadata().clone();
    for (k, place) in places {
        match place {
            Place::Footer => drop(embedded.remove(k)),
            Place::Schema => {}
            Place::Differs(v) => drop(embedded.insert(k.clone(), v.clone())),
        }
    }
    let embedded = schema.clone().with_metadata(embedded);
    add_encoded_arrow_schema_to_metadata(&embedded, &mut props);
    let opts = ArrowWriterOptions::new()
        .with_properties(props)
        .with_skip_arrow_metadata(true); // it is the caller's, set above
    ArrowWriter::try_new_with_options(w, wide, opts).map_err(pq("create Parquet writer"))
}

/// `values`: bytes of the values in the row group being written, kept from call to call.
fn write_batch<W: Write + Send>(
    w: &mut ArrowWriter<W>,
    batch: RecordBatch,
    values: &mut usize,
) -> Result<()> {
    for piece in pieces(batch) {
        w.write(&piece).map_err(pq("write Parquet batch"))?;
        if w.in_progress_rows() <= piece.num_rows() {
            *values = 0; // a new row group
        }
        *values += value_bytes(&piece);
        if w.memory_size() > ROW_GROUP_BYTES || *values > ROW_GROUP_VALUES {
            w.flush().map_err(pq("write Parquet row group"))?;
        }
    }
    Ok(())
}

/// `name` or `name:level` as `--compression` takes it. The default is zstd: the attachment does not record the
/// source's codec, and zstd is the one that does not leave the file much larger than a compressed source.
fn compression(spec: Option<&str>) -> Result<Compression> {
    let spec = spec.unwrap_or("zstd").to_ascii_lowercase();
    let bad = || {
        Error::custom(format!(
            "unknown Parquet compression '{spec}' (expected zstd, gzip or brotli, each with an optional :LEVEL, or \
             snappy, lz4 or none)"
        ))
    };
    let (name, level) = match spec.split_once(':') {
        Some((n, l)) => (n, Some(l.parse::<u32>().map_err(|_| bad())?)),
        None => (spec.as_str(), None),
    };
    fn level_of<L: Default>(
        level: Option<u32>,
        new: impl Fn(u32) -> parquet::errors::Result<L>,
    ) -> Result<L> {
        level.map_or_else(
            || Ok(L::default()),
            |l| new(l).map_err(pq("set the compression level")),
        )
    }
    Ok(match (name, level) {
        ("zstd", l) => Compression::ZSTD(level_of(l, |l| ZstdLevel::try_new(l as i32))?),
        ("gzip", l) => Compression::GZIP(level_of(l, GzipLevel::try_new)?),
        ("brotli", l) => Compression::BROTLI(level_of(l, BrotliLevel::try_new)?),
        ("snappy", None) => Compression::SNAPPY,
        ("lz4", None) => Compression::LZ4_RAW,
        ("none" | "uncompressed", None) => Compression::UNCOMPRESSED,
        _ => return Err(bad()),
    })
}

// ---- Aura in --------------------------------------------------------------------------------------

/// The caller's table of an Aura file in wide types, block by block.
struct Blocks<'a> {
    file: &'a File,
    /// The caller's schema.
    schema: SchemaRef,
    wide: SchemaRef,
    /// How its list columns are stored, when it has any.
    lists: Option<Layout>,
    threads: usize,
}

struct Scan(*mut ffi::AuraScan);
unsafe impl Send for Scan {} // used by one thread at a time

impl Drop for Scan {
    fn drop(&mut self) {
        unsafe { ffi::aura_scan_close(self.0) };
    }
}

struct Res(Arc<OwnedAuraResult>);

impl Scan {
    fn next(&mut self) -> Result<Option<Res>> {
        let (mut r, mut block) = (ptr::null_mut(), 0);
        match unsafe { ffi::aura_scan_take(self.0, &mut r, &mut block) } {
            1 => Ok(Some(Res(OwnedAuraResult::new(r)))),
            0 => Ok(None),
            rc => Err(check_last(rc).unwrap_err()),
        }
    }
}

impl Res {
    fn columns(&self) -> impl Iterator<Item = &ffi::AuraArrayOut> {
        let ptr = self.0.as_ptr();
        let n = unsafe { ffi::aura_result_ncolumns(ptr) };
        (0..n).map(move |i| unsafe { &*ffi::aura_result_column(ptr, i) })
    }

    /// About how many bytes the columns' values take.
    fn bytes(&self) -> usize {
        let of = |c: &ffi::AuraArrayOut| {
            let n = c.length as usize;
            match c.offsets_width {
                _ if c.offsets.is_null() => n * c.value_bytes as usize,
                4 => unsafe { *(c.offsets as *const i32).add(n) as usize },
                _ => unsafe { *(c.offsets as *const i64).add(n) as usize },
            }
        };
        self.columns().map(of).sum()
    }

    /// The result as a batch of `wide`'s columns. The file is not trusted: its columns must be of those types.
    fn batch(&self, wide: &SchemaRef) -> Result<RecordBatch> {
        let ncols = self.columns().count();
        if ncols != wide.fields().len() {
            return Err(Error::custom(format!(
                "the file has {ncols} columns, the schema saved in '{REVERT_ATTACHMENT_NAME}' has {}",
                wide.fields().len()
            )));
        }
        let columns = self.columns().zip(wide.fields());
        let arrays = columns.map(|(col, f)| array(col, f.name(), f.data_type(), &self.0));
        RecordBatch::try_new(wide.clone(), arrays.collect::<Result<_>>()?)
            .map_err(pq("construct Arrow RecordBatch"))
    }

    /// The result of a read of the levels view, with the list columns put together again: a batch of the columns
    /// `columns` of `schema`, `wide` in wide types.
    fn list_batch(
        &self,
        lists: &Layout,
        schema: &Schema,
        columns: &[usize],
        wide: &SchemaRef,
    ) -> Result<RecordBatch> {
        let parents = lists.parents(schema, columns);
        let children = lists.children(schema, columns);
        if self.columns().count() != parents.len() + children.len() {
            return Err(Error::custom("not the columns asked for")); // the core gives what it was asked for
        }
        let of = |(col, (name, dt)): (&ffi::AuraArrayOut, &(String, DataType))| {
            array(col, name, &wide_type(dt), &self.0)
        };
        let arrays = self.columns().zip(parents.iter().chain(&children)).map(of);
        let arrays: Vec<ArrayRef> = arrays.collect::<Result<_>>()?;
        let (parents, children) = arrays.split_at(parents.len());
        let ptr = self.0.as_ptr();
        let rows = unsafe { ffi::aura_result_rows(ptr) } as usize;
        let counts = (0..lists.groups() as u32).map(|g| unsafe {
            let p = ffi::aura_result_level_counts(ptr, g);
            if p.is_null() || rows == 0 {
                &[][..]
            } else {
                std::slice::from_raw_parts(p, rows)
            }
        });
        let counts: Vec<&[i64]> = counts.collect();
        let total: i64 = counts.iter().copied().flatten().sum();
        if counts.iter().any(|c| c.len() != rows)
            || children.iter().any(|a| a.len() as i64 != total)
            || parents.iter().any(|a| a.len() != rows)
        {
            return Err(Error::custom("the rows of the lists do not add up"));
        }
        let arrays = lists.join(schema, columns, parents, &counts, children)?;
        RecordBatch::try_new(wide.clone(), arrays).map_err(pq("construct Arrow RecordBatch"))
    }
}

/// An output column as an array of the wide type `want`, backed zero-copy by `owner`.
/// The file is not trusted: it must be stored as that type.
fn array(
    col: &ffi::AuraArrayOut,
    name: &str,
    want: &DataType,
    owner: &Arc<OwnedAuraResult>,
) -> Result<ArrayRef> {
    let stored = wide_type(&aura_logical_to_dt(&col.type_)?);
    let same = match (&stored, want) {
        // the file cuts a long time zone name
        (DataType::Timestamp(a, _), DataType::Timestamp(b, _)) => a == b,
        (a, b) => a == b,
    };
    if !same {
        return Err(Error::custom(format!(
            "column '{name}' is stored as {stored:?}, the schema saved in '{REVERT_ATTACHMENT_NAME}' says {want:?}"
        )));
    }
    aura_col_to_arrow_owned(col, want, owner)
}

impl<'a> Blocks<'a> {
    fn new(file: &'a File, schema: SchemaRef, lists: Option<Layout>, threads: usize) -> Self {
        Self {
            file,
            wide: wide_schema(&schema),
            schema,
            lists,
            threads,
        }
    }

    /// A read of these columns, or of all without names.
    fn options(names: &[*const c_char], threads: usize) -> ffi::AuraReadOptions {
        ffi::AuraReadOptions {
            columns: if names.is_empty() {
                ptr::null()
            } else {
                names.as_ptr()
            },
            ncolumns: names.len() as u32,
            start: ptr::null(),
            end: ptr::null(),
            where_: ptr::null(),
            nwhere: 0,
            view: ffi::AURA_VIEW_TABLE,
            depth: 0,
            out_flags: 0,
            nthreads: threads as i32,
            verify_crc: 1,
            allocator: ptr::null(),
            rows: ptr::null(),
            nrows: 0,
        }
    }

    fn scan(&self, names: &[*const c_char], threads: usize) -> Result<Scan> {
        let mut s = ptr::null_mut();
        let mut opt = Self::options(names, threads);
        if self.lists.is_some() {
            opt.view = ffi::AURA_VIEW_LEVELS;
        }
        check_last(unsafe { ffi::aura_scan_open(&mut s, self.file.raw_ptr(), &opt) })?;
        Ok(Scan(s))
    }

    /// The table's batches, of one column or of all.
    fn batches(&self, column: Option<usize>) -> Result<Stream<'_, RecordBatch>> {
        let raw = unsafe { &*ffi::aura_file_schema(self.file.raw_ptr()) };
        if let Some(lists) = &self.lists {
            return self.list_batches(lists, column);
        }
        if raw.num_groups > 0 {
            // an order book's table is put together from its messages and levels, which only a whole read does
            let mut r = ptr::null_mut();
            let opt = Self::options(&[], self.threads);
            check_last(unsafe { ffi::aura_read(self.file.raw_ptr(), &opt, &mut r) })?;
            return Ok(Box::new(std::iter::once(
                Res(OwnedAuraResult::new(r)).batch(&self.wide),
            )));
        }
        let (names, wide) = match column {
            None => (vec![], self.wide.clone()),
            Some(c) => {
                let mut order = vec![0u32; raw.num_columns as usize];
                check_last(unsafe {
                    ffi::aura_file_order(self.file.raw_ptr(), order.as_mut_ptr())
                })?;
                let name = raw.columns[order[c] as usize].name.as_ptr();
                let field = self.wide.field(c).clone();
                (vec![name], Arc::new(Schema::new(vec![field])))
            }
        };
        let batches = self.scan_all(&names)?;
        Ok(Box::new(
            batches.map(move |r| r.and_then(|r| r.batch(&wide))),
        ))
    }

    /// [`Blocks::batches`] of a file with list columns.
    fn list_batches<'s>(
        &'s self,
        lists: &'s Layout,
        column: Option<usize>,
    ) -> Result<Stream<'s, RecordBatch>> {
        let raw = unsafe { &*ffi::aura_file_schema(self.file.raw_ptr()) };
        if raw.num_groups as usize != lists.groups() {
            return Err(Error::custom(format!(
                "the file has {} groups of child rows, '{REVERT_ATTACHMENT_NAME}' says {}",
                raw.num_groups,
                lists.groups()
            )));
        }
        let (columns, wide) = match column {
            None => ((0..self.wide.fields().len()).collect(), self.wide.clone()),
            Some(c) => {
                let field = self.wide.field(c).clone();
                (vec![c], Arc::new(Schema::new(vec![field])))
            }
        };
        let parents = lists.parents(&self.schema, &columns);
        let children = lists.children(&self.schema, &columns);
        let names = c_names(parents.iter().chain(&children).map(|(n, _)| n))?;
        let names: Vec<_> = names.iter().map(|n| n.as_ptr()).collect();
        let batches = self.scan_all(&names)?;
        Ok(Box::new(batches.map(move |r| {
            r?.list_batch(lists, &self.schema, &columns, &wide)
        })))
    }

    /// The longest text or fixed-width value of every column of the caller's.
    fn longest(&self) -> Result<Vec<usize>> {
        fn fixed(dt: &DataType) -> usize {
            match dt {
                DataType::FixedSizeBinary(w) => *w as usize,
                DataType::Struct(fields) => {
                    let widths = fields.iter().map(|f| fixed(f.data_type()));
                    widths.max().unwrap_or(0)
                }
                dt => item_of(dt).map_or(0, |f| fixed(f.data_type())),
            }
        }
        let fields = self.schema.fields().iter();
        let mut longest: Vec<usize> = fields.map(|f| fixed(f.data_type())).collect();
        let raw = unsafe { &*ffi::aura_file_schema(self.file.raw_ptr()) };
        for (i, c) in raw.columns[..raw.num_columns as usize].iter().enumerate() {
            if unsafe { ffi::aura_file_str_count(self.file.raw_ptr(), i as u32) } == 0 {
                continue;
            }
            let dictionary = self.file.str_dict(i)?;
            let lengths = dictionary.offsets().windows(2).map(|w| w[1] - w[0]);
            let most = lengths.max().unwrap_or(0) as usize;
            let name = unsafe { std::ffi::CStr::from_ptr(c.name.as_ptr()) }.to_string_lossy();
            for (at, longest) in longest.iter_mut().enumerate() {
                let of_this = match &self.lists {
                    None => c.position as usize == at,
                    Some(l) => {
                        let (parents, children) = (
                            l.parents(&self.schema, &[at]),
                            l.children(&self.schema, &[at]),
                        );
                        parents.iter().chain(&children).any(|(n, _)| *n == name)
                    }
                };
                if of_this {
                    *longest = most.max(*longest);
                }
            }
        }
        Ok(longest)
    }

    /// Bytes of the dictionaries of these columns, or of all without names.
    fn dictionary_bytes(&self, names: &[*const c_char]) -> Result<usize> {
        let raw = unsafe { &*ffi::aura_file_schema(self.file.raw_ptr()) };
        let mut sum = 0;
        for (i, c) in raw.columns[..raw.num_columns as usize].iter().enumerate() {
            let name = |p: *const c_char| unsafe { std::ffi::CStr::from_ptr(p) };
            let wanted = |n: &*const c_char| name(*n) == name(c.name.as_ptr());
            if c.phys_kind == ffi::AURA_KIND_STR && (names.is_empty() || names.iter().any(wanted)) {
                sum += self.file.str_dict(i)?.bytes().len();
            }
        }
        Ok(sum)
    }

    /// The results of a scan of these columns, block by block.
    fn scan_all(
        &self,
        names: &[*const c_char],
    ) -> Result<impl Iterator<Item = Result<Res>> + Send + 'static> {
        // The core decodes blocks ahead, two more than its threads: of large blocks (long texts, many columns) that
        // is held down to a few batches' worth, by what the first one takes, or one of the average text if that is more.
        let mut threads = self.threads;
        let total_blocks = self.file.num_blocks().max(1);
        if total_blocks <= 1 {
            threads = 1;
        }
        let mut first_res: Option<Res> = None;
        let mut reuse_scan: Option<Scan> = None;
        if threads > 1 {
            let mut probe = self.scan(names, 1)?;
            if let Some(first) = probe.next()? {
                let text = self.dictionary_bytes(names)? / total_blocks;
                let blocks = 8 * BATCH_BYTES / first.bytes().max(text).max(1);
                threads = threads.min(blocks.saturating_sub(2)).max(1);
                if threads == 1 {
                    first_res = Some(first);
                    reuse_scan = Some(probe);
                }
            } else {
                reuse_scan = Some(probe);
            }
        }
        let mut scan = match reuse_scan {
            Some(s) => s,
            None => self.scan(names, threads)?,
        };
        Ok(std::iter::from_fn(move || {
            if let Some(b) = first_res.take() {
                return Some(Ok(b));
            }
            scan.next().transpose()
        }))
    }
}

// ---- Port -----------------------------------------------------------------------------------------

/// The columns of an Aura file as its revert to Parquet gives them back: every batch goes through a Parquet file in
/// memory, written and read as the revert does it.
struct Reverted<'a> {
    blocks: Blocks<'a>,
    schema: SchemaRef,
    rows: u64,
}

/// `schema`'s Parquet file with `batches`, read back: its schema with the places of the metadata, and the batches.
fn parquet_trip(
    schema: &Schema,
    places: &Places,
    batches: Vec<RecordBatch>,
) -> Result<((SchemaRef, Places), Vec<RecordBatch>)> {
    // nobody asks this file for statistics
    let none = vec![usize::MAX; schema.fields().len()];
    let mut w = parquet_writer(Vec::new(), schema, places, Compression::UNCOMPRESSED, &none)?;
    let mut values = 0;
    for b in batches {
        write_batch(&mut w, b, &mut values)?;
    }
    let bytes = Bytes::from(w.into_inner().map_err(pq("finalize Parquet file"))?);
    let back = Source::open(&bytes)?;
    let batches = back.batches(None).collect::<Result<_>>()?;
    Ok(((back.schema.clone(), back.places.clone()), batches))
}

/// The rows of `batches` in groups for a [`parquet_trip`] each: of [`TRIP_ROWS`] rows, or about [`BATCH_BYTES`].
fn trips(batches: Stream<'_, RecordBatch>) -> Stream<'_, Vec<RecordBatch>> {
    let mut batches = batches.flat_map(|b| match b {
        Ok(b) => Box::new(pieces(b).map(Ok)) as Stream<RecordBatch>,
        Err(e) => Box::new(std::iter::once(Err(e))),
    });
    Box::new(std::iter::from_fn(move || {
        let (mut group, mut rows, mut bytes) = (Vec::new(), 0, 0);
        while rows < TRIP_ROWS && bytes < BATCH_BYTES {
            match batches.next() {
                Some(Ok(b)) => {
                    rows += b.num_rows();
                    bytes += value_bytes(&b);
                    group.push(b);
                }
                Some(Err(e)) => return Some(Err(e)),
                None => break,
            }
        }
        (!group.is_empty()).then_some(Ok(group))
    }))
}

/// Threads that do [`parquet_trip`]s, at most: a memory bound, each holds a few batches' worth.
const TRIPS: usize = 8;

impl Columns for Reverted<'_> {
    /// As many blocks as make a usual row group.
    type Part = Vec<RecordBatch>;

    fn rows(&self) -> u64 {
        self.rows
    }
    fn parts(&self, c: usize) -> Result<Stream<'_, Self::Part>> {
        Ok(trips(self.blocks.batches(Some(c))?))
    }
    fn arrays(&self, c: usize, part: Self::Part) -> Result<Vec<ArrayRef>> {
        let schema = Schema::new(vec![self.schema.field(c).clone()]);
        let (_, back) = parquet_trip(&schema, &Places::new(), part)?;
        Ok(back.iter().map(|b| b.column(0).clone()).collect())
    }
    fn workers(&self) -> usize {
        TRIPS
    }
    fn validity(&self, c: usize) -> Result<Stream<'_, ArrayRef>> {
        let blocks = self.blocks.batches(Some(c))?;
        Ok(Box::new(blocks.map(|b| Ok(b?.column(0).clone()))))
    }
    fn has_nulls(&self, _: usize) -> bool {
        false // not known
    }
}

/// What a port found its source to be.
pub(crate) struct Ported {
    /// The source's `ACAN2` hash.
    pub hash: [u8; 32],
    places: Places,
}

fn c_names<'n>(names: impl Iterator<Item = &'n String>) -> Result<Vec<CString>> {
    let nul = |n: &String| Error::custom(format!("column name {n:?} contains a NUL byte"));
    names
        .map(|n| CString::new(n.as_str()).map_err(|_| nul(n)))
        .collect()
}

/// The specs of columns of these types, whose names must outlive them.
fn specs<'t>(
    names: &[CString],
    types: impl Iterator<Item = &'t DataType>,
) -> Result<Vec<ffi::AuraColumnSpec>> {
    let spec = |(name, dt): (&CString, &DataType)| {
        Ok(ffi::AuraColumnSpec {
            name: name.as_ptr(),
            type_: dt_to_aura_logical(dt)?,
        })
    };
    names.iter().zip(types).map(spec).collect()
}

/// The recipe of a columnar source: in version 1 in the envelope's `recipe`, with the `ACAN1` hash; in version 2 in its
/// `exceptions`, which version 1 leaves empty, with the `ACAN2` hash.
const V1: u8 = 1;
const V2: u8 = 2;

/// The schema in the `recipe` of version 2, for the releases that know only version 1. `aura` 1.0.0 passes over an
/// attachment it cannot decode and then says `verified=true`, so it gets one it can decode, with a type that it
/// refuses by name.
fn notice_schema() -> Schema {
    let says = "ported by a later release of aura: revert this file with that one";
    let says = vec![Field::new(says, DataType::Null, true)];
    Schema::new(vec![Field::new(
        "notice",
        DataType::Struct(says.into()),
        true,
    )])
}

/// The metadata entries of a port that are known when the source is read: SHA-256, in hexadecimal.
const HASH_KEY: &str = "source.acan2_sha256";
const FILE_KEY: &str = "source.orig_sha256";

/// Write the table of `input` through a writer of `open`, with its attachment, up to the finish. The source is read
/// once, front to back; how its lists are stored follows from the nulls in them, so a source whose footer does not
/// say which there are, or says it wrong, may be read three times.
pub(crate) fn port_parquet<I: Input + ?Sized>(
    input: &I,
    name_hint: Option<&str>,
    open: &dyn Fn() -> Result<Writer>,
    (levels, book): (&[LevelColumn], bool),
    threads: usize,
) -> Result<(Writer, Ported)> {
    let tparquet = name_hint.is_some_and(|n| n.to_ascii_lowercase().ends_with(".tparquet"));
    let orig_fmt = if tparquet { "tparquet" } else { "parquet" };
    let front = Front::open(input)?;
    let src = &front.source;
    let schema = &src.schema;
    // what the caller stated is checked before the source is read
    Layout::new(schema, levels, book, &[])?;
    let mut seen = src.list_hints();
    let (mut w, lists, sha, bytes, hash) = loop {
        let lists = Layout::new(schema, levels, book, &seen)?;
        let mut w = open()?;
        w.set_metadata("source.kind", orig_fmt.as_bytes())?;
        w.set_metadata(HASH_KEY, &[b'0'; 64])?;
        w.set_metadata(FILE_KEY, &[b'0'; 64])?;
        if let Some(((sha, bytes), hash)) =
            port_rows(&front, lists.as_ref(), &seen, &mut w, threads)?
        {
            break (w, lists, sha, bytes, hash);
        }
        drop(w);
        seen.fill(0);
        for batch in src.batches(None) {
            let batch = batch?;
            for (seen, a) in seen.iter_mut().zip(batch.columns()) {
                *seen |= facts(a);
            }
        }
    };
    let hash = hash.finish(schema);

    let mut recipe = Vec::new();
    write_bytes(&mut recipe, orig_fmt.as_bytes());
    recipe.extend_from_slice(&sha);
    recipe.extend_from_slice(&bytes.to_le_bytes());
    let mut notice = recipe.clone();
    write_bytes(&mut notice, &serialize_arrow_schema_ipc(&notice_schema())?);
    write_bytes(&mut recipe, &serialize_arrow_schema_ipc(schema)?);
    write_extras(&mut recipe, lists.as_ref(), &src.places);
    let env = RevertEnvelope {
        source_kind: SourceKind::Columnar,
        outer_kind: OuterKind::None,
        canonical_only: true,
        payload_sha256: hash,
        payload_bytes: 0,
        outer_sha256: None,
        outer_bytes: None,
        inner_name: None,
        recipe: notice,
        exceptions: recipe,
    };
    w.update_metadata(HASH_KEY, hex_sha256(&hash).as_bytes())?;
    w.update_metadata(FILE_KEY, hex_sha256(&sha).as_bytes())?;
    w.add_attachment(REVERT_ATTACHMENT_NAME, AttachmentCodec::Auto, &env.encode())?;
    let places = front.source.places;
    Ok((w, Ported { hash, places }))
}

/// Write the rows of `front` and give what is known at its end; `None` when a list holds nulls of a kind that `seen`,
/// which its layout was made for, does not say.
fn port_rows<I: Input + ?Sized>(
    front: &Front<'_, I>,
    lists: Option<&Layout>,
    seen: &[u8],
    w: &mut Writer,
    threads: usize,
) -> Result<Option<(FileHash, ContentHash)>> {
    let schema = &front.source.schema;
    // the columns of a table, or the parent and the child columns of one with lists
    let all: Vec<usize> = (0..schema.fields().len()).collect();
    let (parents, children) = match lists {
        Some(l) => (l.parents(schema, &all), l.children(schema, &all)),
        None => {
            let fields = schema.fields().iter();
            let columns = fields.map(|f| (short_name(f.name()), f.data_type().clone()));
            (columns.collect(), vec![])
        }
    };
    let parent_names = c_names(parents.iter().map(|(n, _)| n))?;
    let child_names = c_names(children.iter().map(|(n, _)| n))?;
    let mut parent_specs = specs(&parent_names, parents.iter().map(|(_, dt)| dt))?;
    let child_specs = specs(&child_names, children.iter().map(|(_, dt)| dt))?;
    let plain = schema
        .fields()
        .iter()
        .filter(|f| item_of(f.data_type()).is_none());
    for (spec, f) in parent_specs.iter_mut().zip(plain) {
        spec.type_.dict_ordered = u8::from(f.dict_is_ordered() == Some(true));
    }
    let mut write = |batch: &RecordBatch| {
        let Some(lists) = lists else {
            let keep = Buffers::of(batch.columns())?;
            return w.write_arrays(&parent_specs, &arrays_in(&keep), batch.num_rows());
        };
        let (parents, counts, children) = lists.split(batch.columns())?;
        let (parents, children) = (Buffers::of(&parents)?, Buffers::of(&children)?);
        w.write_grouped(
            (&parent_specs, &arrays_in(&parents)),
            &counts,
            (&child_specs, &arrays_in(&children)),
        )
    };
    let wide = wide_schema(schema);
    write(&RecordBatch::new_empty(wide.clone()))?; // a table without rows has its columns all the same
    std::thread::scope(|s| {
        let spare = Spare::of(threads);
        let steps = spare.ahead(s, front.steps());
        for step in spare.ahead(s, hashed(steps, &wide)?) {
            let batch = match step? {
                Step::Rows(batch) => batch,
                Step::End(end) => return Ok(Some(end)),
            };
            for (a, seen) in batch.columns().iter().zip(seen) {
                // the layout asks for no more than this (`Layout::new`)
                let new = facts(a) & !seen;
                if new & NULL_STRUCTS != 0 || (new != 0 && *seen == 0) {
                    return Ok(None);
                }
            }
            write(&batch)?;
        }
        Err(Error::custom("the source ended early")) // its thread has panicked
    })
}

/// What [`check`] found.
pub(crate) struct Checked {
    /// The recorded hash, which the restored table has.
    pub hash: [u8; 32],
    pub rows: u64,
    /// Whether the source held against is byte for byte the file that was ported.
    pub same_file: bool,
}

/// Restore the table of a ported file as a revert to Parquet does, keeping nothing of it, and hold it to what the port
/// saved of its source: the hash, the schema and the places of the metadata keys. With `source` the restored rows are
/// compared with those of that file as well, one by one.
pub(crate) fn check(file: &File, source: Option<&Path>, threads: usize) -> Result<Checked> {
    let saved = saved_source(file)?.ok_or_else(|| {
        Error::custom(format!(
            "the file has no '{REVERT_ATTACHMENT_NAME}' attachment of a Parquet source"
        ))
    })?;
    let front = source.map(Front::open).transpose()?;
    if let Some(f) = &front {
        if !same_schema(&f.source.schema, &saved.schema) {
            return Err(Error::custom(
                "the source has another schema than the file that was ported",
            ));
        }
        if f.source.places != saved.places {
            return Err(Error::custom(
                "the source does not have its metadata keys where the file that was ported had them",
            ));
        }
    }
    if saved.version == V1 {
        check_acan1(file, &saved, threads)?;
    }
    let (back, _) = parquet_trip(&saved.schema, &saved.places, vec![])?;
    // one thread: a second one already decodes ahead of the Parquet files
    let blocks = Blocks::new(file, saved.schema.clone(), saved.lists, 1);
    let fields = Schema::new(saved.schema.fields().clone());
    let (rows, hash, of_source) = std::thread::scope(|s| {
        let spare = Spare::of(threads);
        let source = front.as_ref().map(|f| hashed(f.steps(), &blocks.wide));
        let source = source.transpose()?.map(|steps| spare.ahead(s, steps));
        let trip = |group| Ok(parquet_trip(&fields, &Places::new(), group)?.1);
        let back = spare.spread(s, TRIPS, trips(blocks.batches(None)?), trip);
        let back = back.flat_map(|group| match group {
            Ok(g) => Box::new(g.into_iter().map(|b| Ok(Step::Rows(b)))) as Stream<_>,
            Err(e) => Box::new(std::iter::once(Err(e))),
        });
        let back = Box::new(back.chain(std::iter::once(Ok(Step::End(())))));
        let back = hashed(back, &blocks.wide)?;
        let Some(source) = source else {
            return last(back).map(|(rows, (_, hash))| (rows, hash.finish(&saved.schema), None));
        };
        let compared = Compared::new(&saved.schema).run(back, source)?;
        let (rows, (_, hash), (of_source, theirs)) = compared;
        let hash = hash.finish(&saved.schema);
        if hash != theirs.finish(&saved.schema) {
            // the comparison names a row, and takes Arrow's word for what is equal; this does not
            return Err(Error::custom(
                "the source has other values than the restored table: their hashes differ",
            ));
        }
        Ok((rows, hash, Some(of_source)))
    })?;
    if !same_schema(&back.0, &saved.schema) || back.1 != saved.places {
        return Err(Error::custom(
            "the restored Parquet file has another schema, or metadata keys elsewhere, than the source",
        ));
    }
    if saved.version == V2 {
        held_to(&saved.hash, &hash)?;
    }
    Ok(Checked {
        hash: saved.hash,
        rows,
        same_file: of_source == Some(saved.source),
    })
}

/// The rows of `steps` and what comes after them.
pub(super) fn last<E>(steps: Stream<'_, Step<E>>) -> Result<(u64, E)> {
    let mut rows = 0;
    for step in steps {
        match step? {
            Step::Rows(b) => rows += b.num_rows() as u64,
            Step::End(e) => return Ok((rows, e)),
        }
    }
    Err(Error::custom("the table ended early")) // its thread has panicked
}

fn held_to(saved: &[u8; 32], got: &[u8; 32]) -> Result<()> {
    if saved == got {
        return Ok(());
    }
    Err(Error::custom(format!(
        "the restored table does not have the recorded hash: expected {}, got {}",
        hex_sha256(saved),
        hex_sha256(got)
    )))
}

/// Hold the table of a file of version 1 to its `ACAN1` hash, column by column.
fn check_acan1(file: &File, saved: &Saved, threads: usize) -> Result<()> {
    let table = Reverted {
        // one thread: a second one already decodes ahead of the hash
        blocks: Blocks::new(file, saved.schema.clone(), saved.lists.clone(), 1),
        schema: saved.schema.clone(),
        rows: file.parent_rows() as u64,
    };
    let hash = |rules| canonical_hash(&saved.schema, &table, rules, threads);
    let got = hash(Rules::Acan1)?;
    if got != saved.hash && Rules::differ(&saved.schema) && hash(Rules::Earlier)? == saved.hash {
        return Ok(());
    }
    held_to(&saved.hash, &got)
}

/// Check that the finished `.aura` file reverts to the table it was ported from: with the schema and the hash its
/// attachment holds, which are all a revert has.
pub(crate) fn verify_port(file: &File, p: &Ported, threads: usize) -> Result<()> {
    let places = saved_source(file)?.map(|s| s.places);
    let hash = check(file, None, threads)?.hash;
    held_to(&p.hash, &hash)?;
    if places.as_ref() != Some(&p.places) {
        return Err(Error::custom(
            "Parquet port write-side check: the metadata keys are not where the source has them",
        ));
    }
    Ok(())
}

/// The buffers of a wide array as the core's writer takes them, starting at row 0.
struct Buffers {
    values: Option<Buffer>,
    offsets: Option<Buffer>,
    validity: Option<Buffer>,
}

fn buffers(a: &ArrayRef) -> Result<Buffers> {
    let (values, offsets) = match a.data_type() {
        DataType::Null => (None, None),
        DataType::Boolean => (Some(a.as_boolean().values().sliced()), None),
        DataType::LargeUtf8 => {
            let v = a.as_string::<i64>();
            (
                Some(v.values().clone()),
                Some(v.offsets().inner().inner().clone()),
            )
        }
        DataType::LargeBinary => {
            let v = a.as_binary::<i64>();
            (
                Some(v.values().clone()),
                Some(v.offsets().inner().inner().clone()),
            )
        }
        dt => (Some(fixed_values(a, dt)?.0), None),
    };
    Ok(Buffers {
        values,
        offsets,
        validity: a.nulls().map(|n| n.inner().sliced()),
    })
}

fn arrays_in(columns: &[Buffers]) -> Vec<ffi::AuraArrayIn> {
    columns.iter().map(Buffers::array_in).collect()
}

impl Buffers {
    fn of(columns: &[ArrayRef]) -> Result<Vec<Self>> {
        columns.iter().map(buffers).collect()
    }

    fn array_in(&self) -> ffi::AuraArrayIn {
        let p = |b: &Option<Buffer>| b.as_ref().map_or(ptr::null(), |b| b.as_ptr());
        ffi::AuraArrayIn {
            values: p(&self.values) as *const c_void,
            offsets: p(&self.offsets) as *const c_void,
            validity: p(&self.validity),
            flags: if self.offsets.is_some() {
                ffi::AURA_IN_OFFSETS64
            } else {
                0
            },
            ..ffi::AuraArrayIn::EMPTY
        }
    }
}

// ---- Revert ---------------------------------------------------------------------------------------

/// What a port saved of its source in the attachment.
struct Saved {
    version: u8,
    schema: SchemaRef,
    lists: Option<Layout>,
    places: Places,
    /// `ACAN1` in version 1, `ACAN2` in version 2.
    hash: [u8; 32],
    /// SHA-256 and length of the source itself.
    source: FileHash,
}

/// What a restored Parquet file is held to: the hash of the source's table, and where its metadata keys were.
#[derive(Debug)]
pub(crate) struct Expected {
    version: u8,
    hash: [u8; 32],
    places: Places,
}

/// What the port saved, or `None` in a file that was not ported from a columnar format.
fn saved_source(file: &File) -> Result<Option<Saved>> {
    if file.attachment_info(REVERT_ATTACHMENT_NAME)?.is_none() {
        return Ok(None);
    }
    let env = RevertEnvelope::decode(&file.read_attachment(REVERT_ATTACHMENT_NAME)?)?;
    if env.source_kind != SourceKind::Columnar {
        return Ok(None);
    }
    let (version, recipe) = match env.exceptions.is_empty() {
        true => (V1, &env.recipe),
        false => (V2, &env.exceptions),
    };
    let mut pos = 0usize;
    read_bytes(recipe, &mut pos)?; // the format's name
    let sha = recipe.get(pos..).and_then(|r| r.first_chunk());
    let sha = *sha.ok_or_else(|| Error::custom("truncated source.revert attachment"))?;
    pos += 32;
    let bytes = read_u64_le(recipe, &mut pos)?;
    let schema = deserialize_arrow_schema_ipc(read_bytes(recipe, &mut pos)?)?;
    let (lists, places) = read_extras(&schema, recipe, &mut pos)?;
    Ok(Some(Saved {
        version,
        schema,
        lists,
        places,
        hash: env.payload_sha256,
        source: (sha, bytes),
    }))
}

/// Write the file's table as Parquet to `w`; what to hold it to, when the file has a hash.
pub(crate) fn write_parquet<W: Write + Send>(
    file: &File,
    w: W,
    opts: &RevertOptions,
    threads: usize,
) -> Result<Option<Expected>> {
    let codec = compression(opts.compression.as_deref())?;
    let (schema, lists, places, saved) = match saved_source(file)? {
        Some(s) => (s.schema, s.lists, s.places, Some((s.version, s.hash))),
        None => (table_schema(file)?, None, Places::new(), None),
    };
    let ahead = threads.saturating_sub(1).max(1); // this thread writes
    let blocks = Blocks::new(file, schema.clone(), lists, ahead);
    let mut pw = parquet_writer(w, &schema, &places, codec, &blocks.longest()?)?;
    let mut values = 0;
    each(threads, 0, blocks.batches(None)?, Ok, |b| {
        write_batch(&mut pw, b, &mut values)
    })?;
    pw.close().map_err(pq("finalize Parquet file"))?;
    Ok(saved.map(|(version, hash)| Expected {
        version,
        hash,
        places,
    }))
}

/// Read the written Parquet file back and hold it to what was saved of the source.
pub(crate) fn verify_parquet<I: Input + ?Sized>(
    written: &I,
    bytes_written: u64,
    expected: Option<Expected>,
    opts: &RevertOptions,
    threads: usize,
) -> Result<RevertReport> {
    let back = Front::open(written)?;
    let source = &back.source;
    let placed = expected.as_ref().is_some_and(|e| e.places == source.places);
    let version = expected.as_ref().map_or(V2, |e| e.version);
    let expected = expected.map(|e| e.hash);
    let got = if version == V1 {
        let hash = |rules| canonical_hash(&source.schema, source, rules, threads);
        let got = hash(Rules::Acan1)?;
        let earlier = expected.is_some_and(|e| e != got) && Rules::differ(&source.schema);
        let earlier = earlier.then(|| hash(Rules::Earlier)).transpose()?;
        earlier.filter(|h| expected == Some(*h)).unwrap_or(got)
    } else {
        let wide = wide_schema(&source.schema);
        let end = std::thread::scope(|s| {
            let steps = Spare::of(threads).ahead(s, back.steps());
            last(hashed(steps, &wide)?)
        });
        let (_, (_, hash)) = end?;
        hash.finish(&source.schema)
    };
    let verified = expected == Some(got) && placed;
    if let Some(expected) = expected.filter(|_| opts.verify && !verified) {
        if expected == got {
            return Err(Error::custom(
                "Parquet revert: the metadata keys are not where the source had them",
            ));
        }
        return Err(Error::custom(format!(
            "Parquet revert canonical hash mismatch: expected {}, got {}",
            hex_sha256(&expected),
            hex_sha256(&got)
        )));
    }
    Ok(RevertReport {
        source_kind: SourceKind::Columnar,
        outer_kind: OuterKind::None,
        sha256: got,
        bytes_written,
        outer_sha256: None,
        inner_name: None,
        verified,
    })
}

/// The Arrow schema of a file that does not carry its source's.
fn table_schema(file: &File) -> Result<SchemaRef> {
    let mut r = ptr::null_mut();
    let none: [u64; 0] = [];
    let mut opt = Blocks::options(&[], 1);
    opt.rows = none.as_ptr();
    check_last(unsafe { ffi::aura_read(file.raw_ptr(), &opt, &mut r) })?;
    let r = Res(OwnedAuraResult::new(r));
    let field = |col: &ffi::AuraArrayOut| {
        let name = unsafe { std::ffi::CStr::from_ptr(col.name) }.to_string_lossy();
        Ok(Field::new(name, aura_logical_to_dt(&col.type_)?, true))
    };
    let fields = r.columns().map(field).collect::<Result<Vec<_>>>()?;
    Ok(Arc::new(Schema::new(fields)))
}

/// The `ACAN1` hash of a Parquet file's table.
#[cfg(test)]
pub(super) fn acan1_of(file: &Bytes) -> [u8; 32] {
    let src = Source::open(file).unwrap();
    canonical_hash(&src.schema, &src, Rules::Acan1, 1).unwrap()
}

#[cfg(test)]
mod tests {
    use super::*;
    use arrow_array::{BooleanArray, Int64Array, StringArray};

    /// The hash as docs/port-revert.md spells it, over a whole table in memory.
    fn acan1_by_the_book(schema: &Schema, batches: &[RecordBatch]) -> [u8; 32] {
        let mut out = b"ACAN1".to_vec();
        let kv = |out: &mut Vec<u8>, m: &std::collections::HashMap<String, String>| {
            let mut pairs: Vec<_> = m.iter().collect();
            pairs.sort();
            out.extend((pairs.len() as u32).to_le_bytes());
            for s in pairs.iter().flat_map(|(k, v)| [k, v]) {
                out.extend((s.len() as u32).to_le_bytes());
                out.extend(s.as_bytes());
            }
        };
        let rows: usize = batches.iter().map(|b| b.num_rows()).sum();
        out.extend((schema.fields().len() as u32).to_le_bytes());
        out.extend((rows as u64).to_le_bytes());
        kv(&mut out, schema.metadata());
        for (c, f) in schema.fields().iter().enumerate() {
            let name = match f.data_type() {
                DataType::Int64 => "int64",
                DataType::Utf8 => "utf8",
                DataType::Boolean => "bool",
                _ => unreachable!(),
            };
            for s in [f.name().as_str(), name] {
                out.extend((s.len() as u32).to_le_bytes());
                out.extend(s.as_bytes());
            }
            out.push(f.is_nullable() as u8);
            kv(&mut out, f.metadata());
            let mut bitmap = vec![0u8; rows.div_ceil(8)];
            let mut values = Vec::new();
            let mut r = 0;
            for b in batches {
                let a = b.column(c);
                for i in 0..a.len() {
                    if a.is_valid(i) {
                        bitmap[r / 8] |= 1 << (r % 8);
                        if let Some(a) = a.as_any().downcast_ref::<Int64Array>() {
                            values.extend(a.value(i).to_le_bytes());
                        } else if let Some(a) = a.as_any().downcast_ref::<StringArray>() {
                            values.extend((a.value(i).len() as u64).to_le_bytes());
                            values.extend(a.value(i).as_bytes());
                        } else {
                            values.push(a.as_boolean().value(i) as u8);
                        }
                    }
                    r += 1;
                }
            }
            out.extend(bitmap);
            out.extend(values);
        }
        super::super::sha256_bytes(&out)
    }

    /// Row `r` is null in a column where `nulls` says so; the nulls may come late and between bytes of the bitmap.
    fn batches(schema: &SchemaRef, sizes: &[usize], nulls: fn(usize) -> bool) -> Vec<RecordBatch> {
        let mut at = 0;
        sizes
            .iter()
            .map(|&n| {
                let rows = at..at + n;
                at += n;
                let on = |r: usize| !nulls(r);
                let columns: Vec<ArrayRef> = vec![
                    Arc::new(Int64Array::from_iter_values(
                        rows.clone().map(|r| r as i64 * 7 - 3),
                    )),
                    Arc::new(
                        rows.clone()
                            .map(|r| on(r).then_some(r as i64))
                            .collect::<Int64Array>(),
                    ),
                    Arc::new(
                        rows.clone()
                            .map(|r| on(r).then(|| "x".repeat(r % 5)))
                            .collect::<StringArray>(),
                    ),
                    Arc::new(
                        rows.map(|r| on(r).then_some(r % 3 == 0))
                            .collect::<BooleanArray>(),
                    ),
                ];
                RecordBatch::try_new(schema.clone(), columns).unwrap()
            })
            .collect()
    }

    fn schema() -> SchemaRef {
        let meta = |k: &str| [(k.to_string(), "1".to_string()), ("a".into(), "é".into())].into();
        Arc::new(
            Schema::new(vec![
                Field::new("id", DataType::Int64, false).with_metadata(meta("unit")),
                Field::new("n", DataType::Int64, true),
                Field::new("s", DataType::Utf8, true),
                Field::new("b", DataType::Boolean, true),
            ])
            .with_metadata(meta("zeta")),
        )
    }

    fn parquet_of(batches: &[RecordBatch], props: Option<WriterProperties>) -> Bytes {
        let mut w = ArrowWriter::try_new(Vec::new(), batches[0].schema(), props).unwrap();
        for b in batches {
            w.write(b).unwrap();
            w.flush().unwrap();
        }
        w.into_inner().unwrap().into()
    }

    #[test]
    fn passes_over_a_column_give_the_hash_of_the_whole_table() {
        let schema = schema();
        let nulls: [fn(usize) -> bool; 4] = [|_| false, |r| r % 3 == 1, |r| r == 80_010, |_| true];
        for sizes in [&[0][..], &[1], &[8], &[13, 70_001, 5, 10_000]] {
            for nulls in nulls {
                let data = batches(&schema, sizes, nulls);
                let want = acan1_by_the_book(&schema, &data);
                for stats in [EnabledStatistics::None, EnabledStatistics::Page] {
                    // without statistics nothing says that a column has nulls before the first one is met
                    let props = WriterProperties::builder().set_statistics_enabled(stats);
                    let file = parquet_of(&data, Some(props.build()));
                    let src = Source::open(&file).unwrap();
                    for threads in [1, 2, 5] {
                        let got = canonical_hash(&src.schema, &src, Rules::Acan1, threads).unwrap();
                        assert_eq!(
                            hex_sha256(&got),
                            hex_sha256(&want),
                            "{sizes:?}, {threads} threads"
                        );
                    }
                }
            }
        }
    }

    fn ported(batch: &RecordBatch) -> (File, Ported) {
        let open = || Writer::open_memory(&crate::WriteOptions::new());
        let src = parquet_of(std::slice::from_ref(batch), None);
        let (w, p) = port_parquet(&src, None, &open, (&[], false), 1).unwrap();
        (File::from_bytes(w.finish_into_vec().unwrap()).unwrap(), p)
    }

    /// The rows of a batch came from the average of the row group: here 32,000 rows, and so all of the long texts at
    /// once, and of a dictionary the average did not say more
    #[test]
    fn a_batch_is_as_small_as_the_longest_texts_ask() {
        let schema = Schema::new(vec![Field::new("s", DataType::Utf8, false)]);
        let batch = |texts: Vec<String>| {
            let s: ArrayRef = Arc::new(StringArray::from(texts));
            RecordBatch::try_new(Arc::new(schema.clone()), vec![s]).unwrap()
        };
        let text = |i: usize| format!("{i:06}").repeat(5_000);
        // long texts behind short ones, all different; few of them, again and again
        let long = (0..100_000).map(|i| if i < 97_000 { String::new() } else { text(i) });
        let same = (0..20_000).map(|i| {
            if i < 15_000 {
                String::new()
            } else {
                text(i % 5)
            }
        });
        for (texts, dictionary) in [(long.collect::<Vec<_>>(), false), (same.collect(), true)] {
            let props = WriterProperties::builder()
                .set_dictionary_enabled(dictionary)
                .set_compression(Compression::SNAPPY)
                .set_write_batch_size(64)
                .build();
            let file = parquet_of(&[batch(texts.clone())], Some(props));
            let src = Source::open(&file).unwrap();
            let mut read = Vec::new();
            for b in src.batches(None) {
                let b = b.unwrap();
                let text = text_bytes(b.column(0));
                assert!(
                    text <= BATCH_BYTES + (2 << 20),
                    "{} rows, {text} bytes",
                    b.num_rows()
                );
                read.extend(
                    b.column(0)
                        .as_string::<i64>()
                        .iter()
                        .map(|s| s.unwrap().len()),
                );
            }
            assert!(
                read.iter().zip(&texts).all(|(n, t)| *n == t.len()) && read.len() == texts.len()
            );
        }
    }

    /// The check held the file's columns to the schema and the hash in memory and never looked at its attachment
    #[test]
    fn a_port_is_checked_with_what_its_attachment_says() {
        let batch = batches(&schema(), &[100], |r| r % 3 == 0).remove(0);
        let other = Schema::clone(&schema()).with_metadata([("a".into(), "b".into())].into());
        let other = RecordBatch::try_new(Arc::new(other), batch.columns().to_vec()).unwrap();
        let ((file, p), (file2, p2)) = (ported(&batch), ported(&other));
        verify_port(&file, &p, 1).unwrap();
        // the same rows, another saved schema and hash
        let e = verify_port(&file, &p2, 1).unwrap_err().to_string();
        assert!(e.contains("does not have the recorded hash"), "{e}");
        verify_port(&file2, &p2, 1).unwrap();
    }

    /// A file whose hash follows the earlier reading reverts, one with any other hash does not
    #[test]
    fn the_earlier_hashes_are_taken_where_they_differ() {
        let large: arrow_array::LargeStringArray = vec!["a", "b"].into();
        let keys = arrow_array::Int32Array::from(vec![0, 1, 1, 0]);
        let dict = arrow_array::DictionaryArray::new(keys, Arc::new(large));
        let columns: [ArrayRef; 2] = [Arc::new(dict), Arc::new(arrow_array::NullArray::new(4))];
        for c in columns {
            let batch = RecordBatch::try_from_iter_with_nullable([("c", c, true)]).unwrap();
            let file = parquet_of(&[batch], None);
            let src = Source::open(&file).unwrap();
            let hash = |rules| canonical_hash(&src.schema, &src, rules, 1).unwrap();
            let (now, earlier) = (hash(Rules::Acan1), hash(Rules::Earlier));
            assert_ne!(now, earlier);
            let opts = RevertOptions::default();
            let places = &src.places;
            let held_to = |hash| {
                let (version, places) = (V1, places.clone());
                Some(Expected {
                    version,
                    hash,
                    places,
                })
            };
            for h in [now, earlier] {
                let rep = verify_parquet(&file, 0, held_to(h), &opts, 1).unwrap();
                assert!(rep.verified && rep.sha256 == h);
            }
            assert!(verify_parquet(&file, 0, held_to([7; 32]), &opts, 1).is_err());
        }
    }

    /// Lists in the hash: per list the number of its items, then the items as a column of their own
    #[test]
    fn lists_hash_as_the_book_says() {
        use arrow_array::builder::{Int64Builder, ListBuilder};
        let item = Field::new("i", DataType::Int64, true)
            .with_metadata([("m".to_string(), "2".to_string())].into());
        let mut list = ListBuilder::new(Int64Builder::new()).with_field(item.clone());
        let data = [
            Some(vec![Some(7), None, Some(-1)]),
            None,
            Some(vec![]),
            Some((0..9).map(Some).collect()),
        ];
        for l in &data {
            if let Some(items) = l {
                items
                    .iter()
                    .for_each(|v: &Option<i64>| list.values().append_option(*v));
            }
            list.append(l.is_some());
        }
        let field = Field::new("l", DataType::List(Arc::new(item)), true);
        let schema = Arc::new(Schema::new(vec![field]));
        let batch = RecordBatch::try_new(schema.clone(), vec![Arc::new(list.finish())]).unwrap();

        let mut out = b"ACAN1".to_vec();
        out.extend(1u32.to_le_bytes());
        out.extend(4u64.to_le_bytes());
        out.extend(0u32.to_le_bytes()); // the schema's metadata
        for s in ["l", "list<i: int64>"] {
            out.extend((s.len() as u32).to_le_bytes());
            out.extend(s.as_bytes());
        }
        out.push(1);
        out.extend(0u32.to_le_bytes()); // the field's metadata, then the item's
        out.extend(1u32.to_le_bytes());
        for s in ["m", "2"] {
            out.extend(1u32.to_le_bytes());
            out.extend(s.as_bytes());
        }
        out.push(0b1101);
        for items in data.iter().flatten() {
            out.extend((items.len() as u64).to_le_bytes());
            let mut bits = vec![0u8; items.len().div_ceil(8)];
            for (i, _) in items.iter().enumerate().filter(|(_, v)| v.is_some()) {
                bits[i / 8] |= 1 << (i % 8);
            }
            out.extend(bits);
            out.extend(items.iter().flatten().flat_map(|v: &i64| v.to_le_bytes()));
        }
        let want = super::super::sha256_bytes(&out);
        let file = parquet_of(&[batch], None);
        let src = Source::open(&file).unwrap();
        for threads in [1, 3] {
            let got = canonical_hash(&src.schema, &src, Rules::Acan1, threads).unwrap();
            assert_eq!(hex_sha256(&got), hex_sha256(&want));
        }
    }

    /// A field of a struct item is hashed as a column of the list's valid structs: one bitmap and the values, however
    /// the null structs between them lie
    #[test]
    fn null_structs_between_valid_ones_hash_as_the_book_says() {
        use arrow_array::{LargeListArray, StructArray};
        // list 0: (1, "a"), null, (null, "bc"), (3, null), null; list 1: null; list 2: nine of (row, "") but row 4 null
        let valid = [true, false, true, true, false, false];
        let valid = valid.into_iter().chain((0..9).map(|i| i != 4));
        let x = [Some(1i64), None, None, Some(3), None, None].into_iter();
        let x: Int64Array = x.chain((0..9).map(|i| (i != 4).then_some(i))).collect();
        let y = [Some("a"), None, Some("bc"), None, None, None].into_iter();
        let y: StringArray = y.chain((0..9).map(|i| (i != 4).then_some(""))).collect();
        let fields = arrow_schema::Fields::from(vec![
            Field::new("x", DataType::Int64, true),
            Field::new("y", DataType::Utf8, true),
        ]);
        let columns: Vec<ArrayRef> = vec![Arc::new(x), Arc::new(y)];
        let structs = StructArray::new(fields, columns, Some(valid.collect()));
        let item = Field::new("item", structs.data_type().clone(), true);
        let offsets = OffsetBuffer::from_lengths([5, 1, 9]);
        let list = LargeListArray::new(Arc::new(item), offsets, Arc::new(structs), None);
        let batch = RecordBatch::try_from_iter([("l", Arc::new(list) as ArrayRef)]).unwrap();

        let mut out = b"ACAN1".to_vec();
        out.extend(1u32.to_le_bytes());
        out.extend(3u64.to_le_bytes());
        out.extend(0u32.to_le_bytes()); // the schema's metadata
        for s in ["l", "large_list<item: struct<x: int64, y: utf8>>"] {
            out.extend((s.len() as u32).to_le_bytes());
            out.extend(s.as_bytes());
        }
        out.push(0); // not nullable
        out.extend([0; 4 * 4]); // no metadata: the column, the item, x and y
        out.push(0b111);
        let text = |out: &mut Vec<u8>, s: &str| {
            out.extend((s.len() as u64).to_le_bytes());
            out.extend(s.as_bytes());
        };
        out.extend(5u64.to_le_bytes());
        out.push(0b01101); // the structs
        out.push(0b101); // x of the three valid ones
        out.extend([1i64, 3].iter().flat_map(|v| v.to_le_bytes()));
        out.push(0b011); // y of them
        text(&mut out, "a");
        text(&mut out, "bc");
        out.extend(1u64.to_le_bytes());
        out.push(0); // one null struct: the fields have no rows
        out.extend(9u64.to_le_bytes());
        out.extend([0b1110_1111, 1]);
        out.push(0xff); // x of the eight valid ones
        out.extend(
            [0i64, 1, 2, 3, 5, 6, 7, 8]
                .iter()
                .flat_map(|v| v.to_le_bytes()),
        );
        out.push(0xff);
        (0..8).for_each(|_| text(&mut out, ""));

        let file = parquet_of(&[batch], None);
        let src = Source::open(&file).unwrap();
        let got = canonical_hash(&src.schema, &src, Rules::Acan1, 1).unwrap();
        let want = super::super::sha256_bytes(&out);
        assert_eq!(hex_sha256(&got), hex_sha256(&want));
    }

    /// What follows the schema in the recipe is read from a file nobody vouches for
    #[test]
    fn damaged_places_are_an_error() {
        let meta = ["a", "b", "c"].map(|k| (k.to_string(), "1".to_string()));
        let schema = Schema::new(vec![Field::new("x", DataType::Int64, true)]);
        let schema = schema.with_metadata(meta.into());
        let places = Places::from([
            ("a".into(), Place::Footer),
            ("b".into(), Place::Schema),
            ("c".into(), Place::Differs("2".into())),
        ]);
        let write = |places: &Places| {
            let mut recipe = Vec::new();
            write_extras(&mut recipe, None, places);
            recipe
        };
        let read = |recipe: &[u8]| read_extras(&schema, recipe, &mut 0).map(|r| r.1);
        assert!(write(&Places::new()).is_empty());
        assert_eq!(read(&[]).unwrap(), Places::new());
        let recipe = write(&places);
        assert_eq!(read(&recipe).unwrap(), places);
        for cut in 1..recipe.len() {
            // one zero alone says that there are no list columns
            assert!(cut == 1 || read(&recipe[..cut]).is_err(), "cut at {cut}");
        }
        assert!(read(&[&recipe[..], b"x"].concat()).is_err());
        assert!(read(&write(&[("d".to_string(), Place::Footer)].into())).is_err());
        for at in 0..recipe.len() {
            for bit in 0..8 {
                let mut damaged = recipe.clone();
                damaged[at] ^= 1 << bit;
                let _ = read(&damaged); // another place at most, never a panic
            }
        }
    }

    /// The saved schema is a claim of the file: a column read as a type it was not stored in would run past its buffer
    #[test]
    fn a_saved_schema_that_is_not_the_files_is_refused() {
        let stored = Schema::new(vec![Field::new("a", DataType::Boolean, true)]);
        let one = Field::new("a", DataType::Int64, true);
        let claims = [
            vec![one.clone()],
            vec![],
            vec![Field::new("a", DataType::Boolean, true), one],
        ];
        for claim in claims {
            let mut recipe = Vec::new();
            write_bytes(&mut recipe, b"parquet");
            recipe.extend([0; 40]);
            write_bytes(
                &mut recipe,
                &serialize_arrow_schema_ipc(&Schema::new(claim)).unwrap(),
            );
            let env = RevertEnvelope {
                source_kind: SourceKind::Columnar,
                outer_kind: OuterKind::None,
                canonical_only: true,
                payload_sha256: [0; 32],
                payload_bytes: 0,
                outer_sha256: None,
                outer_bytes: None,
                inner_name: None,
                recipe: Vec::new(),
                exceptions: recipe,
            };
            let col = crate::Column::Bool(vec![true; 1000]);
            let batch = crate::Batch::new(vec![(stored.field(0).name().clone(), col)]).unwrap();
            let opts = crate::WriteOptions::new().attachment(
                REVERT_ATTACHMENT_NAME,
                AttachmentCodec::Raw,
                env.encode(),
            );
            let mut w = Writer::open_memory(&opts).unwrap();
            w.write_batch(&batch).unwrap();
            let file = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
            let e = write_parquet(&file, Vec::new(), &RevertOptions::default(), 1).unwrap_err();
            assert!(
                e.to_string().contains("schema saved in 'source.revert'"),
                "{e}"
            );
        }
    }
}
