use std::sync::Arc;

use aura::{write_with, Batch, Column, WriteOptions};
use aura_datafusion::AuraTableProvider;
use datafusion::prelude::SessionContext;

#[tokio::test]
async fn sql_projection_time_range_where_and_limit() {
    let dir = std::env::temp_dir().join(format!("aura_df_test_{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let p = dir.join("trades.aura");

    let ts: Vec<i64> = (0..500).map(|i| i * 1_000).collect();
    let sym: Vec<String> = (0..500)
        .map(|i| if i % 2 == 0 { "AAPL" } else { "MSFT" }.to_string())
        .collect();
    let px: Vec<f64> = (0..500).map(|i| 100.0 + (i as f64) * 0.5).collect();
    let batch = Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("sym", Column::strings(sym)),
        ("px", Column::raw_f64(px)),
    ])
    .unwrap();
    write_with(&p, &batch, &WriteOptions::new().block_size(100)).unwrap();

    let ctx = SessionContext::new();
    let provider = AuraTableProvider::open(&p).unwrap();
    ctx.register_table("trades", Arc::new(provider)).unwrap();

    let df = ctx
        .sql("SELECT ts, px FROM trades WHERE ts >= 100000 AND ts <= 300000 AND sym = 'MSFT' LIMIT 5")
        .await
        .unwrap();
    let batches = df.collect().await.unwrap();
    let rows: usize = batches.iter().map(|b| b.num_rows()).sum();
    assert_eq!(rows, 5);

    let _ = std::fs::remove_dir_all(&dir);
}
