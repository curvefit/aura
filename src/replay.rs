//! Replay arrays (docs/replay.md): an order book decoded by the core into, per update row, the price level
//! number of the row (bids mirrored, so on both sides the best is the lowest resting number) and the level's
//! size after the row; per block the price of every number, the starting book and the snapshot clears. The
//! arrays belong to the core's result and are borrowed here as slices. [`Step`] and [`Step64`] apply them one
//! row at a time in the caller's loop, as the inline step of `aura.h` does. A book with several values per level
//! (docs/replay.md, "Several values per level") gives every value as a [`Value`]; [`StepV`] steps over it.

use std::os::raw::{c_int, c_void};

use crate::error::{check, Error, Result};
use crate::ffi;
use crate::read::File;

/// The replay arrays of a whole book file ([`File::replay`]).
pub struct Replay {
    ptr: *mut c_void,
    value_names: Vec<String>,
    not_carried: Vec<String>,
}

unsafe impl Send for Replay {}
unsafe impl Sync for Replay {}

impl Drop for Replay {
    fn drop(&mut self) {
        unsafe { ffi::aura_replay_free(self.ptr) }
    }
}

/// A block's level numbers: 16 bits when the block has at most 65,536 levels, else 32.
#[derive(Debug, Clone, Copy)]
pub enum Indexes<'a> {
    /// 16-bit numbers
    U16(&'a [u16]),
    /// 32-bit numbers
    U32(&'a [u32]),
}

/// A block's sizes (and starting book): 32 bits when every one fits, else 64.
#[derive(Debug, Clone, Copy)]
pub enum Sizes<'a> {
    /// 32-bit sizes
    U32(&'a [u32]),
    /// 64-bit sizes (a size above 0 rests)
    I64(&'a [i64]),
}

/// One value of a block of a read with several values per level: the starting book, a zero and the value
/// after every row in one piece of memory, read through a *source*: a row number (`0..rows`),
/// `k - levels - 1` for the starting value of number `k`, or -1 (nothing: an empty side, a cleared level).
#[derive(Debug, Clone, Copy)]
pub struct Value<'a> {
    /// `levels + 1 + rows` entries: the starting value by number, a 0, then the value after every row; 32 bits
    /// when every one of the block's fits, else 64.
    pub piece: Sizes<'a>,
    /// The entry of source 0 (`levels + 1`): source `s` is entry `s + origin`.
    pub origin: usize,
}

impl<'a> Value<'a> {
    /// The value at a source (0 at source -1).
    #[inline(always)]
    pub fn at(&self, source: i32) -> i64 {
        let k = (source as isize + self.origin as isize) as usize;
        match self.piece {
            Sizes::U32(v) => v[k] as i64,
            Sizes::I64(v) => v[k],
        }
    }

    /// The value after every row.
    pub fn rows(&self) -> Sizes<'a> {
        match self.piece {
            Sizes::U32(v) => Sizes::U32(&v[self.origin..]),
            Sizes::I64(v) => Sizes::I64(&v[self.origin..]),
        }
    }

    /// The starting value by number.
    pub fn start(&self) -> Sizes<'a> {
        match self.piece {
            Sizes::U32(v) => Sizes::U32(&v[..self.origin - 1]),
            Sizes::I64(v) => Sizes::I64(&v[..self.origin - 1]),
        }
    }
}

/// One block of replay arrays.
#[derive(Debug, Clone, Copy)]
pub struct ReplayBlock<'a> {
    /// The block's rows are rows `row0..row0 + rows` of the read, its groups (messages) `group0..`.
    pub row0: usize,
    /// The block's first group (message) in the read.
    pub group0: usize,
    /// Rows of every group of the block.
    pub group_rows: &'a [i64],
    /// Number `< bid_levels`: a bid; `bid_levels <= number < levels`: an ask.
    pub bid_levels: usize,
    /// The block's level count.
    pub levels: usize,
    /// The level number of every row.
    pub index: Indexes<'a>,
    /// The level's size after every row.
    pub size: Sizes<'a>,
    /// The price (stored ticks) of every number.
    pub price: &'a [i64],
    /// The book at the block's start, size by number (0: not resting).
    pub start: Sizes<'a>,
    /// Snapshot clears: after the rows of group `clear_group[k]` (within the block) the size of
    /// `clear_index[k]` becomes 0.
    pub clear_group: &'a [u32],
    /// See `clear_group`.
    pub clear_index: &'a [u32],
    /// The values per level of the read ([`Replay::value_names`]); value 0 is the size.
    pub values: usize,
    /// With two or more values: each value of the block (`None` past the last one, and for a read with one
    /// value, whose arrays are `size` and `start`).
    pub value: [Option<Value<'a>>; 8],
}

unsafe fn slice<'a, T>(p: *const T, n: usize) -> &'a [T] {
    if n == 0 || p.is_null() {
        &[]
    } else {
        std::slice::from_raw_parts(p, n)
    }
}

impl Replay {
    /// Number of blocks.
    pub fn num_blocks(&self) -> usize {
        unsafe { ffi::aura_replay_num_blocks(self.ptr) as usize }
    }

    /// Block `i` (`None` past the last one).
    pub fn block(&self, i: usize) -> Option<ReplayBlock<'_>> {
        let o = unsafe { ffi::aura_replay_block(self.ptr, i as i64) };
        if o.is_null() {
            return None;
        }
        let o = unsafe { &*o };
        let (rows, levels, clears) = (o.rows as usize, o.levels as usize, o.clears as usize);
        let gr = unsafe { ffi::aura_replay_group_rows(self.ptr) };
        unsafe {
            Some(ReplayBlock {
                row0: o.row0 as usize,
                group0: o.group0 as usize,
                group_rows: slice(gr.add(o.group0 as usize), o.groups as usize),
                bid_levels: o.bid_levels as usize,
                levels,
                index: if o.index_width == 16 {
                    Indexes::U16(slice(o.index as *const u16, rows))
                } else {
                    Indexes::U32(slice(o.index as *const u32, rows))
                },
                size: if o.size_width == 32 {
                    Sizes::U32(slice(o.size as *const u32, rows))
                } else {
                    Sizes::I64(slice(o.size as *const i64, rows))
                },
                price: slice(o.price, levels),
                start: if o.size_width == 32 {
                    Sizes::U32(slice(o.start as *const u32, levels))
                } else {
                    Sizes::I64(slice(o.start as *const i64, levels))
                },
                clear_group: slice(o.clear_group, clears),
                clear_index: slice(o.clear_index, clears),
                values: o.values as usize,
                value: std::array::from_fn(|j| {
                    if o.values < 2 || j >= o.values as usize {
                        return None;
                    }
                    // the starting book and a zero sit in front of the rows (AuraReplayBlock of aura.h)
                    let n = levels + 1 + rows;
                    let piece = if o.value_width[j] == 32 {
                        Sizes::U32(slice((o.value[j] as *const u32).sub(levels + 1), n))
                    } else {
                        Sizes::I64(slice((o.value[j] as *const i64).sub(levels + 1), n))
                    };
                    Some(Value {
                        piece,
                        origin: levels + 1,
                    })
                }),
            })
        }
    }

    /// The blocks in order.
    pub fn blocks(&self) -> impl Iterator<Item = ReplayBlock<'_>> + '_ {
        (0..self.num_blocks()).filter_map(move |i| self.block(i))
    }

    /// The column of each value per level, by name: the first is the quantity; the others are the book's
    /// further level columns that the file stores per level.
    pub fn value_names(&self) -> &[String] {
        &self.value_names
    }

    /// Level columns the arrays do not carry: the file stores them per update row, not per level (the table
    /// read has them).
    pub fn not_carried(&self) -> &[String] {
        &self.not_carried
    }
}

/// The answers of a call for backtest logic ([`ReplayBook`]; docs/replay.md, "Calls for backtest logic"): arrays
/// the caller keeps and hands to every call (they grow to the largest call and are then reused). After a call
/// they hold [`Tops::len`] tops of block [`Tops::block`]: the level number of the best bid and of the best ask
/// (`bid_levels` / `levels` of the block for an empty side) and the size at each (0 for an empty side).
#[derive(Debug, Default)]
pub struct Tops {
    len: usize,
    block: usize,
    wide: bool,
    bid_index: Vec<u32>,
    ask_index: Vec<u32>,
    bid_size: Vec<i64>,
    ask_size: Vec<i64>,
    bid_src: Vec<i32>,
    ask_src: Vec<i32>,
    row: Vec<u32>,
    group: Vec<u32>,
    row_end: Vec<i64>,
}

fn sizes(v: &[i64], n: usize, wide: bool) -> Sizes<'_> {
    if wide {
        Sizes::I64(&v[..n])
    } else {
        // the core wrote n 32-bit sizes into the front of the 64-bit array (n <= v.len())
        Sizes::U32(unsafe { std::slice::from_raw_parts(v.as_ptr() as *const u32, n) })
    }
}

impl Tops {
    /// Empty arrays.
    pub fn new() -> Self {
        Self::default()
    }

    /// The tops the last call wrote.
    pub fn len(&self) -> usize {
        self.len
    }

    /// True when the last call wrote no top.
    pub fn is_empty(&self) -> bool {
        self.len == 0
    }

    /// The block the tops belong to (their level numbers are numbers of this block).
    pub fn block(&self) -> usize {
        self.block
    }

    /// The level number of the best bid of every top.
    pub fn bid_index(&self) -> &[u32] {
        &self.bid_index[..self.len]
    }

    /// The level number of the best ask of every top.
    pub fn ask_index(&self) -> &[u32] {
        &self.ask_index[..self.len]
    }

    /// The size at the best bid: the block's width, 64 bits after [`ReplayBook::at`].
    pub fn bid_size(&self) -> Sizes<'_> {
        sizes(&self.bid_size, self.len, self.wide)
    }

    /// The size at the best ask.
    pub fn ask_size(&self) -> Sizes<'_> {
        sizes(&self.ask_size, self.len, self.wide)
    }

    /// A read with several values: the source of the best bid ([`Value::at`]); empty for one value.
    pub fn bid_src(&self) -> &[i32] {
        &self.bid_src[..self.len.min(self.bid_src.len())]
    }

    /// A read with several values: the source of the best ask.
    pub fn ask_src(&self) -> &[i32] {
        &self.ask_src[..self.len.min(self.ask_src.len())]
    }

    /// After [`ReplayBook::changes`]: the row (within the block) of every top.
    pub fn row(&self) -> &[u32] {
        &self.row[..self.len.min(self.row.len())]
    }

    /// After [`ReplayBook::changes`]: the message (group within the block) of every top's row.
    pub fn group(&self) -> &[u32] {
        &self.group[..self.len.min(self.group.len())]
    }

    /// After [`ReplayBook::messages`]: the block's rows applied after every message.
    pub fn row_end(&self) -> &[i64] {
        &self.row_end[..self.len.min(self.row_end.len())]
    }

    fn room(&mut self, n: usize, src: bool) -> ffi::AuraTops {
        for v in [
            &mut self.bid_index,
            &mut self.ask_index,
            &mut self.row,
            &mut self.group,
        ] {
            if v.len() < n {
                v.resize(n, 0);
            }
        }
        for v in [&mut self.bid_size, &mut self.ask_size, &mut self.row_end] {
            if v.len() < n {
                v.resize(n, 0);
            }
        }
        if src && self.bid_src.len() < n {
            self.bid_src.resize(n, 0);
            self.ask_src.resize(n, 0);
        }
        let null = std::ptr::null_mut();
        ffi::AuraTops {
            bid_index: self.bid_index.as_mut_ptr(),
            ask_index: self.ask_index.as_mut_ptr(),
            bid_size: self.bid_size.as_mut_ptr() as *mut c_void,
            ask_size: self.ask_size.as_mut_ptr() as *mut c_void,
            bid_src: if src { self.bid_src.as_mut_ptr() } else { null },
            ask_src: if src { self.ask_src.as_mut_ptr() } else { null },
        }
    }
}

/// The book of a [`Replay`] stepped by the core ([`Replay::book`]): the calls for backtest logic of
/// docs/replay.md. A call works inside one block and stops at its end; 0 comes back at the end of the read.
pub struct ReplayBook<'a> {
    ptr: *mut c_void,
    replay: &'a Replay,
}

impl Drop for ReplayBook<'_> {
    fn drop(&mut self) {
        unsafe { ffi::aura_replay_book_close(self.ptr) }
    }
}

impl ReplayBook<'_> {
    fn done(&self, ret: i64, len: i64, wide: bool, out: &mut Tops) -> Result<usize> {
        if ret < 0 {
            return Err(Error::from_code(ret as c_int));
        }
        let mut pos = ffi::AuraBest::default();
        check(unsafe { ffi::aura_replay_book_best(self.ptr, &mut pos) })?;
        out.len = len as usize;
        out.block = pos.block as usize;
        out.wide = wide
            || self
                .replay
                .block(out.block)
                .is_some_and(|b| matches!(b.size, Sizes::I64(_)));
        Ok(ret as usize)
    }

    fn src(&self) -> bool {
        self.replay.value_names.len() > 1
    }

    /// The top after each of the next `n` messages of the block (`aura_replay_book_messages`), with
    /// [`Tops::row_end`]. Returns the messages applied.
    pub fn messages(&mut self, n: usize, out: &mut Tops) -> Result<usize> {
        let t = out.room(n, self.src());
        let k = unsafe {
            ffi::aura_replay_book_messages(self.ptr, n as i64, &t, out.row_end.as_mut_ptr())
        };
        self.done(k, k, false, out)
    }

    /// The next `n` rows of the block: the rows after which the top differs from the top before the row
    /// (`aura_replay_book_changes`; `levels_only`: the best numbers alone), with [`Tops::row`] and
    /// [`Tops::group`]. Returns the rows applied; [`Tops::len`] is the number of rows listed.
    pub fn changes(&mut self, n: usize, levels_only: bool, out: &mut Tops) -> Result<usize> {
        let t = out.room(n, self.src());
        let mut changed = 0i64;
        let k = unsafe {
            ffi::aura_replay_book_changes(
                self.ptr,
                n as i64,
                levels_only as c_int,
                &t,
                out.row.as_mut_ptr(),
                out.group.as_mut_ptr(),
                &mut changed,
            )
        };
        self.done(k, changed, false, out)
    }

    /// The top as of each of the sorted `times`: after the last message whose time (`message_time`, one entry
    /// per message of the read) is at or before it (`aura_replay_book_at`). Answers the times the block
    /// settles and returns their count: go on with the rest of `times`. Sizes are 64-bit here.
    pub fn at(&mut self, message_time: &[i64], times: &[i64], out: &mut Tops) -> Result<usize> {
        if message_time.len() != unsafe { ffi::aura_replay_groups(self.replay.ptr) } as usize {
            return Err(Error::from_code(ffi::AURA_ERR_ARGS));
        }
        let t = out.room(times.len(), self.src());
        let k = unsafe {
            ffi::aura_replay_book_at(
                self.ptr,
                message_time.as_ptr(),
                times.as_ptr(),
                times.len() as i64,
                &t,
                std::ptr::null_mut(),
            )
        };
        self.done(k, k, true, out)
    }
}

impl Replay {
    /// A book positioned before the first row of the read, for the calls for backtest logic.
    pub fn book(&self) -> Result<ReplayBook<'_>> {
        let mut ptr: *mut c_void = std::ptr::null_mut();
        check(unsafe { ffi::aura_replay_book_open(self.ptr, &mut ptr) })?;
        Ok(ReplayBook { ptr, replay: self })
    }
}

impl File {
    /// The replay arrays of every block of an order-book file (written as a book; see docs/replay.md),
    /// decoded on `threads` threads (0: automatic), with every value per level the file stores per level. The
    /// message columns are not decoded.
    pub fn replay(&self, threads: usize) -> Result<Replay> {
        self.replay_flags(threads, 0)
    }

    /// The same with the first value per level alone (the quantity): the arrays and the work of a book that has
    /// no other value.
    pub fn replay_first_value(&self, threads: usize) -> Result<Replay> {
        self.replay_flags(threads, ffi::AURA_REPLAY_FIRST_VALUE)
    }

    fn replay_flags(&self, threads: usize, flags: u32) -> Result<Replay> {
        let mut ptr: *mut c_void = std::ptr::null_mut();
        check(unsafe {
            ffi::aura_file_read_replay(
                self.ptr,
                0,
                self.num_blocks() as i64,
                threads.min(64) as i32,
                1 as c_int,
                flags,
                &mut ptr,
            )
        })?;
        if ptr.is_null() {
            return Err(Error::from_code(ffi::AURA_ERR_NOMEM));
        }
        let schema = self.schema();
        let name = |c: usize| schema.column_name(c).to_string();
        let nv = unsafe { ffi::aura_replay_values(ptr) };
        let value_names = (0..nv)
            .map(|j| name(unsafe { ffi::aura_replay_value_column(ptr, j) } as usize))
            .collect();
        let not_carried = (0..schema.num_columns())
            .filter(|&c| unsafe { ffi::aura_replay_column_state(ptr, c as u32) } == ffi::AURA_REPLAY_COL_PER_ROW)
            .map(name)
            .collect();
        Ok(Replay {
            ptr,
            value_names,
            not_carried,
        })
    }
}

/// One row at a time over a block with 32-bit sizes (the inline step of `aura.h`, `AuraStep`): the book by
/// number, both bests and their sizes. An empty side has number `levels` on both sides (`book[levels]` stays
/// 0, so `book[bid]` and `book[ask]` are always the sizes at the bests).
#[derive(Debug, Clone)]
pub struct Step {
    /// The block's book by number (`levels + 1` sizes, the last always 0).
    pub book: Vec<u32>,
    /// The best bid's number (`levels` when there is no bid).
    pub bid: usize,
    /// The best ask's number (`levels` when there is no ask).
    pub ask: usize,
    /// The size at the best bid (0 when there is none).
    pub bid_size: u32,
    /// The size at the best ask (0 when there is none).
    pub ask_size: u32,
    /// Numbers below this are bids.
    pub bid_levels: usize,
    /// The block's level count.
    pub levels: usize,
}

/// The same for a block with 64-bit sizes (a size above 0 rests).
#[derive(Debug, Clone)]
pub struct Step64 {
    /// The block's book by number (`levels + 1` sizes, the last always 0).
    pub book: Vec<i64>,
    /// The best bid's number (`levels` when there is no bid).
    pub bid: usize,
    /// The best ask's number (`levels` when there is no ask).
    pub ask: usize,
    /// The size at the best bid (0 when there is none).
    pub bid_size: i64,
    /// The size at the best ask (0 when there is none).
    pub ask_size: i64,
    /// Numbers below this are bids.
    pub bid_levels: usize,
    /// The block's level count.
    pub levels: usize,
}

macro_rules! step_impl {
    ($t:ident, $v:ty, $sizes:ident, $rest:expr, $any8:expr) => {
        impl $t {
            /// The state at the start of block `b`, reusing `book`'s memory; `None` when the block's sizes have
            /// the other width.
            pub fn start(b: &ReplayBlock<'_>, mut book: Vec<$v>) -> Option<Self> {
                let st = match b.start {
                    Sizes::$sizes(s) => s,
                    _ => return None,
                };
                let (nb, nt) = (b.bid_levels, b.levels);
                book.clear();
                book.extend_from_slice(st);
                book.push(0);
                let rest = $rest;
                let bid = (0..nb).find(|&k| rest(book[k])).unwrap_or(nt);
                let ask = (nb..nt).find(|&k| rest(book[k])).unwrap_or(nt);
                Some(Self {
                    bid_size: book[bid],
                    ask_size: book[ask],
                    book,
                    bid,
                    ask,
                    bid_levels: nb,
                    levels: nt,
                })
            }

            #[inline(never)]
            fn walk(&self, k: usize, end: usize) -> usize {
                let rest = $rest;
                let any8: fn(&[$v]) -> bool = $any8;
                let start = k + 1;
                if start >= end {
                    return self.levels;
                }
                let s = &self.book[start..end];
                let mut i = 0usize;
                while i + 8 <= s.len() {
                    let c = &s[i..i + 8];
                    if any8(c) {
                        for (o, &v) in c.iter().enumerate() {
                            if rest(v) {
                                return start + i + o;
                            }
                        }
                    }
                    i += 8;
                }
                while i < s.len() {
                    if rest(s[i]) {
                        return start + i;
                    }
                    i += 1;
                }
                self.levels
            }

            /// Apply one row (its number and size) and keep both bests and their sizes. The number must be
            /// below `levels` (the arrays of [`File::replay`] are).
            #[inline(always)]
            pub fn step(&mut self, index: usize, size: $v) {
                let rest = $rest;
                let ask = index >= self.bid_levels;
                let cur = if ask { self.ask } else { self.bid };
                self.book[index] = size;
                if index == self.bid {
                    self.bid_size = size;
                }
                if index == self.ask {
                    self.ask_size = size;
                }
                if index < cur + (!rest(size)) as usize {
                    let b = if rest(size) {
                        index
                    } else {
                        self.walk(index, if ask { self.levels } else { self.bid_levels })
                    };
                    let q = self.book[b];
                    if ask {
                        self.ask = b;
                        self.ask_size = q;
                    } else {
                        self.bid = b;
                        self.bid_size = q;
                    }
                }
            }

            /// After the rows of a group with clears: its clear indexes set to 0, a best that emptied moved on.
            pub fn clear(&mut self, index: &[u32]) {
                let rest = $rest;
                for &k in index {
                    self.book[k as usize] = 0;
                }
                if self.bid < self.levels && !rest(self.book[self.bid]) {
                    self.bid = self.walk(self.bid, self.bid_levels);
                }
                if self.ask < self.levels && !rest(self.book[self.ask]) {
                    self.ask = self.walk(self.ask, self.levels);
                }
                self.bid_size = self.book[self.bid];
                self.ask_size = self.book[self.ask];
            }
        }
    };
}

step_impl!(Step, u32, U32, |v: u32| v != 0, |c: &[u32]| (c[0]
    | c[1]
    | c[2]
    | c[3]
    | c[4]
    | c[5]
    | c[6]
    | c[7])
    != 0);
step_impl!(Step64, i64, I64, |v: i64| v > 0, |c: &[i64]| (c[0] > 0)
    | (c[1] > 0)
    | (c[2] > 0)
    | (c[3] > 0)
    | (c[4] > 0)
    | (c[5] > 0)
    | (c[6] > 0)
    | (c[7] > 0));

/// One row at a time over a block with several values per level (the inline step of `aura.h`, `AuraStepV`). The
/// book is one source per number: a row's step is one store whatever the number of values, and value `j` at the
/// best bid is `block.value[j].at(step.bid_src)`, at the best ask `.at(step.ask_src)` (0 on an empty side, whose
/// source is -1). A level rests while its value 0 is above 0.
#[derive(Debug, Clone)]
pub struct StepV<'a> {
    /// The block's book: `levels + 1` sources by number, the last always -1.
    pub src: Vec<i32>,
    /// Value 0 of the block: what rests.
    pub size: Value<'a>,
    /// The best bid's number (`levels` when there is no bid).
    pub bid: usize,
    /// The best ask's number (`levels` when there is no ask).
    pub ask: usize,
    /// The source of the best bid's values (-1 when there is none).
    pub bid_src: i32,
    /// The source of the best ask's values (-1 when there is none).
    pub ask_src: i32,
    /// Numbers below this are bids.
    pub bid_levels: usize,
    /// The block's level count.
    pub levels: usize,
}

impl<'a> StepV<'a> {
    /// The state at the start of block `b`, reusing `src`'s memory; `None` when the read has one value per level
    /// (use [`Step`] or [`Step64`]).
    pub fn start(b: &ReplayBlock<'a>, mut src: Vec<i32>) -> Option<Self> {
        let size = b.value[0]?;
        let (nb, nt) = (b.bid_levels, b.levels);
        src.clear();
        src.extend((0..nt).map(|k| k as i32 - nt as i32 - 1));
        src.push(-1);
        let mut s = Self {
            src,
            size,
            bid: nt,
            ask: nt,
            bid_src: -1,
            ask_src: -1,
            bid_levels: nb,
            levels: nt,
        };
        s.bid = s.walk(0, nb);
        s.ask = s.walk(nb, nt);
        s.bid_src = s.src[s.bid];
        s.ask_src = s.src[s.ask];
        Some(s)
    }

    /// The first resting number in `from..end`, or `levels`.
    #[inline(never)]
    fn walk(&self, from: usize, end: usize) -> usize {
        if from >= end {
            return self.levels;
        }
        let origin = self.size.origin as isize;
        let src = &self.src[from..end];
        match self.size.piece {
            Sizes::U32(v) => {
                for (i, &s) in src.iter().enumerate() {
                    if v[(s as isize + origin) as usize] != 0 {
                        return from + i;
                    }
                }
            }
            Sizes::I64(v) => {
                for (i, &s) in src.iter().enumerate() {
                    if v[(s as isize + origin) as usize] > 0 {
                        return from + i;
                    }
                }
            }
        }
        self.levels
    }

    /// Apply row `row` of the block: its number, and whether its value 0 rests (above 0). The number must be
    /// below `levels` and the row one of the block's (the arrays of [`File::replay`] are).
    #[inline(always)]
    pub fn step(&mut self, index: usize, rests: bool, row: usize) {
        let ask = index >= self.bid_levels;
        let cur = if ask { self.ask } else { self.bid };
        self.src[index] = row as i32;
        if index == self.bid {
            self.bid_src = row as i32;
        }
        if index == self.ask {
            self.ask_src = row as i32;
        }
        if index < cur + (!rests) as usize {
            let b = if rests {
                index
            } else {
                self.walk(index + 1, if ask { self.levels } else { self.bid_levels })
            };
            if ask {
                self.ask = b;
                self.ask_src = self.src[b];
            } else {
                self.bid = b;
                self.bid_src = self.src[b];
            }
        }
    }

    /// After the rows of a group with clears: its clear indexes hold nothing, a best that emptied moved on.
    pub fn clear(&mut self, index: &[u32]) {
        for &k in index {
            self.src[k as usize] = -1;
        }
        if self.bid < self.levels && self.src[self.bid] == -1 {
            self.bid = self.walk(self.bid + 1, self.bid_levels);
        }
        if self.ask < self.levels && self.src[self.ask] == -1 {
            self.ask = self.walk(self.ask + 1, self.levels);
        }
        self.bid_src = self.src[self.bid];
        self.ask_src = self.src[self.ask];
    }
}
