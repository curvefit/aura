use crate::error::{Error, Result};
use crate::ffi;
use crate::schema::{Axis, Col, Schema};

/// Column data container for in-memory reading and writing.
#[derive(Debug, Clone, PartialEq)]
pub enum Column {
    Int64(Vec<i64>),
    Fixed64 {
        values: Vec<i64>,
        scale: u8,
    },
    Float64 {
        values: Vec<f64>,
        scale: u8,
    },
    Bool(Vec<bool>),
    Bytes16(Vec<[u8; 16]>),
    /// Dictionary-coded strings: row `r` is `dict[ids[r]]`.
    ///
    /// - Writing: `dict` is local to the batch. [`Writer::write_batch`] interns it into the file's dictionary
    ///   (equal strings share one entry across batches, new strings may appear in any batch) and rewrites
    ///   `ids` accordingly; an id outside `0..dict.len()` on a non-null row is an error. Strings may hold
    ///   any UTF-8, including NUL and the empty string.
    /// - Reading: `dict` is the file's whole dictionary (all batches, first-seen order) and `ids` index it,
    ///   so `ids` usually differ from the ones written. An entry that is not valid UTF-8 (possible in files
    ///   written through the C API) is reported as an error; use [`File::str_dict`] for the raw bytes.
    Str {
        ids: Vec<i32>,
        dict: Vec<String>,
    },
}

impl Column {
    pub fn len(&self) -> usize {
        match self {
            Column::Int64(v) => v.len(),
            Column::Fixed64 { values, .. } => values.len(),
            Column::Float64 { values, .. } => values.len(),
            Column::Bool(v) => v.len(),
            Column::Bytes16(v) => v.len(),
            Column::Str { ids, .. } => ids.len(),
        }
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    pub fn as_i64(&self) -> Option<&[i64]> {
        match self {
            Column::Int64(v) | Column::Fixed64 { values: v, .. } => Some(v),
            _ => None,
        }
    }

    pub fn as_f64(&self) -> Option<&[f64]> {
        match self {
            Column::Float64 { values, .. } => Some(values),
            _ => None,
        }
    }

    pub fn as_bool(&self) -> Option<&[bool]> {
        match self {
            Column::Bool(v) => Some(v),
            _ => None,
        }
    }

    pub fn as_bytes16(&self) -> Option<&[[u8; 16]]> {
        match self {
            Column::Bytes16(v) => Some(v),
            _ => None,
        }
    }
}

/// A 1-axis or 2-axis batch of named columns.
#[derive(Debug, Clone)]
pub struct Batch {
    pub parent_rows: usize,
    pub child_rows: usize,
    pub groups: Vec<(String, i8, Vec<i64>)>,
    pub columns: Vec<(String, Axis, Column, Option<Vec<u8>>)>,
}

impl Batch {
    /// Construct a flat (1-axis) batch from `(name, Column)` pairs.
    pub fn new(cols: impl IntoIterator<Item = (impl Into<String>, Column)>) -> Result<Self> {
        let mut columns = Vec::new();
        let mut nrows: Option<usize> = None;
        for (name, col) in cols {
            let n = col.len();
            if let Some(exp) = nrows {
                if n != exp {
                    return Err(Error::custom("column row count mismatch"));
                }
            } else {
                nrows = Some(n);
            }
            columns.push((name.into(), Axis::Parent, col, None));
        }
        Ok(Self {
            parent_rows: nrows.unwrap_or(0),
            child_rows: 0,
            groups: Vec::new(),
            columns,
        })
    }

    /// Construct a 2-axis (`Parent -> Child`) batch (e.g. L2 Order Book messages + level items).
    pub fn new_grouped(
        parent_cols: impl IntoIterator<Item = (impl Into<String>, Column)>,
        groups: impl IntoIterator<Item = (impl Into<String>, i8, Vec<i64>)>,
        child_cols: impl IntoIterator<Item = (impl Into<String>, Column)>,
    ) -> Result<Self> {
        let mut columns = Vec::new();
        let mut p_rows: Option<usize> = None;
        for (name, col) in parent_cols {
            if let Some(exp) = p_rows {
                if col.len() != exp {
                    return Err(Error::custom("parent column row count mismatch"));
                }
            } else {
                p_rows = Some(col.len());
            }
            columns.push((name.into(), Axis::Parent, col, None));
        }
        let grp_vec: Vec<(String, i8, Vec<i64>)> = groups
            .into_iter()
            .map(|(n, d, v)| (n.into(), d, v))
            .collect();
        let pr = p_rows.unwrap_or_else(|| grp_vec.first().map(|g| g.2.len()).unwrap_or(0));
        let mut sum_c = 0usize;
        for g in &grp_vec {
            if g.2.len() != pr {
                return Err(Error::custom("group count length mismatch"));
            }
            sum_c += g.2.iter().map(|&x| x as usize).sum::<usize>();
        }
        for (name, col) in child_cols {
            if col.len() != sum_c {
                return Err(Error::custom("child column row count mismatch"));
            }
            columns.push((name.into(), Axis::Child, col, None));
        }
        Ok(Self {
            parent_rows: pr,
            child_rows: sum_c,
            groups: grp_vec,
            columns,
        })
    }

    pub fn column(&self, name: &str) -> Option<&Column> {
        self.columns
            .iter()
            .find(|(n, _, _, _)| n == name)
            .map(|(_, _, c, _)| c)
    }

    pub fn infer_schema(&self) -> Result<Schema> {
        let cols: Vec<Col> = self
            .columns
            .iter()
            .map(|(name, axis, col, nulls)| {
                let (pk, sc) = match col {
                    Column::Int64(_) => (ffi::AURA_KIND_INT64, 0),
                    Column::Fixed64 { scale, .. } => (ffi::AURA_KIND_INT64, *scale),
                    Column::Float64 { scale, .. } => (ffi::AURA_KIND_FLOAT64, *scale),
                    Column::Bool(_) => (ffi::AURA_KIND_BOOL, 0),
                    Column::Bytes16(_) => (ffi::AURA_KIND_BYTES16, 0),
                    Column::Str { .. } => (ffi::AURA_KIND_STR, 0),
                };
                let mut c = Col::base(name, pk, sc, 0);
                c.axis = *axis;
                if nulls.is_some() {
                    c.flags |= ffi::AURA_SF_NULLABLE;
                }
                c
            })
            .collect();
        let mut s = Schema::new(cols)?;
        if !self.groups.is_empty() {
            let gspec: Vec<(&str, i8)> = self
                .groups
                .iter()
                .map(|(n, d, _)| (n.as_str(), *d))
                .collect();
            s = s.with_groups(&gspec)?;
        }
        Ok(s)
    }
}
