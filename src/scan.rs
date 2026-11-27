use std::os::raw::c_int;
use std::path::Path;
use std::ptr;

use crate::error::{check, Error, Result};
use crate::ffi;
use crate::read::File;
use crate::util::unknown_column;

/// Zero-allocation L2-resident block scanner (`for blk in aura::scan("trades.aura")?`).
pub struct Scanner {
    file: File,
    buf: *mut ffi::AuraBlockBuf,
    want_mask: ffi::AuraMask,
    cur_block: i64,
    end_block: i64,
    verify_crc: bool,
}

unsafe impl Send for Scanner {}

pub struct ScanBlock<'a> {
    buf: &'a ffi::AuraBlockBuf,
    schema: ffi::AuraSchema,
}

impl<'a> ScanBlock<'a> {
    pub fn parent_rows(&self) -> usize {
        self.buf.parent_rows as usize
    }

    pub fn child_rows(&self) -> usize {
        self.buf.child_rows as usize
    }

    pub fn i64_slice(&self, slot_idx: usize) -> Option<&[i64]> {
        if slot_idx >= self.schema.num_slots as usize || self.buf.col_is_f64[slot_idx] != 0 {
            return None;
        }
        let sl = &self.schema.slots[slot_idx];
        if sl.phys_kind != ffi::AURA_KIND_INT64 && sl.phys_kind != ffi::AURA_KIND_FLOAT64 {
            return None;
        }
        let n = if sl.axis == 0 {
            self.buf.parent_rows as usize
        } else {
            self.buf.child_rows as usize
        };
        let p = self.buf.cols[slot_idx] as *const i64;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    pub fn f64_slice(&self, slot_idx: usize) -> Option<&[f64]> {
        if slot_idx >= self.schema.num_slots as usize || self.buf.col_is_f64[slot_idx] == 0 {
            return None;
        }
        let sl = &self.schema.slots[slot_idx];
        let n = if sl.axis == 0 {
            self.buf.parent_rows as usize
        } else {
            self.buf.child_rows as usize
        };
        let p = self.buf.cols[slot_idx] as *const f64;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }

    pub fn u8_slice(&self, slot_idx: usize) -> Option<&[u8]> {
        if slot_idx >= self.schema.num_slots as usize {
            return None;
        }
        let sl = &self.schema.slots[slot_idx];
        if sl.phys_kind != ffi::AURA_KIND_BOOL {
            return None;
        }
        let n = if sl.axis == 0 {
            self.buf.parent_rows as usize
        } else {
            self.buf.child_rows as usize
        };
        let p = self.buf.cols[slot_idx] as *const u8;
        if p.is_null() {
            None
        } else {
            Some(unsafe { std::slice::from_raw_parts(p, n) })
        }
    }
}

pub fn scan(path: impl AsRef<Path>) -> Result<Scanner> {
    let file = File::open(path)?;
    let schema = file.schema();
    let nslots = schema.num_slots();
    let want_mask = ffi::AuraMask::first(nslots);
    let buf = unsafe { ffi::aura_block_buf_create(&schema.raw, ptr::null()) };
    if buf.is_null() {
        return Err(Error::custom("failed to allocate scan buffer"));
    }
    let nb = file.num_blocks() as i64;
    Ok(Scanner {
        file,
        buf,
        want_mask,
        cur_block: 0,
        end_block: nb,
        verify_crc: false,
    })
}

impl Scanner {
    pub fn with_columns(mut self, cols: &[&str]) -> Result<Self> {
        let schema = self.file.schema();
        let mut m = ffi::AuraMask::default();
        for &c in cols {
            let mut found = None;
            for i in 0..schema.num_slots() {
                if schema.slot_name(i) == c {
                    found = Some(i);
                    break;
                }
            }
            let idx = found.ok_or_else(|| unknown_column(&schema, c))?;
            m.set(idx);
        }
        self.want_mask = m;
        Ok(self)
    }

    pub fn verify_crc(mut self, yes: bool) -> Self {
        self.verify_crc = yes;
        self
    }

    pub fn next_block(&mut self) -> Result<Option<ScanBlock<'_>>> {
        if self.cur_block >= self.end_block {
            return Ok(None);
        }
        let b = self.cur_block;
        self.cur_block += 1;
        check(unsafe {
            ffi::aura_file_scan_block(
                self.file.ptr,
                b,
                &self.want_mask,
                self.buf,
                self.verify_crc as c_int,
            )
        })?;
        Ok(Some(ScanBlock {
            buf: unsafe { &*self.buf },
            schema: self.file.schema().raw,
        }))
    }
}

impl Drop for Scanner {
    fn drop(&mut self) {
        if !self.buf.is_null() {
            unsafe { ffi::aura_block_buf_destroy(self.buf) };
        }
    }
}
