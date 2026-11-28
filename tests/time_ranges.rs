//! `range()` and `time_range()` on time columns whose stored `i64`s do not sort like their values: raw
//! `f64` bits, `float32` / `float16` bit lanes and Python `uint64` (issue #14).

use std::ffi::CString;
use std::ops::Bound::{self, Excluded, Included, Unbounded};
use std::ptr;

use aura::{ffi, File};

/// A file with time column `t` (slot 0, `kind` / `flags` / `scale`) and `v` = row number, written through
/// the C API in blocks of 4 rows, with an optional `aura:types` entry for `t`.
fn file(kind: u8, scale: u8, flags: u8, t: &[i64], f64_input: bool, py_type: Option<&str>) -> File {
    let v: Vec<i64> = (0..t.len() as i64).collect();
    unsafe {
        let mut s = std::mem::zeroed::<ffi::AuraSchema>();
        ffi::aura_schema_init(&mut s);
        s.block_target = 4;
        for (name, k, sc, fl) in [("t", kind, scale, flags), ("v", ffi::AURA_KIND_INT64, 0, 0)] {
            let n = CString::new(name).unwrap();
            let i =
                ffi::aura_schema_add_slot(&mut s, n.as_ptr(), k, 0, sc, fl, 0, 255, 255, 0, 255);
            assert!(i >= 0);
        }
        s.ts_slot = 0;
        let mut w = ptr::null_mut();
        assert_eq!(ffi::aura_writer_open_buf(&mut w, &s), 0);
        if let Some(ty) = py_type {
            let json = format!(
                r#"{{"version": 1, "columns": [{{"name": "t", "type": "{ty}"{}}}, {{"name": "v", "type": "int64"}}]}}"#,
                if ty.contains("float") {
                    r#", "bits": true"#
                } else {
                    ""
                }
            );
            let k = CString::new("aura:types").unwrap();
            assert_eq!(
                ffi::aura_writer_set_meta(w, k.as_ptr(), json.as_ptr(), json.len() as u32),
                0
            );
        }
        let cols = [
            ffi::AuraColIn {
                data: t.as_ptr() as *const _,
                nulls: ptr::null(),
                input_is_f64: f64_input as u8,
                hi: ptr::null(),
            },
            ffi::AuraColIn {
                data: v.as_ptr() as *const _,
                nulls: ptr::null(),
                input_is_f64: 0,
                hi: ptr::null(),
            },
        ];
        assert_eq!(
            ffi::aura_writer_write_batch(w, t.len() as i64, 0, ptr::null(), cols.as_ptr()),
            0
        );
        assert_eq!(ffi::aura_writer_finish(w), 0);
        let mut len = 0i64;
        let p = ffi::aura_writer_buf_data(w, &mut len);
        let bytes = std::slice::from_raw_parts(p, len as usize).to_vec();
        ffi::aura_writer_close(w);
        File::from_bytes(bytes).unwrap()
    }
}

/// Row numbers read for `range`, through the full read (time column decoded as values), a read of `v`
/// only (time column decoded just for the filter) and the block selection the core makes.
fn rows(f: &File, lo: Bound<i64>, hi: Bound<i64>) -> Vec<i64> {
    let all = f.query().range((lo, hi)).finish().unwrap();
    let got = all.column("v").unwrap().as_i64().unwrap().to_vec();
    let only_v = f.query().columns(&["v"]).range((lo, hi)).finish().unwrap();
    assert_eq!(only_v.column("v").unwrap().as_i64().unwrap(), &got[..]);
    got
}

fn expect<T: PartialOrd + Copy>(vals: &[T], lo: Bound<T>, hi: Bound<T>) -> Vec<i64> {
    let ok_lo = |x: T| match lo {
        Included(b) => x >= b,
        Excluded(b) => x > b,
        Unbounded => true,
    };
    let ok_hi = |x: T| match hi {
        Included(b) => x <= b,
        Excluded(b) => x < b,
        Unbounded => true,
    };
    (0..vals.len() as i64)
        .filter(|&i| ok_lo(vals[i as usize]) && ok_hi(vals[i as usize]))
        .collect()
}

fn map<T, U>(b: Bound<T>, f: impl Fn(T) -> U) -> Bound<U> {
    match b {
        Included(x) => Included(f(x)),
        Excluded(x) => Excluded(f(x)),
        Unbounded => Unbounded,
    }
}

#[test]
fn raw_double_times_compare_as_doubles() {
    let vals: Vec<f64> = (0..20)
        .map(|i| -20.123456789 + 1.37 * i as f64)
        .chain([-0.0, 0.0, f64::NAN, -1e-300])
        .collect();
    let bits: Vec<i64> = vals.iter().map(|x| x.to_bits() as i64).collect();
    let f = file(ffi::AURA_KIND_FLOAT64, 255, 0, &bits, false, None);
    let (lo, hi) = f.time_range().unwrap();
    assert_eq!(
        (f64::from_bits(lo as u64), f64::from_bits(hi as u64)),
        (-20.123456789, -20.123456789 + 1.37 * 19.0)
    );
    let pts = [
        -21.0,
        -20.123456789,
        -12.0,
        -5.0,
        -0.0,
        0.0,
        1e-300,
        3.0,
        6.0,
    ];
    let bounds = |x: f64| [Included(x), Excluded(x)];
    for lo in pts.iter().flat_map(|&x| bounds(x)).chain([Unbounded]) {
        for hi in pts.iter().flat_map(|&x| bounds(x)).chain([Unbounded]) {
            let got = rows(
                &f,
                map(lo, |x: f64| x.to_bits() as i64),
                map(hi, |x: f64| x.to_bits() as i64),
            );
            let mut want = expect(&vals, lo, hi);
            if lo == Unbounded && hi == Unbounded {
                want = (0..vals.len() as i64).collect(); // no range: every row, NaN included
            }
            assert_eq!(got, want, "{lo:?} {hi:?}");
        }
    }
}

#[test]
fn uint64_times_compare_unsigned() {
    let vals: Vec<u64> = (0..16).map(|i| (1u64 << 63) - 700 + 100 * i).collect();
    let stored: Vec<i64> = vals.iter().map(|&x| x as i64).collect();
    let f = file(ffi::AURA_KIND_INT64, 0, 0, &stored, false, Some("uint64"));
    let (lo, hi) = f.time_range().unwrap();
    assert_eq!((lo as u64, hi as u64), (vals[0], vals[15]));
    let pts = [
        0,
        vals[0],
        vals[3],
        vals[7],
        vals[8],
        1 << 63,
        vals[15],
        u64::MAX,
    ];
    let bounds = |x: u64| [Included(x), Excluded(x)];
    for lo in pts.iter().flat_map(|&x| bounds(x)).chain([Unbounded]) {
        for hi in pts.iter().flat_map(|&x| bounds(x)).chain([Unbounded]) {
            let got = rows(&f, map(lo, |x: u64| x as i64), map(hi, |x: u64| x as i64));
            assert_eq!(got, expect(&vals, lo, hi), "{lo:?} {hi:?}");
        }
    }
}

#[test]
fn float32_and_float16_times_compare_as_floats() {
    let f32s: Vec<f32> = (0..16)
        .map(|i| -6.3 + i as f32 * 0.9)
        .chain([-0.0])
        .collect();
    let stored: Vec<i64> = f32s.iter().map(|x| i64::from(x.to_bits())).collect();
    let f = file(
        ffi::AURA_KIND_INT64,
        0,
        ffi::AURA_SF_F32,
        &stored,
        false,
        Some("float"),
    );
    let (lo, hi) = f.time_range().unwrap();
    assert_eq!(
        (f32::from_bits(lo as u32), f32::from_bits(hi as u32)),
        (f32s[0], f32s[15])
    );
    let pts = [-7.0f32, -6.3, -3.0, -0.0, 0.0, 0.9, 5.0, 8.1];
    let bounds = |x: f32| [Included(x), Excluded(x)];
    for lo in pts.iter().flat_map(|&x| bounds(x)).chain([Unbounded]) {
        for hi in pts.iter().flat_map(|&x| bounds(x)).chain([Unbounded]) {
            let got = rows(
                &f,
                map(lo, |x: f32| i64::from(x.to_bits())),
                map(hi, |x: f32| i64::from(x.to_bits())),
            );
            assert_eq!(got, expect(&f32s, lo, hi), "{lo:?} {hi:?}");
        }
    }
    let e = f.query().range(-1..).finish().unwrap_err();
    assert!(e.to_string().contains("float32 bit pattern"), "{e}");

    // float16: -6.5, -5.5, ..., 8.5 as bit patterns (exact in f16)
    let f16 = aura_f16_bits;
    let vals: Vec<f64> = (0..16).map(|i| -6.5 + i as f64).collect();
    let stored: Vec<i64> = vals.iter().map(|&x| i64::from(f16(x))).collect();
    let f = file(
        ffi::AURA_KIND_INT64,
        0,
        ffi::AURA_SF_UNSIGNED,
        &stored,
        false,
        Some("halffloat"),
    );
    let (lo, hi) = f.time_range().unwrap();
    assert_eq!((lo, hi), (stored[0], stored[15]));
    for (lo, hi) in [
        (-6.0, -2.0),
        (-3.0, 3.0),
        (0.0, 0.0),
        (-0.0, 8.5),
        (2.0, 100.0),
    ] {
        let got = rows(
            &f,
            Included(i64::from(f16(lo))),
            Included(i64::from(f16(hi))),
        );
        assert_eq!(got, expect(&vals, Included(lo), Included(hi)), "{lo} {hi}");
    }
}

/// Bits of `x` as an IEEE half (x must be exact in f16: here, small multiples of 0.5).
fn aura_f16_bits(x: f64) -> u16 {
    if x == 0.0 {
        return if x.is_sign_negative() { 0x8000 } else { 0 };
    }
    let sign = if x < 0.0 { 0x8000 } else { 0 };
    let a = x.abs();
    let e = a.log2().floor() as i32;
    let mant = ((a / 2f64.powi(e) - 1.0) * 1024.0).round() as u16;
    sign | (((e + 15) as u16) << 10) | mant
}

#[test]
fn plain_integer_times_keep_their_ranges() {
    let vals: Vec<i64> = (0..16).map(|i| -40 + 7 * i).collect();
    let f = file(ffi::AURA_KIND_INT64, 0, 0, &vals, false, None);
    assert_eq!(f.time_range(), Some((-40, 65)));
    for (lo, hi) in [
        (Included(-40), Excluded(0)),
        (Excluded(-40), Included(i64::MAX)),
        (Unbounded, Excluded(i64::MIN)),
    ] {
        assert_eq!(rows(&f, lo, hi), expect(&vals, lo, hi), "{lo:?} {hi:?}");
    }
}
