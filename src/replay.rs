//! Replay arrays (docs/replay.md): an order book decoded by the core into, per update row, the price level
//! number of the row (bids mirrored, so on both sides the best is the lowest resting number) and the level's
//! size after the row; per block the price of every number, the starting book and the snapshot clears. The
//! arrays belong to the core's result and are borrowed here as slices. [`Step`] and [`Step64`] apply them one
//! row at a time in the caller's loop, as the inline step of `aura.h` does.

use std::os::raw::{c_int, c_void};

use crate::error::{check, Error, Result};
use crate::ffi;
use crate::read::File;

/// The replay arrays of a whole book file ([`File::replay`]).
pub struct Replay {
    ptr: *mut c_void,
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
            })
        }
    }

    /// The blocks in order.
    pub fn blocks(&self) -> impl Iterator<Item = ReplayBlock<'_>> + '_ {
        (0..self.num_blocks()).filter_map(move |i| self.block(i))
    }
}

impl File {
    /// The replay arrays of every block of an order-book file (written as a book; see docs/replay.md),
    /// decoded on `threads` threads (0: automatic). The message columns are not decoded.
    pub fn replay(&self, threads: usize) -> Result<Replay> {
        let mut ptr: *mut c_void = std::ptr::null_mut();
        check(unsafe {
            ffi::aura_file_read_replay(
                self.ptr,
                0,
                self.num_blocks() as i64,
                threads.min(64) as i32,
                1 as c_int,
                0,
                &mut ptr,
            )
        })?;
        if ptr.is_null() {
            return Err(Error::from_code(ffi::AURA_ERR_NOMEM));
        }
        Ok(Replay { ptr })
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
    ($t:ident, $v:ty, $sizes:ident, $rest:expr) => {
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

            fn walk(&self, k: usize, end: usize) -> usize {
                let rest = $rest;
                (k + 1..end)
                    .find(|&j| rest(self.book[j]))
                    .unwrap_or(self.levels)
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

step_impl!(Step, u32, U32, |v: u32| v != 0);
step_impl!(Step64, i64, I64, |v: i64| v > 0);
