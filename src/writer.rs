use std::ffi::{CString, OsString};
use std::fs::OpenOptions;
use std::io;
use std::os::raw::{c_int, c_void};
use std::path::{Path, PathBuf};
use std::ptr;
use std::sync::atomic::{AtomicU64, Ordering};

use crate::batch::{Batch, BatchColumn, Column};
use crate::error::{check, Error, ErrorKind, Result};
use crate::ffi;
use crate::schema::{fixed_name, Axis, Profile, Schema};
use crate::util::path_cstring;

/// Temporary file a file writer writes to, renamed onto `dest` by [`Writer::finish`].
struct Target {
    tmp: PathBuf,
    dest: PathBuf,
}

/// Most metadata entries per file.
pub const MAX_METADATA: usize = ffi::AURA_MAX_META;
/// Longest metadata key, in bytes.
pub const MAX_METADATA_KEY: usize = 4096;
/// Largest metadata value, in bytes (64 MiB).
pub const MAX_METADATA_VALUE: usize = 1 << 26;

/// Largest block size the format accepts.
const MAX_BLOCK_ROWS: u32 = 1 << 24;

/// Streaming writer for `.aura` files or in-memory buffers.
///
/// A file writer writes to a temporary file in the target's directory and renames it onto the target in
/// [`Writer::finish`], so the target is either left as it was or replaced by a complete file. A writer
/// that is dropped without `finish`, or whose `finish` fails, removes its temporary file.
pub struct Writer {
    ptr: *mut ffi::AuraWriter,
    round_floats: bool,
    target: Option<Target>,
    meta_count: usize,
    started: bool,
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

/// Create a new, empty temporary file next to `dest`.
fn create_temp(dest: &Path) -> Result<PathBuf> {
    static COUNTER: AtomicU64 = AtomicU64::new(0);
    let name = dest
        .file_name()
        .ok_or_else(|| Error::custom(format!("'{}' is not a file path", dest.display())))?;
    let dir = match dest.parent() {
        Some(d) if !d.as_os_str().is_empty() => d,
        _ => Path::new("."),
    };
    loop {
        let mut tmp_name = OsString::from(".");
        tmp_name.push(name);
        tmp_name.push(format!(
            ".tmp-{}-{}",
            std::process::id(),
            COUNTER.fetch_add(1, Ordering::Relaxed)
        ));
        let tmp = dir.join(tmp_name);
        match OpenOptions::new().write(true).create_new(true).open(&tmp) {
            Ok(_) => return Ok(tmp),
            Err(e) if e.kind() == io::ErrorKind::AlreadyExists => continue,
            Err(e) => return Err(Error::io("cannot create", dest, e)),
        }
    }
}

impl Writer {
    /// Writer for the file at `path`. An existing file is replaced only when [`Writer::finish`]
    /// succeeds.
    pub fn create(path: impl AsRef<Path>, schema: &Schema) -> Result<Self> {
        check_writer_schema(schema)?;
        let dest = path.as_ref();
        if dest.is_dir() {
            return Err(Error::io(
                "cannot create",
                dest,
                io::Error::other("is a directory"),
            ));
        }
        let tmp = create_temp(dest)?;
        let mut w = Self {
            ptr: ptr::null_mut(),
            round_floats: false,
            meta_count: 0,
            started: false,
            target: Some(Target {
                tmp,
                dest: dest.to_path_buf(),
            }),
        };
        let tmp = &w.target.as_ref().expect("set above").tmp;
        let cpath = path_cstring(tmp)?;
        let mut ptr = ptr::null_mut();
        let rc = unsafe { ffi::aura_writer_open_file(&mut ptr, cpath.as_ptr(), &schema.raw) };
        if rc == ffi::AURA_ERR_IO {
            return Err(Error::io("cannot create", dest, io::Error::last_os_error()));
        }
        check(rc)?;
        w.ptr = ptr;
        Ok(w)
    }

    /// Writer into memory; get the bytes with [`Writer::finish_into_vec`].
    pub fn create_memory(schema: &Schema) -> Result<Self> {
        check_writer_schema(schema)?;
        let mut ptr = ptr::null_mut();
        check(unsafe { ffi::aura_writer_open_buf(&mut ptr, &schema.raw) })?;
        Ok(Self {
            ptr,
            round_floats: false,
            target: None,
            meta_count: 0,
            started: false,
        })
    }

    /// `check` for calls that write: an I/O error names the target file and the OS error.
    fn check_io(&self, rc: c_int, what: &str) -> Result<()> {
        if rc == ffi::AURA_ERR_IO {
            if let Some(t) = &self.target {
                return Err(Error::io(what, &t.dest, io::Error::last_os_error()));
            }
        }
        check(rc)
    }

    /// Whether float columns with a decimal scale may round values that are not exact at that scale
    /// (default `false`).
    ///
    /// With rounding off, writing a value `x` to a `Column::Float64` with decimal scale `s` is an error
    /// unless `round(x * 10^s) / 10^s` gives back exactly `x` (so NaN, infinities and `-0.0` are errors
    /// too). With rounding on, finite values are rounded to `s` decimals; NaN, infinities and values with
    /// `|x| * 10^s > 2^53` are still errors. Raw floats ([`RAW_FLOAT_SCALE`](crate::RAW_FLOAT_SCALE)) are
    /// never rounded.
    pub fn set_float_rounding(&mut self, round: bool) {
        self.round_floats = round;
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
                    check_float_column(name, values, bc.nulls(), *scale, self.round_floats)?;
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
        self.check_io(rc, "cannot write")
    }

    /// Write the dictionaries, the block directory and the trailer, then flush the temporary file to disk
    /// and rename it onto the target path. An in-memory writer ([`Writer::create_memory`]) must be
    /// finished with [`Writer::finish_into_vec`]; calling `finish` on one is an error and the bytes are
    /// dropped.
    pub fn finish(mut self) -> Result<()> {
        if self.target.is_none() {
            return Err(Error::custom(
                "finish on an in-memory writer would drop the file; use finish_into_vec to get its bytes",
            ));
        }
        let rc = unsafe { ffi::aura_writer_finish(self.ptr) };
        self.check_io(rc, "cannot write")?;
        unsafe { ffi::aura_writer_close(self.ptr) };
        self.ptr = ptr::null_mut();
        if let Some(t) = &self.target {
            std::fs::File::open(&t.tmp)
                .and_then(|f| f.sync_all())
                .map_err(|e| Error::io("cannot write", &t.dest, e))?;
            std::fs::rename(&t.tmp, &t.dest)
                .map_err(|e| Error::io("cannot replace", &t.dest, e))?;
            self.target = None;
        }
        Ok(())
    }

    /// Finish an in-memory writer and return the file's bytes.
    pub fn finish_into_vec(self) -> Result<Vec<u8>> {
        if self.target.is_some() {
            return Err(Error::custom(
                "finish_into_vec needs an in-memory writer (Writer::create_memory); use finish",
            ));
        }
        check(unsafe { ffi::aura_writer_finish(self.ptr) })?;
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
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            unsafe { ffi::aura_writer_close(self.ptr) };
        }
        if let Some(t) = &self.target {
            let _ = std::fs::remove_file(&t.tmp);
        }
    }
}

/// Time column choice of [`WriteOptions`].
#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub enum TimeColumn {
    /// The writer picks the first parent integer column named like a time (the default).
    #[default]
    Auto,
    /// This column is the time column.
    Named(String),
    /// The file has no time column.
    None,
}

/// Options for [`write_with`] and [`write_to_vec_with`], which infer the schema from the batch.
#[derive(Debug, Clone, Default)]
pub struct WriteOptions {
    time_column: TimeColumn,
    round_floats: bool,
    block_size: Option<u32>,
    profile: Option<Profile>,
}

impl WriteOptions {
    /// Default options: automatic time column, no float rounding, default block size and profile.
    pub fn new() -> Self {
        Self::default()
    }

    /// Use column `name` as the time column (see [`Schema::with_time_column`]).
    pub fn time_column(mut self, name: &str) -> Self {
        self.time_column = TimeColumn::Named(name.to_string());
        self
    }

    /// Write the file without a time column (see [`Schema::without_time_column`]).
    pub fn no_time_column(mut self) -> Self {
        self.time_column = TimeColumn::None;
        self
    }

    /// Allow rounding of decimal float columns (see [`Writer::set_float_rounding`]).
    pub fn round_floats(mut self, yes: bool) -> Self {
        self.round_floats = yes;
        self
    }

    /// Target parent rows per block (see [`Schema::with_block_size`]).
    pub fn block_size(mut self, rows: u32) -> Self {
        self.block_size = Some(rows);
        self
    }

    /// Encoder profile (see [`Schema::with_profile`]).
    pub fn profile(mut self, profile: Profile) -> Self {
        self.profile = Some(profile);
        self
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
        Ok(s)
    }
}

/// Write `batch` to a file with a schema inferred from it ([`Batch::infer_schema`]) and automatic
/// predictor and time-column choice.
pub fn write(path: impl AsRef<Path>, batch: &Batch) -> Result<()> {
    write_with(path, batch, &WriteOptions::default())
}

/// Write `batch` to an in-memory `Vec<u8>`, like [`write()`].
pub fn write_to_vec(batch: &Batch) -> Result<Vec<u8>> {
    write_to_vec_with(batch, &WriteOptions::default())
}

/// [`write()`] with options.
pub fn write_with(path: impl AsRef<Path>, batch: &Batch, opts: &WriteOptions) -> Result<()> {
    let schema = opts.schema_for(batch)?;
    let mut w = Writer::create(path, &schema)?;
    w.set_float_rounding(opts.round_floats);
    w.write_batch(batch)?;
    w.finish()
}

/// [`write_to_vec`] with options.
pub fn write_to_vec_with(batch: &Batch, opts: &WriteOptions) -> Result<Vec<u8>> {
    let schema = opts.schema_for(batch)?;
    let mut w = Writer::create_memory(&schema)?;
    w.set_float_rounding(opts.round_floats);
    w.write_batch(batch)?;
    w.finish_into_vec()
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

/// Largest tick magnitude the core converts exactly (2^53).
const TICK_LIMIT: f64 = 9_007_199_254_740_992.0;

/// Check that every non-null value of a decimal float column can be stored at `scale`: exactly, or
/// (with `round`) after rounding to `scale` decimals.
fn check_float_column(
    name: &str,
    values: &[f64],
    nulls: Option<&[u8]>,
    scale: u8,
    round: bool,
) -> Result<()> {
    let is_null = |r: usize| nulls.is_some_and(|n| n[r] != 0);
    if round {
        let p10 = 10f64.powi(i32::from(scale));
        for (r, &x) in values.iter().enumerate() {
            let t = x * p10;
            if !is_null(r) && !(-TICK_LIMIT..=TICK_LIMIT).contains(&t) {
                return Err(Error::new(
                    ErrorKind::OutOfRange,
                    format!(
                        "column '{name}' row {r}: {x:?} cannot be stored with {scale} decimals \
                         (only finite values with |x| * 10^{scale} <= 2^53); store the column as \
                         raw floats (Col::float_raw, Column::raw_f64)"
                    ),
                ));
            }
        }
        return Ok(());
    }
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
                 scale, or allow rounding with Writer::set_float_rounding"
            ),
        ));
    }
    Ok(())
}
