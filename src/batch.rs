use std::collections::hash_map::RandomState;
use std::collections::HashSet;
use std::hash::BuildHasher;

use crate::error::{Error, Result};
use crate::ffi;
use crate::schema::{Axis, Col, Schema};

/// The values of one column.
///
/// New kinds may be added in later versions, so a `match` on a `Column` needs a wildcard arm.
#[derive(Debug, Clone, PartialEq)]
#[non_exhaustive]
pub enum Column {
    /// Plain 64-bit integers (scale 0).
    Int64(Vec<i64>),
    /// Fixed-point integers: the value of row `r` is `values[r] / 10^scale` (`scale` in `0..=18`).
    /// Prices and quantities are usually stored this way, as integer ticks. A column with scale 0 is
    /// a plain integer column and reads back as [`Column::Int64`].
    Fixed64 {
        /// Values in ticks of `10^-scale`.
        values: Vec<i64>,
        /// Number of decimal places.
        scale: u8,
    },
    /// 64-bit floats.
    ///
    /// `scale`: with [`Writer::open`](crate::Writer::open) (and [`write()`](crate::write)),
    /// [`RAW_FLOAT_SCALE`](crate::RAW_FLOAT_SCALE) leaves the choice to the core (raw bits, or a decimal
    /// scale with the values off it kept exactly) and a decimal scale `s` in `0..=18` states it (values
    /// off it are kept exactly too). With an explicit [`Schema`](crate::Schema), `scale` must equal the
    /// schema column's: [`RAW_FLOAT_SCALE`](crate::RAW_FLOAT_SCALE) keeps the raw IEEE-754 bits; a
    /// decimal scale stores `round(x * 10^s)`, and the writer refuses a value that is not exact at `s`
    /// (naming the column, row and value) unless the column keeps exceptions
    /// ([`Col::with_exceptions`](crate::Col::with_exceptions)). Reading gives back `ticks as f64 / 10^s`,
    /// the nearest double to the stored decimal. Build columns with [`Column::raw_f64`] or
    /// [`Column::decimal_f64`].
    Float64 {
        /// The values.
        values: Vec<f64>,
        /// [`RAW_FLOAT_SCALE`](crate::RAW_FLOAT_SCALE) or a decimal scale `0..=18`.
        scale: u8,
    },
    /// Booleans.
    Bool(Vec<bool>),
    /// 16-byte values such as UUIDs.
    Bytes16(Vec<[u8; 16]>),
    /// Dictionary-coded strings: row `r` is `dict[ids[r]]`.
    ///
    /// - Writing: `dict` is local to the batch. [`Writer::write_batch`](crate::Writer::write_batch)
    ///   interns it into the file's dictionary (equal strings share one entry across batches, new strings
    ///   may appear in any batch) and rewrites `ids` accordingly; an id outside `0..dict.len()` on a
    ///   non-null row is an error. Strings may hold any UTF-8, including NUL and the empty string.
    /// - Reading: `dict` is the file's whole dictionary (all batches, first-seen order) and `ids` index it,
    ///   so `ids` usually differ from the ones written. A dictionary column is read as `Str` when every
    ///   entry is valid UTF-8 and as [`Column::Binary`] otherwise (for example a binary column written by
    ///   the Python binding); [`Column::bytes_at`] reads either.
    Str {
        /// Per-row index into `dict`.
        ids: Vec<i32>,
        /// The distinct strings.
        dict: Vec<String>,
    },
    /// Dictionary-coded byte strings: row `r` is `dict[ids[r]]`. Stored exactly like [`Column::Str`]
    /// (the file does not distinguish the two); write it for values that are not text. On read a
    /// dictionary column comes back as `Binary` only when some entry is not valid UTF-8.
    Binary {
        /// Per-row index into `dict`.
        ids: Vec<i32>,
        /// The distinct byte strings.
        dict: Vec<Vec<u8>>,
    },
    /// 128-bit fixed-point integers: the value of row `r` is `values[r] / 10^scale`. Only read, never
    /// written by this binding: an `Int64` column with exceptions (how the Python binding stores a
    /// `decimal128` that does not fit 64 bits) reads as `Fixed128` when the rows read hold a value beyond
    /// `i64`, and as [`Column::Int64`] / [`Column::Fixed64`] otherwise.
    Fixed128 {
        /// Values in ticks of `10^-scale`.
        values: Vec<i128>,
        /// Number of decimal places (`0..=76`).
        scale: u8,
    },
}

impl Column {
    /// Float column stored as raw IEEE-754 bits ([`RAW_FLOAT_SCALE`](crate::RAW_FLOAT_SCALE)): every
    /// value, including NaN payloads, infinities and `-0.0`, round-trips bit for bit.
    pub fn raw_f64(values: Vec<f64>) -> Self {
        Column::Float64 {
            values,
            scale: crate::RAW_FLOAT_SCALE,
        }
    }

    /// Float column stored as decimal fixed point with `scale` decimals (`0..=18`). Smaller than raw
    /// storage when the values have few decimals; the typed writer keeps a value off that grid exactly as
    /// an exception, an explicit schema column refuses it (see [`Column::Float64`]).
    pub fn decimal_f64(values: Vec<f64>, scale: u8) -> Self {
        Column::Float64 { values, scale }
    }

    /// A [`Column::Str`] from one string per row, with equal strings sharing a dictionary entry
    /// (in first-seen order).
    ///
    /// ```
    /// let c = aura::Column::strings(["ES", "NQ", "ES"]);
    /// assert_eq!(c.str_at(2), Some("ES"));
    /// ```
    pub fn strings<S: AsRef<str>>(values: impl IntoIterator<Item = S>) -> Self {
        let iter = values.into_iter();
        let (lo, _) = iter.size_hint();
        let hasher = RandomState::new();
        let mut table: Vec<u32> = vec![0; 16]; // 0 = empty; otherwise dict_index + 1
        let mut mask: usize = 15;
        let mut dict: Vec<String> = Vec::new();
        let mut hashes: Vec<u64> = Vec::new();
        let mut ids: Vec<i32> = Vec::with_capacity(lo);

        for v in iter {
            let s = v.as_ref();
            let hv = hasher.hash_one(s);

            let mut slot = (hv as usize) & mask;
            let id = loop {
                let entry = table[slot];
                if entry == 0 {
                    let idx = dict.len();
                    let id = i32::try_from(idx).expect("more than 2^31 distinct strings");
                    dict.push(s.to_owned());
                    hashes.push(hv);
                    if (dict.len() + 1) * 2 > table.len() {
                        let new_cap = table.len() * 2;
                        let new_mask = new_cap - 1;
                        let mut new_table = vec![0u32; new_cap];
                        for (di, &dh) in hashes.iter().enumerate() {
                            let mut ns = (dh as usize) & new_mask;
                            while new_table[ns] != 0 {
                                ns = (ns + 1) & new_mask;
                            }
                            new_table[ns] = (di + 1) as u32;
                        }
                        table = new_table;
                        mask = new_mask;
                    } else {
                        table[slot] = (idx + 1) as u32;
                    }
                    break id;
                }
                let idx = (entry - 1) as usize;
                if hashes[idx] == hv && dict[idx].as_str() == s {
                    break idx as i32;
                }
                slot = (slot + 1) & mask;
            };
            ids.push(id);
        }
        Column::Str { ids, dict }
    }

    /// Number of rows.
    pub fn len(&self) -> usize {
        match self {
            Column::Int64(v) => v.len(),
            Column::Fixed64 { values, .. } => values.len(),
            Column::Float64 { values, .. } => values.len(),
            Column::Bool(v) => v.len(),
            Column::Bytes16(v) => v.len(),
            Column::Str { ids, .. } | Column::Binary { ids, .. } => ids.len(),
            Column::Fixed128 { values, .. } => values.len(),
        }
    }

    /// Whether the column has no rows.
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// Integer values of an `Int64` or `Fixed64` column (ticks for `Fixed64`).
    pub fn as_i64(&self) -> Option<&[i64]> {
        match self {
            Column::Int64(v) | Column::Fixed64 { values: v, .. } => Some(v),
            _ => None,
        }
    }

    /// Ticks of a `Fixed128` column.
    pub fn as_i128(&self) -> Option<&[i128]> {
        match self {
            Column::Fixed128 { values, .. } => Some(values),
            _ => None,
        }
    }

    /// Values of a `Float64` column.
    pub fn as_f64(&self) -> Option<&[f64]> {
        match self {
            Column::Float64 { values, .. } => Some(values),
            _ => None,
        }
    }

    /// Values of a `Bool` column.
    pub fn as_bool(&self) -> Option<&[bool]> {
        match self {
            Column::Bool(v) => Some(v),
            _ => None,
        }
    }

    /// Values of a `Bytes16` column.
    pub fn as_bytes16(&self) -> Option<&[[u8; 16]]> {
        match self {
            Column::Bytes16(v) => Some(v),
            _ => None,
        }
    }

    /// String of row `r` of a `Str` column, or `None` for other kinds, out-of-range rows and ids.
    pub fn str_at(&self, r: usize) -> Option<&str> {
        match self {
            Column::Str { ids, dict } => {
                let id = usize::try_from(*ids.get(r)?).ok()?;
                dict.get(id).map(String::as_str)
            }
            _ => None,
        }
    }

    /// Bytes of row `r` of a `Str` or `Binary` column, or `None` for other kinds, out-of-range rows and ids.
    pub fn bytes_at(&self, r: usize) -> Option<&[u8]> {
        match self {
            Column::Str { ids, dict } => {
                let id = usize::try_from(*ids.get(r)?).ok()?;
                dict.get(id).map(String::as_bytes)
            }
            Column::Binary { ids, dict } => {
                let id = usize::try_from(*ids.get(r)?).ok()?;
                dict.get(id).map(Vec::as_slice)
            }
            _ => None,
        }
    }

    /// Short name of the variant, for messages.
    pub(crate) fn variant_name(&self) -> String {
        match self {
            Column::Int64(_) => "Column::Int64".into(),
            Column::Fixed64 { scale, .. } => format!("Column::Fixed64 with scale {scale}"),
            Column::Float64 { scale, .. } if *scale == crate::RAW_FLOAT_SCALE => {
                "Column::Float64 with raw storage".into()
            }
            Column::Float64 { scale, .. } => format!("Column::Float64 with scale {scale}"),
            Column::Bool(_) => "Column::Bool".into(),
            Column::Bytes16(_) => "Column::Bytes16".into(),
            Column::Str { .. } => "Column::Str".into(),
            Column::Binary { .. } => "Column::Binary".into(),
            Column::Fixed128 { scale, .. } => format!("Column::Fixed128 with scale {scale}"),
        }
    }
}

/// One named column of a [`Batch`]: its axis, values and optional null mask.
#[derive(Debug, Clone, PartialEq)]
pub struct BatchColumn {
    name: String,
    axis: Axis,
    data: Column,
    nulls: Option<Vec<u8>>,
}

impl BatchColumn {
    /// Column name.
    pub fn name(&self) -> &str {
        &self.name
    }

    /// Parent or child axis.
    pub fn axis(&self) -> Axis {
        self.axis
    }

    /// The values. On a null row the value is meaningless (reads return 0, `false`, zero bytes or the
    /// previous string).
    pub fn data(&self) -> &Column {
        &self.data
    }

    /// Per-row null mask (non-zero = null), if the column has one. Masks read from a file hold 0 or 1.
    pub fn nulls(&self) -> Option<&[u8]> {
        self.nulls.as_deref()
    }

    /// Whether row `r` is null.
    pub fn is_null(&self, r: usize) -> bool {
        self.nulls
            .as_ref()
            .is_some_and(|n| n.get(r).is_some_and(|&b| b != 0))
    }

    /// Name, axis, values and null mask.
    pub fn into_parts(self) -> (String, Axis, Column, Option<Vec<u8>>) {
        (self.name, self.axis, self.data, self.nulls)
    }
}

/// One child group of a 2-axis [`Batch`]: its name, direction and per-parent-row counts.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Group {
    name: String,
    direction: i8,
    counts: Vec<i64>,
}

impl Group {
    /// Group name (for example `bids`).
    pub fn name(&self) -> &str {
        &self.name
    }

    /// -1 descending (bids), +1 ascending (asks), 0 unordered.
    pub fn direction(&self) -> i8 {
        self.direction
    }

    /// Number of child rows of this group in each parent row.
    pub fn counts(&self) -> &[i64] {
        &self.counts
    }
}

/// A table of named columns: flat (parent rows only) or 2-axis (parent rows that each own a run of child
/// rows, split into groups).
///
/// The constructors check that every column has the right number of rows, that names are unique and
/// that group counts are non-negative and add up to the child row count; a `Batch` cannot be changed
/// into an inconsistent state afterwards.
///
/// In a 2-axis batch the child rows of parent row `m` come in group order: first
/// `groups()[0].counts()[m]` rows of group 0, then the rows of group 1, and so on.
#[derive(Debug, Clone, PartialEq)]
pub struct Batch {
    parent_rows: usize,
    child_rows: usize,
    groups: Vec<Group>,
    columns: Vec<BatchColumn>,
}

fn check_unique(columns: &[BatchColumn], name: &str) -> Result<()> {
    if columns.iter().any(|c| c.name == name) {
        return Err(Error::custom(format!("duplicate column name '{name}'")));
    }
    Ok(())
}

impl Batch {
    /// (price, quantity, snapshot flag) column indexes when the batch has the shape `infer_schema`
    /// turns into an order book.
    fn book_columns(&self) -> Option<(usize, usize, Option<usize>)> {
        let names: Vec<&str> = self.groups.iter().map(|g| g.name.as_str()).collect();
        if names != ["bids", "asks"] {
            return None;
        }
        let numeric = |c: &BatchColumn| {
            c.axis == Axis::Child
                && c.nulls.is_none()
                && match &c.data {
                    Column::Int64(_) | Column::Fixed64 { .. } => true,
                    Column::Float64 { scale, .. } => *scale != crate::RAW_FLOAT_SCALE,
                    _ => false,
                }
        };
        let px = self
            .columns
            .iter()
            .position(|c| matches!(c.name.as_str(), "price" | "px") && numeric(c))?;
        let qt = px + 1;
        let qc = self.columns.get(qt)?;
        if !matches!(qc.name.as_str(), "qty" | "size" | "amount" | "quantity") || !numeric(qc) {
            return None;
        }
        let first_child = self.columns.iter().position(|c| c.axis == Axis::Child)?;
        let snap = self.columns.iter().position(|c| {
            matches!(c.name.as_str(), "is_snapshot" | "snapshot")
                && c.axis == Axis::Parent
                && matches!(c.data, Column::Bool(_))
        });
        Some((px, qt, snap.filter(|&i| i < first_child)))
    }

    /// Flat (1-axis) batch from `(name, Column)` pairs. All columns must have the same length and unique
    /// names.
    pub fn new(cols: impl IntoIterator<Item = (impl Into<String>, Column)>) -> Result<Self> {
        let mut columns: Vec<BatchColumn> = Vec::new();
        let mut nrows: Option<usize> = None;
        for (name, col) in cols {
            let name = name.into();
            check_unique(&columns, &name)?;
            let n = col.len();
            match nrows {
                Some(exp) if n != exp => {
                    return Err(Error::custom(format!(
                        "column '{name}' has {n} rows, the columns before it have {exp}"
                    )))
                }
                _ => nrows = Some(n),
            }
            columns.push(BatchColumn {
                name,
                axis: Axis::Parent,
                data: col,
                nulls: None,
            });
        }
        Ok(Self {
            parent_rows: nrows.unwrap_or(0),
            child_rows: 0,
            groups: Vec::new(),
            columns,
        })
    }

    /// 2-axis (parent/child) batch, for example order-book messages and their price levels.
    ///
    /// `groups` are `(name, direction, counts)`: `counts[m]` is the number of child rows of that group in
    /// parent row `m`. Each counts vector must have one entry per parent row, counts must be
    /// non-negative, and every child column must have as many rows as all counts together.
    pub fn new_grouped(
        parent_cols: impl IntoIterator<Item = (impl Into<String>, Column)>,
        groups: impl IntoIterator<Item = (impl Into<String>, i8, Vec<i64>)>,
        child_cols: impl IntoIterator<Item = (impl Into<String>, Column)>,
    ) -> Result<Self> {
        let mut b = Self::new(parent_cols)?;
        let groups: Vec<Group> = groups
            .into_iter()
            .map(|(n, d, v)| Group {
                name: n.into(),
                direction: d,
                counts: v,
            })
            .collect();
        if groups.is_empty() {
            return Err(Error::custom("a grouped batch needs at least one group"));
        }
        if b.columns.is_empty() {
            b.parent_rows = groups[0].counts.len();
        }
        let pr = b.parent_rows;
        let mut seen = HashSet::new();
        let mut sum_c: usize = 0;
        for g in &groups {
            if !seen.insert(g.name.as_str()) {
                return Err(Error::custom(format!("duplicate group name '{}'", g.name)));
            }
            if g.counts.len() != pr {
                return Err(Error::custom(format!(
                    "group '{}' has {} counts, the batch has {pr} parent rows",
                    g.name,
                    g.counts.len()
                )));
            }
            for (r, &c) in g.counts.iter().enumerate() {
                let c = usize::try_from(c).map_err(|_| {
                    Error::custom(format!(
                        "group '{}' parent row {r}: negative count {c}",
                        g.name
                    ))
                })?;
                sum_c = sum_c
                    .checked_add(c)
                    .ok_or_else(|| Error::custom("group counts overflow"))?;
            }
        }
        for (name, col) in child_cols {
            let name = name.into();
            check_unique(&b.columns, &name)?;
            if col.len() != sum_c {
                return Err(Error::custom(format!(
                    "child column '{name}' has {} rows, the group counts add up to {sum_c}",
                    col.len()
                )));
            }
            b.columns.push(BatchColumn {
                name,
                axis: Axis::Child,
                data: col,
                nulls: None,
            });
        }
        b.child_rows = sum_c;
        b.groups = groups;
        Ok(b)
    }

    /// Assemble a batch the reader decoded; the reader has checked the lengths.
    pub(crate) fn from_parts(
        parent_rows: usize,
        child_rows: usize,
        groups: Vec<(String, i8, Vec<i64>)>,
        columns: Vec<(String, Axis, Column, Option<Vec<u8>>)>,
    ) -> Self {
        Self {
            parent_rows,
            child_rows,
            groups: groups
                .into_iter()
                .map(|(name, direction, counts)| Group {
                    name,
                    direction,
                    counts,
                })
                .collect(),
            columns: columns
                .into_iter()
                .map(|(name, axis, data, nulls)| BatchColumn {
                    name,
                    axis,
                    data,
                    nulls,
                })
                .collect(),
        }
    }

    /// Add a column. `nulls`, if given, is a per-row mask where non-zero marks a null row; the schema
    /// column must then be nullable ([`Col::nullable`]).
    pub fn push_column(
        &mut self,
        name: impl Into<String>,
        axis: Axis,
        data: Column,
        nulls: Option<Vec<u8>>,
    ) -> Result<()> {
        let name = name.into();
        check_unique(&self.columns, &name)?;
        if axis == Axis::Child && self.groups.is_empty() {
            return Err(Error::custom(format!(
                "child column '{name}' needs a grouped batch (Batch::new_grouped)"
            )));
        }
        if axis == Axis::Parent && self.columns.is_empty() && self.groups.is_empty() {
            self.parent_rows = data.len();
        }
        let rows = self.rows(axis);
        if data.len() != rows {
            return Err(Error::custom(format!(
                "column '{name}' has {} rows, the batch has {rows}",
                data.len()
            )));
        }
        if let Some(n) = &nulls {
            if n.len() != rows {
                return Err(Error::custom(format!(
                    "null mask of column '{name}' has {} entries, the column has {rows} rows",
                    n.len()
                )));
            }
        }
        self.columns.push(BatchColumn {
            name,
            axis,
            data,
            nulls,
        });
        Ok(())
    }

    /// Give column `name` a null mask (non-zero = null) with one entry per row of the column.
    pub fn set_nulls(&mut self, name: &str, nulls: Vec<u8>) -> Result<()> {
        let rows = self.parent_rows;
        let child_rows = self.child_rows;
        let c = self
            .columns
            .iter_mut()
            .find(|c| c.name == name)
            .ok_or_else(|| Error::custom(format!("the batch has no column '{name}'")))?;
        let n = if c.axis == Axis::Parent {
            rows
        } else {
            child_rows
        };
        if nulls.len() != n {
            return Err(Error::custom(format!(
                "null mask of column '{name}' has {} entries, the column has {n} rows",
                nulls.len()
            )));
        }
        c.nulls = Some(nulls);
        Ok(())
    }

    /// [`Batch::set_nulls`] for chaining: `Batch::new(...)?.with_nulls("qty", mask)?`.
    pub fn with_nulls(mut self, name: &str, nulls: Vec<u8>) -> Result<Self> {
        self.set_nulls(name, nulls)?;
        Ok(self)
    }

    /// Number of parent rows.
    pub fn parent_rows(&self) -> usize {
        self.parent_rows
    }

    /// Number of child rows (0 for a flat batch).
    pub fn child_rows(&self) -> usize {
        self.child_rows
    }

    pub(crate) fn rows(&self, axis: Axis) -> usize {
        match axis {
            Axis::Parent => self.parent_rows,
            Axis::Child => self.child_rows,
        }
    }

    /// The columns, in order.
    pub fn columns(&self) -> &[BatchColumn] {
        &self.columns
    }

    /// The column named `name`.
    pub fn get(&self, name: &str) -> Option<&BatchColumn> {
        self.columns.iter().find(|c| c.name == name)
    }

    /// Values of the column named `name`.
    pub fn column(&self, name: &str) -> Option<&Column> {
        self.get(name).map(|c| &c.data)
    }

    /// Null mask of the column named `name`, if it has one.
    pub fn nulls(&self, name: &str) -> Option<&[u8]> {
        self.get(name).and_then(|c| c.nulls())
    }

    /// Column names, in order.
    pub fn column_names(&self) -> Vec<&str> {
        self.columns.iter().map(|c| c.name.as_str()).collect()
    }

    /// The child groups (empty for a flat batch).
    pub fn groups(&self) -> &[Group] {
        &self.groups
    }

    /// The columns, consumed.
    pub fn into_columns(self) -> Vec<BatchColumn> {
        self.columns
    }

    /// Schema that matches this batch: one column per batch column with the batch's kind, scale, axis
    /// and nullability (a column with a null mask becomes nullable), the batch's groups, and automatic
    /// predictor and time-column choice.
    ///
    /// A batch shaped like an order book gets the order-book plan of [`Schema::book`], so that
    /// [`ReadBuilder::depth`](crate::ReadBuilder::depth) works on the file: two groups named `bids` and
    /// `asks` (in that order), and a child price column (`price` or `px`) directly followed by a child
    /// quantity column (`qty`, `size`, `amount` or `quantity`), both integer, fixed-point or decimal
    /// floats without nulls. A parent boolean column `is_snapshot` (or `snapshot`) placed before the
    /// child columns becomes the snapshot flag.
    pub fn infer_schema(&self) -> Result<Schema> {
        let mut cols: Vec<Col> = self
            .columns
            .iter()
            .map(|c| {
                let (pk, sc) = match &c.data {
                    Column::Int64(_) => (ffi::AURA_KIND_INT64, 0),
                    Column::Fixed64 { scale, .. } => (ffi::AURA_KIND_INT64, *scale),
                    Column::Float64 { scale, .. } => (ffi::AURA_KIND_FLOAT64, *scale),
                    Column::Bool(_) => (ffi::AURA_KIND_BOOL, 0),
                    Column::Bytes16(_) => (ffi::AURA_KIND_BYTES16, 0),
                    Column::Str { .. } | Column::Binary { .. } => (ffi::AURA_KIND_STR, 0),
                    Column::Fixed128 { .. } => return Err(fixed128_unwritable(&c.name)),
                };
                let mut col = Col::base(&c.name, pk, sc, 0);
                col.axis = c.axis;
                if c.nulls.is_some() {
                    col.flags |= ffi::AURA_COL_NULLABLE;
                }
                Ok(col)
            })
            .collect::<Result<_>>()?;
        let book = self.book_columns();
        if let Some((px, qt, snap)) = book {
            cols[px].pred_op = ffi::AURA_OP_LADDER;
            cols[px].ctx_mode = ffi::AURA_CTX_DEPTH8;
            cols[qt].pred_op = ffi::AURA_OP_STATE;
            cols[qt].ref_a = Some(px as u16); // px < MAX_COLUMNS: column numbers are u16
            cols[qt].ctx_mode = ffi::AURA_CTX_DEPTH8;
            if let Some(sn) = snap {
                cols[sn].flags |= ffi::AURA_COL_SNAP_CLEAR;
            }
        }
        let mut s = Schema::new(cols)?;
        if book.is_some() {
            s.raw.key_mode = ffi::AURA_KEY_GROUP_PRICE;
        }
        if !self.groups.is_empty() {
            let gspec: Vec<(&str, i8)> = self
                .groups
                .iter()
                .map(|g| (g.name.as_str(), g.direction))
                .collect();
            s = s.with_groups(&gspec)?;
        }
        Ok(s)
    }
}

/// Error for writing a [`Column::Fixed128`], which this binding only reads.
pub(crate) fn fixed128_unwritable(name: &str) -> Error {
    Error::custom(format!(
        "column '{name}': Column::Fixed128 (values beyond i64) can be read but not written by this binding"
    ))
}
