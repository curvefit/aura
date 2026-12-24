//! Decimals stored at the places each block needs (docs/SPEC.md 4.7), written and read through the Rust API, the
//! `aura` command and `aura port`.

use std::process::Command;

use aura::{write_to_vec, Batch, Column, File};

/// Values of `scale` places whose digits end at 2, 5, 0 or 8 places by turns, with signs, one off its grid, and the
/// largest and smallest of 128 bits
fn values(n: usize, scale: u32) -> Vec<i128> {
    let mut x = 1_000_003i128;
    let mut v: Vec<i128> = (0..n)
        .map(|k| {
            x += (k as i128 * 7919) % 121 - 60;
            let places = [2, 2, 5, 2, 0, 8][k / 700 % 6];
            let t = x * 10i128.pow(scale - places);
            if k % 3 == 0 {
                -t
            } else {
                t
            }
        })
        .collect();
    v[5] += 1;
    v[n - 2] = i128::MAX;
    v[n - 1] = i128::MIN;
    v
}

#[test]
fn a_decimal_batch_round_trips_at_every_scale() {
    for scale in [18u8, 20, 30] {
        let vals = values(9000, u32::from(scale));
        let col = Column::Fixed128 {
            values: vals.clone(),
            scale,
        };
        let raw = write_to_vec(&Batch::new(vec![("d", col.clone())]).unwrap()).unwrap();
        assert_eq!(raw[4], 14, "scale {scale}");
        assert!(raw.len() < 9000 * 4, "scale {scale}: {} bytes", raw.len());
        let f = File::from_bytes(raw).unwrap();
        assert_eq!(f.query().finish().unwrap().column("d").unwrap(), &col);
        let part = f.query().rows([0, 5, 700, 8998, 8999]).finish().unwrap();
        let part = part.column("d").unwrap().as_i128().unwrap().to_vec();
        assert_eq!(part, [0, 5, 700, 8998, 8999].map(|k: usize| vals[k]));
    }
}

/// Whatever places the blocks are stored at, `decimals` is the scale of the integers a read gives, and a double is
/// that integer over a power of ten, each rounded to a double first (docs/SPEC.md 4.6)
#[test]
fn decimals_and_doubles_are_those_of_the_type() {
    for (scale, power) in [(18u8, 1e18), (30, 1e30)] {
        let vals = values(9000, u32::from(scale));
        let col = Column::Fixed128 {
            values: vals.clone(),
            scale,
        };
        let raw = write_to_vec(&Batch::new(vec![("d", col)]).unwrap()).unwrap();
        assert_eq!(raw[4], 14);
        let f = File::from_bytes(raw).unwrap();
        assert_eq!(f.schema().columns()[0].decimals, Some(scale));
        let got = f.query().floats(true).finish().unwrap();
        let Column::Float64 { values: got, .. } = got.column("d").unwrap() else {
            panic!("not doubles")
        };
        let want: Vec<u64> = vals.iter().map(|&v| (v as f64 / power).to_bits()).collect();
        assert_eq!(got.iter().map(|v| v.to_bits()).collect::<Vec<_>>(), want);
    }
}

#[test]
fn head_prints_the_exact_decimal() {
    let dir = std::env::temp_dir().join(format!("aura-places-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let path = dir.join("d.aura");
    let col = Column::Fixed128 {
        values: vec![-15 * 10i128.pow(18), 1, 123 * 10i128.pow(20), i128::MAX],
        scale: 20,
    };
    std::fs::write(
        &path,
        write_to_vec(&Batch::new(vec![("d", col)]).unwrap()).unwrap(),
    )
    .unwrap();
    let out = Command::new(env!("CARGO_BIN_EXE_aura"))
        .arg("head")
        .arg(&path)
        .output()
        .unwrap();
    let text = String::from_utf8(out.stdout).unwrap();
    for want in [
        "-0.15000000000000000000",
        "0.00000000000000000001",
        "123.00000000000000000000",
        "1701411834604692317.31687303715884105727",
    ] {
        assert!(text.contains(want), "{want} is not in\n{text}");
    }
    let info = Command::new(env!("CARGO_BIN_EXE_aura"))
        .arg("info")
        .arg(&path)
        .output()
        .unwrap();
    let text = String::from_utf8(info.stdout).unwrap();
    assert!(
        text.contains(" 20+exc "),
        "the decimals of the type are not in\n{text}"
    );
    std::fs::remove_dir_all(&dir).unwrap();
}

#[cfg(feature = "parquet")]
#[test]
fn port_and_revert_give_the_same_parquet_values() {
    use std::sync::Arc;

    use arrow_array::{Array, ArrayRef, Decimal128Array, Int64Array, RecordBatch};
    use aura::{port_bytes, revert_bytes, PortOptions, RevertOptions};
    use parquet::arrow::arrow_reader::ParquetRecordBatchReaderBuilder;
    use parquet::arrow::ArrowWriter;

    let n = 9000;
    let dec = |precision: u8, scale: i8, nulls: bool| -> ArrayRef {
        let lim = 10i128.pow(u32::from(precision)) - 1;
        let v = values(n, scale as u32).into_iter().enumerate();
        let v = v.map(|(k, x)| (!nulls || k % 7 != 0).then(|| x.clamp(-lim, lim)));
        let a: Decimal128Array = v.collect();
        Arc::new(a.with_precision_and_scale(precision, scale).unwrap())
    };
    let batch = RecordBatch::try_from_iter_with_nullable([
        (
            "k",
            Arc::new((0..n as i64).collect::<Int64Array>()) as ArrayRef,
            false,
        ),
        ("price", dec(38, 18, false), true),
        ("size", dec(38, 18, true), true),
        ("quote", dec(30, 20, true), true),
        ("tight", dec(18, 8, false), true),
    ])
    .unwrap();
    let mut w = ArrowWriter::try_new(Vec::new(), batch.schema(), None).unwrap();
    w.write(&batch).unwrap();
    let parquet = w.into_inner().unwrap();

    let (ported, rep) = port_bytes(&parquet, Some("d.parquet"), &PortOptions::default()).unwrap();
    assert!(rep.verified);
    assert_eq!(ported[4], 14);
    assert!(ported.len() < parquet.len());
    let to = RevertOptions {
        target_format: Some("parquet".into()),
        ..Default::default()
    };
    let (back, rep) = revert_bytes(&ported, &to).unwrap();
    assert!(rep.verified);
    let r = ParquetRecordBatchReaderBuilder::try_new(bytes::Bytes::from(back)).unwrap();
    let mut row = 0;
    for b in r.build().unwrap() {
        let b = b.unwrap();
        assert_eq!(b.schema().fields(), batch.schema().fields());
        for c in 0..batch.num_columns() {
            let want = batch.column(c).slice(row, b.num_rows());
            assert_eq!(&b.column(c).to_data(), &want.to_data(), "column {c}");
        }
        row += b.num_rows();
    }
    assert_eq!(row, n);
}
