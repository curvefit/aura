//! String dictionary tests: streaming interning, arbitrary bytes, the footer dictionary section, its
//! compression, lazy thread-safe decoding, and hostile / corrupted footers.

use aura::ffi;
use aura::{Axis, Batch, Col, Column, File, Schema, Writer};
use std::ptr;

struct Rng(u64);
impl Rng {
    fn next_u64(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9e3779b97f4a7c15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94d049bb133111eb);
        z ^ (z >> 31)
    }
}

/* ---------- utilities ---------- */

const TRAILER: usize = 32;

fn rd64(b: &[u8]) -> u64 {
    u64::from_le_bytes(b[..8].try_into().unwrap())
}

fn crc32(b: &[u8]) -> u32 {
    unsafe { ffi::aura_crc32(b.as_ptr(), b.len() as i64, 0) }
}

/// (dict_offset, index_offset) from the 32-byte trailer
fn footer_offsets(file: &[u8]) -> (usize, usize) {
    let tr = &file[file.len() - TRAILER..];
    assert_eq!(&tr[28..32], b"AIX1");
    assert_eq!(&tr[24..28], &[0, 0, 0, 0]);
    (rd64(&tr[8..16]) as usize, rd64(&tr[0..8]) as usize)
}

fn dict_section(file: &[u8]) -> Vec<u8> {
    let (d, i) = footer_offsets(file);
    file[d..i].to_vec()
}

/// Replace the dictionary section, then fix index_offset and the footer CRC (block offsets are absolute
/// and the blocks precede the section, so the directory itself is unchanged).
fn replace_dict_section(file: &[u8], sec: &[u8]) -> Vec<u8> {
    let n = file.len();
    let (d, i) = footer_offsets(file);
    let mut out = file[..d].to_vec();
    out.extend_from_slice(sec);
    let new_idx = out.len() as u64;
    out.extend_from_slice(&file[i..n - TRAILER]);
    let fcrc = crc32(&out[d..]);
    let mut tr = file[n - TRAILER..].to_vec();
    tr[0..8].copy_from_slice(&new_idx.to_le_bytes());
    tr[20..24].copy_from_slice(&fcrc.to_le_bytes());
    out.extend_from_slice(&tr);
    out
}

fn uv(mut v: u64) -> Vec<u8> {
    let mut o = Vec::new();
    while v >= 0x80 {
        o.push((v as u8) | 0x80);
        v >>= 7;
    }
    o.push(v as u8);
    o
}

fn zz(v: i64) -> u64 {
    ((v << 1) ^ (v >> 63)) as u64
}

/// Lane with every item equal to v (L_CONST)
fn lane_const(v: i64) -> Vec<u8> {
    let mut p = vec![1u8, 0];
    p.extend(uv(zz(v)));
    let mut o = uv(p.len() as u64);
    o.extend(p);
    o
}

/// Lane of 0 items (L_EMPTY)
fn lane_empty() -> Vec<u8> {
    vec![1, 0]
}

/// L_SPARSE lane: `def` everywhere except (index, value) pairs (ascending indices)
fn lane_sparse(def: i64, exc: &[(i64, i64)]) -> Vec<u8> {
    let mut p = vec![2u8, 1];
    p.extend(uv(zz(def)));
    p.extend(uv(exc.len() as u64));
    let mut prev = -1i64;
    for &(i, v) in exc {
        p.extend(uv((i - prev - 1) as u64));
        p.extend(uv(zz(v)));
        prev = i;
    }
    let mut o = uv(p.len() as u64);
    o.extend(p);
    o
}

/// One dictionary record: uv count | uv total | uv body_len | body | crc32
fn record(count: u64, total: u64, body: &[u8]) -> Vec<u8> {
    let mut r = uv(count);
    r.extend(uv(total));
    r.extend(uv(body.len() as u64));
    r.extend_from_slice(body);
    let c = crc32(&r);
    r.extend(c.to_le_bytes());
    r
}

/// Rows of a string column resolved through its dictionary (None on null rows)
fn resolve(col: &Column, nulls: Option<&[u8]>) -> Vec<Option<String>> {
    match col {
        Column::Str { ids, dict } => ids
            .iter()
            .enumerate()
            .map(|(r, &id)| {
                if nulls.map(|n| n[r] != 0).unwrap_or(false) {
                    None
                } else {
                    Some(dict[id as usize].clone())
                }
            })
            .collect(),
        _ => panic!("not a string column"),
    }
}

fn str_col(rows: &[&str]) -> Column {
    let mut dict: Vec<String> = Vec::new();
    let mut ids = Vec::with_capacity(rows.len());
    for r in rows {
        let id = match dict.iter().position(|d| d == r) {
            Some(i) => i,
            None => {
                dict.push((*r).to_string());
                dict.len() - 1
            }
        };
        ids.push(id as i32);
    }
    Column::Str { ids, dict }
}

fn sym_schema() -> Schema {
    Schema::new([Col::timestamp("ts"), Col::string("sym")]).unwrap()
}

fn get<'a>(b: &'a Batch, name: &str) -> (&'a Column, Option<&'a [u8]>) {
    let c = b.get(name).unwrap();
    (c.data(), c.nulls())
}

/// Small file used by the corruption tests: ts, a string column and an int column, 3 blocks
fn small_file() -> Vec<u8> {
    let schema = Schema::new([Col::timestamp("ts"), Col::string("sym"), Col::int("v")])
        .unwrap()
        .with_block_size(16);
    let names = ["ESZ6", "NQZ6", "", "BTC\0PERP", "größe"];
    let rows: Vec<&str> = (0..40)
        .map(|i| names[(i * 7 + i / 3) % names.len()])
        .collect();
    let batch = Batch::new(vec![
        ("ts", Column::Int64((0..40).map(|i| 1000 + i * 3).collect())),
        ("sym", str_col(&rows)),
        (
            "v",
            Column::Int64((0..40).map(|i| (i * i) % 17 - 8).collect()),
        ),
    ])
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&batch).unwrap();
    w.finish_into_vec().unwrap()
}

/* ---------- streaming and value coverage ---------- */

#[test]
fn streaming_batches_add_new_strings() {
    let schema = sym_schema().with_block_size(7);
    let mut w = Writer::create_memory(&schema).unwrap();
    let batches: Vec<Vec<&str>> = vec![
        vec!["AAPL", "MSFT", "AAPL", "AAPL", "MSFT"],
        vec!["GOOG", "AAPL", "TSLA", "MSFT", "GOOG", "TSLA", "NVDA"],
        vec!["NVDA", "AMZN", "AAPL"],
        vec!["MSFT"],
        vec!["META", "META", "AMZN", "GOOG"],
    ];
    let mut expect: Vec<Option<String>> = Vec::new();
    let mut t = 0i64;
    for rows in &batches {
        let ts: Vec<i64> = rows
            .iter()
            .map(|_| {
                t += 5;
                t
            })
            .collect();
        // batch-local dictionary in a different order from the file dictionary
        let mut col = str_col(rows);
        if let Column::Str { ids, dict } = &mut col {
            dict.reverse();
            let n = dict.len() as i32;
            for id in ids.iter_mut() {
                *id = n - 1 - *id;
            }
        }
        let b = Batch::new(vec![("ts", Column::Int64(ts)), ("sym", col)]).unwrap();
        w.write_batch(&b).unwrap();
        expect.extend(rows.iter().map(|s| Some(s.to_string())));
    }
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    assert!(f.num_blocks() > 2);
    let got = f.query().finish().unwrap();
    let (col, nulls) = get(&got, "sym");
    assert_eq!(resolve(col, nulls), expect);
    // file dictionary: first-seen order of the (reversed) batch dictionaries across batches
    if let Column::Str { dict, .. } = col {
        assert_eq!(
            dict,
            &["MSFT", "AAPL", "NVDA", "TSLA", "GOOG", "AMZN", "META"]
        );
    }
}

#[test]
fn nul_empty_and_utf8_strings() {
    let vals = [
        "",
        "a",
        "a\0",
        "\0",
        "\0\0",
        "a\0b",
        "日本語",
        "größe",
        "🎉 emoji",
        "tab\tnl\n",
        "a",
        "",
        "\u{10FFFF}",
    ];
    let rows: Vec<&str> = (0..500)
        .map(|i| vals[(i * 31 + i / 7) % vals.len()])
        .collect();
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..500).collect())),
        ("s", str_col(&rows)),
    ])
    .unwrap();
    let bytes = aura::write_to_vec(&b).unwrap();
    let f = File::from_bytes(bytes).unwrap();
    let got = f.query().finish().unwrap();
    let (col, nulls) = get(&got, "s");
    let exp: Vec<Option<String>> = rows.iter().map(|s| Some(s.to_string())).collect();
    assert_eq!(resolve(col, nulls), exp);
    let d = f.str_dict(1).unwrap();
    assert_eq!(d.len(), 11); // 13 values, "a" and "" repeat
    assert!(d.iter().any(|e| e == b"a\0b"));
    assert!(d.iter().any(|e| e.is_empty()));
    assert_eq!(d.offsets()[0], 0);
    assert_eq!(*d.offsets().last().unwrap() as usize, d.bytes().len());
}

#[test]
fn three_megabyte_strings() {
    let mut rng = Rng(7);
    let random: String = (0..3 << 20)
        .map(|_| (b' ' + (rng.next_u64() % 95) as u8) as char)
        .collect();
    let repeated = "x".repeat(3 << 20);
    for big in [&random, &repeated] {
        let rows = vec!["small", big.as_str(), "small", big.as_str()];
        let b = Batch::new(vec![
            ("ts", Column::Int64(vec![1, 2, 3, 4])),
            ("s", str_col(&rows)),
        ])
        .unwrap();
        let bytes = aura::write_to_vec(&b).unwrap();
        let sec = dict_section(&bytes).len();
        eprintln!(
            "3 MiB string ({}): dictionary section {sec} bytes",
            if big == &random {
                "random printable"
            } else {
                "one repeated byte"
            }
        );
        let got = File::from_bytes(bytes).unwrap().query().finish().unwrap();
        let (col, nulls) = get(&got, "s");
        let exp: Vec<Option<String>> = rows.iter().map(|s| Some(s.to_string())).collect();
        assert_eq!(resolve(col, nulls), exp);
    }
}

#[test]
fn one_distinct_value() {
    let n = 200_000usize;
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n as i64).collect())),
        (
            "s",
            Column::Str {
                ids: vec![0; n],
                dict: vec!["ONLY".to_string()],
            },
        ),
    ])
    .unwrap();
    let bytes = aura::write_to_vec(&b).unwrap();
    assert!(dict_section(&bytes).len() < 64);
    let f = File::from_bytes(bytes).unwrap();
    assert!(f.num_blocks() >= 3);
    let got = f.query().finish().unwrap();
    assert_eq!(
        get(&got, "s").0,
        &Column::Str {
            ids: vec![0; n],
            dict: vec!["ONLY".to_string()]
        }
    );
}

/// 300k distinct strings streamed in 3 batches (several blocks); returns dictionary bytes per entry
fn distinct_roundtrip(make: impl Fn(usize) -> String) -> f64 {
    let n = 300_000usize;
    let all: Vec<String> = (0..n).map(&make).collect();
    let mut w = Writer::create_memory(&sym_schema()).unwrap();
    for (k, part) in all.chunks(100_000).enumerate() {
        let row0 = (k * 100_000) as i64;
        let b = Batch::new(vec![
            (
                "ts",
                Column::Int64((row0..row0 + part.len() as i64).collect()),
            ),
            (
                "sym",
                Column::Str {
                    ids: (0..part.len() as i32).collect(),
                    dict: part.to_vec(),
                },
            ),
        ])
        .unwrap();
        w.write_batch(&b).unwrap();
    }
    let bytes = w.finish_into_vec().unwrap();
    let sec = dict_section(&bytes).len();
    let raw: usize = all.iter().map(|s| s.len()).sum();
    let f = File::from_bytes(bytes).unwrap();
    assert!(f.num_blocks() >= 4);
    let got = f.query().finish().unwrap();
    match get(&got, "sym").0 {
        Column::Str { ids, dict } => {
            assert_eq!(dict, &all);
            assert_eq!(ids, &(0..n as i32).collect::<Vec<_>>());
        }
        _ => unreachable!(),
    }
    let per = sec as f64 / n as f64;
    eprintln!(
        "{n} distinct: dictionary section {sec} bytes = {per:.3} B/entry (raw {:.2} B/entry)",
        raw as f64 / n as f64
    );
    per
}

#[test]
fn sequential_ids_compress() {
    let per = distinct_roundtrip(|i| format!("ord_{:06}", i + 1));
    assert!(per < 0.3, "sequential ids: {per} B/entry (raw 10)");
}

#[test]
fn random_hex_compress() {
    let per = distinct_roundtrip(|i| {
        let mut r = Rng(i as u64 * 0x1000193 + 11);
        format!("{:016x}", r.next_u64())
    });
    // 16 hex chars carry 8 bytes of entropy; raw text is 16 bytes
    assert!(per < 8.25, "random hex: {per} B/entry (raw 16)");
}

#[test]
fn nullable_and_all_null_string_columns() {
    let n = 1000usize;
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::string("some").nullable(),
        Col::string("none").nullable(),
    ])
    .unwrap()
    .with_block_size(300);
    let dict: Vec<String> = ["red", "green", "", "blue"]
        .iter()
        .map(|s| s.to_string())
        .collect();
    let some_nulls: Vec<u8> = (0..n)
        .map(|i| (i % 3 == 0 || (100..140).contains(&i)) as u8)
        .collect();
    // ids on null rows are ignored, even out of range
    let some_ids: Vec<i32> = (0..n)
        .map(|i| {
            if some_nulls[i] != 0 {
                999
            } else {
                (i % 4) as i32
            }
        })
        .collect();
    let mut b = Batch::new(vec![("ts", Column::Int64((0..n as i64).collect()))]).unwrap();
    b.push_column(
        "some",
        Axis::Parent,
        Column::Str {
            ids: some_ids.clone(),
            dict: dict.clone(),
        },
        Some(some_nulls.clone()),
    )
    .unwrap();
    b.push_column(
        "none",
        Axis::Parent,
        Column::Str {
            ids: vec![-3; n],
            dict: vec![],
        },
        Some(vec![1; n]),
    )
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&b).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    let got = f.query().finish().unwrap();

    let (col, nulls) = get(&got, "some");
    assert_eq!(nulls.unwrap(), &some_nulls);
    let exp: Vec<Option<String>> = (0..n)
        .map(|i| {
            if some_nulls[i] != 0 {
                None
            } else {
                Some(dict[i % 4].clone())
            }
        })
        .collect();
    assert_eq!(resolve(col, nulls), exp);

    let (col, nulls) = get(&got, "none");
    assert_eq!(nulls.unwrap(), &vec![1u8; n]);
    match col {
        Column::Str { ids, dict } => {
            assert!(dict.is_empty());
            assert!(ids.iter().all(|&i| i == 0)); // forward-filled value on null rows
        }
        _ => unreachable!(),
    }
    assert_eq!(f.str_dict(2).unwrap().len(), 0);

    // an id outside the batch dictionary on a non-null row is rejected
    let mut w = Writer::create_memory(&schema).unwrap();
    let mut bad = Batch::new(vec![("ts", Column::Int64(vec![1, 2]))]).unwrap();
    bad.push_column(
        "some",
        Axis::Parent,
        Column::Str {
            ids: vec![0, 1],
            dict: vec!["x".into()],
        },
        Some(vec![0, 0]),
    )
    .unwrap();
    bad.push_column(
        "none",
        Axis::Parent,
        Column::Str {
            ids: vec![0, 0],
            dict: vec![],
        },
        Some(vec![1, 1]),
    )
    .unwrap();
    assert_eq!(w.write_batch(&bad).unwrap_err().code(), ffi::AURA_ERR_ARGS);
}

#[test]
fn projection_skips_string_column_and_its_dictionary() {
    let bytes = small_file();
    let full = File::from_bytes(bytes.clone())
        .unwrap()
        .query()
        .finish()
        .unwrap();

    // Break the dictionary record's own CRC (footer CRC still valid): the file opens, columns that do not
    // need the dictionary read fine, the string column reports the CRC error.
    let mut sec = dict_section(&bytes);
    let k = sec.len() - 6;
    sec[k] ^= 0x40;
    let broken = replace_dict_section(&bytes, &sec);
    let f = File::from_bytes(broken.clone()).unwrap();
    let proj = f.query().columns(&["ts", "v"]).finish().unwrap();
    assert_eq!(get(&proj, "ts").0, get(&full, "ts").0);
    assert_eq!(get(&proj, "v").0, get(&full, "v").0);
    assert_eq!(proj.columns().len(), 2);
    let err = f.query().columns(&["sym"]).finish().unwrap_err();
    assert_eq!(err.code(), ffi::AURA_ERR_CRC);
    assert_eq!(f.str_dict(1).unwrap_err().code(), ffi::AURA_ERR_CRC); // sticky

    // the count comes from the record header and needs no decode
    unsafe {
        let mut fp = ptr::null_mut();
        assert_eq!(
            ffi::aura_file_open_mem(&mut fp, broken.as_ptr(), broken.len() as i64, 1),
            0
        );
        assert_eq!(ffi::aura_file_str_count(fp, 1), 5);
        assert_eq!(ffi::aura_file_str_count(fp, 0), 0);
        ffi::aura_file_close(fp);
    }
}

#[test]
fn two_string_columns() {
    let n = 5000usize;
    let a: Vec<String> = (0..n).map(|i| format!("acct-{}", i % 377)).collect();
    let c: Vec<String> = (0..n).map(|i| format!("venue/{}", (i * 13) % 11)).collect();
    let schema = Schema::new([
        Col::string("acct"),
        Col::timestamp("ts"),
        Col::string("venue"),
    ])
    .unwrap()
    .with_block_size(1024);
    let mut w = Writer::create_memory(&schema).unwrap();
    for start in (0..n).step_by(1250) {
        let ra: Vec<&str> = a[start..start + 1250].iter().map(|s| s.as_str()).collect();
        let rc: Vec<&str> = c[start..start + 1250].iter().map(|s| s.as_str()).collect();
        let b = Batch::new(vec![
            ("acct", str_col(&ra)),
            (
                "ts",
                Column::Int64((start as i64..(start + 1250) as i64).collect()),
            ),
            ("venue", str_col(&rc)),
        ])
        .unwrap();
        w.write_batch(&b).unwrap();
    }
    let bytes = w.finish_into_vec().unwrap();
    let f = File::from_bytes(bytes).unwrap();
    assert_eq!(f.str_dict(0).unwrap().len(), 377);
    assert_eq!(f.str_dict(2).unwrap().len(), 11);
    let got = f.query().finish().unwrap();
    let (ca, na) = get(&got, "acct");
    let (cc, nc) = get(&got, "venue");
    assert_eq!(
        resolve(ca, na),
        a.iter().cloned().map(Some).collect::<Vec<_>>()
    );
    assert_eq!(
        resolve(cc, nc),
        c.iter().cloned().map(Some).collect::<Vec<_>>()
    );
    let only_venue = f.query().columns(&["venue"]).finish().unwrap();
    assert_eq!(get(&only_venue, "venue").0, cc);
}

#[test]
fn concurrent_reads_share_one_decode() {
    let n = 120_000usize;
    let all: Vec<String> = (0..n)
        .map(|i| format!("id-{:x}-{}", i * 2654435761 % 1000003, i % 7))
        .collect();
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..n as i64).collect())),
        (
            "sym",
            Column::Str {
                ids: (0..n as i32).rev().collect(),
                dict: all.clone(),
            },
        ),
    ])
    .unwrap();
    let f = File::from_bytes(aura::write_to_vec(&b).unwrap()).unwrap();
    assert!(f.num_blocks() >= 2);
    let expect: Vec<Option<String>> = (0..n).rev().map(|i| Some(all[i].clone())).collect();
    let ptrs: Vec<usize> = std::thread::scope(|s| {
        let hs: Vec<_> = (0..8)
            .map(|t| {
                let f = &f;
                let expect = &expect;
                s.spawn(move || {
                    let mut p = 0usize;
                    for k in 0..3 {
                        if (t + k) % 2 == 0 {
                            p = f.str_dict(1).unwrap().bytes().as_ptr() as usize;
                        }
                        let got = f.query().threads(2).finish().unwrap();
                        let (col, nulls) = get(&got, "sym");
                        assert_eq!(&resolve(col, nulls), expect);
                    }
                    if p == 0 {
                        p = f.str_dict(1).unwrap().bytes().as_ptr() as usize;
                    }
                    p
                })
            })
            .collect();
        hs.into_iter().map(|h| h.join().unwrap()).collect()
    });
    assert!(
        ptrs.windows(2).all(|w| w[0] == w[1]),
        "every thread sees the same decoded buffer"
    );
}

#[test]
fn non_utf8_dictionary_reads_as_binary() {
    let schema = Schema::new([Col::timestamp("ts"), Col::string("raw")]).unwrap();
    let bytes = unsafe {
        let mut w = ptr::null_mut();
        assert_eq!(ffi::aura_writer_open_buf(&mut w, schema.raw()), 0);
        let data = [0xffu8, 0xfe, b'o', b'k', 0xc3];
        let offs = [0i64, 2, 4, 5];
        let mut ids = [0i32; 3];
        assert_eq!(
            ffi::aura_writer_intern(w, 1, data.as_ptr(), offs.as_ptr(), 3, ids.as_mut_ptr()),
            0
        );
        assert_eq!(ids, [0, 1, 2]);
        // same strings again (plus one new) keep their ids
        let data2 = [b'o', b'k', b'n', b'e', b'w', 0xff, 0xfe];
        let offs2 = [0i64, 2, 5, 7];
        let mut ids2 = [0i32; 3];
        assert_eq!(
            ffi::aura_writer_intern(w, 1, data2.as_ptr(), offs2.as_ptr(), 3, ids2.as_mut_ptr()),
            0
        );
        assert_eq!(ids2, [1, 3, 0]);
        // argument errors: not a string column, decreasing offsets
        assert_eq!(
            ffi::aura_writer_intern(w, 0, data.as_ptr(), offs.as_ptr(), 3, ids.as_mut_ptr()),
            ffi::AURA_ERR_ARGS
        );
        let bad_offs = [0i64, 3, 2, 5];
        assert_eq!(
            ffi::aura_writer_intern(w, 1, data.as_ptr(), bad_offs.as_ptr(), 3, ids.as_mut_ptr()),
            ffi::AURA_ERR_ARGS
        );
        let ts = [10i64, 20, 30, 40, 50];
        let rid = [0i32, 1, 2, 3, 0];
        let cols = [
            ffi::AuraColIn {
                data: ts.as_ptr() as *const _,
                nulls: ptr::null(),
                input_is_f64: 0,
                hi: ptr::null(),
            },
            ffi::AuraColIn {
                data: rid.as_ptr() as *const _,
                nulls: ptr::null(),
                input_is_f64: 0,
                hi: ptr::null(),
            },
        ];
        let too_big = [0i32, 1, 2, 4, 0];
        let bad_cols = [
            cols[0],
            ffi::AuraColIn {
                data: too_big.as_ptr() as *const _,
                ..cols[1]
            },
        ];
        assert_eq!(
            ffi::aura_writer_write_batch(w, 5, 0, ptr::null(), bad_cols.as_ptr()),
            ffi::AURA_ERR_ARGS
        );
        assert_eq!(
            ffi::aura_writer_write_batch(w, 5, 0, ptr::null(), cols.as_ptr()),
            0
        );
        assert_eq!(ffi::aura_writer_finish(w), 0);
        let mut len = 0i64;
        let p = ffi::aura_writer_buf_data(w, &mut len);
        let v = std::slice::from_raw_parts(p, len as usize).to_vec();
        ffi::aura_writer_close(w);
        v
    };
    let f = File::from_bytes(bytes).unwrap();
    let all = f.query().finish().unwrap();
    let col = all.column("raw").unwrap();
    assert!(matches!(col, Column::Binary { .. }), "{col:?}");
    let d = f.str_dict(1).unwrap();
    let entries: Vec<&[u8]> = d.iter().collect();
    assert_eq!(entries, vec![&[0xff, 0xfe][..], b"ok", &[0xc3][..], b"new"]);
    let ts_only = f.query().columns(&["ts"]).finish().unwrap();
    assert_eq!(
        ts_only.column("ts").unwrap().as_i64().unwrap(),
        &[10, 20, 30, 40, 50]
    );
}

/* ---------- corruption ---------- */

/// Open + read everything; Ok only if the whole read succeeds
fn read_all(bytes: Vec<u8>, verify: bool) -> aura::Result<Batch> {
    let f = File::from_bytes_opts(bytes, verify)?;
    f.query().verify_crc(verify).finish()
}

#[test]
fn every_footer_byte_flip_is_rejected_or_harmless() {
    let orig = small_file();
    let good = read_all(orig.clone(), true).unwrap();
    let (dict_off, _) = footer_offsets(&orig);
    for verify in [true, false] {
        let (mut ok, mut err) = (0usize, 0usize);
        for pos in dict_off..orig.len() {
            for mask in [0x01u8, 0x80, 0xff] {
                let mut b = orig.clone();
                b[pos] ^= mask;
                match read_all(b, verify) {
                    Ok(got) => {
                        assert_eq!(
                            got.parent_rows(),
                            good.parent_rows(),
                            "byte {pos} mask {mask:#x} verify {verify}"
                        );
                        assert_eq!(
                            got.columns(),
                            good.columns(),
                            "byte {pos} mask {mask:#x} verify {verify}"
                        );
                        ok += 1;
                    }
                    Err(_) => err += 1,
                }
            }
        }
        eprintln!("footer flips (verify_crc={verify}): {} bytes x 3 masks: {ok} ok-identical, {err} rejected", orig.len() - dict_off);
        if verify {
            assert_eq!(
                ok, 0,
                "with CRC verification every footer flip must be rejected"
            );
        }
    }
}

#[test]
fn hostile_dictionary_records_with_valid_crcs() {
    // Every byte of a real dictionary record mutated, both CRCs recomputed: must decode or fail cleanly.
    for file in [small_file(), {
        // not one fixed-width layout (the widths vary), so the strings stay a dictionary rather than a template
        let rows: Vec<String> = (0..300)
            .map(|i| format!("sym{}/{}", (i * 37) % 300, i % 3))
            .collect();
        let r: Vec<&str> = rows.iter().map(|s| s.as_str()).collect();
        let b = Batch::new(vec![
            ("ts", Column::Int64((0..300).collect())),
            ("s", str_col(&r)),
        ])
        .unwrap();
        aura::write_to_vec(&b).unwrap()
    }] {
        let sec = dict_section(&file);
        let column = file_str_column(&file);
        let (mut ok, mut err) = (0usize, 0usize);
        for pos in 0..sec.len() - 4 {
            for mask in [0x01u8, 0x02, 0x10, 0x80, 0xff] {
                let mut s = sec.clone();
                s[pos] ^= mask;
                let l = s.len();
                let c = crc32(&s[..l - 4]);
                s[l - 4..].copy_from_slice(&c.to_le_bytes());
                let b = replace_dict_section(&file, &s);
                match File::from_bytes(b) {
                    Err(e) => {
                        assert_eq!(e.code(), ffi::AURA_ERR_CORRUPT);
                        err += 1;
                    }
                    Ok(f) => {
                        match f.str_dict(column) {
                            Ok(d) => {
                                assert_eq!(*d.offsets().last().unwrap() as usize, d.bytes().len());
                                ok += 1;
                            }
                            Err(e) => {
                                assert!(
                                    e.code() == ffi::AURA_ERR_CORRUPT
                                        || e.code() == ffi::AURA_ERR_NOMEM,
                                    "{e}"
                                );
                                err += 1;
                            }
                        }
                        let _ = f.query().finish();
                    }
                }
            }
        }
        eprintln!(
            "hostile record mutations ({} B record): {ok} decoded, {err} rejected",
            sec.len()
        );
    }
}

fn file_str_column(file: &[u8]) -> usize {
    let f = File::from_bytes(file.to_vec()).unwrap();
    let s = f.schema();
    (0..s.num_columns())
        .find(|&i| s.raw().columns[i].phys_kind == ffi::AURA_KIND_STR)
        .unwrap()
}

#[test]
fn handcrafted_hostile_records() {
    // A file with 2 strings "aa", "ab" (ids 0, 1); its dictionary record is swapped for hostile ones.
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        (
            "sym",
            Column::Str {
                ids: vec![0, 1, 0],
                dict: vec!["aa".into(), "ab".into()],
            },
        ),
    ])
    .unwrap();
    let file = aura::write_to_vec(&b).unwrap();
    // chunk = uv n | u8 byte_mode | lane prefix_len | lane len_delta | lane suffix bytes
    let chunk_m = |n: u64, mode: u8, pre: Vec<u8>, dlen: Vec<u8>, bytes: Vec<u8>| {
        let mut c = uv(n);
        c.push(mode);
        c.extend(pre);
        c.extend(dlen);
        c.extend(bytes);
        c
    };
    let chunk =
        |n: u64, pre: Vec<u8>, dlen: Vec<u8>, bytes: Vec<u8>| chunk_m(n, 0, pre, dlen, bytes);
    let a = b'a' as i64;
    let expect = vec![Some("aa".into()), Some("ab".into()), Some("aa".into())];
    // A valid hand-built record: "aa" then "ab" = prefix [0,1], len_delta [2,0], raw suffix bytes "aab"
    let valid = chunk(
        2,
        lane_sparse(0, &[(1, 1)]),
        lane_sparse(2, &[(1, 0)]),
        lane_sparse(a, &[(2, b'b' as i64)]),
    );
    let f = File::from_bytes(replace_dict_section(&file, &record(2, 4, &valid))).unwrap();
    assert_eq!(
        resolve(get(&f.query().finish().unwrap(), "sym").0, None),
        expect
    );
    // Same in delta mode: "ab"[1] is coded as 'b' - "aa"[1] = 1
    let valid_delta = chunk_m(
        2,
        1,
        lane_sparse(0, &[(1, 1)]),
        lane_sparse(2, &[(1, 0)]),
        lane_sparse(a, &[(2, 1)]),
    );
    let f = File::from_bytes(replace_dict_section(&file, &record(2, 4, &valid_delta))).unwrap();
    assert_eq!(
        resolve(get(&f.query().finish().unwrap(), "sym").0, None),
        expect
    );

    let open_err = |rec: Vec<u8>| {
        File::from_bytes(replace_dict_section(&file, &rec))
            .err()
            .map(|e| e.code())
    };
    let decode_err = |rec: Vec<u8>| {
        let f = File::from_bytes(replace_dict_section(&file, &rec)).unwrap();
        let e = f.str_dict(1).unwrap_err().code();
        assert_eq!(f.query().finish().unwrap_err().code(), e);
        assert!(f.query().columns(&["ts"]).finish().is_ok());
        e
    };
    let corrupt = Some(ffi::AURA_ERR_CORRUPT);

    // first entry of a chunk must have prefix 0
    assert_eq!(
        decode_err(record(
            2,
            4,
            &chunk(2, lane_const(1), lane_const(1), lane_const(a))
        )),
        ffi::AURA_ERR_CORRUPT
    );
    // prefix longer than the previous entry ("aa" then a 5-byte entry sharing 5 bytes)
    assert_eq!(
        decode_err(record(
            2,
            7,
            &chunk(
                2,
                lane_sparse(0, &[(1, 5)]),
                lane_sparse(2, &[(1, 3)]),
                lane_const(a)
            )
        )),
        ffi::AURA_ERR_CORRUPT
    );
    // prefix longer than the entry itself ("aa" then a 1-byte entry sharing 2 bytes)
    assert_eq!(
        decode_err(record(
            2,
            3,
            &chunk(
                2,
                lane_sparse(0, &[(1, 2)]),
                lane_sparse(2, &[(1, -1)]),
                lane_const(a)
            )
        )),
        ffi::AURA_ERR_CORRUPT
    );
    // lengths do not add up to total_bytes (too few / too many)
    assert_eq!(decode_err(record(2, 5, &valid)), ffi::AURA_ERR_CORRUPT);
    assert_eq!(decode_err(record(2, 3, &valid)), ffi::AURA_ERR_CORRUPT);
    // negative entry length ("aa" then length 2 - 3)
    assert_eq!(
        decode_err(record(
            2,
            4,
            &chunk(2, lane_const(0), lane_sparse(2, &[(1, -3)]), lane_const(a))
        )),
        ffi::AURA_ERR_CORRUPT
    );
    // huge length delta
    assert_eq!(
        decode_err(record(
            2,
            4,
            &chunk(
                2,
                lane_const(0),
                lane_sparse(2, &[(1, i64::MAX)]),
                lane_const(a)
            )
        )),
        ffi::AURA_ERR_CORRUPT
    );
    // byte value outside 0..=255, raw and after adding the delta-mode prediction ('a' + 200)
    assert_eq!(
        decode_err(record(
            2,
            4,
            &chunk(
                2,
                lane_sparse(0, &[(1, 1)]),
                lane_sparse(2, &[(1, 0)]),
                lane_const(300)
            )
        )),
        ffi::AURA_ERR_CORRUPT
    );
    assert_eq!(
        decode_err(record(
            2,
            4,
            &chunk_m(
                2,
                1,
                lane_sparse(0, &[(1, 1)]),
                lane_sparse(2, &[(1, 0)]),
                lane_sparse(a, &[(2, 200)])
            )
        )),
        ffi::AURA_ERR_CORRUPT
    );
    // unknown byte mode
    assert_eq!(
        decode_err(record(
            2,
            4,
            &chunk_m(
                2,
                2,
                lane_sparse(0, &[(1, 1)]),
                lane_sparse(2, &[(1, 0)]),
                lane_sparse(a, &[(2, 1)])
            )
        )),
        ffi::AURA_ERR_CORRUPT
    );
    // chunk with 0 entries, chunk with more entries than remain
    assert_eq!(
        decode_err(record(
            2,
            4,
            &chunk(0, lane_empty(), lane_empty(), lane_empty())
        )),
        ffi::AURA_ERR_CORRUPT
    );
    assert_eq!(
        decode_err(record(
            2,
            6,
            &chunk(
                3,
                lane_const(0),
                lane_sparse(2, &[(1, 0), (2, 0)]),
                lane_const(a)
            )
        )),
        ffi::AURA_ERR_CORRUPT
    );
    // trailing bytes after the last chunk
    let mut trailing = valid.clone();
    trailing.push(0);
    assert_eq!(decode_err(record(2, 4, &trailing)), ffi::AURA_ERR_CORRUPT);
    // count larger than the body could hold; total beyond the memory bound; empty dict with a body
    assert_eq!(open_err(record(1 << 20, 4, &valid)), corrupt);
    assert_eq!(open_err(record(2, 1 << 40, &valid)), corrupt);
    assert_eq!(open_err(record(0, 0, &valid)), corrupt);
    assert_eq!(open_err(record(1u64 << 31, 4, &vec![0u8; 40000])), corrupt);
    // record CRC is always checked
    let mut bad_crc = record(2, 4, &valid);
    let l = bad_crc.len();
    bad_crc[l - 1] ^= 1;
    assert_eq!(decode_err(bad_crc), ffi::AURA_ERR_CRC);

    // A well-formed dictionary with fewer entries than the blocks reference: decode_block rejects id 1
    let one = chunk(1, lane_const(0), lane_const(2), lane_const(a)); // "aa"
    let f = File::from_bytes(replace_dict_section(&file, &record(1, 2, &one))).unwrap();
    assert_eq!(f.str_dict(1).unwrap().len(), 1);
    assert_eq!(
        f.query().finish().unwrap_err().code(),
        ffi::AURA_ERR_CORRUPT
    );
    assert!(f.query().columns(&["ts"]).finish().is_ok());
}

#[test]
fn one_batch_zero_copy_matches_streaming_and_multi_chunk_lz() {
    // > 8 MiB of structured JSON spanning multiple 4 MiB LZ chunks
    let n = 10_000usize;
    let ts: Vec<i64> = (0..n as i64).map(|i| 1_700_000_000_000 + i * 100).collect();
    let payloads: Vec<String> = (0..n)
        .map(|i| {
            let mut s = format!("{{\"seq\":{i},\"sym\":\"SYM{}\",\"items\":[", i % 13);
            for k in 0..20 {
                if k > 0 {
                    s.push(',');
                }
                s.push_str(&format!(
                    "{{\"k\":{k},\"p\":\"{:.2}\",\"q\":{}}}",
                    100.0 + k as f64 * 0.25,
                    (i + k) % 97
                ));
            }
            s.push_str("]}");
            s
        })
        .collect();
    let batch = Batch::new(vec![
        ("ts", Column::Int64(ts.clone())),
        (
            "payload",
            Column::strings(payloads.iter().map(String::as_str)),
        ),
    ])
    .unwrap();

    // One-shot write_to_vec (uses AURA_W_ONE_BATCH + tstage_borrow)
    let one = aura::write_to_vec(&batch).unwrap();
    assert_eq!(one[4], 12, "multi-chunk JSON should use byte mode 2 (v12)");

    // Streaming Writer across two batches must match byte-for-byte
    let b1 = Batch::new(vec![
        ("ts", Column::Int64(ts[..4_000].to_vec())),
        (
            "payload",
            Column::strings(payloads[..4_000].iter().map(String::as_str)),
        ),
    ])
    .unwrap();
    let b2 = Batch::new(vec![
        ("ts", Column::Int64(ts[4_000..].to_vec())),
        (
            "payload",
            Column::strings(payloads[4_000..].iter().map(String::as_str)),
        ),
    ])
    .unwrap();
    let mut w = Writer::open_memory(&aura::WriteOptions::new()).unwrap();
    w.write_batch(&b1).unwrap();
    w.write_batch(&b2).unwrap();
    let streamed = w.finish_into_vec().unwrap();
    assert_eq!(one, streamed);

    // Bit-exact round-trip check
    let f = File::from_bytes(one).unwrap();
    let got = f.query().finish().unwrap();
    assert_eq!(got.parent_rows(), n);
    let col = got.column("payload").unwrap();
    for (i, want) in payloads.iter().enumerate() {
        assert_eq!(col.str_at(i).unwrap(), want.as_str(), "row {i}");
    }
}

#[test]
fn column_strings_first_seen_order_and_text_form_utf8_and_binary_fallback() {
    // 1. Column::strings preserves exact first-seen dictionary order across >2000 unique multi-byte
    //    UTF-8 entries and duplicates (exercises open-addressed table growth & rehash).
    let mut input = Vec::with_capacity(5000);
    let mut expected_dict = Vec::new();
    for i in 0..2500usize {
        let s = format!("ключ_€_{i}");
        expected_dict.push(s.clone());
        input.push(s);
        if i % 3 == 0 {
            input.push(expected_dict[i / 2].clone());
        }
    }
    let col = Column::strings(input.iter().map(String::as_str));
    match &col {
        Column::Str { ids, dict } => {
            assert_eq!(dict, &expected_dict);
            assert_eq!(ids.len(), input.len());
            for (r, &id) in ids.iter().enumerate() {
                assert_eq!(dict[id as usize], input[r]);
            }
        }
        other => panic!("expected Column::Str, got {other:?}"),
    }

    // 2. Template text_form=2 (AURA_TEXT_TEMPLATE, no dictionary -> o.dict_offsets == NULL) on BOTH
    //    valid UTF-8 (Column::Str) AND non-UTF-8 AURA_T_STRING (Column::Binary fallback in text_column_from_out).
    let n = 500usize;
    let ts: Vec<i64> = (0..n as i64).map(|i| 1000 + i).collect();
    let ok_want: Vec<String> = (0..n)
        .map(|i| {
            if i == n / 2 {
                "EX_αβγ_EXC".to_string()
            } else {
                format!("ORD-{i:06}")
            }
        })
        .collect();
    let ok_batch = Batch::new(vec![
        ("ts", Column::Int64(ts.clone())),
        ("txt", Column::strings(ok_want.iter().map(String::as_str))),
    ])
    .unwrap();
    let inspect_col1 = |bytes: &[u8], verify_crc: i32| -> (u8, u8) {
        unsafe {
            let mut fp = ptr::null_mut();
            assert_eq!(
                ffi::aura_file_open_mem(&mut fp, bytes.as_ptr(), bytes.len() as i64, verify_crc),
                0
            );
            let sc = &*ffi::aura_file_schema(fp);
            let out = (sc.columns[1].text_form, sc.columns[1].logical.type_);
            ffi::aura_file_close(fp);
            out
        }
    };

    let ok_bytes = aura::write_to_vec(&ok_batch).unwrap();
    let (ok_tf, ok_lt) = inspect_col1(&ok_bytes, 1);
    assert_eq!(
        (ok_tf, ok_lt),
        (2, ffi::AURA_T_STRING),
        "expected template text_form=2 so read.rs exercises text_column_from_out"
    );
    let ok_file = File::from_bytes(ok_bytes).unwrap();
    let ok_got = ok_file.query().finish().unwrap();
    assert_eq!(ok_got.parent_rows(), n);
    match ok_got.column("txt").unwrap() {
        Column::Str { .. } => {
            for (i, w) in ok_want.iter().enumerate() {
                assert_eq!(ok_got.column("txt").unwrap().str_at(i).unwrap(), w);
            }
        }
        other => panic!("expected Column::Str for valid UTF-8 text_form=2, got {other:?}"),
    }

    // Write the same template as Column::Binary with one non-UTF-8 exception row, then flip only
    // its logical type byte from AURA_T_BINARY (21) -> AURA_T_STRING (20) in the header to test
    // `text_column_from_out(o, false)` falling back cleanly to Column::Binary.
    let bad_want: Vec<Vec<u8>> = (0..n)
        .map(|i| {
            if i == n / 2 {
                vec![b'E', b'X', 0xff, 0xfe, 0x80]
            } else {
                format!("ORD-{i:06}").into_bytes()
            }
        })
        .collect();
    let bin_batch = Batch::new(vec![
        ("ts", Column::Int64(ts.clone())),
        (
            "txt",
            Column::Binary {
                ids: (0..n as i32).collect(),
                dict: bad_want.clone(),
            },
        ),
    ])
    .unwrap();
    let mut tf2_bad = aura::write_to_vec(&bin_batch).unwrap();
    let ref_str_bytes = aura::write_to_vec(
        &Batch::new(vec![
            ("ts", Column::Int64(ts.clone())),
            (
                "txt",
                Column::strings((0..n).map(|i| {
                    if i == n / 2 {
                        "EX___".to_string()
                    } else {
                        format!("ORD-{i:06}")
                    }
                })),
            ),
        ])
        .unwrap(),
    )
    .unwrap();
    let type_pos = (16..tf2_bad.len().min(ref_str_bytes.len()))
        .find(|&p| tf2_bad[p] == ffi::AURA_T_BINARY && ref_str_bytes[p] == ffi::AURA_T_STRING)
        .expect("locate column logical type byte in header");
    tf2_bad[type_pos] = ffi::AURA_T_STRING;
    let (tf2_tf, tf2_lt) = inspect_col1(&tf2_bad, 0);
    assert_eq!(tf2_tf, 2, "must exercise text_form=2");
    assert_eq!(
        tf2_lt,
        ffi::AURA_T_STRING,
        "must enter text_column_from_out with binary=false"
    );
    let tf2_file = File::from_bytes_opts(tf2_bad, false).unwrap();
    let tf2_got = tf2_file.query().finish().unwrap();
    assert_eq!(tf2_got.parent_rows(), n);
    match tf2_got.column("txt").unwrap() {
        Column::Binary { .. } => {
            for (i, w) in bad_want.iter().enumerate() {
                assert_eq!(
                    tf2_got.column("txt").unwrap().bytes_at(i).unwrap(),
                    w.as_slice()
                );
            }
        }
        other => panic!("expected Column::Binary fallback on non-UTF-8 text_form=2, got {other:?}"),
    }

    // 3. Dictionary-encoded non-UTF-8 string column via aura_writer_intern (o.dict_offsets != NULL).
    let mut bad_bytes = Vec::new();
    let mut bad_offs = vec![0i64];
    for w in &bad_want {
        bad_bytes.extend_from_slice(w);
        bad_offs.push(bad_bytes.len() as i64);
    }
    let schema = Schema::new([Col::timestamp("ts"), Col::string("bin_col")]).unwrap();
    let bad_file_bytes = unsafe {
        let mut w: *mut ffi::AuraWriter = ptr::null_mut();
        assert_eq!(ffi::aura_writer_open_buf(&mut w, schema.raw()), 0);
        let mut ids = vec![0i32; n];
        assert_eq!(
            ffi::aura_writer_intern(
                w,
                1,
                bad_bytes.as_ptr(),
                bad_offs.as_ptr(),
                n as i64,
                ids.as_mut_ptr()
            ),
            0
        );
        let cols = [
            ffi::AuraColIn {
                data: ts.as_ptr() as *const _,
                nulls: ptr::null(),
                input_is_f64: 0,
                hi: ptr::null(),
            },
            ffi::AuraColIn {
                data: ids.as_ptr() as *const _,
                nulls: ptr::null(),
                input_is_f64: 0,
                hi: ptr::null(),
            },
        ];
        assert_eq!(
            ffi::aura_writer_write_batch(w, n as i64, 0, ptr::null(), cols.as_ptr()),
            0
        );
        assert_eq!(ffi::aura_writer_finish(w), 0);
        let mut len = 0i64;
        let ptr_data = ffi::aura_writer_buf_data(w, &mut len);
        let out = std::slice::from_raw_parts(ptr_data, len as usize).to_vec();
        ffi::aura_writer_close(w);
        out
    };
    let bad_file = File::from_bytes(bad_file_bytes).unwrap();
    let bad_got = bad_file.query().finish().unwrap();
    assert_eq!(bad_got.parent_rows(), n);
    match bad_got.column("bin_col").unwrap() {
        Column::Binary { .. } => {
            for (i, w) in bad_want.iter().enumerate() {
                assert_eq!(
                    bad_got.column("bin_col").unwrap().bytes_at(i).unwrap(),
                    w.as_slice()
                );
            }
        }
        other => panic!("expected Column::Binary fallback for non-UTF-8 dict, got {other:?}"),
    }
}
