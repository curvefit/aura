# Replay arrays: the in-memory form of an order book

An Aura file stores an order book small (SPEC section 7). For replay the core decodes it into **replay arrays**:
a plain, fixed-width form that exists only in memory, the way Parquet decodes into Arrow. Nothing here is part of
the file format; the same file gives the same arrays with every instruction set.

## What the arrays hold

A read (`aura_file_read_replay`, Python `aura.read(path, replay=True)`) covers whole blocks. Per block
(`AuraReplayBlock`):

| Field | Length | Type | Meaning |
|---|---|---|---|
| `index` | rows | `uint16` or `uint32` (`index_width`) | the price level number of the row's level |
| `size` | rows | `uint32` or `int64` (`size_width`) | the level's size after the row (exact; above 0 rests) |
| `price` | levels | `int64` | the price of every index, in the stored ticks of the price column |
| `start` | levels | as `size` | the book at the block's start, size by index (0: not resting) |
| `clear_group`, `clear_index` | clears | `uint32` | snapshot clears: after the rows of group `clear_group` (counted from the block's first group), the size of `clear_index` becomes 0 |
| `bid_levels`, `levels` | | | index `< bid_levels` is a bid, `bid_levels <= index < levels` an ask |
| `row0`, `rows`, `group0`, `groups` | | | the block's rows and groups in the read |

For the whole read: `group_rows` (the rows of every group, a group being one message: a run of rows with one
timestamp and the same message columns) and, when the call's flags hold `AURA_REPLAY_GROUP_COLUMNS` (Python
always asks for them), the message columns as they decode (`aura_file_read_blocks` with `out_is_f64 = 0`: stored
integers, ticks of a decimal column). Without the flag they are not decoded at all.

**Numbering.** The index is the file's own price level number of the block (SPEC 7.4), with the bid side
mirrored: on both sides the best level is the lowest resting index, so "better" points the same way and one loop
serves both sides. A level is a price the block uses; an index between two resting levels is empty only when
that price is in the block's table but has no size right now. A consumer needs the `price` table to turn an
index into a price (one load); the arrays never hold a price per row.

**Widths**, chosen per block from the block's own values and stated in its header: 16-bit indexes when the
block has at most 65,536 levels (else 32), 32-bit sizes when every size and starting size of the block lies in
`0 .. 2^32 - 1` (else `int64`). Sizes stay exact in both forms. The per-block choice is why a block, not the
read, is the unit: each block starts from its own book and numbering.

**Snapshots.** A snapshot message clears every resting level it does not list (SPEC 7.7). The arrays carry the
result as a list of clears per block, so a consumer never needs the snapshot rule: apply the group's rows, then
its clears.

**Gaps (Format 1.1).** In a book with a gap column (SPEC 7.10) the first message after a gap in the recording clears
the book like an empty snapshot (its clears are in the list), and the book stays unknown until the next snapshot
message. The message columns carry a hidden flag per group, `_book_unknown`; Python gives it as
`read(path, replay=True)["unknown"]` (one value per group, `None` for a book without gaps). A consumer that keeps a
book should not trust its tops while that flag is set; the depth view gives no levels for those messages.

## Replaying them

```
book[i] = start[i]                       for every index
for each group g of the block:
    for each row r of g: book[index[r]] = size[r]
    for each clear of g: book[clear_index] = 0
best bid = lowest i < bid_levels with book[i] > 0,  price = price[i]
best ask = lowest i >= bid_levels with book[i] > 0, price = price[i]
```

The core's own apply (`rarr_rows` in `csrc/core/book_replay.c`, used by the depth-1 view and by the stepping
calls below) keeps both bests as indexes and gives them, with their sizes, after every row. In the AVX2 pass it
takes 8 rows per step with both sides in one register of 16-bit lanes: a row that rests below its side's best
lowers it through a running minimum, the size at the best after each row is a running maximum of positions, and
the only branch is a row that empties a best. That rare step is a function of its own, out of the loop: it walks
upward (8 sizes per load), also applies the next rows of the step that each empty the new best, and the step
restarts after them; the loop itself keeps everything in registers. Fewer than 8 rows, the
scalar pass (`AURA_ISA=scalar`) and blocks with 32-bit indexes or 64-bit sizes go one row at a time: one store,
the row's side from its index, one rare branch for a row that beats or empties its side's best.

## Stepping calls (C)

```c
AuraReplay *r;     aura_file_read_replay(f, 0, aura_file_num_blocks(f), 0, 1, 0, &r); /* flags: 0 or AURA_REPLAY_GROUP_COLUMNS */
AuraReplayBook *b; aura_replay_book_open(r, &b);            /* before row 0 of block 0 */
aura_replay_book_rows(b, n, bid_i, ask_i, bid_q, ask_q);    /* n rows; best after every row (or NULLs) */
aura_replay_book_groups(b, n);                              /* n whole groups */
AuraBest best; aura_replay_book_best(b, &best);             /* best bid and ask: index, price, size */
aura_replay_book_top(b, 10, bp, bq, ap, aq);                /* top 10 of each side */
aura_replay_book_close(b); aura_replay_free(r);
```

A step stops at the end of a block; the next step loads the next block's starting book. Index outputs equal
`bid_levels` (no bid) or `levels` (no ask) on an empty side, with size 0.

## One row at a time (C, inline)

A caller who acts between two updates (a backtest's strategy, a matching check) steps the arrays in its own loop
with the inline step of `aura.h`. The state is a small struct the caller keeps as a local variable: the block's
book (a sizes array it provides, `levels + 1` entries), both best indexes with their sizes, and the side boundary.

```c
uint32_t *book = malloc(4 * (max_levels + 1));             /* max_levels: the largest o->levels of the read */
const AuraReplayBlock *o = aura_replay_block(r, b);         /* a block with size_width 32 */
const uint16_t *ix = o->index; const uint32_t *sz = o->size;  /* index_width 16 */
AuraStep s = aura_step_start(o, book);                      /* the block's starting book, both bests */
for (int64_t i = 0; i < o->rows; i++) {
    aura_step(&s, ix[i], sz[i]);
    /* here: s.bid, s.ask (indexes), s.bid_size, s.ask_size; o->price[s.bid] when s.bid < s.levels */
}
```

Per row `aura_step` is one store into the book, the row's side from its index, the sizes at the bests by two
selects, and one branch that is almost never taken: a row that rests below its side's best, or empties it (then
the next resting level is found by a walk of 8 levels per step, out of the loop). `aura_step_levels` keeps the two
indexes only; the sizes are then `s.book[s.bid]` and `s.book[s.ask]`. An empty side has index `levels` on both
sides, and `book[levels]` stays 0, so both reads work for an empty side too. `AuraStep64` with `aura_step64` and
`aura_step64_levels` serve blocks with `size_width` 64.

Between blocks, `aura_step_start` loads the next block's starting book. In a block with snapshot clears, apply the
rows of each group, then its clears: `s = aura_step_clear(s, o->clear_index + k0, k1 - k0)` for the entries
`k0 .. k1` whose `clear_group` is that group. Both are inline and take and return the state by value, so nothing
the loop uses has to leave registers (a library call that returned the state through memory made one compiler keep
it in memory and branch on the sizes). The header compiles as C11 and as C++17.

**Rust.** `File::replay(threads)` gives the arrays block by block as slices (`ReplayBlock`: `Indexes`, `Sizes`,
the price table, the clears), and `Step` / `Step64` are the same step for the caller's loop (`Step::start`,
`step`, `clear`), with the same numbering (an empty side is `levels`).

**What the library guarantees about the arrays.** The step itself checks nothing. `aura_file_read_replay` hands
out arrays only for a file whose every block passed the reader's checks: every index is below its block's
`levels` (checked once per block before the arrays are written), every `clear_index` is below `levels`, every
`clear_group` is below the block's `groups` and the list is in group order, `start` has `levels` entries and
`size` and `index` have `rows`. A damaged or hostile file is refused with an error before any array is handed out.
A caller who builds or changes arrays itself takes over that check.

## Several values per level

A book can hold more than one number per price level: the quantity and, say, an order count or a second quantity.
The replay arrays carry up to 8 such *values* per level, and both applies give every value at the best bid and
the best ask after every update row. Value 0 is the quantity: a level rests while its value 0 is above 0. The
other values are carried and never interpreted (one may be 0 while its level rests, or change while the quantity
does not). A book with one value per level has exactly the arrays and the code described above; nothing below
applies to it.

**Which columns are values.** A value needs a starting value for every level at a block's start, so the arrays
carry the level columns the file stores per level (the `STATE` columns of `docs/SPEC.md` 7.1; the quantity is
always one), in column order. Any other column of a level (one the writer stored per update row, a nullable or
text column) is not carried, and the read says so per column: `aura_replay_column_state` (C), `not_carried`
(Python, Rust). The table read returns those columns as always. `aura.write_book` lets the planner choose how
each further level column is stored; a schema that states the value columns stores them per level
(`Schema::book_with_values` in Rust, `AURA_OP_STATE` on the price column through the C API). The fold of a wide
snapshot table takes one price and one quantity per level; further columns per level stay columns of the message.

**Layout.** With two or more values, each value `j` of a block is one piece of memory: the block's starting book
(`levels` entries by index), one 0, then the value after every row (`rows` entries, 64-byte aligned).
`value[j]` points at the rows, so `value[j][-1]` is the 0 and `value[j][k - levels - 1]` is the starting value of
index `k` (`value_start[j]` points at the first of them). Each value has its own width per block: `uint32_t` when
every one of its row and starting values fits, else `int64_t` (`value_width[j]`). `size` and `start` are value 0.

A **source** is an entry number of that piece, the same for every value: a row number (`0 .. rows - 1`),
`k - levels - 1` for the starting value of index `k`, or -1 for nothing (an empty side, a cleared level). The
book is one 32-bit source per index, whatever the number of values and their widths, so it is as large as the
book of 32-bit sizes of a one-value block. Applying a row is one store (`src[index] = row`); nothing is copied per
value. Value `j` of a level is `value[j][src[index]]`: one load.

```python
# the best bid's and best ask's values after every row, in plain Python (a clear sets src[index] = -1)
src = [k - levels - 1 for k in range(levels)]
at = lambda j, s: 0 if s == -1 else (value[j][s] if s >= 0 else value_start[j][s + levels + 1])
for row in range(rows):
    src[index[row]] = row
    bid = next((k for k in range(0, bid_levels) if at(0, src[k]) > 0), None)       # lowest resting index
    ask = next((k for k in range(bid_levels, levels) if at(0, src[k]) > 0), None)
    bid_values = [at(j, src[bid]) for j in range(V)] if bid is not None else [0] * V
```

**Choosing values.** `aura_file_read_replay` takes every value by default. `AURA_REPLAY_SKIP_VALUE(c)` in its
flags leaves out the c-th value (c = 1 .. 7), `AURA_REPLAY_FIRST_VALUE` all but the quantity: the read then
decodes and returns exactly the arrays of a book with one value (the same bytes, the one-value code).
`aura_replay_values` and `aura_replay_value_column` say which file column each value is.

**Batched (C).** `aura_replay_book_rows_src` is `aura_replay_book_rows` with two more outputs per row: the source
of the best bid and of the best ask. It costs the same for any number of values; the caller reads the values it
wants as `value[j][bid_src[i]]`. `aura_replay_book_rows_values` also writes the values themselves: per value one
array for the best bid and one for the best ask, each in the value's width, a NULL pair for a value the caller
does not want. A 32-bit value is written by the apply itself, 8 rows per step: after a row, a best's value is
either the row's own (the best was set in this step: the step's 8 values permuted by position) or the value at the
source the step started with (one load), so no value is kept in a register across steps and none is gathered
row by row. `aura_replay_values_at(o, j, bid_src, n, out)` reads one value at n sources (what the call does for
a 64-bit value).
`aura_replay_book_best_values` gives every value at both bests at the current position;
`aura_replay_book_rows`, `aura_replay_book_groups`, `aura_replay_book_best` and `aura_replay_book_top` work on
such a read too (sizes are value 0).

**One row at a time (C, inline).** `AuraStepV` is the state for a block with several values: the book of sources
the caller provides (`levels + 1` entries), both best indexes and their sources.

```c
int32_t *src = malloc(4 * (max_levels + 1));
const AuraReplayBlock *o = aura_replay_block(r, b);            /* o->values == 3, all widths 32, index_width 16 */
const uint16_t *ix = o->index;
const uint32_t *qty = o->value[0], *orders = o->value[1], *qty2 = o->value[2];
AuraStepV s = aura_stepv_start(o, src);
for (int64_t i = 0; i < o->rows; i++) {
    aura_stepv(&s, ix[i], qty[i] != 0, i);                     /* the row's index, whether it rests, its number */
    /* here: s.bid, s.ask; qty[s.bid_src], orders[s.bid_src], qty2[s.bid_src]; the same with s.ask_src */
}
```

The step is the one-value step with the store of the row's number in place of its size and the two sources carried
in place of the two sizes: one store, the side, two selects and the same rare branch, for any number of values.
Each value the caller reads is one load through `s.bid_src` or `s.ask_src` (0 on an empty side: source -1). The
rare walk to the next resting level reads `value[0]` through each level's source (two loads per level where the
one-value walk has one). `aura_stepv_clear` applies a group's clears. `aura_step` and `aura_step_levels` also run
on such a block when the caller wants the quantity alone (`size`, `start`).

**Python.** `aura.read(path, replay=True)` returns `value_columns` (the value column names in order) and
`not_carried`, and per block `values[name]` (the rows) and `value_start[name]` (the starting book).
`np.concatenate([values[name], value_start[name], [0]])[source]` is the value at a source, with Python's negative
indexes doing the rest. **Rust.** `ReplayBlock::value[j]` is a `Value` (the piece and `at(source)`), `StepV` the
step, `Replay::value_names()` and `not_carried()` the columns, `File::replay_first_value` the read of the quantity
alone.

**Limits.** A read with several values refuses a block of 2^30 rows or more (`AURA_ERR_ARGS`; a source is 32
bits). The file format is the same: a value is a column the file already stores per level.

**Measured.** `bench/book_values.py BOOK.aura OUT.aura --values N` writes an update book again with N - 1
generated value columns beside its quantity (an order count that changes while the quantity does not, a second
quantity that is 0 on some resting levels; every row's index and quantity as in the book), and
`bench/book_step.c` measures the forms on it, each checked on every row against a plain scan that keeps one book
per value. The update book of the table further down (3,943,331 updates, at most 3,497 levels in a block), commit
0f5e4f8, gcc 16.2, one core of an AMD Ryzen 7 5800X, 9 rounds, the machine shared with other jobs at load average
29 to 31 (so cycles are high and move by a cycle or more between runs; instructions and branch misses do not).
Per update row: cycles median / smallest, instructions, branch misses.

| Values per level | 1 | 2 | 3 |
|---|---|---|---|
| Bytes per update row in the arrays | 6 | 10 | 14 |
| The caller's book, bytes | 13,988 (a size per level) | 13,992 (a source per level) | 13,992 |
| Decode into the arrays, every value | 48.1 / 42.7, 92.2, 0.115 | 77.7 / 74.3, 133.1, 0.173 | 107.5 / 99.1, 175.9, 0.181 |
| Decode, `AURA_REPLAY_FIRST_VALUE` | the same read | 64.9 / 56.7, 115.2, 0.173 | 79.2 / 72.6, 140.0, 0.180 |
| One by one, levels only (`aura_step_levels`; `aura_stepv`) | 5.3 / 4.6, 17.3, 0.021 | 4.4 / 3.9, 16.3, 0.021 | 4.6 / 4.5, 16.3, 0.021 |
| One by one, every value at both bests read and used (`aura_step`; `aura_stepv` + 2 loads per value) | 6.9 / 5.9, 24.4, 0.022 | 9.2 / 7.5, 30.3, 0.022 | 11.3 / 10.9, 36.3, 0.022 |
| Batched, 4,096 rows per call: levels, sizes (`aura_replay_book_rows`) and sources (`aura_replay_book_rows_src`) | 6.1 / 5.1, 12.7, 0.019 | 7.5 / 6.3, 15.0, 0.020 | 7.4 / 6.4, 15.0, 0.020 |
| Batched: levels, sources and every value as arrays (`aura_replay_book_rows_values`) | | 9.3 / 8.2, 18.7, 0.020 | 11.4 / 8.2, 21.0, 0.021 |
| Batched with sources, then `aura_replay_values_at` for every further value | | 14.9 / 13.7, 29.5, 0.021 | 19.9 / 18.1, 41.6, 0.022 |

What the numbers say. The apply itself does not depend on the number of values: one store per row, and the
batched call with sources costs 2.3 instructions more than the one-value call for any number of values. A value
costs where it is read: 6 instructions per further value in the one-by-one loop (two loads and their use, plus
what the compiler spills once the loop holds more pointers than it has registers for), 3.0 to 3.7 instructions
per further value and row in `aura_replay_book_rows_values`, 13 to 15 in a second pass with
`aura_replay_values_at`. The one-by-one loop with three values runs at about four instructions per cycle, so its
36 instructions are 8 to 9 cycles at best here and 11 in the busy run of the table (eight more runs of the same
program, 3 to 9 rounds each at load 23 to 39: median 8.7 to 11.5, smallest 7.5 to 9.1; the one-value step ran
at 6.0 to 7.2 in those runs, so three values cost 1.4 to 1.8 times one, as the instructions do: 1.49). The loads are not what
bounds it: a variant that reads all six values from the first value's array, which the loop has in the cache
(32 instructions), was 0.6 to 1.3 cycles faster in the same runs.
A caller that needs the values only at some rows (when a best changes, or once per message) should take
the sources and read there: that form is 7.4 cycles for any number of values. In decode, a further value is its
lane (23 to 25 instructions per row, which a read of the first value alone also pays, because the per-level
columns of a file are coded against one book and are decoded together) plus 18 for its pass and its array.
A block with a 64-bit value among 32-bit ones takes the same paths with that value read at the sources
(`aura_replay_book_rows_values` on the same book with one generated 64-bit value: 18.0 cycles, 30.7
instructions).

## Calls for backtest logic

A strategy rarely wants the book after every update row. It wants it once per message, when the top of the book
changed, or at times of its own. A loop that steps every row and decides in the caller where to act pays for
that decision on every row (a branch per message or per change, which mispredicts often). Three calls of the core
give these answers in batches, so the decision is made without a branch per row:

| Call | Answers | Use it for |
|---|---|---|
| `aura_replay_book_messages` | the top after each message | a strategy that acts once per message |
| `aura_replay_book_changes` | the rows after which the top changed, with the new top | a strategy that acts on a change of the top |
| `aura_replay_book_at` | the top as of each of a sorted list of times | sampling the book on a clock of your own |

All three work on the same `AuraReplayBook` as the stepping calls above, so calls of any kind can be mixed in one
pass. They write into arrays the caller owns and allocate nothing per call. A top is the index of the best bid and
of the best ask (`bid_levels` and `levels` for an empty side) and the size at each (0 for an empty side). For a
read with several values the call also gives the source of each best (value `j` there is `value[j][source]`).

```c
typedef struct {
    uint32_t *bid_index, *ask_index; /* required */
    void     *bid_size, *ask_size;   /* required: the block's size width; int64_t in aura_replay_book_at */
    int32_t  *bid_src, *ask_src;     /* both or neither, and only for a read with several values */
} AuraTops;
```

An index belongs to a block, so a call stays inside one block and returns at its end; the next call goes on in
the next block. The answers are exact: scalar and AVX2 give the same answers, and the tests check every call
against a naive book on the generated books of the reference sweep and on hand-written books (call sizes 1, 7,
8, 9, 64 and 4,096; calls mixed on one book; asks before, on, between and after message times).

The examples share this setup and one small function for the size width:

```c
static int64_t sz(const AuraReplayBlock *o, const int64_t *q, int64_t i) {   /* entry i in the block's width */
    return o->size_width == 32 ? ((const uint32_t *)q)[i] : q[i];
}
/* ... */
AuraReplay *r;     aura_file_read_replay(f, 0, aura_file_num_blocks(f), 0, 1, AURA_REPLAY_GROUP_COLUMNS, &r);
const int64_t *t = aura_replay_group_column(r, time_column, NULL);  /* one time per message of the read */
AuraReplayBook *b; aura_replay_book_open(r, &b);
uint32_t bi[4096], ai[4096]; int64_t bq[4096], aq[4096];            /* room for either size width */
```

**How the costs below were measured.** `bench/book_step.c` times each call alone (the answers are written, and
the last one of each call is read): user-space cycles, instructions and branch misses per update row from
`perf_event_open`, one pinned core, 9 rounds, median. `bench/replay_scenarios.c` times the scenarios with the toy
strategy on top (`strat` in that file), the library call next to the caller-side loops it replaces, in the same
run (5 rounds, median). Data: two public update books of `bench/sets/public.json`,
`book_delta_v2_BINANCE_AVAX-USDT_2024-04-01` (t12: 3,943,331 update rows in 664,700 messages) and
`2025-06-01_LTCUSDT_ob500` (t03: 5,853,409 rows in 756,273 messages, with snapshot messages). Commit af4d5ec, gcc
16.2, AMD Ryzen 7 5800X. The machine was shared with other jobs at load average 8 to 17 during these runs, so
cycles move by up to 3.4 between passes; instructions and branch misses do not. Each cycle figure is the
median of a pass; two figures are the two passes. Commands: `python bench/book_step.py --scratch DIR BOOK.aura
--rounds 9`, `python bench/replay_scenarios.py --scratch DIR BOOK.aura --dbn RECORDS.dbn --rounds 5 --only
s3c,s3d,s3f`. The DBN records are the same book with the end-of-message flag set (`bench/bookfeed.py`). In
`bench/book_step.c` the clock of `aura_replay_book_at` is the message number.

The call alone, per update row: cycles (the medians of three passes of 7 rounds each, then the lowest round of
all three), instructions, branch misses. Main (0fa9639) and the change that made the calls faster ran in turn on
one core (`taskset -c 1 book_step BOOK.aura --rounds 7`, the program and the core built as `bench/book_step.py`
builds them) at load average 17 to 20; in the first pass on t12 every line of the new build ran 14 to 47% slower
than in its other two passes (the batched call 5.3 against 4.7 and 4.6), so that figure is a disturbed one.

| Call, 4,096 per call | t12 main | t12 now | t03 main | t03 now |
|---|---|---|---|---|
| `aura_replay_book_rows`, for scale | 4.6, 4.5, 5.0 (4.35); 12.70; 0.019 | 5.3, 4.7, 4.6 (4.41); 12.70; 0.019 | 4.5, 4.2, 4.4 (4.07); 12.14; 0.014 | 4.2, 4.2, 4.3 (4.08); 12.14; 0.014 |
| `aura_replay_book_messages` | 6.1, 5.8, 6.3 (5.65); 16.39; 0.023 | 6.3, 5.9, 6.0 (5.77); 15.85; 0.023 | 5.3, 5.3, 5.5 (5.06); 15.04; 0.018 | 5.4, 5.7, 5.4 (5.24); 14.64; 0.018 |
| `aura_replay_book_changes` | 8.2, 7.6, 7.9 (7.04); 18.81; 0.022 | 6.7, 6.6, 6.6 (6.36); 17.21; 0.022 | 6.9, 6.9, 7.2 (6.64); 18.25; 0.017 | 6.0, 6.2, 6.1 (5.75); 16.65; 0.017 |
| `aura_replay_book_changes`, levels only | 6.8, 6.6, 7.0 (6.41); 17.80; 0.022 | 7.8, 6.3, 6.0 (5.77); 16.46; 0.022 | 6.4, 6.2, 6.7 (6.14); 17.25; 0.017 | 5.9, 6.5, 5.7 (5.52); 15.90; 0.017 |
| `aura_replay_book_changes` with the message of each row | 10.1, 9.8, 10.3 (9.19); 23.50; 0.025 | 9.5, 7.5, 7.4 (7.18); 20.30 (*); 0.023 | 9.1, 9.0, 9.9 (8.73); 22.47; 0.019 | 6.9, 7.2, 7.0 (6.63); 19.43 (*); 0.018 |
| `aura_replay_book_at`, an ask every 8 messages | 6.9, 6.3, 6.8 (6.17); 17.77; 0.025 | 8.9, 6.6, 6.7 (6.40); 17.25; 0.025 | 5.9, 5.9, 5.8 (5.47); 16.08; 0.020 | 5.8, 6.8, 6.0 (5.65); 15.70; 0.020 |
| `aura_replay_book_at`, an ask every message | 8.8, 8.7, 10.6 (8.22); 24.47; 0.024 | 10.5, 7.8, 8.3 (7.68); 20.05; 0.029 | 7.6, 7.3, 7.6 (7.09); 21.24; 0.019 | 7.0, 7.2, 6.9 (6.63); 17.99; 0.023 |

(*) The cycles of this line are of a build whose marks loop ran one instruction a message fewer (20.13 and 19.30
instructions per row); the instructions are those of the code as it stands.

Measured again on the merged code (the review of this change, 2026-12-01: 15 passes of 7 rounds per build and
file, main 10c9a50 and the change in turn on CPU 1, t12 at load 9.3 to 12.3, t03 at 8.2 to 9.6; median of the
pass medians, then the lowest round; instructions per update row):

| Call, 4,096 per call | t12 main | t12 now | t03 main | t03 now |
|---|---|---|---|---|
| `aura_replay_book_messages` | 6.05, 5.54; 16.39 | 6.15, 5.73; 15.85 | 5.33, 5.01; 15.04 | 5.46, 5.18; 14.64 |
| `aura_replay_book_changes` | 7.68, 6.94; 18.81 | 6.78, 6.06; 17.21 | 7.01, 6.51; 18.25 | 6.09, 5.55; 16.65 |
| `aura_replay_book_changes`, levels only | 7.01, 6.26; 17.80 | 6.49, 5.68; 16.46 | 6.52, 5.99; 17.25 | 5.92, 5.39; 15.90 |
| `aura_replay_book_changes` with the message of each row | 10.25, 9.08; 23.50 | 7.70, 6.99; 20.30 | 9.28, 8.66; 22.47 | 6.83, 6.31; 19.43 |
| `aura_replay_book_at`, an ask every 8 messages | 6.79, 6.09; 17.77 | 6.87, 6.27; 17.25 | 5.83, 5.44; 16.08 | 6.02, 5.60; 15.71 |
| `aura_replay_book_at`, an ask every message | 8.96, 8.17; 24.47 | 8.20, 7.45; 20.05 | 7.48, 7.07; 21.24 | 7.16, 6.56; 17.99 |

These agree with the table above: with the message of each row is under 8 on both files; at, an ask every
message, is under 8 on t03 and not reliably under 8 on t12 (5 of 15 pass medians under 8, median 8.20).
`aura_replay_book_messages` and at with an ask every 8 messages run 2 to 3% more cycles than before in both
sets and on both files although they run 3% fewer instructions (a longer dependency chain in the AVX2 pass that
finds 8 message ends at once is the likely cause; not examined). Asks every 1 ms were not worked on.

The inline step (`aura_step` and 4 bests read) ran 24.37 instructions per row on t12 and 24.24 on t03 in both
builds, `aura_replay_book_groups` 13.34 and 12.13. The machine sets the cycle figures (the sections below quote
earlier runs at another load); the instruction counts are the stable comparison.

### Once per message: `aura_replay_book_messages`

`aura_replay_book_messages(b, n, &out, row_end)` applies the next `n` messages of the block (to its end at most)
and writes the top after each message's last row and its clears. Entry `i` is message `g + i` of the block, `g`
being the book's message before the call, so the message's time is entry `group0 + g + i` of a message column. A
message without rows is an entry of its own. `row_end` (or NULL) gets the block's rows applied after each message.

```c
const AuraTops out = {bi, ai, bq, aq, NULL, NULL};
for (int64_t k = 0; k < aura_replay_num_blocks(r); k++) {
    const AuraReplayBlock *o = aura_replay_block(r, k);
    for (int64_t g = 0, n; g < o->groups; g += n) {
        if ((n = aura_replay_book_messages(b, o->groups - g < 4096 ? o->groups - g : 4096, &out, NULL)) <= 0) break;
        for (int64_t i = 0; i < n; i++)       /* bi[i] == o->bid_levels: no bid; ai[i] == o->levels: no ask */
            on_message(t[o->group0 + g + i], o->price, bi[i], sz(o, bq, i), ai[i], sz(o, aq, i));
    }
}
```

Python: `book = aura.ReplayBook(aura.read(path, replay=True))`, then `book.messages(4096)` gives a dict of arrays
(`bid_index`, `ask_index`, `bid_size`, `ask_size`, `row_end`) with `block` and `done`. Rust: `let mut book =
replay.book()?; let mut tops = Tops::new(); book.messages(4096, &mut tops)?;`, then `tops.bid_index()`,
`tops.bid_size()` and the others.

**Cost.** The call alone: 5.8 to 6.3 cycles per update row on t12 (15.85 instructions, 0.023 branch misses) and
5.4 to 5.7 on t03 (14.64), in the table above. The run of messages a step takes (their end rows from the group
counts) is found 8 messages a step with AVX2 (a running sum in one register and a mask for the first end past the
scratch), 0.5 fewer instructions per row on t12 than one message at a time. With the toy strategy once per message
(scenario 3c, measured before that step, commit af4d5ec), cycles in pass 1, pass 2 and instructions per update
row:

| 3c, strategy once per message | t12 | t03 |
|---|---|---|
| inline `aura_step` loop, strategy at each message's end (before) | 12.1, 13.0; 31.70 | 10.5, 12.2; 28.68 |
| `aura_replay_book_messages`, then the strategy over the answers | 8.4, 8.5; 24.83 | 8.4, 8.4; 21.50 |
| DBN records, optimised loop, strategy at each message's end | 26.0, 25.8; 56.57 | 22.4, 26.4; 54.95 |

Branch misses per row on t12: 0.209 in the loop before (1.2 per message), 0.036 with the call.

**When it does not pay off.** The call applies every row and then gathers one top per message, so it never costs
less than `aura_replay_book_rows`; it gains only in the caller's loop. A strategy that must see the book between
the rows of a message needs `aura_replay_book_rows` or the inline step.

### When the top changed: `aura_replay_book_changes`

`aura_replay_book_changes(b, n, levels_only, &out, row, group, &changes)` applies up to `n` rows of the block and
writes, packed, the rows after which the top differs from the top before the row: the row's number in the block
into `row`, the new top into `out`, and (if `group` is not NULL) the block's message of each row, so its time
needs no walk over the group counts. The top differs when a best index or the size at a best differs; for a read
with several values, when a best index or the source at a best differs (a superset: a value may be the same as
before, and no change is missed). With `levels_only` only the best indexes count. The top after a message's last
row is the top after its clears. `*changes` gets the rows written; the return is the rows applied.

```c
uint32_t row[4096], msg[4096];
const AuraTops out = {bi, ai, bq, aq, NULL, NULL};
for (int64_t k = 0; k < aura_replay_num_blocks(r); k++) {
    const AuraReplayBlock *o = aura_replay_block(r, k);
    for (int64_t done = 0, n, c; done < o->rows; done += n) {
        if ((n = aura_replay_book_changes(b, 4096, 0, &out, row, msg, &c)) <= 0) break;
        for (int64_t i = 0; i < c; i++)       /* row[i]: the row in the block, msg[i]: its message */
            on_change(t[o->group0 + msg[i]], o->price, bi[i], sz(o, bq, i), ai[i], sz(o, aq, i));
    }
}
```

Python: `book.changes(4096, levels_only=False)` adds `row` and `group` to the arrays. Rust:
`book.changes(4096, false, &mut tops)?` with `tops.row()` and `tops.group()`.

**Cost.** The call alone (the table above): 6.6 to 6.7 cycles per update row on t12 (17.21 instructions) and 6.0 to
6.2 on t03 (16.65); levels only 6.0 to 6.3 on t12 (16.46, one disturbed pass 7.8); with the message of each row
7.4 to 7.5 on t12 (20.30, one disturbed pass 9.5) and 6.9 to 7.2 on t03 (19.43). On t12 the top changed after
563,875 of 3,943,331 rows (14.3%), on t03 after 457,010 of 5,853,409 (7.8%). With the toy strategy on each change
(scenario 3d, the call with the message of each row, measured before the faster pack, commit af4d5ec):

| 3d, strategy when the top changed | t12 | t03 |
|---|---|---|
| inline `aura_step` loop, compare the four outputs (before) | 18.2, 19.0; 40.30 | 15.4, 16.3; 36.14 |
| `aura_replay_book_rows`, then a neighbour compare over its arrays (before) | 27.1, 27.1; 49.78 | 23.2, 24.1; 45.62 |
| `aura_replay_book_changes`, then the strategy over the listed rows | 13.2, 13.4; 31.53 | 12.1, 13.3; 26.86 |
| DBN records, optimised loop, compare | 26.8, 28.3; 68.70 | 25.3, 26.5; 66.11 |

Branch misses per row on t12: 0.353 in the step loop, 0.044 with the call.

**Where the cycles go.** The call is the batched apply into a scratch of the book (the cost of
`aura_replay_book_rows`) plus a pack of 8 rows per step: compare each row's top with the row before, take a
permutation from a 256-entry table, and store each output once. The step finds every array of the scratch at a
fixed offset from one base and gets its outputs as arguments, so all addresses stay in registers; it loads each
array of tops once (the compare with the row before is a load at an offset) and makes the row numbers by adding
the step's first row to the permutation, without a permute. The message of each row comes from a byte per row
that is 1 where a message starts (one store per message): the step turns its 8 bytes into a mask (`pext`), takes
the count up to each row from a second 256-entry table, adds the count so far and permutes it like the other
outputs. Per update row on t12, from counters read around each stage of the call: the apply 12.93 instructions,
the pack 4.27 (3.52 levels only, 5.90 with the message of each row), the marks 1.50; on t03 the apply 12.37 and the pack 4.27.
`python bench/mca.py --only top_pack_avx2` (llvm-mca 23, `-mcpu=znver3`) puts the step with 4 compared arrays at
27 to 33 instructions per 8 rows (46 to 50 before) with 4 to 5 permutes, which bound it (one a cycle). Messages
without rows share a mark, so the count falls short after them: the call checks the count at the step's end
against the walk over the group counts and, when they differ, takes each listed row's message from a fill of the
step's rows (16 entries from each message's first row and 16 up to its end, chosen without a branch), which is
also the path of `AURA_ISA=scalar` and of 64-bit sizes. Before (main 0fa9639): the pointers reloaded every step
(12 of 46 instructions), the row numbers permuted, and the message of each row a second pass of marks and a
running sum, 4.22 instructions per row; 23.50 per row in all on t12 against 20.30 now. A fill per message with a
branch on the message's length instead of the select gave 0.044 branch misses per row on t12 (8% of its messages
are longer than 16 rows).

**When it does not pay off.** The pack has no branch per row, so it costs the same whatever share of rows
changes the top. When most rows change it, the caller loops over nearly every row anyway, and a loop over
`aura_replay_book_rows`' arrays gives the same answers without the pack.

### The top at your own times: `aura_replay_book_at`

`aura_replay_book_at(b, message_time, times, n, &out, &block)` takes one time per message of the read (any message
column of the read, or an `int64` clock of the caller's) and `n` ask times sorted upward. The answer to an ask is
the top after the last message whose time is at or before it. An ask before the first message gets the top at the
book's position (the starting book for a new book object), an ask after the last message the read's last top. The
call answers the asks the current block settles and returns how many; `*block` gets their block. Go on with
`times + return`; a return of 0 with `n > 0` means the block held no answer, and the next call starts the next
block. Sizes are `int64_t` in this call in every block, because the caller cannot know the block before the call.

```c
int64_t asks[4096]; int64_t m = fill_asks(asks, 4096);   /* sorted, for example one a second */
for (int64_t done = 0, k, blk; done < m; done += k) {
    const AuraTops out = {bi + done, ai + done, bq + done, aq + done, NULL, NULL};
    if ((k = aura_replay_book_at(b, t, asks + done, m - done, &out, &blk)) < 0) break;
    const AuraReplayBlock *o = aura_replay_block(r, blk);   /* the answers' indexes are this block's */
    for (int64_t i = done; i < done + k; i++) on_ask(asks[i], o->price, bi[i], bq[i], ai[i], aq[i]);
}
```

Python: `book.at(rep["columns"][time_name], times)` (a message column of the read) answers `done` asks; go on
with `times[done:]`. Rust:
`book.at(&message_time, &times[done..], &mut tops)?`; `Replay` does not hand out the message columns, so
`message_time` is any `&[i64]` with one entry per message.

The call places the asks without a branch per message: when the asks are many against the messages, one step per
message counts the next 4 asks before it; when they are few (fewer than half the messages), each ask is placed by
a search with a fixed number of steps. Then each ask loads its top from the scratch, or, with 8 or more asks per
message, each message's asks are one fill. With AVX2 and about as many asks as messages (half to twice), the
run's messages are cut into 4 lanes that each start at their first ask (a search) and take one message each per
step, so 4 chains of "compare the next 4 asks, add their count" run side by side: the plain walk is one chain
whose every step waits for the one before (a load, a compare, an add per message). The lanes are exact when every
lane ends where the next one starts, which holds when the message times rise; the call checks it and takes the
plain walk otherwise. On t12 with an ask every message, per update row: the walk over the asks 2.68 instructions
(6.54 before), the per-ask loads 2.42 (3.11 before: the compiler stepped 6 pointers per ask; the index is now
kept opaque to it).

**Cost.** The call alone (the table above) with an ask every 8 messages: 6.6 to 6.7 cycles per update row on t12
(17.25 instructions, one disturbed pass 8.9) and 5.8 to 6.8 on t03 (15.70); with an ask every message 7.8 to 8.3
on t12 (20.05, lowest round 7.68, one disturbed pass 10.5) and 6.9 to 7.2 on t03 (17.99). With the toy strategy at
each ask (scenario 3f, asks every 1 s, 100 ms and 1 ms of the time column; measured before the lanes, commit
af4d5ec), against the three caller-side loops of the scenario, cycles in pass 1, pass 2 and instructions per update
row:

| 3f on t12 | every 1 s | every 100 ms | every 1 ms |
|---|---|---|---|
| asks per update row | 0.022 | 0.22 | 21.9 |
| apply only, scan for the best at each ask (before) | 10.5, 9.8; 13.40 | 25.5, 16.7; 38.70 | 1,195, 222; 810 |
| `aura_replay_book_rows`, `aura_replay_book_best` at each ask (before) | 9.8, 12.2; 25.10 | 37.7, 36.0; 87.14 | 2,008, 1,767; 3,429 |
| inline `aura_step`, the top read at each ask (before) | 11.6, 11.9; 27.39 | 17.1, 16.2; 37.87 | 834, 270; 917 |
| `aura_replay_book_at`, then the strategy over the answers | 7.1, 7.9; 18.87 | 14.8, 12.6; 35.77 | 673, 393; 1,368 |

| 3f on t03 | every 1 s | every 100 ms | every 1 ms |
|---|---|---|---|
| asks per update row | 0.015 | 0.15 | 14.8 |
| apply only, scan for the best at each ask (before) | 7.4, 7.1; 10.97 | 11.9, 12.8; 26.51 | 149, 159; 545 |
| `aura_replay_book_rows`, `aura_replay_book_best` at each ask (before) | 11.2, 9.0; 20.36 | 24.0, 25.0; 65.79 | 739, 727; 2,317 |
| inline `aura_step`, the top read at each ask (before) | 10.1, 10.1; 25.26 | 12.7, 12.5; 32.52 | 170, 171; 624 |
| `aura_replay_book_at`, then the strategy over the answers | 8.7, 6.7; 16.60 | 11.4, 10.4; 28.36 | 259, 274; 921 |

At 1 s and 100 ms the call is the fastest form on t12; on t03 it ties with the scan at 1 s and is ahead by a
little at 100 ms. At 1 ms it loses on both books.

**When it does not pay off.** Asks much denser than messages. At 1 ms there are 22 asks per update row on t12:
the call costs about 30 instructions per ask without the strategy (665 per row), the loop that applies the rows
and scans at each ask about 8.5 (186 per row). The call writes each answer as 24 bytes into arrays and the
strategy reads them back; the loop keeps the top in registers and hands it to the strategy directly. When the asks
are the message times themselves, `aura_replay_book_messages` gives the same answers for less (15.85 against
20.05 instructions and 5.8 to 6.3 against 7.8 to 8.3 cycles per row on t12). Tried before: one step per message for
sparse asks too (21.4 instructions per row on t12 with an ask every 8 messages, 17.8 with the search per ask, 17.25
now); 8 lanes instead of 4 (20.85 instructions against 20.05 with an ask every message, the lanes' positions no
longer fit the registers, no cycles gained).

### Targets and results

The targets this work was measured against, with the numbers above:

| Target | Result |
|---|---|
| The call alone under 8 cycles per update row on t12 and t03 (the table at the top of this section: three passes at load 17 to 20, the median of each and the lowest round) | `aura_replay_book_messages`: **met** (5.8 to 6.3 on t12, 5.4 to 5.7 on t03). `aura_replay_book_changes`: **met** (6.6 to 6.7 on t12, 6.0 to 6.2 on t03; levels only 6.0 to 6.3 and 5.7 to 6.5); with the message of each row, the form scenario 3d uses: **met** on t03 (6.9 to 7.2) and on t12 in the two passes the machine did not disturb (7.4 to 7.5, lowest round 7.18; 9.5 in the disturbed pass); before 9.8 to 10.3 and 9.0 to 9.9. `aura_replay_book_at`: an ask every 8 messages **met** (6.6 to 6.7 on t12, 5.8 to 6.8 on t03); an ask every message **met on t03** (6.9 to 7.2, before 7.3 to 7.6) and **on the edge on t12**: 7.8 and 8.3 in the two undisturbed passes, lowest round 7.68 (before 8.7 to 10.6, lowest 8.22); at 1 ms asks far over (176 to 208 cycles per update row on t12 without the strategy, about 8 to 9.5 per ask, commit af4d5ec). |
| Branch misses under 0.05 per update row | **met** for every call alone (0.017 to 0.029; an ask every message 0.029 on t12, 0.024 before: the lanes' searches) and in every scenario form without the strategy except asks every 1 ms (0.62 per update row on t12, 0.028 per ask, commit af4d5ec) |
| With the strategy, per message faster than 3c before (14.6) | **met**: 8.4 to 8.5 on t12 (the loop before ran 12.1 to 13.0 in the same run) |
| With the strategy, on changes faster than 3d before (24.8) | **met**: 13.2 to 13.4 on t12 (18.2 to 19.0 and 27.1 for the two loops before, same run) |
| With the strategy, at times faster than 3f before at 1 s, 100 ms and 1 ms | **met at 1 s** (7.1 to 7.9 against 9.8 to 12.2 on t12) and **at 100 ms** (12.6 to 14.8 against 16.2 to 17.1 for the best loop before); **missed at 1 ms** (393 to 673 against 222 to 1,195 for the scan loop and 270 to 834 for the step loop; 1,368 instructions per row against 810 and 917; on t03 259 to 274 against 149 to 159) |
| `aura_replay_book_rows` and the inline `aura_step` not slower: within 1% in instructions | **met**: `aura_replay_book_rows` 12.70 on t12 and 12.14 on t03, `aura_step` 24.37 and 24.24, `aura_replay_book_groups` 13.34 and 12.13, the same before and after (main 0fa9639 against this change, same runs); the calls for backtest logic in fewer instructions than before in every form (messages 16.39 to 15.85, changes 18.81 to 17.21, levels only 17.80 to 16.46, an ask every 8 messages 17.77 to 17.25 on t12) |

A check of the scenario program that compares formats reads 0 for 3d on t03 (1 on t12): the DBN loops count
457,012 changed rows and the Aura loops 457,010. The DBN form of t03 has two clear records (snapshots): a DBN
snapshot clears the book and then rebuilds it, while Aura applies a snapshot's rows and then its clears, so the
tops inside a snapshot message can differ. The tops after each message agree (the 3c check reads 1), and the
library calls equal the Aura caller loops on both books.

## Many symbols in one pass

A backtest over many symbols advances K books in time order. `bench/replay_scenarios.c` (scenario
`s6_many_books_offsets`) measures that with K copies of one day's book: symbol `k` starts at message
`k * U / K` of the day's `U` messages and replays a window of `U / 4` messages, and the symbols' messages are
interleaved in a fixed pseudo-random order, so two messages in a row belong to unrelated books. Every form's
answers are checked against the same symbols replayed one after another (all equal in these runs). The forms:

- per-symbol arrays: the inline `aura_step` over each symbol's own replay arrays, one message at a time (the form
  of today's API); with prefetch: the rows and book of the message 4 steps ahead prefetched;
- merged rows: one stream of (symbol, index, size) records in schedule order, 8 bytes a row, each applied to its
  symbol's state in memory;
- merged messages: the same rows as two arrays (index, size) in schedule order with one header per message, the
  symbol's state in registers while its message is applied; with prefetch: the books of the message 4 steps ahead
  prefetched;
- DBN records: the plain and the optimised loop, one book per symbol; and the optimised loop over the K symbols'
  records copied into one stream in schedule order (built only up to 4 GiB).

The merged streams are built once before the timing; the build and its memory are not in the cycles. Cycles per
update row, median of 3 rounds, at K = 1, 8, 64 and 256; instructions and branch misses per row at K = 8 (the
same at 64 and 256). Commit af4d5ec, load average 13 (t12) and 9 (t03) at the start. Command: `python
bench/replay_scenarios.py --scratch DIR BOOK.aura --dbn RECORDS.dbn --rounds 3 --only s6_many_books_offsets`.

| t12 | K = 1 | 8 | 64 | 256 | Instructions | Branch misses |
|---|---|---|---|---|---|---|
| Aura, per-symbol arrays | 14.7 | 17.1 | 19.6 | 33.1 | 40.1 | 0.197 |
| Aura, per-symbol arrays, prefetch | 14.4 | 17.9 | 19.1 | 30.4 | 43.0 | 0.197 |
| Aura, merged rows | 13.1 | 14.0 | 15.1 | 19.9 | 40.3 | 0.155 |
| Aura, merged messages | 11.2 | 11.3 | 11.7 | 13.0 | 33.0 | 0.197 |
| Aura, merged messages, prefetch | 10.4 | 11.4 | 14.2 | 15.3 | 34.7 | 0.200 |
| DBN, plain loop | 28.0 | 35.2 | 44.9 | 48.9 | 48.3 | 0.322 |
| DBN, optimised loop | 24.5 | 32.6 | 44.0 | 48.3 | 55.1 | 0.334 |
| DBN, optimised loop over one merged stream | 21.3 | 27.7 | 25.3 | not built (about 14 GB) | 54.3 | 0.332 |

| t03 | K = 1 | 8 | 64 | 256 | Instructions | Branch misses |
|---|---|---|---|---|---|---|
| Aura, per-symbol arrays | 11.0 | 13.6 | 16.5 | 25.1 | 36.3 | 0.148 |
| Aura, per-symbol arrays, prefetch | 12.5 | 14.3 | 16.4 | 23.6 | 38.5 | 0.148 |
| Aura, merged rows | 10.4 | 12.0 | 15.0 | 14.0 | 40.2 | 0.083 |
| Aura, merged messages | 9.9 | 10.9 | 10.3 | 10.7 | 30.9 | 0.149 |
| Aura, merged messages, prefetch | 8.9 | 10.2 | 9.9 | 9.8 | 32.1 | 0.150 |
| DBN, plain loop | 24.3 | 31.4 | 43.4 | 42.0 | 47.3 | 0.262 |
| DBN, optimised loop | 20.0 | 25.5 | 40.8 | 39.5 | 54.1 | 0.217 |
| DBN, optimised loop over one merged stream | 19.2 | 19.9 | not built | not built | 53.2 | 0.216 |

Memory at K = 256 on t12: Aura's books 13,992 bytes each (3.6 MB in all), the optimised DBN loop's 262,144 bytes
each (67 MB) and the plain loop's 439,056 (112 MB), against a 32 MB L3 cache; the merged rows 2.02 GB
(252,374,208 records of 8 bytes), the merged messages 1.68 GB (252,373,184 rows of 6 bytes and 42,540,800 message
headers of 4 bytes).

**What the table says.** In these runs every Aura form beat both DBN loops at every K, on both books, and the
optimised DBN loop won nowhere. Even the per-symbol form of today's API runs 33.1 cycles per row at K = 256 on
t12 against 48.3 for the optimised DBN loop. An earlier version of this benchmark had the DBN loop ahead at 256:
its DBN loop with offsets started every symbol at message 0 on a book left at another position (the position was
not saved), so it did not do the same work; that is fixed. Aura's lead grows with K, and the likely reason is
the size of the books: 256 Aura books fit the L3 cache, 256 DBN books do not, so a switch to another symbol finds
the DBN book out of the cache more often (this machine gave no cache-miss counter, so that part is not
measured). The per-symbol Aura form still slows from 14.7 to 33.1 cycles on t12 as K grows: each message switches
to another symbol's arrays and state. The merged messages form removes that cost and stays at 11.2 to 13.0
cycles on t12 and 9.9 to 10.9 on t03 for every K, but it needs a copy of every row in schedule order (6 bytes a
row plus 4 a message) built before the replay. The DBN loop gains the most from a merged stream (44.0 to 25.3 at
K = 64 on t12), but at 56 bytes a record the stream for K = 256 would be about 14 GB, and it was not built.
Prefetching the message 4 steps ahead gains 1.5 to 2.7 cycles for the per-symbol form at K = 256; for the merged
messages form it loses on t12 (14.2 against 11.7 at K = 64, 15.3 against 13.0 at 256) and gains up to 0.9 on t03.

Note: there is no library call for a merged stream yet. The forms above exist only in the benchmark; a call that
builds the merged index and size arrays of several reads and replays them is open.

## Worked example

A block with the prices 100, 101 (bids) and 102, 103 (asks): `bid_levels = 2`, `levels = 4`, `price =
[101, 100, 102, 103]` (bids mirrored: index 0 is the higher bid). Starting book: 101 x 5, 102 x 7, so
`start = [5, 0, 7, 0]`. Three rows in two groups (`group_rows = [2, 1]`): 100 x 3, 101 x 0, then 103 x 2:

| row | index | size | best bid (index, price, size) | best ask |
|---|---|---|---|---|
| 0 | 1 | 3 | 0, 101, 5 | 2, 102, 7 |
| 1 | 0 | 0 | 1, 100, 3 | 2, 102, 7 |
| 2 | 3 | 2 | 1, 100, 3 | 2, 102, 7 |

`index = [1, 0, 3]`, `size = [3, 0, 2]`: 32-bit sizes and 16-bit indexes, 6 bytes per row.

## Where the cycles go in a replay

This section explains why replaying the arrays is cheap, by following one level update through three in-memory
forms: a record stream such as DBN, columns such as Arrow, and Aura's replay arrays. DBN and Arrow are good
formats built for wider jobs than this one. DBN carries every field of every message type of a feed in one
self-describing record, and Arrow is a general layout for tables of any kind. The costs below come from that
generality, not from weak engineering, and the comparison only says what a format gains by being built for one
job: applying book updates.

The task is the same for all three. For every update: put the new size at its price level, and know the best
bid and best ask afterwards.

### What a replay loop has to do per update

1. **Fetch** the update from memory.
2. **Find the level**: turn the update's price into a position in the book.
3. **Pick the side**: bid or ask.
4. **Store** the new size at that position.
5. **Keep the best**: decide whether this update changed the best bid or ask, and if the best level was emptied,
   find the next one.

Steps 4 and 5 are the real work. Steps 1 to 3 are overhead that depends on the shape of the data in memory.

### A record stream (DBN)

A DBN book record is 56 bytes: a header, timestamps, an order or level price as a 64-bit integer, a size, the
side and action as characters, flags and a sequence number. That is the right shape for a feed, where each
message must stand on its own.

For replay it has three costs:

- **Fetch.** A replay uses about 13 of the 56 bytes (price, size, side). The other 43 still travel through the
  cache with them. One million updates are 56 MB of memory traffic, so once the data no longer fits in the cache
  the loop waits for memory more than it computes.
- **Find the level.** The record holds a price, not a position, so every update needs a subtraction of a base
  price and a division by the tick size (or a multiplication by its inverse), on every replay pass.
- **Pick the side.** The side is a character in the record. Testing it with a branch mispredicts often, because
  bids and asks alternate with no pattern: about one mispredicted branch for every four updates in our
  measurement of the plain loop.

Careful code removes the branch and the division: the side folded into the position, the division done as a
multiplication, eight records checked at once. It cuts the branch misses by a factor of seven (the table below),
but not the time: what remains is mostly the 56 bytes per update.

### Columns (Arrow)

Decoding a Parquet file gives Arrow arrays: one array of prices, one of sizes, one of sides, one of timestamps.
A loop that reads only the columns it needs fetches fewer bytes per update than a record stream does, which is
the strength of a columnar layout.

Two costs remain:

- **Find the level.** The price column still holds prices, as floating-point numbers or decimals, one per
  update. They have to be turned into positions before or during the replay. Done ahead of the loop this is a
  pass of its own over the whole column, and the result is a second array that did not come out of the file.
- **Width.** A price is 8 bytes and a size is usually 8 bytes, so with the side an update is 17 bytes or more.

Neither is a flaw of Arrow. A general table cannot know that one column holds prices on a tick grid and that
the reader wants a book.

### Aura's replay arrays

The file format already stores a book update as a level number inside its block (SPEC section 7), because small
level numbers compress well. The replay arrays keep that form:

- **Find the level: done when the file was written.** An update is a 16-bit level number. The price of every
  level is in a small table per block, used only when a price is asked for.
- **Pick the side: folded into the level number.** Bids take the low numbers and asks the high ones, and the
  bid side is mirrored so that on both sides the best level is the lowest occupied number. One piece of code
  serves both sides and there is no branch on the side.
- **Fetch: 6 bytes.** A 16-bit level number and a 32-bit size (64-bit only in a block whose sizes need it).
  A block of updates stays in the cache.

That leaves steps 4 and 5, and two things keep them cheap:

- **The best rarely changes.** On the public order-book sample used below, 98.5% of updates neither beat the
  best level nor empty it. The loop is written so that this common case has no branch and no search: one store,
  and a compare that almost never fires. The search for the next occupied level runs only when a best level is
  emptied, and it reads eight sizes per step.
- **Eight updates per step.** Because an update is small and regular, eight of them fit one AVX2 register. One
  comparison tells whether any of the eight touches a best level. A running minimum over the eight gives the
  best level after each of them, so the result is still known after every single update, not once per batch.

The best bid and ask come out as level numbers with their sizes. Turning a level number into a price is one read
from the block's table.

### What it adds up to

`bench/book_step.c` measures this on any Aura book file (and on DBN records of the same book): user-space cycles,
instructions and branch misses per update row from `perf_event_open`, one pinned thread, the file in RAM, every
loop checked on every row against the batched call and a plain scan before it is timed. Run it with
`python bench/book_step.py --scratch DIR BOOK.aura [--dbn RECORDS.dbn]`. What it printed on the public sample
`book_delta_v2_BINANCE_AVAX-USDT_2024-04-01` (3,943,331 updates; commit c85f078, gcc 16.2, one core of an AMD
Ryzen 7 5800X, 9 rounds, median, machine shared with other jobs at load average 7.6):

| In-memory form, loop | Bytes per update | Cycles per update | Instructions | Branch misses |
|---|---|---|---|---|
| DBN records, plain loop (`replay_mbo`) | 56 | 21.8 | 29.6 | 0.250 |
| DBN records, no side branch, multiply for divide, eight at a time (`replay_mbo_fast`) | 56 | 23.1 | 67.0 | 0.036 |
| Aura replay arrays, batched: `aura_replay_book_rows`, best bid and ask with sizes after every update (see below) | 6 | 6.6 | 12.7 | 0.020 |
| Aura replay arrays, one by one: `aura_step`, then the four best values read and used | 6 | 4.9 | 24.4 | 0.021 |
| Aura replay arrays, one by one, levels only (`aura_step_levels`) | 6 | 4.0 | 17.3 | 0.022 |
| Aura replay arrays, apply only (`book[index] = size`) | 6 | 1.9 | 6.1 | 0.000 |

The batched line is from a later run (commit 6e19c7b, load average 28, the machine busier): in that same run the
one-by-one `aura_step` line ran 7.2 cycles (24.4 instructions) and the apply alone 3.0, so the batched call is the
fastest way to the bests after every update; on other update books of the tuning set it ran 0.76-0.91 of the
one-by-one step's cycles at about half its instructions. Cycle counts move with the load of the machine; the
instruction and miss counts do not. The DBN loops write the
best bid and ask after every message into a small buffer, the Aura loops after every update. The library call
for one row (`aura_replay_book_rows(b, 1, ...)`) costs 60-80 cycles and about 225 instructions per call: a caller who acts
between updates uses the inline step.

Decoding is a separate step and is not in these numbers: a compressed DBN file is decompressed into records, a
Parquet file is decoded into Arrow, and an Aura file is decoded into the replay arrays. Compare decode with
decode and replay with replay.

### Why not store the arrays as they are

At 6 bytes per update the arrays are already smaller than most on-disk forms, but the file does better by
storing each level number as a distance from the previous one and each size as a change from the level's last
size (SPEC section 7). Decoding turns those back into the arrays once per block, and a replay can then run over
the same arrays any number of times.
