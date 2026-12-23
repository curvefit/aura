# DuckDB C Extension for Aura

Pure C11 DuckDB extension wrapping `dist/aura.c` via the DuckDB C Extension API (`DUCKDB_EXTENSION_ENTRYPOINT`).

## Functions

### `read_aura(path_or_glob [, start, end, where, verify_crc])`
Scans one or more `.aura` files matching a path or glob pattern (`'data/*.aura'`).

- **Projection pushdown**: Only columns referenced by the SQL query are decoded; Aura skips every other column's entropy stream.
- **Time-range pushdown**: `start` and `end` (ISO-8601 strings or integer ticks) prune blocks via Aura's block directory without decoding out-of-range blocks.
- **Equality pushdown**: `where='symbol=BTCUSDT|ETHUSDT,side=true'` pushes equality filters into Aura's block-skipping row filter.
- **Decimals**: a decimal of up to 38 digits and 38 places is a DuckDB `DECIMAL`, exact. DuckDB has none wider: such a column is a `DOUBLE` holding the nearest double of each value.
- **Values that do not fit**: a value too large for its column's DuckDB type stops the query with an error naming the column.

```sql
SELECT ts, symbol, price, qty
FROM read_aura('trades_*.aura', start='2026-01-07T14:30:00Z', end='2026-01-07T15:00:00Z', where='symbol=BTCUSDT')
LIMIT 20;
```

### `read_aura_book(path_or_glob [, depth=10, start, end, as_ticks=false, verify_crc=false])`
Replays two-sided Aura L2 order-book files and emits top-`depth` (`1..64`) snapshots per message as fixed-size DuckDB `ARRAY` columns (`ts`, `bid_px`, `bid_qty`, `ask_px`, `ask_qty`).

```sql
SELECT ts, bid_px[1] AS best_bid, ask_px[1] AS best_ask, ask_px[1] - bid_px[1] AS spread
FROM read_aura_book('book.aura', depth=10, start='2026-01-07T14:30:00Z')
LIMIT 20;
```

## Building

1. Generate the amalgamated single-file C core:
   ```bash
   python3 tools/amalgamate.py
   ```
2. Build against DuckDB's C Extension API headers (`duckdb_extension.h`):
   ```bash
   cmake -S integrations/duckdb -B build/duckdb -DDUCKDB_CAPI_HEADER_DIR=/path/to/duckdb/capi
   cmake --build build/duckdb --config Release
   ```
3. Run the standalone C harness test (requires no DuckDB installation):
   ```bash
   cc -O2 -std=c11 -Wall -Wextra -Werror -DAURA_DUCKDB_MOCK \
      -Idist -Iintegrations/duckdb/include \
      integrations/duckdb/src/aura_duckdb.c integrations/duckdb/tests/test_duckdb_ext.c dist/aura.c \
      -o build/test_duckdb_ext -lpthread -lm
   ./build/test_duckdb_ext
   ```
