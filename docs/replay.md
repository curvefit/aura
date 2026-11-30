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
