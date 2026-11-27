use std::ffi::CString;
use std::os::raw::c_void;
use std::path::Path;
use std::ptr;

use crate::batch::{Batch, Column};
use crate::error::{check, Error, Result};
use crate::ffi;
use crate::schema::Schema;

/// Streaming writer for `.aura` files or in-memory buffers.
pub struct Writer {
    ptr: *mut ffi::AuraWriter,
}

unsafe impl Send for Writer {}

impl Writer {
    pub fn create(path: impl AsRef<Path>, schema: &Schema) -> Result<Self> {
        let path = path.as_ref();
        let cpath = CString::new(path.to_string_lossy().as_bytes())
            .map_err(|_| Error::custom("invalid path"))?;
        let mut ptr = ptr::null_mut();
        let rc = unsafe { ffi::aura_writer_open_file(&mut ptr, cpath.as_ptr(), &schema.raw) };
        if rc == ffi::AURA_ERR_IO {
            return Err(Error::io(
                "cannot create",
                path,
                std::io::Error::last_os_error(),
            ));
        }
        check(rc)?;
        Ok(Self { ptr })
    }

    pub fn create_memory(schema: &Schema) -> Result<Self> {
        let mut ptr = ptr::null_mut();
        check(unsafe { ffi::aura_writer_open_buf(&mut ptr, &schema.raw) })?;
        Ok(Self { ptr })
    }

    pub fn set_metadata(&mut self, key: &str, value: &[u8]) -> Result<()> {
        let ckey = CString::new(key).map_err(|_| Error::custom("invalid metadata key"))?;
        check(unsafe {
            ffi::aura_writer_set_meta(self.ptr, ckey.as_ptr(), value.as_ptr(), value.len() as u32)
        })
    }

    /// Intern `strings` into the dictionary of string column `slot_idx` and return their file-wide ids.
    fn intern(&mut self, slot_idx: usize, strings: &[String]) -> Result<Vec<i32>> {
        let total: usize = strings.iter().map(|s| s.len()).sum();
        let mut bytes = Vec::with_capacity(total);
        let mut offsets = Vec::with_capacity(strings.len() + 1);
        offsets.push(0i64);
        for s in strings {
            bytes.extend_from_slice(s.as_bytes());
            offsets.push(bytes.len() as i64);
        }
        let mut ids = vec![0i32; strings.len()];
        check(unsafe {
            ffi::aura_writer_intern(
                self.ptr,
                slot_idx as u32,
                bytes.as_ptr(),
                offsets.as_ptr(),
                strings.len() as i64,
                ids.as_mut_ptr(),
            )
        })?;
        Ok(ids)
    }

    /// Write one batch. String columns are interned first (see [`Column::Str`]); interned strings stay in
    /// the file's dictionary even if the batch itself is then rejected.
    pub fn write_batch(&mut self, batch: &Batch) -> Result<()> {
        /* Intern each string column's batch-local dictionary and rewrite its ids to file-wide ids */
        let mut str_ids: Vec<Option<Vec<i32>>> = vec![None; batch.columns.len()];
        for (idx, (_, _, col, _)) in batch.columns.iter().enumerate() {
            if let Column::Str { ids, dict } = col {
                let map = self.intern(idx, dict)?;
                let identity = map.iter().enumerate().all(|(i, &g)| g as usize == i);
                let in_range = ids.iter().all(|&id| (id as u32 as usize) < map.len());
                if !(identity && in_range) {
                    /* -1 marks an id outside the batch dictionary: the core rejects it on a non-null row */
                    let remapped = ids
                        .iter()
                        .map(|&id| map.get(id as u32 as usize).copied().unwrap_or(-1))
                        .collect();
                    str_ids[idx] = Some(remapped);
                }
            }
        }

        let mut bool_scratch: Vec<Vec<u8>> = Vec::new();
        let mut cin: Vec<ffi::AuraColIn> = Vec::with_capacity(batch.columns.len());
        for (idx, (_, _, col, nulls)) in batch.columns.iter().enumerate() {
            let nptr = nulls.as_ref().map(|n| n.as_ptr()).unwrap_or(ptr::null());
            match col {
                Column::Int64(v) | Column::Fixed64 { values: v, .. } => cin.push(ffi::AuraColIn {
                    data: v.as_ptr() as *const c_void,
                    nulls: nptr,
                    input_is_f64: 0,
                }),
                Column::Float64 { values, .. } => cin.push(ffi::AuraColIn {
                    data: values.as_ptr() as *const c_void,
                    nulls: nptr,
                    input_is_f64: 1,
                }),
                Column::Bool(v) => {
                    let bytes: Vec<u8> = v.iter().map(|&b| b as u8).collect();
                    bool_scratch.push(bytes);
                    let bptr = bool_scratch.last().unwrap().as_ptr();
                    cin.push(ffi::AuraColIn {
                        data: bptr as *const c_void,
                        nulls: nptr,
                        input_is_f64: 0,
                    });
                }
                Column::Bytes16(v) => cin.push(ffi::AuraColIn {
                    data: v.as_ptr() as *const c_void,
                    nulls: nptr,
                    input_is_f64: 0,
                }),
                Column::Str { ids, .. } => cin.push(ffi::AuraColIn {
                    data: str_ids[idx].as_ref().unwrap_or(ids).as_ptr() as *const c_void,
                    nulls: nptr,
                    input_is_f64: 0,
                }),
            }
        }

        let g_ptrs: Vec<*const i64> = batch.groups.iter().map(|(_, _, v)| v.as_ptr()).collect();
        let gp = if g_ptrs.is_empty() {
            ptr::null()
        } else {
            g_ptrs.as_ptr()
        };

        check(unsafe {
            ffi::aura_writer_write_batch(
                self.ptr,
                batch.parent_rows as i64,
                batch.child_rows as i64,
                gp,
                cin.as_ptr(),
            )
        })
    }

    pub fn finish(self) -> Result<()> {
        check(unsafe { ffi::aura_writer_finish(self.ptr) })
    }

    pub fn finish_into_vec(self) -> Result<Vec<u8>> {
        check(unsafe { ffi::aura_writer_finish(self.ptr) })?;
        let mut len: i64 = 0;
        let p = unsafe { ffi::aura_writer_buf_data(self.ptr, &mut len) };
        if p.is_null() || len < 0 {
            return Err(Error::custom("not an in-memory writer"));
        }
        let slice = unsafe { std::slice::from_raw_parts(p, len as usize) };
        Ok(slice.to_vec())
    }
}

impl Drop for Writer {
    fn drop(&mut self) {
        if !self.ptr.is_null() {
            unsafe { ffi::aura_writer_close(self.ptr) };
        }
    }
}

/// Write a `Batch` to a file path with zero-configuration `AUTO` discovery.
pub fn write(path: impl AsRef<Path>, batch: &Batch) -> Result<()> {
    let schema = batch.infer_schema()?;
    let mut w = Writer::create(path, &schema)?;
    w.write_batch(batch)?;
    w.finish()
}

/// Write a `Batch` to an in-memory `Vec<u8>` with zero-configuration `AUTO` discovery.
pub fn write_to_vec(batch: &Batch) -> Result<Vec<u8>> {
    let schema = batch.infer_schema()?;
    let mut w = Writer::create_memory(&schema)?;
    w.write_batch(batch)?;
    w.finish_into_vec()
}
