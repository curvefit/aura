//! Replay arrays through the crate (`File::replay`) and the one-by-one `Step`: every row's best bid and ask
//! (number and size) against a plain scan of the book, and every message's book against the depth view.

use aura::{Batch, Column, File, Indexes, Schema, Sizes, Step, Writer};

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
