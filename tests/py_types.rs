//! Interoperability with files carrying the Python binding's `aura:types` metadata (`docs/SPEC.md` 9.1).

use std::process::Command;

use aura::{Batch, Col, Column, ErrorKind, File, Schema, Writer, RAW_FLOAT_SCALE};

fn build_python_like_file(meta_json: &str) -> Vec<u8> {
    // Physical column order differs from logical `aura:types` order, as Python's planner does.
    let schema = Schema::new([
        Col::int("seq_str").nullable(),
        Col::int("clock"),
        Col::uuid("req_uuid"),
        Col::int("f32_bits"),
        Col::int("f16_bits"),
        Col::float("px_mark", 2),
        Col::float("px_null", 2).nullable(),
        Col::string("payload"),
        Col::int("u64"),
    ])
    .unwrap();

    let u0: [u8; 16] = [
        0x12, 0x3e, 0x45, 0x67, 0xe8, 0x9b, 0x12, 0xd3, 0xa4, 0x56, 0x42, 0x66, 0x14, 0x17, 0x40,
        0x00,
    ];
    let u1: [u8; 16] = [0xab; 16];
    let mark = -9_007_199_254_740_000.0f64 / 100.0;

    let batch = Batch::new(vec![
        ("seq_str", Column::Int64(vec![10001, 0, -42])),
        ("clock", Column::Int64(vec![93000125, 93001007, 160000000])),
        ("req_uuid", Column::Bytes16(vec![u0, u1, u0])),
        (
            "f32_bits",
            Column::Int64(vec![
                i64::from(100.25f32.to_bits()),
                i64::from((-0.0f32).to_bits()),
                i64::from(f32::NAN.to_bits()),
            ]),
        ),
        (
            "f16_bits",
            Column::Int64(vec![
                0x3e00, // 1.5
                0x8000, // -0.0
                0x7c00, // +inf
            ]),
        ),
        ("px_mark", Column::decimal_f64(vec![12.34, mark, 56.78], 2)),
        ("px_null", Column::decimal_f64(vec![9.50, 0.0, 10.25], 2)),
        ("payload", Column::strings(["hello", "world", "hello"])),
        ("u64", Column::Int64(vec![-6, 42, -1])),
    ])
    .unwrap()
    .with_nulls("seq_str", vec![0, 1, 0])
    .unwrap()
    .with_nulls("px_null", vec![0, 1, 0])
    .unwrap();

    let mut w = Writer::create_memory(&schema).unwrap();
    w.set_metadata("aura:types", meta_json.as_bytes()).unwrap();
    w.write_batch(&batch).unwrap();
    w.finish_into_vec().unwrap()
}

fn default_meta_json() -> String {
    let lit_hex = "09:30:00.000"
        .as_bytes()
        .iter()
        .map(|b| format!("{b:02x}"))
        .collect::<String>();
    format!(
        r#"{{"version":1,"columns":[
            {{"name":"u64","type":"uint64"}},
            {{"name":"clock","type":"string","tmpl":{{"lit":"{lit_hex}","digits":[0,1,3,4,6,7,9,10,11]}}}},
            {{"name":"seq_str","type":"string","int":true}},
            {{"name":"req_uuid","type":"string","uuid":"upper"}},
            {{"name":"f32_bits","type":"float","bits":true}},
            {{"name":"f16_bits","type":"halffloat","bits":true}},
            {{"name":"px_mark","type":"double","nan":"mark"}},
            {{"name":"px_null","type":"double","nan":"null"}},
            {{"name":"payload","type":"binary"}}
        ]}}"#
    )
}

#[test]
fn read_interprets_aura_types_and_raw_columns_opts_out() {
    let bytes = build_python_like_file(&default_meta_json());
    let file = File::from_bytes(bytes).unwrap();

    let got = file.query().finish().unwrap();
    let names: Vec<&str> = got.columns().iter().map(|c| c.name()).collect();
    assert_eq!(
        names,
        vec![
            "u64", "clock", "seq_str", "req_uuid", "f32_bits", "f16_bits", "px_mark", "px_null",
            "payload"
        ]
    );

    let clock = got.column("clock").unwrap();
    assert_eq!(clock.str_at(0), Some("09:30:00.125"));
    assert_eq!(clock.str_at(1), Some("09:30:01.007"));
    assert_eq!(clock.str_at(2), Some("16:00:00.000"));

    let seq = got.get("seq_str").unwrap();
    assert_eq!(seq.nulls(), Some(&[0u8, 1, 0][..]));
    assert_eq!(seq.data().str_at(0), Some("10001"));
    assert_eq!(seq.data().str_at(2), Some("-42"));

    let uu = got.column("req_uuid").unwrap();
    assert_eq!(uu.str_at(0), Some("123E4567-E89B-12D3-A456-426614174000"));
    assert_eq!(uu.str_at(1), Some("ABABABAB-ABAB-ABAB-ABAB-ABABABABABAB"));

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

    let px_mark = got.column("px_mark").unwrap().as_f64().unwrap();
    assert_eq!(px_mark[0], 12.34);
    assert!(px_mark[1].is_nan());
    assert_eq!(px_mark[2], 56.78);

    let px_null = got.get("px_null").unwrap();
    assert!(
        px_null.nulls().is_none(),
        "synthetic NaN null lane must be consumed"
    );
    let px_null_v = px_null.data().as_f64().unwrap();
    assert_eq!(px_null_v[0], 9.50);
    assert!(px_null_v[1].is_nan());
    assert_eq!(px_null_v[2], 10.25);

    assert!(matches!(
        got.column("payload").unwrap(),
        Column::Binary { .. }
    ));
    assert_eq!(
        got.column("payload").unwrap().bytes_at(0),
        Some(&b"hello"[..])
    );

    // Opt-out returns physical column order and raw stored values.
    let raw = file.query().raw_columns(true).finish().unwrap();
    let raw_names: Vec<&str> = raw.columns().iter().map(|c| c.name()).collect();
    assert_eq!(raw_names[0], "seq_str");
    assert_eq!(raw.column("clock").unwrap().as_i64().unwrap()[0], 93000125);
    assert!(raw.get("px_null").unwrap().nulls().is_some());
}

#[test]
fn cli_head_formats_aura_types_columns_and_uint64() {
    let dir = std::env::temp_dir().join(format!("aura-py-types-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();
    let path = dir.join("py.aura");
    std::fs::write(&path, build_python_like_file(&default_meta_json())).unwrap();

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
    assert_eq!(
        lines[0],
        "u64\tclock\tseq_str\treq_uuid\tf32_bits\tf16_bits\tpx_mark\tpx_null\tpayload"
    );
    assert_eq!(
        lines[1],
        "18446744073709551610\t09:30:00.125\t10001\t123E4567-E89B-12D3-A456-426614174000\t100.25\t1.5\t12.34\t9.5\thello"
    );
    assert_eq!(
        lines[2],
        "42\t09:30:01.007\t\\N\tABABABAB-ABAB-ABAB-ABAB-ABABABABABAB\t-0\t-0\tNaN\tNaN\tworld"
    );
    let _ = std::fs::remove_dir_all(&dir);
}

#[test]
fn damaged_aura_types_metadata_is_refused_without_panic() {
    let bad_jsons = [
        "{not json",
        r#"{"version":2,"columns":[]}"#,
        r#"{"version":1,"columns":[{"name":"px_mark","type":"timestamp[zz]"}]}"#,
        r#"{"version":1,"columns":[{"name":"clock","type":"string","tmpl":{"lit":"3031","digits":[0,99]}}]}"#,
        r#"{"version":1,"columns":[{"name":"px_mark","type":"double","nan":"maybe"}]}"#,
        r#"{"version":1,"columns":[{"name":"seq_str","type":"string","int":true,"uuid":"lower"}]}"#,
        r#"{"version":1,"columns":[{"name":"px_mark","type":"string"}]}"#,
    ];
    for bad in bad_jsons {
        let bytes = build_python_like_file(bad);
        let f = File::from_bytes(bytes).unwrap();
        let err = f.query().finish().unwrap_err();
        assert_eq!(err.kind(), ErrorKind::Corrupt, "{bad}: {err}");
    }
}
