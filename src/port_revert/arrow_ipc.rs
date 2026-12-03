//! Tier 2 Uncompressed Arrow IPC (File & Stream) port + byte-exact SHA-256 revert.
//!
//! Uses a lean, zero-dependency Flatbuffers reader for Apache Arrow IPC `Message`, `Schema`,
//! and `RecordBatch` headers, writing column buffers directly into Aura's C core in native Arrow
//! layout (preserving all 24 Arrow logical types) and reconstructing byte-exact IPC frames on
//! `aura revert`.

use std::ffi::CString;
use std::os::raw::{c_char, c_void};
use std::ptr;

use crate::error::{check_last, Error, Result};
use crate::ffi;
use crate::read::File;

use super::{
    hex_sha256, read_bytes, read_u8, read_uv, write_bytes, write_uv, OuterKind, PortOptions,
    RevertEnvelope, SourceKind, Unwrapped, REVERT_ATTACHMENT_NAME,
};

const ARROW_FILE_MAGIC: &[u8; 6] = b"ARROW1";
const IPC_CONTINUATION: u32 = 0xFFFF_FFFF;

// ================================================================================================
// Minimal bounds-checked Flatbuffers table reader
// ================================================================================================

struct Fb<'a>(&'a [u8]);

impl<'a> Fb<'a> {
    fn u8_at(&self, off: usize) -> Result<u8> {
        self.0
            .get(off)
            .copied()
            .ok_or_else(|| Error::custom("Arrow IPC Flatbuffer truncated"))
    }
    fn i16_at(&self, off: usize) -> Result<i16> {
        let s = self
            .0
            .get(off..off + 2)
            .ok_or_else(|| Error::custom("Arrow IPC Flatbuffer truncated"))?;
        Ok(i16::from_le_bytes([s[0], s[1]]))
    }
    fn u16_at(&self, off: usize) -> Result<u16> {
        let s = self
            .0
            .get(off..off + 2)
            .ok_or_else(|| Error::custom("Arrow IPC Flatbuffer truncated"))?;
        Ok(u16::from_le_bytes([s[0], s[1]]))
    }
    fn i32_at(&self, off: usize) -> Result<i32> {
        let s = self
            .0
            .get(off..off + 4)
            .ok_or_else(|| Error::custom("Arrow IPC Flatbuffer truncated"))?;
        Ok(i32::from_le_bytes([s[0], s[1], s[2], s[3]]))
    }
    fn u32_at(&self, off: usize) -> Result<u32> {
        let s = self
            .0
            .get(off..off + 4)
            .ok_or_else(|| Error::custom("Arrow IPC Flatbuffer truncated"))?;
        Ok(u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
    }
    fn i64_at(&self, off: usize) -> Result<i64> {
        let s = self
            .0
            .get(off..off + 8)
            .ok_or_else(|| Error::custom("Arrow IPC Flatbuffer truncated"))?;
        Ok(i64::from_le_bytes([
            s[0], s[1], s[2], s[3], s[4], s[5], s[6], s[7],
        ]))
    }

    fn root_table(&self) -> Result<usize> {
        let off = self.u32_at(0)? as usize;
        if off >= self.0.len() {
            return Err(Error::custom("Arrow IPC Flatbuffer root out of bounds"));
        }
        Ok(off)
    }

    fn field_off(&self, table: usize, slot: usize) -> Result<Option<usize>> {
        let vrel = self.i32_at(table)?;
        let vtable = (table as isize - vrel as isize) as usize;
        let vlen = self.u16_at(vtable)? as usize;
        let fslot = 4 + slot * 2;
        if fslot + 2 > vlen {
            return Ok(None);
        }
        let rel = self.u16_at(vtable + fslot)? as usize;
        if rel == 0 {
            return Ok(None);
        }
        let pos = table + rel;
        if pos >= self.0.len() {
            return Err(Error::custom("Arrow IPC Flatbuffer field out of bounds"));
        }
        Ok(Some(pos))
    }

    fn follow_table(&self, pos: usize) -> Result<usize> {
        let rel = self.u32_at(pos)? as usize;
        let target = pos + rel;
        if target >= self.0.len() {
            return Err(Error::custom(
                "Arrow IPC Flatbuffer table ref out of bounds",
            ));
        }
        Ok(target)
    }

    fn read_str(&self, pos: usize) -> Result<&'a str> {
        let s = self.follow_table(pos)?;
        let len = self.u32_at(s)? as usize;
        let bytes = self
            .0
            .get(s + 4..s + 4 + len)
            .ok_or_else(|| Error::custom("Arrow IPC Flatbuffer string out of bounds"))?;
        std::str::from_utf8(bytes)
            .map_err(|_| Error::custom("Arrow IPC Flatbuffer string invalid UTF-8"))
    }

    fn read_vec(&self, pos: usize) -> Result<(usize, usize)> {
        let v = self.follow_table(pos)?;
        let len = self.u32_at(v)? as usize;
        Ok((v + 4, len))
    }
}

#[derive(Clone)]
struct IpcField {
    name: String,
    logical: ffi::AuraLogical,
    buf_layout: BufLayout,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum BufLayout {
    Null,         // 0 buffers
    Bool,         // [validity, bitmap]
    Fixed(usize), // [validity, fixed_bytes(width)]
    Var32,        // [validity, offsets_i32, data]
    Var64,        // [validity, offsets_i64, data]
}

fn parse_arrow_schema(fb: &Fb<'_>, schema_tbl: usize) -> Result<Vec<IpcField>> {
    let Some(fpos) = fb.field_off(schema_tbl, 1)? else {
        return Ok(Vec::new());
    };
    let (vdata, nfields) = fb.read_vec(fpos)?;
    let mut fields = Vec::with_capacity(nfields);
    for i in 0..nfields {
        let ftbl = fb.follow_table(vdata + i * 4)?;
        if fb.field_off(ftbl, 4)?.is_some() {
            return Err(Error::custom(
                "Arrow IPC dictionary-encoded fields are not supported in Tier 2 raw IPC revert yet",
            ));
        }
        let name = match fb.field_off(ftbl, 0)? {
            Some(p) => fb.read_str(p)?.to_owned(),
            None => format!("c{i}"),
        };
        let type_type = match fb.field_off(ftbl, 2)? {
            Some(p) => fb.u8_at(p)?,
            None => 0,
        };
        let type_tbl = match fb.field_off(ftbl, 3)? {
            Some(p) => Some(fb.follow_table(p)?),
            None => None,
        };

        let (mut logical, buf_layout) = match type_type {
            1 => (ffi::AuraLogical::of(ffi::AURA_T_NULL), BufLayout::Null),
            2 => {
                let tt =
                    type_tbl.ok_or_else(|| Error::custom("Arrow IPC Int missing type table"))?;
                let bw = fb
                    .field_off(tt, 0)?
                    .map(|p| fb.i32_at(p))
                    .transpose()?
                    .unwrap_or(64);
                let signed = fb
                    .field_off(tt, 1)?
                    .map(|p| fb.u8_at(p))
                    .transpose()?
                    .unwrap_or(0)
                    != 0;
                let (t, w) = match (bw, signed) {
                    (8, true) => (ffi::AURA_T_INT8, 1),
                    (16, true) => (ffi::AURA_T_INT16, 2),
                    (32, true) => (ffi::AURA_T_INT32, 4),
                    (64, true) => (ffi::AURA_T_INT64, 8),
                    (8, false) => (ffi::AURA_T_UINT8, 1),
                    (16, false) => (ffi::AURA_T_UINT16, 2),
                    (32, false) => (ffi::AURA_T_UINT32, 4),
                    (64, false) => (ffi::AURA_T_UINT64, 8),
                    _ => {
                        return Err(Error::custom(format!(
                            "unsupported Arrow Int bitWidth {bw}"
                        )))
                    }
                };
                (ffi::AuraLogical::of(t), BufLayout::Fixed(w))
            }
            3 => {
                let tt =
                    type_tbl.ok_or_else(|| Error::custom("Arrow IPC Float missing type table"))?;
                let prec = fb
                    .field_off(tt, 0)?
                    .map(|p| fb.i16_at(p))
                    .transpose()?
                    .unwrap_or(0);
                match prec {
                    0 => (
                        ffi::AuraLogical::of(ffi::AURA_T_FLOAT16),
                        BufLayout::Fixed(2),
                    ),
                    1 => (
                        ffi::AuraLogical::of(ffi::AURA_T_FLOAT32),
                        BufLayout::Fixed(4),
                    ),
                    2 => (
                        ffi::AuraLogical::of(ffi::AURA_T_FLOAT64),
                        BufLayout::Fixed(8),
                    ),
                    _ => {
                        return Err(Error::custom(format!(
                            "unsupported Arrow Float precision {prec}"
                        )))
                    }
                }
            }
            4 => (ffi::AuraLogical::of(ffi::AURA_T_BINARY), BufLayout::Var32),
            5 => (ffi::AuraLogical::of(ffi::AURA_T_STRING), BufLayout::Var32),
            6 => (ffi::AuraLogical::of(ffi::AURA_T_BOOL), BufLayout::Bool),
            7 => {
                let tt = type_tbl
                    .ok_or_else(|| Error::custom("Arrow IPC Decimal missing type table"))?;
                let prec = fb
                    .field_off(tt, 0)?
                    .map(|p| fb.i32_at(p))
                    .transpose()?
                    .unwrap_or(38) as u8;
                let scale = fb
                    .field_off(tt, 1)?
                    .map(|p| fb.i32_at(p))
                    .transpose()?
                    .unwrap_or(0) as u8;
                let bw = fb
                    .field_off(tt, 2)?
                    .map(|p| fb.i32_at(p))
                    .transpose()?
                    .unwrap_or(128);
                let width = (bw / 8) as u8;
                let mut l = ffi::AuraLogical::of(ffi::AURA_T_DECIMAL);
                l.dec_width = width;
                l.dec_precision = prec;
                l.dec_scale = scale;
                (l, BufLayout::Fixed(width as usize))
            }
            8 => {
                let tt =
                    type_tbl.ok_or_else(|| Error::custom("Arrow IPC Date missing type table"))?;
                let unit = fb
                    .field_off(tt, 0)?
                    .map(|p| fb.i16_at(p))
                    .transpose()?
                    .unwrap_or(1);
                if unit == 0 {
                    (
                        ffi::AuraLogical::of(ffi::AURA_T_DATE32),
                        BufLayout::Fixed(4),
                    )
                } else {
                    (
                        ffi::AuraLogical::of(ffi::AURA_T_DATE64),
                        BufLayout::Fixed(8),
                    )
                }
            }
            9 => {
                let tt =
                    type_tbl.ok_or_else(|| Error::custom("Arrow IPC Time missing type table"))?;
                let unit = fb
                    .field_off(tt, 0)?
                    .map(|p| fb.i16_at(p))
                    .transpose()?
                    .unwrap_or(1) as u8;
                let bw = fb
                    .field_off(tt, 1)?
                    .map(|p| fb.i32_at(p))
                    .transpose()?
                    .unwrap_or(32);
                let mut l = ffi::AuraLogical::of(if bw == 32 {
                    ffi::AURA_T_TIME32
                } else {
                    ffi::AURA_T_TIME64
                });
                l.unit = unit;
                (l, BufLayout::Fixed((bw / 8) as usize))
            }
            10 => {
                let tt = type_tbl
                    .ok_or_else(|| Error::custom("Arrow IPC Timestamp missing type table"))?;
                let unit = fb
                    .field_off(tt, 0)?
                    .map(|p| fb.i16_at(p))
                    .transpose()?
                    .unwrap_or(0) as u8;
                let mut l = ffi::AuraLogical::of(ffi::AURA_T_TIMESTAMP);
                l.unit = unit;
                if let Some(tzp) = fb.field_off(tt, 1)? {
                    let tz = fb.read_str(tzp)?;
                    let bytes = tz.as_bytes();
                    let n = bytes.len().min(ffi::AURA_MAX_TZ);
                    for (k, &b) in bytes[..n].iter().enumerate() {
                        l.tz[k] = b as c_char;
                    }
                }
                (l, BufLayout::Fixed(8))
            }
            15 => {
                let tt = type_tbl
                    .ok_or_else(|| Error::custom("Arrow IPC FixedSizeBinary missing type table"))?;
                let bw = fb
                    .field_off(tt, 0)?
                    .map(|p| fb.i32_at(p))
                    .transpose()?
                    .unwrap_or(16) as u32;
                let mut l = ffi::AuraLogical::of(ffi::AURA_T_FIXED_BINARY);
                l.fixed_width = bw;
                (l, BufLayout::Fixed(bw as usize))
            }
            18 => {
                let tt = type_tbl
                    .ok_or_else(|| Error::custom("Arrow IPC Duration missing type table"))?;
                let unit = fb
                    .field_off(tt, 0)?
                    .map(|p| fb.i16_at(p))
                    .transpose()?
                    .unwrap_or(1) as u8;
                let mut l = ffi::AuraLogical::of(ffi::AURA_T_DURATION);
                l.unit = unit;
                (l, BufLayout::Fixed(8))
            }
            19 => {
                let mut l = ffi::AuraLogical::of(ffi::AURA_T_BINARY);
                l.hold = ffi::AURA_HOLD_LARGE;
                (l, BufLayout::Var64)
            }
            20 => {
                let mut l = ffi::AuraLogical::of(ffi::AURA_T_STRING);
                l.hold = ffi::AURA_HOLD_LARGE;
                (l, BufLayout::Var64)
            }
            other => {
                return Err(Error::custom(format!(
                    "unsupported Arrow IPC field type code {other} on column '{name}'"
                )))
            }
        };
        if logical.type_ == ffi::AURA_T_STRING || logical.type_ == ffi::AURA_T_BINARY {
            logical.hold = if buf_layout == BufLayout::Var64 {
                ffi::AURA_HOLD_LARGE
            } else {
                ffi::AURA_HOLD_PLAIN
            };
        }
        fields.push(IpcField {
            name,
            logical,
            buf_layout,
        });
    }
    Ok(fields)
}

pub(crate) fn looks_like_arrow_ipc(payload: &[u8]) -> bool {
    if payload.len() >= 14
        && &payload[..6] == ARROW_FILE_MAGIC
        && &payload[payload.len() - 6..] == ARROW_FILE_MAGIC
    {
        return true;
    }
    if payload.len() >= 16
        && u32::from_le_bytes([payload[0], payload[1], payload[2], payload[3]]) == IPC_CONTINUATION
    {
        let mlen = u32::from_le_bytes([payload[4], payload[5], payload[6], payload[7]]) as usize;
        if mlen >= 16 && 8 + mlen <= payload.len() {
            let fb = Fb(&payload[8..8 + mlen]);
            if let Ok(root) = fb.root_table() {
                if let Ok(Some(htp)) = fb.field_off(root, 1) {
                    if let Ok(1) = fb.u8_at(htp) {
                        return true;
                    }
                }
            }
        }
    }
    false
}

struct BufDesc {
    col_idx: u16,
    role: u8, // 0=validity, 1=fixed/bool, 2=offs32, 3=offs64, 4=var_data, 5=verbatim
    offset: usize,
    length: usize,
    verbatim: Vec<u8>,
}

enum Segment {
    Raw(Vec<u8>),
    BatchBody {
        batch_rows: usize,
        body_len: usize,
        buffers: Vec<BufDesc>,
    },
}

fn slice_bitmap(src: &[u8], bit_start: usize, nbits: usize, dst: &mut [u8]) {
    let nbytes = nbits.div_ceil(8);
    let lim = nbytes.min(dst.len());
    let out = &mut dst[..lim];
    out.fill(0);
    if (bit_start & 7) == 0 {
        let b0 = bit_start >> 3;
        let copy = out.len().min(src.len().saturating_sub(b0));
        out[..copy].copy_from_slice(&src[b0..b0 + copy]);
        let rem = nbits & 7;
        if rem != 0 && !out.is_empty() {
            out[nbytes - 1] &= (1u8 << rem) - 1;
        }
    } else {
        for i in 0..nbits {
            let sb = bit_start + i;
            if sb >> 3 < src.len() && ((src[sb >> 3] >> (sb & 7)) & 1) != 0 {
                out[i >> 3] |= 1u8 << (i & 7);
            }
        }
    }
}

fn fill_all_valid_bitmap(nbits: usize, dst: &mut [u8]) {
    let nbytes = nbits.div_ceil(8);
    let lim = nbytes.min(dst.len());
    let out = &mut dst[..lim];
    out.fill(0xFF);
    let rem = nbits & 7;
    if rem != 0 && !out.is_empty() {
        out[nbytes - 1] = (1u8 << rem) - 1;
    }
}

/// Extract diff patches between `rebuilt` and `orig` for one RecordBatch body.
fn diff_patches(
    batch_idx: usize,
    rebuilt: &[u8],
    orig: &[u8],
    out: &mut Vec<(usize, usize, Vec<u8>)>,
) {
    let n = orig.len().min(rebuilt.len());
    let mut i = 0usize;
    while i < n {
        if rebuilt[i] == orig[i] {
            i += 1;
            continue;
        }
        let start = i;
        while i < n && (rebuilt[i] != orig[i] || (i + 1 < n && rebuilt[i + 1] != orig[i + 1])) {
            i += 1;
        }
        out.push((batch_idx, start, orig[start..i].to_vec()));
    }
}

/// Write Arrow IPC batches directly via Aura's C typed writer, then reconstruct each batch body
/// to collect sparse byte patches (if any non-zero padding / trailing bits exist).
pub(crate) fn port_arrow_ipc(
    payload: &[u8],
    payload_sha: [u8; 32],
    unwrapped: &Unwrapped,
    opts: &PortOptions,
) -> Result<(Vec<u8>, usize)> {
    let is_file = payload.len() >= 14
        && &payload[..6] == ARROW_FILE_MAGIC
        && &payload[payload.len() - 6..] == ARROW_FILE_MAGIC;

    let mut pos = 0usize;
    let mut segments: Vec<Segment> = Vec::new();
    let mut raw_run_start = 0usize;
    let mut fields: Vec<IpcField> = Vec::new();
    let mut batches_raw: Vec<(usize, &[u8], Vec<BufDesc>)> = Vec::new(); // (rows, orig_body, descs)

    if is_file {
        // "ARROW1\0\0" = 8 bytes
        if payload.len() < 14 {
            return Err(Error::custom("Arrow IPC file too short"));
        }
        pos = 8;
    }

    let end_limit = if is_file {
        let flen = u32::from_le_bytes([
            payload[payload.len() - 10],
            payload[payload.len() - 9],
            payload[payload.len() - 8],
            payload[payload.len() - 7],
        ]) as usize;
        payload
            .len()
            .checked_sub(10 + flen)
            .ok_or_else(|| Error::custom("Arrow IPC footer length out of bounds"))?
    } else {
        payload.len()
    };

    while pos < end_limit {
        if pos + 4 > end_limit {
            break;
        }
        let word = u32::from_le_bytes([
            payload[pos],
            payload[pos + 1],
            payload[pos + 2],
            payload[pos + 3],
        ]);
        let (meta_start, meta_len) = if word == IPC_CONTINUATION {
            if pos + 8 > end_limit {
                return Err(Error::custom("Arrow IPC truncated continuation header"));
            }
            let ml = u32::from_le_bytes([
                payload[pos + 4],
                payload[pos + 5],
                payload[pos + 6],
                payload[pos + 7],
            ]) as usize;
            if ml == 0 {
                // EOS marker
                break;
            }
            (pos + 8, ml)
        } else if word == 0 {
            break;
        } else {
            (pos + 4, word as usize)
        };
        let meta_end = meta_start
            .checked_add(meta_len)
            .ok_or_else(|| Error::custom("Arrow IPC metadata length overflow"))?;
        if meta_end > end_limit {
            return Err(Error::custom("Arrow IPC metadata extends past end"));
        }
        let fb = Fb(&payload[meta_start..meta_end]);
        let root = fb.root_table()?;
        let header_type = fb
            .field_off(root, 1)?
            .map(|p| fb.u8_at(p))
            .transpose()?
            .unwrap_or(0);
        let header_tbl = fb
            .field_off(root, 2)?
            .map(|p| fb.follow_table(p))
            .transpose()?;
        let body_len = fb
            .field_off(root, 3)?
            .map(|p| fb.i64_at(p))
            .transpose()?
            .unwrap_or(0) as usize;
        let body_start = meta_end;
        let body_end = body_start
            .checked_add(body_len)
            .ok_or_else(|| Error::custom("Arrow IPC body length overflow"))?;
        if body_end > end_limit {
            return Err(Error::custom("Arrow IPC RecordBatch body extends past end"));
        }

        match header_type {
            1 => {
                // Schema
                let stbl = header_tbl.ok_or_else(|| Error::custom("Arrow IPC Schema missing"))?;
                fields = parse_arrow_schema(&fb, stbl)?;
                pos = body_end;
            }
            3 => {
                // RecordBatch
                let rbtbl =
                    header_tbl.ok_or_else(|| Error::custom("Arrow IPC RecordBatch missing"))?;
                if fb.field_off(rbtbl, 3)?.is_some() {
                    return Err(Error::custom(
                        "Arrow IPC RecordBatch uses body compression (LZ4/ZSTD); Tier 2 Arrow IPC requires uncompressed IPC",
                    ));
                }
                let batch_rows = fb
                    .field_off(rbtbl, 0)?
                    .map(|p| fb.i64_at(p))
                    .transpose()?
                    .unwrap_or(0) as usize;
                let (bdata, nbufs) = match fb.field_off(rbtbl, 2)? {
                    Some(p) => fb.read_vec(p)?,
                    None => (0, 0),
                };

                // Flush accumulated raw framing bytes up through body_start.
                if body_start > raw_run_start {
                    segments.push(Segment::Raw(payload[raw_run_start..body_start].to_vec()));
                }

                let orig_body = &payload[body_start..body_end];
                let mut descs = Vec::with_capacity(nbufs);
                let mut bi = 0usize;
                for (ci, f) in fields.iter().enumerate() {
                    let read_buf = |idx: usize| -> Result<(usize, usize)> {
                        if idx >= nbufs {
                            return Err(Error::custom("Arrow IPC buffer count mismatch"));
                        }
                        let off = fb.i64_at(bdata + idx * 16)? as usize;
                        let len = fb.i64_at(bdata + idx * 16 + 8)? as usize;
                        if off + len > orig_body.len() {
                            return Err(Error::custom("Arrow IPC buffer slice out of body bounds"));
                        }
                        Ok((off, len))
                    };
                    match f.buf_layout {
                        BufLayout::Null => {}
                        BufLayout::Bool | BufLayout::Fixed(_) => {
                            let (vo, vl) = read_buf(bi)?;
                            bi += 1;
                            descs.push(BufDesc {
                                col_idx: ci as u16,
                                role: 0,
                                offset: vo,
                                length: vl,
                                verbatim: Vec::new(),
                            });
                            let (doff, dlen) = read_buf(bi)?;
                            bi += 1;
                            descs.push(BufDesc {
                                col_idx: ci as u16,
                                role: 1,
                                offset: doff,
                                length: dlen,
                                verbatim: Vec::new(),
                            });
                        }
                        BufLayout::Var32 => {
                            let (vo, vl) = read_buf(bi)?;
                            bi += 1;
                            let (oo, ol) = read_buf(bi)?;
                            bi += 1;
                            let (doff, dlen) = read_buf(bi)?;
                            bi += 1;
                            descs.push(BufDesc {
                                col_idx: ci as u16,
                                role: 0,
                                offset: vo,
                                length: vl,
                                verbatim: Vec::new(),
                            });
                            descs.push(BufDesc {
                                col_idx: ci as u16,
                                role: 2,
                                offset: oo,
                                length: ol,
                                verbatim: Vec::new(),
                            });
                            descs.push(BufDesc {
                                col_idx: ci as u16,
                                role: 4,
                                offset: doff,
                                length: dlen,
                                verbatim: Vec::new(),
                            });
                        }
                        BufLayout::Var64 => {
                            let (vo, vl) = read_buf(bi)?;
                            bi += 1;
                            let (oo, ol) = read_buf(bi)?;
                            bi += 1;
                            let (doff, dlen) = read_buf(bi)?;
                            bi += 1;
                            descs.push(BufDesc {
                                col_idx: ci as u16,
                                role: 0,
                                offset: vo,
                                length: vl,
                                verbatim: Vec::new(),
                            });
                            descs.push(BufDesc {
                                col_idx: ci as u16,
                                role: 3,
                                offset: oo,
                                length: ol,
                                verbatim: Vec::new(),
                            });
                            descs.push(BufDesc {
                                col_idx: ci as u16,
                                role: 4,
                                offset: doff,
                                length: dlen,
                                verbatim: Vec::new(),
                            });
                        }
                    }
                }
                // Preserve any extra buffers verbatim.
                while bi < nbufs {
                    let off = fb.i64_at(bdata + bi * 16)? as usize;
                    let len = fb.i64_at(bdata + bi * 16 + 8)? as usize;
                    descs.push(BufDesc {
                        col_idx: 0xFFFF,
                        role: 5,
                        offset: off,
                        length: len,
                        verbatim: orig_body[off..off + len].to_vec(),
                    });
                    bi += 1;
                }

                batches_raw.push((batch_rows, orig_body, descs));
                // Placeholder segment; descs moved into segment after writing.
                segments.push(Segment::BatchBody {
                    batch_rows,
                    body_len,
                    buffers: Vec::new(),
                });
                raw_run_start = body_end;
                pos = body_end;
            }
            _ => {
                // DictionaryBatch or other metadata message: keep verbatim in raw framing segment.
                pos = body_end;
            }
        }
    }

    if raw_run_start < payload.len() {
        segments.push(Segment::Raw(payload[raw_run_start..].to_vec()));
    }
    if fields.is_empty() || batches_raw.is_empty() {
        return Err(Error::custom(
            "Arrow IPC input contains no Schema or no RecordBatches",
        ));
    }

    // Write all RecordBatches into an in-memory Aura writer via C typed writer API.
    let cnames: Vec<CString> = fields
        .iter()
        .map(|f| {
            let clean: String = f.name.chars().take(63).collect();
            CString::new(clean).map_err(|_| Error::custom("NUL in Arrow column name"))
        })
        .collect::<Result<_>>()?;
    let specs: Vec<ffi::AuraColumnSpec> = fields
        .iter()
        .zip(&cnames)
        .map(|(f, cn)| ffi::AuraColumnSpec {
            name: cn.as_ptr(),
            type_: f.logical,
        })
        .collect();

    // First pass: write columns into a temporary Aura file in memory (no attachment yet) so we can
    // read back exact Aura buffers and compute minimal byte patches against each original batch body!
    let build_aura = |att: Option<&[u8]>, env_opt: Option<&RevertEnvelope>| -> Result<Vec<u8>> {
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
        struct Guard(*mut ffi::AuraWriter);
        impl Drop for Guard {
            fn drop(&mut self) {
                unsafe { ffi::aura_writer_close(self.0) };
            }
        }
        let _g = Guard(wptr);

        if let Some(env) = env_opt {
            let set_m = |k: &str, v: &[u8]| -> Result<()> {
                let ck = CString::new(k).unwrap();
                check_last(unsafe {
                    ffi::aura_writer_set_meta(wptr, ck.as_ptr(), v.as_ptr(), v.len() as u32)
                })
            };
            set_m("source.kind", b"arrow-ipc")?;
            set_m("source.sha256", hex_sha256(&env.payload_sha256).as_bytes())?;
            if let Some(ol) = env.outer_kind.label() {
                set_m("source.outer", ol.as_bytes())?;
            }
            if let Some(os) = env.outer_sha256 {
                set_m("source.outer_sha256", hex_sha256(&os).as_bytes())?;
            }
            if let Some(ref nm) = env.inner_name {
                if env.outer_kind != OuterKind::None {
                    set_m("source.inner_name", nm.as_bytes())?;
                }
            }
        }

        for &(batch_rows, orig_body, ref descs) in &batches_raw {
            if batch_rows == 0 {
                continue;
            }
            let mut arrays = Vec::with_capacity(fields.len());
            let mut temp_offs32: Vec<Vec<i32>> = Vec::new();
            let mut temp_offs64: Vec<Vec<i64>> = Vec::new();
            let mut temp_data: Vec<Vec<u8>> = Vec::new();

            for (ci, f) in fields.iter().enumerate() {
                let mut arr = ffi::AuraArrayIn {
                    values: ptr::null(),
                    offsets: ptr::null(),
                    validity: ptr::null(),
                    offset: 0,
                    flags: 0,
                    dict_offsets: ptr::null(),
                    dict_bytes: ptr::null(),
                    dict_len: 0,
                };
                for d in descs.iter().filter(|d| d.col_idx == ci as u16) {
                    let slice = &orig_body[d.offset..d.offset + d.length];
                    match d.role {
                        0 if !slice.is_empty() => arr.validity = slice.as_ptr(),
                        1 if !slice.is_empty() => arr.values = slice.as_ptr() as *const c_void,
                        2 => {
                            // If offsets[0] != 0, rebase for Aura writer.
                            let first = if slice.len() >= 4 {
                                i32::from_le_bytes([slice[0], slice[1], slice[2], slice[3]])
                            } else {
                                0
                            };
                            if first != 0 {
                                let mut rebased = Vec::with_capacity(batch_rows + 1);
                                for k in 0..=batch_rows {
                                    let v = i32::from_le_bytes([
                                        slice[4 * k],
                                        slice[4 * k + 1],
                                        slice[4 * k + 2],
                                        slice[4 * k + 3],
                                    ]);
                                    rebased.push(v - first);
                                }
                                arr.offsets = rebased.as_ptr() as *const c_void;
                                temp_offs32.push(rebased);
                            } else {
                                arr.offsets = slice.as_ptr() as *const c_void;
                            }
                        }
                        3 => {
                            arr.flags |= ffi::AURA_IN_OFFSETS64;
                            let first = if slice.len() >= 8 {
                                i64::from_le_bytes(slice[..8].try_into().unwrap())
                            } else {
                                0
                            };
                            if first != 0 {
                                let mut rebased = Vec::with_capacity(batch_rows + 1);
                                for k in 0..=batch_rows {
                                    let v = i64::from_le_bytes(
                                        slice[8 * k..8 * k + 8].try_into().unwrap(),
                                    );
                                    rebased.push(v - first);
                                }
                                arr.offsets = rebased.as_ptr() as *const c_void;
                                temp_offs64.push(rebased);
                            } else {
                                arr.offsets = slice.as_ptr() as *const c_void;
                            }
                        }
                        4 => {
                            // Find base offset if offsets[0] != 0.
                            let base_off: usize = descs
                                .iter()
                                .find(|x| x.col_idx == ci as u16 && (x.role == 2 || x.role == 3))
                                .map(|od| {
                                    let os = &orig_body[od.offset..od.offset + od.length];
                                    if od.role == 2 && os.len() >= 4 {
                                        i32::from_le_bytes([os[0], os[1], os[2], os[3]]) as usize
                                    } else if od.role == 3 && os.len() >= 8 {
                                        i64::from_le_bytes(os[..8].try_into().unwrap()) as usize
                                    } else {
                                        0
                                    }
                                })
                                .unwrap_or(0);
                            if base_off > 0 && base_off <= slice.len() {
                                let sub = slice[base_off..].to_vec();
                                arr.values = sub.as_ptr() as *const c_void;
                                temp_data.push(sub);
                            } else if !slice.is_empty() {
                                arr.values = slice.as_ptr() as *const c_void;
                            } else {
                                // Non-null dummy pointer for empty string buffer
                                arr.values = b"".as_ptr() as *const c_void;
                            }
                        }
                        _ => {}
                    }
                }
                if f.buf_layout == BufLayout::Null {
                    arr.values = ptr::null();
                    arr.validity = ptr::null();
                }
                arrays.push(arr);
            }
            check_last(unsafe {
                ffi::aura_writer_write(wptr, arrays.as_ptr(), batch_rows as i64)
            })?;
            drop(temp_offs32);
            drop(temp_offs64);
            drop(temp_data);
        }

        if let Some(att_bytes) = att {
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
        }

        check_last(unsafe { ffi::aura_writer_finish(wptr) })?;
        let mut out_len: i64 = 0;
        let ptr = unsafe { ffi::aura_writer_buf_data(wptr, &mut out_len) };
        if ptr.is_null() || out_len < 0 {
            return Err(Error::custom(
                "failed to retrieve Aura buffer for Arrow IPC",
            ));
        }
        Ok(unsafe { std::slice::from_raw_parts(ptr, out_len as usize) }.to_vec())
    };

    // Move buffer descriptors into segments while retaining original bodies for diffing.
    let mut orig_bodies: Vec<&[u8]> = Vec::with_capacity(batches_raw.len());
    let mut batch_idx = 0usize;
    let mut seg_descs: Vec<Vec<BufDesc>> = Vec::with_capacity(batches_raw.len());
    for seg in &mut segments {
        if let Segment::BatchBody { buffers, .. } = seg {
            let (_, ob, ref descs) = batches_raw[batch_idx];
            orig_bodies.push(ob);
            let cloned: Vec<BufDesc> = descs
                .iter()
                .map(|d| BufDesc {
                    col_idx: d.col_idx,
                    role: d.role,
                    offset: d.offset,
                    length: d.length,
                    verbatim: d.verbatim.clone(),
                })
                .collect();
            *buffers = cloned
                .iter()
                .map(|d| BufDesc {
                    col_idx: d.col_idx,
                    role: d.role,
                    offset: d.offset,
                    length: d.length,
                    verbatim: d.verbatim.clone(),
                })
                .collect();
            seg_descs.push(cloned);
            batch_idx += 1;
        }
    }

    // Build trial Aura file (without attachment) to read back canonical Arrow buffers and compute exact sparse patches.
    let trial_bytes = build_aura(None, None)?;
    let trial_file = File::from_bytes(trial_bytes)?;
    let patches = compute_ipc_patches(&trial_file, &segments, &orig_bodies)?;

    // Encode Arrow IPC recipe + patch exceptions.
    let mut recipe = Vec::new();
    recipe.push(u8::from(is_file));
    write_uv(&mut recipe, segments.len() as u64);
    for seg in &segments {
        match seg {
            Segment::Raw(b) => {
                recipe.push(0);
                write_bytes(&mut recipe, b);
            }
            Segment::BatchBody {
                batch_rows,
                body_len,
                buffers,
            } => {
                recipe.push(1);
                write_uv(&mut recipe, *batch_rows as u64);
                write_uv(&mut recipe, *body_len as u64);
                write_uv(&mut recipe, buffers.len() as u64);
                for d in buffers {
                    write_uv(&mut recipe, d.col_idx as u64);
                    recipe.push(d.role);
                    write_uv(&mut recipe, d.offset as u64);
                    write_uv(&mut recipe, d.length as u64);
                    if d.role == 5 {
                        write_bytes(&mut recipe, &d.verbatim);
                    }
                }
            }
        }
    }

    let mut exc = Vec::new();
    write_uv(&mut exc, patches.len() as u64);
    for (bi, off, pb) in &patches {
        write_uv(&mut exc, *bi as u64);
        write_uv(&mut exc, *off as u64);
        write_bytes(&mut exc, pb);
    }

    let env = RevertEnvelope {
        source_kind: SourceKind::ArrowIpc,
        outer_kind: unwrapped.outer_kind,
        canonical_only: false,
        payload_sha256: payload_sha,
        payload_bytes: payload.len() as u64,
        outer_sha256: unwrapped.outer_sha256,
        outer_bytes: unwrapped.outer_bytes,
        inner_name: unwrapped.inner_name.clone(),
        recipe,
        exceptions: exc,
    };
    let att_bytes = env.encode();
    let final_bytes = build_aura(Some(&att_bytes), Some(&env))?;
    Ok((final_bytes, patches.len()))
}

struct ReadArrowResult {
    ptr: *mut ffi::AuraResult,
}

impl ReadArrowResult {
    fn open(file: &File) -> Result<Self> {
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
            out_flags: 0, // native Arrow layout (bitmaps, own widths, offsets + bytes)
            nthreads: 0,
            verify_crc: 1,
            allocator: ptr::null(),
            rows: ptr::null(),
            nrows: 0,
        };
        check_last(unsafe { ffi::aura_read(file.raw_ptr(), &opt, &mut rptr) })?;
        Ok(Self { ptr: rptr })
    }

    fn column(&self, i: u32) -> &ffi::AuraArrayOut {
        unsafe { &*ffi::aura_result_column(self.ptr, i) }
    }

    fn ncolumns(&self) -> u32 {
        unsafe { ffi::aura_result_ncolumns(self.ptr) }
    }
}

impl Drop for ReadArrowResult {
    fn drop(&mut self) {
        unsafe { ffi::aura_result_free(self.ptr) };
    }
}

fn reconstruct_batch_body(
    res: &ReadArrowResult,
    row0: usize,
    batch_rows: usize,
    body_len: usize,
    buffers: &[BufDesc],
) -> Result<Vec<u8>> {
    let mut body = vec![0u8; body_len];
    let ncols = res.ncolumns() as usize;
    for d in buffers {
        if d.offset + d.length > body_len {
            return Err(Error::custom("Arrow IPC revert: buffer exceeds body_len"));
        }
        if d.role == 5 {
            let n = d.length.min(d.verbatim.len());
            body[d.offset..d.offset + n].copy_from_slice(&d.verbatim[..n]);
            continue;
        }
        let ci = d.col_idx as usize;
        if ci >= ncols {
            return Err(Error::custom(
                "Arrow IPC revert: column index out of bounds",
            ));
        }
        let col = res.column(ci as u32);
        let dst = &mut body[d.offset..d.offset + d.length];
        match d.role {
            0 => {
                // Validity bitmap
                if d.length == 0 {
                    continue;
                }
                if col.validity.is_null() {
                    fill_all_valid_bitmap(batch_rows, dst);
                } else {
                    let tot_bytes = (col.length as usize).div_ceil(8);
                    let src = unsafe { std::slice::from_raw_parts(col.validity, tot_bytes) };
                    slice_bitmap(src, row0, batch_rows, dst);
                }
            }
            1 => {
                // Fixed-width values or Bool bitmap
                if d.length == 0 || col.values.is_null() {
                    continue;
                }
                if col.values_type == ffi::AURA_T_BOOL {
                    let tot_bytes = (col.length as usize).div_ceil(8);
                    let src =
                        unsafe { std::slice::from_raw_parts(col.values as *const u8, tot_bytes) };
                    slice_bitmap(src, row0, batch_rows, dst);
                } else {
                    let eb = col.value_bytes as usize;
                    let src = unsafe {
                        std::slice::from_raw_parts(
                            (col.values as *const u8).add(row0 * eb),
                            batch_rows * eb,
                        )
                    };
                    let n = dst.len().min(src.len());
                    dst[..n].copy_from_slice(&src[..n]);
                }
            }
            2 => {
                // 32-bit offsets (rebased to 0 for this batch)
                if d.length == 0 || col.offsets.is_null() {
                    continue;
                }
                let base_off = read_offset(col, row0);
                for k in 0..=batch_rows {
                    let off = (read_offset(col, row0 + k) - base_off) as i32;
                    let pos = k * 4;
                    if pos + 4 <= dst.len() {
                        dst[pos..pos + 4].copy_from_slice(&off.to_le_bytes());
                    }
                }
            }
            3 => {
                // 64-bit offsets (rebased to 0 for this batch)
                if d.length == 0 || col.offsets.is_null() {
                    continue;
                }
                let base_off = read_offset(col, row0);
                for k in 0..=batch_rows {
                    let off = read_offset(col, row0 + k) - base_off;
                    let pos = k * 8;
                    if pos + 8 <= dst.len() {
                        dst[pos..pos + 8].copy_from_slice(&off.to_le_bytes());
                    }
                }
            }
            4 => {
                // Variable-length byte data slice [offs[row0] .. offs[row0 + batch_rows])
                if d.length == 0 || col.offsets.is_null() || col.values.is_null() {
                    continue;
                }
                let b0 = read_offset(col, row0) as usize;
                let b1 = read_offset(col, row0 + batch_rows) as usize;
                let n = (b1 - b0).min(dst.len());
                if n > 0 {
                    let src =
                        unsafe { std::slice::from_raw_parts((col.values as *const u8).add(b0), n) };
                    dst[..n].copy_from_slice(src);
                }
            }
            _ => {}
        }
    }
    Ok(body)
}

fn read_offset(col: &ffi::AuraArrayOut, idx: usize) -> i64 {
    if col.offsets_width == 4 {
        unsafe { *(col.offsets as *const i32).add(idx) as i64 }
    } else {
        unsafe { *(col.offsets as *const i64).add(idx) }
    }
}

fn compute_ipc_patches(
    file: &File,
    segments: &[Segment],
    orig_bodies: &[&[u8]],
) -> Result<Vec<(usize, usize, Vec<u8>)>> {
    let res = ReadArrowResult::open(file)?;
    let mut patches = Vec::new();
    let mut row0 = 0usize;
    let mut bi = 0usize;
    for seg in segments {
        if let Segment::BatchBody {
            batch_rows,
            body_len,
            buffers,
        } = seg
        {
            let rebuilt = reconstruct_batch_body(&res, row0, *batch_rows, *body_len, buffers)?;
            diff_patches(bi, &rebuilt, orig_bodies[bi], &mut patches);
            row0 += *batch_rows;
            bi += 1;
        }
    }
    Ok(patches)
}

pub(crate) fn revert_arrow_ipc(file: &File, env: &RevertEnvelope) -> Result<Vec<u8>> {
    let r = &env.recipe;
    let mut pos = 0usize;
    let _is_file = read_u8(r, &mut pos)?;
    let nsegs = read_uv(r, &mut pos)? as usize;
    let mut segments = Vec::with_capacity(nsegs);
    for _ in 0..nsegs {
        let sk = read_u8(r, &mut pos)?;
        match sk {
            0 => segments.push(Segment::Raw(read_bytes(r, &mut pos)?.to_vec())),
            1 => {
                let batch_rows = read_uv(r, &mut pos)? as usize;
                let body_len = read_uv(r, &mut pos)? as usize;
                let nbufs = read_uv(r, &mut pos)? as usize;
                let mut buffers = Vec::with_capacity(nbufs);
                for _ in 0..nbufs {
                    let col_idx = read_uv(r, &mut pos)? as u16;
                    let role = read_u8(r, &mut pos)?;
                    let offset = read_uv(r, &mut pos)? as usize;
                    let length = read_uv(r, &mut pos)? as usize;
                    let verbatim = if role == 5 {
                        read_bytes(r, &mut pos)?.to_vec()
                    } else {
                        Vec::new()
                    };
                    buffers.push(BufDesc {
                        col_idx,
                        role,
                        offset,
                        length,
                        verbatim,
                    });
                }
                segments.push(Segment::BatchBody {
                    batch_rows,
                    body_len,
                    buffers,
                });
            }
            other => {
                return Err(Error::custom(format!(
                    "unsupported Arrow IPC segment kind {other}"
                )))
            }
        }
    }

    let e = &env.exceptions;
    let mut epos = 0usize;
    let npatches = read_uv(e, &mut epos)? as usize;
    let mut patches: Vec<(usize, usize, &[u8])> = Vec::with_capacity(npatches);
    for _ in 0..npatches {
        let bi = read_uv(e, &mut epos)? as usize;
        let off = read_uv(e, &mut epos)? as usize;
        let pb = read_bytes(e, &mut epos)?;
        patches.push((bi, off, pb));
    }

    let res = ReadArrowResult::open(file)?;
    let mut out = Vec::with_capacity(env.payload_bytes as usize);
    let mut row0 = 0usize;
    let mut bi = 0usize;
    let mut pi = 0usize;
    for seg in &segments {
        match seg {
            Segment::Raw(b) => out.extend_from_slice(b),
            Segment::BatchBody {
                batch_rows,
                body_len,
                buffers,
            } => {
                let mut body = reconstruct_batch_body(&res, row0, *batch_rows, *body_len, buffers)?;
                while pi < patches.len() && patches[pi].0 == bi {
                    let (_, off, pb) = patches[pi];
                    if off + pb.len() > body.len() {
                        return Err(Error::custom("Arrow IPC patch out of bounds"));
                    }
                    body[off..off + pb.len()].copy_from_slice(pb);
                    pi += 1;
                }
                out.extend_from_slice(&body);
                row0 += *batch_rows;
                bi += 1;
            }
        }
    }
    Ok(out)
}
