# Performance: where the cycles go

This document explains, at the level of CPU cycles, how Aura reads market data fast: what one core can do at
once, what stops it, and what the format and the reader do about each blocker. It is written for a reader who
knows C but not this code. Every trick is tied to the code that does it today and to a measurement.

The replay of an order book has its own document, [replay.md](replay.md), with the API and a walk through one
update in three in-memory forms. This document goes deeper into the cycles and covers the whole read.

## How to read the numbers

- **Units.** Cycles, instructions and branch misses are counted per *row* (one row of a table; for an order book
  one level update, which is one DBN record). They are user-space counts of the measuring thread from
  `perf_event_open`, on one pinned core. *IPC* is instructions per cycle.
- **Draft numbers.** Most numbers here were measured while the code was being written, on one shared machine: an
  AMD Ryzen 7 5800X (Zen 3, AVX2, 8 cores, 32 KB L1 data cache and 512 KB L2 per core, 32 MB L3), Linux, gcc 16.2.
  Other jobs ran on it at the same time, so the cycle counts move with the load of the machine (the 1-minute load
  average is given), while the instruction and branch-miss counts do not. Such a number carries a mark: **(draft,
  commit, load)**. When a mark sits in a table's caption, it applies to every number of that table. The final
  benchmark run replaces them.
- **Final slots.** A table that the final run fills has its columns and, in place of its rows, a comment `<!--
  FINAL: source = ... -->` that names the key of the results JSON or the script that fills it.
- **llvm-mca.** Numbers from `llvm-mca` are a static model of the compiled loop, not a measurement. They are marked
  *(llvm-mca)* and come from `bench/results/mca-97e4d1f/` (commit 97e4d1f, LLVM 23.1.4, `-mcpu=znver3`).
- **Sources.** A draft number names its commit, which is in this repository's history. The step reports it comes
  from (B2 to B8 for the order book, D1 and D2 for the entropy decode, P3A, P4B, P4D, P4F) are the project's
  working notes and are not part of this repository; what they measured, and how, is summarised here.

## 1. The model: what one core can do at once

A modern core does not run one instruction after another. It reads ahead in the instruction stream and runs
every instruction whose inputs are ready, several per cycle, in whatever order they become ready. On Zen 3 the
front end hands up to 6 micro-operations per cycle to the back end *(llvm-mca: "Dispatch Width: 6")*, and the
back end has separate ports for integer work, vector work, loads and stores. Three things let a loop use this:

- **Out-of-order execution.** Independent work overlaps: independent additions run several per cycle, while
  additions that each need the one before run one after another, each waiting for the last.
- **Overlapping memory fetches.** A load whose address is known can start before earlier loads have finished. Many
  cache misses can be in flight at once.
- **SIMD.** One AVX2 instruction works on 32 bytes: eight 32-bit values or sixteen 16-bit values.

What the hardware gives on this machine, measured by `bench/floors.c` (`bench/results/floors-ryzen-7-5800x.json`;
the spread column is the difference between rounds; above 10% the test was disturbed by other jobs):

Hard floors of one core, Ryzen 7 5800X, core 6, median of 9 rounds (draft, b2bbd0a, load 17.9)

| Test | What it does | Cycles per operation | Operations per cycle | Spread |
| :--- | :--- | ---: | ---: | ---: |
| `store_l1_scalar` | independent 8-byte stores into 8 KiB | 0.67 | 1.49 | 28.1% |
| `store_l1_avx2` | independent 32-byte stores into 8 KiB | 1.01 | 0.99 | 5.0% |
| `store_rand_l1` | 8-byte stores to random slots of 16 KiB | 1.09 | 0.92 | 17.7% |
| `store_rand_l2` | the same, 256 KiB | 2.11 | 0.47 | 10.7% |
| `store_rand_ram` | the same, 512 MiB | 31.1 | 0.032 | 5.8% |
| `load_l1_scalar` | independent 8-byte loads from 8 KiB | 0.49 | 2.04 | 7.2% |
| `load_l1_avx2` | independent 32-byte loads from 8 KiB | 0.71 | 1.42 | 6.2% |
| `stream_ram_read` | sequential 32-byte loads over 1 GiB | 8.44 | 0.12 | 16.6% |
| `branch_mispredict` | extra cycles of one mispredicted branch | 22.4 | - | 3.9% |
| `dep_load_l1` | one load whose address is the last load's value, L1 | 5.09 | 0.20 | 3.8% |
| `dep_load_l2` | the same, L2 | 14.2 | 0.071 | 6.4% |
| `dep_load_ram` | the same, RAM | 762 | 0.0013 | 8.9% |

(`dep_load_l3`, 506 cycles, is left out: other jobs share the L3, and the value is far from what an L3 hit
costs; bench/README.md notes it.)

Four things stop a loop from using the core, and each has a price in that table:

1. **A dependency chain.** When each step needs the result of the one before, the steps cannot overlap. The loop
   runs at the chain's latency, however many ports are free. A running sum written as `s += x[i]` is a chain of one
   add per item.
2. **An address that depends on the last fetch.** A load whose address comes from the value of the previous load (a
   linked list, a hash chain, a tree walk) cannot start until that load is back: 5 cycles each in L1, 14 in L2, 762
   from RAM, against 0.49 cycles per independent load.
3. **Scattered values.** Stores and loads to random places cost more than sequential ones as soon as the data
   leaves L1 (1.09 cycles per random store in L1, 2.11 in L2, 31 in RAM), and every byte fetched that the loop does
   not use still crosses the memory bus.
4. **A mispredicted branch.** The core guesses which way a branch goes and runs ahead on the guess. A wrong guess
   throws that work away: 22 cycles each here. A branch that goes one way or the other at random, such as "is this
   update a bid or an ask", is wrong about half the time.

Aura's read path is built to remove these four, and most of the removal is done by the file format, not by
clever reading. Three ideas recur:

- **Positions as running sums.** Where a decoder must know where item *k* starts (a bit position in a stream, a
  level number from a distance to the previous one), the format stores lengths or distances whose running sum gives
  every position with one add per item. The add is the only chain; every load then has its address in advance and
  does not wait on the item before.
- **Guaranteed independence.** Blocks of 65,536 rows decode on their own. The entropy coder interleaves 32
  independent streams per lane. The book's lanes that a replay needs depend only on the message counts (and the
  snapshot flags) decoded before them, never on each other. Independent work is what out-of-order execution and
  SIMD can run side by side.
- **The answer stored in the data.** What every reader would otherwise compute is computed once by the writer and
  stored: the position of a price level instead of the price, the side folded into that position, the book at the
  start of each block, the narrowest width that every value of a block fits in. The reader then has no search, no
  division and no branch on the data for these.

## 2. The read path, stage by stage

Reading one block of an order book into the replay arrays (the form a replay runs on, [replay.md](replay.md))
passes these stages. A flat table (trades, quotes) passes the first three and then undoes its predictors.

| Stage | What it does | Where in the code |
| :--- | :--- | :--- |
| Block | locate the block from the directory, check its CRC-32 (carry-less multiply) | `reader.c`, `checksum.c` |
| Symbol decode | 32-way rANS: entropy-coded bytes to symbols, 32 at a time | `rans.c` (`dec_rans_lut_avx2`, `dec_rans_shuf32_avx2`) |
| Resolve | symbols to values: dictionary entries, copies, escapes with raw bits, 16 at a time | `lane_decode.c` (`cde_group`, `cde_resolve_avx2`) |
| Predictors (flat tables) | residuals back to values: running sums, references to other columns | `predictors.c`, `simd.c` (`prefix_sum_avx2`) |
| Contexts (books) | the per-row contexts of the level and size lanes, from the message counts | `block_decode.c` (`DEPTH8`) |
| Level rebuild and check | level-number residuals to the replay's index, every index checked against its side | `book_replay.c` (`book_lvl_fused`) |
| Pass 1 | per row the level's new size from its change kind and item | `book_replay.c` (`book_sizes_rows`) |
| Apply | the book updated row by row with the best bid and ask after every row | `book_replay.c` (`rarr_rows_avx2`), `aura.h` (`aura_step`) |

## 3. The tricks, one at a time

Each part says what the trick does, which blocker it removes, what it gained when it was built (before and
after, the commit, and the step report it comes from), and how the code does it today. Where a gain was never
measured on its own, it says so.

### 3.1 Blocks that stand alone

**What.** A file is a sequence of blocks of 65,536 rows. Each block has its own CRC, its own entropy tables and,
for an order book, its own copy of the book at its start and its own table of price levels. A directory lists
every block with its time range.

**Blocker removed.** Dependency between distant parts of the file. Blocks decode on as many threads as there
are cores, a time window decodes only the blocks it touches, and a replay can start at any block without
replaying from the start of the day.

**Measured.** A 1% time window, one thread: Aura took 0.032x (trades) to 0.276x (bars and metrics) of Parquet
zstd 19's time per data type, 0.075x over all 21 public files (draft, 0914d9e3, load 11-12 at start;
`bench/results/run-2026-11-30-competitors-A.json` and `-B.json`, summary "1% time-window read, one thread";
Parquet skips row groups of 1,048,576 rows by their statistics). The gain of independence alone was never
measured against a format without it.

### 3.2 32 interleaved rANS streams per lane

**What.** Every lane (the entropy-coded stream of one column in one block) is coded as 32 rANS streams that
take turns: symbol *k* belongs to stream *k* mod 32. The AVX2 decoder holds the 32 states in four 256-bit
registers and decodes 32 symbols per loop iteration: per register a table lookup (`vpgatherdd`, the table entry
holds symbol, frequency and offset in one 32-bit word), a multiply and a renormalisation that reads up to 8
16-bit words with one load and a permute (`dec_rans_lut_avx2`). Small alphabets take a path without the table,
with `VPSHUFB` lookups (`dec_rans_shuf32_avx2`).

**Blocker removed.** The dependency chain of a single rANS stream: each symbol's state depends on the previous
one. With 32 streams there are four independent chains per register set, and the core runs them side by side.

**Measured.** On the four blocks of the Crypto Lake update book (t12) whose size lane has more than 256 symbols,
the single-stream coder cost 27.4 cycles and 32.7 instructions per item; the same blocks with the 32-way coder
cost 3.5 cycles and 5.9 instructions per item (draft, 5ad7c1f, rebased as e1b19bb, load about 11.5; step report
D2, "Item 1", lap split). Before that change those blocks used the single stream because the 32-way table entry
had room for 256 symbols only; the entry now puts the symbol at bit `2 * table log`, so up to 1,024 symbols fit
(format version 8). The whole size lane of t12 went from 14.6 to 8.6-9.3 cycles per item, 31.6 to 24.5
instructions, 0.109 to 0.008 branch misses (draft, 5ad7c1f, load 11-12; D2). The file got 0.05% smaller (t12:
10,878,258 to 10,872,425 bytes).

**Measured, and what did not pay.** The 32-way table decoder runs at 3.0 to 4.1 cycles for 5.7 to 5.9
instructions per item on every context lane (draft, a2c95a1, load 11; D2 "Step 0"): about 1.5 instructions per
cycle. The model *(llvm-mca, `rans_table_avx2_loop0.txt`)* puts the loop at 168 instructions and 38.7 cycles per
32 symbols, IPC 4.34, bound by register dependencies. The measured cost is two to three times the model; D2
traced it to the chain per register (gather, multiply, renormalise) and counted 0.10 to 0.12 L1 misses per item,
so the 32 KB table is not the limit. Three ways to shorten it were built and measured and are not in the code:
two lanes decoded in one loop (+0.4 instructions and +0.3 to +0.5 cycles per item: eight state registers and the
constants of two lanes do not fit the 16 AVX2 registers, so three states went through the stack); a smaller
slot-to-symbol table plus a frequency table (+4.5 to +5 cycles per item: a second dependent gather in every
chain); scalar loads in place of `vpgatherdd` (+3 instructions per item, equal cycles) (draft; D2 on 5ad7c1f at
load 17-25 for the first two, D1 on its b00830c branch for the third).

**Measured, a small one kept.** The table of a stream is built once, also for its last partial group of 32
(it was built twice): short lanes of the gap form, t05, 67.5 to 55.5 instructions per item; whole reads 0.1% to
0.6% fewer instructions on all 24 tuning files (draft, 9ef65d9, load 26-29; D2 "Item 3").

### 3.3 Resolve: sixteen items with one check and no branch

**What.** A symbol is a dictionary entry, a copy of one of the last eight values, a special code, or an escape:
a size class plus raw bits. `cde_group` turns 16 symbols into 16 values in one straight run of code. Per item: a
table read (base, multiplier, bit mask, bit count in one 32-byte entry), one unaligned 64-bit load at the
item's bit position, a shift, a mask, `(base | bits) * mul`, and the bit position advanced by the bit count.
Constant symbols among the first 16 (dictionary entries, escape classes with no raw bits) are looked up in
vector registers instead; a group whose symbols are all such hits never touches the escape stream.

**Blockers removed.**
- *Address from the last fetch.* The bit position of item *k* is the running sum of the bit counts of the items
  before it: one add per item, kept in a register. Every load's address is known before the previous load has
  returned. The bit count comes from the symbol's table entry, not from the stream, so no item waits on a load of
  the item before.
- *Branches.* One bounds check per group of 16, not per item: the reader computes once per lane the last bit
  position from which 15 more items of the lane's widest class still read inside the stream (`grp_lim`); a group
  that starts at or before it needs no further test. Other groups (the last bytes of a stream, a damaged lane) take
  a bounded reader.

**Measured.** Commit by commit on the lane bench, instructions per item (draft, D1, b00830c to de2ba5c, load
33-35): t12 size lane 50.8, then 30.4 after the 16-item batch (3a57fd3), 30.4 after the register lookups
(de2ba5c); t12 level lane 31.0, 21.8, 18.1. Cycles of the t12 size lane 24.9 to 16.8, level lane 9.6 to 8.9
(draft, b00830c at load 21 against de2ba5c at load 26-31). Whole reads of the 24 tuning files after the repair of
two regressions (a9e11a2):
3.3% to 22.6% fewer instructions per row on every file (draft, a9e11a2 against 55d6aa3, load 25-35; D1 table
(c) again).

**What did not pay.** Computing all positions first in a separate pass and then doing 16 independent loads
was slower than main (t12 size lane 50.8 to 63.5 instructions per item, cycles up 25% to 50%): the add chain is
not the limit, and the extra pass doubled the loads and stores (draft, D1 branch on b00830c, load not recorded).
The single pass with the running sum
in a register is what is kept.

*(llvm-mca, `resolve_avx2_loop5.txt`)*: the batch path of `cde_resolve_avx2` (16 loads, shifts and multiplies
per iteration: one group of 16 items) is 397 instructions and 95.5 cycles per group, IPC 4.16.

### 3.4 Predictors undone with vector running sums

**What.** A column coded by its steps (a timestamp, a price walk) stores differences. The reader turns them back
into values with a running sum, four 64-bit lanes at a time (`prefix_sum_avx2` in `simd.c`: two shifted adds
and a permute per 4 values, one carried register between groups); a constant step needs no loads at all.
Booleans coded as flips are undone by a running XOR with carry-less multiply.

**Blocker removed.** The add chain of a scalar running sum: one add per value in sequence becomes one add per
four values on the carried register.

**Measured.** Not measured on its own in the step reports of this run.

### 3.5 Price levels as numbers per block

**What.** An order book stores each update's price as the *rank* of that price among the block's distinct
prices on its side, not as a price (SPEC section 7). A block's table of prices is sorted, sides take consecutive
ranges (bids then asks), and the replay numbers the bid side mirrored, so that on both sides the best level is
the lowest number. The level numbers are coded as distances to a lead per side (mode 2) or to the previous
message (mode 3), whichever the writer finds smaller for the block. A price is one load from the block's table,
done only when a price column is read.

**Blockers removed.**
- *Arithmetic and lookups to find a level.* No subtraction of a base price, no division by a tick, no hash table:
  the position is in the data.
- *The side branch.* A row's side is the range its number lies in. Per row the best of each side is kept by a
  select (`b0 = (rest & n < b0) ? n : b0`); the one branch left is "this update empties a best", which is rare.
- *Scattered values.* The book is an array as small as the block's own price list (t12: at most 3,497 levels in a
  block, 14 KB of 32-bit sizes, in L1), indexed directly by the number.

**Measured.** Against the previous form (a hash table keyed by price and a 256-tick window): price reads 60% to
71% fewer instructions on the update books (t12 233.6 to 85.6 per row), branch misses per row 0.67-1.13 down to
0.12-0.37; full reads 25% to 48% fewer instructions (draft, 67a3e59 against 6704d95, load 21-33; step report
B2, "Read paths"). The mirrored numbering alone took branch misses per row of a depth-1 read from 1.158 to 1.004
on t12 and from 1.571 to 1.308 on t19 (draft, 4c51d93 against ce2dde6, one run each, load 12-25; B2). It cost size
and write
time: files +1.33% (t12, t03) and +1.81% (t19), writes about +25% (both level modes are coded per block to keep
the smaller) (draft, 67a3e59, load 20-33; B2).

### 3.6 Level rebuild and check fused, in 32 bits

**What.** For a read that needs the replay's index and no prices (quantity, depth and replay reads; mode-2 blocks
with fewer than 2^31 levels), `book_lvl_fused` makes the index in three passes over the block: (1) one AVX2 pass
of running sums of residual + 1, 8 rows per step, into an array `E`; (2) per run of rows of one side, the index
of every row is `d + E[row + 1]` with one `d` per run, 8 rows written whatever the run's length (the next run
overwrites the extra), the lead moved by a `cmov` written in inline assembly; (3) every index checked against its
side's range with one OR per row, tested once per block, then narrowed to 16 bits.

**Blockers removed.** The chain per row of the old rebuild becomes a chain per *run* (the lead), and the rows
inside a run are a vector add. The branch on a run's length is gone up to 8 rows. Both gcc and clang turned the
plain C select of the lead into a branch (0.094 misses per row), hence the inline `cmov`. The check stays exact
in 32 bits because every residual is checked to lie in [-2^31, 2^31) in pass 1 (proof in the code comment).

**Measured.** t12, rebuild + check + index: 29.6 to 12.0 instructions per row, 13.2 to 5.9 cycles, branch misses
0.097 to 0.027 (draft, 1019ca8 against f969612, load 22-33; step report B4, table P2-a). t19 16.4 instructions
(long runs loop past 8 rows).

### 3.7 Pass 1: the new size of a level without a select

**What.** A size lane stores, per row, a change kind (delta, wipe, undo, same) and an item. Pass 1 makes every
row's new size. Each level has four slots `[current, previous, 0, 0]` (32 bytes, so the address is one `lea`).
Once per block the kinds become two slot numbers per row (a byte loop that vectorizes); then per row: `new =
slot[s0] + item`, `previous = slot[s1]`, two stores and the output (`book_sizes_rows`). It relies on the lane
giving item 0 for every kind but a delta, which every lane coder guarantees.

**Blocker removed.** Branches and selects on the kind, which changes from row to row at random.

**Measured.** t12: 35.0 to 15.4 instructions per row, 9.8 to 5.7 cycles (draft, 1019ca8 against f969612, load
22-33; B4 "2.2"). An earlier branch-free form with four kind masks (abc576d) had cost 12 more instructions per row
than the form it replaced and removed 0.15 to 0.51 mispredictions per row: a gain on t19 (-5.7 cycles), a loss on
t12 (+1.8 cycles) (draft, abc576d against 22ab7c5, load 10-13; B3). The slot form removed the instructions as well.

### 3.8 Work done once per block, or only when asked

- **Contexts built once.** The level lane and the size lane use the same per-row contexts (`DEPTH8`), which were
  built twice: t12 21.3 to 10.7 instructions per row, 6.5 to 3.8 cycles (draft, B3, 6bd9b2f against 22ab7c5, load
  10-13).
- **Message columns only on request.** `aura_file_read_replay` decodes the per-message columns (time and so on)
  only with the flag `AURA_REPLAY_GROUP_COLUMNS`: t12 read to the replay arrays 152.2 instructions per row, 114.8
  after pass 1 and the fused level pass, 99.4 without the message columns (draft, the B4 branch before 1019ca8, one
  round, load 16; B4 "2.4").
- **Snapshot clears decided once.** A snapshot message clears every level it does not list. Pass 1 decides the
  clears once per block and hands them on as a list; a clearing message that lists exactly the levels of the one
  before clears nothing and replays with no search. Quantity read of the 25-level snapshot book t07: 117.9 to 82.3
  instructions per row (draft, B3, 3b6203d against 67a3e59, load 32-36).

### 3.9 The replay arrays: 6 bytes per update

**What.** The in-memory form for replay holds per update a 16-bit index (32-bit only in a block with more than
65,536 levels) and a 32-bit size (64-bit only in a block whose sizes need it). The width is chosen per block from
its values and stated in the block's header.

**Blockers removed.** Bytes that travel through the cache for nothing (a DBN record is 56 bytes, of which a
replay uses about 13), and the search or arithmetic to find a level.

**Measured.** Against 64-bit sizes (10 bytes per row), on t12 from RAM: the plain one-row loop 17.3 against
20.7 cycles per row, the 8-row kernel K2 8.8 against 12.1 (K2 exists only for 32-bit sizes) (draft, B3 table
(b), harness on a5bf87f's core, load 16-24). A layout by tick offset (price minus a base,
divided by the tick) was measured and dropped: same apply cost, but it multiplies the empty levels a depth walk
crosses (t12 0.01 to 0.18 per message, private feed B 185 to 52,215) and the book array (t12 53,402 against 2,758
entries per block) (draft, harness on a5bf87f's core, load 16-24; B3 table (b)).

### 3.10 The batched apply: 8 updates per step, one rare branch

**What.** `aura_replay_book_rows` applies the arrays with the best bid and ask level and size after every row.
Under AVX2 (`rarr_rows_avx2` in `book_replay.c`) it takes 8 rows per step with both sides in one 256-bit register
of 16 x 16-bit lanes (bids in the low half, asks in the high half, the step's 8 indexes in both):

1. A row that rests below its side's best lowers it: a running minimum over the lanes, done as a running maximum of
   the complemented indexes with three shift-and-max steps. The result is the best *after each row*, not once per
   batch.
2. A row of size 0 is no candidate, so the best after it is the best before it, and the row empties the best
   exactly when its index equals that best. The same compare marks the rows that wrote the best.
3. The size at the best after row *j* is the size of the last row up to *j* that wrote the best: a running maximum
   of position marks (`0x8000 | j`, so one sign extension gives both the `vpermd` index and the blend mask), then
   `vpermd` and a blend.
4. The 8 book stores are plain scalar stores. The one branch is "some row of the step empties a best". Its path
   (`rarr_rare_avx2`) is a separate cold function: it stores the rows up to the emptying one (the later rows go to
   a spare level, so there is no loop on the row number), walks upward to the next resting level 8 sizes per load,
   also applies the following rows that each empty the new best, and the step restarts after them.

**Blockers removed.** The side branch and the "did the best change" branch on every row (both become vector
compares); the per-row output's dependency on a scalar best (the best after each row comes out of the running
minimum); register spills (with the rare path inlined, gcc kept the output pointers and the emptying mask on the
stack and tested a value just stored there).

**Measured.**
- The method against a plain one-row loop with one rare branch (J), the same arrays: t12 17.3 to 5.7 cycles per row
  (50.4 to 15.8 instructions, 0.157 to 0.019 misses); t19 25.0 to 6.2 (draft, B3 c-harness, M5 against J; J at load
  16-24, M5 at load 7.6-9.9, so the instructions and misses are the figures to compare).
- The lean form (no `nb == 0` test in the loop, the rare-path values computed only on the rare path, the rare path
  out of line, one compare for the emptying rows and the size positions): library call on t12, 18.69 to 12.69
  instructions per row; in the same scenario run 6.71 to 5.21 cycles (draft, 6e19c7b against a4b5d8a, load 20-30;
  step report B6, `bench/replay_scenarios.c` table, s1). Part of the instruction cut was the stepping call's own
  bookkeeping: `rbook_pass_groups` walked every group of a block at its end; it now jumps to the block's end when
  no clear is left: 15.18 to 12.65 instructions, 7.5 to 4.7 cycles, back to back (draft, dfb6030, load 14-30; B6).
- The cascade in the rare step (88% to 90% of rare steps on t19 and private feed B come right after another): 2.3
  fewer instructions per row there, t12 unchanged (draft, 990ee56, load 14-30; B6).

**Where its cycles go.** The rare path costs about 1 cycle per row of 4.5 to 6: t12 has 0.0080 rows that empty a
best per row (6.4% of 8-row steps), each about 125 cycles, with 2.4 branch misses per event on a branch whose
condition comes at the end of the step's longest chain (load, pack, side, candidate, three shift-and-max, min
with the carried best, compare, movemask: about 28 cycles after the load). The book stores are 3 of the 6 cycles
on a loaded machine; the plain apply alone (`book[index] = size`) ran 2.2 to 3.3 cycles at 6 instructions. The
outputs cost 0.2 cycles per row (draft, variants of 4344dba, load 14-32; B6 stall analysis).

*(llvm-mca, `batched_step_avx2_noout_loop0.txt` and `_out_loop0.txt`)*: the 8-row step is 70 instructions and
16.5 cycles per step without the per-row outputs (IPC 4.23), 86 instructions and 24.1 cycles with them (IPC
3.56). The bottleneck analysis names register dependencies (65% and 82%) ahead of resource pressure, with the
store port at 22% and 21%. Per row that is 16.5 / 8 and 24.1 / 8 cycles in the model, against 4.3 to 6.6
measured with outputs: the difference is the rare path and the late-resolving branch, which the model leaves out.

### 3.11 The inline step: one row at a time in the caller's loop

**What.** For a caller who acts between two updates, `aura.h` has an inline step (`aura_step`). Its state is a
small struct passed by value, so it stays in registers. Per row: one store into the book, the side from the
index (`n >= bid_levels`), the sizes at the bests by two selects, and one branch for a row that rests below its
side's best or empties it (`n < cur + (size == 0)`). An empty side has index `levels`, and `book[levels]` stays
0, so `book[bid]` is the size at the best in every case with no select. The walk to the next resting level is a
separate cold function that looks at 8 levels per step.

**Blockers removed.** The side branch (a select), the "is the best changed" test merged into one compare, and
the state leaving registers.

**Measured.** 24.2 to 25.9 instructions per row (5 of them the caller's own sum of the four best values), 0.016
to 0.029 branch misses, 4.80 to 6.68 cycles median over five update books under gcc (draft, c85f078, load
7.6-10.3; B4 table P1-b). When the start of a block was a library call returning the state, clang kept the state
in memory and made branches of the size selects: 30.1 instructions, 0.156 misses per row on t12. Start and clear
inline in the header removed that; moving the walk out of line then took clang from 26.2 to 21.4 instructions
per row (draft, B4 branch before c85f078, load not recorded; B4 log).

*(llvm-mca, `inline_step_16_32_loop1.txt`)*: the caller's loop is 24 instructions and 4.83 cycles per row
(block reciprocal throughput 4.0), IPC 4.97. The measured 4.8 to 6.7 cycles are at or near the model: this loop
is limited by its own instruction count.

### 3.12 The read surface: memory the result gets

- **The caller's allocator.** More than half of a full read of the wide snapshot tables was page faults for the
  result's fresh memory (t07: 41,365 minor faults per read, system time 93 ms against user 89 ms). A read now takes
  its buffers from the caller's allocator (`AuraReadOptions.allocator`; the Python binding passes pyarrow's pool
  from 1 MiB a column on). Faults per read t07 19,391 to 59, t03 57,240 to 179; t11 full read, one thread, 88.0 to
  40.3 ms (draft, 50cf038, load 37; step report P4B).
- **The message of every row only when needed.** A one-column read of an update book made the message of every row
  (8 bytes a row) though no message column was read: t12 one column 85.1 to 47.3 ms (draft, perf/first-losses
  before its merge ba769ba, load 34; P4B).
- **Windows skip the blocks that cannot hold a row.** A file whose times step back once made a window read decode
  the span between its first and last block: private feed A, 1% window 963 to 37 ms (draft, perf/first-losses
  before its merge ba769ba, load 24-37; P4B).
- **Rows by number.** `rows=` decodes each block that holds an asked row once and copies the rows out as it goes:
  1,000 random rows of t01 1,283 ms (one point read per row) to 23.2 ms, within -9% to +10% of decoding the touched
  blocks alone on four files (draft, 12e9f9e, load 17-20; step report P4D).

### 3.13 The planner charges decode work

**What.** When the writer chooses how to code a column, it prices each candidate in bytes plus a charge for the
instructions its decode costs (a measured table per predictor and context, `aura_plan_decode_ins`), at a rate
of 0.02 bits per row per instruction per row. A coding that saves a few bytes but makes every read much slower
is refused.

**Measured.** Against the plans made before the measured table, the shipped rate changed plans on seven tuning
files: t14 1.18% larger with 13.7% fewer decode instructions per row, t04 5.84% smaller with 7.2% more, t18 8.97%
smaller with 12.5% fewer (draft, 875b25e, load not recorded; P3A Part 2). Lowering the
rate to 0.0066 would save 0.36% of the 24 files for 2.3% more read instructions on average (t14 +26.8%); raising
it to 0.04 would cost 1.56% for 0.1% fewer (draft, 4672e3b, load not recorded; P3A "The rate as the owner's knob").

## 4. Numbers per stage

Decode is file bytes in RAM to the replay arrays; apply is the replay arrays to the best bid and ask after every
update; top of book is the whole depth-1 read (file bytes to the best level of each side after every message).

Decode, file bytes in RAM to sizes (the quantity read, which is what the replay arrays are made from), per update
row, best of 3 interleaved rounds (draft, e4d0a6f, load 18-21; step report D2, "Stage table on top of 7b642ea")

| Book | Cycles | Instructions | Branch misses | Size lane | Level lane | Fused level pass | Pass 1 | Contexts | Counts |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| t12 Binance AVAX-USDT updates (Crypto Lake) | 33.6 | 89.8 | 0.113 | 8.1 c / 24.4 i | 7.0 c / 18.0 i | 5.2 c / 12.0 i | 4.6 c / 15.4 i | 3.3 c / 10.7 i | 2.2 c / 6.3 i |
| t03 Bybit LTCUSDT 500-level updates (Bybit) | 40.2 | 92.2 | 0.124 | 9.4 c / 24.2 i | 8.2 c / 20.6 i | 5.4 c | 5.7 c | 3.8 c | 2.4 c |
| t19 Bybit BTCUSDT updates (Tardis.dev) | 43.4 | 105.8 | 0.146 | 9.0 c / 19.7 i | 7.9 c | 7.2 c | - | - | - |
| private feed A | 46.9 | 94.3 | 0.424 | - | - | - | - | - | - |
| private feed B | 31.4 | 78.1 | 0.206 | - | - | - | - | - | - |

(c = cycles, i = instructions per update row; `-` = not split in that run. The rounds of t12 ranged from 33.6 to
47.0 cycles. The read to the replay arrays without message columns, same run: t12 38.1, t03 37.5, t19 45.5,
private feed A 49.9, private feed B 36.0 cycles per row.)

Apply, best bid and ask level and size after every update into a reused 4,096-row buffer, `bench/book_step.py`,
9 rounds, median (draft, 990ee56 and 9871989, load 16.5-21 and 29-36; step report B6)

| Book | Batched (`aura_replay_book_rows`): cycles | instructions | branch misses | One by one (`aura_step` + 4 bests): cycles | instructions |
| :--- | ---: | ---: | ---: | ---: | ---: |
| t12 | 6.30 (4.69 at load 15; 6.36 at load 29-36) | 12.69 | 0.0195 | 7.53 | 24.37 |
| t03 | 4.30 (4.90 at load 29-36) | 12.14 | 0.0138 | 5.06 | 24.24 |
| t19 | 5.34 | 12.28 | 0.0096 | 5.34 | 24.75 |
| private feed A | 4.53 | 11.71 | 0.0038 | 6.02 | 25.90 |
| private feed B | 4.52 | 13.15 | 0.0109 | 6.56 | 25.04 |

IPC was not recorded in these runs. The last recorded IPC of the batched kernel's method was 2.97 to 3.32 (draft,
the B3 branch before abc576d, load 10; B3 table (c)) and of the one-by-one step 3.38 (draft, 4344dba, load 32; B6
baseline).

Top of book, the depth-1 read from the file bytes in RAM, per update row (draft, 1019ca8, best of 3, load 22-33;
B4 table P2-a, "after")

| Book | Cycles | Instructions | Branch misses |
| :--- | ---: | ---: | ---: |
| t12 | 62.7 | 125.1 | 0.261 |
| t03 | 49.0 | 113.6 | 0.141 |
| t19 | 67.1 | 140.7 | 0.174 |
| private feed B | 51.5 | 104.5 | 0.236 |
| private feed A | 62.7 | 114.9 | 0.434 |

The final run's numbers, every update book, one pinned core:

| Book | Stage | Cycles per row | Instructions per row | IPC | Branch misses per row | Load |
| :--- | :--- | ---: | ---: | ---: | ---: | ---: |
| t03 | decode | 35.69 | 91.42 | 2.56 | 0.116 | 13.8 |
| t03 | apply, batched | 4.41 | 12.14 | 2.75 | 0.014 | 13.8 |
| t03 | apply, one by one | 4.90 | 24.24 | 4.95 | 0.016 | 13.8 |
| t12 | decode | 34.21 | 92.17 | 2.69 | 0.113 | 16.5 |
| t12 | apply, batched | 4.50 | 12.70 | 2.82 | 0.019 | 16.5 |
| t12 | apply, one by one | 5.09 | 24.38 | 4.78 | 0.022 | 16.5 |
| t19 | decode | 54.65 | 109.11 | 2.00 | 0.145 | 15.8 |
| t19 | apply, batched | 4.49 | 12.28 | 2.74 | 0.010 | 15.8 |
| t19 | apply, one by one | 5.78 | 24.75 | 4.28 | 0.024 | 15.8 |
| private book feed D (hold-out) | decode | 51.05 | 105.78 | 2.07 | 0.588 | 9.2 |
| private book feed D (hold-out) | apply, batched | 3.78 | 11.41 | 3.02 | 0.002 | 9.2 |
| private book feed D (hold-out) | apply, one by one | 5.39 | 24.89 | 4.61 | 0.016 | 9.2 |

Commit 10c9a50 (t03, t12, t19) and 0fa9639 (private book feed D; same core code for these stages), `bench/book_step.c`
inside `bench/run.py`'s `book` stage, one pinned core, median of 7 rounds, load average at the start beside each.
The private tuning books (private feed A, B) and private book feed E have no figures here: `book_step` stops when
the optimised DBN loop it also times refuses a book whose price span is 32,768 ticks or more (`replay_mbo_fast`
returns -2; their spans are 779,136 and 14,999,991 ticks), and with it the Aura figures of that run are lost. The
hold-out set's public books (h01-h05) have no book roles in the set file and were not measured here. The
depth-1 read of the table above was not measured again.

## 5. Port analysis of the hot loops (llvm-mca)

The repository keeps `summary.json` and the seven listings this section links in `bench/results/mca-97e4d1f/`;
`python bench/mca.py --scratch DIR --out bench/results/mca-97e4d1f` (at commit 97e4d1f) writes every listing again. It compiles the core as the Python package
builds it (`gcc -O3 -std=c11`; the AVX2 functions carry their own target attribute) and the caller's step loop as
a caller compiles it (`gcc -O2 -march=native`), cuts every innermost loop out of the assembly and runs
`llvm-mca -mcpu=znver3 --iterations=200` on it. The model treats the loop body as straight-line code with every
load an L1 hit and every branch predicted, so its figure is the loop's throughput bound, not a measurement.

| Loop | Report | Instructions per iteration | Rows per iteration | Model cycles per iteration | IPC | Bound by | Measured cycles per row |
| :--- | :--- | ---: | ---: | ---: | ---: | :--- | :--- |
| Batched apply, 8-row step, no outputs | `batched_step_avx2_noout_loop0.txt` | 70 | 8 | 16.5 | 4.23 | register dependencies (65%), store port 22% | whole groups, no outputs (`aura_replay_book_groups`) 3.6-7.1 (draft, 990ee56, load 16.5-21; B6) |
| Batched apply, 8-row step, outputs | `batched_step_avx2_out_loop0.txt` | 86 | 8 | 24.1 | 3.56 | register dependencies (82%), store port 21%, FP port 1 29% | 4.30-6.36 (table above) |
| Inline step + caller's sum of 4 bests | `inline_step_16_32_loop1.txt` | 24 | 1 | 4.83 | 4.97 | instruction count (throughput 4.0) | 4.80-6.68 (draft, c85f078, load 7.6-10.3) |
| One-row loop of `rarr_rows` (the widths the 8-row step does not take) | `batched_apply_scalar_loop0.txt` | 30 | 1 | 5.08 | 5.91 | throughput 5.0 | not measured separately |
| rANS 32-way, table with contexts | `rans_table_avx2_loop0.txt` | 168 | 32 symbols | 38.7 | 4.34 | register dependencies (81%), FP ports 1 and 2 (35%, 32%) | 3.0-4.1 per symbol (draft, a2c95a1, load 11; D2) |
| rANS 32-way, small alphabets | `rans_shuffle_avx2_loop0.txt` | 160 | 32 symbols | 36.2 | 4.42 | register dependencies (66%) | 3.0-3.4 per symbol on counts lanes (draft, a2c95a1, load 11; D2) |
| Resolve, 16 escape items | `resolve_avx2_loop5.txt` | 397 | 16 items | 95.5 | 4.16 | register dependencies (47%) | resolve stage 4.8-6.3 per item on t12 (draft, de2ba5c, load 26-31; D1) |

What it says:

- The **inline step** runs at its model: it is limited by its instructions, so the way to make it faster is fewer
  instructions per row (the levels-only form, `aura_step_levels`, is 17.3; draft, c85f078, load 7.6).
- The **batched apply** runs at about twice its model. The model leaves out the rare path (a row that empties a
  best: 0.0080 per row on t12, 0.0146 on t19, about 125 cycles each) and the branch that decides it, whose
  condition is ready only at the end of the step's chain; on this shared machine the core's sibling thread was also
  busy. These were found with counters in B6, not by the model.
- The **rANS table decoder** runs at two to three times its model per symbol. The model takes every load as an L1
  hit and lets the four register chains overlap freely; D2 traced the measured cost to the chain per register
  (gather, multiply, renormalise) and counted too few L1 misses (0.10 to 0.12 per item) for the table to be the
  limit.
- Loops not in this table: the summary (`summary.json`) lists every innermost loop the script found, with its line
  range in the function, so the choice can be checked by eye. `dec_lane_base_avx2_pass` is in the summary too; its
  innermost loops are its header parsing, which is why the per-item kernels are named separately.

## 6. Hard floors and how close Aura gets

- **Stores.** One core retired 1.49 independent 8-byte stores per cycle to L1, and 0.92 per cycle to random slots
  of a 16 KiB array (floors table, section 1). The plain apply, which is a load of an index, a load of a size and a
  store to a random slot of an L1-resident book, ran 1.9 cycles per row at load 7.6 (draft, c85f078, load 7.6;
  replay.md table) and 2.2 to 3.3 at load 14-32 (draft, variants of 4344dba, load 14-32; B6). The batched apply
  with both bests and sizes after every row runs 4.3 to 6.4 cycles; the difference is the best keeping. The
  one-by-one step with levels only is 17.3 instructions and 4.0 cycles at load 7.6 (draft, c85f078, load 7.6).
- **Bytes from RAM.** One core streamed 32 bytes per 8.44 cycles from RAM. An update book's file is 1.95 to 2.76
  bytes per update (draft, 0914d9e3, load 16-20), so at that rate fetching the file is well under one cycle per
  update against a decode of 31 to 47 cycles: decode is bound by computation, not by memory. The replay arrays are
  6 bytes per update, which is also under one cycle of fetch per update (both: arithmetic on the measured figures,
  not a measurement). When the per-row answers go to full-length arrays in RAM instead of a small reused buffer,
  the batched apply rose from 6.10 to 10.56 cycles per row on t03 (draft, 9807414, load 47; scenario 2): the stores
  of 12 bytes per row to RAM, not the apply.
- **Branches.** A mispredicted branch costs 22.4 cycles. The batched apply has 0.004 to 0.020 misses per row, the
  inline step 0.016 to 0.029, the decode to sizes 0.11 to 0.42: at 22.4 cycles each that is under half a cycle per
  row for the apply and about 2.5 to 9.5 cycles per row of decode (arithmetic, not a measurement).

The final run measures the floors again on both machines:

| Machine | `store_l1_scalar` ops/cycle | `store_rand_l1` ops/cycle | `stream_ram_read` cycles per 32 bytes | `branch_mispredict` cycles | `dep_load_l1` cycles |
| :--- | ---: | ---: | ---: | ---: | ---: |
| Ryzen 7 5800X (final run, core 2, load 15-17, 9 rounds) | 1.91 | 0.95 | 6.36 | 21.6 | 5.15 |
| EPYC 9645 server (wall ns per op, not cycles: no counters there; reduced 128 MiB buffers; load 5.5-9) | 0.157 ns per store | 0.358 ns per store | 1.15 ns | not measured | 1.57 ns |

Source: `bench/floors.py` in the final run (Ryzen, round spread 4 to 14% except `dep_load_l3`, 106%) and a
reduced copy of `bench/floors.c` on the server (first of three runs; spread 8 to 82% per cell). The Ryzen figures
in the bullets above are from earlier runs at other loads.

## 7. Both machines, every instruction set

The core picks its instruction set at run time: scalar code always, AVX2 (with BMI2, PCLMUL, FMA) and AVX-512
(F, BW, DQ, VL, VBMI) on x86-64, NEON on arm64. `AURA_ISA=scalar|avx2|avx512|neon` forces one. Every variant
writes and reads the same bytes. The AVX-512 kernels (`dec_rans_lut_avx512`, `dec_rans_shuf32_avx512` and the
others) have never been run on a machine with AVX-512 during this work; the server run is their first
measurement.

Draft, Ryzen 7 5800X: the apply, batched against one row at a time, the same core call under `AURA_ISA=avx2` and
`AURA_ISA=scalar` (draft, 86ea3b9, load 20-29, before the B6 changes; step report B3, table (c3))

| Book | AVX2, 8 rows per step: cycles (instructions, branch misses) | Scalar, one row per step: cycles (instructions, branch misses) |
| :--- | ---: | ---: |
| t12 | 7.48 (16.28, 0.0196) | 14.48 (44.05, 0.0217) |
| t03 | 5.41 (15.96, 0.0141) | 16.78 (44.04, 0.0171) |
| t19 | 5.70 (17.81, 0.0090) | 15.54 (44.66, 0.0233) |

The scalar one-row loop is now the inline step (24 instructions with the caller's sum; section 3.11).

The final run on the second machine: a shared server with an AMD EPYC 9645 (4 virtual CPUs, AVX-512), commit
0fa9639 (the file bytes of the final run; before PR #77 made the three calls for backtest logic faster), 2026-12-01, one pinned core, load average 5.5
to 9 from its own production jobs. **Wall clock only**: the server refuses hardware counters
(`perf_event_paranoid` 3), so there are no cycles or instructions here, and its memory limit kept `bench/run.py`
from running there; the programs are `bench/book_step.c` and a read loop with the same window and column choice
as `bench/run.py`. Two passes per variant (pass 1 / pass 2).

Nanoseconds per update row on t12 (3,943,331 update rows), median of 9 rounds:

| Call | scalar | AVX2 | AVX-512 |
| :--- | ---: | ---: | ---: |
| decode to the replay arrays | 21.48 / 21.97 | 8.76 / 8.69 | 10.37 / 9.16 |
| batched apply, `aura_replay_book_rows` x 4096 | 1.79 / 1.85 | 1.11 / 1.11 | 1.25 / 1.12 |
| one by one, `aura_step` + 4 bests | 1.57 / 1.55 | 1.48 / 1.49 | 1.68 / 1.47 |
| per message, `aura_replay_book_messages` x 4096 | 2.06 / 2.12 | 1.50 / 1.45 | 1.63 / 1.46 |
| changed rows, `aura_replay_book_changes` x 4096 | 4.09 / 4.13 | 1.65 / 1.65 | 1.88 / 1.66 |
| at times, an ask every message | 2.93 / 3.04 | 2.36 / 2.33 | 2.44 / 2.38 |

Reads, wall milliseconds, median of 9 runs, one thread, file bytes in RAM:

| File | Read | scalar | AVX2 | AVX-512 |
| :--- | :--- | ---: | ---: | ---: |
| t01 | full, Arrow | 62.49 / 63.15 | 32.65 / 33.21 | 34.20 / 31.56 |
| t01 | 1% window | 4.93 / 5.50 | 2.71 / 2.80 | 2.63 / 2.76 |
| t01 | one column | 17.00 / 19.21 | 8.77 / 8.61 | 9.89 / 10.80 |
| t02 | full, Arrow | 139.20 / 134.91 | 71.68 / 69.61 | 73.00 / 68.94 |
| t02 | 1% window | 8.23 / 8.55 | 5.26 / 4.33 | 5.08 / 4.31 |
| t02 | one column | 17.16 / 17.83 | 6.41 / 6.67 | 7.63 / 6.98 |
| t12 | full, Arrow | 163.65 / 170.19 | 82.75 / 80.18 | 80.42 / 79.29 |
| t12 | 1% window | 10.31 / 10.09 | 5.72 / 5.44 | 4.58 / 4.48 |
| t12 | one column | 70.17 / 72.90 | 32.68 / 32.36 | 32.30 / 35.21 |

**AVX-512 was not faster than AVX2 on this server.** The two passes of one variant differ by more than the gap
between AVX2 and AVX-512 in many rows (spread per cell 3 to 145%, median 23%); what these numbers do show is
SIMD against scalar, about 2x on the reads and 2.5x on the decode. The three files written under each of
`AURA_ISA=scalar`, `avx2` and `avx512` there were byte-identical.

## 8. Against other formats, like with like

Two things are compared, and they are never added together or set against each other across the line:

- **The compressed file.** Aura's file against the other compressed files of the same data: DBN with zstd (the file
  Databento ships), Parquet with zstd 19, tparquet at its strongest setting, Vortex, CSV.gz. Measured: size, decode
  (file bytes in RAM to each format's in-memory form), and decode plus replay in one pass.
- **The in-memory form.** Aura's replay arrays against raw (uncompressed) DBN records, which are DBN's in-memory
  form. Measured: bytes in memory per update and replay cycles per update.

A one-pass read of the Aura file is never set against raw DBN: that would compare a compressed file with an
uncompressed one.

### 8.1 The compressed file

Size of the file in bytes, the three public update books (draft, 0914d9e3, load 11-12 at start;
`bench/results/run-2026-11-30-competitors-A.json` / `-B.json`)

| Book (updates) | Aura | DBN zstd 3 | Parquet zstd 19 | tparquet | Vortex | Vortex compact | CSV.gz 6 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| t03 Bybit LTCUSDT, 500 levels (5,853,409) | 11,679,223 | 45,651,534 | 37,490,716 | 18,505,954 | 31,549,396 | 18,264,096 | 45,819,594 |
| t12 Binance AVAX-USDT, Crypto Lake (3,943,331) | 10,872,126 | 35,556,724 | 28,769,539 | 14,658,941 | 29,016,628 | 14,600,500 | 33,817,845 |
| t19 Bybit BTCUSDT, Tardis.dev (first 6,000,000) | 11,671,410 | 42,172,785 | 30,639,105 | 16,223,195 | 33,042,848 | 16,923,164 | 41,175,006 |

Decode, cycles per update from the file's bytes in RAM to the in-memory form (Aura: replay arrays; DBN zstd:
DBN records; Parquet, tparquet, Vortex: Arrow), one pinned core (draft, 0914d9e3; t03 load 20.0, t12 18.7, t19
16.2; the order-book tables of `bench/report.py`)

| Book | Aura | DBN zstd 3 | Parquet zstd 19 | tparquet | Vortex | Vortex compact | CSV.gz 6 |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| t03 | 37.40 | 229.74 | 234.17 | 203.78 | 73.47 | 151.11 | not measured |
| t12 | 41.57 | 284.53 | 154.28 | 153.27 | 35.21 | 99.02 | not measured |
| t19 | 48.48 | 206.16 | 321.06 | 205.10 | 68.51 | 118.36 | not measured |

Decode and replay in one pass, file bytes in RAM to the best bid and ask after every update, cycles per update
row (draft, 9807414; t03 load 47, t12 load 25, t19 load 29; `bench/results/run-2026-11-30-scenarios.json`,
scenario 4)

| Book | Aura, block by block | Aura, whole file then replay | DBN zstd 3, plain loop | DBN zstd 3, optimised loop |
| :--- | ---: | ---: | ---: | ---: |
| t03 | 58.31 | 61.04 | 294.05 | 291.71 |
| t12 | 55.71 | 58.20 | 314.24 | 304.54 |
| t19 | 67.08 | 71.03 | 264.22 | 252.58 |

The final run (commit 10c9a50, one pinned core, cycles per update row, median of 7 rounds; load at the start
of each file's scenarios beside it):

| Book | Aura, block by block | Aura, whole file then replay | DBN zstd 3, plain loop | DBN zstd 3, optimised loop | Load |
| :--- | ---: | ---: | ---: | ---: | ---: |
| t03 | 46.1 | 43.9 | 221.7 | 242.3 | 13.8 |
| t12 | 38.9 | 48.9 | 198.1 | 184.4 | 16.5 |
| t19 | 47.1 | 48.1 | 198.6 | 188.3 | 15.8 |
| private book feed D (hold-out) | 55.2 | 54.4 | 133.5 | 144.4 | 9.2 |

The same pass for Parquet zstd 19, tparquet, Vortex and CSV.gz (decode to Arrow, then the plain C replay) is not a
scenario of `bench/scenarios.py` and was not measured. Section 8.2 shows their decode and replay cycles separately.

A cold read from a real disk (file read from the disk with the page cache dropped, decode, replay; wall time),
where the size of the file counts:

Wall milliseconds for read + decode + replay with best bid and ask (median of 5 cold rounds; cycles per update row
in brackets), `bench/cold_read.py` in the final run. tparquet, Vortex and CSV.gz were not in the cold run.

| Book | Disk | Aura | DBN zstd 3 | DBN (raw records) | Parquet zstd 19 |
| :--- | :--- | ---: | ---: | ---: | ---: |
| t03 | NVMe | 76 (58) | 457 (350) | 298 (228) | 304 (233) |
| t12 | NVMe | 54 (62) | 316 (358) | 194 (221) | 132 (150) |
| t19 | NVMe | 97 (73) | 468 (350) | 289 (216) | 397 (297) |
| t03 | HDD | 184 (142) | 872 (668) | 2,625 (2,014) | 596 (458) |
| t12 | HDD | 127 (145) | 555 (630) | 1,122 (1,273) | 304 (346) |
| t19 | HDD | 197 (148) | 728 (540) | 2,321 (1,731) | 837 (627) |

From disk the file's size counts: raw DBN records (56 bytes per update) are the slowest on the hard disk.

### 8.2 The in-memory form

Bytes in memory per update and replay cycles per update, best bid and ask after every update (Aura: per update
row; DBN: per message into a reused buffer), one pinned core (draft, 0914d9e3; t03 load 20.0, t12 18.7, t19 16.2)

| Book | Aura replay arrays: bytes | DBN records: bytes | Aura batched: cycles (instructions, misses) | DBN plain loop | DBN optimised loop |
| :--- | ---: | ---: | ---: | ---: | ---: |
| t03 | 7.09 | 56.00 | 4.53 (12.1, 0.014) | 23.59 (38.6, 0.263) | 20.98 (66.1, 0.026) |
| t12 | 7.48 | 56.00 | 5.36 (12.7, 0.019) | 25.21 (41.4, 0.319) | 24.84 (67.0, 0.038) |
| t19 | 8.49 | 56.00 | 4.48 (12.3, 0.010) | 30.40 (50.2, 0.587) | 22.94 (66.5, 0.030) |

Aura's bytes count the rows (6.0 bytes per update), the price tables, the starting books, the clears and the
message rows. The DBN optimised loop (`replay_mbo_fast` in `bench/replay.c`) has no side branch, multiplies
instead of dividing and checks 8 records at once against the best: it cuts the branch misses 8 to 20 times and the
cycles far less (the table above); what remains is mostly the 56 bytes per update. [replay.md](replay.md) walks through why.

The final run:

| Book | Aura bytes | DBN bytes | Aura batched cycles | Aura one by one cycles | DBN plain cycles | DBN optimised cycles |
| :--- | ---: | ---: | ---: | ---: | ---: | ---: |
| t03 | 7.09 | 56.00 | 4.41 | 4.90 | 24.32 | 21.87 |
| t12 | 7.48 | 56.00 | 4.50 | 5.09 | 23.13 | 22.21 |
| t19 | 8.49 | 56.00 | 4.49 | 5.78 | 37.01 | 30.58 |
| private book feed D (hold-out) | 6.30 | 56.00 | 3.78 | 5.39 | 19.86 | 20.03 |

Same runs as section 4. On the wide snapshot tables in their book form (t07, t11, t20) the batched apply runs 4.3
to 7.0 cycles per update row against 23 to 123 for the plain DBN loop over their records.

## 9. Where Aura loses

Every case known from the measurements, plainly. The ratios are Aura's time or size over the best competitor's.

**In the final run** (one thread, files in RAM; read/access stages updated at commit `a04062d9`, load 14-37; full
tables in [benchmark-tuning.md](benchmark-tuning.md) and [benchmark-holdout.md](benchmark-holdout.md)):

- **Full reads against Vortex.** Over the 21 public files Vortex reads 1.95x as fast as Aura (2,051 against
  1,052 MB/s of Arrow data); Aura is 1.41x as fast as Parquet zstd 19 (747 MB/s) and 1.22x as fast as tparquet
  (861 MB/s). On the hold-out set Vortex is faster than Aura on all 15 files (2,691 against 1,039 MB/s; Aura is
  1.67x Parquet zstd 19 and 1.06x tparquet).
- **Full reads of wide snapshot tables and CME depth.** Over the seven public order-book files Aura beats Parquet
  zstd 19 and tparquet overall (1,029 against 775 and 830 MB/s) after the read-path fixes in `cd85aea`..`a04062d`,
  including update books t03 (321 vs 458 ms) and t19 (330 vs 801 ms), while the 25-level wide snapshot tables t07
  and t20 remain 1.24x slower than Parquet zstd 19 on one thread. On the hold-out CME depth files (h08, h09),
  Parquet zstd 19, Parquet zstd 19 tuned, tparquet, Lance and IPC zstd 19 read faster than Aura (0.41 to 0.76 of
  its time).
- **A single pass against raw DBN.** Decode plus one replay from RAM: 39 to 47 cycles per update on t03, t12, t19
  (section 8.1); the loop over raw DBN records in memory: 22 to 37 (section 8.2). Raw DBN records are 56 bytes per
  update against Aura's 2.0 to 2.8 on disk; from a disk Aura wins (section 8.1, cold rows).
- **Wide snapshot tables.** Stored as plain columns by default: t07 and t20 are 1.7x and 2.0x their size at the
  start of this work, when they were stored as books (opt-in `fold=True`).
- **Writing.** Up to 1.4 s per file, 6 to 11x the time of uncompressed Arrow IPC on the larger files; on the
  9,000-row tables 4 to 57 ms against 0.3 to 1 ms.
- **Many symbols.** Replaying 256 books message by message with the per-symbol call slows from 14.7 to 33.1 cycles
  per row on t12; the merged-stream call is not built ([replay.md](replay.md)).
- **Decode of books.** 34 to 36 cycles per update on t03 and t12, 51 to 55 on t19 and the hold-out's private book
  (over the 40-50 bar; section 4).
- **The hold-out set's weakest size**: h03 (6 M update rows) is 0.89x Parquet zstd 19, against 0.31 to 0.59x
  elsewhere in that set.
- **Equality filters and random rows.** Vortex answers an equality filter on t01 4.7x and on t19 3.9x faster.

Earlier measurements (drafts, each marked with its commit and load):

- **Random single rows.** A format that can address single values wins: 1,000 random rows took Aura 23.9, 84.3,
  61.2 and 71.5 ms on t01, t03, t12 and t07, Vortex (default) 5.2, 16.4, 9.3 and 14.4 ms, 4.6x to 6.6x faster
  (draft, 12e9f9e, load 17-20; P4D). Aura decodes every block that holds an asked row whole: a column of a block is
  one entropy stream, and a book block is replayed from its first message. 1,000 rows of a file of a few million
  touch every block. Smaller blocks gained nothing on one thread (the rows still touch nearly every block) and made
  the files 0.6% to 38% larger (bench/README.md, "Random rows and block size").
- **One-column reads of update books.** The price or quantity of an update book needs the level lane, the counts
  and, for a quantity, the replay: one column, one thread, t12 37.4 ms against Vortex 7.5 ms (5.0x), t03 64.8
  against 14.0 (4.6x), t19 78.1 against 13.3 (5.9x); Parquet zstd 19 is faster there too (17.7, 29.7 and 29.8 ms)
  (draft, 0914d9e3, load 11-12 at start). Profiled after the fix of the message list, the t12 read is at 1.16x of
  the decode of the lanes it needs: what remains is the format's choice, a ladder-coded price with a depth context,
  about 75 instructions a row to decode (draft, perf/first-losses before its merge ba769ba, load 34; P4B).
- **Full reads against Vortex.** Vortex (default) read the whole file faster on one thread on most files: over all
  21 public files Aura took 1.58x Vortex's time (trades 1.41x, quotes 1.46x, order books 1.66x); against Parquet
  zstd 19 Aura took 0.53x (draft, 0914d9e3, load 11-12 at start; summary "Full read, one thread"). Aura's files
  were 0.328x the size of Vortex default's over all files.
- **Decode of books against Vortex.** On t12 Vortex decodes to Arrow in 35.2 cycles per update against Aura's 41.6
  to the replay arrays (1.18x); on the snapshot books (opt-in book form) 19.5 to 20.9 against 36.9 to 43.3 (1.84x
  to 2.07x) (draft, 0914d9e3, load 16-24).
- **Small tables.** Planning dominates a small write: t16 (8,928 rows, 37 columns) wrote in 68-78 ms after the
  fixes of P4B, against a bar of 60 ms and Parquet zstd's 19.2 ms; t15 9.8-10.9 ms against 7.3 (draft, 15974a0,
  load 14-15). The planner's sample has a minimum of 512 rows, so a small table is planned on a larger share of its
  rows than a large one.
- **Write time against cheap codecs.** Aura wrote 181 MB/s of Arrow data over all files, against 313 for Parquet
  default (snappy), 1,841 for uncompressed Arrow IPC, 210 for ORC zstd and 159 for Vortex; it was faster than
  Parquet zstd 19 (11 MB/s) and tparquet (5 MB/s) (draft, 0914d9e3, before the write fixes of P4B; summary
  "Write").
- **Plain-form reads that got slower for size.** Where the planner took a keyed predictor or a context, the file
  got smaller and the read slower: t22 (private feed A, plain form) 21.7% smaller and 10.9% slower, private feed B
  9.4% smaller and 19.9% slower, t19 plain 12.2% smaller and 5.6% slower, t02 6.2% smaller and 12.0% slower (draft,
  9bdc2b5 against 01a8a52, load 8-15; P4F); t04 5.8% smaller for 7.2% more decode instructions, t13 2.6% for 4.7%
  (draft, 875b25e, load not recorded; P3A). All were accepted at the planner's decode rate (section 3.13).
- **One by one with three values per level.** Six values at both bests after every update, with the inline step:
  9.4 to 11.3 cycles per row median, against a bar of 7.5; 36.3 instructions per row (draft, 0f5e4f8, load 29-39;
  step report B7). The loop is bound by its instruction count; gcc spills 4 loop variables once the loop holds 5
  array pointers. The batched call with sources is 7.4 cycles for any number of values.
- **Decode above the wanted 30 cycles.** Decode to sizes is 31 to 47 cycles per update on the update books (section
  4), above the wish of 30 on every book (private feed B closest at 31.4); t12's rounds ranged up to 47.0. The
  benchmark's decode column (file bytes in RAM to the replay arrays) is 37.4 to 48.5 cycles per update on the three
  public update books (draft, 0914d9e3, load 16-20).
- **Size of one DBN mapping.** Bybit trades (t21): DBN zstd 19 is 4.3 MB against Aura's 15.3 MB. DBN's trade record
  has no field for three source columns (`exchange`, `symbol`, `id`), so the DBN file does not hold the per-trade
  id, which Aura's file does (draft, 0914d9e3, load 11 at start).
- **Depth views of deep books.** t19 at depth 64 reads 32% more instructions than the old 256-tick window did: the
  walk crosses the empty level numbers between resting levels of Bybit's deep book (draft, 3b6203d against 6704d95;
  B3 item 7). Two variants of the walk were tried and reverted. The depth views of snapshot books also stayed 10%
  to 29% above the old dedicated snapshot replay in instructions (draft, 3b6203d, load 32-36; B3).

The generated list of every file and metric in which a competitor is smaller or faster is the table "Where Aura
loses" of `bench/report.py`:

[benchmark-tuning.md](benchmark-tuning.md#where-aura-loses) (tuning set) and
[benchmark-holdout.md](benchmark-holdout.md#where-aura-loses) (hold-out set), generated from the final run.
The hold-out set was sealed until this run and is reported apart from the tuning set. Its private files are named
private book feed D and E and "owner archive candles"; the tuning set's private files are private feed A, B, C. The
replay scenarios were not run on private files or on books of more than 20 million update rows (memory of the
shared machine), and the hold-out set's public books (h01-h05) have no book roles in its set file, so they have
size and read figures but no replay figures.

## 10. Decode toward 30 cycles: what it would take

Where t12's decode to sizes stands, by stage: size lane 8.1 cycles, level lane 7.0, fused level pass 5.2, pass 1
4.6, contexts 3.3, counts 2.2, other 3.1; 33.6 in the best round (draft, e4d0a6f, load 18-21; section 4). The
options, measured or estimated (draft: the measured rows as cited in sections 3.2, 3.6 and 3.7, on 5ad7c1f to
e4d0a6f at load 11-34; rows 8 to 12 are estimates; step report D2, "The owner's trade-off table"):

| # | Option | Status | Cycles per update (t12 / t03 / t19) | Size | Write cost |
| :--- | :--- | :--- | :--- | :--- | :--- |
| 1 | 32-way coder for lanes with more than 256 symbols | built (e1b19bb, format 8) | measured -6 / 0 / 0 | t12 -0.05% | one extra encode per wide lane |
| 2 | Always the 32-way coder for wide lanes, even when the single stream is smaller | built as a decode charge (P3A, 0b7fe98) | those lanes 35 to 8 cycles per item (t08), 28-33 to 9.5 (t17) | t08 +0.10%, t17 +0.03% | less |
| 3 | Two independent lanes in one loop | built in a harness, dropped | measured +0.6 to +1.0 worse | 0 | 0 |
| 4 | Table decoder states in named registers | measured, dropped | t12 -0.1 to -0.3; private feed A +0.5 per item | 0 | 0 |
| 5 | Small slot table + frequency table (two gathers) | measured, dropped | measured +10 worse | 0 | 0 |
| 6 | Pass 1 by slot loads | built (B4) | measured 9.8 to 5.7 on t12 | 0 | 0 |
| 7 | Level rebuild and check fused | built (B4) | measured 13.2 to 5.9 on t12 | 0 | 0 |
| 8 | Direct level numbers with a shift per side per 256 rows, entropy coded | not built | estimate about -7 / similar / similar (the rebuild pass goes; the lane is still entropy decoded, 5.63 bits instead of 3.10) | +12% (t12, counted) | a shift per sub-block |
| 9 | Fixed 8-bit shifted level numbers with an escape | not built | estimate about -20 (the owner's figure): no entropy decode of the level lane and no rebuild; the check stays | +22% (99.2% of shifted offsets fit 8 bits) | small |
| 10 | Escape bits grouped by bit length | not built | estimate -1 to -3 / -1 / -1 | about 0 | a counting pass per lane |
| 11 | 16 rANS streams instead of 32 | not built | estimate 0 to +2 worse (half the independent chains) | -64 B per stream | 0 |
| 12 | Table-free coder for tiny alphabets on the level lane | not built | estimate 0 to -2; the existing table-free paths are no faster on Zen 3 | not measured | 0 |

Read in short: with rows 1, 6 and 7 built, the entropy decode itself has no measured option left that is both
faster and free in bytes. The known ways to 30 and below are format changes that cost size: about -7 cycles for
+12% file (row 8) or about -20 for +22% (row 9), both estimates. Rows 8 to 12 are estimates, not measurements.

## 11. Method

- **Machine.** AMD Ryzen 7 5800X (Zen 3, 8 cores, 16 threads, AVX2), Linux 7.2, gcc 16.2, shared with other jobs;
  the second machine of the final run is a shared server with an AMD EPYC 9645 (4 virtual CPUs, AVX-512, no
  hardware counters for user programs: wall clock only; section 7).
- **Where the data was.** Every draft number here was measured with the files in RAM (`/dev/shm`) and the page
  cache warm: the times are decode and replay, not disk. The cold-disk row of section 8.1 is the only disk number.
- **Pinning and repetition.** One pinned core; the harness picks the quietest physical core (both SMT siblings
  checked). `bench/run.py` runs 7 timed rounds after a warm-up and repeats a batch up to three times when the
  spread of its rounds is above 10%, keeping the batch with the smallest spread. `bench/book_step.py` runs 9
  rounds. Medians are reported; minimums where the text says so.
- **Counters.** `perf_event_open`, user space only (the kernel's copy of a file read from RAM is in the times, not
  in the cycle counts). Only three counters schedule together on this CPU, so each run counts cycles, instructions
  and branch misses; raw events were counted in separate runs (B6).
- **Correctness before timing.** Every format is read back and compared with the source bit for bit before it is
  timed; every replay loop is checked on every row against the batched call and a plain scan; every order book is
  checked against a naive reference book (the top 25 levels of the first 20,000 messages) before it is timed.
- **Commands.**

```bash
export AURA_BENCH_DATA=/path/to/aura-datasets
python bench/run.py --set bench/sets/public.json --out results.json --ram-dir /dev/shm/aura-bench   # sizes, reads, book columns
python bench/report.py results.json --out tables.md --svg docs/benchmark-size.svg                  # tables and the size chart
python bench/book_step.py --scratch /dev/shm/x BOOK.aura --dbn RECORDS.dbn                         # apply loops, cycles per update
python bench/scenarios.py --set bench/sets/public.json --only t12_lake_book_updates --files DIR --out scen.json --scratch DIR2 --rounds 9 --core 5
python bench/floors.py --scratch /dev/shm/x                                                        # hard floors of one core
python bench/mca.py --scratch /dev/shm/x --out bench/results/mca-<commit>                          # llvm-mca reports
```

- **The final run.** Ryzen 7 5800X, Python 3.14.8, pyarrow 26.0.1, NumPy 2.5.5, databento-dbn 0.75.0, tparquet
  1.0.0, zstandard 0.25.0, gcc 16.2.1, files in RAM (tmpfs), page cache warm. Two parts: commit 0fa9639 from
  2026-12-01 16:11 (load at start 8.1) and, for the files the first part's row check stopped, commit 10c9a50 from
  22:15 (load at start 11 to 17; both commits write the same file bytes); the hold-out files the second part's row
  check stopped were run with the harness of PR #78 (cells whose row count disagrees with Aura's are marked
  invalid). Load averages during the run were 7 to 20 on 16 threads: the machine was shared with production jobs.
  Command per set: `python bench/run.py --set <set> --out <results.json> --ram-dir <RAM folder> --archive <disk
  folder> --only <ids>`; `bench/cold_read.py` for section 8.1's cold rows. A read cell whose five runs spread over
  1.5x was timed again once (`--stages read`, load under 14); a cell still over 1.5x is marked noisy.
  Following the read-path fixes in `cd85aea`, `169cee1` and `a04062d` (no format v10 byte changes), the `read` and
  `access` stages were re-timed across all 39 archived format files on 2026-12-03 at commit `a04062d9` (`databento-dbn`
  0.76.0, same machine, load averages 14 to 37 on 16 threads, one dataset at a time in tmpfs), and the benchmark
  tables and `bench/results/run-2026-12-03-final-tuning.json` were regenerated from that run.

## 12. Blind tests: an agent that knows only the repository

Two rounds, each a fresh agent given the repository link and files it had never seen, nothing else; it was to
write each file as small as it could, read it back and report what tripped it.

| Round | Date | Agent | Files | Result | What tripped it, and what changed |
|---|---|---|---|---|---|
| 1 | 2026-12-01 | Sonnet 5.5, default effort | one day of an exchange's public spot trades (5,277,581 rows, CSV, no header line); one hour of another exchange's public order-book updates (1,028,779 rows) | both written and read back exactly, from the docs alone; by hand it beat the automatic plan by 4.9% (trades) and 21% (book updates written plain) | 13 trips: stale version numbers, undocumented predictor names, book-plan edits applied silently, unclear errors, CSV without a header line, a book file taking the update id as its time. Fixed in PR #71; `docs/planner-hints.md` written from it; planner changes followed |
| 2 | 2026-12-01 | Haiku 5.5, low effort | four public files of one day: perpetual trades (2,746,103 rows), 1 s candles (86,400 rows, no header line), order-book depth (27,610 rows), aggregated trades (457,114 rows) | all four written and read back exactly; its own tuning gained 0.13-0.52% over the automatic plan | the candle CSV has no header line and its loader took the first row as names (86,399 rows read; the `aura` CLI's `--names` / `--no-header` handle this: now shown in the README); how block size, profile and contexts interact, and whether the decode-work rate can be set (no: `profile="small"` is the only switch): now in `docs/planner-hints.md`. The trades file is 52.5 MB mostly because of a random 36-character trade id per row (about 122 random bits, a floor near 42 MB) |
