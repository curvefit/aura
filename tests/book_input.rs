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
