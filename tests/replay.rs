//! Replay arrays through the crate (`File::replay`) and the one-by-one `Step`: every row's best bid and ask
//! (number and size) against a plain scan of the book, and every message's book against the depth view.

use aura::{Batch, Column, File, Indexes, Schema, Sizes, Step, StepV, Tops, Value, Writer};

/// A book of `n` messages with snapshot messages, empties of the best and repeated levels (a small LCG)
fn book(n: usize, seed: u64) -> File {
    let mut x = seed;
    let mut rnd = |m: u64| {
        x = x
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        (x >> 33) % m
    };
    let (mut ts, mut snap, mut nb, mut na, mut px, mut qty) =
        (vec![], vec![], vec![], vec![], vec![], vec![]);
    for m in 0..n {
        ts.push(m as i64);
        let s = m % 50 == 0;
        snap.push(s);
        let (cb, ca) = if s {
            (3, 3)
        } else {
            (rnd(3) as usize, rnd(3) as usize)
        };
        let mut lv: Vec<i64> = (0..cb)
            .map(|j| 1000 - 1 - j as i64 - if s { 0 } else { rnd(6) as i64 })
            .collect();
        lv.sort_unstable_by(|a, b| b.cmp(a));
        lv.dedup();
        let mut la: Vec<i64> = (0..ca)
            .map(|j| 1000 + j as i64 + if s { 0 } else { rnd(6) as i64 })
            .collect();
        la.sort_unstable();
        la.dedup();
        nb.push(lv.len() as i64);
        na.push(la.len() as i64);
        for p in lv.into_iter().chain(la) {
            px.push(p);
            qty.push(if s { 1 + rnd(9) as i64 } else { rnd(4) as i64 });
        }
    }
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(ts)),
            ("is_snapshot", Column::Bool(snap)),
        ],
        vec![("bids", -1, nb), ("asks", 1, na)],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: px,
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: qty,
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    let mut w = Writer::create_memory(&Schema::book(2, 0).unwrap().with_block_size(700)).unwrap();
    w.write_batch(&b).unwrap();
    File::from_bytes(w.finish_into_vec().unwrap()).unwrap()
}

#[test]
fn step_matches_a_plain_scan_and_the_depth_view() {
    for seed in 1..6u64 {
        let f = book(3000, seed);
        let r = f.replay(1).unwrap();
        let depth = f.query().depth(1).unwrap();
        let mut book_mem = Vec::new();
        let (mut rows, mut msgs, mut clears) = (0usize, 0usize, 0usize);
        assert!(r.num_blocks() > 1, "seed {seed}");
        for b in r.blocks() {
            let (ix, sz) = match (b.index, b.size) {
                (Indexes::U16(i), Sizes::U32(s)) => (i, s),
                other => panic!("seed {seed}: widths {other:?}"),
            };
            let mut s = Step::start(&b, std::mem::take(&mut book_mem)).unwrap();
            let mut plain: Vec<u32> = s.book.clone();
            let (mut row, mut ci) = (0usize, 0usize);
            for (g, &gr) in b.group_rows.iter().enumerate() {
                for _ in 0..gr {
                    s.step(ix[row] as usize, sz[row]);
                    plain[ix[row] as usize] = sz[row];
                    let pb = (0..b.bid_levels)
                        .find(|&k| plain[k] != 0)
                        .unwrap_or(b.levels);
                    let pa = (b.bid_levels..b.levels)
                        .find(|&k| plain[k] != 0)
                        .unwrap_or(b.levels);
                    assert_eq!((s.bid, s.ask), (pb, pa), "seed {seed} row {}", b.row0 + row);
                    assert_eq!(
                        (s.bid_size, s.ask_size),
                        (plain[pb], plain[pa]),
                        "seed {seed} row {}",
                        b.row0 + row
                    );
                    row += 1;
                }
                let c0 = ci;
                while ci < b.clear_group.len() && b.clear_group[ci] as usize == g {
                    plain[b.clear_index[ci] as usize] = 0;
                    ci += 1;
                }
                if ci > c0 {
                    s.clear(&b.clear_index[c0..ci]);
                    clears += ci - c0;
                }
                /* the message's best against the depth view (prices at scale 2, sizes at scale 0) */
                let m = b.group0 + g;
                let bp = if s.bid < s.levels {
                    b.price[s.bid] as f64 / 100.0
                } else {
                    f64::NAN
                };
                let ap = if s.ask < s.levels {
                    b.price[s.ask] as f64 / 100.0
                } else {
                    f64::NAN
                };
                assert!(
                    bp == depth.bid_px[m] || (bp.is_nan() && depth.bid_px[m].is_nan()),
                    "seed {seed} msg {m}"
                );
                assert!(
                    ap == depth.ask_px[m] || (ap.is_nan() && depth.ask_px[m].is_nan()),
                    "seed {seed} msg {m}"
                );
                if s.bid < s.levels {
                    assert_eq!(s.bid_size as f64, depth.bid_qty[m], "seed {seed} msg {m}");
                }
                msgs += 1;
            }
            rows += row;
            book_mem = s.book;
        }
        assert_eq!(rows, f.child_rows());
        assert_eq!(msgs, f.parent_rows());
        assert!(clears > 0, "seed {seed}: no clears");
    }
}

#[test]
fn a_block_of_the_other_width_is_refused() {
    let f = book(200, 7);
    let r = f.replay(1).unwrap();
    let b = r.block(0).unwrap();
    assert!(aura::Step64::start(&b, Vec::new()).is_none());
    assert!(r.block(r.num_blocks()).is_none());
}

/// A book of `n` messages with three values per level (quantity, an order count that is 0 at times while the
/// level rests, a second quantity past 32 bits in the first half), snapshots and removals
fn value_book(n: usize, seed: u64) -> (File, Vec<[i64; 3]>) {
    let mut x = seed;
    let mut rnd = |m: u64| {
        x = x
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        (x >> 33) % m
    };
    let (mut ts, mut snap, mut nb, mut na) = (vec![], vec![], vec![], vec![]);
    let (mut px, mut qty, mut orders, mut qty2, mut rows) =
        (vec![], vec![], vec![], vec![], vec![]);
    for m in 0..n {
        ts.push(m as i64);
        let s = m % 40 == 0;
        snap.push(s);
        let mut lv: Vec<i64> = (0..1 + rnd(3)).map(|_| 999 - rnd(7) as i64).collect();
        lv.sort_unstable_by(|a, b| b.cmp(a));
        lv.dedup();
        let mut la: Vec<i64> = (0..1 + rnd(3)).map(|_| 1001 + rnd(7) as i64).collect();
        la.sort_unstable();
        la.dedup();
        nb.push(lv.len() as i64);
        na.push(la.len() as i64);
        for p in lv.into_iter().chain(la) {
            let q = if s { 1 + rnd(9) as i64 } else { rnd(4) as i64 };
            let v = [
                q,
                rnd(3) as i64,
                if m < n / 2 {
                    (1 << 40) + rnd(100) as i64
                } else {
                    rnd(100) as i64
                },
            ];
            px.push(p);
            qty.push(v[0]);
            orders.push(v[1]);
            qty2.push(v[2]);
            rows.push(v);
        }
    }
    let fixed = |values, scale| Column::Fixed64 { values, scale };
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(ts)),
            ("is_snapshot", Column::Bool(snap)),
        ],
        vec![("bids", -1, nb), ("asks", 1, na)],
        vec![
            ("price", fixed(px, 2)),
            ("qty", fixed(qty, 0)),
            ("orders", Column::Int64(orders)),
            ("qty2", Column::Int64(qty2)),
        ],
    )
    .unwrap();
    let schema = Schema::book_with_values(2, 0, &["orders", "qty2"])
        .unwrap()
        .with_block_size(500);
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&b).unwrap();
    (
        File::from_bytes(w.finish_into_vec().unwrap()).unwrap(),
        rows,
    )
}

#[test]
fn values_step_matches_a_plain_scan_of_one_book_per_value() {
    for seed in 1..5u64 {
        let (f, want_rows) = value_book(2500, seed);
        let r = f.replay(1).unwrap();
        assert_eq!(r.value_names(), ["qty", "orders", "qty2"]);
        assert!(r.not_carried().is_empty());
        let (mut src_mem, mut row_all, mut wide, mut narrow, mut clears) =
            (Vec::new(), 0usize, 0, 0, 0);
        assert!(r.num_blocks() > 2, "seed {seed}");
        for b in r.blocks() {
            assert_eq!(b.values, 3);
            let v: Vec<Value> = (0..3).map(|j| b.value[j].unwrap()).collect();
            assert!(b.value[3].is_none());
            match v[2].piece {
                Sizes::I64(_) => wide += 1,
                Sizes::U32(_) => narrow += 1,
            }
            let ix: Vec<usize> = match b.index {
                Indexes::U16(i) => i.iter().map(|&k| k as usize).collect(),
                Indexes::U32(i) => i.iter().map(|&k| k as usize).collect(),
            };
            /* the plain scan: one book per value, from each value's starting book */
            let mut plain: Vec<[i64; 3]> = (0..b.levels)
                .map(|k| std::array::from_fn(|j| v[j].at(k as i32 - b.levels as i32 - 1)))
                .collect();
            let mut s = StepV::start(&b, std::mem::take(&mut src_mem)).unwrap();
            let (mut row, mut ci) = (0usize, 0usize);
            for (g, &gr) in b.group_rows.iter().enumerate() {
                for _ in 0..gr {
                    let now: [i64; 3] = std::array::from_fn(|j| v[j].at(row as i32));
                    assert_eq!(
                        now, want_rows[row_all],
                        "seed {seed} row {row_all}: the rows' values"
                    );
                    s.step(ix[row], now[0] > 0, row);
                    plain[ix[row]] = now;
                    let pb = (0..b.bid_levels).find(|&k| plain[k][0] > 0);
                    let pa = (b.bid_levels..b.levels).find(|&k| plain[k][0] > 0);
                    assert_eq!(
                        (s.bid, s.ask),
                        (pb.unwrap_or(b.levels), pa.unwrap_or(b.levels)),
                        "seed {seed} row {row_all}"
                    );
                    for j in 0..3 {
                        assert_eq!(
                            v[j].at(s.bid_src),
                            pb.map_or(0, |k| plain[k][j]),
                            "seed {seed} row {row_all} value {j}"
                        );
                        assert_eq!(
                            v[j].at(s.ask_src),
                            pa.map_or(0, |k| plain[k][j]),
                            "seed {seed} row {row_all} value {j}"
                        );
                    }
                    row += 1;
                    row_all += 1;
                }
                let c0 = ci;
                while ci < b.clear_group.len() && b.clear_group[ci] as usize == g {
                    plain[b.clear_index[ci] as usize] = [0; 3];
                    ci += 1;
                }
                if ci > c0 {
                    s.clear(&b.clear_index[c0..ci]);
                    clears += ci - c0;
                }
            }
            src_mem = s.src;
        }
        assert_eq!(row_all, f.child_rows());
        assert!(
            wide > 0 && narrow > 0 && clears > 0,
            "seed {seed}: {wide} wide, {narrow} narrow blocks, {clears} clears"
        );

        /* the first value alone: one value, the same index and size arrays, no sources */
        let r1 = f.replay_first_value(1).unwrap();
        assert_eq!(r1.value_names(), ["qty"]);
        for (a, b) in r1.blocks().zip(r.blocks()) {
            assert_eq!(a.values, 1);
            assert!(a.value[0].is_none() && StepV::start(&a, Vec::new()).is_none());
            assert_eq!(
                format!("{:?}{:?}{:?}", a.index, a.size, a.start),
                format!("{:?}{:?}{:?}", b.index, b.size, b.start)
            );
        }
    }
}

type Top = (u32, u32, i64, i64);

fn tops_of(out: &Tops) -> Vec<Top> {
    let wide = |s: Sizes<'_>| match s {
        Sizes::U32(v) => v.iter().map(|&x| x as i64).collect::<Vec<_>>(),
        Sizes::I64(v) => v.to_vec(),
    };
    let (q0, q1) = (wide(out.bid_size()), wide(out.ask_size()));
    (0..out.len())
        .map(|i| (out.bid_index()[i], out.ask_index()[i], q0[i], q1[i]))
        .collect()
}

/// The calls for backtest logic (`Replay::book`) against the one-by-one `Step`: the top after every message, the
/// rows that changed the top, and the top at a list of times.
#[test]
fn calls_for_backtest_logic_match_the_step() {
    for seed in 1..4u64 {
        let f = book(3000, seed);
        let r = f.replay(1).unwrap();
        let (mut bm, mut bc, mut ba) = (r.book().unwrap(), r.book().unwrap(), r.book().unwrap());
        let (mut out, mut book_mem) = (Tops::new(), Vec::new());
        let mut by_message: Vec<(usize, Top)> = Vec::new(); // (block, top) after every message of the read
        let mut first: Option<Top> = None;
        for (bi, b) in r.blocks().enumerate() {
            let (ix, sz) = match (b.index, b.size) {
                (Indexes::U16(i), Sizes::U32(s)) => (i, s),
                other => panic!("seed {seed}: widths {other:?}"),
            };
            // the Step: the top after every row (a message's last row: after its clears) and after every message
            let mut s = Step::start(&b, std::mem::take(&mut book_mem)).unwrap();
            // the calls give an empty bid side the number `bid_levels`, the step gives it `levels`
            let top = |s: &Step| {
                (
                    s.bid.min(b.bid_levels) as u32,
                    s.ask as u32,
                    s.bid_size as i64,
                    s.ask_size as i64,
                )
            };
            let start = top(&s);
            first.get_or_insert(start);
            let (mut rows, mut msgs, mut row_group, mut ends) = (vec![], vec![], vec![], vec![]);
            let (mut row, mut ci) = (0usize, 0usize);
            for (g, &gr) in b.group_rows.iter().enumerate() {
                for _ in 0..gr {
                    s.step(ix[row] as usize, sz[row]);
                    rows.push(top(&s));
                    row_group.push(g as u32);
                    row += 1;
                }
                let c0 = ci;
                while ci < b.clear_group.len() && b.clear_group[ci] as usize == g {
                    ci += 1;
                }
                if ci > c0 {
                    s.clear(&b.clear_index[c0..ci]);
                    assert!(gr > 0, "seed {seed}: a clearing message without rows");
                    *rows.last_mut().unwrap() = top(&s);
                }
                msgs.push(top(&s));
                ends.push(row as i64);
                by_message.push((bi, top(&s)));
            }
            book_mem = s.book;
            // once per message, 7 messages a call
            let (mut got, mut got_ends) = (vec![], vec![]);
            while got.len() < msgs.len() {
                let k = bm.messages(7, &mut out).unwrap();
                assert!(
                    k > 0 && k == out.len() && out.block() == bi,
                    "seed {seed} block {bi}"
                );
                got.extend(tops_of(&out));
                got_ends.extend_from_slice(out.row_end());
            }
            assert!(
                got == msgs && got_ends == ends,
                "seed {seed} block {bi}: tops per message"
            );
            // the rows that changed the top, 100 rows a call
            let (mut done, mut listed) = (0usize, 0usize);
            while done < rows.len() {
                let k = bc.changes(100, false, &mut out).unwrap();
                assert!(k > 0 && out.block() == bi, "seed {seed} block {bi}");
                let want: Vec<usize> = (done..done + k)
                    .filter(|&i| rows[i] != if i > 0 { rows[i - 1] } else { start })
                    .collect();
                let got: Vec<usize> = out.row().iter().map(|&x| x as usize).collect();
                assert_eq!(got, want, "seed {seed} block {bi}: changed rows");
                let want_tops: Vec<Top> = want.iter().map(|&i| rows[i]).collect();
                let want_groups: Vec<u32> = want.iter().map(|&i| row_group[i]).collect();
                assert!(
                    tops_of(&out) == want_tops && out.group() == want_groups,
                    "seed {seed} block {bi}"
                );
                done += k;
                listed += want.len();
            }
            assert!(
                listed > 0 && listed < rows.len(),
                "seed {seed} block {bi}: {listed} changed rows"
            );
        }
        assert_eq!(bm.messages(7, &mut out).unwrap(), 0);
        assert_eq!(bc.changes(7, true, &mut out).unwrap(), 0);
        // the top at times: message m has time 2 * m; asks every 3 from before the first to after the last
        let n = by_message.len() as i64;
        let clock: Vec<i64> = (0..n).map(|m| 2 * m).collect();
        let asks: Vec<i64> = (-2..n).flat_map(|i| [3 * i, 3 * i]).collect();
        let mut a = 0usize;
        while a < asks.len() {
            let k = ba.at(&clock, &asks[a..], &mut out).unwrap();
            assert!(
                matches!(out.bid_size(), Sizes::I64(_)),
                "sizes of at are 64-bit"
            );
            for (i, got) in tops_of(&out).into_iter().enumerate() {
                let t = asks[a + i];
                let want = if t < 0 {
                    (0, first.unwrap())
                } else {
                    by_message[(t / 2).min(n - 1) as usize]
                };
                assert_eq!(
                    (out.block(), got),
                    want,
                    "seed {seed}: ask {} at time {t}",
                    a + i
                );
            }
            a += k;
        }
        assert!(
            ba.at(&clock[1..], &asks, &mut out).is_err(),
            "a clock of the wrong length"
        );
    }
}

#[test]
fn step_sparse_gaps_chunk_boundaries_and_replay_book_width_switch() {
    use aura::Step64;

    // Build a 2-block book where Block 0 has 32-bit sizes and Block 1 has 64-bit sizes (> u32::MAX),
    // with sparse resting levels separated by exact 8-wide chunk boundary gaps (7, 8, 9, 15, 16, 17, 64, 128).
    let gaps: &[usize] = &[7, 8, 9, 15, 16, 17, 64, 128];
    let mut ts = Vec::new();
    let mut snap = Vec::new();
    let mut nb = Vec::new();
    let mut na = Vec::new();
    let mut px = Vec::new();
    let mut qty = Vec::new();

    let mut m = 0i64;
    for blk in 0..2usize {
        let base_qty: i64 = if blk == 0 { 10 } else { (1i64 << 35) + 10 };
        // Emit 35 messages per block (block_size=30 ensures 2+ blocks with different size widths).
        let mut bid_prices = Vec::new();
        let mut ask_prices = Vec::new();
        let mut p_b = 10_000i64;
        let mut p_a = 10_001i64;
        bid_prices.push(p_b);
        ask_prices.push(p_a);
        for &g in gaps {
            p_b -= (g + 1) as i64;
            p_a += (g + 1) as i64;
            bid_prices.push(p_b);
            ask_prices.push(p_a);
        }
        // Snapshot establishing all resting levels across every gap boundary
        ts.push(m);
        snap.push(true);
        nb.push(bid_prices.len() as i64);
        na.push(ask_prices.len() as i64);
        for &p in &bid_prices {
            px.push(p);
            qty.push(base_qty);
        }
        for &p in &ask_prices {
            px.push(p);
            qty.push(base_qty + 1);
        }
        m += 1;

        // Sequentially wipe each best bid & ask to force `walk()` across every exact gap length
        // (and all the way to an empty book on the last wipe), then repopulate!
        for rep in 0..3 {
            for k in 0..bid_prices.len() {
                ts.push(m);
                snap.push(false);
                nb.push(1);
                na.push(1);
                px.push(bid_prices[k]);
                qty.push(0);
                px.push(ask_prices[k]);
                qty.push(0);
                m += 1;
            }
            if rep < 2 {
                ts.push(m);
                snap.push(true);
                nb.push(bid_prices.len() as i64);
                na.push(ask_prices.len() as i64);
                for &p in &bid_prices {
                    px.push(p);
                    qty.push(base_qty + rep as i64 + 2);
                }
                for &p in &ask_prices {
                    px.push(p);
                    qty.push(base_qty + rep as i64 + 3);
                }
                m += 1;
            }
        }
    }

    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(ts)),
            ("is_snapshot", Column::Bool(snap)),
        ],
        vec![("bids", -1, nb), ("asks", 1, na)],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: px,
                    scale: 0,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: qty,
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    let mut w = Writer::create_memory(&Schema::book(0, 0).unwrap().with_block_size(30)).unwrap();
    w.write_batch(&b).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    let r = f.replay(1).unwrap();
    assert!(r.num_blocks() >= 2);

    let mut saw_32 = false;
    let mut saw_64 = false;
    let mut expected_msg_tops: Vec<(usize, u32, u32, i64, i64)> = Vec::new();
    for (bi, blk) in r.blocks().enumerate() {
        let ix: Vec<usize> = match blk.index {
            Indexes::U16(s) => s.iter().map(|&k| k as usize).collect(),
            Indexes::U32(s) => s.iter().map(|&k| k as usize).collect(),
        };
        match blk.size {
            Sizes::U32(sz) => {
                saw_32 = true;
                let mut st = Step::start(&blk, Vec::new()).unwrap();
                let mut plain = st.book.clone();
                let (mut row, mut ci) = (0usize, 0usize);
                for (g, &gr) in blk.group_rows.iter().enumerate() {
                    for _ in 0..gr {
                        st.step(ix[row], sz[row]);
                        plain[ix[row]] = sz[row];
                        let pb = (0..blk.bid_levels)
                            .find(|&k| plain[k] != 0)
                            .unwrap_or(blk.levels);
                        let pa = (blk.bid_levels..blk.levels)
                            .find(|&k| plain[k] != 0)
                            .unwrap_or(blk.levels);
                        assert_eq!(
                            (st.bid, st.ask, st.bid_size, st.ask_size),
                            (pb, pa, plain[pb], plain[pa])
                        );
                        row += 1;
                    }
                    let c0 = ci;
                    while ci < blk.clear_group.len() && blk.clear_group[ci] as usize == g {
                        plain[blk.clear_index[ci] as usize] = 0;
                        ci += 1;
                    }
                    if ci > c0 {
                        st.clear(&blk.clear_index[c0..ci]);
                    }
                    expected_msg_tops.push((
                        bi,
                        if st.bid < blk.levels {
                            st.bid as u32
                        } else {
                            blk.bid_levels as u32
                        },
                        st.ask as u32,
                        st.bid_size as i64,
                        st.ask_size as i64,
                    ));
                }
            }
            Sizes::I64(sz) => {
                saw_64 = true;
                let mut st = Step64::start(&blk, Vec::new()).unwrap();
                let mut plain = st.book.clone();
                let (mut row, mut ci) = (0usize, 0usize);
                for (g, &gr) in blk.group_rows.iter().enumerate() {
                    for _ in 0..gr {
                        st.step(ix[row], sz[row]);
                        plain[ix[row]] = sz[row];
                        let pb = (0..blk.bid_levels)
                            .find(|&k| plain[k] > 0)
                            .unwrap_or(blk.levels);
                        let pa = (blk.bid_levels..blk.levels)
                            .find(|&k| plain[k] > 0)
                            .unwrap_or(blk.levels);
                        assert_eq!(
                            (st.bid, st.ask, st.bid_size, st.ask_size),
                            (pb, pa, plain[pb], plain[pa])
                        );
                        row += 1;
                    }
                    let c0 = ci;
                    while ci < blk.clear_group.len() && blk.clear_group[ci] as usize == g {
                        plain[blk.clear_index[ci] as usize] = 0;
                        ci += 1;
                    }
                    if ci > c0 {
                        st.clear(&blk.clear_index[c0..ci]);
                    }
                    expected_msg_tops.push((
                        bi,
                        if st.bid < blk.levels {
                            st.bid as u32
                        } else {
                            blk.bid_levels as u32
                        },
                        st.ask as u32,
                        st.bid_size,
                        st.ask_size,
                    ));
                }
            }
        }
    }
    assert!(
        saw_32 && saw_64,
        "test must cover both 32-bit and 64-bit size blocks"
    );

    // Verify ReplayBook switches `out.wide` cleanly across 32-bit -> 64-bit block transitions.
    let mut rb = r.book().unwrap();
    let mut tops = Tops::new();
    let mut msg_i = 0usize;
    let mut rb_saw_32 = false;
    let mut rb_saw_64 = false;
    loop {
        let k = rb.messages(5, &mut tops).unwrap();
        if k == 0 {
            break;
        }
        let bs: Vec<i64> = match tops.bid_size() {
            Sizes::U32(s) => {
                rb_saw_32 = true;
                s.iter().map(|&v| v as i64).collect()
            }
            Sizes::I64(s) => {
                rb_saw_64 = true;
                s.to_vec()
            }
        };
        let asz: Vec<i64> = match tops.ask_size() {
            Sizes::U32(s) => s.iter().map(|&v| v as i64).collect(),
            Sizes::I64(s) => s.to_vec(),
        };
        for j in 0..k {
            assert_eq!(
                (
                    tops.block(),
                    tops.bid_index()[j],
                    tops.ask_index()[j],
                    bs[j],
                    asz[j]
                ),
                expected_msg_tops[msg_i],
                "ReplayBook mismatch at msg {msg_i}"
            );
            msg_i += 1;
        }
    }
    assert_eq!(msg_i, expected_msg_tops.len());
    assert!(
        rb_saw_32 && rb_saw_64,
        "ReplayBook must observe both 32-bit and 64-bit widths"
    );
}

#[test]
fn stepv_sparse_gaps_width_switch_and_step64_negative_values() {
    use aura::Step64;

    // 1. Multi-block StepV book with sparse gaps across exact 8-wide boundaries (7,8,9,15,16,17,64,128)
    //    AND 32-bit -> 64-bit size width transition across blocks.
    let gaps: &[usize] = &[7, 8, 9, 15, 16, 17, 64, 128];
    let (mut ts, mut snap, mut nb, mut na) = (vec![], vec![], vec![], vec![]);
    let (mut px, mut qty, mut orders) = (vec![], vec![], vec![]);
    let mut m = 0i64;
    for blk in 0..2usize {
        let base_qty: i64 = if blk == 0 { 10 } else { (1i64 << 35) + 10 };
        let mut bid_prices = vec![10_000i64];
        let mut ask_prices = vec![10_001i64];
        for &g in gaps {
            bid_prices.push(*bid_prices.last().unwrap() - (g + 1) as i64);
            ask_prices.push(*ask_prices.last().unwrap() + (g + 1) as i64);
        }
        ts.push(m);
        snap.push(true);
        nb.push(bid_prices.len() as i64);
        na.push(ask_prices.len() as i64);
        for (idx, &p) in bid_prices.iter().enumerate() {
            px.push(p);
            qty.push(base_qty + idx as i64);
            orders.push(1 + idx as i64);
        }
        for (idx, &p) in ask_prices.iter().enumerate() {
            px.push(p);
            qty.push(base_qty + 100 + idx as i64);
            orders.push(10 + idx as i64);
        }
        m += 1;

        for rep in 0..3 {
            for k in 0..bid_prices.len() {
                ts.push(m);
                snap.push(false);
                nb.push(1);
                na.push(1);
                px.push(bid_prices[k]);
                qty.push(0);
                orders.push(0);
                px.push(ask_prices[k]);
                qty.push(0);
                orders.push(0);
                m += 1;
            }
            if rep < 2 {
                ts.push(m);
                snap.push(true);
                nb.push(bid_prices.len() as i64);
                na.push(ask_prices.len() as i64);
                for (idx, &p) in bid_prices.iter().enumerate() {
                    px.push(p);
                    qty.push(base_qty + 20 + idx as i64);
                    orders.push(2 + idx as i64);
                }
                for (idx, &p) in ask_prices.iter().enumerate() {
                    px.push(p);
                    qty.push(base_qty + 120 + idx as i64);
                    orders.push(12 + idx as i64);
                }
                m += 1;
            }
        }
    }
    let batch = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(ts)),
            ("is_snapshot", Column::Bool(snap)),
        ],
        vec![("bids", -1, nb), ("asks", 1, na)],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: px,
                    scale: 0,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: qty,
                    scale: 0,
                },
            ),
            ("orders", Column::Int64(orders)),
        ],
    )
    .unwrap();
    let schema = Schema::book_with_values(0, 0, &["orders"])
        .unwrap()
        .with_block_size(25);
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&batch).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    let r = f.replay(1).unwrap();
    assert!(r.num_blocks() >= 2);
    let (mut saw_u32, mut saw_i64) = (false, false);
    for blk in r.blocks() {
        let v0 = blk.value[0].unwrap();
        let v1 = blk.value[1].unwrap();
        match v0.piece {
            Sizes::U32(_) => saw_u32 = true,
            Sizes::I64(_) => saw_i64 = true,
        }
        let ix: Vec<usize> = match blk.index {
            Indexes::U16(s) => s.iter().map(|&k| k as usize).collect(),
            Indexes::U32(s) => s.iter().map(|&k| k as usize).collect(),
        };
        let mut st = StepV::start(&blk, Vec::new()).unwrap();
        let mut plain: Vec<[i64; 2]> = (0..blk.levels)
            .map(|k| {
                let s0 = k as i32 - blk.levels as i32 - 1;
                [v0.at(s0), v1.at(s0)]
            })
            .collect();
        let (mut row, mut ci) = (0usize, 0usize);
        for (g, &gr) in blk.group_rows.iter().enumerate() {
            for _ in 0..gr {
                let q = v0.at(row as i32);
                let o = v1.at(row as i32);
                st.step(ix[row], q > 0, row);
                plain[ix[row]] = [q, o];
                let pb = (0..blk.bid_levels)
                    .find(|&k| plain[k][0] > 0)
                    .unwrap_or(blk.levels);
                let pa = (blk.bid_levels..blk.levels)
                    .find(|&k| plain[k][0] > 0)
                    .unwrap_or(blk.levels);
                assert_eq!((st.bid, st.ask), (pb, pa));
                let want_bq = if pb < blk.levels { plain[pb][0] } else { 0 };
                let want_aq = if pa < blk.levels { plain[pa][0] } else { 0 };
                assert_eq!((v0.at(st.bid_src), v0.at(st.ask_src)), (want_bq, want_aq));
                row += 1;
            }
            let c0 = ci;
            while ci < blk.clear_group.len() && blk.clear_group[ci] as usize == g {
                plain[blk.clear_index[ci] as usize] = [0, 0];
                ci += 1;
            }
            if ci > c0 {
                st.clear(&blk.clear_index[c0..ci]);
            }
        }
    }
    assert!(
        saw_u32 && saw_i64,
        "StepV test must cover both Sizes::U32 and Sizes::I64 blocks"
    );

    // 2. Direct Step64 negative-i64 walk trap: negative values (<= 0) MUST NOT be treated as resting
    //    at any lane inside an 8-wide chunk or in the tail.
    let bid_levels = 27usize; // 27 = 3*8 + 3 tail
    let levels = 54usize;
    let mut book = vec![0i64; levels + 1];
    // Populate bids with negative values in every chunk and tail, with only index 0 and index 25 resting (> 0).
    for (k, slot) in book.iter_mut().enumerate().take(bid_levels).skip(1) {
        *slot = match k % 4 {
            0 => -1,
            1 => i64::MIN,
            2 => -999_999,
            _ => 0,
        };
    }
    book[0] = 50;
    book[25] = 77;
    // Populate asks with negative values everywhere (no resting ask after index bid_levels is wiped).
    for (k, slot) in book.iter_mut().enumerate().take(levels).skip(bid_levels) {
        *slot = -((k as i64) + 1);
    }
    book[bid_levels] = 100;

    let mut st64 = Step64 {
        book,
        bid: 0,
        ask: bid_levels,
        bid_size: 50,
        ask_size: 100,
        bid_levels,
        levels,
    };
    // Wiping bid 0 with negative size (-5) must walk past all negative chunks to bid 25 (size 77).
    st64.step(0, -5);
    assert_eq!((st64.bid, st64.bid_size), (25, 77));
    // Wiping bid 25 with 0 must skip trailing negative index 26 and reach empty sentinel `levels`.
    st64.step(25, 0);
    assert_eq!((st64.bid, st64.bid_size), (levels, 0));
    // Wiping ask `bid_levels` must skip all negative asks and reach empty sentinel `levels`.
    st64.step(bid_levels, i64::MIN);
    assert_eq!((st64.ask, st64.ask_size), (levels, 0));
}
