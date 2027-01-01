//! Parallel OHLCV bar synthesis over Aura trade files (`aura_ohlcv`).

use std::ffi::CString;
use std::ops::{Bound, RangeBounds};
use std::path::{Path, PathBuf};
use std::ptr;

use crate::error::{check_last, Error, Result};
use crate::ffi;
use crate::read::{items, predicates, File, FilterValue, TimeBound};

/// Bar width for [`ohlcv`] / [`File::ohlcv`]: either a duration string (`"100ms"`, `"1s"`, `"5s"`,
/// `"1m"`, `"7m"`, `"4h"`, `"1d"`, `"1w"`) resolved against the time column's unit, or a positive
/// integer tick count in the time column's native unit.
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum OhlcvInterval {
    /// Positive bar width in the time column's native unit.
    Ticks(i64),
    /// Human-readable duration string (e.g. `"1s"`, `"100ms"`, `"5m"`, `"1h"`, `"1d"`).
    Text(String),
}

impl From<i64> for OhlcvInterval {
    fn from(v: i64) -> Self {
        OhlcvInterval::Ticks(v)
    }
}

impl From<&str> for OhlcvInterval {
    fn from(v: &str) -> Self {
        OhlcvInterval::Text(v.to_string())
    }
}

impl From<String> for OhlcvInterval {
    fn from(v: String) -> Self {
        OhlcvInterval::Text(v)
    }
}

/// Price or volume column of [`OhlcvBars`]: floating-point values (`f64`) by default, or exact
/// unscaled `i64` ticks when [`OhlcvBuilder::ticks`] is requested and the stored columns support it.
#[derive(Debug, Clone, PartialEq)]
pub enum OhlcvValues {
    /// Floating-point values (`f64`).
    Float(Vec<f64>),
    /// Unscaled `i64` integer ticks (`value = tick / 10^scale`).
    Ticks(Vec<i64>),
}

impl OhlcvValues {
    /// Slice of `f64` values when stored as floats.
    pub fn as_f64(&self) -> Option<&[f64]> {
        match self {
            OhlcvValues::Float(v) => Some(v),
            OhlcvValues::Ticks(_) => None,
        }
    }

    /// Slice of `i64` ticks when stored as integer ticks.
    pub fn as_ticks(&self) -> Option<&[i64]> {
        match self {
            OhlcvValues::Ticks(v) => Some(v),
            OhlcvValues::Float(_) => None,
        }
    }

    /// Number of bars.
    pub fn len(&self) -> usize {
        match self {
            OhlcvValues::Float(v) => v.len(),
            OhlcvValues::Ticks(v) => v.len(),
        }
    }

    /// Whether the series has no bars.
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }
}

/// Columnar OHLCV bars synthesized from an Aura file by [`OhlcvBuilder::finish`].
#[derive(Debug, Clone, PartialEq)]
pub struct OhlcvBars {
    /// Number of synthesized bars (ascending by `ts`).
    pub bars: usize,
    /// Number of matching valid trade rows folded into the bars.
    pub rows_scanned: u64,
    /// Resolved bar width in the time column's native unit.
    pub interval: i64,
    /// Time unit code (`0` = s, `1` = ms, `2` = us, `3` = ns, `4` = days).
    pub time_unit: u8,
    /// True when `open`..`volume` hold `OhlcvValues::Ticks`.
    pub is_ticks: bool,
    /// Decimal places of `open`, `high`, `low`, `close` when `is_ticks` is true (else `0`).
    pub price_scale: u8,
    /// Decimal places of `volume` when `is_ticks` is true (else `0`).
    pub qty_scale: u8,
    /// Aligned bar open timestamps in the time column's native unit.
    pub ts: Vec<i64>,
    /// Open price per bar.
    pub open: OhlcvValues,
    /// High price per bar.
    pub high: OhlcvValues,
    /// Low price per bar.
    pub low: OhlcvValues,
    /// Close price per bar.
    pub close: OhlcvValues,
    /// Total traded volume per bar (zeros when no quantity column was given).
    pub volume: OhlcvValues,
    /// Number of trades in each bar.
    pub count: Vec<i64>,
}

/// Builder for parallel OHLCV synthesis ([`ohlcv`] or [`File::ohlcv`]).
pub struct OhlcvBuilder<'a> {
    path: Option<PathBuf>,
    file: Option<&'a File>,
    interval: OhlcvInterval,
    ts_col: Option<String>,
    price_col: Option<String>,
    qty_col: Option<String>,
    start: Option<TimeBound>,
    end: Option<TimeBound>,
    range_err: Option<Error>,
    filters: Vec<(String, Vec<FilterValue>)>,
    ticks: bool,
    threads: usize,
    verify_crc: bool,
}

/// Synthesize OHLCV bars from the `.aura` file at `path` for any arbitrary `interval`.
///
/// Only the `(ts, price[, qty])` columns and any filter/predictor dependencies are decoded;
/// blocks outside [`OhlcvBuilder::range`] or excluded by Format 1.2 key statistics are skipped.
pub fn ohlcv(path: impl AsRef<Path>, interval: impl Into<OhlcvInterval>) -> OhlcvBuilder<'static> {
    OhlcvBuilder {
        path: Some(path.as_ref().to_path_buf()),
        file: None,
        interval: interval.into(),
        ts_col: None,
        price_col: None,
        qty_col: None,
        start: None,
        end: None,
        range_err: None,
        filters: Vec::new(),
        ticks: false,
        threads: 0,
        verify_crc: true,
    }
}

impl<'a> OhlcvBuilder<'a> {
    pub(crate) fn from_file(file: &'a File, interval: OhlcvInterval) -> Self {
        Self {
            path: None,
            file: Some(file),
            interval,
            ts_col: None,
            price_col: None,
            qty_col: None,
            start: None,
            end: None,
            range_err: None,
            filters: Vec::new(),
            ticks: false,
            threads: 0,
            verify_crc: true,
        }
    }

    /// Price column name (required).
    pub fn price(mut self, name: impl Into<String>) -> Self {
        self.price_col = Some(name.into());
        self
    }

    /// Quantity / volume column name (optional; when omitted, bar volumes are `0`).
    pub fn qty(mut self, name: impl Into<String>) -> Self {
        self.qty_col = Some(name.into());
        self
    }

    /// Override the time column name (default: the file's indexed time column).
    pub fn ts(mut self, name: impl Into<String>) -> Self {
        self.ts_col = Some(name.into());
        self
    }

    /// Restrict synthesis to rows whose time column lies in `range` (blocks outside are skipped).
    pub fn range<B, R>(mut self, range: R) -> Self
    where
        B: Into<TimeBound> + Clone,
        R: RangeBounds<B>,
    {
        self.start = None;
        self.end = None;
        self.range_err = None;
        let bound = |b: Bound<&B>, start: bool| -> Result<Option<TimeBound>> {
            match b {
                Bound::Included(v) => Ok(Some(v.clone().into())),
                Bound::Excluded(v) => Ok(Some(v.clone().into().included(start)?)),
                Bound::Unbounded => Ok(None),
            }
        };
        match bound(range.start_bound(), true) {
            Ok(v) => self.start = v,
            Err(e) => self.range_err = Some(e),
        }
        if self.range_err.is_none() {
            match bound(range.end_bound(), false) {
                Ok(v) => self.end = v,
                Err(e) => self.range_err = Some(e),
            }
        }
        self
    }

    /// Keep only rows where `column` equals `value` (blocks without a match are skipped via key stats).
    pub fn filter(mut self, column: impl Into<String>, value: impl Into<FilterValue>) -> Self {
        self.filters.push((column.into(), vec![value.into()]));
        self
    }

    /// Keep only rows where `column` equals any value in `values`.
    pub fn filter_in<I, V>(mut self, column: impl Into<String>, values: I) -> Self
    where
        I: IntoIterator<Item = V>,
        V: Into<FilterValue>,
    {
        self.filters
            .push((column.into(), values.into_iter().map(Into::into).collect()));
        self
    }

    /// Return exact unscaled `i64` ticks when the stored price (and quantity) columns support them
    /// (falls back to `f64` otherwise, check [`OhlcvBars::is_ticks`]).
    pub fn ticks(mut self, yes: bool) -> Self {
        self.ticks = yes;
        self
    }

    /// Number of worker threads (`0` = automatic).
    pub fn threads(mut self, n: usize) -> Self {
        self.threads = n;
        self
    }

    /// Verify every decoded block's CRC-32 checksum (default: `true`).
    pub fn verify_crc(mut self, yes: bool) -> Self {
        self.verify_crc = yes;
        self
    }

    /// Execute parallel OHLCV synthesis and return the bars.
    pub fn finish(self) -> Result<OhlcvBars> {
        if let Some(e) = self.range_err {
            return Err(e);
        }
        let price_str = self
            .price_col
            .as_deref()
            .ok_or_else(|| Error::custom("ohlcv: price column name is required (.price(...))"))?;
        let owned = match &self.path {
            Some(p) => Some(File::open(p)?),
            None => None,
        };
        let f = owned.as_ref().or(self.file).unwrap();

        let c_price = CString::new(price_str)
            .map_err(|_| Error::custom("ohlcv: price column name contains a NUL byte"))?;
        let c_qty = match &self.qty_col {
            Some(q) => Some(
                CString::new(q.as_str())
                    .map_err(|_| Error::custom("ohlcv: qty column name contains a NUL byte"))?,
            ),
            None => None,
        };
        let c_ts = match &self.ts_col {
            Some(t) => Some(
                CString::new(t.as_str())
                    .map_err(|_| Error::custom("ohlcv: ts column name contains a NUL byte"))?,
            ),
            None => None,
        };

        let (interval_num, c_interval_text) = match &self.interval {
            OhlcvInterval::Ticks(v) => (*v, None),
            OhlcvInterval::Text(s) => (
                0i64,
                Some(
                    CString::new(s.as_str())
                        .map_err(|_| Error::custom("ohlcv: interval contains a NUL byte"))?,
                ),
            ),
        };

        let mut keep = Vec::new();
        let start_val = match &self.start {
            Some(b) => Some(b.value(&mut keep)?),
            None => None,
        };
        let end_val = match &self.end {
            Some(b) => Some(b.value(&mut keep)?),
            None => None,
        };
        let preds = if self.filters.is_empty() {
            None
        } else {
            Some(predicates(&self.filters)?)
        };

        let opt = ffi::AuraOhlcvOptions {
            ts_column: c_ts.as_ref().map_or(ptr::null(), |c| c.as_ptr()),
            price_column: c_price.as_ptr(),
            qty_column: c_qty.as_ref().map_or(ptr::null(), |c| c.as_ptr()),
            interval: interval_num,
            interval_text: c_interval_text.as_ref().map_or(ptr::null(), |c| c.as_ptr()),
            start: start_val.as_ref().map_or(ptr::null(), |v| v as *const _),
            end: end_val.as_ref().map_or(ptr::null(), |v| v as *const _),
            where_: preds.as_ref().map_or(ptr::null(), |p| p.preds.as_ptr()),
            nwhere: preds.as_ref().map_or(0, |p| p.preds.len() as u32),
            out_flags: if self.ticks { ffi::AURA_OUT_TICKS } else { 0 },
            nthreads: self.threads.min(i32::MAX as usize) as i32,
            verify_crc: u8::from(self.verify_crc),
        };

        struct Guard(*mut ffi::AuraOhlcv);
        impl Drop for Guard {
            fn drop(&mut self) {
                unsafe { ffi::aura_ohlcv_free(self.0) };
            }
        }

        let mut raw: *mut ffi::AuraOhlcv = ptr::null_mut();
        let rc = unsafe { ffi::aura_ohlcv(f.raw_ptr(), &opt, &mut raw) };
        check_last(rc)?;
        let g = Guard(raw);
        let r = unsafe { &*g.0 };
        let n = r.bars as usize;
        let ts = if n == 0 {
            Vec::new()
        } else {
            items::<i64>(r.ts as *const _, n).to_vec()
        };
        let count = if n == 0 {
            Vec::new()
        } else {
            items::<i64>(r.count as *const _, n).to_vec()
        };
        let is_ticks = r.is_ticks != 0;
        let take_vals = |ptr_v: *mut std::ffi::c_void| -> OhlcvValues {
            if is_ticks {
                OhlcvValues::Ticks(if n == 0 {
                    Vec::new()
                } else {
                    items::<i64>(ptr_v as *const _, n).to_vec()
                })
            } else {
                OhlcvValues::Float(if n == 0 {
                    Vec::new()
                } else {
                    items::<f64>(ptr_v as *const _, n).to_vec()
                })
            }
        };

        Ok(OhlcvBars {
            bars: n,
            rows_scanned: r.rows_scanned as u64,
            interval: r.interval,
            time_unit: r.time_unit,
            is_ticks,
            price_scale: r.price_scale,
            qty_scale: r.qty_scale,
            ts,
            open: take_vals(r.open),
            high: take_vals(r.high),
            low: take_vals(r.low),
            close: take_vals(r.close),
            volume: take_vals(r.volume),
            count,
        })
    }
}
