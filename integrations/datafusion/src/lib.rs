//! Apache DataFusion [`TableProvider`] for Aura Format 1.0 files.
//!
//! Wraps [`aura::arrow_bridge`] so DataFusion SQL and DataFrame queries can scan single or
//! multi-file Aura datasets with:
//!
//! * **Projection pushdown**: only columns referenced by the query are decoded.
//! * **Time-range pushdown**: `ts >= ...`, `ts <= ...`, `ts > ...`, `ts < ...`, and `BETWEEN`
//!   predicates on the file's time column skip non-overlapping blocks inside Aura's C core.
//! * **Equality / `IN` pushdown**: `col = literal` and `col IN (...)` push into Aura's block-level
//!   row filter (`where`).
//! * **Limit pushdown**: `LIMIT N` stops decoding remaining blocks and files as soon as `N` rows
//!   are emitted.
//! * **Order-book snapshots**: [`AuraTableProvider::open_book`] exposes top-K resting L2 book
//!   levels as Arrow `FixedSizeList<Float64>` columns (`bid_px`, `bid_qty`, `ask_px`, `ask_qty`).

#![warn(missing_docs)]

use std::any::Any;
use std::fmt;
use std::path::PathBuf;
use std::sync::Arc;

use arrow_schema::SchemaRef;
use async_trait::async_trait;
use aura::arrow_bridge::{file_arrow_schema, file_time_column, ArrowScanOptions, AuraArrowScanner};
use aura::{File, FilterValue, TimeBound};
use datafusion::catalog::Session;
use datafusion::common::{DataFusionError, Result as DFResult, ScalarValue};
use datafusion::datasource::{TableProvider, TableType};
use datafusion::execution::{SendableRecordBatchStream, TaskContext};
use datafusion::logical_expr::{Between, BinaryExpr, Expr, Operator, TableProviderFilterPushDown};
use datafusion::physical_expr::EquivalenceProperties;
use datafusion::physical_plan::execution_plan::{Boundedness, EmissionType};
use datafusion::physical_plan::stream::RecordBatchStreamAdapter;
use datafusion::physical_plan::{
    DisplayAs, DisplayFormatType, ExecutionPlan, Partitioning, PlanProperties,
};

fn aura_err(e: aura::Error) -> DataFusionError {
    DataFusionError::External(Box::new(e))
}

/// DataFusion [`TableProvider`] backed by one or more Aura files.
#[derive(Debug, Clone)]
pub struct AuraTableProvider {
    paths: Vec<PathBuf>,
    schema: SchemaRef,
    time_column: Option<String>,
    depth: Option<usize>,
    verify_crc: bool,
}

impl AuraTableProvider {
    /// Open a single Aura file as a DataFusion table (reads schema only; zero data blocks decoded).
    pub fn open(path: impl Into<PathBuf>) -> aura::Result<Self> {
        Self::open_many(vec![path.into()])
    }

    /// Open a list of Aura files sharing the same schema as a single DataFusion table.
    pub fn open_many(paths: Vec<PathBuf>) -> aura::Result<Self> {
        if paths.is_empty() {
            return Err(aura::Error::custom(
                "AuraTableProvider requires at least one file path",
            ));
        }
        let first = File::open(&paths[0])?;
        let schema = file_arrow_schema(&first, None)?;
        let time_column = file_time_column(&first);
        Ok(Self {
            paths,
            schema,
            time_column,
            depth: None,
            verify_crc: true,
        })
    }

    /// Open one or more Aura order-book files as a top-`depth` (`1..=64`) L2 snapshot table.
    pub fn open_book(paths: Vec<PathBuf>, depth: usize) -> aura::Result<Self> {
        if paths.is_empty() {
            return Err(aura::Error::custom(
                "AuraTableProvider requires at least one file path",
            ));
        }
        let first = File::open(&paths[0])?;
        let schema = file_arrow_schema(&first, Some(depth))?;
        let time_column = file_time_column(&first);
        Ok(Self {
            paths,
            schema,
            time_column,
            depth: Some(depth),
            verify_crc: true,
        })
    }

    /// Configure whether block CRC-32 checksums are verified on every scan (default: `true`).
    pub fn with_verify_crc(mut self, verify_crc: bool) -> Self {
        self.verify_crc = verify_crc;
        self
    }

    /// File paths backing this provider.
    pub fn paths(&self) -> &[PathBuf] {
        &self.paths
    }
}

fn scalar_to_time_bound(sv: &ScalarValue) -> Option<TimeBound> {
    match sv {
        ScalarValue::Int64(Some(v)) => Some(TimeBound::Int(*v)),
        ScalarValue::Int32(Some(v)) => Some(TimeBound::Int(i64::from(*v))),
        ScalarValue::UInt64(Some(v)) => Some(TimeBound::UInt(*v)),
        ScalarValue::Float64(Some(v)) if v.is_finite() => Some(TimeBound::Float(*v)),
        ScalarValue::TimestampSecond(Some(v), _)
        | ScalarValue::TimestampMillisecond(Some(v), _)
        | ScalarValue::TimestampMicrosecond(Some(v), _)
        | ScalarValue::TimestampNanosecond(Some(v), _) => Some(TimeBound::Int(*v)),
        ScalarValue::Date32(Some(d)) => Some(TimeBound::Date(i64::from(*d))),
        ScalarValue::Utf8(Some(s)) | ScalarValue::LargeUtf8(Some(s)) => {
            Some(TimeBound::Text(s.clone()))
        }
        _ => None,
    }
}

fn scalar_to_filter_value(sv: &ScalarValue) -> Option<FilterValue> {
    match sv {
        ScalarValue::Null => Some(FilterValue::Null),
        ScalarValue::Boolean(Some(b)) => Some(FilterValue::Bool(*b)),
        ScalarValue::Int8(Some(v)) => Some(FilterValue::Int(i64::from(*v))),
        ScalarValue::Int16(Some(v)) => Some(FilterValue::Int(i64::from(*v))),
        ScalarValue::Int32(Some(v)) => Some(FilterValue::Int(i64::from(*v))),
        ScalarValue::Int64(Some(v)) => Some(FilterValue::Int(*v)),
        ScalarValue::UInt8(Some(v)) => Some(FilterValue::UInt(u64::from(*v))),
        ScalarValue::UInt16(Some(v)) => Some(FilterValue::UInt(u64::from(*v))),
        ScalarValue::UInt32(Some(v)) => Some(FilterValue::UInt(u64::from(*v))),
        ScalarValue::UInt64(Some(v)) => Some(FilterValue::UInt(*v)),
        ScalarValue::Float32(Some(v)) => Some(FilterValue::Float(f64::from(*v))),
        ScalarValue::Float64(Some(v)) => Some(FilterValue::Float(*v)),
        ScalarValue::Utf8(Some(s)) | ScalarValue::LargeUtf8(Some(s)) => {
            Some(FilterValue::Text(s.clone()))
        }
        ScalarValue::Binary(Some(b)) | ScalarValue::LargeBinary(Some(b)) => {
            Some(FilterValue::Bytes(b.clone()))
        }
        ScalarValue::TimestampSecond(Some(v), _)
        | ScalarValue::TimestampMillisecond(Some(v), _)
        | ScalarValue::TimestampMicrosecond(Some(v), _)
        | ScalarValue::TimestampNanosecond(Some(v), _) => Some(FilterValue::Int(*v)),
        ScalarValue::Date32(Some(d)) => Some(FilterValue::Date(i64::from(*d))),
        _ => None,
    }
}

fn is_pushable_filter(expr: &Expr, time_col: Option<&str>, is_depth: bool) -> bool {
    match expr {
        Expr::BinaryExpr(BinaryExpr { left, op, right }) => {
            let (col_name, lit, flipped) = match (left.as_ref(), right.as_ref()) {
                (Expr::Column(c), Expr::Literal(sv)) => (c.name.as_str(), sv, false),
                (Expr::Literal(sv), Expr::Column(c)) => (c.name.as_str(), sv, true),
                _ => return false,
            };
            match op {
                Operator::Eq if !is_depth => scalar_to_filter_value(lit).is_some(),
                Operator::Gt | Operator::GtEq | Operator::Lt | Operator::LtEq => {
                    let _ = flipped;
                    time_col == Some(col_name) && scalar_to_time_bound(lit).is_some()
                }
                _ => false,
            }
        }
        Expr::Between(Between {
            expr,
            negated: false,
            low,
            high,
        }) => {
            if let (Expr::Column(c), Expr::Literal(lo), Expr::Literal(hi)) =
                (expr.as_ref(), low.as_ref(), high.as_ref())
            {
                time_col == Some(c.name.as_str())
                    && scalar_to_time_bound(lo).is_some()
                    && scalar_to_time_bound(hi).is_some()
            } else {
                false
            }
        }
        Expr::InList(in_list) if !in_list.negated && !is_depth => {
            if let Expr::Column(_) = in_list.expr.as_ref() {
                !in_list.list.is_empty()
                    && in_list.list.iter().all(|e| match e {
                        Expr::Literal(sv) => scalar_to_filter_value(sv).is_some(),
                        _ => false,
                    })
            } else {
                false
            }
        }
        _ => false,
    }
}

fn extract_pushdowns(
    filters: &[Expr],
    time_col: Option<&str>,
    is_depth: bool,
    opts: &mut ArrowScanOptions,
) {
    for expr in filters {
        match expr {
            Expr::BinaryExpr(BinaryExpr { left, op, right }) => {
                let (col_name, lit, flipped) = match (left.as_ref(), right.as_ref()) {
                    (Expr::Column(c), Expr::Literal(sv)) => (c.name.as_str(), sv, false),
                    (Expr::Literal(sv), Expr::Column(c)) => (c.name.as_str(), sv, true),
                    _ => continue,
                };
                let eff_op = if flipped {
                    match op {
                        Operator::Gt => Operator::Lt,
                        Operator::GtEq => Operator::LtEq,
                        Operator::Lt => Operator::Gt,
                        Operator::LtEq => Operator::GtEq,
                        other => *other,
                    }
                } else {
                    *op
                };
                match eff_op {
                    Operator::Eq if !is_depth => {
                        if let Some(fv) = scalar_to_filter_value(lit) {
                            opts.filters.push((col_name.to_string(), vec![fv]));
                        }
                    }
                    Operator::Gt | Operator::GtEq if time_col == Some(col_name) => {
                        if let Some(tb) = scalar_to_time_bound(lit) {
                            opts.start = Some(tb);
                        }
                    }
                    Operator::Lt | Operator::LtEq if time_col == Some(col_name) => {
                        if let Some(tb) = scalar_to_time_bound(lit) {
                            opts.end = Some(tb);
                        }
                    }
                    _ => {}
                }
            }
            Expr::Between(Between {
                expr,
                negated: false,
                low,
                high,
            }) => {
                if let (Expr::Column(c), Expr::Literal(lo), Expr::Literal(hi)) =
                    (expr.as_ref(), low.as_ref(), high.as_ref())
                {
                    if time_col == Some(c.name.as_str()) {
                        if let Some(tb) = scalar_to_time_bound(lo) {
                            opts.start = Some(tb);
                        }
                        if let Some(tb) = scalar_to_time_bound(hi) {
                            opts.end = Some(tb);
                        }
                    }
                }
            }
            Expr::InList(in_list) if !in_list.negated && !is_depth => {
                if let Expr::Column(c) = in_list.expr.as_ref() {
                    let vals: Option<Vec<FilterValue>> = in_list
                        .list
                        .iter()
                        .map(|e| match e {
                            Expr::Literal(sv) => scalar_to_filter_value(sv),
                            _ => None,
                        })
                        .collect();
                    if let Some(vals) = vals {
                        if !vals.is_empty() {
                            opts.filters.push((c.name.clone(), vals));
                        }
                    }
                }
            }
            _ => {}
        }
    }
}

#[async_trait]
impl TableProvider for AuraTableProvider {
    fn as_any(&self) -> &dyn Any {
        self
    }

    fn schema(&self) -> SchemaRef {
        self.schema.clone()
    }

    fn table_type(&self) -> TableType {
        TableType::Base
    }

    fn supports_filters_pushdown(
        &self,
        filters: &[&Expr],
    ) -> DFResult<Vec<TableProviderFilterPushDown>> {
        let tc = self.time_column.as_deref();
        let is_depth = self.depth.is_some();
        Ok(filters
            .iter()
            .map(|e| {
                if is_pushable_filter(e, tc, is_depth) {
                    // Inexact keeps DataFusion's FilterExec for strict </> or multi-bound corner
                    // cases while letting Aura skip non-matching blocks inside C core.
                    TableProviderFilterPushDown::Inexact
                } else {
                    TableProviderFilterPushDown::Unsupported
                }
            })
            .collect())
    }

    async fn scan(
        &self,
        _state: &dyn Session,
        projection: Option<&Vec<usize>>,
        filters: &[Expr],
        limit: Option<usize>,
    ) -> DFResult<Arc<dyn ExecutionPlan>> {
        let mut opts = ArrowScanOptions::new();
        opts.projection = projection.map(|p| p.to_vec());
        opts.limit = limit;
        opts.depth = self.depth;
        opts.verify_crc = self.verify_crc;
        extract_pushdowns(
            filters,
            self.time_column.as_deref(),
            self.depth.is_some(),
            &mut opts,
        );

        let projected_schema = match &opts.projection {
            Some(indices) => Arc::new(self.schema.project(indices)?),
            None => self.schema.clone(),
        };

        let properties = PlanProperties::new(
            EquivalenceProperties::new(projected_schema.clone()),
            Partitioning::UnknownPartitioning(1),
            EmissionType::Incremental,
            Boundedness::Bounded,
        );

        Ok(Arc::new(AuraExec {
            paths: self.paths.clone(),
            full_schema: self.schema.clone(),
            projected_schema,
            opts,
            properties,
        }))
    }
}

/// Physical [`ExecutionPlan`] streaming Aura blocks as Arrow [`RecordBatch`](arrow_array::RecordBatch)es.
#[derive(Debug, Clone)]
pub struct AuraExec {
    paths: Vec<PathBuf>,
    full_schema: SchemaRef,
    projected_schema: SchemaRef,
    opts: ArrowScanOptions,
    properties: PlanProperties,
}

impl DisplayAs for AuraExec {
    fn fmt_as(&self, _t: DisplayFormatType, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(
            f,
            "AuraExec: files={}, projection={:?}, limit={:?}, depth={:?}",
            self.paths.len(),
            self.opts.projection,
            self.opts.limit,
            self.opts.depth
        )
    }
}

impl ExecutionPlan for AuraExec {
    fn name(&self) -> &str {
        "AuraExec"
    }

    fn as_any(&self) -> &dyn Any {
        self
    }

    fn properties(&self) -> &PlanProperties {
        &self.properties
    }

    fn children(&self) -> Vec<&Arc<dyn ExecutionPlan>> {
        vec![]
    }

    fn with_new_children(
        self: Arc<Self>,
        _children: Vec<Arc<dyn ExecutionPlan>>,
    ) -> DFResult<Arc<dyn ExecutionPlan>> {
        Ok(self)
    }

    fn execute(
        &self,
        partition: usize,
        _context: Arc<TaskContext>,
    ) -> DFResult<SendableRecordBatchStream> {
        if partition != 0 {
            return Err(DataFusionError::Internal(format!(
                "AuraExec only has 1 partition, requested {partition}"
            )));
        }
        let scanner = AuraArrowScanner::try_new(
            self.paths.clone(),
            self.full_schema.clone(),
            self.opts.clone(),
        )
        .map_err(aura_err)?;
        let stream = futures::stream::iter(scanner.map(|r| r.map_err(aura_err)));
        Ok(Box::pin(RecordBatchStreamAdapter::new(
            self.projected_schema.clone(),
            stream,
        )))
    }
}
