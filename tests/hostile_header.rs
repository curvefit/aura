//! Hostile file headers with valid CRCs (finding 8 of the Rust report): every read path must return
//! `Ok` or `Err`, never panic or crash. The report's files predate the current format (32-byte
//! trailer), so equivalent inputs are made here by mutating freshly written files and recomputing the
//! header CRC.

use aura::{ffi, Batch, Col, Column, File, Schema, Writer};

fn crc32(b: &[u8], seed: u32) -> u32 {
    unsafe { ffi::aura_crc32(b.as_ptr(), b.len() as i64, seed) }
}

/// Where the plan text and the header start: after the prefix and the 512-byte notes area (docs/SPEC.md 3)
const HEADER: usize = 16 + 512;

fn hlen(file: &[u8]) -> usize {
    u32::from_le_bytes(file[8..12].try_into().unwrap()) as usize
}

/// Recompute the header CRC (prefix bytes 0..12, then the header body) after a mutation.
fn fix_header_crc(file: &mut [u8]) {
    let n = hlen(file);
    let c = crc32(&file[HEADER..HEADER + n], crc32(&file[..12], 0));
    file[12..16].copy_from_slice(&c.to_le_bytes());
}

fn uv(b: &[u8], p: &mut usize) -> u64 {
    let (mut v, mut sh) = (0u64, 0);
    loop {
        let x = b[*p];
        *p += 1;
        v |= u64::from(x & 0x7f) << sh;
        if x < 0x80 {
            return v;
        }
        sh += 7;
    }
}

/// Offsets of the header fields the tests mutate: (ts_column u16, per-column offset of the 14 bytes that
/// follow the logical type and the text form: kind, axis, scale, flags, predictor, ref_a u16, ref_b u16, context, context
/// column u16, condition column u16; the role byte follows them).
fn layout(file: &[u8]) -> (usize, Vec<(String, usize)>) {
    let ncolumns = u16::from_le_bytes(file[6..8].try_into().unwrap()) as usize;
    let mut p = HEADER;
    let plan_text = uv(file, &mut p) as usize; // the plan text, skipped by a reader
    p += plan_text;
    uv(file, &mut p); // block_target
    let ng = file[p] as usize;
    p += 1;
    for _ in 0..ng {
        let l = uv(file, &mut p) as usize;
        p += l + 1;
    }
    let ts = p;
    p += 4; // ts_column u16, key_mode, profile
    let nmeta = uv(file, &mut p);
    for _ in 0..nmeta {
        let kl = uv(file, &mut p) as usize;
        p += kl;
        let vl = uv(file, &mut p) as usize;
        p += vl;
    }
    let mut columns = Vec::new();
    for _ in 0..ncolumns {
        let l = uv(file, &mut p) as usize;
        let name = String::from_utf8(file[p..p + l].to_vec()).unwrap();
        p += l;
        uv(file, &mut p); // position
        let t = file[p];
        p += 1;
        match t {
            14 => {
                p += 1;
                let zl = uv(file, &mut p) as usize;
                p += zl;
            }
            17..=19 => p += 1,
            13 => p += 2,
            22 => {
                uv(file, &mut p);
            }
            _ => {}
        }
        let hold = file[p];
        p += 1;
        if hold == 3 {
            p += 2;
        }
        let form = file[p]; // text form: template = width, bytes, digit count, positions; UUID = spelling
        p += 1;
        if form == 2 {
            p += 1 + file[p] as usize;
            p += 1 + file[p] as usize;
        } else if form == 3 {
            p += 1;
        }
        columns.push((name, p));
        // the 14 bytes and the role (docs/SPEC.md 3.3); FLOAT_EXPR and FOLLOW have their form after the predictor
        p += 15 + usize::from(file[p + 4] == 15 || file[p + 4] == 16);
    }
    assert_eq!(
        uv(file, &mut p),
        0,
        "the test files hold no derived columns (docs/SPEC.md 7.9)"
    );
    assert_eq!(p, HEADER + hlen(file));
    (ts, columns)
}

/// Field offsets inside the 14 column bytes
const KIND: usize = 0;
const AXIS: usize = 1;
const FLAGS: usize = 3;
const OP: usize = 4;
const REF_A: usize = 5;

/// Run every read path; returns whether the file opened.
fn exercise(bytes: Vec<u8>) -> bool {
    let f = match File::from_bytes(bytes) {
        Ok(f) => f,
        Err(_) => return false,
    };
    let _ = f.query().finish();
    let _ = f.query().verify_crc(false).floats(true).finish();
    let _ = f.query().range(0..=i64::MAX).finish();
    let _ = f.query().depth(3);
    let s = f.schema();
    let _ = s.columns();
    let _ = f.time_range();
    for i in 0..s.num_columns() {
        let _ = f.str_dict(i);
    }
    if let Ok(mut sc) = f.into_scanner() {
        let n = sc.schema().num_columns();
        while let Ok(Some(blk)) = sc.next_block() {
            for i in 0..n {
                let _ = (blk.i64_slice(i), blk.f64_slice(i), blk.nulls(i));
                let _ = (blk.u8_slice(i), blk.str_ids(i), blk.bytes16_slice(i));
            }
            let _ = blk.group_counts(0);
        }
    }
    true
}

fn flat_file() -> Vec<u8> {
    let n = 300;
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::side("side"),
        Col::price("price", 2),
        Col::qty("qty", 3).nullable(),
        Col::uuid("id"),
        Col::string("sym"),
        Col::float_raw("f"),
        Col::int("v"),
    ])
    .unwrap()
    .with_block_size(64);
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n).map(|i| 1000 + i * 3).collect())),
        ("side", Column::Bool((0..n).map(|i| i % 3 == 0).collect())),
        (
            "price",
            Column::Fixed64 {
                values: (0..n).map(|i| 10_000 + (i * 7) % 50).collect(),
                scale: 2,
            },
        ),
        (
            "qty",
            Column::Fixed64 {
                values: (0..n).map(|i| i % 11).collect(),
                scale: 3,
            },
        ),
        (
            "id",
            Column::Bytes16((0..n).map(|i| [i as u8; 16]).collect()),
        ),
        (
            "sym",
            Column::Str {
                ids: (0..n).map(|i| (i % 3) as i32).collect(),
                dict: vec!["a".into(), "bb".into(), "".into()],
            },
        ),
        (
            "f",
            Column::raw_f64((0..n).map(|i| i as f64 * 0.1).collect()),
        ),
        ("v", Column::Int64((0..n).map(|i| i * i).collect())),
    ])
    .unwrap()
    .with_nulls("qty", (0..n).map(|i| (i % 5 == 0) as u8).collect())
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.set_metadata("venue", b"X").unwrap();
    w.write_batch(&b).unwrap();
    w.finish_into_vec().unwrap()
}

fn book_file() -> Vec<u8> {
    let m = 200usize;
    let counts: Vec<i64> = (0..m).map(|i| if i % 50 == 0 { 4 } else { 1 }).collect();
    let nc: i64 = counts.iter().sum::<i64>() * 2;
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64((0..m as i64).map(|i| i * 10).collect())),
            (
                "is_snapshot",
                Column::Bool((0..m).map(|i| i % 50 == 0).collect()),
            ),
        ],
        vec![("bids", -1, counts.clone()), ("asks", 1, counts.clone())],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: (0..nc).map(|i| 10_000 + (i % 9) - 4).collect(),
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: (0..nc).map(|i| i % 13).collect(),
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    let mut w = Writer::create_memory(&Schema::book(2, 0).unwrap().with_block_size(64)).unwrap();
    w.write_batch(&b).unwrap();
    w.finish_into_vec().unwrap()
}

fn candles_file() -> Vec<u8> {
    let n = 200i64;
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n).map(|i| i * 60).collect())),
        (
            "open",
            Column::Fixed64 {
                values: (0..n).map(|i| 100 + i % 7).collect(),
                scale: 2,
            },
        ),
        (
            "close",
            Column::Fixed64 {
                values: (0..n).map(|i| 101 + i % 5).collect(),
                scale: 2,
            },
        ),
        (
            "high",
            Column::Fixed64 {
                values: (0..n).map(|i| 110 + i % 3).collect(),
                scale: 2,
            },
        ),
        (
            "low",
            Column::Fixed64 {
                values: (0..n).map(|i| 90 + i % 4).collect(),
                scale: 2,
            },
        ),
        (
            "volume",
            Column::Fixed64 {
                values: (0..n).map(|i| i * 13 % 1000).collect(),
                scale: 4,
            },
        ),
    ])
    .unwrap();
    let mut w = Writer::open_memory(&aura::WriteOptions::new().block_size(64)).unwrap();
    w.write_batch(&b).unwrap();
    w.finish_into_vec().unwrap()
}

fn mutate(file: &[u8], pos: usize, val: u8) -> Vec<u8> {
    let mut b = file.to_vec();
    b[pos] = val;
    fix_header_crc(&mut b);
    b
}

#[test]
fn report_cases_are_rejected() {
    // ts_column beyond the column count (used to panic with an index out of bounds in finish)
    let flat = flat_file();
    let (ts, columns) = layout(&flat);
    assert!(!exercise(mutate(&flat, ts, 0x39)));
    assert!(!exercise(mutate(&flat, ts + 1, 0x01))); // column 256 + ts: past the column count

    // SNAP_CLEAR on a child column (used to crash the core)
    let book = book_file();
    let (_, columns_b) = layout(&book);
    let qty = columns_b.iter().find(|s| s.0 == "qty").unwrap().1;
    assert!(!exercise(mutate(
        &book,
        qty + FLAGS,
        book[qty + FLAGS] | 0x10
    )));

    // DIFF predictor without its reference column (used to crash the core)
    let candles = candles_file();
    let (_, columns_c) = layout(&candles);
    let vol = columns_c.iter().find(|s| s.0 == "volume").unwrap().1;
    let mut b = candles.clone();
    b[vol + OP] = ffi::AURA_OP_DIFF;
    b[vol + REF_A] = 0xFF;
    b[vol + REF_A + 1] = 0xFF;
    fix_header_crc(&mut b);
    assert!(!exercise(b));

    // cross-axis reference, unknown kind, bad axis
    let price = columns_b.iter().find(|s| s.0 == "price").unwrap().1;
    assert!(!exercise(mutate(&book, qty + REF_A, 0)));
    assert!(!exercise(mutate(&book, qty + REF_A + 1, 1))); // reference 256 + price: not an earlier column
    let v = columns.iter().find(|s| s.0 == "v").unwrap().1;
    assert!(!exercise(mutate(&flat, v + KIND, 9)));
    assert!(!exercise(mutate(&book, price + AXIS, 0)));

    // the unmutated files still read
    for f in [flat, book, candles] {
        assert!(exercise(f));
    }
}

#[test]
fn every_header_byte_mutation_is_handled() {
    for (tag, file) in [
        ("flat", flat_file()),
        ("book", book_file()),
        ("candles", candles_file()),
    ] {
        let (mut opened, mut rejected) = (0usize, 0usize);
        let end = 16 + hlen(&file);
        for pos in (4..8).chain(16..end) {
            let orig = file[pos];
            let mut vals: Vec<u8> = vec![
                0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 0x10, 0x11, 0x12, 0x20, 0x3f, 0x40, 0x7f, 0x80,
                0xfe, 0xff,
            ];
            vals.extend([
                orig ^ 1,
                orig ^ 0x10,
                orig ^ 0x80,
                orig.wrapping_add(1),
                orig.wrapping_sub(1),
            ]);
            vals.sort_unstable();
            vals.dedup();
            for v in vals.into_iter().filter(|&v| v != orig) {
                if exercise(mutate(&file, pos, v)) {
                    opened += 1;
                } else {
                    rejected += 1;
                }
            }
        }
        eprintln!(
            "{tag}: {} header bytes, {opened} mutations opened, {rejected} rejected",
            end - 16
        );
        assert!(rejected > 0);
    }
}
