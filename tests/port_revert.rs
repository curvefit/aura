//! End-to-end tests for Tier 1, Tier 2, and Tier 3 `aura port` / `aura revert` with SHA-256 verification.

#[cfg(feature = "compression")]
use std::io::Write;
#[cfg(feature = "parquet")]
use std::path::Path;
use std::process::Command;

#[cfg(any(feature = "compression", feature = "parquet"))]
use aura::hex_sha256;
#[cfg(feature = "compression")]
use aura::OuterKind;
use aura::{
    check_file, port_bytes, port_file, revert_bytes, revert_file, sha256_bytes, File, PortOptions,
    RevertOptions, SourceKind, REVERT_ATTACHMENT_NAME,
};

fn build_synthetic_dbn(rtype: u8, n: usize, with_ts_out: bool) -> Vec<u8> {
    let mut out = Vec::new();
    // DBN v2 header: magic "DBN" + ver 2 + meta_len (56 bytes)
    let meta = vec![0u8; 56];
    out.extend_from_slice(b"DBN");
    out.push(2);
    out.extend_from_slice(&(meta.len() as u32).to_le_bytes());
    out.extend_from_slice(&meta);

    for i in 0..n {
        let base_len: usize = match rtype {
            0x00 => 48,  // Trades
            0xA0 => 56,  // MBO
            0x01 => 80,  // MBP-1
            0x0A => 368, // MBP-10
            0x20 => 56,  // OHLCV-1s
            _ => 32,
        };
        let total = base_len + if with_ts_out { 8 } else { 0 };
        let mut rec = vec![0u8; total];
        rec[0] = (total / 4) as u8;
        rec[1] = rtype;
        rec[2..4].copy_from_slice(&1u16.to_le_bytes()); // publisher_id
        rec[4..8].copy_from_slice(&42u32.to_le_bytes()); // instrument_id
        let ts = 1_704_067_200_000_000_000i64 + (i as i64) * 1_000_000;
        rec[8..16].copy_from_slice(&ts.to_le_bytes());
        match rtype {
            0x00 => {
                let px = 42_150_000_000_000i64 + (i as i64) * 500_000_000;
                rec[16..24].copy_from_slice(&px.to_le_bytes());
                rec[24..28].copy_from_slice(&(10u32 + i as u32).to_le_bytes());
                rec[28] = b'T';
                rec[29] = if i % 2 == 0 { b'A' } else { b'B' };
                rec[32..40].copy_from_slice(&(ts + 500).to_le_bytes());
                rec[40..44].copy_from_slice(&500i32.to_le_bytes());
                rec[44..48].copy_from_slice(&(1000u32 + i as u32).to_le_bytes());
            }
            0xA0 => {
                rec[16..24].copy_from_slice(&(900_000i64 + i as i64).to_le_bytes());
                rec[24..32].copy_from_slice(&42_150_000_000_000i64.to_le_bytes());
                rec[32..36].copy_from_slice(&25u32.to_le_bytes());
                rec[38] = b'A';
                rec[39] = b'B';
                rec[40..48].copy_from_slice(&(ts + 250).to_le_bytes());
                rec[52..56].copy_from_slice(&(i as u32).to_le_bytes());
            }
            0x01 | 0x0A => {
                let nlevels = if rtype == 0x01 { 1 } else { 10 };
                rec[16..24].copy_from_slice(&42_150_000_000_000i64.to_le_bytes());
                rec[24..28].copy_from_slice(&5u32.to_le_bytes());
                rec[28] = b'M';
                rec[29] = b'A';
                rec[32..40].copy_from_slice(&(ts + 100).to_le_bytes());
                for l in 0..nlevels {
                    let lo = 48 + l * 32;
                    let bp = 42_149_000_000_000i64 - (l as i64) * 100_000_000;
                    let ap = 42_150_000_000_000i64 + (l as i64) * 100_000_000;
                    rec[lo..lo + 8].copy_from_slice(&bp.to_le_bytes());
                    rec[lo + 8..lo + 16].copy_from_slice(&ap.to_le_bytes());
                    rec[lo + 16..lo + 20].copy_from_slice(&(100u32 + l as u32).to_le_bytes());
                    rec[lo + 20..lo + 24].copy_from_slice(&(200u32 + l as u32).to_le_bytes());
                    rec[lo + 24..lo + 28].copy_from_slice(&3u32.to_le_bytes());
                    rec[lo + 28..lo + 32].copy_from_slice(&4u32.to_le_bytes());
                }
            }
            0x20 => {
                rec[16..24].copy_from_slice(&100_000_000_000i64.to_le_bytes());
                rec[24..32].copy_from_slice(&105_000_000_000i64.to_le_bytes());
                rec[32..40].copy_from_slice(&99_000_000_000i64.to_le_bytes());
                rec[40..48].copy_from_slice(&102_000_000_000i64.to_le_bytes());
                rec[48..56].copy_from_slice(&5000i64.to_le_bytes());
            }
            _ => {}
        }
        if with_ts_out {
            rec[base_len..base_len + 8].copy_from_slice(&(ts + 1234).to_le_bytes());
        }
        out.extend_from_slice(&rec);
    }
    out
}

/// Build a valid Stored (method=0) or Deflate (method=8) single-entry ZIP archive in pure Rust.
#[cfg(feature = "compression")]
fn make_zip(entry_name: &str, payload: &[u8], deflate: bool) -> Vec<u8> {
    let comp: Vec<u8> = if deflate {
        #[cfg(feature = "compression")]
        {
            let mut enc =
                flate2::write::DeflateEncoder::new(Vec::new(), flate2::Compression::fast());
            enc.write_all(payload).unwrap();
            enc.finish().unwrap()
        }
        #[cfg(not(feature = "compression"))]
        payload.to_vec()
    } else {
        payload.to_vec()
    };
    let method: u16 = if deflate && cfg!(feature = "compression") {
        8
    } else {
        0
    };
    let crc = unsafe { aura::ffi::aura_crc32(payload.as_ptr(), payload.len() as i64, 0) };
    let name_b = entry_name.as_bytes();
    let mut out = Vec::new();
    // Local file header
    out.extend_from_slice(&0x04034b50u32.to_le_bytes());
    out.extend_from_slice(&20u16.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&method.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&crc.to_le_bytes());
    out.extend_from_slice(&(comp.len() as u32).to_le_bytes());
    out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    out.extend_from_slice(&(name_b.len() as u16).to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(name_b);
    out.extend_from_slice(&comp);
    let cd_off = out.len() as u32;
    // Central directory header
    out.extend_from_slice(&0x02014b50u32.to_le_bytes());
    out.extend_from_slice(&20u16.to_le_bytes());
    out.extend_from_slice(&20u16.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&method.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&crc.to_le_bytes());
    out.extend_from_slice(&(comp.len() as u32).to_le_bytes());
    out.extend_from_slice(&(payload.len() as u32).to_le_bytes());
    out.extend_from_slice(&(name_b.len() as u16).to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes());
    out.extend_from_slice(&0u32.to_le_bytes()); // local_off = 0
    out.extend_from_slice(name_b);
    let cd_size = (out.len() as u32) - cd_off;
    // EOCD
    out.extend_from_slice(&0x06054b50u32.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out.extend_from_slice(&1u16.to_le_bytes());
    out.extend_from_slice(&1u16.to_le_bytes());
    out.extend_from_slice(&cd_size.to_le_bytes());
    out.extend_from_slice(&cd_off.to_le_bytes());
    out.extend_from_slice(&0u16.to_le_bytes());
    out
}

#[test]
fn tier1_csv_and_tsv_byte_exact() {
    // Clean Binance-style CSV: expects 0 exceptions!
    let mut clean = String::from("ts,symbol,price,qty,is_buyer_maker\n");
    for i in 0..200 {
        clean.push_str(&format!(
            "{},BTCUSDT,{:.2},{:.5},{}\n",
            1704067200000i64 + i * 100,
            42150.0 + (i as f64) * 0.25,
            0.01 + (i as f64) * 0.00125,
            if i % 2 == 0 { "true" } else { "false" }
        ));
    }
    let (aura_b, rep) = port_bytes(
        clean.as_bytes(),
        Some("trades.csv"),
        &PortOptions::default(),
    )
    .unwrap();
    assert_eq!(rep.source_kind, SourceKind::Csv);
    assert_eq!(rep.exceptions, 0, "clean CSV should need zero exceptions");
    assert!(rep.verified);
    let (rebuilt, rrep) = revert_bytes(&aura_b, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt, clean.as_bytes());
    assert_eq!(rrep.sha256, sha256_bytes(clean.as_bytes()));

    // Normal Aura query works transparently (skips attachment)!
    let f = File::from_bytes(aura_b).unwrap();
    let got = f
        .query()
        .columns(&["ts", "price"])
        .floats(true)
        .finish()
        .unwrap();
    assert_eq!(got.parent_rows(), 200);
    assert_eq!(got.column("price").unwrap().as_f64().unwrap()[0], 42150.0);

    // Messy CSV with BOM, CRLF, quoted commas, scientific notation outlier, mixed nulls, no trailing newline!
    let messy = b"\xef\xbb\xbfid,note,val,flag\r\n1,\"hello, world\",12.50,True\r\n2,,1e-5,False\r\n3,NULL,13.00,TRUE\r\n4,\"a\"\"b\",14.25,False";
    let (aura_m, rep_m) = port_bytes(messy, Some("messy.csv"), &PortOptions::default()).unwrap();
    assert!(rep_m.verified);
    let (rebuilt_m, _) = revert_bytes(&aura_m, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt_m, messy);

    // TSV
    let tsv = b"ts\tsym\tpx\n100\tETHUSDT\t2300.50\n101\tETHUSDT\t2301.00\n";
    let (aura_t, rep_t) = port_bytes(tsv, Some("quotes.tsv"), &PortOptions::default()).unwrap();
    assert_eq!(rep_t.exceptions, 0);
    let (rebuilt_t, _) = revert_bytes(&aura_t, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt_t, tsv);
    let ft = File::from_bytes(aura_t).unwrap();
    assert_eq!(
        ft.metadata().get("source.kind").map(|v| v.as_slice()),
        Some(&b"tsv"[..])
    );
}

#[test]
fn tier1_json_flat_and_market_data_book_ndjson_byte_exact() {
    // 1. Flat Binance trades NDJSON with quoted numeric strings
    let mut flat = String::new();
    for i in 0..100 {
        flat.push_str(&format!(
            "{{\"e\":\"trade\",\"E\":{},\"s\":\"BTCUSDT\",\"t\":{},\"p\":\"{:.2}\",\"q\":\"{:.5}\",\"m\":{}}}\n",
            1704067200000i64 + i * 50,
            10000 + i,
            42150.50 + (i as f64) * 0.10,
            0.01500 + (i as f64) * 0.00010,
            if i % 3 == 0 { "true" } else { "false" }
        ));
    }
    let (aura_f, rep_f) = port_bytes(
        flat.as_bytes(),
        Some("binance_trades.ndjson"),
        &PortOptions::default(),
    )
    .unwrap();
    assert_eq!(rep_f.source_kind, SourceKind::JsonFlat);
    assert_eq!(rep_f.exceptions, 0);
    let (rebuilt_f, _) = revert_bytes(&aura_f, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt_f, flat.as_bytes());
    // Quoted price/qty are queryable natively as float64 in Aura!
    let ff = File::from_bytes(aura_f).unwrap();
    let bf = ff
        .query()
        .columns(&["p", "q"])
        .floats(true)
        .finish()
        .unwrap();
    assert_eq!(bf.parent_rows(), 100);
    assert!((bf.column("p").unwrap().as_f64().unwrap()[0] - 42150.50).abs() < 1e-9);

    // 2. Pretty JSON array
    let arr = b"[\n  {\"a\": 1, \"b\": \"x\"},\n  {\"a\": 2, \"b\": \"y\"}\n]\n";
    let (aura_a, _) = port_bytes(arr, Some("records.json"), &PortOptions::default()).unwrap();
    let (rebuilt_a, _) = revert_bytes(&aura_a, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt_a, arr);

    // 3. Bybit ob500 nested order-book NDJSON (snapshot + delta + empty message + irregular trailing zero)
    let bybit = concat!(
        "{\"topic\":\"orderbook.500.BTCUSDT\",\"type\":\"snapshot\",\"ts\":1704067200100,\"data\":{\"s\":\"BTCUSDT\",\"b\":[[\"42150.5\",\"1.25\"],[\"42149.0\",\"0.5\"]],\"a\":[[\"42151.0\",\"2.0\"],[\"42152.5\",\"3.75\"]],\"u\":9001,\"seq\":100001},\"cts\":1704067200098}\n",
        "{\"topic\":\"orderbook.500.BTCUSDT\",\"type\":\"delta\",\"ts\":1704067200200,\"data\":{\"s\":\"BTCUSDT\",\"b\":[[\"42150.50\",\"0\"]],\"a\":[[\"42151.0\",\"1.5\"]],\"u\":9002,\"seq\":100002},\"cts\":1704067200199}\n",
        "{\"topic\":\"orderbook.500.BTCUSDT\",\"type\":\"delta\",\"ts\":1704067200300,\"data\":{\"s\":\"BTCUSDT\",\"b\":[],\"a\":[],\"u\":9003,\"seq\":100003},\"cts\":1704067200299}\n"
    );
    let (aura_by, rep_by) = port_bytes(
        bybit.as_bytes(),
        Some("bybit_ob500.ndjson"),
        &PortOptions::default(),
    )
    .unwrap();
    assert_eq!(rep_by.source_kind, SourceKind::JsonBook);
    assert!(rep_by.verified);
    let (rebuilt_by, _) = revert_bytes(&aura_by, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt_by, bybit.as_bytes());
    let fby = File::from_bytes(aura_by).unwrap();
    let qby = fby
        .query()
        .columns(&["msg_idx", "side", "price", "qty"])
        .floats(true)
        .finish()
        .unwrap();
    assert_eq!(qby.parent_rows(), 6); // 4 snapshot levels + 2 delta levels

    // 4. Binance depthUpdate NDJSON
    let binance = concat!(
        "{\"e\":\"depthUpdate\",\"E\":1704067200100,\"s\":\"BTCUSDT\",\"U\":1001,\"u\":1002,\"b\":[[\"42150.50\",\"1.25000\"]],\"a\":[[\"42151.00\",\"2.00000\"]]}\n",
        "{\"e\":\"depthUpdate\",\"E\":1704067200200,\"s\":\"BTCUSDT\",\"U\":1003,\"u\":1004,\"b\":[[\"42150.00\",\"0.50000\"]],\"a\":[]}\n"
    );
    let (aura_bn, rep_bn) = port_bytes(
        binance.as_bytes(),
        Some("binance_depth.ndjson"),
        &PortOptions::default(),
    )
    .unwrap();
    assert_eq!(rep_bn.source_kind, SourceKind::JsonBook);
    assert_eq!(rep_bn.exceptions, 0);
    let (rebuilt_bn, _) = revert_bytes(&aura_bn, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt_bn, binance.as_bytes());

    // 5. Tardis book_change NDJSON (unquoted numeric price/qty)
    let tardis = concat!(
        "{\"type\":\"book_change\",\"symbol\":\"BTCUSDT\",\"timestamp\":\"2024-01-01T00:00:00.100Z\",\"bids\":[[42150.5,1.25],[42149.0,0.5]],\"asks\":[[42151.0,2.0]]}\n",
        "{\"type\":\"book_change\",\"symbol\":\"BTCUSDT\",\"timestamp\":\"2024-01-01T00:00:00.200Z\",\"bids\":[[42150.5,0.0]],\"asks\":[[42151.5,1.75]]}\n"
    );
    let (aura_td, rep_td) = port_bytes(
        tardis.as_bytes(),
        Some("tardis_book.ndjson"),
        &PortOptions::default(),
    )
    .unwrap();
    assert_eq!(rep_td.source_kind, SourceKind::JsonBook);
    let (rebuilt_td, _) = revert_bytes(&aura_td, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt_td, tardis.as_bytes());
}

#[test]
fn tier2_raw_dbn_all_schemas_byte_exact() {
    for &(rtype, with_ts_out) in &[
        (0x00u8, false),
        (0x00u8, true),
        (0xA0u8, false),
        (0xA0u8, true),
        (0x01u8, false),
        (0x0Au8, false),
        (0x20u8, false),
    ] {
        let raw = build_synthetic_dbn(rtype, 50, with_ts_out);
        let (aura_b, rep) = port_bytes(&raw, Some("feed.dbn"), &PortOptions::default()).unwrap();
        assert_eq!(rep.source_kind, SourceKind::Dbn);
        assert_eq!(rep.exceptions, 0);
        assert!(rep.verified);
        let (rebuilt, rrep) = revert_bytes(&aura_b, &RevertOptions::default()).unwrap();
        assert_eq!(rebuilt, raw);
        assert_eq!(rrep.sha256, sha256_bytes(&raw));
    }
}

#[cfg(feature = "compression")]
#[test]
fn tier3_compressed_gz_zst_zip_inner_exact_and_outer_metadata() {
    let csv = b"ts,price,qty\n1000,100.25,5\n1001,100.50,8\n1002,100.75,12\n";
    let inner_sha = sha256_bytes(csv);

    // .csv.gz
    let mut gz_enc = flate2::write::GzEncoder::new(Vec::new(), flate2::Compression::default());
    gz_enc.write_all(csv).unwrap();
    let gz_bytes = gz_enc.finish().unwrap();
    let gz_sha = sha256_bytes(&gz_bytes);
    let (aura_gz, rep_gz) =
        port_bytes(&gz_bytes, Some("trades.csv.gz"), &PortOptions::default()).unwrap();
    assert_eq!(rep_gz.outer_kind, OuterKind::Gzip);
    assert_eq!(rep_gz.payload_sha256, inner_sha);
    assert_eq!(rep_gz.outer_sha256, Some(gz_sha));
    assert_eq!(rep_gz.inner_name.as_deref(), Some("trades.csv"));
    let (rev_gz, rrep_gz) = revert_bytes(&aura_gz, &RevertOptions::default()).unwrap();
    assert_eq!(rev_gz, csv);
    assert_eq!(rrep_gz.outer_sha256, Some(gz_sha));
    let fgz = File::from_bytes(aura_gz).unwrap();
    assert_eq!(
        fgz.metadata()
            .get("source.outer_sha256")
            .map(|v| v.as_slice()),
        Some(hex_sha256(&gz_sha).as_bytes())
    );

    // .dbn.zst
    let dbn = build_synthetic_dbn(0x00, 40, false);
    let zst_bytes = zstd::stream::encode_all(dbn.as_slice(), 3).unwrap();
    let zst_sha = sha256_bytes(&zst_bytes);
    let (aura_zst, rep_zst) =
        port_bytes(&zst_bytes, Some("mbo.dbn.zst"), &PortOptions::default()).unwrap();
    assert_eq!(rep_zst.source_kind, SourceKind::Dbn);
    assert_eq!(rep_zst.outer_kind, OuterKind::Zstd);
    assert_eq!(rep_zst.outer_sha256, Some(zst_sha));
    let (rev_zst, _) = revert_bytes(&aura_zst, &RevertOptions::default()).unwrap();
    assert_eq!(rev_zst, dbn);

    // .zip (Deflate)
    let zip_bytes = make_zip("binance/trades.csv", csv, true);
    let zip_sha = sha256_bytes(&zip_bytes);
    let (aura_zip, rep_zip) =
        port_bytes(&zip_bytes, Some("archive.zip"), &PortOptions::default()).unwrap();
    assert_eq!(rep_zip.outer_kind, OuterKind::Zip);
    assert_eq!(rep_zip.outer_sha256, Some(zip_sha));
    assert_eq!(rep_zip.inner_name.as_deref(), Some("binance/trades.csv"));
    let (rev_zip, _) = revert_bytes(&aura_zip, &RevertOptions::default()).unwrap();
    assert_eq!(rev_zip, csv);
}

#[test]
fn cli_port_and_revert_and_tamper_detection() {
    let dir = std::env::temp_dir().join(format!("aura_port_cli_{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&dir);
    std::fs::create_dir_all(&dir).unwrap();

    let src = dir.join("input.csv");
    let aura_p = dir.join("out.aura");
    let dst = dir.join("restored.csv");
    let data = b"ts,price,qty\n100,42.50,10\n200,43.00,20\n";
    std::fs::write(&src, data).unwrap();

    let bin = env!("CARGO_BIN_EXE_aura");
    let st = Command::new(bin)
        .args(["port", src.to_str().unwrap(), aura_p.to_str().unwrap()])
        .output()
        .unwrap();
    assert!(
        st.status.success(),
        "aura port failed: {}",
        String::from_utf8_lossy(&st.stderr)
    );

    let st2 = Command::new(bin)
        .args(["revert", aura_p.to_str().unwrap(), dst.to_str().unwrap()])
        .output()
        .unwrap();
    assert!(
        st2.status.success(),
        "aura revert failed: {}",
        String::from_utf8_lossy(&st2.stderr)
    );
    assert_eq!(std::fs::read(&dst).unwrap(), data);

    // Tamper with one byte of the source.revert attachment payload: revert MUST refuse!
    let mut corrupted = std::fs::read(&aura_p).unwrap();
    let f = File::from_bytes(corrupted.clone()).unwrap();
    let att = f.attachment_info(REVERT_ATTACHMENT_NAME).unwrap().unwrap();
    let flip_at = att.offset as usize;
    corrupted[flip_at] ^= 0x01;
    let err = revert_bytes(&corrupted, &RevertOptions::default()).unwrap_err();
    assert!(
        err.to_string().to_lowercase().contains("crc")
            || err.to_string().to_lowercase().contains("checksum")
            || err.to_string().to_lowercase().contains("sha"),
        "unexpected error: {err}"
    );

    // Direct API file round-trip
    let aura_p2 = dir.join("out2.aura");
    let dst2 = dir.join("restored2.csv");
    let prep = port_file(&src, &aura_p2, &PortOptions::default()).unwrap();
    assert!(prep.verified);
    let rrep = revert_file(&aura_p2, &dst2, &RevertOptions::default()).unwrap();
    assert!(rrep.verified);
    assert_eq!(std::fs::read(&dst2).unwrap(), data);

    let _ = std::fs::remove_dir_all(&dir);
}

#[cfg(feature = "parquet")]
#[test]
fn tier3_parquet_lossless_and_acan1_hash() {
    use arrow_array::{Float64Array, Int64Array, RecordBatch, StringArray};
    use arrow_schema::{DataType, Field, Schema};
    use parquet::arrow::ArrowWriter;
    use std::collections::HashMap;
    use std::sync::Arc;

    let mut fmeta = HashMap::new();
    fmeta.insert("venue".to_string(), "CME".to_string());
    let mut smeta = HashMap::new();
    smeta.insert("dataset".to_string(), "GLBX.MDP3".to_string());
    let schema = Arc::new(
        Schema::new(vec![
            Field::new("ts", DataType::Int64, false),
            Field::new("price", DataType::Float64, true).with_metadata(fmeta),
            Field::new("sym", DataType::Utf8, true),
        ])
        .with_metadata(smeta),
    );
    let rb = RecordBatch::try_new(
        schema.clone(),
        vec![
            Arc::new(Int64Array::from(vec![100, 200, 300, 400])),
            Arc::new(Float64Array::from(vec![
                Some(4500.25),
                None,
                Some(4500.75),
                Some(4501.0),
            ])),
            Arc::new(StringArray::from(vec![
                Some("ES"),
                Some("NQ"),
                None,
                Some("ES"),
            ])),
        ],
    )
    .unwrap();
    let mut pq_bytes = Vec::new();
    {
        let mut pw = ArrowWriter::try_new(&mut pq_bytes, schema.clone(), None).unwrap();
        pw.write(&rb).unwrap();
        pw.close().unwrap();
    }

    let (aura_b, prep) =
        port_bytes(&pq_bytes, Some("quotes.parquet"), &PortOptions::default()).unwrap();
    assert_eq!(prep.source_kind, SourceKind::Columnar);
    assert!(prep.verified);

    let (rev_pq, rrep) = revert_bytes(&aura_b, &to_parquet()).unwrap();
    assert!(rrep.verified);
    assert_eq!(rrep.sha256, prep.payload_sha256);
    assert!(rev_pq.starts_with(b"PAR1"));
}

#[cfg(feature = "parquet")]
fn to_parquet() -> RevertOptions {
    RevertOptions {
        target_format: Some("parquet".into()),
        ..Default::default()
    }
}

#[cfg(feature = "parquet")]
mod parquet_files {
    use super::*;
    use arrow_array::builder::{BinaryBuilder, ListBuilder, StringBuilder};
    use arrow_array::types::{Int32Type, Int8Type};
    use arrow_array::{
        ArrayRef, BinaryArray, DictionaryArray, Int64Array, RecordBatch, StringArray,
    };
    use arrow_schema::{DataType, Field, Schema};
    use parquet::arrow::arrow_reader::{ArrowReaderMetadata, ArrowReaderOptions};
    use parquet::arrow::ArrowWriter;
    use parquet::basic::{Compression, ZstdLevel};
    use parquet::file::metadata::KeyValue;
    use parquet::file::properties::WriterProperties;
    use std::path::PathBuf;
    use std::sync::Arc;

    fn parquet_of(batch: &RecordBatch, props: Option<WriterProperties>) -> Vec<u8> {
        let mut w = ArrowWriter::try_new(Vec::new(), batch.schema(), props).unwrap();
        w.write(batch).unwrap();
        w.into_inner().unwrap()
    }

    fn metadata_of(parquet: &[u8]) -> ArrowReaderMetadata {
        let bytes = bytes::Bytes::copy_from_slice(parquet);
        ArrowReaderMetadata::load(&bytes, ArrowReaderOptions::new()).unwrap()
    }

    fn rows_of(parquet: &[u8]) -> RecordBatch {
        let bytes = bytes::Bytes::copy_from_slice(parquet);
        let r = parquet::arrow::arrow_reader::ParquetRecordBatchReaderBuilder::try_new(bytes)
            .unwrap()
            .with_batch_size(1 << 20)
            .build()
            .unwrap();
        r.map(Result::unwrap).next().unwrap()
    }

    struct Dir(PathBuf);

    impl Dir {
        fn new(name: &str) -> Self {
            let d = std::env::temp_dir().join(format!("aura_{name}_{}", std::process::id()));
            let _ = std::fs::remove_dir_all(&d);
            std::fs::create_dir_all(&d).unwrap();
            Self(d)
        }
        fn path(&self, name: &str) -> String {
            self.0.join(name).to_str().unwrap().to_string()
        }
        fn names(&self) -> Vec<String> {
            let mut n: Vec<_> = std::fs::read_dir(&self.0)
                .unwrap()
                .map(|e| e.unwrap().file_name().into_string().unwrap())
                .collect();
            n.sort();
            n
        }
    }

    impl Drop for Dir {
        fn drop(&mut self) {
            let _ = std::fs::remove_dir_all(&self.0);
        }
    }

    fn aura(args: &[&str]) -> (bool, String) {
        let o = Command::new(env!("CARGO_BIN_EXE_aura"))
            .args(args)
            .output()
            .unwrap();
        let text = [o.stdout, o.stderr].concat();
        (o.status.success(), String::from_utf8(text).unwrap())
    }

    /// `ts` rises, `offset_ts` is a small number whose name says time too and which comes first
    fn table(rows: i64) -> RecordBatch {
        let col =
            |f: fn(i64) -> i64| Arc::new((0..rows).map(f).collect::<Int64Array>()) as ArrayRef;
        RecordBatch::try_from_iter([
            ("offset_ts", col(|i| i % 7)),
            ("ts", col(|i| 1_700_000_000_000 + i)),
            ("id", col(|i| i / 100)),
            (
                "s",
                Arc::new(
                    (0..rows)
                        .map(|i| (i % 5 != 0).then(|| format!("s{}", i % 40)))
                        .collect::<StringArray>(),
                ) as ArrayRef,
            ),
        ])
        .unwrap()
    }

    /// Both directions held the whole table several times over: here 512 MB of values in a 1 MB file, with room for
    /// 400 MB of private memory in the process
    #[cfg(target_os = "linux")]
    #[test]
    fn port_and_revert_run_in_bounded_memory() {
        let dir = Dir::new("bounded");
        let (src, out, back) = (
            dir.path("a.parquet"),
            dir.path("a.aura"),
            dir.path("b.parquet"),
        );
        let names: Vec<String> = (0..16).map(|k| format!("c{k}")).collect();
        let field = |n: &String| Field::new(n, DataType::Int64, true);
        let schema = Arc::new(Schema::new(names.iter().map(field).collect::<Vec<_>>()));
        let file = std::fs::File::create(&src).unwrap();
        let mut w = ArrowWriter::try_new(file, schema.clone(), None).unwrap();
        for at in 0..4i64 {
            let col = Arc::new((0..1 << 20).map(|i| at + (i >> 12)).collect::<Int64Array>());
            let cols = names.iter().map(|_| col.clone() as ArrayRef).collect();
            w.write(&RecordBatch::try_new(schema.clone(), cols).unwrap())
                .unwrap();
        }
        w.close().unwrap();
        let limited = |args: &str| {
            let o = Command::new("sh")
                .arg("-c")
                .arg(format!(
                    "ulimit -d 600000 && exec '{}' {args} --threads 2",
                    env!("CARGO_BIN_EXE_aura")
                ))
                .output()
                .unwrap();
            assert!(
                o.status.success(),
                "{args}: {}",
                String::from_utf8_lossy(&o.stderr)
            );
        };
        limited(&format!("port '{src}' '{out}'"));
        limited(&format!("revert '{out}' --check"));
        limited(&format!("verify '{out}' --against '{src}'"));
        assert_eq!(dir.names(), ["a.aura", "a.parquet"]);
        limited(&format!("revert '{out}' '{back}' --to parquet"));
        assert_eq!(dir.names(), ["a.aura", "a.parquet", "b.parquet"]);
    }

    /// One row group with `n` texts of about 40 kB, the first quarter of them short, each a little different from the
    /// one before, so the file is small.
    fn long_texts(path: &str, n: usize) {
        let schema = Arc::new(Schema::new(vec![
            Field::new("ts", DataType::Int64, false),
            Field::new("payload", DataType::Binary, false),
        ]));
        let codec = Compression::ZSTD(ZstdLevel::try_new(1).unwrap());
        let props = WriterProperties::builder().set_compression(codec).build();
        let file = std::fs::File::create(path).unwrap();
        let mut w = ArrowWriter::try_new(file, schema.clone(), Some(props)).unwrap();
        let mut text: Vec<u8> = (0..40_000u32)
            .map(|i| b'a' + (i.wrapping_mul(2_654_435_761) >> 27) as u8 % 26)
            .collect();
        for at in (0..n).step_by(100) {
            let mut texts = BinaryBuilder::new();
            for i in at..at + 100 {
                for k in 0..4 {
                    let x = (4 * i + k).wrapping_mul(0x9E37_79B9_7F4A_7C15);
                    let place = (x >> 40) % 39_000;
                    text[place..place + 16].copy_from_slice(format!("{x:016x}").as_bytes());
                }
                let len = if i < n / 4 { 200 } else { text.len() };
                texts.append_value(&text[..len]);
            }
            let ts: Int64Array = (at..at + 100).map(|i| i as i64 * 1000).collect();
            let columns: Vec<ArrayRef> = vec![Arc::new(ts), Arc::new(texts.finish())];
            w.write(&RecordBatch::try_new(schema.clone(), columns).unwrap())
                .unwrap();
        }
        assert_eq!(w.close().unwrap().row_groups.len(), 1);
    }

    /// The texts of a row group were all in memory at once, several times over: held for the plan, in the column's
    /// dictionary, and a block of them for every thread that reads. Here 340 MB of them, with room for 600 MB of
    /// private memory in the process and 16 MiB of text in the core.
    #[cfg(target_os = "linux")]
    #[test]
    fn long_texts_port_and_revert_in_bounded_memory() {
        const NAME: &str = "parquet_files::long_texts_port_and_revert_in_bounded_memory";
        if let Ok(dir) = std::env::var("AURA_TEST_LONG_TEXTS") {
            // the process with the limit
            let path = |name: &str| format!("{dir}/{name}");
            unsafe { aura::ffi::aura_set_text_memory(16 << 20) };
            let threads = 2;
            let opts = PortOptions {
                threads,
                ..Default::default()
            };
            port_file(path("a.parquet"), path("a.aura"), &opts).unwrap();
            let opts = RevertOptions {
                threads,
                ..to_parquet()
            };
            let r = revert_file(path("a.aura"), path("b.parquet"), &opts).unwrap();
            assert!(r.verified);
            return;
        }
        let dir = Dir::new("long_texts");
        long_texts(&dir.path("a.parquet"), 11_000);
        let o = Command::new("sh")
            .arg("-c")
            .arg(format!(
                "ulimit -d 600000 && exec '{}' --exact {NAME}",
                std::env::current_exe().unwrap().display()
            ))
            .env("AURA_TEST_LONG_TEXTS", dir.0.to_str().unwrap())
            .output()
            .unwrap();
        let text = String::from_utf8_lossy(&[o.stdout, o.stderr].concat()).into_owned();
        assert!(o.status.success() && text.contains("1 passed"), "{text}");
        assert_eq!(dir.names(), ["a.aura", "a.parquet", "b.parquet"]);
        // a block ends with the row that brings its text to a quarter of the core's
        let file = aura::File::open(dir.path("a.aura")).unwrap();
        let rows: Vec<u64> = (0..file.num_blocks())
            .map(|b| file.block_info(b).unwrap().parent_rows)
            .collect();
        assert_eq!(rows.iter().sum::<u64>(), 11_000);
        assert!(
            rows[1..].iter().all(|r| *r <= (4 << 20) / 40_000 + 1),
            "{rows:?}"
        );
    }

    /// The revert put the largest value of a page into its header, which other readers take up to 16 MiB of, and into the
    /// footer: columns with a value of more than 4 KiB have no statistics, in lists too, and the others have them
    #[test]
    fn a_very_long_value_is_not_in_the_page_header() {
        let long = "0123456789abcdef".repeat(20 << 16);
        let texts: StringArray = vec!["abc", &long, "xy"].into();
        let mut lists = ListBuilder::new(StringBuilder::new());
        for i in 0..3 {
            lists
                .values()
                .append_value(if i == 1 { &long } else { "a" });
            lists.append(true);
        }
        let wide = arrow_array::FixedSizeBinaryArray::try_from_iter((0..3).map(|i| [i; 5000]));
        let columns: [(&str, ArrayRef); 5] = [
            ("i", Arc::new(Int64Array::from(vec![1, 2, 3]))),
            ("short", Arc::new(StringArray::from(vec!["a", "b", "c"]))),
            ("texts", Arc::new(texts)),
            ("lists", Arc::new(lists.finish())),
            ("wide", Arc::new(wide.unwrap())),
        ];
        let table = RecordBatch::try_from_iter(columns).unwrap();
        for batch in [table.project(&[0, 1, 2, 4]).unwrap(), table] {
            let src = parquet_of(&batch, None);
            let (data, _) = port_bytes(&src, None, &PortOptions::default()).unwrap();
            let (back, r) = revert_bytes(&data, &to_parquet()).unwrap();
            assert!(r.verified);
            assert_eq!(rows_of(&back), batch);
            let meta = metadata_of(&back);
            for c in meta.metadata().row_group(0).columns() {
                let short = ["i", "short"].contains(&c.column_path().string().as_str());
                assert_eq!(c.statistics().is_some(), short, "{}", c.column_path());
                // the value is in the dictionary page, what follows it are indices
                let (start, len) = c.byte_range();
                let rest = start + len - c.data_page_offset() as u64;
                assert!(rest < 1 << 20, "{}: {rest}", c.column_path());
            }
            let n = back.len();
            let footer = u32::from_le_bytes(back[n - 8..n - 4].try_into().unwrap());
            assert!(footer < 1 << 14, "{footer}");
        }
    }

    /// Texts in lists are held and cut the same way, and the file does not depend on the batches it came in
    #[test]
    fn long_texts_in_lists() {
        let mut lists = ListBuilder::new(StringBuilder::new());
        for i in 0..700usize {
            for k in 0..i % 4 {
                let text = format!("{i}-{k}-").repeat(300 + i);
                lists.values().append_option((i % 11 != 0).then_some(text));
            }
            lists.append(i % 13 != 0);
        }
        let ts: Int64Array = (0..700).collect();
        let columns: [(&str, ArrayRef); 2] =
            [("ts", Arc::new(ts)), ("l", Arc::new(lists.finish()))];
        let src = parquet_of(&RecordBatch::try_from_iter(columns).unwrap(), None);
        let was = unsafe { aura::ffi::aura_set_text_memory(1 << 18) };
        let (data, _) = port_bytes(&src, None, &PortOptions::default()).unwrap();
        unsafe { aura::ffi::aura_set_text_memory(was) };
        let blocks = aura::File::from_bytes(data.clone()).unwrap().num_blocks();
        assert!(blocks > 40, "{blocks}"); // 3.8 MB of text, 64 KiB a block and what the last row of it has more
        let (back, r) = revert_bytes(&data, &to_parquet()).unwrap();
        assert!(r.verified);
        assert_eq!(rows_of(&back), rows_of(&src));
    }

    /// A dictionary column hashes as its values; one of text or binary comes back as the dictionary type it was, one of
    /// numbers as the numbers, which is how Arrow C++ reads it from the source
    #[test]
    fn dictionary_columns() {
        let text = [Some("bid"), None, Some("ask"), Some("bid"), Some("")];
        let ids = [0i64, 1, 2, 3, 4];
        let small: DictionaryArray<Int8Type> = text.into_iter().collect();
        let keys = arrow_array::Int32Array::from(vec![Some(1), Some(0), None, Some(1), Some(1)]);
        let raw = BinaryArray::from(vec![&b"\x00\xff"[..], b"z"]);
        let bin = DictionaryArray::<Int32Type>::new(keys.clone(), Arc::new(raw));
        let num = DictionaryArray::<Int32Type>::new(keys, Arc::new(Int64Array::from(vec![-9, 9])));
        let columns: Vec<(&str, ArrayRef)> = vec![
            ("id", Arc::new(Int64Array::from(ids.to_vec()))),
            ("side", Arc::new(small)),
            ("raw", Arc::new(bin)),
            ("num", Arc::new(num)),
        ];
        let dict = RecordBatch::try_from_iter_with_nullable(
            columns.into_iter().map(|(n, a)| (n, a, true)),
        )
        .unwrap();
        let plain = RecordBatch::try_from_iter_with_nullable([
            ("id", dict.column(0).clone(), true),
            (
                "side",
                Arc::new(StringArray::from(text.to_vec())) as ArrayRef,
                true,
            ),
            (
                "raw",
                Arc::new(BinaryArray::from(vec![
                    Some(&b"z"[..]),
                    Some(b"\x00\xff"),
                    None,
                    Some(b"z"),
                    Some(b"z"),
                ])) as ArrayRef,
                true,
            ),
            (
                "num",
                Arc::new(Int64Array::from(vec![
                    Some(9),
                    Some(-9),
                    None,
                    Some(9),
                    Some(9),
                ])) as ArrayRef,
                true,
            ),
        ])
        .unwrap();
        let src = parquet_of(&dict, None);
        let (aura, rep) = port_bytes(&src, Some("d.parquet"), &PortOptions::default()).unwrap();
        let (_, as_plain) = port_bytes(
            &parquet_of(&plain, None),
            Some("p.parquet"),
            &PortOptions::default(),
        )
        .unwrap();
        assert_eq!(rep.payload_sha256, as_plain.payload_sha256);
        let (back, rrep) = revert_bytes(&aura, &to_parquet()).unwrap();
        assert!(rrep.verified);
        let (back, src) = (rows_of(&back), rows_of(&src));
        for c in 0..3 {
            assert_eq!(back.schema().field(c), src.schema().field(c));
            assert_eq!(back.column(c), src.column(c));
        }
        assert_eq!(back.schema().field(3), plain.schema().field(3));
        assert_eq!(back.column(3), plain.column(3));
    }

    #[test]
    fn footer_key_values_and_compression_come_back() {
        let kv = |k: &str, v: &str| KeyValue::new(k.to_string(), v.to_string());
        let footer = vec![kv("zeta", "{\"v\": 1}"), kv("origin", "é")];
        let props = WriterProperties::builder().set_key_value_metadata(Some(footer.clone()));
        let src = parquet_of(&table(1000), Some(props.build()));
        let (aura, _) = port_bytes(&src, Some("t.parquet"), &PortOptions::default()).unwrap();
        // a key without a value reads as an empty one; one key with two values has no place in the restored file
        let odd = |entries| {
            let props = WriterProperties::builder().set_key_value_metadata(Some(entries));
            let src = parquet_of(&table(3), Some(props.build()));
            port_bytes(&src, None, &PortOptions::default())
        };
        let bare = KeyValue::new("bare".to_string(), None);
        let (bytes, _) = odd(vec![bare, kv("twice", "1"), kv("twice", "1")]).unwrap();
        let (back, _) = revert_bytes(&bytes, &to_parquet()).unwrap();
        let schema = metadata_of(&back).schema().clone();
        assert_eq!(schema.metadata()["bare"], "");
        assert_eq!(schema.metadata()["twice"], "1");
        let e = odd(vec![kv("twice", "1"), kv("twice", "2")])
            .unwrap_err()
            .to_string();
        assert!(e.contains("'twice'"), "{e}");
        for (spec, codec) in [
            (None, "ZSTD(ZstdLevel(1))"),
            (Some("zstd:7"), "ZSTD(ZstdLevel(7))"),
            (Some("snappy"), "SNAPPY"),
            (Some("GZIP"), "GZIP(GzipLevel(6))"),
            (Some("lz4"), "LZ4_RAW"),
            (Some("none"), "UNCOMPRESSED"),
        ] {
            let mut opts = to_parquet();
            opts.compression = spec.map(str::to_string);
            let (back, _) = revert_bytes(&aura, &opts).unwrap();
            let meta = metadata_of(&back);
            let got = meta
                .metadata()
                .file_metadata()
                .key_value_metadata()
                .unwrap();
            for want in &footer {
                assert!(got.contains(want), "{want:?} is not in {got:?}");
            }
            // the level is not in the file
            let name = format!("{:?}", meta.metadata().row_group(0).column(0).compression());
            assert_eq!(name.split('(').next(), codec.split('(').next(), "{spec:?}");
        }
        for bad in ["zip", "snappy:3", "zstd:x", "zstd:99"] {
            let mut opts = to_parquet();
            opts.compression = Some(bad.into());
            let e = revert_bytes(&aura, &opts).unwrap_err().to_string();
            assert!(e.contains("compression"), "{bad}: {e}");
        }
    }

    /// The key-values of the footer, and those of the Arrow schema embedded in it, which is all Arrow C++ looks at
    fn keys_of(parquet: &[u8]) -> [Vec<(String, String)>; 2] {
        let meta = metadata_of(parquet);
        let kv = meta.metadata().file_metadata().key_value_metadata();
        let (mut footer, mut embedded) = (vec![], vec![]);
        for kv in kv.unwrap() {
            let value = kv.value.clone().unwrap_or_default();
            if kv.key == "ARROW:schema" {
                use base64::prelude::{Engine, BASE64_STANDARD};
                let ipc = BASE64_STANDARD.decode(value).unwrap();
                let r = arrow_ipc::reader::StreamReader::try_new(&ipc[..], None).unwrap();
                embedded.extend(r.schema().metadata().clone());
            } else {
                footer.push((kv.key.clone(), value));
            }
        }
        footer.sort();
        embedded.sort();
        [footer, embedded]
    }

    /// Keys that only the footer or only the embedded schema had came back in both
    #[test]
    fn metadata_keys_come_back_where_they_were() {
        let pairs = |p: &[(&str, &str)]| -> Vec<(String, String)> {
            p.iter()
                .map(|(k, v)| (k.to_string(), v.to_string()))
                .collect()
        };
        let footer = [
            ("both", "1"),
            ("empty", ""),
            ("only footer", "2"),
            ("value", "f"),
        ];
        let embedded = [("both", "1"), ("only schema", "é"), ("value", "s")];
        let batch = table(10);
        let schema =
            Schema::clone(&batch.schema()).with_metadata(pairs(&embedded).into_iter().collect());
        let batch = RecordBatch::try_new(Arc::new(schema), batch.columns().to_vec()).unwrap();
        let kv = pairs(&footer).into_iter().map(|(k, v)| KeyValue::new(k, v));
        let props = WriterProperties::builder().set_key_value_metadata(Some(kv.collect()));
        let src = parquet_of(&batch, Some(props.build()));
        assert_eq!(keys_of(&src), [pairs(&footer), pairs(&embedded)]);
        let (aura, _) = port_bytes(&src, Some("t.parquet"), &PortOptions::default()).unwrap();
        let (back, rep) = revert_bytes(&aura, &to_parquet()).unwrap();
        assert!(rep.verified);
        assert_eq!(keys_of(&back), keys_of(&src));
        assert_eq!(rows_of(&back), rows_of(&src));

        // ported by commit 392c72c, which did not record it: from ("both", "1") and, in the footer only, ("footer", "2")
        let old = include_bytes!("data/ported-parquet-392c72c-keys.aura");
        let (back, rep) = revert_bytes(old, &to_parquet()).unwrap();
        assert!(rep.verified);
        let both = pairs(&[("both", "1"), ("footer", "2")]);
        assert_eq!(keys_of(&back), [both.clone(), both]);
    }

    /// A file that was not ported from Parquet has nothing to check the export against: it said verified=true
    #[test]
    fn an_export_without_a_recorded_hash_is_not_verified() {
        let dir = Dir::new("unverified");
        let (csv, plain, ported, out) = (
            dir.path("a.csv"),
            dir.path("a.aura"),
            dir.path("b.aura"),
            dir.path("o.parquet"),
        );
        std::fs::write(&csv, "ts,x\n1,2.5\n2,\n").unwrap();
        assert!(aura(&["write", &csv, &plain]).0);
        assert!(aura(&["port", &csv, &ported]).0);
        for file in [&plain, &ported] {
            let (ok, said) = aura(&["revert", file, &out, "--to", "parquet"]);
            assert!(ok && said.contains("verified=false"), "{said}");
            assert_eq!(rows_of(&std::fs::read(&out).unwrap()).num_rows(), 2);
        }
        // a damaged attachment is damage, not a file without one
        let src = parquet_of(&table(100), None);
        let (mut bytes, _) = port_bytes(&src, Some("t.parquet"), &PortOptions::default()).unwrap();
        let at = File::from_bytes(bytes.clone()).unwrap();
        let at = at
            .attachment_info(REVERT_ATTACHMENT_NAME)
            .unwrap()
            .unwrap()
            .offset;
        bytes[at as usize] ^= 1;
        assert!(revert_bytes(&bytes, &to_parquet()).is_err());
    }

    #[test]
    fn stated_time_and_key_columns_and_threads() {
        let dir = Dir::new("stated");
        let src = dir.path("t.parquet");
        std::fs::write(&src, parquet_of(&table(300_000), None)).unwrap();
        let csv = dir.path("t.csv");
        std::fs::write(&csv, "offset_ts,ts,id\n3,100,1\n4,200,1\n").unwrap();
        let ipc = dir.path("t.arrow");
        let batch = table(100);
        let mut w = arrow_ipc::writer::StreamWriter::try_new(
            std::fs::File::create(&ipc).unwrap(),
            &batch.schema(),
        )
        .unwrap();
        w.write(&batch).unwrap();
        w.finish().unwrap();
        let out = dir.path("t.aura");
        for input in [&src, &csv, &ipc] {
            let (ok, said) = aura(&["port", input, &out]);
            assert!(ok, "{said}");
            let info = aura(&["info", &out]).1;
            assert!(info.contains("Time column:  offset_ts,"), "{info}");
            let (ok, said) = aura(&[
                "port",
                input,
                &out,
                "--ts",
                "ts",
                "--key",
                "id",
                "--description",
                "two words",
            ]);
            assert!(ok, "{said}");
            let info = aura(&["info", &out]).1;
            assert!(info.contains("Time column:  ts,"), "{info}");
            assert!(info.contains("Description:  two words"), "{info}");
            let plan = aura(&["plan", "export", &out]).1;
            assert_eq!(plan.matches("key").count(), 1, "{plan}");
            let before = dir.names();
            let (ok, said) = aura(&["port", input, &out, "--ts", "nope"]);
            assert!(!ok && said.contains("nope"), "{said}");
            assert!(said.contains("t.aura'") || input != &src, "{said}");
            assert!(!said.contains(".tmp"), "{said}");
            assert_eq!(dir.names(), before, "a failed port left a file");
        }
        // the file is the same however many threads made it
        let make = |threads| {
            let opts = PortOptions {
                threads,
                ..Default::default()
            };
            port_file(&src, &out, &opts).unwrap();
            let bytes = std::fs::read(&out).unwrap();
            let revert = RevertOptions {
                threads,
                ..to_parquet()
            };
            (revert_bytes(&bytes, &revert).unwrap().0, bytes)
        };
        assert!(make(1) == make(4));
        assert!(!aura(&["port", &src, &out, "--threads", "0"]).0);
    }

    /// An integer column named like a time is taken for the time column, also when it is an offset that starts again
    /// every hour; `--no-ts` writes the file without one
    #[test]
    fn no_time_column() {
        let dir = Dir::new("no_ts");
        let offset: Int64Array = (0..5000).map(|i| i * 7919 % 3_600_000).collect();
        let batch =
            RecordBatch::try_from_iter([("offset_ts", Arc::new(offset) as ArrayRef)]).unwrap();
        let src = dir.path("t.parquet");
        std::fs::write(&src, parquet_of(&batch, None)).unwrap();
        let csv = dir.path("t.csv");
        std::fs::write(&csv, "offset_ts\n5\n3\n").unwrap();
        let (out, back) = (dir.path("t.aura"), dir.path("back.parquet"));
        for (cmd, input) in [("port", &src), ("port", &csv), ("write", &csv)] {
            assert!(aura(&[cmd, input, &out]).0);
            assert_eq!(
                File::open(&out).unwrap().schema().time_column(),
                Some("offset_ts")
            );
            let (ok, said) = aura(&[cmd, input, &out, "--no-ts"]);
            assert!(ok, "{said}");
            let info = aura(&["info", &out]).1;
            assert!(info.contains("Time column:  none"), "{info}");
            let file = File::open(&out).unwrap();
            assert_eq!(file.schema().time_column(), None);
            assert_eq!(file.time_range(), None);
            for order in [
                ["--ts", "offset_ts", "--no-ts"],
                ["--no-ts", "--ts", "offset_ts"],
            ] {
                let (ok, said) = aura(&[&[cmd, input, &out][..], &order].concat());
                assert!(!ok && said.contains("not both"), "{said}");
            }
        }
        assert!(aura(&["port", &src, &out, "--no-ts"]).0);
        let (ok, said) = aura(&["revert", &out, &back, "--to", "parquet"]);
        assert!(ok && said.contains("verified=true"), "{said}");
        let back = std::fs::read(&back).unwrap();
        assert_eq!(metadata_of(&back).schema(), &batch.schema());
        assert_eq!(rows_of(&back), batch);
    }

    /// A file ported before the port streamed (its writer: commit b5d1695), and its hash
    #[test]
    fn older_ports_still_revert() {
        let old = include_bytes!("data/ported-parquet-b5d1695.aura");
        let (back, rep) = revert_bytes(old, &to_parquet()).unwrap();
        assert!(rep.verified);
        assert_eq!(hex_sha256(&rep.sha256), OLD_HASH);
        check_old(old, &back, OLD_HASH);
    }

    /// Check a file of `source.revert` version 1 with and without a source, which is ported once more: as version 2,
    /// which has another hash of the same table.
    fn check_old(old: &[u8], source: &[u8], hash: &str) {
        let dir = Dir::new(&format!("old_{}", &hash[..8]));
        let (aura, parquet) = (dir.path("old.aura"), dir.path("t.parquet"));
        std::fs::write(&aura, old).unwrap();
        std::fs::write(&parquet, source).unwrap();
        for threads in [1, 3] {
            for source in [None, Some(Path::new(&parquet))] {
                let rep = check_file(&aura, source, threads).unwrap();
                assert_eq!(hex_sha256(&rep.sha256), hash);
                // the file that was ported is gone, this one has its table
                assert_eq!(rep.same_file, source.map(|_| false));
            }
        }
        let (new, again) = port_bytes(source, Some("t.parquet"), &PortOptions::default()).unwrap();
        let hash = hex_sha256(&again.payload_sha256);
        let old = File::from_bytes(old.to_vec()).unwrap().metadata();
        let new = File::from_bytes(new).unwrap().metadata();
        assert_eq!(new["source.acan2_sha256"], hash.as_bytes());
        assert!(old["source.canonical_sha256"] != hash.as_bytes());
        assert!(!new.contains_key("source.canonical_sha256"));
    }

    /// Main's port took nulls of a `null` column for values and a UUID for its bytes; its files keep their hash
    #[test]
    fn older_ports_of_other_types_still_revert() {
        let old = include_bytes!("data/ported-parquet-b5d1695-types.aura");
        let (back, rep) = revert_bytes(old, &to_parquet()).unwrap();
        assert!(rep.verified);
        let hash = hex_sha256(&rep.sha256);
        let meta = File::from_bytes(old.to_vec()).unwrap().metadata();
        assert_eq!(meta["source.canonical_sha256"], hash.as_bytes());
        check_old(old, &back, &hash);
    }

    /// One value of a file changed, its rows cut short, its types, names or metadata others: `verify --against` says
    /// where; the same table in another Parquet file passes.
    #[test]
    fn a_file_is_held_against_its_source() {
        let dir = Dir::new("against");
        let batch = table(70_000);
        let batch = with_metadata(&batch, "unit", "1");
        let source = parquet_of(&batch, None);
        let path = |name: &str, bytes: &[u8]| {
            std::fs::write(dir.path(name), bytes).unwrap();
            dir.path(name)
        };
        let src = path("t.parquet", &source);
        let out = dir.path("t.aura");
        let (ok, said) = aura(&["port", &src, &out, "--no-verify"]);
        assert!(ok && said.contains("verified=false"), "{said}");
        let same = |name: &str| ok_line(&aura(&["verify", &out, "--against", name]));
        assert!(same(&src).contains("rows=70000") && same(&src).contains("same_file=true"));
        // other row groups and another codec
        let props = WriterProperties::builder()
            .set_max_row_group_size(999)
            .set_compression(Compression::SNAPPY);
        let other = path("other.parquet", &parquet_of(&batch, Some(props.build())));
        assert!(same(&other).contains("same_file=false"));
        let checked = ok_line(&aura(&["revert", &out, "--check"]));
        assert!(checked.contains("rows=70000"), "{checked}");

        let column = |c: usize, a: ArrayRef| {
            let mut columns = batch.columns().to_vec();
            columns[c] = a;
            RecordBatch::try_new(batch.schema(), columns).unwrap()
        };
        let ids =
            |f: fn(i64) -> i64| Arc::new((0..70_000).map(f).collect::<Int64Array>()) as ArrayRef;
        let renamed = |from: &str| {
            let fields = batch.schema();
            let fields = fields.fields().iter().map(|f| match f.name() == from {
                true => f.as_ref().clone().with_name("other"),
                false => f.as_ref().clone(),
            });
            let schema = Schema::new(fields.collect::<Vec<_>>());
            let schema = schema.with_metadata(batch.schema().metadata().clone());
            RecordBatch::try_new(Arc::new(schema), batch.columns().to_vec()).unwrap()
        };
        let one = column(2, ids(|i| i / 100 + i64::from(i == 66_001)));
        for (what, changed, says) in [
            ("one value", one, "column 'id' differs in row 66001"),
            (
                "a row less",
                batch.slice(0, 69_999),
                "the source has only 69999 rows",
            ),
            ("a name", renamed("id"), "another schema"),
            (
                "a metadata value",
                with_metadata(&batch, "unit", "2"),
                "another schema",
            ),
        ] {
            let other = path("changed.parquet", &parquet_of(&changed, None));
            let (ok, said) = aura(&["verify", &out, "--against", &other]);
            assert!(!ok && said.contains(says), "{what}: {said}");
            assert!(!said.contains("verified=true"), "{what}: {said}");
        }
        // another file with the same table: said aloud, and an error for who asks for the file itself
        let strict = |name: &str| aura(&["verify", &out, "--against", name, "--require-same-file"]);
        ok_line(&strict(&src));
        let (ok, said) = strict(&other);
        assert!(
            !ok && said.contains("is not the file that was ported"),
            "{said}"
        );
        assert!(!said.contains("verified=true"), "{said}");
        assert!(same(&other).contains("warning: ") && !same(&src).contains("warning"));
        // files cut short: the source, then the ported one
        let cut = path("cut.parquet", &source[..source.len() / 2]);
        assert!(!aura(&["verify", &out, "--against", &cut]).0);
        let ported = std::fs::read(&out).unwrap();
        let cut = path("cut.aura", &ported[..ported.len() / 2]);
        assert!(!aura(&["verify", &cut, "--against", &src]).0);
        // one bit of the ported file, wherever it is
        for at in [ported.len() / 3, ported.len() / 2, ported.len() * 9 / 10] {
            let mut bad = ported.clone();
            bad[at] ^= 1;
            let bad = path("bad.aura", &bad);
            assert!(!aura(&["verify", &bad, "--against", &src]).0, "byte {at}");
            assert!(!aura(&["revert", &bad, "--check"]).0, "byte {at}");
        }
        for args in [
            &["revert", &out, &src, "--check"][..],
            &["revert", &out, "--check", "--no-verify"],
            &["verify", &out, "--threads", "2"],
            &["verify", &out, "--against"],
            &["verify", &out, "--require-same-file"],
            // onto itself
            &["port", &src, &src],
            &["revert", &out, &out, "--to", "parquet"],
        ] {
            assert!(!aura(args).0, "{args:?}");
        }
        assert_eq!(std::fs::read(&out).unwrap(), ported);
        assert_eq!(std::fs::read(&src).unwrap(), source);
    }

    /// A source whose texts hold the same bytes and end elsewhere, as a column and inside lists, with a recorded hash of
    /// either kind
    #[test]
    fn texts_that_end_elsewhere_are_another_source() {
        let dir = Dir::new("ends");
        let flat = |texts: &[&str]| Arc::new(StringArray::from(texts.to_vec())) as ArrayRef;
        let lists = |texts: &[&str]| {
            let mut b = ListBuilder::new(StringBuilder::new());
            for two in texts.chunks(2) {
                two.iter().for_each(|t| b.values().append_value(t));
                b.append(true);
            }
            Arc::new(b.finish()) as ArrayRef
        };
        let file = |name: &str, a: ArrayRef| {
            let batch = RecordBatch::try_from_iter([("sym", a)]).unwrap();
            std::fs::write(dir.path(name), parquet_of(&batch, None)).unwrap();
            dir.path(name)
        };
        let (one, two) = (["AB", "C", "DE", ""], ["A", "BCD", "", "E"]);
        for (a, b) in [(flat(&one), flat(&two)), (lists(&one), lists(&two))] {
            let (src, other) = (file("a.parquet", a), file("b.parquet", b));
            let out = dir.path("a.aura");
            ok_line(&aura(&["port", &src, &out, "--no-ts"]));
            ok_line(&aura(&[
                "verify",
                &out,
                "--against",
                &src,
                "--require-same-file",
            ]));
            let (ok, said) = aura(&["verify", &out, "--against", &other]);
            assert!(!ok && !said.contains("verified=true"), "{said}");
        }
        // a file of an older release, which holds the other hash
        let old = concat!(
            env!("CARGO_MANIFEST_DIR"),
            "/tests/data/ported-parquet-b5d1695.aura"
        );
        let back = dir.path("old.parquet");
        ok_line(&aura(&["revert", old, &back, "--to", "parquet"]));
        ok_line(&aura(&["verify", old, "--against", &back]));
    }

    /// An older release decodes the attachment as version 1 and meets a type it refuses, whose name says why: one that
    /// it could not decode `aura` 1.0.0 would pass over
    #[test]
    fn an_older_release_is_told_that_it_cannot_revert() {
        let dir = Dir::new("notice");
        let src = dir.path("t.parquet");
        std::fs::write(&src, parquet_of(&table(10), None)).unwrap();
        ok_line(&aura(&["port", &src, &dir.path("t.aura")]));
        let file = aura::File::open(dir.path("t.aura")).unwrap();
        let raw = file.read_attachment("source.revert").unwrap();
        assert_eq!(&raw[..8], b"SRVT\x01\x06\x00\x02");
        // the recipe: its length, the format's name, the source's hash and length, a schema
        let at = raw.windows(7).position(|w| w == b"parquet").unwrap() + 7 + 40;
        let (mut len, mut shift, mut p) = (0usize, 0, at);
        while shift == 0 || raw[p - 1] >= 0x80 {
            len |= usize::from(raw[p] & 0x7f) << shift;
            (p, shift) = (p + 1, shift + 7);
        }
        let ipc = std::io::Cursor::new(&raw[p..p + len]);
        let schema = arrow_ipc::reader::StreamReader::try_new(ipc, None).unwrap();
        let field = schema.schema().field(0).data_type().clone();
        assert!(matches!(field, DataType::Struct(_)), "{field:?}");
        assert!(format!("{field:?}").contains("revert this file with that one"));
    }

    fn ok_line((ok, said): &(bool, String)) -> String {
        assert!(*ok && said.contains("verified=true"), "{said}");
        said.clone()
    }

    fn with_metadata(batch: &RecordBatch, key: &str, value: &str) -> RecordBatch {
        let meta = [(key.to_string(), value.to_string())].into();
        let schema = Schema::clone(&batch.schema()).with_metadata(meta);
        RecordBatch::try_new(Arc::new(schema), batch.columns().to_vec()).unwrap()
    }

    fn embedded_schema(parquet: &[u8]) -> String {
        let meta = metadata_of(parquet);
        let kv = meta
            .metadata()
            .file_metadata()
            .key_value_metadata()
            .unwrap();
        let schema = kv.iter().find(|kv| kv.key == "ARROW:schema").unwrap();
        schema.value.clone().unwrap()
    }

    /// Parquet has no durations and no time zones, writers store seconds as milliseconds and date64 as days, and the
    /// embedded schema says what the column was. The Rust library passes over that; the port printed verified=true
    /// for files that came back with other types.
    #[test]
    fn types_that_only_the_embedded_schema_has_come_back() {
        use arrow_array::{Date32Array, TimestampMillisecondArray};
        use arrow_schema::TimeUnit::{Millisecond, Second};
        use parquet::arrow::arrow_writer::ArrowWriterOptions;
        use parquet::arrow::{add_encoded_arrow_schema_to_metadata, encode_arrow_schema};
        let int = Arc::new(Int64Array::from(vec![Some(-5), None, Some(7)])) as ArrayRef;
        let days = Arc::new(Date32Array::from(vec![Some(1), None, Some(-9)])) as ArrayRef;
        let at = TimestampMillisecondArray::from(vec![Some(1000), None, Some(-2000)]);
        let at = Arc::new(at.with_timezone("UTC")) as ArrayRef;
        let zone = Some("Europe/Berlin".into());
        let duration = DataType::Duration(Millisecond);
        // the column as Parquet has it, the type the writer embeds, the type Arrow C++ reads
        for (column, says, want) in [
            (int, duration.clone(), duration),
            (days, DataType::Date64, DataType::Date32),
            (
                at,
                DataType::Timestamp(Second, zone.clone()),
                DataType::Timestamp(Millisecond, zone),
            ),
        ] {
            let schema = |dt: &DataType| Schema::new(vec![Field::new("c", dt.clone(), true)]);
            let mut props = WriterProperties::builder().build();
            add_encoded_arrow_schema_to_metadata(&schema(&says), &mut props);
            let opts = ArrowWriterOptions::new()
                .with_properties(props)
                .with_skip_arrow_metadata(true);
            let stored = Arc::new(schema(column.data_type()));
            let mut w =
                ArrowWriter::try_new_with_options(Vec::new(), stored.clone(), opts).unwrap();
            w.write(&RecordBatch::try_new(stored, vec![column]).unwrap())
                .unwrap();
            let src = w.into_inner().unwrap();
            let (aura, rep) = port_bytes(&src, None, &PortOptions::default()).unwrap();
            let (back, rrep) = revert_bytes(&aura, &to_parquet()).unwrap();
            assert!(rrep.verified && rrep.sha256 == rep.payload_sha256);
            assert_eq!(embedded_schema(&back), encode_arrow_schema(&schema(&want)));
            let physical = |f: &[u8]| {
                let m = metadata_of(f);
                let c = m.metadata().file_metadata().schema_descr().column(0);
                (c.physical_type(), c.logical_type())
            };
            assert_eq!(physical(&back), physical(&src));
        }
    }

    /// INT96 timestamps are read as 64-bit nanoseconds: one of the year 3000 came back as one of 1830
    #[test]
    fn int96_timestamps_beyond_nanoseconds_are_refused() {
        use parquet::data_type::{Int96, Int96Type};
        use parquet::file::writer::SerializedFileWriter;
        let schema = "message m { optional int64 i; optional int96 at; }";
        let schema = Arc::new(parquet::schema::parser::parse_message_type(schema).unwrap());
        let at = |days: u32| {
            let mut v = Int96::new();
            v.set_data(5, 0, 2_440_588 + days);
            v
        };
        let file = |values: [Int96; 2]| {
            let mut w =
                SerializedFileWriter::new(Vec::new(), schema.clone(), Default::default()).unwrap();
            let mut g = w.next_row_group().unwrap();
            let mut c = g.next_column().unwrap().unwrap();
            c.typed::<parquet::data_type::Int64Type>()
                .write_batch(&[1, 2, 3], Some(&[1, 1, 1]), None)
                .unwrap();
            c.close().unwrap();
            let mut c = g.next_column().unwrap().unwrap();
            c.typed::<Int96Type>()
                .write_batch(&values, Some(&[1, 0, 1]), None)
                .unwrap();
            c.close().unwrap();
            g.close().unwrap();
            w.into_inner().unwrap()
        };
        let (aura, _) =
            port_bytes(&file([0, 106_751].map(at)), None, &PortOptions::default()).unwrap();
        assert!(revert_bytes(&aura, &to_parquet()).unwrap().1.verified);
        // the first nanoseconds that fit are not a whole second's: 1677-09-21, 00:12:43.145224192
        let (day, ns) = (2_440_588 - 106_752, 763_145_224_192u64);
        let int96 = |ns: u64| {
            let mut v = Int96::new();
            v.set_data(ns as u32, (ns >> 32) as u32, day);
            v
        };
        for (ns, fits) in [(ns, true), (ns - 1, false)] {
            assert_eq!(int96(ns).to_nanos(), if fits { i64::MIN } else { i64::MAX });
            assert_eq!(
                port_bytes(&file([int96(ns); 2]), None, &PortOptions::default()).is_ok(),
                fits
            );
        }
        let e = port_bytes(&file([0, 376_200].map(at)), None, &PortOptions::default()).unwrap_err();
        assert!(
            e.to_string().contains("'at'") && e.to_string().contains("INT96"),
            "{e}"
        );
    }

    const OLD_HASH: &str = "fa9580e64dc9136354a16fe70e4291827b312a09b22129c06a68b2916efa505c";
}

/// The sources that come back byte for byte are checked the same way, in an archive too, and nothing is written
#[test]
fn a_text_file_is_held_against_its_source() {
    let dir = std::env::temp_dir().join(format!("aura_check_text_{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let (src, out) = (dir.join("t.csv"), dir.join("t.aura"));
    let text = "id,v\n1,2.50\n2,x\n";
    std::fs::write(&src, text).unwrap();
    port_file(&src, &out, &PortOptions::default()).unwrap();
    for (source, same) in [(None, None), (Some(src.as_path()), Some(true))] {
        let rep = check_file(&out, source, 1).unwrap();
        assert!(rep.byte_exact && rep.rows == 2 && rep.same_file == same);
        assert_eq!(rep.sha256, sha256_bytes(text.as_bytes()));
    }
    let other = dir.join("other.csv");
    std::fs::write(&other, text.replace("2.50", "2.5")).unwrap();
    let e = check_file(&out, Some(&other), 1).unwrap_err().to_string();
    assert!(e.contains("byte 10 differs"), "{e}");
    #[cfg(feature = "compression")]
    {
        let gz = |level| {
            let mut w = flate2::write::GzEncoder::new(Vec::new(), flate2::Compression::new(level));
            w.write_all(text.repeat(50).as_bytes()).unwrap();
            w.finish().unwrap()
        };
        let src = dir.join("t.csv.gz");
        std::fs::write(&src, gz(1)).unwrap();
        port_file(&src, &out, &PortOptions::default()).unwrap();
        let same = || check_file(&out, Some(&src), 1).unwrap().same_file;
        assert_eq!(same(), Some(true));
        std::fs::write(&src, gz(9)).unwrap();
        assert_eq!(same(), Some(false), "the same text in another archive");
    }
    let none = dir.join("none.aura");
    let batch = aura::Batch::new(vec![("x", aura::Column::Int64(vec![1]))]).unwrap();
    aura::write(&none, &batch).unwrap();
    let e = check_file(&none, None, 1).unwrap_err().to_string();
    assert!(e.contains("source.revert"), "{e}");
    std::fs::remove_dir_all(&dir).unwrap();
}

#[test]
fn tier1_csv_and_json_book_edge_cases_byte_exact() {
    // CSV traps: clean quoted strings, escaped quotes, int->float promotion after row 0,
    // leading null before bool column, all-null column, malformed short/long rows, non-UTF-8 bytes,
    // CRLF without trailing newline, and unterminated quote at EOF.
    let csv_traps: &[&[u8]] = &[
        b"id,sym,num,flag,empty,note\r\n1,\"BTCUSDT\",10,,NULL,\"plain\"\r\n2,\"ETH\"\"USDT\",10.5,true,,\"has,comma\"\r\n3,SOLUSDT,11.25,false,,ok\r\n4,SHORT\r\n5,AVAXUSDT,12.00,true,,\"unterminated",
        b"id,raw\n1,\xff\xfe\x80\n2,\"\xff\"\"x\"\n3,clean\n",
    ];
    for (idx, &src) in csv_traps.iter().enumerate() {
        let (aura_b, rep) = port_bytes(src, Some("trap.csv"), &PortOptions::default()).unwrap();
        assert!(rep.verified, "csv trap {idx}");
        let (rebuilt, rrep) = revert_bytes(&aura_b, &RevertOptions::default()).unwrap();
        assert_eq!(rebuilt, src, "csv trap {idx} byte mismatch");
        assert_eq!(rrep.sha256, sha256_bytes(src));
    }

    // Book NDJSON trap: "asks" appears BEFORE "bids" in object order WITH mixed-precision level
    // exceptions on both sides, empty messages, reordered-key message exception, and escaped text.
    let book_ndjson = concat!(
        "{\"ts\":1000,\"note\":\"a\\nb\\\"c\\u0007\",\"a\":[[\"101.500\",\"2.50\"],[\"102.00\",\"1.000\"]],\"b\":[[\"100.50\",\"3.00\"],[\"99.500\",\"4.25\"]]}\n",
        "{\"ts\":1005,\"note\":\"empty\",\"a\":[],\"b\":[]}\n",
        "{\"ts\":1010,\"note\":\"ok\",\"a\":[[\"101.50\",\"2.50\"]],\"b\":[[\"100.50\",\"3.0000\"]]}\n",
        "{\"note\":\"reordered\",\"ts\":1015,\"b\":[[\"100.00\",\"1.00\"]],\"a\":[[\"101.00\",\"1.00\"]]}\n",
    );
    let (aura_bk, rep_bk) = port_bytes(
        book_ndjson.as_bytes(),
        Some("asks_first_book.ndjson"),
        &PortOptions::default(),
    )
    .unwrap();
    assert_eq!(rep_bk.source_kind, SourceKind::JsonBook);
    assert!(rep_bk.verified);
    assert!(
        rep_bk.exceptions > 0,
        "expected mixed-precision/empty/reordered exceptions"
    );
    let (rebuilt_bk, rrep_bk) = revert_bytes(&aura_bk, &RevertOptions::default()).unwrap();
    assert_eq!(rebuilt_bk, book_ndjson.as_bytes());
    assert_eq!(rrep_bk.sha256, sha256_bytes(book_ndjson.as_bytes()));
}

#[cfg(feature = "parquet")]
#[test]
fn arrow_ipc_non_canonical_trailing_bits_padding_wide_and_nullable() {
    use arrow_array::{Array, BooleanArray, Float64Array, Int64Array, RecordBatch, StringArray};
    use arrow_schema::{DataType, Field, Schema as ArrowSchema};
    use std::sync::Arc;

    // 1. Non-null stream with 13 rows (not multiple of 8 -> 3 unused trailing bits in Bool bitmap)
    //    and injected non-zero trailing bits + non-zero buffer padding bytes.
    let schema = Arc::new(ArrowSchema::new(vec![
        Field::new("ts", DataType::Int64, false),
        Field::new("flag", DataType::Boolean, false),
        Field::new("sym", DataType::Utf8, false),
    ]));
    let n = 13usize;
    let rb = RecordBatch::try_new(
        schema.clone(),
        vec![
            Arc::new(Int64Array::from(
                (0..n as i64).map(|i| 1000 + i).collect::<Vec<_>>(),
            )),
            Arc::new(BooleanArray::from(
                (0..n).map(|i| (i & 1) == 0).collect::<Vec<_>>(),
            )),
            Arc::new(StringArray::from(vec!["BTC"; n])),
        ],
    )
    .unwrap();
    let mut clean_ipc = Vec::new();
    {
        let mut w = arrow_ipc::writer::StreamWriter::try_new(&mut clean_ipc, &schema).unwrap();
        w.write(&rb).unwrap();
        w.finish().unwrap();
    }

    // Clean non-null IPC should need zero patches on direct canonical fast path.
    let (aura_clean, rep_clean) =
        port_bytes(&clean_ipc, Some("clean.arrow"), &PortOptions::default()).unwrap();
    assert_eq!(rep_clean.source_kind, SourceKind::ArrowIpc);
    assert!(rep_clean.verified);
    let (rev_clean, _) = revert_bytes(&aura_clean, &RevertOptions::default()).unwrap();
    assert_eq!(rev_clean, clean_ipc);

    // Mutate unused trailing bits in the Boolean bitmap & trailing padding byte in the RecordBatch
    // body (without touching live values or FlatBuffer metadata) to force patch diffing.
    let mut dirty_ipc = clean_ipc.clone();
    // Locate the RecordBatch body: after schema message + RecordBatch continuation/meta header.
    let read_u32 =
        |b: &[u8], p: usize| u32::from_le_bytes(b[p..p + 4].try_into().unwrap()) as usize;
    let mut pos = 0usize;
    // Schema message
    assert_eq!(read_u32(&dirty_ipc, pos), 0xffff_ffff);
    let sm_len = read_u32(&dirty_ipc, pos + 4);
    pos += 8 + sm_len;
    // RecordBatch message
    assert_eq!(read_u32(&dirty_ipc, pos), 0xffff_ffff);
    let rb_meta_len = read_u32(&dirty_ipc, pos + 4);
    let body_start = pos + 8 + rb_meta_len;
    let body_end = dirty_ipc.len() - 8; // before 8-byte EOS marker
    assert!(body_end > body_start + 13 * 8 + 8);
    // In `dirty_ipc`, `ts` occupies 13*8=104 bytes padded to 112 -> bytes [104..112] are padding,
    // `flag` occupies 2 bytes (13 bits -> upper 3 bits of byte 1 are unused) padded to 8 -> [114..120] padding.
    dirty_ipc[body_start + 105] = 0xAB; // intra/inter-buffer padding byte
    dirty_ipc[body_start + 113] |= 0xE0; // unused upper 3 bits of Bool bitmap
    dirty_ipc[body_end - 1] = 0x5A; // tail padding byte of last buffer

    let (aura_dirty, rep_dirty) =
        port_bytes(&dirty_ipc, Some("dirty.arrow"), &PortOptions::default()).unwrap();
    assert!(rep_dirty.verified);
    assert!(
        rep_dirty.exceptions >= 2,
        "non-zero trailing bits & padding must produce sparse patches, got {}",
        rep_dirty.exceptions
    );
    let (rev_dirty, _) = revert_bytes(&aura_dirty, &RevertOptions::default()).unwrap();
    assert_eq!(rev_dirty, dirty_ipc);

    // 2. Wide 104-column non-null stream + nullable stream round-trip exact.
    let wide_fields: Vec<Field> = (0..104)
        .map(|c| Field::new(format!("c{c}"), DataType::Float64, false))
        .collect();
    let wide_schema = Arc::new(ArrowSchema::new(wide_fields));
    let wide_cols: Vec<Arc<dyn Array>> = (0..104)
        .map(|c| {
            Arc::new(Float64Array::from(
                (0..64)
                    .map(|r| (r * 100 + c) as f64 * 0.5)
                    .collect::<Vec<_>>(),
            )) as Arc<dyn Array>
        })
        .collect();
    let wide_rb = RecordBatch::try_new(wide_schema.clone(), wide_cols).unwrap();
    let mut wide_ipc = Vec::new();
    {
        let mut w = arrow_ipc::writer::StreamWriter::try_new(&mut wide_ipc, &wide_schema).unwrap();
        w.write(&wide_rb).unwrap();
        w.finish().unwrap();
    }
    let (aura_w, rep_w) =
        port_bytes(&wide_ipc, Some("wide.arrow"), &PortOptions::default()).unwrap();
    assert!(rep_w.verified);
    assert_eq!(
        revert_bytes(&aura_w, &RevertOptions::default()).unwrap().0,
        wide_ipc
    );

    let null_schema = Arc::new(ArrowSchema::new(vec![
        Field::new("ts", DataType::Int64, true),
        Field::new("sym", DataType::Utf8, true),
    ]));
    let null_rb = RecordBatch::try_new(
        null_schema.clone(),
        vec![
            Arc::new(Int64Array::from(vec![
                Some(1),
                None,
                Some(3),
                None,
                Some(5),
            ])),
            Arc::new(StringArray::from(vec![
                Some("A"),
                None,
                Some("BB"),
                Some("A"),
                None,
            ])),
        ],
    )
    .unwrap();
    let mut null_ipc = Vec::new();
    {
        let mut w = arrow_ipc::writer::StreamWriter::try_new(&mut null_ipc, &null_schema).unwrap();
        w.write(&null_rb).unwrap();
        w.finish().unwrap();
    }
    let (aura_n, rep_n) =
        port_bytes(&null_ipc, Some("null.arrow"), &PortOptions::default()).unwrap();
    assert!(rep_n.verified);
    assert_eq!(
        revert_bytes(&aura_n, &RevertOptions::default()).unwrap().0,
        null_ipc
    );

    // 3. Role 0 explicit all-valid bitmap on nullable field (13 rows -> 3 unused trailing bits),
    //    Role 3 LargeUtf8 (64-bit offsets), rebased first != 0 offsets (32-bit & 64-bit),
    //    and multi-batch Arrow IPC stream.
    use arrow_array::LargeStringArray;
    use arrow_buffer::{BooleanBuffer, Buffer, NullBuffer};

    // 3a. Multi-batch stream with LargeUtf8 (role 3), Bool, Int64, and nullable field with explicit
    //     all-valid NullBuffer (role 0).
    let mb_schema = Arc::new(ArrowSchema::new(vec![
        Field::new("ts", DataType::Int64, true),
        Field::new("flag", DataType::Boolean, false),
        Field::new("txt32", DataType::Utf8, false),
        Field::new("txt64", DataType::LargeUtf8, true),
    ]));
    // Build an explicit all-valid NullBuffer with dirty upper bits in the last byte (13 rows -> byte 1 = 0xFF).
    let all_valid_13 = NullBuffer::new(BooleanBuffer::new(
        Buffer::from(vec![0xFFu8, 0xFFu8]),
        0,
        13,
    ));
    let mk_batch = |base: i64| {
        RecordBatch::try_new(
            mb_schema.clone(),
            vec![
                Arc::new(Int64Array::new(
                    (0..13i64).map(|i| base + i).collect::<Vec<_>>().into(),
                    Some(all_valid_13.clone()),
                )),
                Arc::new(BooleanArray::from(
                    (0..13)
                        .map(|i| ((base as usize + i) & 1) == 0)
                        .collect::<Vec<_>>(),
                )),
                Arc::new(StringArray::from(
                    (0..13)
                        .map(|i| format!("s{}_{i}", base))
                        .collect::<Vec<_>>(),
                )),
                Arc::new(LargeStringArray::from(
                    (0..13)
                        .map(|i| Some(format!("L{}_{i}", base)))
                        .collect::<Vec<_>>(),
                )),
            ],
        )
        .unwrap()
    };
    let mut mb_ipc = Vec::new();
    {
        let mut w = arrow_ipc::writer::StreamWriter::try_new(&mut mb_ipc, &mb_schema).unwrap();
        w.write(&mk_batch(100)).unwrap();
        w.write(&mk_batch(200)).unwrap();
        w.write(&mk_batch(300)).unwrap();
        w.finish().unwrap();
    }
    let (aura_mb, rep_mb) =
        port_bytes(&mb_ipc, Some("multibatch.arrow"), &PortOptions::default()).unwrap();
    assert!(rep_mb.verified);
    assert_eq!(
        revert_bytes(&aura_mb, &RevertOptions::default()).unwrap().0,
        mb_ipc
    );

    // 3a-ii. Explicit non-empty `role 0` all-valid bitmap on a nullable field (13 rows -> 2 bytes):
    //        write 1 null at row 0 so StreamWriter emits a non-empty role-0 validity bitmap buffer
    //        [0xFE, 0x1F, 0..], then flip bit 0 -> 1 to produce a genuine non-empty all-valid
    //        bitmap (both clean [0xFF, 0x1F] and dirty trailing bits [0xFF, 0xFF]).
    let av_schema = Arc::new(ArrowSchema::new(vec![Field::new(
        "ts",
        DataType::Int64,
        true,
    )]));
    let av_rb = RecordBatch::try_new(
        av_schema.clone(),
        vec![Arc::new(Int64Array::from(
            (0..13i64)
                .map(|i| if i == 0 { None } else { Some(1000 + i) })
                .collect::<Vec<_>>(),
        ))],
    )
    .unwrap();
    let mut av_ipc = Vec::new();
    {
        let mut w = arrow_ipc::writer::StreamWriter::try_new(&mut av_ipc, &av_schema).unwrap();
        w.write(&av_rb).unwrap();
        w.finish().unwrap();
    }
    let mut av_pos = 0usize;
    assert_eq!(read_u32(&av_ipc, av_pos), 0xffff_ffff);
    av_pos += 8 + read_u32(&av_ipc, av_pos + 4);
    assert_eq!(read_u32(&av_ipc, av_pos), 0xffff_ffff);
    let av_body = av_pos + 8 + read_u32(&av_ipc, av_pos + 4);
    assert_eq!(
        &av_ipc[av_body..av_body + 2],
        &[0xFEu8, 0x1Fu8],
        "expected non-empty role-0 bitmap"
    );
    // Clean non-empty all-valid bitmap [0xFF, 0x1F]: hits can_direct_canonical + is_canonical_direct_exact.
    av_ipc[av_body] = 0xFF;
    let (aura_av_clean, rep_av_clean) = port_bytes(
        &av_ipc,
        Some("allvalid_clean.arrow"),
        &PortOptions::default(),
    )
    .unwrap();
    assert!(rep_av_clean.verified);
    assert_eq!(rep_av_clean.exceptions, 0);
    assert_eq!(
        revert_bytes(&aura_av_clean, &RevertOptions::default())
            .unwrap()
            .0,
        av_ipc
    );
    // Dirty trailing bits [0xFF, 0xFF] in non-empty all-valid role-0 bitmap: hits direct patch diff.
    av_ipc[av_body + 1] = 0xFF;
    let (aura_av_dirty, rep_av_dirty) = port_bytes(
        &av_ipc,
        Some("allvalid_dirty.arrow"),
        &PortOptions::default(),
    )
    .unwrap();
    assert!(rep_av_dirty.verified);
    assert!(rep_av_dirty.exceptions >= 1);
    assert_eq!(
        revert_bytes(&aura_av_dirty, &RevertOptions::default())
            .unwrap()
            .0,
        av_ipc
    );

    // 3b. Valid rebased non-zero `offsets[0] > 0` for BOTH Utf8 (role 2) and LargeUtf8 (role 3):
    //     write ["XXXXa", "b"] (offsets [0, 5, 6], data length = 6 in FlatBuffer), then change
    //     only offsets[0] from 0 -> 4 so offsets=[4, 5, 6] slice "a","b" after 4 garbage bytes "XXXX".
    let rb_schema = Arc::new(ArrowSchema::new(vec![
        Field::new("s32", DataType::Utf8, false),
        Field::new("s64", DataType::LargeUtf8, false),
    ]));
    let rb_rebased = RecordBatch::try_new(
        rb_schema.clone(),
        vec![
            Arc::new(StringArray::from(vec!["XXXXa", "b"])),
            Arc::new(LargeStringArray::from(vec!["YYYYx", "y"])),
        ],
    )
    .unwrap();
    let mut rebased_ipc = Vec::new();
    {
        let mut w = arrow_ipc::writer::StreamWriter::try_new(&mut rebased_ipc, &rb_schema).unwrap();
        w.write(&rb_rebased).unwrap();
        w.finish().unwrap();
    }
    let mut rpos = 0usize;
    assert_eq!(read_u32(&rebased_ipc, rpos), 0xffff_ffff);
    rpos += 8 + read_u32(&rebased_ipc, rpos + 4);
    assert_eq!(read_u32(&rebased_ipc, rpos), 0xffff_ffff);
    let rbody = rpos + 8 + read_u32(&rebased_ipc, rpos + 4);
    let s32_pat = [0u8, 0, 0, 0, 5, 0, 0, 0, 6, 0, 0, 0];
    let s64_pat = [
        0u8, 0, 0, 0, 0, 0, 0, 0, 5, 0, 0, 0, 0, 0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 0,
    ];
    let s32_off = rbody
        + rebased_ipc[rbody..rebased_ipc.len() - 8]
            .windows(s32_pat.len())
            .position(|w| w == s32_pat)
            .expect("locate s32 offsets");
    let s64_off = s32_off
        + 12
        + rebased_ipc[s32_off + 12..rebased_ipc.len() - 8]
            .windows(s64_pat.len())
            .position(|w| w == s64_pat)
            .expect("locate s64 offsets");
    // Rebase offsets[0] from 0 -> 4 so live rows are ["a", "b"] and ["x", "y"] with prefix bytes "XXXX"/"YYYY".
    rebased_ipc[s32_off..s32_off + 4].copy_from_slice(&4i32.to_le_bytes());
    rebased_ipc[s64_off..s64_off + 8].copy_from_slice(&4i64.to_le_bytes());

    let (aura_rb, rep_rb) =
        port_bytes(&rebased_ipc, Some("rebased.arrow"), &PortOptions::default()).unwrap();
    assert!(rep_rb.verified);
    assert!(
        rep_rb.exceptions >= 2,
        "rebased offsets + prefix bytes must record patches"
    );
    let (rev_rb, _) = revert_bytes(&aura_rb, &RevertOptions::default()).unwrap();
    assert_eq!(rev_rb, rebased_ipc);
    // Also verify Aura decoded the actual rebased strings ("a","b") and ("x","y") cleanly!
    let f_rb = File::from_bytes(aura_rb).unwrap();
    let q_rb = f_rb.query().finish().unwrap();
    assert_eq!(
        (
            q_rb.column("s32").unwrap().str_at(0).unwrap(),
            q_rb.column("s32").unwrap().str_at(1).unwrap(),
            q_rb.column("s64").unwrap().str_at(0).unwrap(),
            q_rb.column("s64").unwrap().str_at(1).unwrap(),
        ),
        ("a", "b", "x", "y")
    );
}
