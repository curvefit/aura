//! Float storage: raw IEEE bits, exactness checks for decimal scales of explicit schemas (finding 5),
//! stated scales of the typed writer, and bit-exact `floats(true)` reads (finding 9).

use aura::{Batch, Col, Column, ErrorKind, File, Schema, Writer, RAW_FLOAT_SCALE};

/// Through an explicit schema (the column's scale as given)
fn write_floats(col: Column, _round: bool) -> aura::Result<Vec<f64>> {
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..col.len() as i64).collect())),
        ("x", col),
    ])?;
    let mut w = Writer::create_memory(&b.infer_schema()?)?;
    w.write_batch(&b)?;
    let got = File::from_bytes(w.finish_into_vec()?)?.query().finish()?;
    Ok(got.column("x").unwrap().as_f64().unwrap().to_vec())
}

const HOSTILE: [f64; 10] = [
    1.5,
    2.25,
    0.1,
    -0.0,
    f64::NAN,
    f64::INFINITY,
    -1e300,
    1e-300,
    5e-324,
    123456.789,
];

#[test]
fn raw_storage_is_bit_exact() {
    let mut v = HOSTILE.to_vec();
    v.push(f64::from_bits(0x7ff8_dead_beef_0001)); // NaN with a payload
    v.push(f64::NEG_INFINITY);
    assert!(matches!(
        Column::raw_f64(v.clone()),
        Column::Float64 { scale: 255, .. }
    ));
    assert_eq!(RAW_FLOAT_SCALE, 255);
    let got = write_floats(Column::raw_f64(v.clone()), false).unwrap();
    let a: Vec<u64> = v.iter().map(|x| x.to_bits()).collect();
    let b: Vec<u64> = got.iter().map(|x| x.to_bits()).collect();
    assert_eq!(a, b);
}

#[test]
fn inexact_decimal_values_are_errors_naming_column_row_and_value() {
    // -0.0 (row 3) is the first value that does not survive scale 2 bit for bit
    let e = write_floats(Column::decimal_f64(HOSTILE.to_vec(), 2), false).unwrap_err();
    assert_eq!(e.kind(), ErrorKind::OutOfRange);
    let msg = e.to_string();
    assert!(
        msg.contains("column 'x' row 3: -0.0 is not exactly representable with 2 decimals"),
        "{msg}"
    );
    assert!(msg.contains("with_exceptions"), "{msg}");

    let e = write_floats(Column::decimal_f64(vec![1.0, 2.0, f64::NAN], 0), false).unwrap_err();
    assert!(e.to_string().contains("row 2: NaN"), "{e}");
    let e = write_floats(Column::decimal_f64(vec![0.5, 0.125], 2), false).unwrap_err();
    assert!(e.to_string().contains("row 1: 0.125"), "{e}");
    let e = write_floats(Column::decimal_f64(vec![1e300], 0), false).unwrap_err();
    assert!(e.to_string().contains("row 0"), "{e}");

    // values that are exact at the scale round-trip bit for bit
    let exact = vec![1.5, 2.25, 0.1, -3.07, 123456.78, 0.0, -0.01];
    let got = write_floats(Column::decimal_f64(exact.clone(), 2), false).unwrap();
    let a: Vec<u64> = exact.iter().map(|x| x.to_bits()).collect();
    let b: Vec<u64> = got.iter().map(|x| x.to_bits()).collect();
    assert_eq!(a, b);
}

#[test]
fn null_rows_are_not_checked() {
    let s = Schema::new([Col::timestamp("ts"), Col::float("x", 1).nullable()]).unwrap();
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1, 2, 3])),
        ("x", Column::decimal_f64(vec![0.5, f64::NAN, 2.5], 1)),
    ])
    .unwrap()
    .with_nulls("x", vec![0, 1, 0])
    .unwrap();
    let mut w = Writer::create_memory(&s).unwrap();
    w.write_batch(&b).unwrap();
    let got = File::from_bytes(w.finish_into_vec().unwrap())
        .unwrap()
        .query()
        .finish()
        .unwrap();
    let x = got.column("x").unwrap().as_f64().unwrap();
    assert_eq!((x[0], x[2]), (0.5, 2.5));
    assert_eq!(got.nulls("x").unwrap(), &[0, 1, 0]);
}

#[test]
fn a_stated_scale_keeps_every_value_exactly() {
    // the typed writer (write_to_vec): a decimal_f64 column states its scale, and values off that grid
    // (-0.0, NaN with any payload, infinities, extra decimals) are exceptions, bit for bit
    let mut v = HOSTILE.to_vec();
    v.push(f64::from_bits(0x7ff8_dead_beef_0001));
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..v.len() as i64).collect())),
        ("x", Column::decimal_f64(v.clone(), 2)),
    ])
    .unwrap();
    let f = File::from_bytes(aura::write_to_vec(&b).unwrap()).unwrap();
    let info = f
        .schema()
        .column(f.schema().column_index("x").unwrap())
        .unwrap();
    assert_eq!((info.decimals, info.exceptions), (Some(2), true));
    let got = f.query().finish().unwrap();
    let a: Vec<u64> = v.iter().map(|x| x.to_bits()).collect();
    let g: Vec<u64> = got
        .column("x")
        .unwrap()
        .as_f64()
        .unwrap()
        .iter()
        .map(|x| x.to_bits())
        .collect();
    assert_eq!(a, g);
}

struct Rng(u64);
impl Rng {
    fn next(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9e3779b97f4a7c15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94d049bb133111eb);
        z ^ (z >> 31)
    }
}

#[test]
fn floats_true_divides_exactly_at_every_row_position() {
    // ticks as f64 / 10^s is the correctly rounded value; multiplying by 1/10^s is off by 1 ulp for a
    // large share of values, and the AVX2 body and the scalar tail used to disagree.
    let mut rng = Rng(42);
    for scale in 1u8..=15 {
        let n = 1003; // not a multiple of 4: exercises the scalar tail too
        let ticks: Vec<i64> = (0..n)
            .map(|_| (rng.next() % 4_000_000_000_000) as i64 - 2_000_000_000_000)
            .collect();
        let b = Batch::new(vec![
            ("ts", Column::Int64((0..n as i64).collect())),
            (
                "px",
                Column::Fixed64 {
                    values: ticks.clone(),
                    scale,
                },
            ),
        ])
        .unwrap();
        let f = File::from_bytes(aura::write_to_vec(&b).unwrap()).unwrap();
        let got = f.query().floats(true).finish().unwrap();
        let x = got.column("px").unwrap().as_f64().unwrap();
        let p10 = 10f64.powi(scale as i32);
        for (r, (&t, &v)) in ticks.iter().zip(x).enumerate() {
            assert_eq!(
                v.to_bits(),
                (t as f64 / p10).to_bits(),
                "scale {scale} row {r}: ticks {t} read as {v}"
            );
        }
    }
    // the report's example: 123456789 at scale 2 is 1234567.89 in every row
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..5).collect())),
        (
            "px",
            Column::Fixed64 {
                values: vec![123456789; 5],
                scale: 2,
            },
        ),
    ])
    .unwrap();
    let got = File::from_bytes(aura::write_to_vec(&b).unwrap())
        .unwrap()
        .query()
        .floats(true)
        .finish()
        .unwrap();
    assert!(got
        .column("px")
        .unwrap()
        .as_f64()
        .unwrap()
        .iter()
        .all(|&v| v == 1234567.89));
}

#[test]
fn depth_prices_divide_exactly() {
    let n = 41usize;
    let ticks: Vec<i64> = (0..n as i64).map(|i| 1_234_567_801 + i * 7).collect();
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64((0..n as i64).collect())),
            (
                "is_snapshot",
                Column::Bool((0..n).map(|i| i == 0).collect()),
            ),
        ],
        vec![("bids", -1, vec![1; n]), ("asks", 1, vec![0; n])],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: ticks.clone(),
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: vec![5; n],
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    let mut w = Writer::create_memory(&Schema::book(2, 0).unwrap()).unwrap();
    w.write_batch(&b).unwrap();
    let f = File::from_bytes(w.finish_into_vec().unwrap()).unwrap();
    let d = f.query().depth(1).unwrap();
    // the best bid of message m is the highest price seen so far
    for (m, &tick) in ticks.iter().enumerate() {
        assert_eq!(
            d.bid_px[m].to_bits(),
            (tick as f64 / 100.0).to_bits(),
            "message {m}"
        );
    }
}

#[test]
fn exceptions_keep_values_off_the_decimal_grid() {
    // 1-decimal prices; a few values miss the grid by one ULP, others are not decimals at all
    let mut v: Vec<f64> = (0..5000)
        .map(|i| (966_700 + (i * 7) % 900) as f64 / 10.0)
        .collect();
    for &(r, x) in &[
        (3usize, 96676.70000000001),
        (700, -0.0),
        (1500, f64::INFINITY),
        (2500, f64::from_bits(0x7ff8_dead_beef_0001)),
        (4999, 1e300),
    ] {
        v[r] = x;
    }
    let scale = 1;
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::float("px", scale).with_exceptions(),
    ])
    .unwrap();
    assert!(schema.column(1).unwrap().exceptions);
    let b = Batch::new(vec![
        ("ts", Column::Int64((0..v.len() as i64).collect())),
        ("px", Column::decimal_f64(v.clone(), scale)),
    ])
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&b).unwrap();
    let bytes = w.finish_into_vec().unwrap();
    let f = File::from_bytes(bytes.clone()).unwrap();
    for floats in [false, true] {
        let got = f.query().floats(floats).finish().unwrap();
        let a: Vec<u64> = v.iter().map(|x| x.to_bits()).collect();
        let g: Vec<u64> = got
            .column("px")
            .unwrap()
            .as_f64()
            .unwrap()
            .iter()
            .map(|x| x.to_bits())
            .collect();
        assert_eq!(a, g);
    }
    // the same prices as raw doubles take far more room
    let raw_schema = Schema::new([Col::timestamp("ts"), Col::float_raw("px")]).unwrap();
    let mut w = Writer::create_memory(&raw_schema).unwrap();
    w.write_batch(
        &Batch::new(vec![
            ("ts", Column::Int64((0..v.len() as i64).collect())),
            ("px", Column::raw_f64(v.clone())),
        ])
        .unwrap(),
    )
    .unwrap();
    let raw = w.finish_into_vec().unwrap();
    // (the price column's own bytes: the notes area and the plan text are the same fixed start in both files)
    let px = |b: Vec<u8>| File::from_bytes(b).unwrap().column_bytes().unwrap().0[1];
    let (dec, raw) = (px(bytes), px(raw));
    assert!(dec * 2 < raw, "{dec} vs {raw}");
    // exceptions are for decimal float columns only
    assert!(Schema::new([Col::int("n").with_exceptions()]).is_err());
    assert!(Schema::new([Col::float_raw("x").with_exceptions()]).is_err());
}
