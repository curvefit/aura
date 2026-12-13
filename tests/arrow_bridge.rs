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
