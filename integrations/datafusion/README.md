# `aura-datafusion` — Apache DataFusion `TableProvider` for Aura

Thin Rust crate wrapping `aura::arrow_bridge` (`aura` with `--features arrow`) as an Apache DataFusion 46 `TableProvider` and streaming `ExecutionPlan`.

## Features

- **Projection pushdown**: only columns referenced by the SQL/DataFrame plan are decoded from Aura blocks.
- **Time-range pushdown**: `>=`, `>`, `<=`, `<`, and `BETWEEN` predicates on the Aura file's time column skip non-overlapping blocks inside Aura's C core.
- **Equality / `IN` pushdown**: `col = literal` and `col IN (...)` push into Aura's block-level `where` filter.
- **Limit pushdown**: `LIMIT N` stops decoding remaining blocks and files once `N` rows are emitted.
- **Order-book depth snapshots**: `AuraTableProvider::open_book(paths, depth)` exposes top-`K` L2 resting levels as Arrow `FixedSizeList<Float64>` columns (`bid_px`, `bid_qty`, `ask_px`, `ask_qty`).

## Quick start

```rust
use std::sync::Arc;
use aura_datafusion::AuraTableProvider;
use datafusion::prelude::SessionContext;

#[tokio::main]
async fn main() -> datafusion::error::Result<()> {
    let ctx = SessionContext::new();
    let table = AuraTableProvider::open("trades.aura")
        .map_err(|e| datafusion::error::DataFusionError::External(Box::new(e)))?;
    ctx.register_table("trades", Arc::new(table))?;

    let df = ctx
        .sql("SELECT ts, price, qty FROM trades WHERE ts >= 1700000000000 AND sym = 'AAPL' LIMIT 100")
        .await?;
    df.show().await?;
    Ok(())
}
```

## Testing

```bash
cargo test --manifest-path integrations/datafusion/Cargo.toml
```
