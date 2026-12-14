//! Files joined block by block (docs/SPEC.md 3.12): `join`, `append` and `aura join`.

use aura::{Batch, Book, Column, File, SideValue, WriteOptions};

fn day(k: i64, first: &str) -> Batch {
    let n = 20_000i64;
    let ts: Vec<i64> = (0..n).map(|i| k * 1_000_000 + i).collect();
    let px: Vec<i64> = (0..n).map(|i| 10_000 + (i * 7 + k) % 50).collect();
    let mut side: Vec<&str> = (0..n)
        .map(|i| if (i * 13 + k) % 3 == 0 { "buy" } else { "sell" })
        .collect();
    side[0] = first;
    Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("px", Column::Int64(px)),
        ("side", Column::strings(side)),
    ])
    .unwrap()
}

#[test]
fn joined_files_read_as_the_files_one_after_the_other() {
    let dir = std::env::temp_dir().join(format!("aura-join-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let p: Vec<_> = (0..3).map(|k| dir.join(format!("d{k}.aura"))).collect();
    aura::write_with(&p[0], &day(0, "buy"), &WriteOptions::new().block_size(4096)).unwrap();
    let plan = File::open(&p[0]).unwrap().plan().unwrap();
    for (k, first) in [(1, "sell"), (2, "buy")] {
        let o = WriteOptions::new().block_size(4096).plan(&plan);
        aura::write_with(&p[k], &day(k as i64, first), &o).unwrap();
    }
    let out = dir.join("month.aura");
    aura::join(&out, &p).unwrap();
    let got = File::open(&out).unwrap().query().finish().unwrap();
    let ts = got.column("ts").unwrap().as_i64().unwrap();
    assert_eq!(ts.len(), 60_000);
    assert_eq!(ts[20_000], 1_000_000);
    let joined = aura::join_to_vec(&p).unwrap();
    assert_eq!(joined, std::fs::read(&out).unwrap());
    // append: the file replaced by the joined one
    aura::append(&p[0], &p[1..2]).unwrap();
    let a = File::open(&p[0]).unwrap().query().finish().unwrap();
    assert_eq!(a.column("ts").unwrap().as_i64().unwrap().len(), 40_000);
    // the command line
    let cli = dir.join("cli.aura");
    let st = std::process::Command::new(env!("CARGO_BIN_EXE_aura"))
        .arg("join")
        .arg(&cli)
        .args(&p[1..])
        .status()
        .unwrap();
    assert!(st.success());
    assert_eq!(
        File::open(&cli)
            .unwrap()
            .query()
            .finish()
            .unwrap()
            .column("px")
            .unwrap()
            .as_i64()
            .unwrap()
            .len(),
        40_000
    );
    // files coded differently are refused, with what to do
    let other = dir.join("other.aura");
    aura::write(
        &other,
        &Batch::new(vec![("x", Column::Int64(vec![1, 2]))]).unwrap(),
    )
    .unwrap();
    let e = aura::join_to_vec(&[&p[1], &other]).unwrap_err();
    assert!(e.to_string().contains("coded differently"), "{e}");
    std::fs::remove_dir_all(&dir).unwrap();
}

fn book_part(n_msgs: usize, ts0: i64, feeds: [&str; 2], all_null_lvl: bool) -> Batch {
    let mut ts = Vec::new();
    let mut side = Vec::new();
    let mut px = Vec::new();
    let mut qty = Vec::new();
    let mut snap = Vec::new();
    let mut feed = Vec::new();
    let mut lvl = Vec::new();
    let mut lvl_null = Vec::new();
    for m in 0..n_msgs {
        let is_snap = m % 60 == 0;
        let f = feeds[usize::from(m > 0 && m % 2 == 1)];
        let rows: Vec<(i64, i64, i64)> = if is_snap {
            vec![(0, 100, 10), (0, 99, 20), (1, 101, 15), (1, 102, 25)]
        } else {
            vec![
                (0, 100 - (m as i64 % 3), (m as i64 % 5) + 1),
                (1, 101 + (m as i64 % 3), (m as i64 % 4) + 1),
            ]
        };
        for (idx, (s, p, q)) in rows.into_iter().enumerate() {
            ts.push(ts0 + m as i64 * 10);
            side.push(s);
            px.push(p);
            qty.push(q);
            snap.push(is_snap);
            feed.push(f);
            lvl.push((m * 10 + idx) as i64);
            lvl_null.push(u8::from(all_null_lvl || (m + idx) % 2 == 0));
        }
    }
    Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("side", Column::Int64(side)),
        ("price", Column::Int64(px)),
        ("qty", Column::Int64(qty)),
        ("is_snapshot", Column::Bool(snap)),
        ("feed", Column::strings(feed)),
        ("count", Column::Int64(lvl)),
    ])
    .unwrap()
    .with_nulls("count", lvl_null)
    .unwrap()
}

#[test]
fn join_order_books_with_different_text_dictionaries_and_plans() {
    let dir = std::env::temp_dir().join(format!("aura-join-book-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let p1 = dir.join("b1.aura");
    let p2 = dir.join("b2.aura");
    let b1 = book_part(180, 0, ["alpha", "beta"], true);
    let b2 = book_part(180, 10_000, ["beta", "gamma"], false);
    let opts1 = WriteOptions::new().time_column("ts").block_size(32).book(
        Book::new()
            .side("side")
            .side_values(SideValue::Int(0), SideValue::Int(1))
            .price("price")
            .qty("qty")
            .snapshot("is_snapshot")
            .message_column("feed")
            .level_column("count"),
    );
    let opts2 = WriteOptions::new().time_column("ts").block_size(48).book(
        Book::new()
            .side("side")
            .side_values(SideValue::Int(0), SideValue::Int(1))
            .price("price")
            .qty("qty")
            .snapshot("is_snapshot")
            .message_column("feed")
            .level_column("count"),
    );
    aura::write_with(&p1, &b1, &opts1).unwrap();
    aura::write_with(&p2, &b2, &opts2).unwrap();

    let joined_bytes = aura::join_to_vec(&[&p1, &p2]).unwrap();
    let fj = File::from_bytes(joined_bytes).unwrap();
    let f1 = File::open(&p1).unwrap();
    let f2 = File::open(&p2).unwrap();

    // Depth view across all multi-block messages equals the two files' depth views concatenated
    let dj = fj.query().depth(2).unwrap();
    let d1 = f1.query().depth(2).unwrap();
    let d2 = f2.query().depth(2).unwrap();
    assert_eq!(dj.rows, d1.rows + d2.rows);
    let mut want_bid = d1.bid_px.clone();
    want_bid.extend_from_slice(&d2.bid_px);
    assert_eq!(dj.bid_px, want_bid);

    // Message text column reads back exact values in order
    let rj = fj.query().finish().unwrap();
    let r1 = f1.query().finish().unwrap();
    let r2 = f2.query().finish().unwrap();
    assert_eq!(rj.parent_rows(), r1.parent_rows() + r2.parent_rows());
    let col_strings = |b: &Batch| -> Vec<String> {
        let c = b.column("feed").unwrap();
        (0..b.parent_rows())
            .map(|r| c.str_at(r).unwrap().to_string())
            .collect()
    };
    let feed_j = col_strings(&rj);
    let mut feed_want = col_strings(&r1);
    feed_want.extend(col_strings(&r2));
    assert_eq!(feed_j, feed_want);

    // Mismatched side values are refused with an exact error
    let p_bad = dir.join("bad_side.aura");
    let opts_bad = WriteOptions::new().time_column("ts").block_size(32).book(
        Book::new()
            .side("side")
            .side_values(SideValue::Int(1), SideValue::Int(0))
            .price("price")
            .qty("qty")
            .snapshot("is_snapshot")
            .message_column("feed")
            .level_column("count"),
    );
    aura::write_with(&p_bad, &b1, &opts_bad).unwrap();
    let err = aura::join_to_vec(&[&p1, &p_bad]).unwrap_err().to_string();
    assert!(err.contains("different bid/ask values"), "{err}");

    std::fs::remove_dir_all(&dir).unwrap();
}
