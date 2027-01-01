#![cfg(feature = "arrow")]

use arrow_array::{Array, FixedSizeListArray, Float64Array, Int64Array, StringArray};
use aura::arrow_bridge::{file_arrow_schema, file_time_column, ArrowScanOptions, AuraArrowScanner};
use aura::{write_with, Batch, Column, File, FilterValue, TimeBound, WriteOptions};

fn tmp_dir(tag: &str) -> std::path::PathBuf {
    let dir = std::env::temp_dir().join(format!("aura_arrow_bridge_{tag}_{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    dir
}

#[test]
fn arrow_scanner_pushdowns_and_early_limit() {
    let dir = tmp_dir("scan");
    let mut paths = Vec::new();
    for part in 0..2 {
        let base = (part * 300) as i64;
        let ts: Vec<i64> = (0..300).map(|i| (base + i) * 1_000).collect();
        let sym: Vec<String> = (0..300)
            .map(|i| if i % 2 == 0 { "AAPL" } else { "MSFT" }.to_string())
            .collect();
        let px: Vec<f64> = (0..300).map(|i| 100.0 + (i as f64) * 0.25).collect();
        let batch = Batch::new(vec![
            ("ts", Column::Int64(ts)),
            ("sym", Column::strings(sym)),
            ("px", Column::raw_f64(px)),
        ])
        .unwrap();
        let p = dir.join(format!("part_{part}.aura"));
        let opts = WriteOptions::new().block_size(100);
        write_with(&p, &batch, &opts).unwrap();
        paths.push(p);
    }

    let first = File::open(&paths[0]).unwrap();
    let schema = file_arrow_schema(&first, None).unwrap();
    assert_eq!(schema.fields().len(), 3);
    assert_eq!(file_time_column(&first).as_deref(), Some("ts"));

    // 1. Projection pushdown + early limit stops after 1st block (out of 6 total blocks).
    let mut opts = ArrowScanOptions::new();
    opts.projection = Some(vec![0, 2]);
    opts.limit = Some(40);
    let mut scanner = AuraArrowScanner::try_new(paths.clone(), schema.clone(), opts).unwrap();
    let batches: Vec<_> = (&mut scanner).collect::<aura::Result<Vec<_>>>().unwrap();
    assert_eq!(scanner.blocks_decoded(), 1);
    let total_rows: usize = batches.iter().map(|b| b.num_rows()).sum();
    assert_eq!(total_rows, 40);
    assert_eq!(batches[0].num_columns(), 2);
    assert_eq!(batches[0].schema().field(0).name(), "ts");
    assert_eq!(batches[0].schema().field(1).name(), "px");

    // 2. Time range + equality filter pushdown across both files.
    let mut opts2 = ArrowScanOptions::new();
    opts2.start = Some(TimeBound::Int(150_000));
    opts2.end = Some(TimeBound::Int(449_000));
    opts2.filters = vec![("sym".to_string(), vec![FilterValue::Text("MSFT".into())])];
    let scanner2 = AuraArrowScanner::try_new(paths.clone(), schema.clone(), opts2).unwrap();
    let batches2: Vec<_> = scanner2.collect::<aura::Result<Vec<_>>>().unwrap();
    let mut ts_out = Vec::new();
    for b in &batches2 {
        let ts_arr = b.column(0).as_any().downcast_ref::<Int64Array>().unwrap();
        let sym_arr = b.column(1).as_any().downcast_ref::<StringArray>().unwrap();
        for i in 0..b.num_rows() {
            assert_eq!(sym_arr.value(i), "MSFT");
            ts_out.push(ts_arr.value(i));
        }
    }
    assert_eq!(ts_out.len(), 150);
    assert_eq!(*ts_out.first().unwrap(), 151_000);
    assert_eq!(*ts_out.last().unwrap(), 449_000);

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn arrow_scanner_order_book_depth() {
    let dir = tmp_dir("book");
    let p = dir.join("book.aura");
    let batch = Batch::new(vec![
        (
            "ts",
            Column::Int64(vec![1000, 1000, 1000, 1000, 2000, 2000]),
        ),
        ("side", Column::strings(["B", "B", "A", "A", "B", "A"])),
        (
            "price",
            Column::raw_f64(vec![100.0, 99.5, 100.5, 101.0, 100.25, 100.75]),
        ),
        (
            "qty",
            Column::raw_f64(vec![10.0, 20.0, 15.0, 25.0, 5.0, 8.0]),
        ),
    ])
    .unwrap();
    let opts = WriteOptions::new().book(aura::Book::new());
    write_with(&p, &batch, &opts).unwrap();

    let f = File::open(&p).unwrap();
    let schema = file_arrow_schema(&f, Some(2)).unwrap();
    assert_eq!(
        schema
            .fields()
            .iter()
            .map(|f| f.name().as_str())
            .collect::<Vec<_>>(),
        vec!["ts", "bid_px", "bid_qty", "ask_px", "ask_qty"]
    );

    let mut scan_opts = ArrowScanOptions::new();
    scan_opts.depth = Some(2);
    scan_opts.projection = Some(vec![0, 1, 3]); // ts, bid_px, ask_px
    let scanner = AuraArrowScanner::try_new(vec![p.clone()], schema, scan_opts).unwrap();
    let batches: Vec<_> = scanner.collect::<aura::Result<Vec<_>>>().unwrap();
    assert_eq!(batches.len(), 1);
    let b = &batches[0];
    assert_eq!(b.num_rows(), 2);
    assert_eq!(b.num_columns(), 3);

    let ts = b.column(0).as_any().downcast_ref::<Int64Array>().unwrap();
    assert_eq!(ts.values(), &[1000, 2000]);

    let bid_px = b
        .column(1)
        .as_any()
        .downcast_ref::<FixedSizeListArray>()
        .unwrap();
    let row0 = bid_px.value(0);
    let row0_f64 = row0.as_any().downcast_ref::<Float64Array>().unwrap();
    assert_eq!(row0_f64.values(), &[100.0, 99.5]);
    let row1 = bid_px.value(1);
    let row1_f64 = row1.as_any().downcast_ref::<Float64Array>().unwrap();
    assert_eq!(row1_f64.values(), &[100.25, 100.0]);

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn arrow_scanner_depth_of_a_book_with_gaps() {
    use arrow_array::BooleanArray;
    let dir = tmp_dir("gaps");
    let p = dir.join("gaps.aura");
    // 1 snapshot, 2 the first message after a gap, 3 a snapshot
    let batch = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 1, 2, 3, 3])),
        ("side", Column::strings(["bid", "ask", "bid", "bid", "ask"])),
        ("price", Column::Int64(vec![90, 110, 85, 95, 100])),
        ("qty", Column::Int64(vec![1, 1, 4, 3, 3])),
        (
            "is_snapshot",
            Column::Bool(vec![true, true, false, true, true]),
        ),
        ("gap", Column::Bool(vec![false, false, true, false, false])),
    ])
    .unwrap();
    let opts = WriteOptions::new().time_column("ts").book(
        aura::Book::new()
            .side("side")
            .price("price")
            .qty("qty")
            .snapshot("is_snapshot")
            .gap("gap"),
    );
    write_with(&p, &batch, &opts).unwrap();
    let f = File::open(&p).unwrap();
    let schema = file_arrow_schema(&f, Some(1)).unwrap();
    let names: Vec<_> = schema.fields().iter().map(|f| f.name().clone()).collect();
    assert_eq!(names.last().unwrap(), "book_unknown");
    let mut scan_opts = ArrowScanOptions::new();
    scan_opts.depth = Some(1);
    let scanner = AuraArrowScanner::try_new(vec![p], schema, scan_opts).unwrap();
    let batches: Vec<_> = scanner.collect::<aura::Result<Vec<_>>>().unwrap();
    let b = &batches[0];
    let unknown = b
        .column(b.num_columns() - 1)
        .as_any()
        .downcast_ref::<BooleanArray>()
        .unwrap();
    assert_eq!(
        (0..unknown.len())
            .map(|i| unknown.value(i))
            .collect::<Vec<_>>(),
        [false, true, false]
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn arrow_scanner_zero_copy_survives_scanner_drop_and_slices() {
    use arrow_array::{ArrayRef, BinaryArray, BooleanArray, Decimal128Array};

    let dir = tmp_dir("zc_drop");
    let p = dir.join("multi.aura");
    let n = 400usize;
    let ts: Vec<i64> = (0..n).map(|i| 1_700_000_000 + i as i64 * 10).collect();
    let px: Vec<f64> = (0..n).map(|i| 100.0 + i as f64 * 0.125).collect();
    let dec: Vec<i64> = (0..n).map(|i| 50_000 + i as i64 * 7).collect();
    let flag: Vec<bool> = (0..n).map(|i| (i % 3) == 0).collect();
    let sym: Vec<String> = (0..n).map(|i| format!("SYM_{}", i % 19)).collect();
    let raw: Vec<Vec<u8>> = (0..n)
        .map(|i| vec![0xffu8, (i & 0xff) as u8, 0x00, 0xfe])
        .collect();
    let sym_nulls: Vec<u8> = (0..n).map(|i| u8::from(i % 11 == 0)).collect();

    let batch = Batch::new(vec![
        ("ts", Column::Int64(ts.clone())),
        ("px", Column::raw_f64(px.clone())),
        (
            "dec",
            Column::Fixed64 {
                values: dec.clone(),
                scale: 3,
            },
        ),
        ("flag", Column::Bool(flag.clone())),
        ("sym", Column::strings(sym.iter().map(String::as_str))),
        (
            "raw",
            Column::Binary {
                ids: (0..n as i32).collect(),
                dict: raw.clone(),
            },
        ),
    ])
    .unwrap()
    .with_nulls("sym", sym_nulls.clone())
    .unwrap();
    write_with(&p, &batch, &WriteOptions::new().block_size(128)).unwrap();

    let f = File::open(&p).unwrap();
    let schema = file_arrow_schema(&f, None).unwrap();
    drop(f);

    let scanner =
        AuraArrowScanner::try_new(vec![p.clone()], schema.clone(), ArrowScanOptions::new())
            .unwrap();
    let batches: Vec<_> = scanner.collect::<aura::Result<Vec<_>>>().unwrap();
    assert!(batches.len() >= 3);

    // Retain sliced individual columns after dropping both the scanner, original RecordBatches,
    // and the backing file on disk to prove OwnedAuraResult keeps slabs alive until last drop.
    let mut kept_cols: Vec<(usize, Vec<ArrayRef>)> = Vec::new();
    for b in batches {
        let len = b.num_rows();
        let cols: Vec<ArrayRef> = (0..b.num_columns())
            .map(|c| b.column(c).slice(0, len))
            .collect();
        kept_cols.push((len, cols));
    }
    let _ = std::fs::remove_dir_all(&dir);

    let mut row = 0usize;
    for (len, cols) in &kept_cols {
        let ts_a = cols[0].as_any().downcast_ref::<Int64Array>().unwrap();
        let px_a = cols[1].as_any().downcast_ref::<Float64Array>().unwrap();
        let dec_a = cols[2].as_any().downcast_ref::<Decimal128Array>().unwrap();
        let fl_a = cols[3].as_any().downcast_ref::<BooleanArray>().unwrap();
        let sy_a = cols[4].as_any().downcast_ref::<StringArray>().unwrap();
        let rw_a = cols[5].as_any().downcast_ref::<BinaryArray>().unwrap();
        for i in 0..*len {
            assert_eq!(ts_a.value(i), ts[row]);
            assert_eq!(px_a.value(i), px[row]);
            assert_eq!(dec_a.value(i), dec[row] as i128);
            assert_eq!(fl_a.value(i), flag[row]);
            if sym_nulls[row] != 0 {
                assert!(sy_a.is_null(i));
            } else {
                assert_eq!(sy_a.value(i), sym[row]);
            }
            assert_eq!(rw_a.value(i), raw[row].as_slice());
            row += 1;
        }
    }
    assert_eq!(row, n);
}

#[test]
fn arrow_scanner_reordered_projection_and_invalid_utf8_rejection() {
    use aura::ffi;
    use std::ffi::CString;

    let dir = tmp_dir("proj_utf8");
    let p_proj = dir.join("proj.aura");
    let batch = Batch::new(vec![
        ("a", Column::Int64(vec![10, 20, 30])),
        ("b", Column::strings(["x", "y", "z"])),
        ("c", Column::raw_f64(vec![1.5, 2.5, 3.5])),
    ])
    .unwrap();
    write_with(&p_proj, &batch, &WriteOptions::new()).unwrap();
    let f = File::open(&p_proj).unwrap();
    let schema = file_arrow_schema(&f, None).unwrap();
    drop(f);

    // Reordered projection [2, 0] must match fields by name cleanly.
    let mut opts = ArrowScanOptions::new();
    opts.projection = Some(vec![2, 0]);
    let scanner = AuraArrowScanner::try_new(vec![p_proj], schema, opts).unwrap();
    let out: Vec<_> = scanner.collect::<aura::Result<Vec<_>>>().unwrap();
    assert_eq!(out.len(), 1);
    assert_eq!(out[0].schema().field(0).name(), "c");
    assert_eq!(out[0].schema().field(1).name(), "a");
    let c_arr = out[0]
        .column(0)
        .as_any()
        .downcast_ref::<Float64Array>()
        .unwrap();
    let a_arr = out[0]
        .column(1)
        .as_any()
        .downcast_ref::<Int64Array>()
        .unwrap();
    assert_eq!(c_arr.values(), &[1.5, 2.5, 3.5]);
    assert_eq!(a_arr.values(), &[10, 20, 30]);

    // Write raw invalid UTF-8 bytes into an AURA_T_STRING column via `aura_writer_intern`;
    // zero-copy Arrow scan must still validate UTF-8 and return Err instead of exposing invalid &str.
    let p_bad = dir.join("bad_utf8.aura");
    let c_path = CString::new(p_bad.to_str().unwrap()).unwrap();
    let bad_aura_schema =
        aura::Schema::new([aura::Col::timestamp("ts"), aura::Col::string("s")]).unwrap();
    let mut w: *mut ffi::AuraWriter = std::ptr::null_mut();
    unsafe {
        assert_eq!(
            ffi::aura_writer_open_file(&mut w, c_path.as_ptr(), bad_aura_schema.raw()),
            0
        );
        let bytes: [u8; 5] = [b'o', b'k', 0xff, 0xfe, b'!'];
        let offs: [i64; 3] = [0, 2, 5];
        let mut ids = [0i32; 2];
        assert_eq!(
            ffi::aura_writer_intern(w, 1, bytes.as_ptr(), offs.as_ptr(), 2, ids.as_mut_ptr()),
            0
        );
        let ts = [10i64, 20];
        let cols = [
            ffi::AuraColIn {
                data: ts.as_ptr() as *const _,
                nulls: std::ptr::null(),
                input_is_f64: 0,
                hi: std::ptr::null(),
            },
            ffi::AuraColIn {
                data: ids.as_ptr() as *const _,
                nulls: std::ptr::null(),
                input_is_f64: 0,
                hi: std::ptr::null(),
            },
        ];
        assert_eq!(
            ffi::aura_writer_write_batch(w, 2, 0, std::ptr::null(), cols.as_ptr()),
            0
        );
        assert_eq!(ffi::aura_writer_finish(w), 0);
        ffi::aura_writer_close(w);
    }

    let fb = File::open(&p_bad).unwrap();
    let bad_schema = file_arrow_schema(&fb, None).unwrap();
    drop(fb);
    let mut bad_scanner =
        AuraArrowScanner::try_new(vec![p_bad], bad_schema, ArrowScanOptions::new()).unwrap();
    let err = bad_scanner.next().unwrap();
    assert!(
        err.is_err(),
        "invalid UTF-8 in AURA_T_STRING must fail Arrow validation"
    );

    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn aura_col_to_arrow_handles_unaligned_buffers_and_all_types() {
    use arrow_array::{
        Decimal128Array, FixedSizeBinaryArray, Float64Array, Int64Array, LargeBinaryArray,
        LargeStringArray, StringArray,
    };
    use arrow_schema::DataType;
    use aura::arrow_bridge::aura_col_to_arrow;
    use aura::ffi;
    use std::os::raw::c_void;

    // Helper: pack slice of bytes at odd offset (+1) to guarantee unaligned pointer for 4/8/16B types.
    let unaligned = |bytes: &[u8]| -> Vec<u8> {
        let mut v = Vec::with_capacity(bytes.len() + 1);
        v.push(0xAA);
        v.extend_from_slice(bytes);
        v
    };
    let make_out = |len: i64| ffi::AuraArrayOut {
        name: std::ptr::null(),
        column: 0,
        type_: ffi::AuraLogical::of(ffi::AURA_T_INT64),
        length: len,
        null_count: 0,
        validity: std::ptr::null(),
        values: std::ptr::null(),
        values_type: 0,
        value_bytes: 0,
        offsets: std::ptr::null(),
        offsets_width: 0,
        list_size: 0,
        dict_len: 0,
        dict_bytes: std::ptr::null(),
        dict_offsets: std::ptr::null(),
        dict_offsets_width: 0,
    };

    // 1. Unaligned Int64 & Float64
    let i64_vals = [11i64, -22, 33, i64::MAX];
    let i64_raw: Vec<u8> = i64_vals.iter().flat_map(|v| v.to_ne_bytes()).collect();
    let i64_u = unaligned(&i64_raw);
    let mut out = make_out(4);
    out.values = unsafe { i64_u.as_ptr().add(1) as *const c_void };
    out.value_bytes = 8;
    assert_eq!((out.values as usize) % 8, 1);
    let arr = aura_col_to_arrow(&out, &DataType::Int64).unwrap();
    assert_eq!(
        arr.as_any().downcast_ref::<Int64Array>().unwrap().values(),
        &i64_vals
    );

    let f64_vals = [1.25f64, -3.5, 42000.5, 0.0];
    let f64_raw: Vec<u8> = f64_vals.iter().flat_map(|v| v.to_ne_bytes()).collect();
    let f64_u = unaligned(&f64_raw);
    out.values = unsafe { f64_u.as_ptr().add(1) as *const c_void };
    let arr = aura_col_to_arrow(&out, &DataType::Float64).unwrap();
    assert_eq!(
        arr.as_any()
            .downcast_ref::<Float64Array>()
            .unwrap()
            .values(),
        &f64_vals
    );

    // 2. Unaligned Decimal128 (16-byte direct, 8-byte widen, 4-byte widen)
    let d16_vals = [
        1_000_000_000_000_000_000_123i128,
        -987_654_321_000_000_000_000i128,
    ];
    let d16_raw: Vec<u8> = d16_vals.iter().flat_map(|v| v.to_ne_bytes()).collect();
    let d16_u = unaligned(&d16_raw);
    let mut out_d = make_out(2);
    out_d.values = unsafe { d16_u.as_ptr().add(1) as *const c_void };
    out_d.value_bytes = 16;
    let arr = aura_col_to_arrow(&out_d, &DataType::Decimal128(30, 4)).unwrap();
    assert_eq!(
        arr.as_any()
            .downcast_ref::<Decimal128Array>()
            .unwrap()
            .values(),
        &d16_vals
    );

    let d8_vals = [123456i64, -789012];
    let d8_raw: Vec<u8> = d8_vals.iter().flat_map(|v| v.to_ne_bytes()).collect();
    let d8_u = unaligned(&d8_raw);
    out_d.values = unsafe { d8_u.as_ptr().add(1) as *const c_void };
    out_d.value_bytes = 8;
    let arr = aura_col_to_arrow(&out_d, &DataType::Decimal128(18, 2)).unwrap();
    assert_eq!(
        arr.as_any()
            .downcast_ref::<Decimal128Array>()
            .unwrap()
            .values(),
        &[123456i128, -789012i128]
    );

    let d4_vals = [100i32, -200];
    let d4_raw: Vec<u8> = d4_vals.iter().flat_map(|v| v.to_ne_bytes()).collect();
    let d4_u = unaligned(&d4_raw);
    out_d.values = unsafe { d4_u.as_ptr().add(1) as *const c_void };
    out_d.value_bytes = 4;
    let arr = aura_col_to_arrow(&out_d, &DataType::Decimal128(9, 2)).unwrap();
    assert_eq!(
        arr.as_any()
            .downcast_ref::<Decimal128Array>()
            .unwrap()
            .values(),
        &[100i128, -200i128]
    );

    // 3. Unaligned Utf8, LargeUtf8, LargeBinary (both 4B and 8B offsets) & FixedSizeBinary
    let text = b"alpha_beta!";
    let o32_raw: Vec<u8> = [0i32, 6, 11].iter().flat_map(|v| v.to_ne_bytes()).collect();
    let o64_raw: Vec<u8> = [0i64, 6, 11].iter().flat_map(|v| v.to_ne_bytes()).collect();
    let o32_u = unaligned(&o32_raw);
    let o64_u = unaligned(&o64_raw);

    let mut out_s = make_out(2);
    out_s.values = text.as_ptr() as *const c_void;
    for (w, ptr_u) in [(4u8, &o32_u), (8u8, &o64_u)] {
        out_s.offsets_width = w;
        out_s.offsets = unsafe { ptr_u.as_ptr().add(1) as *const c_void };
        let s32 = aura_col_to_arrow(&out_s, &DataType::Utf8).unwrap();
        let s32 = s32.as_any().downcast_ref::<StringArray>().unwrap();
        assert_eq!((s32.value(0), s32.value(1)), ("alpha_", "beta!"));

        let s64 = aura_col_to_arrow(&out_s, &DataType::LargeUtf8).unwrap();
        let s64 = s64.as_any().downcast_ref::<LargeStringArray>().unwrap();
        assert_eq!((s64.value(0), s64.value(1)), ("alpha_", "beta!"));

        let b64 = aura_col_to_arrow(&out_s, &DataType::LargeBinary).unwrap();
        let b64 = b64.as_any().downcast_ref::<LargeBinaryArray>().unwrap();
        assert_eq!(
            (b64.value(0), b64.value(1)),
            (&b"alpha_"[..], &b"beta!"[..])
        );
    }

    let fb_raw = [1u8, 2, 3, 4, 5, 6, 7, 8];
    let fb_u = unaligned(&fb_raw);
    let mut out_fb = make_out(2);
    out_fb.values = unsafe { fb_u.as_ptr().add(1) as *const c_void };
    let fb = aura_col_to_arrow(&out_fb, &DataType::FixedSizeBinary(4)).unwrap();
    let fb = fb.as_any().downcast_ref::<FixedSizeBinaryArray>().unwrap();
    assert_eq!(
        (fb.value(0), fb.value(1)),
        (&[1, 2, 3, 4][..], &[5, 6, 7, 8][..])
    );
}

#[test]
fn arrow_scanner_zero_copy_decimal128_fixed_binary_and_large_types() {
    use arrow_array::{Decimal128Array, FixedSizeBinaryArray, LargeBinaryArray, LargeStringArray};
    use arrow_schema::{DataType, Field, Schema as ArrowSchema};
    use aura::ffi;
    use std::ffi::CString;
    use std::os::raw::c_void;
    use std::sync::Arc;

    let dir = tmp_dir("zc_types");
    let p = dir.join("wide_types.aura");
    let c_path = CString::new(p.to_str().unwrap()).unwrap();
    let c_dec = CString::new("dec16").unwrap();
    let c_fb = CString::new("tag4").unwrap();
    let c_str = CString::new("txt").unwrap();
    let c_bin = CString::new("bin").unwrap();

    let mut dec_t = ffi::AuraLogical::of(ffi::AURA_T_DECIMAL);
    dec_t.dec_width = 16;
    dec_t.dec_precision = 30;
    dec_t.dec_scale = 6;
    let mut fb_t = ffi::AuraLogical::of(ffi::AURA_T_FIXED_BINARY);
    fb_t.fixed_width = 4;

    let specs = [
        ffi::AuraColumnSpec {
            name: c_dec.as_ptr(),
            type_: dec_t,
        },
        ffi::AuraColumnSpec {
            name: c_fb.as_ptr(),
            type_: fb_t,
        },
        ffi::AuraColumnSpec {
            name: c_str.as_ptr(),
            type_: ffi::AuraLogical::of(ffi::AURA_T_STRING),
        },
        ffi::AuraColumnSpec {
            name: c_bin.as_ptr(),
            type_: ffi::AuraLogical::of(ffi::AURA_T_BINARY),
        },
    ];

    let dec_vals: [i128; 3] = [
        1_000_000_000_000_000_000_001i128,
        -2_000_000_000_000_000_000_002i128,
        3_000_000_000_000_000_000_003i128,
    ];
    let fb_vals: [u8; 12] = *b"AAAABBBBCCCC";
    let str_bytes = b"one__two___three";
    let str_offs: [i32; 4] = [0, 5, 11, 16];
    let bin_bytes: [u8; 6] = [0xff, 0x00, 0xfe, 0x01, 0x02, 0x80];
    let bin_offs: [i32; 4] = [0, 2, 4, 6];

    let mut w: *mut ffi::AuraWriter = std::ptr::null_mut();
    unsafe {
        assert_eq!(
            ffi::aura_writer_open(&mut w, c_path.as_ptr(), specs.as_ptr(), 4, std::ptr::null()),
            0
        );
        let mut a_dec = ffi::AuraArrayIn::EMPTY;
        a_dec.values = dec_vals.as_ptr() as *const c_void;
        let mut a_fb = ffi::AuraArrayIn::EMPTY;
        a_fb.values = fb_vals.as_ptr() as *const c_void;
        let mut a_str = ffi::AuraArrayIn::EMPTY;
        a_str.values = str_bytes.as_ptr() as *const c_void;
        a_str.offsets = str_offs.as_ptr() as *const c_void;
        let mut a_bin = ffi::AuraArrayIn::EMPTY;
        a_bin.values = bin_bytes.as_ptr() as *const c_void;
        a_bin.offsets = bin_offs.as_ptr() as *const c_void;
        let arrs = [a_dec, a_fb, a_str, a_bin];
        assert_eq!(ffi::aura_writer_write(w, arrs.as_ptr(), 3), 0);
        assert_eq!(ffi::aura_writer_finish(w), 0);
        ffi::aura_writer_close(w);
    }

    // Request Decimal128(30,6), FixedSizeBinary(4), LargeUtf8, and LargeBinary via zero-copy scanner.
    let target_schema = Arc::new(ArrowSchema::new(vec![
        Field::new("dec16", DataType::Decimal128(30, 6), true),
        Field::new("tag4", DataType::FixedSizeBinary(4), true),
        Field::new("txt", DataType::LargeUtf8, true),
        Field::new("bin", DataType::LargeBinary, true),
    ]));
    let scanner =
        AuraArrowScanner::try_new(vec![p.clone()], target_schema, ArrowScanOptions::new()).unwrap();
    let batches: Vec<_> = scanner.collect::<aura::Result<Vec<_>>>().unwrap();
    // Drop scanner and delete backing file before reading zero-copy Arrow buffers.
    let _ = std::fs::remove_dir_all(&dir);
    assert_eq!(batches.len(), 1);
    let b = &batches[0];
    assert_eq!(
        b.column(0)
            .as_any()
            .downcast_ref::<Decimal128Array>()
            .unwrap()
            .values(),
        &dec_vals
    );
    let fb = b
        .column(1)
        .as_any()
        .downcast_ref::<FixedSizeBinaryArray>()
        .unwrap();
    assert_eq!(
        (fb.value(0), fb.value(1), fb.value(2)),
        (&b"AAAA"[..], &b"BBBB"[..], &b"CCCC"[..])
    );
    let ls = b
        .column(2)
        .as_any()
        .downcast_ref::<LargeStringArray>()
        .unwrap();
    assert_eq!(
        (ls.value(0), ls.value(1), ls.value(2)),
        ("one__", "two___", "three")
    );
    let lb = b
        .column(3)
        .as_any()
        .downcast_ref::<LargeBinaryArray>()
        .unwrap();
    assert_eq!(
        (lb.value(0), lb.value(1), lb.value(2)),
        (
            &[0xffu8, 0x00][..],
            &[0xfeu8, 0x01][..],
            &[0x02u8, 0x80][..]
        )
    );
}

#[test]
fn aura_col_to_arrow_boundary_validation_rejects_null_negative_overflow_and_bad_offsets() {
    use arrow_schema::DataType;
    use aura::arrow_bridge::aura_col_to_arrow;
    use aura::ffi;
    use std::os::raw::c_void;

    let make_out = |len: i64| ffi::AuraArrayOut {
        name: std::ptr::null(),
        column: 0,
        type_: ffi::AuraLogical::of(ffi::AURA_T_INT64),
        length: len,
        null_count: 0,
        validity: std::ptr::null(),
        values: std::ptr::null(),
        values_type: 0,
        value_bytes: 0,
        offsets: std::ptr::null(),
        offsets_width: 0,
        list_size: 0,
        dict_len: 0,
        dict_bytes: std::ptr::null(),
        dict_offsets: std::ptr::null(),
        dict_offsets_width: 0,
    };

    // 1. Blocker 1: Decimal128 widen (value_bytes = 4, 8) and 16B with null values & length > 0 -> Err (no UB).
    for wb in [4u32, 8, 16] {
        let mut out = make_out(2);
        out.value_bytes = wb;
        assert!(
            aura_col_to_arrow(&out, &DataType::Decimal128(18, 2)).is_err(),
            "Decimal128 value_bytes={wb} with null values and len=2 must fail"
        );
        // Empty 0-row Decimal128 with null values remains valid.
        let mut empty = make_out(0);
        empty.value_bytes = wb;
        let arr = aura_col_to_arrow(&empty, &DataType::Decimal128(18, 2)).unwrap();
        assert_eq!(arr.len(), 0);
    }

    // 2. Blocker 2: negative col.length and huge overflowing col.length -> Err (no wrap/UB/panic).
    let dummy_bytes = [0u8; 64];
    let dummy_ptr = dummy_bytes.as_ptr() as *const c_void;
    for bad_len in [-1i64, i64::MIN, i64::MAX] {
        for dt in [
            DataType::Int64,
            DataType::Float64,
            DataType::Decimal128(18, 2),
            DataType::FixedSizeBinary(4),
            DataType::Utf8,
            DataType::LargeUtf8,
            DataType::Binary,
            DataType::LargeBinary,
        ] {
            let mut out = make_out(bad_len);
            out.values = dummy_ptr;
            out.value_bytes = 8;
            out.offsets = dummy_ptr;
            out.offsets_width = 8;
            assert!(
                aura_col_to_arrow(&out, &dt).is_err(),
                "col.length={bad_len} for {dt:?} must return Err"
            );
        }
        // FixedSizeList overflow / negative length & negative list_size
        let mut out_list = make_out(bad_len);
        out_list.values = dummy_ptr;
        out_list.values_type = ffi::AURA_T_FLOAT64;
        out_list.list_size = 4;
        assert!(
            aura_col_to_arrow(&out_list, &DataType::Int64).is_err(),
            "list col.length={bad_len} must return Err"
        );
    }
    // Decimal128 widen capacity overflow guard (n * 16 > isize::MAX)
    for wb in [4u32, 8] {
        let mut out = make_out((isize::MAX as i64) / 8);
        out.values = dummy_ptr;
        out.value_bytes = wb;
        assert!(aura_col_to_arrow(&out, &DataType::Decimal128(18, 2)).is_err());
    }
    // Primitive & Boolean null values with length > 0 -> Err (never panics on empty buffer).
    assert!(aura_col_to_arrow(&make_out(2), &DataType::Int64).is_err());
    assert!(aura_col_to_arrow(&make_out(2), &DataType::Boolean).is_err());
    assert!(aura_col_to_arrow(&make_out(2), &DataType::FixedSizeBinary(4)).is_err());
    let mut huge_list = make_out(2);
    huge_list.list_size = u32::MAX;
    assert!(aura_col_to_arrow(&huge_list, &DataType::Int64).is_err());

    // 3. Medium 1: null col.offsets with offsets_width = 0, 4, 8 across Utf8/LargeUtf8/Binary/LargeBinary.
    for dt in [
        DataType::Utf8,
        DataType::LargeUtf8,
        DataType::Binary,
        DataType::LargeBinary,
    ] {
        for ow in [0u8, 4, 8] {
            // length > 0 -> Err (never panics in OffsetBuffer::new)
            let mut out = make_out(2);
            out.offsets_width = ow;
            assert!(
                aura_col_to_arrow(&out, &dt).is_err(),
                "null offsets with len=2, offsets_width={ow}, dt={dt:?} must return Err"
            );
            // length == 0 -> valid empty array (matches 0-row C AuraResult)
            let mut empty = make_out(0);
            empty.offsets_width = ow;
            let arr = aura_col_to_arrow(&empty, &dt).unwrap();
            assert_eq!(arr.len(), 0);
        }
    }

    // 4. Medium 2: invalid offsets_width = 2 -> Err; negative i64 offset -(1<<32)+5 -> Err (no truncation).
    let text = b"hello_world";
    let ok_offs = [0i64, 5, 11];
    for dt in [
        DataType::Utf8,
        DataType::LargeUtf8,
        DataType::Binary,
        DataType::LargeBinary,
    ] {
        let mut bad_w = make_out(2);
        bad_w.values = text.as_ptr() as *const c_void;
        bad_w.offsets = ok_offs.as_ptr() as *const c_void;
        bad_w.offsets_width = 2;
        assert!(
            aura_col_to_arrow(&bad_w, &dt).is_err(),
            "offsets_width=2 for {dt:?} must return Err"
        );
    }

    // Trap: -(1i64 << 32) + 5 truncates via `as i32` to +5 if unchecked!
    let trap_mid = [0i64, -(1i64 << 32) + 5, 11];
    let trap_end = [0i64, 5, -(1i64 << 32) + 11];
    let trap_neg = [0i64, -1, 5];
    let trap_nonmono = [0i64, 8, 5];
    for offs in [&trap_mid, &trap_end, &trap_neg, &trap_nonmono] {
        for dt in [DataType::Utf8, DataType::Binary] {
            let mut out = make_out(2);
            out.values = text.as_ptr() as *const c_void;
            out.offsets = offs.as_ptr() as *const c_void;
            out.offsets_width = 8;
            assert!(
                aura_col_to_arrow(&out, &dt).is_err(),
                "invalid 64-bit offsets {offs:?} for {dt:?} must return Err"
            );
        }
    }
    // Non-empty offsets with null values -> Err; all-empty offsets [0, 0, 0] with null values -> Ok(["", ""]).
    let nonempty_offs = [0i32, 2, 5];
    let mut null_vals = make_out(2);
    null_vals.offsets = nonempty_offs.as_ptr() as *const c_void;
    null_vals.offsets_width = 4;
    assert!(aura_col_to_arrow(&null_vals, &DataType::Utf8).is_err());

    let zero_offs = [0i32, 0, 0];
    let mut empty_strs = make_out(2);
    empty_strs.offsets = zero_offs.as_ptr() as *const c_void;
    empty_strs.offsets_width = 4;
    let arr = aura_col_to_arrow(&empty_strs, &DataType::Utf8).unwrap();
    let sa = arr.as_any().downcast_ref::<StringArray>().unwrap();
    assert_eq!((sa.value(0), sa.value(1)), ("", ""));
}
