//! The logical types of the column descriptions (`docs/SPEC.md` 3.3) for the read side: the columns that
//! hold float32 / float16 bit patterns, unsigned 64-bit values, float32 decimals and binary text, and the
//! caller's column order (the positions).

use crate::batch::Column;
use crate::error::Result;
use crate::ffi;
use crate::read::File;
use crate::schema::{Schema, RAW_FLOAT_SCALE};

#[derive(Debug, Clone)]
pub enum PyEncoding {
    Float32Bits,
    Float16Bits,
}

#[derive(Debug, Clone)]
pub struct PyColumn {
    pub encoding: Option<PyEncoding>,
    pub is_binary: bool,
    pub is_uint64: bool,
    pub is_float32: bool,
}

#[derive(Debug, Clone)]
pub struct PyTypes {
    columns: Vec<Option<PyColumn>>,
    order: Vec<usize>,
}

pub fn f16_to_f64(bits: u16) -> f64 {
    let sign = ((bits >> 15) & 1) as u64;
    let exp = ((bits >> 10) & 0x1f) as i32;
    let mant = (bits & 0x03ff) as u32;
    if exp == 0 {
        if mant == 0 {
            return f64::from_bits(sign << 63);
        }
        let v = (mant as f64) * (1.0 / 16_777_216.0);
        return if sign != 0 { -v } else { v };
    }
    if exp == 31 {
        if mant == 0 {
            return if sign != 0 {
                f64::NEG_INFINITY
            } else {
                f64::INFINITY
            };
        }
        let nan_bits = (sign << 63) | (0x7ff8u64 << 48) | ((mant as u64) << 42);
        return f64::from_bits(nan_bits);
    }
    let f_exp = ((exp - 15 + 1023) as u64) << 52;
    let f_mant = (mant as u64) << 42;
    f64::from_bits((sign << 63) | f_exp | f_mant)
}

impl PyTypes {
    /// The read-side facts of every column, from its stored logical type. (The file is checked by the core
    /// when it is opened.)
    pub fn from_file(_file: &File, schema: &Schema) -> Result<Option<Self>> {
        let n = schema.num_columns();
        let mut columns = Vec::with_capacity(n);
        let mut order: Vec<usize> = (0..n).collect();
        for sl in &schema.raw.columns[..n] {
            let t = sl.logical.type_;
            let bits = sl.phys_kind == ffi::AURA_KIND_INT64;
            columns.push(Some(PyColumn {
                encoding: match t {
                    ffi::AURA_T_FLOAT32 if bits => Some(PyEncoding::Float32Bits),
                    ffi::AURA_T_FLOAT16 if bits => Some(PyEncoding::Float16Bits),
                    _ => None,
                },
                is_binary: (sl.phys_kind == ffi::AURA_KIND_STR
                    || sl.text_form != ffi::AURA_TEXT_DICT)
                    && (t == ffi::AURA_T_BINARY || t == ffi::AURA_T_FIXED_BINARY),
                is_uint64: t == ffi::AURA_T_UINT64,
                is_float32: t == ffi::AURA_T_FLOAT32,
            }));
        }
        order.sort_by_key(|&i| schema.raw.columns[i].position);
        Ok(Some(Self { columns, order }))
    }

    pub fn column(&self, idx: usize) -> Option<&PyColumn> {
        self.columns.get(idx).and_then(Option::as_ref)
    }

    /// Column indices in the caller's order.
    pub fn column_order(&self, _schema: &Schema) -> Vec<usize> {
        self.order.clone()
    }

    pub fn convert_column(
        &self,
        idx: usize,
        _scale: u8,
        col: Column,
        _nulls: &mut Option<Vec<u8>>,
    ) -> Result<Column> {
        let Some(ps) = self.column(idx) else {
            return Ok(col);
        };
        if ps.is_float32 {
            if let Column::Float64 { mut values, scale } = col {
                for v in &mut values {
                    *v = (*v as f32) as f64;
                }
                return Ok(Column::Float64 { values, scale });
            }
        }
        if let Some(ref enc) = ps.encoding {
            match (enc, col) {
                (PyEncoding::Float32Bits, Column::Int64(vals)) => {
                    let values = vals
                        .into_iter()
                        .map(|v| f32::from_bits(v as u32) as f64)
                        .collect();
                    return Ok(Column::Float64 {
                        values,
                        scale: RAW_FLOAT_SCALE,
                    });
                }
                (PyEncoding::Float16Bits, Column::Int64(vals)) => {
                    let values = vals.into_iter().map(|v| f16_to_f64(v as u16)).collect();
                    return Ok(Column::Float64 {
                        values,
                        scale: RAW_FLOAT_SCALE,
                    });
                }
                (_, other) => return Ok(other),
            }
        }
        if ps.is_binary {
            if let Column::Str { ids, dict } = col {
                return Ok(Column::Binary {
                    ids,
                    dict: dict.into_iter().map(String::into_bytes).collect(),
                });
            }
        }
        Ok(col)
    }
}
