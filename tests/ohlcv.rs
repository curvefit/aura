use std::process::Command;

use aura::{ohlcv, write_with, Batch, Column, File, OhlcvInterval, WriteOptions};

fn temp_path(name: &str) -> std::path::PathBuf {
    std::env::temp_dir().join(format!("aura_test_ohlcv_{}_{name}", std::process::id()))
}

#[test]
fn ohlcv_fixed_ticks_and_float_multi_block() {
    let n = 150_000usize;
    let base_us: i64 = 1_767_225_600_000_000;
    let mut ts = Vec::with_capacity(n);
    let mut px = Vec::with_capacity(n);
    let mut qt = Vec::with_capacity(n);
    let mut cur_t = base_us;
    let mut cur_p = 100_000i64;
    for i in 0..n {
        cur_t += 10_000 + ((i as i64 * 37) % 5_000);
        cur_p += ((i as i64 % 5) - 2) * 5;
        ts.push(cur_t);
        px.push(cur_p);
        qt.push(10 + (i as i64 % 100));
    }

    let path = temp_path("ticks.aura");
    let batch = Batch::new(vec![
        ("ts", Column::Int64(ts.clone())),
        (
            "price",
            Column::Fixed64 {
                values: px.clone(),
                scale: 2,
            },
        ),
        (
            "qty",
            Column::Fixed64 {
                values: qt.clone(),
                scale: 1,
            },
        ),
    ])
    .unwrap();
    write_with(
        &path,
        &batch,
        &WriteOptions::new().time_column("ts").block_size(32_768),
    )
    .unwrap();

    // Exact ticks mode: 1T vs 4T must be bit-identical
    let b1 = ohlcv(&path, "1s")
        .price("price")
        .qty("qty")
        .ticks(true)
        .threads(1)
        .finish()
        .unwrap();
    let b4 = ohlcv(&path, "1s")
        .price("price")
        .qty("qty")
        .ticks(true)
        .threads(4)
        .finish()
        .unwrap();
    assert_eq!(b1, b4);
    assert!(b1.is_ticks);
    assert_eq!(b1.price_scale, 2);
    assert_eq!(b1.qty_scale, 1);
    assert_eq!(b1.rows_scanned, n as u64);
    assert_eq!(b1.count.iter().sum::<i64>(), n as i64);
    assert_eq!(
        b1.volume.as_ticks().unwrap().iter().sum::<i64>(),
        qt.iter().sum::<i64>()
    );

    // Default float mode matches ticks / 10^scale
    let f = File::open(&path).unwrap();
    let bf = f
        .ohlcv("1s")
        .price("price")
        .qty("qty")
        .threads(4)
        .finish()
        .unwrap();
    assert!(!bf.is_ticks);
    assert_eq!(bf.bars, b1.bars);
    let fo = bf.open.as_f64().unwrap();
    let to = b1.open.as_ticks().unwrap();
    for k in 0..bf.bars {
        assert!((fo[k] - (to[k] as f64 / 100.0)).abs() < 1e-12);
    }

    // Time range window + raw tick interval
    let s = ts[20_000];
    let e = ts[80_000];
    let bw = f
        .ohlcv(OhlcvInterval::Ticks(5_000_000))
        .price("price")
        .qty("qty")
        .range(s..=e)
        .ticks(true)
        .threads(4)
        .finish()
        .unwrap();
    assert_eq!(bw.rows_scanned, 60_001);
    assert!(bw.ts.first().copied().unwrap() <= s);
    assert!(bw.ts.last().copied().unwrap() <= e);

    // CLI `aura ohlcv` TSV + `--out`
    let bin = env!("CARGO_BIN_EXE_aura");
    let out = Command::new(bin)
        .args([
            "ohlcv",
            path.to_str().unwrap(),
            "1m",
            "--price",
            "price",
            "--qty",
            "qty",
            "--ticks",
        ])
        .output()
        .unwrap();
    assert!(
        out.status.success(),
        "stderr: {}",
        String::from_utf8_lossy(&out.stderr)
    );
    let stdout = String::from_utf8(out.stdout).unwrap();
    let lines: Vec<&str> = stdout.lines().collect();
    assert_eq!(lines[0], "ts\topen\thigh\tlow\tclose\tvolume\tcount");
    assert!(lines.len() > 2);

    let out_aura = temp_path("bars_out.aura");
    let out2 = Command::new(bin)
        .args([
            "ohlcv",
            path.to_str().unwrap(),
            "1m",
            "--price",
            "price",
            "--qty",
            "qty",
            "--out",
            out_aura.to_str().unwrap(),
        ])
        .output()
        .unwrap();
    assert!(
        out2.status.success(),
        "stderr: {}",
        String::from_utf8_lossy(&out2.stderr)
    );
    let read_back = aura::read(&out_aura).finish().unwrap();
    assert_eq!(read_back.parent_rows(), lines.len() - 1);

    std::fs::remove_file(&path).ok();
    std::fs::remove_file(&out_aura).ok();
}

#[test]
fn ohlcv_filter_and_ooo() {
    let base_ms: i64 = 1_767_225_600_000;
    let ts = vec![
        base_ms + 500,
        base_ms + 100, // out-of-order earlier open!
        base_ms + 900,
        base_ms + 200,
        base_ms + 1_200,
    ];
    let sym = vec!["BTC", "BTC", "ETH", "BTC", "BTC"];
    let px = vec![100.0, 95.0, 2000.0, 105.0, 110.0];
    let qt = vec![2.0, 3.0, 50.0, 4.0, 1.0];

    let path = temp_path("ooo.aura");
    let batch = Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("symbol", Column::strings(sym)),
        ("price", Column::raw_f64(px)),
        ("qty", Column::raw_f64(qt)),
    ])
    .unwrap();
    write_with(
        &path,
        &batch,
        &WriteOptions::new().time_column("ts").key("symbol"),
    )
    .unwrap();

    let bars = ohlcv(&path, "1s")
        .price("price")
        .qty("qty")
        .filter("symbol", "BTC")
        .finish()
        .unwrap();
    assert_eq!(bars.bars, 2);
    assert_eq!(bars.ts, vec![base_ms, base_ms + 1_000]);
    assert_eq!(bars.open.as_f64().unwrap(), &[95.0, 110.0]);
    assert_eq!(bars.high.as_f64().unwrap(), &[105.0, 110.0]);
    assert_eq!(bars.low.as_f64().unwrap(), &[95.0, 110.0]);
    assert_eq!(bars.close.as_f64().unwrap(), &[100.0, 110.0]);
    assert_eq!(bars.volume.as_f64().unwrap(), &[9.0, 1.0]);
    assert_eq!(bars.count, vec![3, 1]);

    std::fs::remove_file(&path).ok();
}
