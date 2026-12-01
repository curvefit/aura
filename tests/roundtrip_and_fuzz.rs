use aura::{read, scan, write_to_vec, Axis, Batch, Col, Column, File, Profile, Schema, Writer};
use std::collections::BTreeMap;

struct Rng(u64);
impl Rng {
    fn next_u64(&mut self) -> u64 {
        self.0 = self.0.wrapping_add(0x9e3779b97f4a7c15);
        let mut z = self.0;
        z = (z ^ (z >> 30)).wrapping_mul(0xbf58476d1ce4e5b9);
        z = (z ^ (z >> 27)).wrapping_mul(0x94d049bb133111eb);
        z ^ (z >> 31)
    }
    fn range_i64(&mut self, lo: i64, hi: i64) -> i64 {
        let span = (hi as i128 - lo as i128 + 1) as u64;
        lo + (self.next_u64() % span) as i64
    }
}

#[test]
fn test_flat_presets_and_dirty_candles() {
    let mut rng = Rng(0x1234_5678_9abc_def0);
    let n = 5_000usize;

    // 1. Trades with UUIDs, Strings, Nullable, and Product-like notional
    let mut ts = Vec::with_capacity(n);
    let mut side = Vec::with_capacity(n);
    let mut px = Vec::with_capacity(n);
    let mut qty = Vec::with_capacity(n);
    let mut uuids = Vec::with_capacity(n);
    let mut str_ids = Vec::with_capacity(n);
    let dict = vec![
        "ESZ6".to_string(),
        "NQZ6".to_string(),
        "BTC-PERP".to_string(),
    ];

    let mut t = 1_700_000_000_000i64;
    let mut p = 585_000i64;
    for i in 0..n {
        t += rng.range_i64(0, 12);
        let s = (rng.next_u64() & 1) != 0;
        p += if s {
            -25 * rng.range_i64(0, 3)
        } else {
            25 * rng.range_i64(0, 3)
        };
        let q = rng.range_i64(1, 200);
        ts.push(t);
        side.push(s);
        px.push(p);
        qty.push(q);
        let mut u = [0u8; 16];
        // Shared UUIDv7-like 10-byte prefix + varying 6-byte tail
        u[..10].copy_from_slice(&[0x01, 0x8f, 0x22, 0xaa, 0x70, 0x11, 0x7a, 0x00, 0x80, 0x01]);
        let r64 = rng.next_u64().to_le_bytes();
        u[10..16].copy_from_slice(&r64[..6]);
        uuids.push(u);
        str_ids.push((i % dict.len()) as i32);
    }

    let mut nullable_tag = Vec::with_capacity(n);
    let mut null_mask = Vec::with_capacity(n);
    for i in 0..n {
        if i % 7 == 0 {
            nullable_tag.push(0i64);
            null_mask.push(1u8);
        } else {
            nullable_tag.push((i as i64) * 3 - 50);
            null_mask.push(0u8);
        }
    }

    let mut batch = Batch::new(vec![
        ("ts", Column::Int64(ts.clone())),
        ("side", Column::Bool(side.clone())),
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
                values: qty.clone(),
                scale: 0,
            },
        ),
        ("trade_id", Column::Bytes16(uuids.clone())),
        (
            "symbol",
            Column::Str {
                ids: str_ids.clone(),
                dict: dict.clone(),
            },
        ),
    ])
    .unwrap();
    batch
        .push_column(
            "opt_tag".to_string(),
            Axis::Parent,
            Column::Int64(nullable_tag.clone()),
            Some(null_mask.clone()),
        )
        .unwrap();

    let bytes = write_to_vec(&batch).unwrap();
    let f = File::from_bytes(bytes).unwrap();
    assert_eq!(f.parent_rows(), n);

    let got = f.query().finish().unwrap();
    assert_eq!(got.column("ts").unwrap().as_i64().unwrap(), &ts[..]);
    assert_eq!(got.column("side").unwrap().as_bool().unwrap(), &side[..]);
    assert_eq!(got.column("price").unwrap().as_i64().unwrap(), &px[..]);
    assert_eq!(got.column("qty").unwrap().as_i64().unwrap(), &qty[..]);
    assert_eq!(
        got.column("trade_id").unwrap().as_bytes16().unwrap(),
        &uuids[..]
    );
    assert_eq!(
        got.column("symbol").unwrap(),
        &Column::Str { ids: str_ids, dict }
    );

    let opt_col = got.columns()[6].data();
    let got_nulls = got.columns()[6].nulls().unwrap();
    assert_eq!(got_nulls, &null_mask[..]);
    let got_opt = opt_col.as_i64().unwrap();
    for i in 0..n {
        if null_mask[i] == 0 {
            assert_eq!(got_opt[i], nullable_tag[i]);
        }
    }

    // Column projection & timestamp range slice
    let t_lo = ts[1000];
    let t_hi = ts[2500];
    let proj = f
        .query()
        .columns(&["price", "ts"])
        .range(t_lo..=t_hi)
        .finish()
        .unwrap();
    let exp_indices: Vec<usize> = (0..n).filter(|&i| ts[i] >= t_lo && ts[i] <= t_hi).collect();
    assert_eq!(proj.parent_rows(), exp_indices.len());
    let proj_px = proj.column("price").unwrap().as_i64().unwrap();
    let proj_ts = proj.column("ts").unwrap().as_i64().unwrap();
    for (k, &orig_idx) in exp_indices.iter().enumerate() {
        assert_eq!(proj_px[k], px[orig_idx]);
        assert_eq!(proj_ts[k], ts[orig_idx]);
    }

    // 2. Dirty / Broken Candles (high < open, low > close, off-grid timestamp jumps)
    let candle_opts = aura::WriteOptions::new().block_size(128);
    let cn = 600usize;
    let mut cts = Vec::with_capacity(cn);
    let mut open = Vec::with_capacity(cn);
    let mut close = Vec::with_capacity(cn);
    let mut high = Vec::with_capacity(cn);
    let mut low = Vec::with_capacity(cn);
    let mut vol = Vec::with_capacity(cn);
    for i in 0..cn {
        // Intentional grid breaks every 97 bars
        let jitter = if i % 97 == 0 { -15_000 } else { 0 };
        cts.push(1_700_000_000_000i64 + (i as i64) * 60_000 + jitter);
        let o = 100_000 + rng.range_i64(-500, 500);
        let c = o + rng.range_i64(-200, 200);
        // Intentional broken high/low invariants every 29 bars
        let (h, l) = if i % 29 == 0 {
            (o.min(c) - 50, o.max(c) + 50)
        } else {
            (
                o.max(c) + rng.range_i64(0, 150),
                o.min(c) - rng.range_i64(0, 150),
            )
        };
        open.push(o);
        close.push(c);
        high.push(h);
        low.push(l);
        vol.push(rng.range_i64(0, 1_000_000));
    }
    let cbatch = Batch::new(vec![
        ("ts", Column::Int64(cts.clone())),
        (
            "open",
            Column::Fixed64 {
                values: open.clone(),
                scale: 2,
            },
        ),
        (
            "close",
            Column::Fixed64 {
                values: close.clone(),
                scale: 2,
            },
        ),
        (
            "high",
            Column::Fixed64 {
                values: high.clone(),
                scale: 2,
            },
        ),
        (
            "low",
            Column::Fixed64 {
                values: low.clone(),
                scale: 2,
            },
        ),
        (
            "volume",
            Column::Fixed64 {
                values: vol.clone(),
                scale: 4,
            },
        ),
    ])
    .unwrap();
    let mut cw = Writer::open_memory(&candle_opts).unwrap();
    cw.write_batch(&cbatch).unwrap();
    let cbytes = cw.finish_into_vec().unwrap();
    let cf = File::from_bytes(cbytes).unwrap();
    let cgot = cf.query().threads(4).finish().unwrap();
    assert_eq!(cgot.column("ts").unwrap().as_i64().unwrap(), &cts[..]);
    assert_eq!(cgot.column("open").unwrap().as_i64().unwrap(), &open[..]);
    assert_eq!(cgot.column("close").unwrap().as_i64().unwrap(), &close[..]);
    assert_eq!(cgot.column("high").unwrap().as_i64().unwrap(), &high[..]);
    assert_eq!(cgot.column("low").unwrap().as_i64().unwrap(), &low[..]);
    assert_eq!(cgot.column("volume").unwrap().as_i64().unwrap(), &vol[..]);
}

#[test]
fn test_boundary_block_sizes_and_i64_wrapping() {
    for &n in &[0usize, 1, 2, 3, 31, 32, 33, 63, 64, 65, 513] {
        let extremes = [
            i64::MIN,
            i64::MIN + 1,
            -1_000_000_000_000,
            -1,
            0,
            1,
            1_000_000_000_000,
            i64::MAX - 1,
            i64::MAX,
        ];
        let v_ext: Vec<i64> = (0..n).map(|i| extremes[i % extremes.len()]).collect();
        let v_const: Vec<i64> = vec![42; n];
        let v_sparse: Vec<i64> = (0..n)
            .map(|i| if i % 120 == 7 { 9999 } else { 0 })
            .collect();
        let v_bool: Vec<bool> = (0..n).map(|i| (i * 7) % 5 == 0).collect();

        let schema = Schema::new([
            Col::timestamp("ts"),
            Col::int("const_col"),
            Col::int("sparse_col"),
            Col::flag("flag_col"),
        ])
        .unwrap()
        .with_block_size(64);

        let batch = Batch::new(vec![
            ("ts", Column::Int64(v_ext.clone())),
            ("const_col", Column::Int64(v_const.clone())),
            ("sparse_col", Column::Int64(v_sparse.clone())),
            ("flag_col", Column::Bool(v_bool.clone())),
        ])
        .unwrap();

        let mut w = Writer::create_memory(&schema).unwrap();
        w.write_batch(&batch).unwrap();
        let mem = w.finish_into_vec().unwrap();
        let f = File::from_bytes(mem).unwrap();
        assert_eq!(f.parent_rows(), n);
        let got = f.query().threads(4).finish().unwrap();
        assert_eq!(got.column("ts").unwrap().as_i64().unwrap(), &v_ext[..]);
        assert_eq!(
            got.column("const_col").unwrap().as_i64().unwrap(),
            &v_const[..]
        );
        assert_eq!(
            got.column("sparse_col").unwrap().as_i64().unwrap(),
            &v_sparse[..]
        );
        assert_eq!(
            got.column("flag_col").unwrap().as_bool().unwrap(),
            &v_bool[..]
        );
    }
}

#[test]
fn test_orderbook_seeded_blocks_and_depth_k_against_btreemap() {
    let mut rng = Rng(0xfeed_face_cafe_beef);
    let m_rows = 420usize; // With block_size = 50 -> 9 blocks

    let mut ts_vec = Vec::with_capacity(m_rows);
    let mut snap_vec = Vec::with_capacity(m_rows);
    let mut bid_cnts = Vec::with_capacity(m_rows);
    let mut ask_cnts = Vec::with_capacity(m_rows);
    let mut px_vec = Vec::new();
    let mut qty_vec = Vec::new();

    // Reference order book: bids (px -> qty), asks (px -> qty)
    let mut ref_bids: BTreeMap<i64, i64> = BTreeMap::new();
    let mut ref_asks: BTreeMap<i64, i64> = BTreeMap::new();
    let mut prev_bids: BTreeMap<i64, i64> = BTreeMap::new();
    let mut prev_asks: BTreeMap<i64, i64> = BTreeMap::new();

    let mut exp_top10_bp = Vec::with_capacity(m_rows * 10);
    let mut exp_top10_bq = Vec::with_capacity(m_rows * 10);
    let mut exp_top10_ap = Vec::with_capacity(m_rows * 10);
    let mut exp_top10_aq = Vec::with_capacity(m_rows * 10);

    let mut cur_ts = 1_700_000_000_000i64;
    let mid = 100_000i64;

    for m in 0..m_rows {
        cur_ts += rng.range_i64(1, 25);
        let is_snap = m == 0 || m == 185 || m == 310;
        ts_vec.push(cur_ts);
        snap_vec.push(is_snap);

        if is_snap {
            for (&k, &v) in &ref_bids {
                prev_bids.insert(k, v);
            }
            for (&k, &v) in &ref_asks {
                prev_asks.insert(k, v);
            }
            ref_bids.clear();
            ref_asks.clear();

            let nb = 15usize;
            let na = 15usize;
            bid_cnts.push(nb as i64);
            ask_cnts.push(na as i64);
            for d in 0..nb {
                // Include a >300 tick deep tail level to exercise air-pocket fallback
                let p = if d == nb - 1 {
                    mid - 400
                } else {
                    mid - 1 - (d as i64) * 2
                };
                let q = rng.range_i64(10, 500);
                px_vec.push(p);
                qty_vec.push(q);
                ref_bids.insert(p, q);
            }
            for d in 0..na {
                let p = if d == na - 1 {
                    mid + 400
                } else {
                    mid + 1 + (d as i64) * 2
                };
                let q = rng.range_i64(10, 500);
                px_vec.push(p);
                qty_vec.push(q);
                ref_asks.insert(p, q);
            }
        } else {
            let nb = rng.range_i64(0, 5) as usize;
            let na = rng.range_i64(0, 5) as usize;
            bid_cnts.push(nb as i64);
            ask_cnts.push(na as i64);

            // Generate descending bid updates
            let mut b_levels = Vec::new();
            for _ in 0..nb {
                b_levels.push(mid - rng.range_i64(1, 45));
            }
            b_levels.sort_by(|a, b| b.cmp(a));
            b_levels.dedup();
            bid_cnts[m] = b_levels.len() as i64;

            for p in b_levels {
                let cur = *ref_bids.get(&p).unwrap_or(&0);
                let prv = *prev_bids.get(&p).unwrap_or(&0);
                let roll = rng.next_u64() % 10;
                let nq = if roll < 3 {
                    0 // WIPE (frequently wipes the best level)
                } else if roll == 3 && prv > 0 {
                    prv // UNDO
                } else if roll == 4 && cur > 0 {
                    cur // SAME
                } else {
                    (cur + rng.range_i64(-30, 80)).max(1)
                };
                if nq != cur {
                    prev_bids.insert(p, cur);
                    if nq == 0 {
                        ref_bids.remove(&p);
                    } else {
                        ref_bids.insert(p, nq);
                    }
                }
                px_vec.push(p);
                qty_vec.push(nq);
            }

            // Generate ascending ask updates
            let mut a_levels = Vec::new();
            for _ in 0..na {
                a_levels.push(mid + rng.range_i64(1, 45));
            }
            a_levels.sort();
            a_levels.dedup();
            ask_cnts[m] = a_levels.len() as i64;

            for p in a_levels {
                let cur = *ref_asks.get(&p).unwrap_or(&0);
                let prv = *prev_asks.get(&p).unwrap_or(&0);
                let roll = rng.next_u64() % 10;
                let nq = if roll < 3 {
                    0
                } else if roll == 3 && prv > 0 {
                    prv
                } else if roll == 4 && cur > 0 {
                    cur
                } else {
                    (cur + rng.range_i64(-30, 80)).max(1)
                };
                if nq != cur {
                    prev_asks.insert(p, cur);
                    if nq == 0 {
                        ref_asks.remove(&p);
                    } else {
                        ref_asks.insert(p, nq);
                    }
                }
                px_vec.push(p);
                qty_vec.push(nq);
            }
        }

        // Record ground-truth Top-10 from BTreeMap
        let mut b_iter = ref_bids.iter().rev();
        for _ in 0..10 {
            if let Some((&p, &q)) = b_iter.next() {
                exp_top10_bp.push(p as f64 / 100.0);
                exp_top10_bq.push(q as f64);
            } else {
                exp_top10_bp.push(f64::NAN);
                exp_top10_bq.push(0.0);
            }
        }
        let mut a_iter = ref_asks.iter();
        for _ in 0..10 {
            if let Some((&p, &q)) = a_iter.next() {
                exp_top10_ap.push(p as f64 / 100.0);
                exp_top10_aq.push(q as f64);
            } else {
                exp_top10_ap.push(f64::NAN);
                exp_top10_aq.push(0.0);
            }
        }
    }

    let book_schema = Schema::book(2, 0).unwrap().with_block_size(50);
    let batch = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(ts_vec.clone())),
            ("is_snapshot", Column::Bool(snap_vec.clone())),
        ],
        vec![
            ("bids", -1, bid_cnts.clone()),
            ("asks", 1, ask_cnts.clone()),
        ],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: px_vec.clone(),
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: qty_vec.clone(),
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();

    let path = std::env::temp_dir().join("aura_test_book.aura");
    let mut w = Writer::create(&path, &book_schema).unwrap();
    w.set_metadata("venue", b"CME").unwrap();
    w.write_batch(&batch).unwrap();
    w.finish().unwrap();

    let f = File::open(&path).unwrap();
    assert!(f.num_blocks() >= 8);
    assert_eq!(f.metadata().get("venue").unwrap(), b"CME");

    // 1. Full 2-axis roundtrip across 8 threads
    let got = f.query().threads(4).finish().unwrap();
    assert_eq!(got.parent_rows(), m_rows);
    assert_eq!(got.child_rows(), px_vec.len());
    assert_eq!(got.column("ts").unwrap().as_i64().unwrap(), &ts_vec[..]);
    assert_eq!(
        got.column("is_snapshot").unwrap().as_bool().unwrap(),
        &snap_vec[..]
    );
    assert_eq!(got.column("price").unwrap().as_i64().unwrap(), &px_vec[..]);
    assert_eq!(got.column("qty").unwrap().as_i64().unwrap(), &qty_vec[..]);
    assert_eq!(got.groups()[0].counts(), &bid_cnts[..]);
    assert_eq!(got.groups()[1].counts(), &ask_cnts[..]);

    // 2. Full Top-10 materialized book across 4 threads (blocks are decoded independently in parallel)
    let d10 = f.query().threads(4).depth(10).unwrap();
    assert_eq!(d10.rows, m_rows);
    for i in 0..(m_rows * 10) {
        if exp_top10_bp[i].is_nan() {
            assert!(
                d10.bid_px[i].is_nan(),
                "idx {i}: expected NaN bid_px, got {}",
                d10.bid_px[i]
            );
        } else {
            assert!(
                (d10.bid_px[i] - exp_top10_bp[i]).abs() < 1e-9,
                "idx {i} bid_px mismatch"
            );
        }
        assert!(
            (d10.bid_qty[i] - exp_top10_bq[i]).abs() < 1e-9,
            "idx {i} bid_qty mismatch"
        );

        if exp_top10_ap[i].is_nan() {
            assert!(
                d10.ask_px[i].is_nan(),
                "idx {i}: expected NaN ask_px, got {}",
                d10.ask_px[i]
            );
        } else {
            assert!(
                (d10.ask_px[i] - exp_top10_ap[i]).abs() < 1e-9,
                "idx {i} ask_px mismatch"
            );
        }
        assert!(
            (d10.ask_qty[i] - exp_top10_aq[i]).abs() < 1e-9,
            "idx {i} ask_qty mismatch"
        );
    }

    // 3. Mid-day random seek into block 4..7 without reading blocks 0..3
    let t_start = ts_vec[220];
    let t_end = ts_vec[360];
    let mid_d10 = read(&path)
        .range(t_start..=t_end)
        .threads(2)
        .depth(10)
        .unwrap();
    assert_eq!(mid_d10.rows, 360 - 220 + 1);
    for m in 220..=360 {
        let local_m = m - 220;
        assert_eq!(mid_d10.ts[local_m], ts_vec[m]);
        for k in 0..10 {
            let exp_bp = exp_top10_bp[m * 10 + k];
            let got_bp = mid_d10.bid_px[local_m * 10 + k];
            if exp_bp.is_nan() {
                assert!(got_bp.is_nan());
            } else {
                assert!((got_bp - exp_bp).abs() < 1e-9);
            }
            assert!((mid_d10.bid_qty[local_m * 10 + k] - exp_top10_bq[m * 10 + k]).abs() < 1e-9);
        }
    }

    // 4. Scanner test
    let mut sc = scan(&path).unwrap();
    let mut sc_p = 0usize;
    let mut sc_c = 0usize;
    while let Some(blk) = sc.next_block().unwrap() {
        sc_p += blk.parent_rows();
        sc_c += blk.child_rows();
    }
    assert_eq!(sc_p, m_rows);
    assert_eq!(sc_c, px_vec.len());

    let _ = std::fs::remove_file(&path);
}

#[test]
fn test_corrupt_and_crc_tamper_rejection() {
    // Also regression-test high decimal exponents (10^10..10^18) and n=3000 unique values
    let n_dec = 3_000usize;
    let mut big_dec = Vec::with_capacity(n_dec);
    for i in 0..n_dec {
        let exp = (i % 19) as u32;
        let base = ((i as i64 % 7) + 1) * if i % 2 == 0 { 1 } else { -1 };
        big_dec.push(base.wrapping_mul(10i64.wrapping_pow(exp)));
    }
    let dec_batch = Batch::new(vec![
        ("ts", Column::Int64((0..n_dec as i64).collect())),
        ("big_qty", Column::Int64(big_dec.clone())),
    ])
    .unwrap();
    let dec_bytes = write_to_vec(&dec_batch).unwrap();
    let dec_got = File::from_bytes(dec_bytes)
        .unwrap()
        .query()
        .finish()
        .unwrap();
    assert_eq!(
        dec_got.column("big_qty").unwrap().as_i64().unwrap(),
        &big_dec[..]
    );

    let batch = Batch::new(vec![
        ("ts", Column::Int64((0..300).map(|x| x * 10).collect())),
        ("val", Column::Int64((0..300).map(|x| x * x).collect())),
    ])
    .unwrap();
    let orig = write_to_vec(&batch).unwrap();

    // 1. Corrupt magic
    let mut bad_magic = orig.clone();
    bad_magic[0] ^= 0xFF;
    assert!(File::from_bytes(bad_magic).is_err());

    // 2. Corrupt header byte (CRC mismatch)
    let mut bad_hdr = orig.clone();
    bad_hdr[16 + 512 + 2] ^= 0x01; // after the notes area, which no other checksum covers
    assert!(File::from_bytes(bad_hdr).is_err());

    // 3. Corrupt trailer magic
    let mut bad_tr = orig.clone();
    let len = bad_tr.len();
    bad_tr[len - 1] ^= 0x55;
    assert!(File::from_bytes(bad_tr).is_err());

    // 4. Corrupt mid-file compressed block payload (caught by per-block CRC32)
    let f_ok = File::from_bytes(orig.clone()).unwrap();
    let bi0 = f_ok.block_info(0).unwrap();
    let mut bad_blk = orig.clone();
    bad_blk[bi0.offset as usize + (bi0.len as usize / 2)] ^= 0x80;
    let f_bad_blk = File::from_bytes(bad_blk).unwrap();
    assert!(f_bad_blk.query().finish().is_err());
}

#[test]
fn test_adversarial_random_schema_fuzz() {
    let mut rng = Rng(0x2026_1126_a04a_f022);

    for iter in 0..40 {
        let nrows = rng.range_i64(0, 900) as usize;
        let ncols = rng.range_i64(1, 8) as usize;
        let blk_sz = [19u32, 64, 128, 512, 65536][(iter % 5) as usize];
        let profile = match iter % 3 {
            0 => Profile::Fast,
            1 => Profile::Default,
            _ => Profile::Small,
        };

        let mut cols = Vec::new();
        for c in 0..ncols {
            let name = format!("c_{c}");
            let kind = rng.next_u64() % 5;
            match kind {
                0 => {
                    let mut v = Vec::with_capacity(nrows);
                    let mut cur = rng.range_i64(-10_000, 10_000);
                    for _ in 0..nrows {
                        cur = cur.wrapping_add(rng.range_i64(-50, 50));
                        v.push(cur);
                    }
                    cols.push((name, Column::Int64(v)));
                }
                1 => {
                    let scale = rng.range_i64(1, 6) as u8;
                    let v: Vec<i64> = (0..nrows)
                        .map(|_| rng.range_i64(-1_000_000, 1_000_000))
                        .collect();
                    cols.push((name, Column::Fixed64 { values: v, scale }));
                }
                2 => {
                    let v: Vec<f64> = (0..nrows)
                        .map(|r| {
                            if r % 37 == 0 {
                                f64::NAN
                            } else {
                                (rng.range_i64(-500_000, 500_000) as f64) * std::f64::consts::PI
                            }
                        })
                        .collect();
                    cols.push((
                        name,
                        Column::Float64 {
                            values: v,
                            scale: 255,
                        },
                    ));
                }
                3 => {
                    let v: Vec<bool> = (0..nrows).map(|_| (rng.next_u64() & 3) == 0).collect();
                    cols.push((name, Column::Bool(v)));
                }
                _ => {
                    let mut v = Vec::with_capacity(nrows);
                    let prefix = rng.next_u64();
                    for _ in 0..nrows {
                        let mut b = [0u8; 16];
                        b[..8].copy_from_slice(&prefix.to_le_bytes());
                        b[8..].copy_from_slice(&rng.next_u64().to_le_bytes());
                        v.push(b);
                    }
                    cols.push((name, Column::Bytes16(v)));
                }
            }
        }

        let batch = Batch::new(cols.clone()).unwrap();
        let schema = batch
            .infer_schema()
            .unwrap()
            .with_block_size(blk_sz)
            .with_profile(profile);
        let mut w = Writer::create_memory(&schema).unwrap();
        w.write_batch(&batch).unwrap();
        let bytes = w.finish_into_vec().unwrap();

        let f = File::from_bytes(bytes).unwrap();
        assert_eq!(f.parent_rows(), nrows);
        let got = f.query().threads(2).finish().unwrap();

        for (c, (name, orig_col)) in cols.iter().enumerate() {
            let got_col = got.columns()[c].data();
            assert_eq!(got.columns()[c].name(), name);
            match (orig_col, got_col) {
                (Column::Float64 { values: a, .. }, Column::Float64 { values: b, .. }) => {
                    assert_eq!(a.len(), b.len());
                    for i in 0..a.len() {
                        if a[i].is_nan() {
                            assert!(b[i].is_nan());
                        } else {
                            assert_eq!(a[i].to_bits(), b[i].to_bits());
                        }
                    }
                }
                _ => assert_eq!(orig_col, got_col, "iter {iter} col {name} mismatch"),
            }
        }
    }
}
