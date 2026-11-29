//! How the stored values of a time column compare, for range reads.
//!
//! The block directory keeps the smallest and largest stored value of the time column as `i64`. For a
//! raw `f64`, a Python `float32` / `float16` bit lane or a Python `uint64` column those `i64`s do not
//! sort like the values; the core maps them to keys that do (`aura_file_select_blocks_by`), and the row
//! filter here uses the same keys (`docs/SPEC.md` 3.7).

use std::ops::Bound;
use std::os::raw::c_int;

use crate::error::{Error, ErrorKind, Result};
use crate::ffi;
use crate::py_types::{PyEncoding, PyTypes};
use crate::read::File;
use crate::schema::{Schema, RAW_FLOAT_SCALE};

/// Order of the time column `ti` (`ffi::AURA_ORDER_*`): from the column, and from the Python binding's
/// `aura:types` for the unsigned and float16 columns the column does not describe.
pub(crate) fn ts_order(f: &File, schema: &Schema, ti: usize) -> c_int {
    let sl = &schema.raw().columns[ti];
    if sl.phys_kind == ffi::AURA_KIND_FLOAT64 {
        return if sl.scale == RAW_FLOAT_SCALE {
            ffi::AURA_ORDER_F64
        } else {
            ffi::AURA_ORDER_INT64
        };
    }
    if sl.column_flags & ffi::AURA_COL_F32 != 0 {
        return ffi::AURA_ORDER_F32;
    }
    let py = PyTypes::from_file(f, schema).ok().flatten();
    match py.as_ref().and_then(|p| p.column(ti)) {
        Some(s) if s.is_uint64 => ffi::AURA_ORDER_UINT64,
        Some(s) if matches!(s.encoding, Some(PyEncoding::Float16Bits)) => ffi::AURA_ORDER_F16,
        _ => ffi::AURA_ORDER_INT64,
    }
}

/// Sign bit of a float order's bit patterns (0 for an integer order).
fn sign_bit(order: c_int) -> i64 {
    match order {
        ffi::AURA_ORDER_F32 => 1 << 31,
        ffi::AURA_ORDER_F16 => 1 << 15,
        _ => 0,
    }
}

/// Key of stored value `v` that compares as the value does in `order` (as the core defines it): the two
/// zeros share a key and NaNs sort beyond the infinities. `None` for a value that is not a bit pattern of
/// a float32 / float16 order.
pub(crate) fn key(order: c_int, v: i64) -> Option<i64> {
    match order {
        ffi::AURA_ORDER_UINT64 => Some(((v as u64) ^ (1 << 63)) as i64),
        ffi::AURA_ORDER_F64 => Some(if v < 0 { -(v & i64::MAX) } else { v }),
        ffi::AURA_ORDER_F32 | ffi::AURA_ORDER_F16 => {
            let s = sign_bit(order);
            if !(0..2 * s).contains(&v) {
                None
            } else if v >= s {
                Some(-(v - s))
            } else {
                Some(v)
            }
        }
        _ => Some(v),
    }
}

/// Stored value of a key (the `+0.0` pattern for the zeros' key).
pub(crate) fn unkey(order: c_int, k: i64) -> i64 {
    match order {
        ffi::AURA_ORDER_UINT64 => ((k as u64) ^ (1 << 63)) as i64,
        ffi::AURA_ORDER_F64 if k < 0 => ((k.unsigned_abs()) | (1 << 63)) as i64,
        ffi::AURA_ORDER_F32 | ffi::AURA_ORDER_F16 if k < 0 => -k + sign_bit(order),
        _ => k,
    }
}

/// Is stored value `v` a NaN of a float order?
fn is_nan(order: c_int, v: i64) -> bool {
    match order {
        ffi::AURA_ORDER_F64 => (v & i64::MAX) > 0x7FF0_0000_0000_0000,
        ffi::AURA_ORDER_F32 => (v & 0x7FFF_FFFF) > 0x7F80_0000,
        ffi::AURA_ORDER_F16 => (v & 0x7FFF) > 0x7C00,
        _ => false,
    }
}

/// Smallest and largest key of an order.
fn key_limits(order: c_int) -> (i64, i64) {
    match order {
        ffi::AURA_ORDER_F64 => (-i64::MAX, i64::MAX),
        ffi::AURA_ORDER_F32 | ffi::AURA_ORDER_F16 => (1 - sign_bit(order), sign_bit(order) - 1),
        _ => (i64::MIN, i64::MAX),
    }
}

/// A requested range resolved for one file's time column: the keys of its bounds.
#[derive(Debug, Clone, Copy)]
pub(crate) struct KeyRange {
    order: c_int,
    lo: Option<i64>,
    hi: Option<i64>,
}

impl KeyRange {
    /// The whole time line (selects every block).
    pub(crate) fn unbounded() -> Self {
        Self {
            order: ffi::AURA_ORDER_AUTO,
            lo: None,
            hi: None,
        }
    }

    /// Resolve bounds given as stored values; an excluded bound moves to the next value in the column's
    /// order. `None` when no value can be in the range.
    pub(crate) fn new(order: c_int, lo: Bound<i64>, hi: Bound<i64>) -> Result<Option<Self>> {
        let k = |v: i64| {
            key(order, v).ok_or_else(|| {
                Error::new(
                    ErrorKind::InvalidArgument,
                    format!(
                        "range bound {v} is not a value of the time column (a {} bit pattern)",
                        if order == ffi::AURA_ORDER_F32 {
                            "float32"
                        } else {
                            "float16"
                        }
                    ),
                )
            })
        };
        let (kmin, kmax) = key_limits(order);
        let lo = match lo {
            Bound::Included(v) => Some(k(v)?),
            Bound::Excluded(v) => match k(v)?.checked_add(1) {
                Some(x) if x <= kmax => Some(x),
                _ => return Ok(None),
            },
            Bound::Unbounded => None,
        };
        let hi = match hi {
            Bound::Included(v) => Some(k(v)?),
            Bound::Excluded(v) => match k(v)?.checked_sub(1) {
                Some(x) if x >= kmin => Some(x),
                _ => return Ok(None),
            },
            Bound::Unbounded => None,
        };
        if let (Some(a), Some(b)) = (lo, hi) {
            if a > b {
                return Ok(None);
            }
        }
        Ok(Some(Self { order, lo, hi }))
    }

    /// Blocks `[b0, b1)` that may hold rows of the range, and their parent and child rows.
    pub(crate) fn select(&self, f: &File) -> Result<(i64, i64, i64, i64)> {
        let (mut b0, mut b1, mut pr, mut cr) = (0i64, 0i64, 0i64, 0i64);
        crate::error::check(unsafe {
            ffi::aura_file_select_blocks_by(
                f.ptr,
                self.order,
                self.lo.is_some() as c_int,
                self.lo.map_or(0, |k| unkey(self.order, k)),
                self.hi.is_some() as c_int,
                self.hi.map_or(0, |k| unkey(self.order, k)),
                &mut b0,
                &mut b1,
                &mut pr,
                &mut cr,
            )
        })?;
        Ok((b0, b1, pr, cr))
    }

    /// Is a row with stored time `v` (not null) in the range? A NaN time never is.
    pub(crate) fn contains(&self, v: i64) -> bool {
        if is_nan(self.order, v) {
            return false;
        }
        match key(self.order, v) {
            Some(k) => self.lo.map_or(true, |l| k >= l) && self.hi.map_or(true, |h| k <= h),
            None => false,
        }
    }
}

/// Smallest and largest non-null, non-NaN time of the file as stored values, compared in the column's
/// order; `None` without a time column or such a time.
pub(crate) fn time_range(f: &File) -> Option<(i64, i64)> {
    let schema = f.schema();
    let ti = schema.time_column_index()?;
    let order = ts_order(f, &schema, ti);
    let mut range: Option<(i64, i64)> = None;
    for b in 0..f.num_blocks() as i64 {
        let (mut mn, mut mx) = (0i64, 0i64);
        if unsafe { ffi::aura_file_block_time_range(f.ptr, order, b, &mut mn, &mut mx) } <= 0 {
            continue;
        }
        let (Some(a), Some(z)) = (key(order, mn), key(order, mx)) else {
            continue;
        };
        range = Some(match range {
            None => (a, z),
            Some((lo, hi)) => (lo.min(a), hi.max(z)),
        });
    }
    range.map(|(lo, hi)| (unkey(order, lo), unkey(order, hi)))
}
