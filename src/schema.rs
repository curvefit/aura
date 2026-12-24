use std::collections::HashSet;
use std::ffi::{CStr, CString};
use std::os::raw::c_char;

use crate::error::{Error, Result};
use crate::ffi;

/// Most columns a schema can have.
pub const MAX_COLUMNS: usize = ffi::AURA_MAX_COLUMNS;
/// Longest column or group name, in bytes.
pub const MAX_NAME_LEN: usize = ffi::AURA_MAX_NAME - 1;
/// Most child groups (for example `bids` and `asks`) a 2-axis schema can have.
pub const MAX_GROUPS: usize = ffi::AURA_MAX_GROUPS;
/// Largest decimal scale of a fixed-point column.
pub const MAX_SCALE: u8 = 18;
/// The scale of a float column stored as raw IEEE-754 bits instead of decimal fixed point.
///
/// Raw storage keeps every `f64` bit for bit (NaN payloads, `-0.0`, infinities, subnormals). A decimal
/// scale `s` in `0..=18` stores `round(x * 10^s)` as an integer, which compresses much better but only
/// holds values with at most `s` decimals; see [`Column::Float64`](crate::Column::Float64).
pub const RAW_FLOAT_SCALE: u8 = 255;

/// Which axis of a 2-axis (parent/child) table a column belongs to.
///
/// A flat table has only parent columns. In an order book, each parent row is one message (`ts`,
/// `is_snapshot`) and owns a run of child rows (price levels), split into groups such as `bids` and
/// `asks` by per-message group counts.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Axis {
    /// One value per parent row (message, trade, candle).
    Parent = 0,
    /// One value per child row (order-book level).
    Child = 1,
}

/// Encoder effort profile. Measured on six public tuning files (2026-12-01): `Small` took 1.4-1.9x the write
/// time of `Default` and was 0.1-12% smaller on four of them, 0.9-1.5% larger on two (it is not always
/// smaller); `Fast` was within 2% of `Default` in size and time.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Profile {
    /// Less search while planning.
    Fast = 0,
    /// The default.
    Default = 1,
    /// More search and coder effort: usually smaller, slower to write, not always smaller.
    Small = 2,
}

/// Physical value kind of a column.
#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum Kind {
    /// 64-bit integers, optionally fixed point with a decimal scale.
    Int64,
    /// 64-bit floats, stored as decimal fixed point or as raw IEEE bits ([`RAW_FLOAT_SCALE`]).
    Float64,
    /// Booleans.
    Bool,
    /// 16-byte values such as UUIDs.
    Bytes16,
    /// Dictionary-coded byte strings.
    Str,
}

impl Kind {
    pub(crate) fn from_raw(k: u8) -> Option<Self> {
        match k {
            ffi::AURA_KIND_INT64 => Some(Kind::Int64),
            ffi::AURA_KIND_FLOAT64 => Some(Kind::Float64),
            ffi::AURA_KIND_BOOL => Some(Kind::Bool),
            ffi::AURA_KIND_BYTES16 => Some(Kind::Bytes16),
            ffi::AURA_KIND_STR => Some(Kind::Str),
            _ => None,
        }
    }

    /// Lower-case name of the kind (`int64`, `float64`, `bool`, `bytes16`, `str`).
    pub fn name(self) -> &'static str {
        match self {
            Kind::Int64 => "int64",
            Kind::Float64 => "float64",
            Kind::Bool => "bool",
            Kind::Bytes16 => "bytes16",
            Kind::Str => "str",
        }
    }
}

/// Column definition for [`Schema::new`].
///
/// Use the constructors ([`Col::timestamp`], [`Col::price`], [`Col::string`], ...) and the modifiers
/// [`Col::nullable`] and [`Col::child`]. The public fields expose the encoder's predictor settings for
/// hand-tuned schemas; the defaults (`AURA_OP_AUTO`, `AURA_CTX_AUTO`) let the writer choose them from the
/// first batch, which is what most users want. Column indices in `ref_a`, `ref_b`, `ctx_column` and
/// `cond_column` are positions in the column list and must point at an earlier column.
#[derive(Debug, Clone)]
pub struct Col {
    /// Column name: 1 to 63 bytes, no NUL, unique in the schema.
    pub name: String,
    /// Parent or child axis.
    pub axis: Axis,
    /// Physical kind (`ffi::AURA_KIND_*`).
    pub phys_kind: u8,
    /// Decimal scale: `0..=18`, or [`RAW_FLOAT_SCALE`] for raw floats.
    pub scale: u8,
    /// Column flags (`ffi::AURA_COL_*`), for example nullable.
    pub flags: u8,
    /// Predictor (`ffi::AURA_OP_*`); `AURA_OP_AUTO` lets the writer choose.
    pub pred_op: u8,
    /// First reference column of the predictor.
    pub ref_a: Option<u16>,
    /// Second reference column of the predictor.
    pub ref_b: Option<u16>,
    /// Context mode (`ffi::AURA_CTX_*`); `AURA_CTX_AUTO` lets the writer choose.
    pub ctx_mode: u8,
    /// Column the context is computed from.
    pub ctx_column: Option<u16>,
    /// Condition column of `AURA_COL_OMIT_WHEN_ZERO`.
    pub cond_column: Option<u16>,
    /// Domain hint for automatic planning: 0 generic, 1 time, 2 price, 3 quantity, 4 sequence, 5 count.
    pub domain: u8,
}

impl Col {
    pub(crate) fn base(name: &str, phys_kind: u8, scale: u8, domain: u8) -> Self {
        Self {
            name: name.to_string(),
            axis: Axis::Parent,
            phys_kind,
            scale,
            flags: 0,
            pred_op: ffi::AURA_OP_AUTO,
            ref_a: None,
            ref_b: None,
            ctx_mode: ffi::AURA_CTX_AUTO,
            ctx_column: None,
            cond_column: None,
            domain,
        }
    }

    /// Integer timestamp that mostly increases (delta coded). The first parent timestamp column of a
    /// schema becomes its time column (see [`Schema::with_time_column`]).
    pub fn timestamp(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 1);
        c.pred_op = ffi::AURA_OP_STEP;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    /// Integer timestamp on a fixed grid, such as candle open times (second differences).
    pub fn grid_timestamp(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 1);
        c.pred_op = ffi::AURA_OP_GRID;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    /// Boolean trade side (buy/sell).
    pub fn side(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_BOOL, 0, 0)
    }

    /// Boolean flag.
    pub fn flag(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_BOOL, 0, 0)
    }

    /// Fixed-point price with `decimals` decimal places (write it as [`Column::Fixed64`](crate::Column::Fixed64)
    /// ticks with the same scale).
    pub fn price(name: &str, decimals: u8) -> Self {
        Self::base(name, ffi::AURA_KIND_INT64, decimals, 2)
    }

    /// Non-negative fixed-point quantity with `decimals` decimal places.
    pub fn qty(name: &str, decimals: u8) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, decimals, 3);
        c.flags |= ffi::AURA_COL_UNSIGNED;
        c
    }

    /// Non-negative integer count.
    pub fn count(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 5);
        c.flags |= ffi::AURA_COL_UNSIGNED;
        c
    }

    /// Sequence number that mostly increases by one.
    pub fn seq(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 4);
        c.pred_op = ffi::AURA_OP_STEP;
        c
    }

    /// Plain 64-bit integer.
    pub fn int(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_INT64, 0, 0)
    }

    /// Float stored as decimal fixed point with `decimals` places (`0..=18`). Writing a value that is not
    /// exact at that scale is an error (nothing is rounded) unless the column keeps exceptions
    /// ([`Col::with_exceptions`]).
    pub fn float(name: &str, decimals: u8) -> Self {
        Self::base(name, ffi::AURA_KIND_FLOAT64, decimals, 0)
    }

    /// Keep values that are not exact at this float column's decimal scale as exceptions instead of
    /// refusing them: the column is stored as ticks, and each value off the grid (a rounding artefact such
    /// as `100.85000000000001`, a value with more decimals, `-0.0`, an infinity, NaN) is kept bit for bit
    /// in its block. Reading such a column always gives doubles. ([`write()`](crate::write) chooses the
    /// scale and the exceptions itself.)
    ///
    /// ```
    /// use aura::{Batch, Col, Column, File, Schema, Writer};
    /// let mut px: Vec<f64> = (0..32).map(|i| (966_700 + i) as f64 / 10.0).collect();
    /// px[3] = 96676.70000000001; // a median interpolated one ULP above 96676.7
    /// let scale = 1;
    /// let schema = Schema::new([Col::float("px", scale).with_exceptions()]).unwrap();
    /// let mut w = Writer::create_memory(&schema).unwrap();
    /// w.write_batch(&Batch::new(vec![("px", Column::decimal_f64(px.clone(), scale))]).unwrap()).unwrap();
    /// let got = File::from_bytes(w.finish_into_vec().unwrap()).unwrap().query().finish().unwrap();
    /// assert_eq!(got.column("px").unwrap().as_f64().unwrap(), &px[..]);
    /// ```
    pub fn with_exceptions(mut self) -> Self {
        self.flags |= ffi::AURA_COL_EXCEPTIONS;
        self
    }

    /// Float stored as raw IEEE-754 bits ([`RAW_FLOAT_SCALE`]); every value round-trips bit for bit.
    pub fn float_raw(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_FLOAT64, RAW_FLOAT_SCALE, 0)
    }

    /// 16-byte value such as a UUID.
    pub fn uuid(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_BYTES16, 0, 0);
        c.pred_op = ffi::AURA_OP_RAW;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    /// Dictionary-coded string.
    pub fn string(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_STR, 0, 0)
    }

    /// Move the column to the child axis.
    pub fn child(mut self) -> Self {
        self.axis = Axis::Child;
        self
    }

    /// Allow nulls: a batch may then give the column a null mask (see [`Batch::with_nulls`](crate::Batch::with_nulls)).
    pub fn nullable(mut self) -> Self {
        self.flags |= ffi::AURA_COL_NULLABLE;
        self
    }

    /// Mark a parent boolean column as the order-book snapshot flag: a row with the flag set replaces the
    /// book instead of updating it.
    pub fn snapshot_flag(mut self) -> Self {
        self.flags |= ffi::AURA_COL_SNAP_CLEAR;
        self
    }

    /// Record per-block min/max (or a small distinct-value set) in the block directory so `where`
    /// filters on this column skip non-matching blocks (Format 1.2, version byte 13). Allowed on
    /// parent-axis integer, date/time or dictionary text/binary columns (at most 8 per file).
    pub fn key_stats(mut self) -> Self {
        self.flags |= ffi::AURA_COL_KEY_STATS;
        self
    }
}

/// Name validity shared by columns and groups.
fn check_name(what: &str, name: &str) -> Result<()> {
    if name.is_empty() {
        return Err(Error::schema(format!("{what} name is empty")));
    }
    if name.as_bytes().contains(&0) {
        return Err(Error::schema(format!(
            "{what} name {name:?} contains a NUL byte"
        )));
    }
    if name.len() > MAX_NAME_LEN {
        return Err(Error::schema(format!(
            "{what} name '{name}' is {} bytes long (max {MAX_NAME_LEN})",
            name.len()
        )));
    }
    Ok(())
}

/// Bounded read of a NUL-terminated name stored in a fixed array.
pub(crate) fn fixed_name(buf: &[c_char]) -> &str {
    // c_char is i8 on x86-64 and Apple arm64 but u8 on Linux aarch64: cast() works for both
    let bytes = unsafe { std::slice::from_raw_parts(buf.as_ptr().cast::<u8>(), buf.len()) };
    CStr::from_bytes_until_nul(bytes)
        .ok()
        .and_then(|c| c.to_str().ok())
        .unwrap_or("")
}

/// Description of one column of a [`Schema`], as returned by [`Schema::column`].
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ColumnInfo {
    /// Column name.
    pub name: String,
    /// Physical kind.
    pub kind: Kind,
    /// Parent or child axis.
    pub axis: Axis,
    /// Decimal scale of the integers a read gives: `Some(0..=18)` for integers and decimal floats, the
    /// type's scale (up to 76) for a decimal, `None` for raw floats and for kinds without a scale.
    pub decimals: Option<u8>,
    /// Whether the column accepts nulls.
    pub nullable: bool,
    /// Whether values off the decimal grid are kept as exceptions ([`Col::with_exceptions`]).
    pub exceptions: bool,
    /// Predictor name (`auto` until the writer has planned it).
    pub predictor: &'static str,
    /// Context mode name (`auto` until the writer has planned it).
    pub context: &'static str,
}

/// Name of a predictor opcode (`ffi::AURA_OP_*`).
pub(crate) fn op_name(op: u8) -> &'static str {
    match op {
        ffi::AURA_OP_RAW => "raw",
        ffi::AURA_OP_STEP => "step",
        ffi::AURA_OP_GRID => "grid",
        ffi::AURA_OP_SIGNED_STEP => "signed_step",
        ffi::AURA_OP_FLIP => "flip",
        ffi::AURA_OP_DIFF => "diff",
        ffi::AURA_OP_DIFF_PREV => "diff_prev",
        ffi::AURA_OP_CLAMP_HI => "clamp_hi",
        ffi::AURA_OP_CLAMP_LO => "clamp_lo",
        ffi::AURA_OP_PRODUCT => "product",
        ffi::AURA_OP_LADDER => "ladder",
        ffi::AURA_OP_STATE => "state",
        ffi::AURA_OP_KEY_STEP => "key_step",
        ffi::AURA_OP_KEY_STATE => "key_state",
        ffi::AURA_OP_DELTA_DIFF => "delta_diff",
        ffi::AURA_OP_FLOAT_EXPR => "float_expr",
        ffi::AURA_OP_FOLLOW => "follow",
        ffi::AURA_OP_AUTO => "auto",
        _ => "unknown",
    }
}

/// Name of a context mode (`ffi::AURA_CTX_*`).
pub(crate) fn ctx_name(c: u8) -> &'static str {
    match c {
        ffi::AURA_CTX_NONE => "none",
        ffi::AURA_CTX_ZERO2 => "zero2",
        ffi::AURA_CTX_DT6 => "dt6",
        ffi::AURA_CTX_DT_FLIP4 => "dt_flip4",
        ffi::AURA_CTX_SIGN3 => "sign3",
        ffi::AURA_CTX_DEPTH8 => "depth8",
        ffi::AURA_CTX_PRICE_PATH5 => "price_path5",
        ffi::AURA_CTX_AUTO => "auto",
        _ => "unknown",
    }
}

/// Column layout of a file: names, kinds, axes, scales, child groups, time column and encoder settings.
///
/// Build one from the order-book preset [`Schema::book`], from [`Col`] definitions with
/// [`Schema::new`], or from a batch with [`Batch::infer_schema`](crate::Batch::infer_schema). An opened
/// file reports its schema through [`File::schema`](crate::File::schema).
#[derive(Clone)]
pub struct Schema {
    pub(crate) raw: Box<ffi::AuraSchema>,
}

impl std::fmt::Debug for Schema {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        f.debug_struct("Schema")
            .field("columns", &self.columns())
            .field("groups", &self.group_names())
            .finish()
    }
}

impl Schema {
    /// Schema from column definitions, in file order.
    ///
    /// Errors (all [`ErrorKind::Schema`](crate::ErrorKind::Schema)): no columns, more than
    /// [`MAX_COLUMNS`], an empty, too long (over [`MAX_NAME_LEN`] bytes), NUL-containing or duplicate
    /// name, an unknown kind, or a scale above [`MAX_SCALE`] (other than [`RAW_FLOAT_SCALE`] on a float).
    pub fn new(cols: impl IntoIterator<Item = Col>) -> Result<Self> {
        let cols: Vec<Col> = cols.into_iter().collect();
        if cols.is_empty() {
            return Err(Error::schema("a schema needs at least one column"));
        }
        if cols.len() > MAX_COLUMNS {
            return Err(Error::schema(format!(
                "too many columns: {} (max {MAX_COLUMNS})",
                cols.len()
            )));
        }
        let mut seen = HashSet::new();
        for c in &cols {
            check_name("column", &c.name)?;
            if !seen.insert(c.name.as_str()) {
                return Err(Error::schema(format!("duplicate column name '{}'", c.name)));
            }
            let kind = Kind::from_raw(c.phys_kind).ok_or_else(|| {
                Error::schema(format!(
                    "column '{}': unknown physical kind {}",
                    c.name, c.phys_kind
                ))
            })?;
            let raw_float = kind == Kind::Float64 && c.scale == RAW_FLOAT_SCALE;
            if c.scale > MAX_SCALE && !raw_float {
                return Err(Error::schema(format!(
                    "column '{}': scale {} is out of range (0..={MAX_SCALE}{})",
                    c.name,
                    c.scale,
                    if kind == Kind::Float64 {
                        ", or RAW_FLOAT_SCALE for raw floats"
                    } else {
                        ""
                    }
                )));
            }
            if c.flags & ffi::AURA_COL_EXCEPTIONS != 0 && (kind != Kind::Float64 || raw_float) {
                return Err(Error::schema(format!(
                    "column '{}': exceptions apply only to float columns stored with decimals",
                    c.name
                )));
            }
        }

        let mut raw = ffi::AuraSchema::boxed();
        unsafe { ffi::aura_schema_init(&mut *raw) };
        for c in &cols {
            let cname = CString::new(c.name.as_str()).expect("checked for NUL above");
            let idx = unsafe {
                ffi::aura_schema_add_column(
                    &mut *raw,
                    cname.as_ptr(),
                    c.phys_kind,
                    c.axis as u8,
                    c.scale,
                    c.flags,
                    c.pred_op,
                    c.ref_a.unwrap_or(ffi::AURA_NO_COLUMN),
                    c.ref_b.unwrap_or(ffi::AURA_NO_COLUMN),
                    c.ctx_mode,
                    c.ctx_column.unwrap_or(ffi::AURA_NO_COLUMN),
                )
            };
            let u = usize::try_from(idx)
                .map_err(|_| Error::from_code(idx).context(format!("column '{}'", c.name)))?;
            raw.columns[u].cond_column = c.cond_column.unwrap_or(ffi::AURA_NO_COLUMN);
            raw.columns[u].unit_domain = c.domain;
            if raw.ts_column < 0 && c.axis == Axis::Parent && c.domain == 1 {
                raw.ts_column = u as i32;
            }
        }
        Ok(Self { raw })
    }

    /// Make this a 2-axis schema with child groups `(name, direction)`, for example
    /// `[("bids", -1), ("asks", 1)]`. Direction -1 means levels descend (bids), +1 ascend (asks), 0
    /// unordered. At most [`MAX_GROUPS`] groups with unique names.
    pub fn with_groups(mut self, groups: &[(&str, i8)]) -> Result<Self> {
        if groups.len() > MAX_GROUPS {
            return Err(Error::schema(format!(
                "too many child groups: {} (max {MAX_GROUPS})",
                groups.len()
            )));
        }
        let mut seen = HashSet::new();
        for (name, dir) in groups {
            check_name("group", name)?;
            if !seen.insert(*name) {
                return Err(Error::schema(format!("duplicate group name '{name}'")));
            }
            if !(-1..=1).contains(dir) {
                return Err(Error::schema(format!(
                    "group '{name}': direction {dir} is not -1, 0 or 1"
                )));
            }
        }
        self.raw.group_names = [[0; ffi::AURA_MAX_NAME]; ffi::AURA_MAX_GROUPS];
        self.raw.group_dirs = [0; ffi::AURA_MAX_GROUPS];
        self.raw.num_groups = groups.len() as u8;
        for (i, (name, dir)) in groups.iter().enumerate() {
            for (j, &b) in name.as_bytes().iter().enumerate() {
                self.raw.group_names[i][j] = b as c_char;
            }
            self.raw.group_dirs[i] = *dir;
        }
        Ok(self)
    }

    /// Target number of parent rows per block (default 65,536; 0 means the default). Smaller blocks make
    /// time-range reads finer grained and files slightly larger. The writer gathers rows across
    /// [`Writer::write_batch`](crate::Writer::write_batch) calls, so every block but the last is full.
    pub fn with_block_size(mut self, rows: u32) -> Self {
        self.raw.block_target = rows;
        self
    }

    /// Encoder effort profile.
    pub fn with_profile(mut self, profile: Profile) -> Self {
        self.raw.profile = profile as u8;
        self
    }

    /// 2-axis L2 order-book preset: parent `ts`, `is_snapshot`; child groups `bids` (descending) and
    /// `asks` (ascending) with child columns `price`, `qty`. Read it back with
    /// [`ReadBuilder::depth`](crate::ReadBuilder::depth).
    pub fn book(price_decimals: u8, qty_decimals: u8) -> Result<Self> {
        Self::book_with_levels(price_decimals, qty_decimals, Vec::new(), Vec::new())
    }

    /// The same layout with further integer state columns per level after `qty` (an order count, a second
    /// quantity, ...; at most 7), each stored as book state (`AURA_OP_STATE`) like the quantity. The replay
    /// arrays ([`File::replay`](crate::File::replay)) carry every column stored this way as a value of the
    /// level. For nullable level columns or automatic per-level planning that matches the flat-book writer's
    /// size, use [`Schema::book_with_levels`].
    pub fn book_with_values(price_decimals: u8, qty_decimals: u8, values: &[&str]) -> Result<Self> {
        if values.len() > 7 {
            return Err(Error::schema("a book level has at most 8 values"));
        }
        let levels = values
            .iter()
            .map(|v| Col {
                pred_op: ffi::AURA_OP_STATE,
                ctx_mode: ffi::AURA_CTX_DEPTH8,
                ..Col::int(v).child()
            })
            .collect();
        Self::book_with_levels(price_decimals, qty_decimals, Vec::new(), levels)
    }

    /// The book layout with further per-message columns after `is_snapshot` (a sequence number, an exchange
    /// time, an update id: one value per message, given in the batch's parent columns) and further integer
    /// level columns after `qty`.
    ///
    /// Each message column must be a parent column; its predictor and context are the writer's choice unless
    /// set on the [`Col`] (its references, if any, count the columns of the finished layout: `ts` 0,
    /// `is_snapshot` 1, then the message columns in order). Each extra level column in `values` is planned
    /// automatically (`AURA_OP_AUTO` / `AURA_CTX_AUTO`), letting the core pick the smallest coding
    /// (`omit_when_zero`, `diff`, `state`, or generic) just like the flat-book path. For nullable or
    /// non-integer level columns, use [`Schema::book_with_levels`].
    ///
    /// ```
    /// use aura::{Col, Schema};
    /// let s = Schema::book_with_columns(2, 4, vec![Col::seq("update_id"), Col::int("event_ts")], &["orders"]).unwrap();
    /// let names: Vec<_> = s.columns().into_iter().map(|c| c.name).collect();
    /// assert_eq!(names, ["ts", "is_snapshot", "update_id", "event_ts", "price", "qty", "orders"]);
    /// ```
    pub fn book_with_columns(
        price_decimals: u8,
        qty_decimals: u8,
        message: Vec<Col>,
        values: &[&str],
    ) -> Result<Self> {
        let levels = values.iter().map(|v| Col::int(v).child()).collect();
        Self::book_with_levels(price_decimals, qty_decimals, message, levels)
    }

    /// The book layout with further per-message columns after `is_snapshot` and arbitrary per-level columns
    /// after `qty` (including nullable, decimal, string, or flag level columns).
    ///
    /// Each message column must be on the parent axis; each level column is placed on the child axis (whether
    /// or not [`Col::child`] was called on it). Unless a predictor is explicitly set on a [`Col`], the core
    /// planner chooses the smallest coding for each message and level column (for level columns, comparing
    /// `omit_when_zero`, `diff`, `state`, and generic predictors, matching the flat-book writer). Setting
    /// `pred_op = ffi::AURA_OP_STATE` on a non-null level column stores it as book state keyed by `price` so
    /// [`File::replay`](crate::File::replay) carries it.
    ///
    /// ```
    /// use aura::{Col, Schema};
    /// let s = Schema::book_with_levels(
    ///     2,
    ///     4,
    ///     vec![Col::seq("update_id"), Col::string("feed")],
    ///     vec![Col::int("orders").nullable(), Col::qty("qty_b", 4).nullable()],
    /// ).unwrap();
    /// let names: Vec<_> = s.columns().into_iter().map(|c| c.name).collect();
    /// assert_eq!(names, ["ts", "is_snapshot", "update_id", "feed", "price", "qty", "orders", "qty_b"]);
    /// ```
    pub fn book_with_levels(
        price_decimals: u8,
        qty_decimals: u8,
        message: Vec<Col>,
        levels: Vec<Col>,
    ) -> Result<Self> {
        let mut cols = vec![
            Col::timestamp("ts"),
            Col::flag("is_snapshot").snapshot_flag(),
        ];
        for c in message {
            if c.axis != Axis::Parent {
                return Err(Error::schema(format!(
                    "message column '{}' must be on the parent axis (one value per message)",
                    c.name
                )));
            }
            if c.flags & ffi::AURA_COL_SNAP_CLEAR != 0 {
                return Err(Error::schema(format!(
                    "message column '{}': the book's snapshot flag is 'is_snapshot'",
                    c.name
                )));
            }
            cols.push(c);
        }
        let px = u16::try_from(cols.len())
            .map_err(|_| Error::schema("too many message columns for a book"))?;
        cols.push(Col {
            pred_op: ffi::AURA_OP_LADDER,
            ctx_mode: ffi::AURA_CTX_DEPTH8,
            ..Col::price("price", price_decimals).child()
        });
        cols.push(Col {
            pred_op: ffi::AURA_OP_STATE,
            ref_a: Some(px),
            ctx_mode: ffi::AURA_CTX_DEPTH8,
            ..Col::qty("qty", qty_decimals).child()
        });
        for mut c in levels {
            if c.flags & ffi::AURA_COL_SNAP_CLEAR != 0 {
                return Err(Error::schema(format!(
                    "level column '{}': the book's snapshot flag is 'is_snapshot'",
                    c.name
                )));
            }
            if c.pred_op == ffi::AURA_OP_LADDER {
                return Err(Error::schema(format!(
                    "level column '{}': the book's price ladder is 'price'",
                    c.name
                )));
            }
            c.axis = Axis::Child;
            if c.pred_op == ffi::AURA_OP_STATE {
                if c.ref_a.is_none() {
                    c.ref_a = Some(px);
                }
                if c.ctx_mode == ffi::AURA_CTX_AUTO {
                    c.ctx_mode = ffi::AURA_CTX_DEPTH8;
                }
            }
            cols.push(c);
        }
        let mut s = Self::new(cols)?.with_groups(&[("bids", -1), ("asks", 1)])?;
        s.raw.key_mode = ffi::AURA_KEY_GROUP_PRICE;
        Ok(s)
    }

    /// Name the time column that [`ReadBuilder::range`](crate::ReadBuilder::range) filters on and the
    /// block index records. It must be a parent `Int64` column (or a decimal `Float64` column, filtered
    /// in ticks).
    ///
    /// By default the first [`Col::timestamp`] column is the time column; a schema without one (for
    /// example from [`Batch::infer_schema`](crate::Batch::infer_schema)) lets the writer pick the first
    /// parent integer column named like a time (`ts`, `time`, `timestamp`, `date`, `*_time`, ...).
    pub fn with_time_column(mut self, name: &str) -> Result<Self> {
        let idx = self
            .column_index(name)
            .ok_or_else(|| Error::schema(format!("time column '{name}' is not in the schema")))?;
        let sl = &self.raw.columns[idx];
        let ok = sl.axis == 0
            && (sl.phys_kind == ffi::AURA_KIND_INT64
                || (sl.phys_kind == ffi::AURA_KIND_FLOAT64 && sl.scale != RAW_FLOAT_SCALE));
        if !ok {
            return Err(Error::schema(format!(
                "time column '{name}' must be a parent Int64 column (or a decimal Float64 column)"
            )));
        }
        self.raw.ts_column = idx as i32;
        Ok(self)
    }

    /// Write the file without a time column: no column is picked automatically, and
    /// [`ReadBuilder::range`](crate::ReadBuilder::range) on the file is an error.
    pub fn without_time_column(mut self) -> Self {
        self.raw.ts_column = ffi::AURA_TS_NONE;
        self
    }

    /// Restore the default: the writer picks the time column from the column names.
    pub fn with_auto_time_column(mut self) -> Self {
        self.raw.ts_column = ffi::AURA_TS_AUTO;
        self
    }

    /// The time column's position, if the schema has one (always `None` for an automatic choice that
    /// the writer has not made yet).
    pub fn time_column_index(&self) -> Option<usize> {
        usize::try_from(self.raw.ts_column)
            .ok()
            .filter(|&i| i < self.num_columns())
    }

    /// The time column's name, if the schema has one.
    pub fn time_column(&self) -> Option<&str> {
        self.time_column_index().map(|i| self.column_name(i))
    }

    /// Whether this is an L2 order-book schema that [`ReadBuilder::depth`](crate::ReadBuilder::depth) can
    /// read: child groups, a child ladder price column, a child state quantity column and
    /// group-and-price keying (as [`Schema::book`] builds it).
    pub fn is_order_book(&self) -> bool {
        let columns = &self.raw.columns[..self.num_columns()];
        let child_op = |op| columns.iter().any(|s| s.axis == 1 && s.pred_op == op);
        self.num_groups() > 0
            && self.raw.key_mode == ffi::AURA_KEY_GROUP_PRICE
            && child_op(ffi::AURA_OP_LADDER)
            && child_op(ffi::AURA_OP_STATE)
    }

    /// Number of columns.
    pub fn num_columns(&self) -> usize {
        (self.raw.num_columns as usize).min(MAX_COLUMNS)
    }

    /// Number of child groups (0 for a flat schema).
    pub fn num_groups(&self) -> usize {
        (self.raw.num_groups as usize).min(MAX_GROUPS)
    }

    /// Name of column `idx`, or `""` if `idx` is out of range.
    pub fn column_name(&self, idx: usize) -> &str {
        if idx >= self.num_columns() {
            return "";
        }
        fixed_name(&self.raw.columns[idx].name)
    }

    /// Position of the column named `name`.
    pub fn column_index(&self, name: &str) -> Option<usize> {
        (0..self.num_columns()).find(|&i| self.column_name(i) == name)
    }

    /// Column names in file order.
    pub fn column_names(&self) -> Vec<&str> {
        (0..self.num_columns())
            .map(|i| self.column_name(i))
            .collect()
    }

    /// Description of column `idx`, or `None` if out of range.
    pub fn column(&self, idx: usize) -> Option<ColumnInfo> {
        if idx >= self.num_columns() {
            return None;
        }
        let sl = &self.raw.columns[idx];
        let kind = Kind::from_raw(sl.phys_kind)?;
        let decimals = match kind {
            Kind::Int64 if sl.logical.type_ == ffi::AURA_T_DECIMAL => Some(sl.logical.dec_scale),
            Kind::Int64 => Some(sl.scale),
            Kind::Float64 if sl.scale != RAW_FLOAT_SCALE => Some(sl.scale),
            _ => None,
        };
        Some(ColumnInfo {
            name: self.column_name(idx).to_string(),
            kind,
            axis: if sl.axis == 0 {
                Axis::Parent
            } else {
                Axis::Child
            },
            decimals,
            nullable: sl.column_flags & ffi::AURA_COL_NULLABLE != 0,
            exceptions: sl.column_flags & ffi::AURA_COL_EXCEPTIONS != 0,
            predictor: op_name(sl.pred_op),
            context: ctx_name(sl.ctx_mode),
        })
    }

    /// Descriptions of all columns, in file order.
    pub fn columns(&self) -> Vec<ColumnInfo> {
        (0..self.num_columns())
            .filter_map(|i| self.column(i))
            .collect()
    }

    /// Names of columns carrying per-block key statistics (Format 1.2), in file order.
    pub fn key_columns(&self) -> Vec<&str> {
        (0..self.num_columns())
            .filter(|&i| self.raw.columns[i].column_flags & ffi::AURA_COL_KEY_STATS != 0)
            .map(|i| self.column_name(i))
            .collect()
    }

    /// Child group names, in order.
    pub fn group_names(&self) -> Vec<&str> {
        (0..self.num_groups())
            .map(|g| fixed_name(&self.raw.group_names[g]))
            .collect()
    }

    /// Direction of child group `g` (-1 descending, +1 ascending, 0 unordered).
    pub fn group_direction(&self, g: usize) -> Option<i8> {
        (g < self.num_groups()).then(|| self.raw.group_dirs[g])
    }

    /// The raw C schema. Not covered by semver.
    #[doc(hidden)]
    pub fn raw(&self) -> &ffi::AuraSchema {
        &self.raw
    }
}
