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
