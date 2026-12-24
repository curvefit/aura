# Planner hints: acting as the planner

The writer plans every table it is given: how each column is stored (its kind and decimal scale), which predictor
codes it, which other columns that predictor reads, which context splits its residuals, and the order the columns
are stored in. This page lists what the planner can choose, by the names the plan text uses, and how to state a
choice yourself, so that a person or an agent who knows the data can skip discovery or beat it. The byte-level
definitions are in [SPEC.md](SPEC.md) sections 5.1 (predictors), 5.2 (contexts), 5.4 (how the planner searches)
and 5.5 (plans and stated relations).

A wrong choice only costs size: every predictor and context stores an exact residual, so any valid plan reads
back bit for bit.

## Where the planner looks, and where it can miss

- **A sample, then the blocks.** The plan is made when the first block (`block_size` rows, 65,536 by default;
  for a book, messages) is full, or, when the writer discovers the plan for a table, once it holds 2^23 values
  (8 columns: about a million rows). A sample of at most 4,096 rows in four windows of 1,024 spread over the first
  block screens the candidates. When the writer holds 8 blocks or more, a second stage prices a short list per
  column with the real lane coder on the first block and on the last full block held (the sample's choice, the
  choice on the same windows over that later block, the best keyed candidate, the sample's and the best estimated
  contexts) and keeps the cheapest there, decode work charged, when it is also not larger. So a first block that is
  not like the rest (an opening snapshot of an order book, a session's first minutes) no longer decides alone, and a
  keyed predictor or a context that pays only over a block is taken. Not seen by the second stage: tables of fewer
  than 8 blocks held (small tables, and wide ones, where 2^23 values are about one block: its work would cost more
  write time than allowed), a book's columns (`write_book`), candidates in no short list (for example a context of
  the time column, which is stored first) and rows past the held ones.
- **Fixed costs weigh more on the sample.** A context keeps a frequency table per class, and a keyed predictor
  (`key_step`, `key_state`) needs earlier rows with the same key; both look worse on 4,096 rows than over a block
  of 65,536. The second stage prices them on blocks, but only the short list.
- **Decode work is charged.** Each predictor form and context adds instructions to every read; the planner pays
  for them at 0.02 bits per row per instruction per row (0.005 with `profile="small"`), and a candidate must also
  beat the current choice by 1%. A hand plan may choose to ignore that charge and buy size with read time.
- **The time column is stored first.** No context or predictor of the time column can read another column.

## Predictors (`pred=`)

The plan-text names are `aura_code_name`'s; references go in parentheses, by column name, and must be stored
before the column (on an earlier line of the plan).

| `pred=` | Reads | Residual | Fits |
|---|---|---|---|
| `raw` | | the value | noise, ids without order, sizes that do not move with the row before |
| `step` | | value minus the row before | sorted or slowly moving values: times, trade ids, prices |
| `grid` | | second difference | values on a regular grid: a clock, evenly spaced ids |
| `signed_step(a)` | a 0/1 column | the step, negated when `a` is set | a price whose direction a side flag tells |
| `flip` | | the change of a bool | booleans that rarely change |
| `diff(a)` | a number | value minus `a` (with a decimal shift) | two prices that move together: ask from bid |
| `diff_prev(a)` | a number | value minus `a` of the row before | a column that lags another by a row |
| `clamp_hi(a,b)` / `clamp_lo(a,b)` | two numbers | value minus max / min of the two | a high from open and close, a low |
| `product(a,b)` | two decimals | value minus `a * b` | a notional from price and quantity |
| `delta_diff(a)` | a number | its step minus the step of `a` | a receive time that follows an exchange time |
| `key_step(a)` | a key | value minus the last value of the row's key | interleaved instruments or price levels: each key's own series |
| `key_state(a)` | a key | as `key_step`, with codes for "0", "same as last", "back to the one before" | a quantity per price level; a price per side |
| `float_expr(a[,b])` `form=0..11` | one or two numbers | distance in ULPs from an expression (`form` picks it: `a`, returns, `a+b`, `a-b`, mid, `a*b`, `a/b`, ...) | raw doubles computed from other columns: a mid, a ratio |
| `follow(a)` `form=changes\|gaps\|flags` | a number, or none | where a two-value column differs from "up when `a` rose, down when it fell" | a trade's side against its price; a flag that tracks a move |
| `ladder`, `state(price)` | | | an order book's price and quantity (written by `write_book`, not stated) |

## Contexts (`ctx=mode(column)`)

A context splits the residuals into classes by an earlier column; the coder keeps statistics per class.

| `ctx=` | Classes | Class of a row |
|---|---:|---|
| `zero2(c)` | 2 | `c` changed from the row before, or not |
| `dt6(c)` | 6 | the step of `c` in buckets 0, 1, 2-3, 4-15, 16-127, other: a time gap |
| `dt_flip4(c)` | 4 | `c` changed or not, and the predictor's reference flag flipped or not |
| `sign3(c)` | 3 | `c` below, at or above 0 |
| `price_path5(c)` | 5 | `c` up, flat after up, down, flat after down, no move yet |
| `depth8` | 8 | an order book's level depth (book columns only) |

## Stating a choice

| What | Python | Rust | CLI |
|---|---|---|---|
| a predictor | `relations={"ask": ("diff", "bid")}` | `WriteOptions::predict("ask", "diff", &["bid"])` | `--relation 'ask=diff(bid)'` |
| a decimal scale | `relations={"qty": ("scale", 4)}` | `.scale("qty", 4)` | `--scale qty=4` |
| store as it is | `relations={"x": "plain"}` | `.plain("x")` | `--plain x` |
| the time column | `ts="t"` | `.time_column("t")` | `--ts t` |
| everything, contexts and order included | `plan=text` | `.plan(&text)` | `--plan FILE` |

A stated predictor still gets its form and context from the planner. A context, the stored order and a block
size can only be stated in a plan. `aura.suggest(table)` (CLI `aura suggest`) prints the plan the writer would use
and one line per column with its predictor, context and bytes per row on the planner's sample: edit that text and
pass it back as `plan=`.

## The rules of a plan

- The first line is the file: `block_rows=` (rows per block; messages for a book), `profile=`, `time=`.
- One line per stored column, **in storage order**: a column may refer (`pred=`, `ctx=`, `cond=`) only to columns
  on earlier lines. Reordering lines reorders storage; `pos=` keeps each column's place in your table, so a read
  gives back your column order.
- `kind=` must be one the type allows: `float64` columns are `kind=float64` with `scale=0..18` (exact decimals; a
  value off the grid becomes an exception when `flags=exceptions` is set) or `scale=raw` (IEEE bits); integers,
  dates and times `kind=int64`; text `kind=str`; booleans `kind=bool`. A `decimal(precision,scale,width)` column has
  `scale=` the scale of its type, or less with `flags=exceptions`: then each block stores the places its values need
  (`docs/SPEC.md` 4.7), and `scale=` is what the sample needed.
- The time column takes no exceptions, and nor do a book's price and quantity.
- A plan that breaks a rule is refused with the column and the rule, for example
  `column 't': exceptions are for an int64 column or a float64 at a decimal scale, never for a book, omit or time
  column`.
- A book's plan (from a file written by `write_book`) carries its roles. Its message and level columns take the
  plan's coding; its time, price and quantity keep the book's own predictors, and take a larger scale only when
  every value is exact at it.

## Block size and profile

`block_size` sets the rows per block (messages for a book). Larger blocks compress better up to a point and make
narrow time-range reads read more; they also move the planner's sample and its blocks further into the file. `profile` sets
the encoder's effort. Measured on six public tuning files (the bench set, `t01`, `t02`, `t03`, `t09`, `t13`,
`t21`, written from their tables, 2026-12-01): `small` took 1.4-1.9x the write time of `default` and was 0.1-12%
smaller on four of them and 0.9-1.5% larger on two; `fast` was within 2% of `default`. `small` is not always
smaller: try both.

How the three settings meet:
- **The rate is not a parameter.** The charge of 0.02 bits per row per instruction per row is fixed in the core;
  `profile="small"` is the only switch, and lowers it to 0.005, so the planner takes contexts and references that
  save less per instruction. To buy more size with read time than that, state the choice (`pred=`, `ctx=`, or a
  whole `plan=` text): a stated choice is not charged.
- **Block size moves what a context costs.** A context's frequency tables are paid once per block, so a larger
  `block_size` makes a context with many classes cheaper per row; the planner's second stage prices its short list
  on blocks of the size you set, so set `block_size` first, then compare profiles and contexts at that size.
- **A saved plan carries all three.** Its first line holds `block_rows=` and `profile=`; the column lines hold
  the contexts. Changing one by hand changes only that one.
- **The time column takes no exceptions**: `flags=exceptions` on it is refused, and a float time column is stored
  raw ([SPEC.md](SPEC.md) 1.5). A time off a decimal grid costs size there, never data.

## Worked examples

Two public files of the benchmark set ([bench/datasets.md](../bench/datasets.md)), measured 2026-12-01 on an
x86-64 desktop (AVX2), sizes from `aura.write_bytes`, read cost as the instructions per row of a single-thread
`aura.read` of the whole file. The hand plans come from the procedure below: one edit at a time from
`aura.suggest`, then the edits that helped, together.

**Spot trades (`t01_pub_trades`, one day, 1,947,444 rows).** The automatic plan (4,326,634 bytes) already has
`is_buyer_maker` as `follow(price)` and `quote_qty` as `product(price,qty)`. Two contexts it priced and rejected
on its sample help over the whole file:

```text
price: float64 kind=float64 scale=2 pred=step flags=nullable,exceptions ctx=dt6(time) pos=1
qty: float64 kind=float64 scale=5 pred=raw flags=nullable,exceptions ctx=price_path5(price) pos=2
```

`ctx=dt6(time)` on the price: -28,701 bytes (a price moves more after a longer gap); `ctx=price_path5(price)` on
the quantity: -24,271. Together 4,273,662 bytes (-1.2%), at 150 instead of 124 instructions per row to read.
`profile="small"` gives 4,268,040 (-1.4%) at 128.

**Futures best bid and offer (`t02_pub_quotes`, one day, 2,341,858 rows).** Automatic: 10,220,441 bytes. One
context at a time on the automatic plan:

| Edit | Bytes saved |
|---|---:|
| `update_id ... ctx=dt6(transaction_time)` (the id jumps by more after a longer gap) | 404,312 |
| `best_bid_qty ... ctx=zero2(best_ask_qty)` (one side's size changes when the other's does not) | 226,622 |
| `best_ask_price ... ctx=price_path5(best_ask_qty)` | 46,365 |
| `best_bid_price ... ctx=price_path5(best_bid_qty)` | 45,768 |
| `event_time ... ctx=dt6(transaction_time)` (instead of `zero2`) | 29,788 |

Together: 9,467,586 bytes (-7.4%), at 230 instead of 193 instructions per row to read; `profile="small"` gives
9,567,622 (-6.4%) at 194. The planner charges each context its decode work and prices it on 4,096 rows, where
a context's per-class tables cost more than they do over a block of 65,536: these are the choices it leaves for
a person who prefers size.


## Finding a better plan by hand

1. `text = aura.suggest(table)` and read the per-column lines: the columns with the most bytes per row are where
   a better plan pays.
2. For those columns, one change at a time, write with `plan=` and compare `len(aura.write_bytes(table, plan=...))`
   (or `aura.info(path)["columns"][i]["compressed_bytes"]`): another own-history predictor (`raw`, `step`,
   `grid`); a reference to a column that moves with it (`diff`, `key_state` on a column that names a series or a
   level); each context mode against each earlier column.
3. A reference to a column stored later needs the lines reordered: move the referenced column's line up.
4. Keep the changes that help, combine them, then try `block_size` (65,536 to 262,144 rows) and both profiles.
5. Check the decode cost you bought: `aura bench FILE` against the automatic file.
6. Save the final text; `aura.write(path, other_table, plan=text)` writes other days the same way without
   discovery (a plan made for other data only costs size).
