//! Order books written through the core's book input (docs/SPEC.md 7.9): roles stated or found by the core, the
//! same book whichever of them were stated when the core finds the same ones (the bytes differ only in the found
//! bits `info` reports), an error naming what to state when it cannot decide them.

use aura::{Batch, Book, Column, File, SideValue, WriteOptions};

/// A small book of level updates: per message one bid and one ask row, bids at 100 - k, asks at 101 + k
fn updates(n: usize) -> Batch {
    let mut ts = Vec::new();
    let mut side = Vec::new();
    let mut px = Vec::new();
    let mut qty = Vec::new();
    for m in 0..n as i64 {
        for s in 0..2i64 {
            ts.push(1_000 + m / 3);
            side.push(if s == 0 { "bid" } else { "ask" });
            px.push(if s == 0 {
                10_000 - (m % 5) * 25
            } else {
                10_100 + (m % 7) * 25
            });
            qty.push(((m * 7 + s) % 9 + 1) as f64 * 0.5);
        }
    }
    Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("side", Column::strings(side)),
        ("price", Column::Int64(px)),
        ("qty", Column::raw_f64(qty)),
    ])
    .unwrap()
}

fn write(b: &Batch, o: &WriteOptions) -> Vec<u8> {
    aura::write_to_vec_with(b, o).unwrap()
}

#[test]
fn stated_and_found_roles_give_the_same_book() {
    let b = updates(500);
    let stated = write(
        &b,
        &WriteOptions::new().time_column("ts").book(
            Book::new()
                .side("side")
                .price("price")
                .qty("qty")
                .no_snapshot(),
        ),
    );
    let found = write(&b, &WriteOptions::new().book(Book::new()));
    let (fs, ff) = (
        File::from_bytes(stated.clone()).unwrap(),
        File::from_bytes(found.clone()).unwrap(),
    );
    // the files differ only in the found bits, which the plan text after the notes area spells out
    assert_eq!(
        stated.len() - fs.plan().unwrap().len(),
        found.len() - ff.plan().unwrap().len(),
        "the core finds the roles that were stated"
    );
    let roles = |p: String| {
        p.replace(",found", "")
            .replace(" book_flags=no_snapshot", "")
    };
    assert_eq!(roles(fs.plan().unwrap()), roles(ff.plan().unwrap()));
    assert_eq!(
        format!(
            "{:?}",
            fs.query()
                .finish()
                .unwrap()
                .column("price")
                .unwrap()
                .as_i64()
        ),
        format!(
            "{:?}",
            ff.query()
                .finish()
                .unwrap()
                .column("price")
                .unwrap()
                .as_i64()
        )
    );
    let bits = |v: Vec<f64>| v.into_iter().map(f64::to_bits).collect::<Vec<_>>();
    assert_eq!(
        bits(fs.query().depth(3).unwrap().ask_px),
        bits(ff.query().depth(3).unwrap().ask_px)
    );
    let roles = |f: &File| {
        f.book_roles()
            .into_iter()
            .map(|(r, h)| format!("{r}: {h}"))
            .collect::<Vec<_>>()
    };
    assert_eq!(
        roles(&fs),
        [
            "time: 'ts' stated",
            "side: 'side' stated",
            "price: 'price' stated",
            "quantity: 'qty' stated",
            "snapshot flag: none stated"
        ]
    );
    assert_eq!(
        roles(&ff),
        [
            "time: 'ts' found",
            "side: 'side' found",
            "price: 'price' found",
            "quantity: 'qty' found",
            "snapshot flag: none found"
        ]
    );
    let values = write(
        &b,
        &WriteOptions::new().book(
            Book::new()
                .side("side")
                .side_values(SideValue::Text("bid".into()), SideValue::Text("ask".into())),
        ),
    );
    let fv = File::from_bytes(values.clone()).unwrap();
    assert_eq!(
        stated.len() - fs.plan().unwrap().len(),
        values.len() - fv.plan().unwrap().len(),
        "the same book; only the found bits differ (the plan text spells them)"
    );
    let f = File::from_bytes(stated).unwrap();
    assert_eq!(f.schema().num_groups(), 2, "a two-sided book");
    let top = f.query().depth(1).unwrap();
    assert_eq!(top.bid_px[0], 10_000.0);
    assert_eq!(top.ask_px[0], 10_100.0);
}

#[test]
fn a_table_without_a_book_is_written_as_it_is_or_refused_as_a_book() {
    let b = Batch::new(vec![
        ("a", Column::Int64((0..100).collect())),
        (
            "b",
            Column::raw_f64((0..100).map(|i| i as f64 * 0.25).collect()),
        ),
    ])
    .unwrap();
    let plain = File::from_bytes(write(&b, &WriteOptions::new())).unwrap();
    assert_eq!(
        plain.schema().num_groups(),
        0,
        "a plain write never guesses a book"
    );
    // a book asked for whose roles nothing decides: an error naming what to state, never a plain table
    let e = aura::write_to_vec_with(&b, &WriteOptions::new().book(Book::new())).unwrap_err();
    assert!(e.to_string().contains("state "), "{e}");
    // a stated role the table cannot fill is an error with the reason
    let e =
        aura::write_to_vec_with(&b, &WriteOptions::new().book(Book::new().side("a"))).unwrap_err();
    assert!(e.to_string().contains("state "), "{e}");
}

#[test]
fn wide_snapshot_tables_fold_only_when_asked() {
    let mut cols = vec![("ts".to_string(), Column::Int64((0..50).collect()))];
    for s in ["bid", "ask"] {
        for k in 0..3i64 {
            let p: Vec<i64> = (0..50)
                .map(|i| {
                    if s == "bid" {
                        1_000 - k - i % 3
                    } else {
                        1_001 + k + i % 3
                    }
                })
                .collect();
            cols.push((format!("{s}_{k}_price"), Column::Int64(p)));
            cols.push((
                format!("{s}_{k}_size"),
                Column::Int64((0..50).map(|i| 1 + (i + k) % 4).collect()),
            ));
        }
    }
    let b = Batch::new(cols).unwrap();
    let plain = File::from_bytes(write(&b, &WriteOptions::new())).unwrap();
    assert_eq!(plain.schema().num_groups(), 0, "plain columns by default");
    let folded = File::from_bytes(write(&b, &WriteOptions::new().fold_snapshots())).unwrap();
    assert_eq!(folded.schema().num_groups(), 2);
    // the opt-in on a table that is not a wide snapshot table: an error, never a plain table
    let e =
        aura::write_to_vec_with(&updates(10), &WriteOptions::new().fold_snapshots()).unwrap_err();
    assert!(e.to_string().contains("wide snapshot table"), "{e}");
    assert_eq!(folded.query().depth(1).unwrap().bid_px[0], 1_000.0);
}

/// A row filter on a book written through the book input (the levels view Rust reads books in: message columns
/// filter messages, with their levels): the same messages and levels as a brute-force filter of the whole read
#[test]
fn a_filter_on_a_book_keeps_whole_messages() {
    let b = updates(800);
    let bytes = write(&b, &WriteOptions::new().book(Book::new()));
    let f = File::from_bytes(bytes).unwrap();
    let all = f.query().finish().unwrap();
    let ts = all.column("ts").unwrap().as_i64().unwrap().to_vec();
    let px = all.column("price").unwrap().as_i64().unwrap().to_vec();
    let want_ts: Vec<i64> = vec![1_005, 1_010, 1_100, 9_999];
    let got = f.query().filter("ts", want_ts.clone()).finish().unwrap();
    let keep: Vec<bool> = ts.iter().map(|t| want_ts.contains(t)).collect();
    let exp_ts: Vec<i64> = ts
        .iter()
        .zip(&keep)
        .filter(|(_, &k)| k)
        .map(|(t, _)| *t)
        .collect();
    assert_eq!(got.column("ts").unwrap().as_i64().unwrap(), &exp_ts[..]);
    // the level rows of the kept messages, in order
    let counts: Vec<usize> = (0..all.parent_rows())
        .map(|m| all.groups().iter().map(|g| g.counts()[m] as usize).sum())
        .collect();
    let mut exp_px = Vec::new();
    let mut at = 0;
    for (m, c) in counts.iter().enumerate() {
        if keep[m] {
            exp_px.extend_from_slice(&px[at..at + c]);
        }
        at += c;
    }
    assert_eq!(got.column("price").unwrap().as_i64().unwrap(), &exp_px[..]);
    assert!(!exp_ts.is_empty() && exp_ts.len() < ts.len());
}

/// Messages `m0 .. m1` of a book: per message one or two bids and one ask, a sequence number per message, an order
/// count per level
fn stream_part(m0: usize, m1: usize) -> Batch {
    let (mut ts, mut side, mut px, mut qty, mut seq, mut orders) = (
        Vec::new(),
        Vec::new(),
        Vec::new(),
        Vec::new(),
        Vec::new(),
        Vec::new(),
    );
    for m in m0 as i64..m1 as i64 {
        let nb = 1 + m % 2;
        for s in 0..nb + 1 {
            let ask = s == nb;
            ts.push(1_000 + m / 3);
            side.push(if ask { "ask" } else { "bid" });
            px.push(if ask {
                10_100 + (m % 7) * 25
            } else {
                10_000 - ((m + s) % 5) * 25
            });
            qty.push((m * 7 + s) % 9);
            seq.push(m);
            orders.push((m + s) % 4 + 1);
        }
    }
    Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("side", Column::strings(side)),
        ("price", Column::Int64(px)),
        ("qty", Column::Int64(qty)),
        ("seq", Column::Int64(seq)),
        ("orders", Column::Int64(orders)),
    ])
    .unwrap()
}

#[test]
fn a_book_with_every_role_stated_streams_the_same_bytes_from_any_batches() {
    let opts = WriteOptions::new().time_column("ts").block_size(512).book(
        Book::new()
            .side("side")
            .price("price")
            .qty("qty")
            .no_snapshot()
            .message_column("seq")
            .level_column("orders"),
    );
    let n = 40_000; // 100,000 rows: more than the rows the plan is made from
    let write = |cuts: &[usize]| {
        let mut w = aura::Writer::open_memory(&opts).unwrap();
        let mut prev = 0;
        for &c in cuts.iter().chain([n].iter()) {
            w.write_batch(&stream_part(prev, c)).unwrap();
            prev = c;
        }
        w.finish_into_vec().unwrap()
    };
    let whole = write(&[]);
    assert_eq!(write(&[1, 2, 3, 17_000, 33_333]), whole);
    assert_eq!(write(&[20_000, 20_001]), whole);
    let f = File::from_bytes(whole).unwrap();
    let t = f.query().finish().unwrap(); // the levels view: message columns once per message
    let want = stream_part(0, n);
    for c in ["price", "qty", "orders"] {
        assert_eq!(
            t.column(c).unwrap().as_i64(),
            want.column(c).unwrap().as_i64(),
            "{c}"
        );
    }
    let msgs: Vec<i64> = (0..n as i64).collect();
    let ts: Vec<i64> = msgs.iter().map(|m| 1_000 + m / 3).collect();
    assert_eq!(t.column("seq").unwrap().as_i64().unwrap(), &msgs[..]);
    assert_eq!(t.column("ts").unwrap().as_i64().unwrap(), &ts[..]);
}

#[test]
fn the_book_preset_takes_message_columns() {
    use aura::{Col, Schema, Writer};
    let schema = Schema::book_with_columns(0, 0, vec![Col::seq("update_id")], &["orders"])
        .unwrap()
        .with_block_size(64);
    let names: Vec<_> = schema.columns().into_iter().map(|c| c.name).collect();
    assert_eq!(
        names,
        ["ts", "is_snapshot", "update_id", "price", "qty", "orders"]
    );
    let (mut ts, mut snap, mut uid, mut nb, mut na) = (vec![], vec![], vec![], vec![], vec![]);
    let (mut px, mut qty, mut orders) = (vec![], vec![], vec![]);
    for m in 0..300i64 {
        ts.push(m * 10);
        snap.push(m == 0);
        uid.push(1_000_000 + 3 * m);
        // a message without levels every 50 messages: the preset stores it as it is
        let (b, a) = if m % 50 == 7 { (0, 0) } else { (1, 1) };
        nb.push(b);
        na.push(a);
        for k in 0..b + a {
            let ask = k >= b;
            px.push(if ask { 101 + m % 3 } else { 99 - m % 3 });
            qty.push(1 + (m + k) % 5);
            orders.push(1 + k);
        }
    }
    let batch = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(ts)),
            ("is_snapshot", Column::Bool(snap)),
            ("update_id", Column::Int64(uid.clone())),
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
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&batch).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    let r = f.query().columns(&["update_id"]).finish().unwrap();
    assert_eq!(r.column("update_id").unwrap().as_i64().unwrap(), &uid[..]);
    let d = f.query().depth(1).unwrap();
    assert_eq!(d.bid_px.len(), 300);
    assert_eq!((d.bid_px[0], d.ask_px[0]), (99.0, 101.0));
    assert!(Schema::book_with_columns(0, 0, vec![Col::int("x").child()], &[]).is_err());
}

#[test]
fn a_gap_clears_the_book_and_leaves_it_unknown_until_a_snapshot() {
    // messages: 1 snapshot, 2 update, 3 the first after a gap, 4 update, 5 snapshot, 6 update
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 1, 2, 3, 4, 5, 5, 6])),
        (
            "side",
            Column::strings(vec!["bid", "ask", "bid", "bid", "ask", "bid", "ask", "ask"]),
        ),
        (
            "price",
            Column::Int64(vec![90, 110, 80, 85, 105, 95, 100, 102]),
        ),
        ("qty", Column::Int64(vec![1, 1, 2, 4, 4, 3, 3, 1])),
        (
            "is_snapshot",
            Column::Bool(vec![true, true, false, false, false, true, true, false]),
        ),
        (
            "gap",
            Column::Bool(vec![false, false, false, true, false, false, false, false]),
        ),
    ])
    .unwrap();
    let opts = WriteOptions::new().time_column("ts").book(
        Book::new()
            .side("side")
            .price("price")
            .qty("qty")
            .snapshot("is_snapshot")
            .gap("gap"),
    );
    let bytes = write(&b, &opts);
    assert_eq!(bytes[4], 12, "a book with gaps is Format 1.1");
    let f = File::from_bytes(bytes).unwrap();
    let d = f.query().depth(1).unwrap();
    assert_eq!(
        d.book_unknown,
        [false, false, true, true, false, false],
        "unknown from the gap to the snapshot"
    );
    assert_eq!(d.bid_px[1], 90.0);
    assert!(d.bid_px[2].is_nan() && d.bid_px[3].is_nan() && d.ask_px[3].is_nan());
    assert_eq!((d.bid_px[4], d.ask_px[4]), (95.0, 100.0));
    // a book without a gap column has no flags
    let plain =
        File::from_bytes(write(&updates(10), &WriteOptions::new().book(Book::new()))).unwrap();
    assert!(plain.query().depth(1).unwrap().book_unknown.is_empty());
}

#[test]
fn a_gap_with_nullable_level_and_message_columns_round_trips() {
    // Messages: 0 gap+delta (unknown), 1 snapshot (known), 2 gap right after snapshot (unknown),
    // 3 delta (unknown), 4 snapshot (known), 5 gap on last message (unknown).
    let n_msgs = 6usize;
    let mut ts = Vec::new();
    let mut side = Vec::new();
    let mut price = Vec::new();
    let mut qty = Vec::new();
    let mut is_snapshot = Vec::new();
    let mut gap = Vec::new();
    let mut seq = Vec::new();
    let mut seq_null = Vec::new();
    let mut count = Vec::new();
    let mut count_null = Vec::new();
    let mut all_null = Vec::new();
    let mut all_null_mask = Vec::new();
    for m in 0..n_msgs {
        for (s, p) in [(0i64, 100 - (m as i64 % 3)), (1i64, 101 + (m as i64 % 3))] {
            ts.push(1000 + m as i64);
            side.push(s);
            price.push(p);
            qty.push(5 + m as i64);
            is_snapshot.push(m == 1 || m == 4);
            gap.push(m == 0 || m == 2 || m == 5);
            seq.push(m as i64);
            seq_null.push(u8::from(m % 2 == 1));
            count.push((m as i64) * 10 + s);
            count_null.push(u8::from((m + s as usize) % 2 == 0));
            all_null.push(0i64);
            all_null_mask.push(1u8);
        }
    }
    let msg_seq: Vec<i64> = (0..n_msgs as i64).collect();
    let msg_seq_null: Vec<u8> = (0..n_msgs).map(|m| u8::from(m % 2 == 1)).collect();
    let total_rows = ts.len();
    let make_batch = |lo: usize, hi: usize| {
        Batch::new(vec![
            ("ts", Column::Int64(ts[lo..hi].to_vec())),
            ("side", Column::Int64(side[lo..hi].to_vec())),
            ("price", Column::Int64(price[lo..hi].to_vec())),
            ("qty", Column::Int64(qty[lo..hi].to_vec())),
            ("is_snapshot", Column::Bool(is_snapshot[lo..hi].to_vec())),
            ("gap", Column::Bool(gap[lo..hi].to_vec())),
            ("seq", Column::Int64(seq[lo..hi].to_vec())),
            ("count", Column::Int64(count[lo..hi].to_vec())),
            ("all_null", Column::Int64(all_null[lo..hi].to_vec())),
        ])
        .unwrap()
        .with_nulls("seq", seq_null[lo..hi].to_vec())
        .unwrap()
        .with_nulls("count", count_null[lo..hi].to_vec())
        .unwrap()
        .with_nulls("all_null", all_null_mask[lo..hi].to_vec())
        .unwrap()
    };
    let batch = make_batch(0, total_rows);

    // Streamed (every role stated, including all-null and partly-null level columns and nullable message column)
    let streamed_opts = WriteOptions::new().time_column("ts").book(
        Book::new()
            .side("side")
            .side_values(SideValue::Int(0), SideValue::Int(1))
            .price("price")
            .qty("qty")
            .snapshot("is_snapshot")
            .gap("gap")
            .message_column("seq")
            .level_column("count")
            .level_column("all_null"),
    );
    // Held (level columns not all stated; partly-null `count` still sits at inner slot t->n)
    let held_opts = WriteOptions::new().time_column("ts").book(
        Book::new()
            .side("side")
            .side_values(SideValue::Int(0), SideValue::Int(1))
            .price("price")
            .qty("qty")
            .snapshot("is_snapshot")
            .gap("gap"),
    );

    // Also stream through Writer::open_memory in multiple batches (splitting messages)
    let mut w = aura::Writer::open_memory(&streamed_opts).unwrap();
    w.write_batch(&make_batch(0, 5)).unwrap();
    w.write_batch(&make_batch(5, total_rows)).unwrap();
    let multi_batch_bytes = w.finish_into_vec().unwrap();
    let single_streamed = write(&batch, &streamed_opts);
    assert_eq!(multi_batch_bytes, single_streamed);

    for (label, bytes, all_null_is_level) in [
        ("streamed", single_streamed, true),
        ("held", write(&batch, &held_opts), false),
    ] {
        let f = File::from_bytes(bytes).unwrap();
        let got = f.query().finish().unwrap(); // levels view: message cols per message, level cols per level
        assert_eq!(got.parent_rows(), n_msgs, "{label}: message count");
        assert_eq!(
            got.nulls("seq"),
            Some(&msg_seq_null[..]),
            "{label}: seq nulls"
        );
        let got_seq = got.column("seq").unwrap().as_i64().unwrap();
        for m in 0..n_msgs {
            if msg_seq_null[m] == 0 {
                assert_eq!(got_seq[m], msg_seq[m], "{label}: seq[{m}]");
            }
        }
        assert_eq!(
            got.nulls("count"),
            Some(&count_null[..]),
            "{label}: count nulls"
        );
        let got_count = got.column("count").unwrap().as_i64().unwrap();
        for r in 0..count.len() {
            if count_null[r] == 0 {
                assert_eq!(got_count[r], count[r], "{label}: count[{r}]");
            }
        }
        let want_all_null = if all_null_is_level {
            all_null_mask.as_slice()
        } else {
            &all_null_mask[..n_msgs]
        };
        assert_eq!(
            got.nulls("all_null"),
            Some(want_all_null),
            "{label}: all_null nulls"
        );
        let d = f.query().depth(1).unwrap();
        assert_eq!(
            d.book_unknown,
            [true, false, true, true, false, true],
            "{label}: book_unknown"
        );
        assert!(d.bid_px[0].is_nan() && d.bid_px[2].is_nan() && d.bid_px[5].is_nan());
        assert!(!d.bid_px[1].is_nan() && !d.bid_px[4].is_nan());
    }
}

#[test]
fn a_column_declared_not_null_stays_so() {
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        ("x", Column::Int64(vec![4, 5, 6])),
    ])
    .unwrap();
    let declared = aura::write_to_vec_with(&b, &WriteOptions::new().not_null("x")).unwrap();
    assert_eq!(declared[4], 12, "a declared not-null column is Format 1.1");
    assert!(File::from_bytes(declared)
        .unwrap()
        .plan()
        .unwrap()
        .contains("null=never"));
    let plain = aura::write_to_vec_with(&b, &WriteOptions::new()).unwrap();
    assert_eq!(plain[4], 11);
    let with_null = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        ("x", Column::Int64(vec![4, 5, 6])),
    ])
    .unwrap()
    .with_nulls("x", vec![0, 1, 0])
    .unwrap();
    let e = aura::write_to_vec_with(&with_null, &WriteOptions::new().not_null("x")).unwrap_err();
    assert!(e.to_string().contains("declared not null"), "{e}");
}

#[test]
fn streaming_book_with_saved_plan_flushes_incrementally_and_round_trips() {
    let dir = std::env::temp_dir().join(format!("aura-book-stream-plan-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();

    // Build > 80,000 rows (past guess_rows = 65,536) with message text + nullable level column
    let make_rows = |n_msgs: usize, t0: i64, tag_off: usize| -> Batch {
        let mut ts = Vec::with_capacity(n_msgs * 3);
        let mut side = Vec::with_capacity(n_msgs * 3);
        let mut px = Vec::with_capacity(n_msgs * 3);
        let mut qty = Vec::with_capacity(n_msgs * 3);
        let mut snap = Vec::with_capacity(n_msgs * 3);
        let mut feed = Vec::with_capacity(n_msgs * 3);
        let mut orders = Vec::with_capacity(n_msgs * 3);
        let mut orders_null = Vec::with_capacity(n_msgs * 3);
        let tags = ["alpha", "beta", "gamma", "delta"];
        let mut rng: u64 = 0x9e37_79b9_7f4a_7c15 ^ (t0 as u64);
        for m in 0..n_msgs {
            let is_snap = m % 200 == 0;
            let f = tags[(m + tag_off) % tags.len()];
            for (s, p, q, idx) in [
                (0i64, 10000 - (m as i64 % 5), 10 + (m as i64 % 7), 0usize),
                (
                    0i64,
                    9995 - (m as i64 % 4),
                    if m % 5 == 0 { 0 } else { 5 },
                    1,
                ),
                (1i64, 10005 + (m as i64 % 5), 8 + (m as i64 % 6), 2),
            ] {
                rng = rng
                    .wrapping_mul(6364136223846793005)
                    .wrapping_add(1442695040888963407);
                ts.push(t0 + m as i64);
                side.push(s);
                px.push(p);
                qty.push(q);
                snap.push(is_snap);
                feed.push(f);
                orders.push(((rng >> 33) as i64) + idx as i64);
                orders_null.push(u8::from(m > 25_000 && idx == 2));
            }
        }
        Batch::new(vec![
            ("ts", Column::Int64(ts)),
            ("side", Column::Int64(side)),
            ("price", Column::Int64(px)),
            ("qty", Column::Int64(qty)),
            ("is_snapshot", Column::Bool(snap)),
            ("feed", Column::strings(feed)),
            ("orders", Column::Int64(orders)),
        ])
        .unwrap()
        .with_nulls("orders", orders_null)
        .unwrap()
    };

    let seed = make_rows(2_000, 1_000, 0);
    let book_opts = WriteOptions::new().time_column("ts").block_size(256).book(
        Book::new()
            .side("side")
            .side_values(SideValue::Int(0), SideValue::Int(1))
            .price("price")
            .qty("qty")
            .snapshot("is_snapshot")
            .message_column("feed")
            .level_column("orders"),
    );
    let seed_bytes = write(&seed, &book_opts);
    let plan = File::from_bytes(seed_bytes).unwrap().plan().unwrap();

    // Stream 30,000 messages = 90,000 rows through Writer::open with WriteOptions::plan
    let full = make_rows(30_000, 100_000, 1);
    let one = write(&full, &WriteOptions::new().plan(&plan));

    let out_path = dir.join("streamed.aura");
    let mut w = aura::Writer::open(&out_path, &WriteOptions::new().plan(&plan)).unwrap();
    let total = full.parent_rows();
    let mut flushed_during_write = false;
    let slice_batch = |lo: usize, hi: usize| -> Batch {
        let ts = full.column("ts").unwrap().as_i64().unwrap()[lo..hi].to_vec();
        let side = full.column("side").unwrap().as_i64().unwrap()[lo..hi].to_vec();
        let px = full.column("price").unwrap().as_i64().unwrap()[lo..hi].to_vec();
        let qty = full.column("qty").unwrap().as_i64().unwrap()[lo..hi].to_vec();
        let snap = full.column("is_snapshot").unwrap().as_bool().unwrap()[lo..hi].to_vec();
        let feed_col = full.column("feed").unwrap();
        let feed: Vec<String> = (lo..hi)
            .map(|r| feed_col.str_at(r).unwrap().to_string())
            .collect();
        let orders = full.column("orders").unwrap().as_i64().unwrap()[lo..hi].to_vec();
        let orders_null = full.nulls("orders").unwrap()[lo..hi].to_vec();
        Batch::new(vec![
            ("ts", Column::Int64(ts)),
            ("side", Column::Int64(side)),
            ("price", Column::Int64(px)),
            ("qty", Column::Int64(qty)),
            ("is_snapshot", Column::Bool(snap)),
            ("feed", Column::strings(feed)),
            ("orders", Column::Int64(orders)),
        ])
        .unwrap()
        .with_nulls("orders", orders_null)
        .unwrap()
    };
    let mut lo = 0;
    let step = 11_111; // cuts across messages
    while lo < total {
        let hi = (lo + step).min(total);
        w.write_batch(&slice_batch(lo, hi)).unwrap();
        for ent in std::fs::read_dir(&dir).unwrap().flatten() {
            if ent.file_name().to_string_lossy().contains(".aura-tmp-") {
                let len = std::fs::File::open(ent.path())
                    .and_then(|f| f.metadata())
                    .map(|m| m.len())
                    .unwrap_or(0);
                if len > 0 {
                    flushed_during_write = true;
                }
            }
        }
        lo = hi;
    }
    assert!(
        flushed_during_write,
        "expected streamed book with saved plan to flush blocks to disk before finish()"
    );
    w.finish().unwrap();

    let disk_bytes = std::fs::read(&out_path).unwrap();
    assert_eq!(
        disk_bytes, one,
        "streamed batches with saved plan must match single-batch write byte-for-byte"
    );

    let f = File::from_bytes(disk_bytes).unwrap();
    let d = f.query().depth(2).unwrap();
    assert_eq!(d.rows, 30_000);
    let r = f.query().finish().unwrap();
    assert_eq!(r.parent_rows(), 30_000);
    assert_eq!(r.child_rows(), total);

    std::fs::remove_dir_all(&dir).unwrap();
}
