//! The logical types in the column descriptions (`docs/SPEC.md` 3.3): the caller's column order, float32
//! and float16 bit lanes read as floats, uint64 printed unsigned, binary text read as bytes, and damaged
//! descriptions refused.

use std::ffi::CString;
use std::process::Command;
use std::ptr;

use aura::{ffi, Column, ErrorKind, File, RAW_FLOAT_SCALE};

const NO: u16 = ffi::AURA_NO_COLUMN;

/// A file written through the C API whose stored column order differs from the caller's (`position`), with
/// the logical types the typed writer stores for these columns.
fn typed_file() -> Vec<u8> {
    // stored order: f32_bits, f16_bits, payload, u64 ; caller order: u64, f32_bits, f16_bits, payload
    let cols: [(&str, u8, u8, u8, u32); 4] = [
        (
            "f32_bits",
            ffi::AURA_KIND_INT64,
            ffi::AURA_COL_F32 | ffi::AURA_COL_UNSIGNED,
            ffi::AURA_T_FLOAT32,
            1,
        ),
        (
            "f16_bits",
            ffi::AURA_KIND_INT64,
            ffi::AURA_COL_UNSIGNED,
            ffi::AURA_T_FLOAT16,
            2,
        ),
        ("payload", ffi::AURA_KIND_STR, 0, ffi::AURA_T_BINARY, 3),
        ("u64", ffi::AURA_KIND_INT64, 0, ffi::AURA_T_UINT64, 0),
    ];
    let mut s = ffi::AuraSchema::boxed();
    let f32s: Vec<i64> = vec![
        i64::from(100.25f32.to_bits()),
        i64::from((-0.0f32).to_bits()),
        i64::from(f32::NAN.to_bits()),
    ];
    let f16s: Vec<i64> = vec![0x3e00, 0x8000, 0x7c00]; // 1.5, -0.0, +inf
    let u64s: Vec<i64> = vec![-6, 42, -1];
    unsafe {
        ffi::aura_schema_init(&mut *s);
        s.ts_column = ffi::AURA_TS_NONE;
        for (name, kind, flags, lt, pos) in cols {
            let n = CString::new(name).unwrap();
            let i = ffi::aura_schema_add_column(
                &mut *s,
                n.as_ptr(),
                kind,
                0,
                0,
                flags,
                0,
                NO,
                NO,
                0,
                NO,
            );
            assert!(i >= 0);
            s.columns[i as usize].logical = ffi::AuraLogical::of(lt);
            s.columns[i as usize].position = pos;
        }
        let mut w = ptr::null_mut();
        assert_eq!(ffi::aura_writer_open_buf(&mut w, &*s), 0);
        let words = [b"hello".as_slice(), b"world"];
        let mut bytes = Vec::new();
        let mut offs = vec![0i64];
        for x in words {
            bytes.extend_from_slice(x);
            offs.push(bytes.len() as i64);
        }
        let mut ids = [0i32; 2];
        assert_eq!(
            ffi::aura_writer_intern(w, 2, bytes.as_ptr(), offs.as_ptr(), 2, ids.as_mut_ptr()),
            0
        );
        let pay: Vec<i32> = vec![ids[0], ids[1], ids[0]];
        let cin = |p: *const std::ffi::c_void| ffi::AuraColIn {
            data: p,
            nulls: ptr::null(),
            input_is_f64: 0,
            hi: ptr::null(),
        };
        let cols = [
            cin(f32s.as_ptr() as *const _),
            cin(f16s.as_ptr() as *const _),
            cin(pay.as_ptr() as *const _),
            cin(u64s.as_ptr() as *const _),
        ];
        assert_eq!(
            ffi::aura_writer_write_batch(w, 3, 0, ptr::null(), cols.as_ptr()),
            0
        );
        assert_eq!(ffi::aura_writer_finish(w), 0);
        let mut len = 0i64;
        let p = ffi::aura_writer_buf_data(w, &mut len);
        let out = std::slice::from_raw_parts(p, len as usize).to_vec();
        ffi::aura_writer_close(w);
        out
    }
}

#[test]
fn read_follows_the_logical_types() {
    let file = File::from_bytes(typed_file()).unwrap();
    let got = file.query().finish().unwrap();
    let names: Vec<&str> = got.columns().iter().map(|c| c.name()).collect();
    assert_eq!(names, vec!["u64", "f32_bits", "f16_bits", "payload"]);

    let f32_col = got.column("f32_bits").unwrap();
    assert!(matches!(
        f32_col,
        Column::Float64 {
            scale: RAW_FLOAT_SCALE,
            ..
        }
    ));
    let f32_vals = f32_col.as_f64().unwrap();
    assert_eq!(f32_vals[0], 100.25);
    assert!(f32_vals[1] == 0.0 && f32_vals[1].is_sign_negative());
    assert!(f32_vals[2].is_nan());

    let f16_vals = got.column("f16_bits").unwrap().as_f64().unwrap();
    assert_eq!(f16_vals[0], 1.5);
    assert!(f16_vals[1] == 0.0 && f16_vals[1].is_sign_negative());
    assert_eq!(f16_vals[2], f64::INFINITY);

    assert!(matches!(
        got.column("payload").unwrap(),
        Column::Binary { .. }
    ));
    assert_eq!(
        got.column("payload").unwrap().bytes_at(0),
        Some(&b"hello"[..])
    );
}

#[test]
fn cli_head_formats_logical_types_and_uint64() {
    let dir = std::env::temp_dir().join(format!("aura-logical-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let path = dir.join("typed.aura");
    std::fs::write(&path, typed_file()).unwrap();
    let out = Command::new(env!("CARGO_BIN_EXE_aura"))
        .args(["head", path.to_str().unwrap()])
        .output()
        .unwrap();
    assert!(
        out.status.success(),
        "{}",
        String::from_utf8_lossy(&out.stderr)
    );
    let text = String::from_utf8_lossy(&out.stdout);
    let lines: Vec<&str> = text.lines().collect();
    assert_eq!(lines[0], "u64\tf32_bits\tf16_bits\tpayload");
    assert_eq!(lines[1], "18446744073709551610\t100.25\t1.5\thello");
    assert_eq!(lines[2], "42\t-0\t-0\tworld");
    std::fs::remove_file(&path).unwrap();
}

#[test]
fn a_logical_type_that_does_not_fit_the_column_is_refused() {
    let good = typed_file();
    // the type byte follows the name and the one-byte position of the first stored column (f32_bits)
    // (the last place the name stands: the plan text before the header spells it too)
    let at = good.windows(8).rposition(|w| w == b"f32_bits").unwrap() + 8 + 1;
    assert_eq!(good[at], ffi::AURA_T_FLOAT32);
    for bad_type in [ffi::AURA_T_FLOAT64, ffi::AURA_T_STRING, 24, 0xFF] {
        let mut b = good.clone();
        b[at] = bad_type;
        let hlen = u32::from_le_bytes(b[8..12].try_into().unwrap()) as usize;
        let c = unsafe {
            ffi::aura_crc32(
                b[16 + 512..].as_ptr(), // the plan text and the header, after the notes area
                hlen as i64,
                ffi::aura_crc32(b.as_ptr(), 12, 0),
            )
        };
        b[12..16].copy_from_slice(&c.to_le_bytes());
        let Err(err) = File::from_bytes(b) else {
            panic!("type {bad_type} was accepted")
        };
        assert_eq!(err.kind(), ErrorKind::Corrupt, "type {bad_type}: {err}");
    }
}

#[test]
fn a_decimal_float32_column_reads_back_as_its_floats() {
    // a float32 column stored at 2 decimals: reading gives the float32 values (ticks / 100 rounded to float32),
    // widened exactly, not the doubles ticks / 100
    let vals: [f32; 4] = [0.1, 1.17, -2.03, 33.33];
    let ticks: Vec<i64> = vals
        .iter()
        .map(|v| (f64::from(*v) * 100.0).round() as i64)
        .collect();
    let bytes = unsafe {
        let mut s = std::mem::zeroed::<ffi::AuraSchema>();
        ffi::aura_schema_init(&mut s);
        let n = std::ffi::CString::new("x").unwrap();
        let no = ffi::AURA_NO_COLUMN;
        assert!(
            ffi::aura_schema_add_column(
                &mut s,
                n.as_ptr(),
                ffi::AURA_KIND_FLOAT64,
                0,
                2,
                0,
                0,
                no,
                no,
                0,
                no
            ) >= 0
        );
        s.columns[0].logical.type_ = ffi::AURA_T_FLOAT32;
        s.ts_column = ffi::AURA_TS_NONE;
        let mut w = std::ptr::null_mut();
        assert_eq!(ffi::aura_writer_open_buf(&mut w, &s), 0);
        let cols = [ffi::AuraColIn {
            data: ticks.as_ptr() as *const _,
            nulls: std::ptr::null(),
            input_is_f64: 0,
            hi: std::ptr::null(),
        }];
        assert_eq!(
            ffi::aura_writer_write_batch(w, 4, 0, std::ptr::null(), cols.as_ptr()),
            0
        );
        assert_eq!(ffi::aura_writer_finish(w), 0);
        let mut len = 0i64;
        let p = ffi::aura_writer_buf_data(w, &mut len);
        let out = std::slice::from_raw_parts(p, len as usize).to_vec();
        ffi::aura_writer_close(w);
        out
    };
    let got = File::from_bytes(bytes).unwrap().query().finish().unwrap();
    let want: Vec<f64> = vals.iter().map(|&v| f64::from(v)).collect();
    assert_eq!(got.column("x").unwrap().as_f64().unwrap(), &want[..]);
}
