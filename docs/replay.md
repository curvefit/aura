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
timestamp and the same message columns) and the message columns as they decode (`aura_file_read_blocks` with
`out_is_f64 = 0`: stored integers, ticks of a decimal column).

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
the only branch is a row that empties a best (the walk upward then reads 8 sizes per load). Fewer than 8 rows, the
scalar pass (`AURA_ISA=scalar`) and blocks with 32-bit indexes or 64-bit sizes go one row at a time: one store,
the row's side from its index, one rare branch for a row that beats or empties its side's best.

## Stepping calls (C)

```c
AuraReplay *r;     aura_file_read_replay(f, 0, aura_file_num_blocks(f), 0, 1, &r);
AuraReplayBook *b; aura_replay_book_open(r, &b);            /* before row 0 of block 0 */
aura_replay_book_rows(b, n, bid_i, ask_i, bid_q, ask_q);    /* n rows; best after every row (or NULLs) */
aura_replay_book_groups(b, n);                              /* n whole groups */
AuraBest best; aura_replay_book_best(b, &best);             /* best bid and ask: index, price, size */
aura_replay_book_top(b, 10, bp, bq, ap, aq);                /* top 10 of each side */
aura_replay_book_close(b); aura_replay_free(r);
```

A step stops at the end of a block; the next step loads the next block's starting book. Index outputs equal
`bid_levels` (no bid) or `levels` (no ask) on an empty side, with size 0.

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
