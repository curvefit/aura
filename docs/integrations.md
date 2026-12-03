# Native Engine Integrations

Aura ships thin, zero-copy-friendly integrations for DuckDB, Polars, and Apache DataFusion, all pushing projection, block-level time ranges, and row filters down into Aura's C core (`dist/aura.c`).

---

## DuckDB C Extension (`integrations/duckdb/`)

Pure C11 loadable extension built against DuckDB's stable C Extension API (`duckdb_extension.h`) and amalgamated `dist/aura.c`. Ready for submission to the DuckDB Community Extensions directory (`integrations/duckdb/description.yml`).

### Table Functions

- **`read_aura(path_or_glob [, start, end, where, verify_crc])`**
  - Expands POSIX/Win32 glob patterns (`*.aura`) in sorted order.
  - **Projection pushdown**: only columns referenced by SQL are decoded.
  - **Time-range pushdown**: `start` and `end` (ISO-8601 strings or integer ticks) skip non-overlapping compressed blocks via the block directory.
  - **Row equality pushdown**: `where='col=val1|val2,col2=val3'` skips blocks without matching rows inside Aura's C core.
  - Streams one compressed block at a time (`nthreads=1`, bounded memory).
- **`read_aura_book(path_or_glob [, depth=10, start, end, as_ticks=false, verify_crc=true])`**
  - Materializes top-`depth` (`1..64`) resting L2 order-book snapshots per message as fixed-size DuckDB `ARRAY` columns (`ts`, `bid_px`, `bid_qty`, `ask_px`, `ask_qty`) with projection and time-range pushdown.

```sql
LOAD aura;

SELECT ts, symbol, price, qty
FROM read_aura('data/2026-*.aura',
               start := '2026-01-07T14:30:00Z',
               end   := '2026-01-07T15:00:00Z',
               where := 'symbol=AAPL|MSFT');

SELECT ts, bid_px[1] AS best_bid, ask_px[1] AS best_ask
FROM read_aura_book('book.aura', depth := 10, start := '2026-01-07T14:30:00Z');
```

See [integrations/duckdb/README.md](../integrations/duckdb/README.md) for CMake build instructions and standalone C/ASan tests.

---

## Polars IO Plugin (`aura.scan_polars` / `aura.read_polars`)

Built on `polars.io.plugins.register_io_source` (`python/aura/polars.py`) so Polars' lazy optimizer pushes operations directly into Aura:

- **Projection pushdown** (`with_columns`): only selected (and filter-referenced) columns are decoded.
- **Row-limit pushdown** (`n_rows`): `.head(N)` stops scanning remaining blocks and files immediately.
- **Zero-column fast path**: `lf.select(pl.len())` answers from file metadata without decoding a single block.
- **Time-range & equality pushdown**: `start`, `end`, and `where` filter blocks inside C core before Arrow zero-copy conversion (`pl.from_arrow`).
- **Order-book depth** (`depth=N`): returns fixed-size Polars `Array(Float64, N)` columns.

```python
import aura
import polars as pl

df = (
    aura.scan_polars("data/2026-*.aura", start="2026-01-07T14:30:00Z", where={"symbol": ["AAPL", "MSFT"]})
        .select(["ts", "price", "qty"])
        .head(10_000)
        .collect()
)

book = aura.scan_polars("book.aura", depth=10).collect()
```

---

## Apache DataFusion `TableProvider` (`integrations/datafusion/`)

Standalone Rust crate (`aura-datafusion`) wrapping `aura::arrow_bridge` (`aura` with `--features arrow`) as a DataFusion 46 `TableProvider` and streaming `ExecutionPlan`:

- **Projection pushdown**, **time-range pushdown** (`>=`, `>`, `<=`, `<`, `BETWEEN` on the file's time column), **equality / `IN` pushdown**, **`LIMIT` early block stopping**, and **top-K order-book snapshots** (`AuraTableProvider::open_book(paths, depth)`).

```rust
use std::sync::Arc;
use aura_datafusion::AuraTableProvider;
use datafusion::prelude::SessionContext;

let ctx = SessionContext::new();
ctx.register_table("trades", Arc::new(AuraTableProvider::open("trades.aura")?))?;
let df = ctx
    .sql("SELECT ts, price FROM trades WHERE ts >= 1700000000000 AND symbol = 'AAPL' LIMIT 100")
    .await?;
```

See [integrations/datafusion/README.md](../integrations/datafusion/README.md) for usage and tests.
