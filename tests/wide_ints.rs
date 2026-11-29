//! 128-bit integers (an `Int64` column with exceptions, as the Python binding writes `decimal128`):
//! `ReadBuilder`, `Scanner`, `aura verify` and `aura head` (issue #16).

use std::process::Command;
use std::ptr;

use aura::{ffi, Batch, Col, Column, File, Schema, Writer};

/// Values at scale 2: the first block (4 rows) needs the high word, the second fits i64.
const WIDE: [i128; 8] = [
    12_345_678_901_234_567_890_123_456, // 123456789012345678901234.56
    -9_999_999_999_999_999_999_999_999_999,
    i64::MAX as i128 + 1,
    -(1i128 << 100),
    i64::MIN as i128,
    -100,
    0,
    i64::MAX as i128,
];

/// A file with a time column and a 128-bit decimal column `d` (an `Int64` column with exceptions, which
/// only the C API and the Python binding write), in blocks of 4 rows so one block holds only 64-bit values.
fn wide_file(vals: &[i128]) -> Vec<u8> {
    let schema = Schema::new([Col::timestamp("ts"), Col::price("d", 2)])
        .unwrap()
        .with_block_size(4);
    let mut raw = *schema.raw();
    raw.columns[1].column_flags |= ffi::AURA_COL_EXCEPTIONS;
    let ts: Vec<i64> = (0..vals.len() as i64).collect();
    let lo: Vec<i64> = vals.iter().map(|&v| v as i64).collect();
    let hi: Vec<i64> = vals.iter().map(|&v| (v >> 64) as i64).collect();
    unsafe {
        let mut w = ptr::null_mut();
        assert_eq!(ffi::aura_writer_open_buf(&mut w, &raw), 0);
        let cols = [
            ffi::AuraColIn {
                data: ts.as_ptr() as *const _,
                nulls: ptr::null(),
                input_is_f64: 0,
                hi: ptr::null(),
            },
            ffi::AuraColIn {
                data: lo.as_ptr() as *const _,
                nulls: ptr::null(),
                input_is_f64: 0,
                hi: hi.as_ptr(),
            },
        ];
        let n = vals.len() as i64;
        assert_eq!(
            ffi::aura_writer_write_batch(w, n, 0, ptr::null(), cols.as_ptr()),
            0
        );
        assert_eq!(ffi::aura_writer_finish(w), 0);
        let mut len = 0i64;
        let p = ffi::aura_writer_buf_data(w, &mut len);
        let v = std::slice::from_raw_parts(p, len as usize).to_vec();
        ffi::aura_writer_close(w);
        v
    }
}

/// `ticks / 10^2` as exact decimal text.
fn dec2(v: i128) -> String {
    let m = v.unsigned_abs();
    format!("{}{}.{:02}", if v < 0 { "-" } else { "" }, m / 100, m % 100)
}

#[test]
fn read_builder_returns_values_beyond_i64() {
    let f = File::from_bytes(wide_file(&WIDE)).unwrap();
    let got = f.query().finish().unwrap();
    assert_eq!(got.parent_rows(), WIDE.len());
    let d = got.column("d").unwrap();
    assert_eq!(
        d,
        &Column::Fixed128 {
            values: WIDE.to_vec(),
            scale: 2
        }
    );
    assert_eq!(d.as_i128(), Some(&WIDE[..]));
    assert_eq!(d.as_i64(), None);

    // rows that all fit i64 read as before
    let narrow: Vec<i64> = WIDE[4..].iter().map(|&v| v as i64).collect();
    let got = f.query().range(4..=7).finish().unwrap();
    assert_eq!(
        got.column("d").unwrap(),
        &Column::Fixed64 {
            values: narrow,
            scale: 2
        }
    );
    // a range is applied to the 128-bit values too
    let got = f.query().range(2..=5).finish().unwrap();
    assert_eq!(got.column("d").unwrap().as_i128(), Some(&WIDE[2..6]));
    // as floats the core converts the full value
    let got = f.query().floats(true).finish().unwrap();
    let fv = got.column("d").unwrap().as_f64().unwrap();
    for (a, &b) in fv.iter().zip(&WIDE) {
        let want = b as f64 / 100.0;
        assert!((a - want).abs() <= want.abs() * 1e-15, "{a} vs {want}");
    }
}

#[test]
fn scanner_exposes_the_high_words() {
    let f = File::from_bytes(wide_file(&WIDE)).unwrap();
    let mut sc = f.into_scanner().unwrap();
    let d = sc.schema().column_index("d").unwrap();
    let ts = sc.schema().column_index("ts").unwrap();
    let mut got = Vec::new();
    while let Some(blk) = sc.next_block().unwrap() {
        let lo = blk.i64_slice(d).unwrap();
        let hi = blk.hi_slice(d).unwrap();
        assert_eq!(hi.len(), lo.len());
        assert!(blk.hi_slice(ts).is_none());
        for r in 0..blk.parent_rows() {
            got.push(blk.i128_at(d, r).unwrap());
            assert_eq!(
                blk.i128_at(ts, r),
                Some(i128::from(blk.i64_slice(ts).unwrap()[r]))
            );
        }
        assert_eq!(blk.i128_at(d, blk.parent_rows()), None);
    }
    assert_eq!(got, WIDE);
}

#[test]
fn a_128_bit_column_is_written_by_the_typed_writer_only() {
    let vals = vec![1, i128::from(i64::MAX) * 1000, -(1i128 << 100), 2];
    let b = Batch::new(vec![(
        "d",
        Column::Fixed128 {
            values: vals.clone(),
            scale: 2,
        },
    )])
    .unwrap();
    let f = File::from_bytes(aura::write_to_vec(&b).unwrap()).unwrap();
    let got = f.query().finish().unwrap();
    assert_eq!(got.column("d").unwrap().as_i128().unwrap(), &vals[..]);
    let schema = Schema::new([Col::price("d", 2)]).unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    let e = w.write_batch(&b).unwrap_err();
    assert!(e.to_string().contains("can be read but not written"), "{e}");
}

#[test]
fn verify_passes_and_head_prints_exact_decimals() {
    let dir = std::env::temp_dir().join(format!("aura-wide-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let p = dir.join("wide.aura");
    std::fs::write(&p, wide_file(&WIDE)).unwrap();
    let run = |args: &[&str]| {
        Command::new(env!("CARGO_BIN_EXE_aura"))
            .args(args)
            .arg(&p)
            .output()
            .unwrap()
    };
    let v = run(&["verify"]);
    assert!(v.status.success(), "{}", String::from_utf8_lossy(&v.stderr));
    let h = run(&["head", "-n", "10"]);
    assert!(h.status.success(), "{}", String::from_utf8_lossy(&h.stderr));
    let text = String::from_utf8_lossy(&h.stdout).into_owned();
    let cells: Vec<&str> = text
        .lines()
        .skip(1)
        .map(|l| l.split('\t').nth(1).unwrap())
        .collect();
    let want: Vec<String> = WIDE.iter().map(|&v| dec2(v)).collect();
    assert_eq!(cells, want);
    let _ = std::fs::remove_dir_all(&dir);
}
