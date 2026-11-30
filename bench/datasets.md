# Benchmark datasets

Public files the project had not been tuned on (the earlier samples came from Tardis.dev, Crypto Lake,
NYSE TAQ and an aperiodic metrics set). Each was downloaded once into its own directory under
`$AURA_BENCH_DATA` (default `./data/<name>/`); `bench/datasets.py` turns the
file into the table every format stores and caches it as `prepared/<name>.arrow`.

Total download: 112,884,376 bytes.

| Name | Source | File | Bytes | SHA-256 |
| :--- | :--- | :--- | ---: | :--- |
| `trades` | Binance public data | `binance-spot-trades-btcusdt-2024-03-01/BTCUSDT-trades-2024-03-01.zip` | 24,646,503 | `afea3b5039c0ab00998c3d5dfaffddece92f49a9b1582f305605a525fd289f5e` |
| `quotes` | Binance public data | `binance-um-bookticker-bchusdt-2024-03-01/BCHUSDT-bookTicker-2024-03-01.zip` | 31,832,757 | `71f47874c6fbd561e3e5a3a06f20c1ee15b7779075bef32af3b052f72a1eb8ac` |
| `l2` | Bybit historical market data | `bybit-linear-ob500-ltcusdt-2025-06-01/2025-06-01_LTCUSDT_ob500.data.zip` | 35,764,200 | `fa2e142d8c0d7deda53349540816e4fca5cf69c881b64968337342c8fa7fe00e` |
| `power` | UCI Machine Learning Repository | `uci-household-power/household_power_consumption.zip` | 20,640,916 | `9f84b46ade8a2d8e1286ec4b2b6c2987a45a755c59f263be3b3b3d10dfbda3ff` |

## Download

```bash
D=${AURA_BENCH_DATA:-./data}
mkdir -p $D/binance-spot-trades-btcusdt-2024-03-01 $D/binance-um-bookticker-bchusdt-2024-03-01 \
         $D/bybit-linear-ob500-ltcusdt-2025-06-01 $D/uci-household-power
(cd $D/binance-spot-trades-btcusdt-2024-03-01 && curl -sSfO https://data.binance.vision/data/spot/daily/trades/BTCUSDT/BTCUSDT-trades-2024-03-01.zip)
(cd $D/binance-um-bookticker-bchusdt-2024-03-01 && curl -sSfO https://data.binance.vision/data/futures/um/daily/bookTicker/BCHUSDT/BCHUSDT-bookTicker-2024-03-01.zip)
(cd $D/bybit-linear-ob500-ltcusdt-2025-06-01 && curl -sSfO https://quote-saver.bycsi.com/orderbook/linear/LTCUSDT/2025-06-01_LTCUSDT_ob500.data.zip)
(cd $D/uci-household-power && curl -sSf -o household_power_consumption.zip "https://archive.ics.uci.edu/static/public/235/individual+household+electric+power+consumption.zip")
sha256sum $D/*/*.zip     # compare with the table above
```

Binance publishes a `.CHECKSUM` file next to each archive (same URL plus `.CHECKSUM`); both matched.

## The tables

**`trades`** - Binance spot BTCUSDT trades of 2024-03-01 (UTC), 1,947,444 rows. The CSV has no header:
`id` (int64), `price`, `qty`, `quote_qty` (float64; `quote_qty` is `price * qty`), `time`
(timestamp[ms, UTC]), `is_buyer_maker`, `is_best_match` (bool; the latter is always true here).

**`quotes`** - Binance USD-M futures BCHUSDT `bookTicker` of 2024-03-01, 2,341,858 rows, one per change of
the best bid or offer: `update_id` (int64), `best_bid_price`, `best_bid_qty`, `best_ask_price`,
`best_ask_qty` (float64), `transaction_time`, `event_time` (timestamp[ms, UTC]).

**`l2`** - Bybit linear-perpetual LTCUSDT order book, 500 levels, 2025-06-01: 756,273 JSON messages (two
snapshots, at the start and the end, and deltas), flattened to 5,853,409 rows of one price-level update each:
`ts`, `cts` (timestamp[ms, UTC]: message time and matching-engine time), `u` (int64 update id), `seq`
(int64 cross sequence), `is_snapshot` (bool), `side` (string `bid`/`ask`), `price`, `qty` (float64; qty 0
removes the level). Within a message the bids come first, in the order the message lists them.

**`power`** - UCI "Individual household electric power consumption", one row per minute from 2006-12-16
to 2010-11-26, 2,075,259 rows: `ts` (timestamp[s], from the `Date` and `Time` text columns),
`Global_active_power`, `Global_reactive_power`, `Voltage`, `Global_intensity`, `Sub_metering_1..3`
(float64; the 25,979 rows recorded as `?` are nulls in every value column). Not market data: it checks
that the rules stay general.

## DBN

DBN (Databento's binary encoding, version 3) has a fixed schema per record type, so only `trades`
(`TradeMsg`) and `quotes` (`Mbp1Msg`) map to it; `bench/dbn.py` documents the field mapping. The DBN
files hold fewer columns than the table (`quote_qty` and `is_best_match` have no `TradeMsg` field), so
for `trades` the harness also writes Aura and Parquet with exactly the DBN columns ("DBN fields" rows).
DBN's `sequence` is 32 bits, so `quotes.update_id` (which spans more than 2^32) is stored modulo 2^32
and the harness reports the DBN files of `quotes` as not exact for that column. The `l2` table is
price-level deltas; DBN has no schema for those without the derived book (MBP-10 carries the top ten
levels after every update), so DBN is not run on it. The test files in the `databento/dbn` repository
hold a handful of records each and are too small to compare sizes on; they were not used.

## Licenses and terms

- Binance public data (`data.binance.vision`): published by Binance for free download; no explicit
  license is attached, use is under the Binance Terms of Use. The files are not redistributed here.
- Bybit historical market data (`quote-saver.bycsi.com`, linked from bybit.com "Historical Market Data"):
  free download, use under the Bybit Terms of Service. Not redistributed here.
- UCI household power: Georges Hebrail and Alice Berard, "Individual Household Electric Power
  Consumption", UCI Machine Learning Repository, 2006, https://doi.org/10.24432/C58K54, licensed
  CC BY 4.0.

## Provider samples of the public set

The files of `bench/sets/public.json` that are not in the four downloads above are one-day provider samples (Tardis.dev, Crypto Lake, NYSE
TAQ). They live in `$AURA_BENCH_DATA` under the paths the set file names (`tardis.dev/`, `cryptolake/`, `nyse/`); the URLs, about 325 MB in all:

```bash
D=${AURA_BENCH_DATA:-./data}; mkdir -p $D/tardis.dev $D/cryptolake $D/nyse
T=https://datasets.tardis.dev/v1/binance-futures; L=https://s3.eu-west-1.amazonaws.com/sample.crypto.lake
N="https://ftp.nyse.com/Historical%20Data%20Samples/TAQ%20NYSE%20BBO"
curl -sSfo $D/tardis.dev/binance-futures_trades_2025-06-01_BTCUSDT.csv.gz $T/trades/2025/06/01/BTCUSDT.csv.gz
curl -sSfo $D/tardis.dev/binance-futures_quotes_2025-06-01_BTCUSDT.csv.gz $T/quotes/2025/06/01/BTCUSDT.csv.gz
curl -sSfo $D/tardis.dev/binance-futures_book_snapshot_25_2025-06-01_BTCUSDT.csv.gz $T/book_snapshot_25/2025/06/01/BTCUSDT.csv.gz
curl -sSfo $D/cryptolake/trades_BINANCE_BTC-USDT_2022-10-01.parquet "$L/trades/exchange=BINANCE/symbol=BTC-USDT/dt=2022-10-01/1.snappy.parquet"
curl -sSfo $D/cryptolake/book_delta_v2_BINANCE_AVAX-USDT_2024-04-01.parquet "$L/book_delta_v2/exchange=BINANCE/symbol=AVAX-USDT/dt=2024-04-01/1.snappy.parquet"
curl -sSfo $D/cryptolake/book_BINANCE_DOGE-USDT_2024-09-24.parquet "$L/book/exchange=BINANCE/symbol=DOGE-USDT/dt=2024-09-24/1.snappy.parquet"
curl -sSfo $D/nyse/EQY_US_TAQ_NYSE_1_TRADES_20260701.gz "$N/EQY_US_TAQ_NYSE_1_TRADES_20260701.gz"
curl -sSfo $D/nyse/EQY_US_TAQ_NYSE_1_BBO_20260701.gz "$N/EQY_US_TAQ_NYSE_1_BBO_20260701.gz"
```

The Crypto Lake level-1 file has a converted name in the bucket (`.../level_1/exchange=BINANCE/symbol=BTC-USDT/dt=2022-10-01/` followed by a generated
file name): list that folder to find it. Files with no download here (Aperiodic metrics) come from the tparquet samples; see
`run-log`-free instructions in tparquet's own benchmark README.
