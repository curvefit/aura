use std::ffi::CString;
use std::os::raw::{c_char, c_int, c_void};
use std::path::{Path, PathBuf};
use std::ptr;

use crate::batch::{Batch, BatchColumn, Column};
use crate::error::{check, last, Error, ErrorKind, Result};
use crate::ffi;
use crate::schema::{fixed_name, Axis, Profile, Schema};
use crate::util::path_cstring;

/// The file a file writer replaces at [`Writer::finish`] (the core writes a temporary file beside it until then).
struct Target {
    dest: PathBuf,
}

/// Most metadata entries per file.
pub const MAX_METADATA: usize = ffi::AURA_MAX_META;
/// Most optional named attachments per file.
pub const MAX_ATTACHMENTS: usize = ffi::AURA_MAX_ATTACHMENTS;
/// Longest metadata key, in bytes.
pub const MAX_METADATA_KEY: usize = 4096;
/// Largest metadata value, in bytes (64 MiB).
pub const MAX_METADATA_VALUE: usize = 1 << 26;

/// Compression codec for an optional named attachment ([`Writer::add_attachment`]).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AttachmentCodec {
    /// Store attachment bytes verbatim.
    Raw,
    /// Compress with Aura's native chunked rANS lane coder.
    Rans,
    /// Choose the smaller of [`AttachmentCodec::Raw`] and [`AttachmentCodec::Rans`].
    Auto,
}

impl AttachmentCodec {
    fn code(self) -> u8 {
        match self {
            AttachmentCodec::Raw => ffi::AURA_ATTACH_RAW,
            AttachmentCodec::Rans => ffi::AURA_ATTACH_RANS,
            AttachmentCodec::Auto => ffi::AURA_ATTACH_AUTO,
        }
    }
}

/// Largest block size the format accepts.
const MAX_BLOCK_ROWS: u32 = 1 << 24;

/// Streaming writer for `.aura` files or in-memory buffers.
///
/// A file writer writes a hidden temporary file in the target's directory, which the core syncs to the
/// disk and renames onto the target in [`Writer::finish`], so the target is either left as it was or
/// replaced by a complete file. A writer that is dropped without `finish`, or whose `finish` fails, removes
/// its temporary file (the core does both).
pub struct Writer {
    ptr: *mut ffi::AuraWriter,
    target: Option<Target>,
    meta_count: usize,
    started: bool,
    /// A writer from [`Writer::open`]: the core decides how columns are stored; opened at the first batch.
    typed: Option<Typed>,
}

/// What a typed writer needs before the core writer exists (it is opened at the first batch).
struct Typed {
    opts: WriteOptions,
    meta: Vec<(CString, Vec<u8>)>,
    attachments: Vec<(CString, u8, Vec<u8>)>,
    one_batch: bool,
}

unsafe impl Send for Writer {}

fn check_writer_schema(schema: &Schema) -> Result<()> {
    if schema.raw.block_target > MAX_BLOCK_ROWS {
        return Err(Error::schema(format!(
            "block size {} is too large (max {MAX_BLOCK_ROWS} rows)",
            schema.raw.block_target
        )));
    }
    Ok(())
}

impl Writer {
    /// Writer for the file at `path`. An existing file is replaced only when [`Writer::finish`]
    /// succeeds.
    pub fn create(path: impl AsRef<Path>, schema: &Schema) -> Result<Self> {
        check_writer_schema(schema)?;
        let dest = path.as_ref();
        let cpath = path_cstring(dest)?;
        let mut ptr = ptr::null_mut();
        let rc = unsafe { ffi::aura_writer_open_file(&mut ptr, cpath.as_ptr(), &*schema.raw) };
        if rc == ffi::AURA_ERR_IO {
            return Err(last(rc).with_path(dest));
        }
        check(rc)?;
        Ok(Self {
            ptr,
            meta_count: 0,
            started: false,
            typed: None,
            target: Some(Target {
                dest: dest.to_path_buf(),
            }),
        })
    }

    /// Writer into memory; get the bytes with [`Writer::finish_into_vec`].
    pub fn create_memory(schema: &Schema) -> Result<Self> {
        check_writer_schema(schema)?;
        let mut ptr = ptr::null_mut();
        check(unsafe { ffi::aura_writer_open_buf(&mut ptr, &*schema.raw) })?;
        Ok(Self {
            ptr,
            target: None,
            meta_count: 0,
            started: false,
            typed: None,
        })
    }

    /// Writer for the file at `path` that leaves every storage decision to the core: batches are flat
    /// tables of typed columns, and how each column is stored (decimal scale, exceptions, nulls, the time
    /// column, the column order, the predictors) is chosen from the first rows, so the file is the one the
    /// Python binding writes for the same data. A [`Column::Float64`] with a decimal scale (not
    /// [`RAW_FLOAT_SCALE`](crate::RAW_FLOAT_SCALE)) states that scale; values off it are kept exactly.
    pub fn open(path: impl AsRef<Path>, opts: &WriteOptions) -> Result<Self> {
        Ok(Self {
            ptr: ptr::null_mut(),
            meta_count: 0,
            started: false,
            typed: Some(Typed::new(opts)),
            target: Some(Target {
                dest: path.as_ref().to_path_buf(),
            }),
        })
    }

    /// [`Writer::open`] into memory; get the bytes with [`Writer::finish_into_vec`].
    pub fn open_memory(opts: &WriteOptions) -> Result<Self> {
        Ok(Self {
            ptr: ptr::null_mut(),
            meta_count: 0,
            started: false,
            typed: Some(Typed::new(opts)),
            target: None,
        })
    }

    /// `check` for calls that write: an I/O error carries the core's text (it names the file and the
    /// system's reason).
    fn check_io(&self, rc: c_int) -> Result<()> {
        if rc == ffi::AURA_ERR_IO {
            if let Some(t) = &self.target {
                return Err(last(rc).with_path(&t.dest));
            }
        }
        check(rc)
    }

    /// Add a user metadata entry (read back with [`File::metadata`](crate::File::metadata)).
    ///
    /// Metadata lives in the file header, so it must be set before the first
    /// [`Writer::write_batch`]. Limits: at most [`MAX_METADATA`] entries per file, keys of 1 to
    /// [`MAX_METADATA_KEY`] bytes without NUL, values of at most [`MAX_METADATA_VALUE`] bytes. Setting a
    /// key twice stores both entries; readers see the later value.
    pub fn set_metadata(&mut self, key: &str, value: &[u8]) -> Result<()> {
        if self.started {
            return Err(Error::custom(
                "metadata must be set before the first write_batch (it is part of the file header)",
            ));
        }
        if self.meta_count >= MAX_METADATA {
            return Err(Error::custom(format!(
                "too many metadata entries (max {MAX_METADATA})"
            )));
        }
        if key.is_empty() || key.len() > MAX_METADATA_KEY {
            return Err(Error::custom(format!(
                "metadata key must be 1 to {MAX_METADATA_KEY} bytes, got {}",
                key.len()
            )));
        }
        if value.len() > MAX_METADATA_VALUE {
            return Err(Error::custom(format!(
                "metadata value for '{key}' is {} bytes (max {MAX_METADATA_VALUE})",
                value.len()
            )));
        }
        let ckey = CString::new(key)
            .map_err(|_| Error::custom(format!("metadata key {key:?} contains a NUL byte")))?;
        if let Some(t) = &mut self.typed {
            t.meta.push((ckey, value.to_vec()));
            self.meta_count += 1;
            return Ok(());
        }
        check(unsafe {
            ffi::aura_writer_set_meta(
                self.ptr,
                ckey.as_ptr(),
                value.as_ptr(),
                value.len() as u32, /* <= MAX_METADATA_VALUE */
            )
        })?;
        self.meta_count += 1;
        Ok(())
    }

    /// Replace the value of a metadata entry by one of the same length, any time before [`Writer::finish`]:
    /// for a value that is known only when the rows are written, such as a hash of them. The file is the one
    /// that [`Writer::set_metadata`] with the new value gives; what a killed writer leaves has the old one.
    pub fn update_metadata(&mut self, key: &str, value: &[u8]) -> Result<()> {
        let bad = || {
            Error::custom(format!(
                "no metadata entry '{key}' with a value of {} bytes to replace",
                value.len()
            ))
        };
        let ckey = CString::new(key).map_err(|_| bad())?;
        if let Some(t) = self.typed.as_mut().filter(|_| self.ptr.is_null()) {
            let entry = t.meta.iter_mut().rev().find(|(k, _)| *k == ckey);
            let (_, old) = entry
                .filter(|(_, v)| v.len() == value.len())
                .ok_or_else(bad)?;
            old.copy_from_slice(value);
            return Ok(());
        }
        let len = u32::try_from(value.len()).map_err(|_| bad())?;
        let rc =
            unsafe { ffi::aura_writer_update_meta(self.ptr, ckey.as_ptr(), value.as_ptr(), len) };
        match rc {
            ffi::AURA_ERR_ARGS => Err(bad()),
            rc => self.check_io(rc),
        }
    }

    /// Attach a named optional payload (skipped by normal readers) before [`Writer::finish`].
    ///
    /// May be called before or after writing batches. Names must be unique UTF-8 strings of 1 to 63
    /// bytes without NUL; at most [`MAX_ATTACHMENTS`] entries per file.
    pub fn add_attachment(
        &mut self,
        name: &str,
        codec: AttachmentCodec,
        data: &[u8],
    ) -> Result<()> {
        if name.is_empty() || name.len() >= ffi::AURA_MAX_NAME {
            return Err(Error::custom(format!(
                "attachment name must be 1 to {} bytes, got {}",
                ffi::AURA_MAX_NAME - 1,
                name.len()
            )));
        }
        let cname = CString::new(name)
            .map_err(|_| Error::custom(format!("attachment name '{name}' contains a NUL byte")))?;
        if let Some(t) = &mut self.typed {
            if self.ptr.is_null() {
                if t.attachments.iter().any(|(n, _, _)| n == &cname) {
                    return Err(Error::custom(format!("duplicate attachment name '{name}'")));
                }
                if t.attachments.len() >= MAX_ATTACHMENTS {
                    return Err(Error::custom(format!(
                        "too many attachments (max {MAX_ATTACHMENTS})"
                    )));
                }
                t.attachments.push((cname, codec.code(), data.to_vec()));
                return Ok(());
            }
        }
        let ptr = if data.is_empty() {
            ptr::null()
        } else {
            data.as_ptr()
        };
        check(unsafe {
            ffi::aura_writer_add_attachment(
                self.ptr,
                cname.as_ptr(),
                codec.code(),
                ptr,
                data.len() as i64,
            )
        })
    }

    /// Intern `strings` into the dictionary of string column `column_idx` and return their file-wide ids.
    fn intern<S: AsRef<[u8]>>(&mut self, column_idx: usize, strings: &[S]) -> Result<Vec<i32>> {
        let total: usize = strings.iter().map(|s| s.as_ref().len()).sum();
        let mut bytes = Vec::with_capacity(total);
        let mut offsets = Vec::with_capacity(strings.len() + 1);
        offsets.push(0i64);
        for s in strings {
            bytes.extend_from_slice(s.as_ref());
            offsets.push(bytes.len() as i64);
        }
        let mut ids = vec![0i32; strings.len()];
        check(unsafe {
            ffi::aura_writer_intern(
                self.ptr,
                column_idx as u32,
                bytes.as_ptr(),
                offsets.as_ptr(),
                strings.len() as i64,
                ids.as_mut_ptr(),
            )
        })?;
        Ok(ids)
    }

    /// The writer's current schema (the core fills in automatic predictor choices at the first batch).
    fn raw_schema(&self) -> &ffi::AuraSchema {
        unsafe { &*ffi::aura_writer_schema(self.ptr) }
    }

    /// Match the batch's columns to the schema's columns by name and check each one against its column:
    /// axis, kind, scale, row count, null mask and string ids. Returns the columns in column order.
    fn match_batch<'b>(&self, batch: &'b Batch) -> Result<Vec<&'b BatchColumn>> {
        let s = self.raw_schema();
        let ncolumns = (s.num_columns as usize).min(ffi::AURA_MAX_COLUMNS);
        let names: Vec<&str> = (0..ncolumns)
            .map(|i| fixed_name(&s.columns[i].name))
            .collect();

        let mut by_column: Vec<Option<&BatchColumn>> = vec![None; ncolumns];
        for bc in batch.columns() {
            let idx = names.iter().position(|n| *n == bc.name()).ok_or_else(|| {
                Error::custom(format!(
                    "batch column '{}' is not in the schema (schema columns: {})",
                    bc.name(),
                    names.join(", ")
                ))
            })?;
            if by_column[idx].is_some() {
                return Err(Error::custom(format!(
                    "batch has column '{}' twice",
                    bc.name()
                )));
            }
            by_column[idx] = Some(bc);
        }
        let missing: Vec<&str> = (0..ncolumns)
            .filter(|&i| by_column[i].is_none())
            .map(|i| names[i])
            .collect();
        if !missing.is_empty() {
            return Err(Error::custom(format!(
                "batch is missing schema column{} {}",
                if missing.len() > 1 { "s" } else { "" },
                missing
                    .iter()
                    .map(|n| format!("'{n}'"))
                    .collect::<Vec<_>>()
                    .join(", ")
            )));
        }

        /* Child groups: same names in the same order as the schema */
        let ngroups = (s.num_groups as usize).min(ffi::AURA_MAX_GROUPS);
        let schema_groups: Vec<&str> = (0..ngroups)
            .map(|g| fixed_name(&s.group_names[g]))
            .collect();
        let batch_groups: Vec<&str> = batch.groups().iter().map(|g| g.name()).collect();
        if schema_groups != batch_groups {
            return Err(Error::custom(format!(
                "batch groups [{}] do not match the schema groups [{}]",
                batch_groups.join(", "),
                schema_groups.join(", ")
            )));
        }
        let mut child_sum: usize = 0;
        for g in batch.groups() {
            if g.counts().len() != batch.parent_rows() {
                return Err(Error::custom(format!(
                    "group '{}' has {} counts, the batch has {} parent rows",
                    g.name(),
                    g.counts().len(),
                    batch.parent_rows()
                )));
            }
            for &c in g.counts() {
                let c = usize::try_from(c).map_err(|_| {
                    Error::custom(format!("group '{}': negative count {c}", g.name()))
                })?;
                child_sum = child_sum
                    .checked_add(c)
                    .ok_or_else(|| Error::custom("group counts overflow"))?;
            }
        }
        if child_sum != batch.child_rows() {
            return Err(Error::custom(format!(
                "group counts add up to {child_sum}, the batch has {} child rows",
                batch.child_rows()
            )));
        }

        let mut out = Vec::with_capacity(ncolumns);
        for (i, bc) in by_column.into_iter().enumerate() {
            let bc = bc.expect("every column matched above");
            let sl = &s.columns[i];
            let name = names[i];
            let axis = if sl.axis == 0 {
                Axis::Parent
            } else {
                Axis::Child
            };
            if bc.axis() != axis {
                return Err(Error::custom(format!(
                    "column '{name}' is a {} column in the schema but a {} column in the batch",
                    axis_word(axis),
                    axis_word(bc.axis())
                )));
            }
            let rows = batch.rows(axis);
            if bc.data().len() != rows {
                return Err(Error::custom(format!(
                    "column '{name}' has {} rows, the batch has {rows} {} rows",
                    bc.data().len(),
                    axis_word(axis)
                )));
            }
            if let Column::Fixed128 { .. } = bc.data() {
                return Err(crate::batch::fixed128_unwritable(name));
            }
            let kind_ok = match (sl.phys_kind, bc.data()) {
                (ffi::AURA_KIND_INT64, Column::Int64(_)) => sl.scale == 0,
                (ffi::AURA_KIND_INT64, Column::Fixed64 { scale, .. }) => *scale == sl.scale,
                (ffi::AURA_KIND_FLOAT64, Column::Float64 { scale, .. }) => *scale == sl.scale,
                (ffi::AURA_KIND_BOOL, Column::Bool(_)) => true,
                (ffi::AURA_KIND_BYTES16, Column::Bytes16(_)) => true,
                (ffi::AURA_KIND_STR, Column::Str { .. } | Column::Binary { .. }) => true,
                _ => false,
            };
            if !kind_ok {
                return Err(Error::custom(format!(
                    "column '{name}': the schema expects {}, the batch has {}",
                    expected_variant(sl),
                    bc.data().variant_name()
                )));
            }
            let nullable = sl.column_flags & ffi::AURA_COL_NULLABLE != 0;
            if let Some(n) = bc.nulls() {
                if !nullable {
                    return Err(Error::custom(format!(
                        "column '{name}' has a null mask but is not nullable in the schema \
                         (use Col::nullable)"
                    )));
                }
                if n.len() != rows {
                    return Err(Error::custom(format!(
                        "null mask of column '{name}' has {} entries, the column has {rows} rows",
                        n.len()
                    )));
                }
            }
            if let Column::Float64 { values, scale } = bc.data() {
                // with exceptions every value is kept bit for bit, so there is nothing to refuse
                if *scale != crate::RAW_FLOAT_SCALE
                    && sl.column_flags & ffi::AURA_COL_EXCEPTIONS == 0
                {
                    check_float_column(name, values, bc.nulls(), *scale)?;
                }
            }
            if s.key_mode == ffi::AURA_KEY_GROUP_PRICE && sl.axis == 1 {
                let first_state =
                    (0..ncolumns).find(|&j| s.columns[j].pred_op == ffi::AURA_OP_STATE) == Some(i);
                let bad = match (sl.pred_op, bc.data()) {
                    (ffi::AURA_OP_LADDER, d) => d
                        .as_i64()
                        .and_then(|v| v.iter().position(|&x| x == i64::MIN))
                        .map(|r| (r, "i64::MIN, which marks a missing level in depth views")),
                    (ffi::AURA_OP_STATE, Column::Float64 { values, .. }) if first_state => values
                        .iter()
                        .position(|&x| x < 0.0)
                        .map(|r| (r, "a negative quantity")),
                    (ffi::AURA_OP_STATE, d) if first_state => d
                        .as_i64()
                        .and_then(|v| v.iter().position(|&x| x < 0))
                        .map(|r| (r, "a negative quantity")),
                    _ => None,
                };
                if let Some((r, what)) = bad {
                    return Err(Error::custom(format!(
                        "column '{name}' row {r}: an order book cannot hold {what}"
                    )));
                }
            }
            let dict_ids = match bc.data() {
                Column::Str { ids, dict } => Some((ids, dict.len())),
                Column::Binary { ids, dict } => Some((ids, dict.len())),
                _ => None,
            };
            if let Some((ids, dict_len)) = dict_ids {
                /* Rows the core skips (omitted by a zero condition) are checked by the core itself */
                if sl.column_flags & ffi::AURA_COL_OMIT_WHEN_ZERO == 0 {
                    for (r, &id) in ids.iter().enumerate() {
                        if bc.is_null(r) {
                            continue;
                        }
                        if usize::try_from(id).map_or(true, |u| u >= dict_len) {
                            return Err(Error::custom(format!(
                                "column '{name}' row {r}: string id {id} is outside the batch \
                                 dictionary ({dict_len} entries)"
                            )));
                        }
                    }
                }
            }
            out.push(bc);
        }
        Ok(out)
    }

    /// Write one batch.
    ///
    /// Batch columns are matched to schema columns by name, in any order; a missing, extra or duplicate
    /// name is an error, and so is a column whose axis, kind, scale or row count differs from the schema,
    /// a null mask on a column that is not nullable, or a string id outside its batch dictionary. Nothing
    /// is written when a check fails.
    ///
    /// String columns are interned into the file's dictionaries (see [`Column::Str`]). Rows that do not
    /// fill a block are kept and written with later batches or by [`Writer::finish`], so batch size does
    /// not affect the file; an error for such rows (a value out of range) can therefore surface in a later
    /// call or in `finish`.
    pub fn write_batch(&mut self, batch: &Batch) -> Result<()> {
        if self.typed.is_some() {
            return self.write_typed(batch);
        }
        let cols = self.match_batch(batch)?;
        if batch.parent_rows() > 0 {
            self.started = true;
        }

        /* Intern each string column's batch-local dictionary and rewrite its ids to file-wide ids */
        let mut str_ids: Vec<Option<Vec<i32>>> = vec![None; cols.len()];
        for (idx, bc) in cols.iter().enumerate() {
            let interned = match bc.data() {
                Column::Str { ids, dict } => Some((ids, self.intern(idx, dict)?)),
                Column::Binary { ids, dict } => Some((ids, self.intern(idx, dict)?)),
                _ => None,
            };
            if let Some((ids, map)) = interned {
                let identity = map.iter().enumerate().all(|(i, &g)| g as usize == i);
                if !identity {
                    /* Ids on null or omitted rows are ignored by the core; map them to 0 */
                    let remapped = ids
                        .iter()
                        .map(|&id| {
                            usize::try_from(id)
                                .ok()
                                .and_then(|u| map.get(u).copied())
                                .unwrap_or(0)
                        })
                        .collect();
                    str_ids[idx] = Some(remapped);
                }
            }
        }

        let mut bool_scratch: Vec<Vec<u8>> = vec![Vec::new(); cols.len()];
        for (idx, bc) in cols.iter().enumerate() {
            if let Column::Bool(v) = bc.data() {
                bool_scratch[idx] = v.iter().map(|&b| b as u8).collect();
            }
        }
        let mut cin: Vec<ffi::AuraColIn> = Vec::with_capacity(cols.len());
        for (idx, bc) in cols.iter().enumerate() {
            let nulls = bc.nulls().map_or(ptr::null(), |n| n.as_ptr());
            let (data, input_is_f64) = match bc.data() {
                Column::Int64(v) | Column::Fixed64 { values: v, .. } => {
                    (v.as_ptr() as *const c_void, 0)
                }
                Column::Float64 { values, .. } => (values.as_ptr() as *const c_void, 1),
                Column::Bool(_) => (bool_scratch[idx].as_ptr() as *const c_void, 0),
                Column::Bytes16(v) => (v.as_ptr() as *const c_void, 0),
                Column::Str { ids, .. } | Column::Binary { ids, .. } => (
                    str_ids[idx].as_ref().unwrap_or(ids).as_ptr() as *const c_void,
                    0,
                ),
                Column::Fixed128 { .. } => {
                    return Err(crate::batch::fixed128_unwritable(bc.name()))
                }
            };
            cin.push(ffi::AuraColIn {
                data,
                nulls,
                input_is_f64,
                hi: ptr::null(),
            });
        }

        let g_ptrs: Vec<*const i64> = batch.groups().iter().map(|g| g.counts().as_ptr()).collect();
        let gp = if g_ptrs.is_empty() {
            ptr::null()
        } else {
            g_ptrs.as_ptr()
        };

        let rc = unsafe {
            ffi::aura_writer_write_batch(
                self.ptr,
                batch.parent_rows() as i64,
                batch.child_rows() as i64,
                gp,
                cin.as_ptr(),
            )
        };
        self.check_io(rc)
    }

    /// Write the dictionaries, the block directory and the trailer; the core then syncs the temporary
    /// file to the disk and renames it onto the target path. An in-memory writer ([`Writer::create_memory`]) must be
    /// finished with [`Writer::finish_into_vec`]; calling `finish` on one is an error and the bytes are
    /// dropped.
    pub fn finish(mut self) -> Result<()> {
        if self.target.is_none() {
            return Err(Error::custom(
                "finish on an in-memory writer would drop the file; use finish_into_vec to get its bytes",
            ));
        }
        self.typed_ready()?;
        let rc = unsafe { ffi::aura_writer_finish(self.ptr) };
        self.check_core(rc, "cannot write")?;
        unsafe { ffi::aura_writer_close(self.ptr) };
        self.ptr = ptr::null_mut();
        Ok(())
    }

    /// Finish an in-memory writer and return the file's bytes.
    pub fn finish_into_vec(self) -> Result<Vec<u8>> {
        if self.target.is_some() {
            return Err(Error::custom(
                "finish_into_vec needs an in-memory writer (Writer::create_memory); use finish",
            ));
        }
        self.typed_ready()?;
        let rc = unsafe { ffi::aura_writer_finish(self.ptr) };
        self.check_core(rc, "cannot write")?;
        let mut len: i64 = 0;
        let p = unsafe { ffi::aura_writer_buf_data(self.ptr, &mut len) };
        let len = usize::try_from(len).map_err(|_| Error::from_code(ffi::AURA_ERR_ARGS))?;
        if p.is_null() {
            return Ok(Vec::new());
        }
        Ok(unsafe { std::slice::from_raw_parts(p, len) }.to_vec())
    }
}

impl Drop for Writer {
    /// An unfinished file writer: the core removes its temporary file and leaves the target alone.
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            unsafe { ffi::aura_writer_close(self.ptr) };
        }
    }
}

/// Time column choice of [`WriteOptions`].
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub enum TimeColumn {
    /// The writer picks the time column (the default): the first timestamp column in the caller's order, else the
    /// first integer or date column whose name holds a time word (`ts`, `time`, `timestamp`, `datetime`, `date`,
    /// or a word ending in `time` or `timestamp`). `aura info` names the column a file has.
    #[default]
    Auto,
    /// This column is the time column.
    Named(String),
    /// The file has no time column.
    None,
}

/// A value of a book's side column that means bid or ask ([`Book::side_values`]).
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum SideValue {
    /// A boolean side column's value.
    Bool(bool),
    /// An integer side column's value.
    Int(i64),
    /// An unsigned integer side column's value.
    UInt(u64),
    /// A text side column's value.
    Text(String),
    /// A binary side column's value.
    Bytes(Vec<u8>),
}

/// The roles of an order book's columns, for [`WriteOptions::book`] (docs/SPEC.md 7.9): a flat table of level
/// updates (one row per level: a time, a side, a price, a quantity and any other columns). A role left out is
/// found by the core from the types and the values (names only as the last tie-break); when nothing is stated
/// and the core cannot find the book, the table is written as it is.
#[derive(Debug, Clone, Default)]
pub struct Book {
    side: Option<String>,
    price: Option<String>,
    qty: Option<String>,
    snapshot: Option<Option<String>>,
    message: Vec<String>,
    level: Vec<String>,
    gap: Option<String>,
    side_values: Option<(SideValue, SideValue)>,
}

impl Book {
    /// A book whose roles the core finds.
    pub fn new() -> Self {
        Self::default()
    }
    /// The side column (bid or ask of every row).
    pub fn side(mut self, name: &str) -> Self {
        self.side = Some(name.to_string());
        self
    }
    /// The price column.
    pub fn price(mut self, name: &str) -> Self {
        self.price = Some(name.to_string());
        self
    }
    /// The quantity column (a level rests while its quantity is above 0).
    pub fn qty(mut self, name: &str) -> Self {
        self.qty = Some(name.to_string());
        self
    }
    /// The snapshot flag: a message whose flag is true lists whole sides and replaces the book.
    pub fn snapshot(mut self, name: &str) -> Self {
        self.snapshot = Some(Some(name.to_string()));
        self
    }
    /// The book has no snapshot flag (none is looked for).
    pub fn no_snapshot(mut self) -> Self {
        self.snapshot = Some(None);
        self
    }
    /// A column whose change starts a new message (as the time's does).
    pub fn message_column(mut self, name: &str) -> Self {
        self.message.push(name.to_string());
        self
    }
    /// A column stored per level row even when it is constant within each message.
    pub fn level_column(mut self, name: &str) -> Self {
        self.level.push(name.to_string());
        self
    }
    /// A boolean column, true on the first message after a gap in the recording (the recorder was down): the book
    /// is cleared there, and until the next snapshot it is unknown, which the depth view (`book_unknown`, no levels)
    /// and the replay honour (docs/SPEC.md 7.10). A file with a gap column is Format 1.1.
    pub fn gap(mut self, name: &str) -> Self {
        self.gap = Some(name.to_string());
        self
    }
    /// The values of the side column that mean bid and ask.
    pub fn side_values(mut self, bid: SideValue, ask: SideValue) -> Self {
        self.side_values = Some((bid, ask));
        self
    }
}

/// Options for [`write_with`] and [`write_to_vec_with`], which infer the schema from the batch.
#[derive(Debug, Clone, Default)]
pub struct WriteOptions {
    time_column: TimeColumn,
    pub(crate) block_size: Option<u32>,
    pub(crate) profile: Option<Profile>,
    book: Option<Book>,
    fold_snapshots: bool,
    pub(crate) description: Option<String>,
    plan: Option<String>,
    relations: Vec<Stated>,
    discover: Option<bool>,
    attachments: Vec<(String, AttachmentCodec, Vec<u8>)>,
    not_null: Vec<String>,
}

/// What a caller stated about one column ([`WriteOptions::plain`], [`WriteOptions::scale`],
/// [`WriteOptions::predict`]).
#[derive(Debug, Clone)]
enum Stated {
    Plain(String),
    Scale(String, u8),
    Predict(String, String, Vec<String>),
    Key(String),
}

/// The core's code of a predictor name (`aura_code_name`: "diff", "follow", "float_expr", ...).
fn predictor_code(name: &str) -> Result<u8> {
    let mut known = Vec::new();
    for code in 0..64 {
        let p = unsafe { ffi::aura_code_name(2, code) };
        let n = unsafe { std::ffi::CStr::from_ptr(p) }.to_string_lossy();
        if n == "?" {
            continue;
        }
        if n == name {
            return Ok(code as u8);
        }
        known.push(n.into_owned());
    }
    Err(Error::new(
        ErrorKind::Plan,
        format!(
            "unknown predictor {name:?}; the predictors are {}",
            known.join(", ")
        ),
    ))
}

/// A text the core allocated: copy it and give the memory back.
pub(crate) fn take_text(p: *mut c_char) -> String {
    let s = unsafe { std::ffi::CStr::from_ptr(p) }
        .to_string_lossy()
        .into_owned();
    unsafe { ffi::aura_free(p as *mut std::ffi::c_void) };
    s
}

/// A plan text as the bytes the core's writer takes (the core parses it).
fn plan_bytes(text: &str) -> Result<Vec<u8>> {
    let c = CString::new(text)
        .map_err(|_| Error::new(ErrorKind::Plan, "the plan text contains a NUL byte"))?;
    let (mut p, mut n) = (ptr::null_mut(), 0i64);
    let rc = unsafe { ffi::aura_plan_parse(c.as_ptr(), &mut p, &mut n) };
    if rc != ffi::AURA_OK {
        return Err(Error::new(ErrorKind::from_code(rc), last_error()));
    }
    let v = unsafe { std::slice::from_raw_parts(p, n as usize) }.to_vec();
    unsafe { ffi::aura_free(p as *mut std::ffi::c_void) };
    Ok(v)
}

/// What a writer chose ([`write_report`], [`suggest`]).
#[derive(Debug, Clone)]
pub struct Report {
    /// The plan text: pass it to [`WriteOptions::plan`] to write other tables with these columns the same
    /// way, without discovery.
    pub plan: String,
    /// The plan text followed by one `#` line per relation between columns: the bytes per row it saves (the
    /// planner's own pricing of its sample) and the instructions per row it adds to a read.
    pub text: String,
    /// The planner's work for this file, counted by the core: candidates screened, candidates estimated,
    /// lanes priced.
    pub work: [u64; 3],
}

impl WriteOptions {
    /// Default options: automatic time column, default block size and profile.
    pub fn new() -> Self {
        Self::default()
    }

    /// Use column `name` as the time column (see [`Schema::with_time_column`]). Without it the core takes the
    /// first timestamp column in the batch's column order, else an integer column named like a time
    /// (`ts`, `time`, `timestamp`); `aura info` and [`File::time_range`](crate::File::time_range) report it.
    pub fn time_column(mut self, name: &str) -> Self {
        self.time_column = TimeColumn::Named(name.to_string());
        self
    }

    /// Write the file without a time column (see [`Schema::without_time_column`]).
    pub fn no_time_column(mut self) -> Self {
        self.time_column = TimeColumn::None;
        self
    }

    /// Target parent rows per block (see [`Schema::with_block_size`]); for an order book these are messages
    /// (a block holds whole messages), not level rows.
    pub fn block_size(mut self, rows: u32) -> Self {
        self.block_size = Some(rows);
        self
    }

    /// Encoder profile (see [`Schema::with_profile`]).
    pub fn profile(mut self, profile: Profile) -> Self {
        self.profile = Some(profile);
        self
    }

    /// Write the batch as an order book of level updates, with these roles (the core finds the others).
    pub fn book(mut self, book: Book) -> Self {
        self.book = Some(book);
        self
    }

    /// Opt-in: store a wide snapshot table (one price and one quantity column per level and side, laid out by
    /// its names) as a book coded against the previous snapshot (docs/SPEC.md 7.9): smaller files, slower reads
    /// (every read replays the book). By default the level columns are ordinary columns, read directly. An
    /// error when the table does not have that layout or its values do not fit a book.
    pub fn fold_snapshots(mut self) -> Self {
        self.fold_snapshots = true;
        self
    }

    /// One line of text (at most 160 bytes of UTF-8) for the notes area at the start of the file, which a
    /// hex dump shows ([`File::description`](crate::File::description), [`edit_notes`](crate::edit_notes)).
    pub fn description(mut self, text: &str) -> Self {
        self.description = Some(text.to_string());
        self
    }

    /// Write with a saved plan (the text of [`File::plan`](crate::File::plan) or [`suggest`]): the table is
    /// stored exactly the way the plan says and nothing is discovered. The plan must name the table's columns
    /// with their types. A plan made for other data stores every value exactly; it only costs size. The block
    /// size and the profile come from the plan, and stated relations are not used. The plan of an order book
    /// A plan's line order is its storage order: a column refers (`pred=`, `ctx=`, `cond=`) only to columns on
    /// earlier lines. The plan of an order book
    /// carries its roles (time, side and its two values, price, quantity, snapshot flag, a folded wide table):
    /// the file is that book again, its columns coded as the plan says (an edit the book cannot take, such as
    /// another predictor for the price, is an error).
    pub fn plan(mut self, text: &str) -> Self {
        self.plan = Some(text.to_string());
        self
    }

    /// Declare that column `name` holds no null (as an Arrow field with `nullable: false`): a batch with a null
    /// in it is an error, and a reader gives the column back as non-nullable. A file with such a column is Aura
    /// Format 1.1 (version byte 12), which Aura 1.0 cannot read.
    pub fn not_null(mut self, name: &str) -> Self {
        self.not_null.push(name.to_string());
        self
    }

    /// State that column `name` is stored as it is: no decimal scale, no text form, no predictor.
    pub fn plain(mut self, name: &str) -> Self {
        self.relations.push(Stated::Plain(name.to_string()));
        self
    }

    /// Record per-block min/max (or a small distinct-value set) for `name` in the block directory so
    /// `where` filters skip non-matching blocks (Format 1.2, version byte 13). Allowed on parent-axis
    /// integer, date/time or text/binary columns (at most 8 per file).
    pub fn key(mut self, name: &str) -> Self {
        self.relations.push(Stated::Key(name.to_string()));
        self
    }

    /// State the decimal scale of float column `name` (values off it are kept exactly).
    pub fn scale(mut self, name: &str, decimals: u8) -> Self {
        self.relations
            .push(Stated::Scale(name.to_string(), decimals));
        self
    }

    /// State the predictor of column `name` and the columns it reads, by the names `aura info` prints:
    /// `predict("ask", "diff", &["bid"])`, `predict("mid", "float_expr", &["bid", "ask"])`. Used instead of
    /// discovery for that column; a relation the data does not follow costs size, never data.
    pub fn predict(mut self, name: &str, predictor: &str, refs: &[&str]) -> Self {
        self.relations.push(Stated::Predict(
            name.to_string(),
            predictor.to_string(),
            refs.iter().map(|r| r.to_string()).collect(),
        ));
        self
    }

    /// Skip discovery: only stated relations are used and every other column is stored plain (the time
    /// column is still found). Fast writes, larger files.
    pub fn no_discover(mut self) -> Self {
        self.discover = Some(false);
        self
    }

    /// Ask for discovery, whatever the core's default is (today the default is discovery:
    /// `AURA_W_DEFAULT_FLAGS` in `csrc/aura.h`).
    pub fn discover(mut self) -> Self {
        self.discover = Some(true);
        self
    }

    /// Attach a named optional payload (skipped by normal readers).
    pub fn attachment(
        mut self,
        name: impl Into<String>,
        codec: AttachmentCodec,
        data: impl Into<Vec<u8>>,
    ) -> Self {
        self.attachments.push((name.into(), codec, data.into()));
        self
    }

    #[cfg(feature = "parquet")]
    pub(crate) fn is_book(&self) -> bool {
        self.book.is_some()
    }

    fn schema_for(&self, batch: &Batch) -> Result<Schema> {
        let mut s = batch.infer_schema()?;
        s = match &self.time_column {
            TimeColumn::Auto => s,
            TimeColumn::Named(n) => s.with_time_column(n)?,
            TimeColumn::None => s.without_time_column(),
        };
        if let Some(b) = self.block_size {
            s = s.with_block_size(b);
        }
        if let Some(p) = self.profile {
            s = s.with_profile(p);
        }
        for r in &self.relations {
            if let Stated::Key(col) = r {
                if let Some(idx) = s.column_index(col) {
                    s.raw.columns[idx].column_flags |= ffi::AURA_COL_KEY_STATS;
                } else {
                    return Err(Error::schema(format!(
                        "no such column '{col}' (stated as a key column)"
                    )));
                }
            }
        }
        Ok(s)
    }
}

/// Write `batch` to a file. A flat batch goes through [`Writer::open`] (the core decides how each column
/// is stored); a batch with groups (an order book) through the schema [`Batch::infer_schema`] gives.
pub fn write(path: impl AsRef<Path>, batch: &Batch) -> Result<()> {
    write_with(path, batch, &WriteOptions::default())
}

/// Write `batch` to an in-memory `Vec<u8>`, like [`write()`].
pub fn write_to_vec(batch: &Batch) -> Result<Vec<u8>> {
    write_to_vec_with(batch, &WriteOptions::default())
}

/// [`write()`] with options.
pub fn write_with(path: impl AsRef<Path>, batch: &Batch, opts: &WriteOptions) -> Result<()> {
    let mut w = if batch.groups().is_empty() {
        let mut w = Writer::open(path, opts)?;
        if opts.book.is_none() && !opts.fold_snapshots {
            if let Some(t) = w.typed.as_mut() {
                t.one_batch = true;
            }
        }
        w
    } else {
        Writer::create(path, &opts.schema_for(batch)?)?
    };
    w.write_batch(batch)?;
    w.finish()
}

/// [`write_with`] for a flat batch, returning what the writer chose.
pub fn write_report(path: impl AsRef<Path>, batch: &Batch, opts: &WriteOptions) -> Result<Report> {
    let mut work0 = [0u64; 4];
    unsafe { ffi::aura_plan_work(work0.as_mut_ptr()) };
    let mut w = Writer::open(path, opts)?;
    w.write_batch(batch)?;
    w.typed_ready()?;
    let rc = unsafe { ffi::aura_writer_finish(w.ptr) };
    w.check_core(rc, "cannot write")?;
    report_of(&w, work0)
}

/// What the writer would choose for `batch`, without writing a file: [`Report::text`].
pub fn suggest(batch: &Batch, opts: &WriteOptions) -> Result<Report> {
    let mut work0 = [0u64; 4];
    unsafe { ffi::aura_plan_work(work0.as_mut_ptr()) };
    let mut w = Writer::open_memory(opts)?;
    w.write_batch(batch)?;
    w.typed_ready()?;
    let rc = unsafe { ffi::aura_writer_finish(w.ptr) };
    w.check_core(rc, "cannot write")?;
    report_of(&w, work0)
}

/// The report of a finished writer (its Drop closes it).
fn report_of(w: &Writer, work0: [u64; 4]) -> Result<Report> {
    let mut p = ptr::null_mut();
    let rc = unsafe { ffi::aura_writer_suggest(w.ptr, &mut p) };
    w.check_core(rc, "cannot describe")?;
    let text = take_text(p);
    let mut now = [0u64; 4]; // aura_plan_work fills four counters; the report keeps the first three
    unsafe { ffi::aura_plan_work(now.as_mut_ptr()) };
    let work = [now[0] - work0[0], now[1] - work0[1], now[2] - work0[2]];
    let plan = text
        .lines()
        .filter(|l| !l.starts_with('#'))
        .map(|l| format!("{l}\n"))
        .collect();
    Ok(Report { plan, text, work })
}

/// [`write_to_vec`] with options.
pub fn write_to_vec_with(batch: &Batch, opts: &WriteOptions) -> Result<Vec<u8>> {
    let mut w = if batch.groups().is_empty() {
        let mut w = Writer::open_memory(opts)?;
        if opts.book.is_none() && !opts.fold_snapshots {
            if let Some(t) = w.typed.as_mut() {
                t.one_batch = true;
            }
        }
        w
    } else {
        let mut w = Writer::create_memory(&opts.schema_for(batch)?)?;
        for (name, codec, data) in &opts.attachments {
            w.add_attachment(name, *codec, data)?;
        }
        w
    };
    w.write_batch(batch)?;
    w.finish_into_vec()
}

impl Typed {
    fn new(opts: &WriteOptions) -> Self {
        Self {
            opts: opts.clone(),
            meta: Vec::new(),
            attachments: Vec::new(),
            one_batch: false,
        }
    }
}

/// The logical type a batch column gives the typed writer.
fn logical_of(name: &str, c: &Column) -> Result<ffi::AuraLogical> {
    let mut t = ffi::AuraLogical::of(ffi::AURA_T_INT64);
    match c {
        Column::Int64(_) | Column::Fixed64 { scale: 0, .. } => {}
        Column::Fixed64 { scale, .. } => {
            t.type_ = ffi::AURA_T_DECIMAL;
            t.dec_width = 8;
            t.dec_precision = 18;
            t.dec_scale = *scale;
        }
        Column::Fixed128 { scale, .. } => {
            t.type_ = ffi::AURA_T_DECIMAL;
            t.dec_width = 16;
            t.dec_precision = 38;
            t.dec_scale = *scale;
        }
        Column::Float64 { .. } => t.type_ = ffi::AURA_T_FLOAT64,
        Column::Bool(_) => t.type_ = ffi::AURA_T_BOOL,
        Column::Bytes16(_) => {
            t.type_ = ffi::AURA_T_FIXED_BINARY;
            t.fixed_width = 16;
        }
        Column::Str { .. } => t.type_ = ffi::AURA_T_STRING,
        Column::Binary { .. } => t.type_ = ffi::AURA_T_BINARY,
        #[allow(unreachable_patterns)]
        _ => {
            return Err(Error::custom(format!(
                "column '{name}': {} cannot be written",
                c.variant_name()
            )))
        }
    }
    Ok(t)
}

/// Buffers that must live until the core has taken a batch.
#[derive(Default)]
struct Keep {
    bytes: Vec<Vec<u8>>,
    offsets: Vec<Vec<i64>>,
}

/// One batch column as the core's Arrow-layout input.
fn array_in(c: &BatchColumn, keep: &mut Keep) -> ffi::AuraArrayIn {
    let mut a = ffi::AuraArrayIn::EMPTY;
    if let Some(n) = c.nulls() {
        a.validity = n.as_ptr();
        a.flags |= ffi::AURA_IN_NULL_BYTES;
    }
    let mut dict = |strings: Vec<&[u8]>, ids: &Vec<i32>, a: &mut ffi::AuraArrayIn| {
        let mut bytes = Vec::with_capacity(strings.iter().map(|s| s.len()).sum());
        let mut offs = Vec::with_capacity(strings.len() + 1);
        offs.push(0i64);
        for s in &strings {
            bytes.extend_from_slice(s);
            offs.push(bytes.len() as i64);
        }
        a.values = ids.as_ptr() as *const c_void;
        a.dict_len = strings.len() as i64;
        a.flags |= ffi::AURA_IN_DICT | ffi::AURA_IN_OFFSETS64;
        a.dict_offsets = offs.as_ptr() as *const c_void;
        a.dict_bytes = bytes.as_ptr();
        keep.bytes.push(bytes);
        keep.offsets.push(offs);
    };
    match c.data() {
        Column::Int64(v) | Column::Fixed64 { values: v, .. } => {
            a.values = v.as_ptr() as *const c_void
        }
        Column::Fixed128 { values, .. } => a.values = values.as_ptr() as *const c_void,
        Column::Float64 { values, .. } => a.values = values.as_ptr() as *const c_void,
        Column::Bool(v) => {
            a.values = v.as_ptr() as *const c_void; // bool is one byte, 0 or 1
            a.flags |= ffi::AURA_IN_BOOL_BYTES;
        }
        Column::Bytes16(v) => a.values = v.as_ptr() as *const c_void,
        Column::Str { ids, dict: d } => dict(d.iter().map(|s| s.as_bytes()).collect(), ids, &mut a),
        Column::Binary { ids, dict: d } => {
            dict(d.iter().map(|s| s.as_slice()).collect(), ids, &mut a)
        }
        #[allow(unreachable_patterns)]
        _ => {}
    }
    a
}

/// The core's text for the last failure on this thread.
fn last_error() -> String {
    let p = unsafe { ffi::aura_last_error() };
    if p.is_null() {
        return String::new();
    }
    unsafe { std::ffi::CStr::from_ptr(p) }
        .to_string_lossy()
        .into_owned()
}

impl Writer {
    /// An error from the core with its message (aura_last_error), the target path for I/O errors.
    fn check_core(&self, rc: c_int, what: &str) -> Result<()> {
        if rc == ffi::AURA_OK {
            return Ok(());
        }
        if self.typed.is_none() {
            return self.check_io(rc);
        }
        let msg = last_error();
        let mut e = if msg.is_empty() {
            Error::from_code(rc)
        } else {
            Error::new(ErrorKind::from_code(rc), msg)
        };
        if let Some(t) = &self.target {
            /* the core's I/O texts name the file already */
            e = if rc == ffi::AURA_ERR_IO {
                e.with_path(&t.dest)
            } else {
                e.at(what, &t.dest)
            };
        }
        Err(e)
    }

    /// A typed writer that never got a batch cannot finish: it knows no columns.
    fn typed_ready(&self) -> Result<()> {
        if self.typed.is_some() && self.ptr.is_null() {
            return Err(Error::custom(
                "nothing was written: call write_batch with at least one batch (an empty one is fine)",
            ));
        }
        Ok(())
    }

    /// The core writer of a typed writer, at its first batch (`scales`: its float columns' decimal scales, as stated
    /// relations); the columns themselves come with every batch ([`Writer::write_arrays`]).
    fn open_typed(&mut self, scales: &[(&CString, u8)]) -> Result<()> {
        let t = self.typed.as_mut().expect("typed writer");
        let ts_name;
        let mut rels = Vec::new();
        let mut flags = 0u32;
        match &t.opts.time_column {
            TimeColumn::Auto => {}
            TimeColumn::None => flags |= ffi::AURA_W_NO_TIME,
            TimeColumn::Named(n) => {
                ts_name = CString::new(n.as_str())
                    .map_err(|_| Error::custom(format!("time column {n:?} contains a NUL byte")))?;
                rels.push(ffi::AuraRelation {
                    kind: ffi::AURA_REL_TIME,
                    code: 0,
                    column: ts_name.as_ptr(),
                    values: ptr::null(),
                    nvalues: 0,
                    ref_a: ptr::null(),
                    ref_b: ptr::null(),
                });
            }
        }
        for (name, scale) in scales {
            rels.push(ffi::AuraRelation {
                kind: ffi::AURA_REL_SCALE,
                code: *scale,
                column: name.as_ptr(),
                values: ptr::null(),
                nvalues: 0,
                ref_a: ptr::null(),
                ref_b: ptr::null(),
            });
        }
        if t.opts.fold_snapshots {
            flags |= ffi::AURA_W_FOLD_SNAPSHOTS;
        }
        // a book: its stated roles (the names and the side values live until the core has copied them)
        let mut role_names: Vec<CString> = Vec::new();
        let mut side_bytes: Vec<Vec<u8>> = Vec::new();
        let mut side_vals: Vec<ffi::AuraValue> = Vec::new();
        let mut roles: Vec<(u8, Option<usize>)> = Vec::new();
        if let Some(b) = &t.opts.book {
            flags |= ffi::AURA_W_BOOK;
            let mut name = |n: &str| -> Result<usize> {
                role_names.push(CString::new(n).map_err(|_| {
                    Error::custom(format!("column name {n:?} contains a NUL byte"))
                })?);
                Ok(role_names.len() - 1)
            };
            for (code, col) in [
                (ffi::AURA_ROLE_SIDE, &b.side),
                (ffi::AURA_ROLE_PRICE, &b.price),
                (ffi::AURA_ROLE_QTY, &b.qty),
            ] {
                if let Some(c) = col {
                    if code != ffi::AURA_ROLE_SIDE || b.side_values.is_none() {
                        roles.push((code, Some(name(c)?)));
                    }
                }
            }
            if let Some((bid, ask)) = &b.side_values {
                let col = match &b.side {
                    Some(c) => Some(name(c)?),
                    None => None,
                };
                roles.push((ffi::AURA_ROLE_SIDE, col));
                for v in [bid, ask] {
                    let mut a = ffi::AuraValue {
                        kind: ffi::AURA_V_NONE,
                        nanos: 0,
                        i: 0,
                        u: 0,
                        f: 0.0,
                        text: ptr::null(),
                        len: 0,
                    };
                    match v {
                        SideValue::Bool(x) => {
                            a.kind = ffi::AURA_V_BOOL;
                            a.i = *x as i64;
                        }
                        SideValue::Int(x) => {
                            a.kind = ffi::AURA_V_INT;
                            a.i = *x;
                        }
                        SideValue::UInt(x) => {
                            a.kind = ffi::AURA_V_UINT;
                            a.u = *x;
                        }
                        SideValue::Text(x) => {
                            a.kind = ffi::AURA_V_TEXT;
                            side_bytes.push(x.as_bytes().to_vec());
                        }
                        SideValue::Bytes(x) => {
                            a.kind = ffi::AURA_V_BYTES;
                            side_bytes.push(x.clone());
                        }
                    }
                    side_vals.push(a);
                }
            }
            match &b.snapshot {
                Some(Some(c)) => roles.push((ffi::AURA_ROLE_SNAPSHOT, Some(name(c)?))),
                Some(None) => roles.push((ffi::AURA_ROLE_SNAPSHOT, None)),
                None => {}
            }
            for c in &b.message {
                roles.push((ffi::AURA_ROLE_MESSAGE, Some(name(c)?)));
            }
            for c in &b.level {
                roles.push((ffi::AURA_ROLE_LEVEL, Some(name(c)?)));
            }
            if let Some(c) = &b.gap {
                roles.push((ffi::AURA_ROLE_GAP, Some(name(c)?)));
            }
        }
        // text side values point into side_bytes (in order)
        let mut tb = side_bytes.iter();
        for a in side_vals.iter_mut() {
            if a.kind == ffi::AURA_V_TEXT || a.kind == ffi::AURA_V_BYTES {
                let b = tb.next().expect("one buffer per text value");
                a.text = b.as_ptr() as *const c_char;
                a.len = b.len() as i64;
            }
        }
        for (code, col) in &roles {
            let with_values = *code == ffi::AURA_ROLE_SIDE && !side_vals.is_empty();
            rels.push(ffi::AuraRelation {
                kind: ffi::AURA_REL_ROLE,
                code: *code,
                column: col.map_or(ptr::null(), |k| role_names[k].as_ptr()),
                values: if with_values {
                    side_vals.as_ptr()
                } else {
                    ptr::null()
                },
                nvalues: if with_values { 2 } else { 0 },
                ref_a: ptr::null(),
                ref_b: ptr::null(),
            });
        }
        // what the caller stated about columns, a description, a saved plan
        let cstr = |n: &str| {
            CString::new(n).map_err(|_| Error::custom(format!("{n:?} contains a NUL byte")))
        };
        // kind, code, the column, the columns its predictor reads
        type StatedC = (u8, u8, CString, Option<CString>, Option<CString>);
        let mut stated: Vec<StatedC> = Vec::new();
        for r in &t.opts.relations {
            stated.push(match r {
                Stated::Plain(c) => (ffi::AURA_REL_PLAIN, 0, cstr(c)?, None, None),
                Stated::Key(c) => (ffi::AURA_REL_KEY, 0, cstr(c)?, None, None),
                Stated::Scale(c, d) => (ffi::AURA_REL_SCALE, *d, cstr(c)?, None, None),
                Stated::Predict(c, pred, refs) => {
                    if refs.len() > 2 {
                        return Err(Error::new(
                            ErrorKind::Plan,
                            format!("column {c:?}: a predictor reads at most two columns"),
                        ));
                    }
                    (
                        ffi::AURA_REL_PREDICT,
                        predictor_code(pred)?,
                        cstr(c)?,
                        refs.first().map(|x| cstr(x)).transpose()?,
                        refs.get(1).map(|x| cstr(x)).transpose()?,
                    )
                }
            });
        }
        for (kind, code, col, a, b) in &stated {
            rels.push(ffi::AuraRelation {
                kind: *kind,
                code: *code,
                column: col.as_ptr(),
                values: ptr::null(),
                nvalues: 0,
                ref_a: a.as_ref().map_or(ptr::null(), |x| x.as_ptr()),
                ref_b: b.as_ref().map_or(ptr::null(), |x| x.as_ptr()),
            });
        }
        match t.opts.discover {
            Some(true) => flags |= ffi::AURA_W_DISCOVER,
            Some(false) => flags |= ffi::AURA_W_NO_DISCOVER,
            None => {} // the core's default
        }
        if t.one_batch && t.opts.book.is_none() && !t.opts.fold_snapshots {
            flags |= ffi::AURA_W_ONE_BATCH;
        }
        let description = t.opts.description.as_deref().map(cstr).transpose()?;
        let plan = t.opts.plan.as_deref().map(plan_bytes).transpose()?;
        let meta: Vec<ffi::AuraMeta> = t
            .meta
            .iter()
            .map(|(k, v)| ffi::AuraMeta {
                key: k.as_ptr(),
                value: v.as_ptr(),
                value_len: v.len() as u32,
            })
            .collect();
        let opt = ffi::AuraWriteOptions {
            flags,
            block_rows: t.opts.block_size.unwrap_or(0),
            profile: t
                .opts
                .profile
                .map_or(ffi::AURA_PROFILE_DEFAULT, |p| p as u8),
            meta: meta.as_ptr(),
            nmeta: meta.len() as u32,
            relations: rels.as_ptr(),
            nrelations: rels.len() as u32,
            description: description.as_ref().map_or(ptr::null(), |d| d.as_ptr()),
            plan: plan.as_ref().map_or(ptr::null(), |p| p.as_ptr()),
            plan_len: plan.as_ref().map_or(0, |p| p.len() as i64),
        };
        let cpath = match &self.target {
            Some(tg) => Some(path_cstring(&tg.dest)?),
            None => None,
        };
        let mut p = ptr::null_mut();
        let rc = unsafe {
            ffi::aura_writer_open(
                &mut p,
                cpath.as_ref().map_or(ptr::null(), |c| c.as_ptr()),
                ptr::null(),
                0,
                &opt,
            )
        };
        if rc != ffi::AURA_OK {
            return self.check_core(rc, "cannot create");
        }
        self.ptr = p;
        let queued: Vec<(CString, u8, Vec<u8>)> = {
            let t = self.typed.as_mut().expect("typed writer");
            let mut out = Vec::new();
            for (name, codec, data) in &t.opts.attachments {
                let cn = CString::new(name.as_str()).map_err(|_| {
                    Error::custom(format!("attachment name '{name}' contains a NUL byte"))
                })?;
                out.push((cn, codec.code(), data.clone()));
            }
            out.append(&mut t.attachments);
            out
        };
        for (cn, code, data) in queued {
            let ptr = if data.is_empty() {
                ptr::null()
            } else {
                data.as_ptr()
            };
            check(unsafe {
                ffi::aura_writer_add_attachment(self.ptr, cn.as_ptr(), code, ptr, data.len() as i64)
            })?;
        }
        Ok(())
    }

    /// One batch to the core as it is: its columns by name and type (the core matches them to the file's)
    fn write_typed(&mut self, batch: &Batch) -> Result<()> {
        if !batch.groups().is_empty() {
            return Err(Error::custom(
                "Writer::open takes flat batches; write an order book with Writer::create and Schema::book",
            ));
        }
        let mut cnames = Vec::new();
        let mut specs = Vec::new();
        for bc in batch.columns() {
            cnames.push(CString::new(bc.name()).map_err(|_| {
                Error::custom(format!("column name {:?} contains a NUL byte", bc.name()))
            })?);
            let mut lg = logical_of(bc.name(), bc.data())?;
            if let Some(t) = &self.typed {
                lg.not_null = t.opts.not_null.iter().any(|n| n == bc.name()) as u8;
            }
            specs.push(lg);
        }
        if self.ptr.is_null() {
            let mut scales = Vec::new();
            for (cn, bc) in cnames.iter().zip(batch.columns()) {
                if let Column::Float64 { scale, .. } = bc.data() {
                    if *scale != crate::RAW_FLOAT_SCALE {
                        scales.push((cn, *scale));
                    }
                }
            }
            self.open_typed(&scales)?;
        }
        let specs: Vec<ffi::AuraColumnSpec> = cnames
            .iter()
            .zip(specs)
            .map(|(cn, lg)| ffi::AuraColumnSpec {
                name: cn.as_ptr(),
                type_: lg,
            })
            .collect();
        let mut keep = Keep::default();
        let arrays: Vec<ffi::AuraArrayIn> = batch
            .columns()
            .iter()
            .map(|bc| array_in(bc, &mut keep))
            .collect();
        self.write_arrays(&specs, &arrays, batch.parent_rows())
    }

    /// One batch in the core's own terms: `rows` rows of Arrow-layout arrays, one per column of `specs`.
    pub(crate) fn write_arrays(
        &mut self,
        specs: &[ffi::AuraColumnSpec],
        arrays: &[ffi::AuraArrayIn],
        rows: usize,
    ) -> Result<()> {
        assert_eq!(specs.len(), arrays.len());
        if self.ptr.is_null() {
            self.open_typed(&[])?;
        }
        let rc = unsafe {
            ffi::aura_writer_write_named(
                self.ptr,
                specs.as_ptr(),
                arrays.as_ptr(),
                specs.len() as u32,
                rows as i64,
            )
        };
        if rows > 0 {
            self.started = true;
        }
        self.check_core(rc, "cannot write")
    }

    /// One batch of parent rows and the child rows they own: `counts` has one or two groups' child rows per parent. With
    /// [`WriteOptions::book`] an order book (two groups, bids and asks), without it a plain table with child rows.
    #[cfg(feature = "parquet")]
    pub(crate) fn write_grouped(
        &mut self,
        (parent_specs, parents): (&[ffi::AuraColumnSpec], &[ffi::AuraArrayIn]),
        counts: &[Vec<i64>],
        (child_specs, children): (&[ffi::AuraColumnSpec], &[ffi::AuraArrayIn]),
    ) -> Result<()> {
        assert_eq!(parent_specs.len(), parents.len());
        assert_eq!(child_specs.len(), children.len());
        if self.ptr.is_null() {
            self.open_typed(&[])?;
        }
        let rows = counts[0].len();
        let rc = unsafe {
            ffi::aura_writer_write_book_grouped(
                self.ptr,
                parent_specs.as_ptr(),
                parents.as_ptr(),
                parents.len() as u32,
                rows as i64,
                counts[0].as_ptr(),
                counts.get(1).map_or(ptr::null(), |c| c.as_ptr()),
                child_specs.as_ptr(),
                children.as_ptr(),
                children.len() as u32,
                counts.iter().flatten().sum(),
            )
        };
        if rows > 0 {
            self.started = true;
        }
        self.check_core(rc, "cannot write")
    }
}

fn axis_word(a: Axis) -> &'static str {
    match a {
        Axis::Parent => "parent",
        Axis::Child => "child",
    }
}

/// The `Column` variant a column accepts, for messages.
fn expected_variant(sl: &ffi::AuraColumn) -> String {
    match sl.phys_kind {
        ffi::AURA_KIND_INT64 if sl.scale == 0 => "Column::Int64".into(),
        ffi::AURA_KIND_INT64 => format!("Column::Fixed64 with scale {}", sl.scale),
        ffi::AURA_KIND_FLOAT64 if sl.scale == crate::RAW_FLOAT_SCALE => {
            "Column::Float64 with raw storage (scale RAW_FLOAT_SCALE)".into()
        }
        ffi::AURA_KIND_FLOAT64 => format!("Column::Float64 with scale {}", sl.scale),
        ffi::AURA_KIND_BOOL => "Column::Bool".into(),
        ffi::AURA_KIND_BYTES16 => "Column::Bytes16".into(),
        ffi::AURA_KIND_STR => "Column::Str or Column::Binary".into(),
        k => format!("an unknown kind {k}"),
    }
}

/// Check that every non-null value of a decimal float column is exact at `scale` (the explicit-schema
/// writer; the core would round it).
fn check_float_column(name: &str, values: &[f64], nulls: Option<&[u8]>, scale: u8) -> Result<()> {
    let first = unsafe {
        ffi::aura_f64_first_inexact(
            values.as_ptr(),
            nulls.map_or(ptr::null(), |n| n.as_ptr()),
            values.len() as i64,
            scale,
        )
    };
    if let Ok(r) = usize::try_from(first) {
        let x = values[r];
        return Err(Error::new(
            ErrorKind::OutOfRange,
            format!(
                "column '{name}' row {r}: {x:?} is not exactly representable with {scale} decimals; \
                 store the column as raw floats (Col::float_raw, Column::raw_f64), use a larger \
                 scale, or keep it with exceptions (Col::with_exceptions)"
            ),
        ));
    }
    Ok(())
}
