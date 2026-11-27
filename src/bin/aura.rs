use std::env;
use std::fs;
use std::time::Instant;

fn op_name(op: u8) -> &'static str {
    match op {
        0 => "raw",
        1 => "step",
        2 => "grid",
        3 => "signed_step",
        4 => "flip",
        5 => "diff",
        6 => "diff_prev",
        7 => "clamp_hi",
        8 => "clamp_lo",
        9 => "product",
        10 => "ladder",
        11 => "state",
        _ => "auto",
    }
}

fn kind_name(k: u8) -> &'static str {
    match k {
        0 => "int64",
        1 => "float64",
        2 => "bool",
        3 => "bytes16",
        4 => "str",
        _ => "unknown",
    }
}

fn ctx_name(c: u8) -> &'static str {
    match c {
        0 => "none",
        1 => "zero2",
        2 => "dt6",
        3 => "dt_flip4",
        4 => "sign3",
        5 => "depth8",
        6 => "price_path5",
        _ => "auto",
    }
}

fn usage() {
    eprintln!("Usage:");
    eprintln!("  aura info <file.aura>               Show schema, predictors, blocks, and compression stats");
    eprintln!("  aura verify <file.aura>             Verify all CRCs and full block decoding");
    eprintln!("  aura bench <file.aura> [threads]    Benchmark full materialize and L2-hot scan throughput");
}

fn main() {
    let args: Vec<String> = env::args().collect();
    if args.len() < 3 {
        usage();
        std::process::exit(2);
    }

    let cmd = args[1].as_str();
    let path = &args[2];

    match cmd {
        "info" => {
            let meta = fs::metadata(path).expect("stat failed");
            let file = aura::File::open(path).expect("failed to open .aura file");
            let schema = file.schema();
            let raw = schema.raw();
            let pr = file.parent_rows();
            let cr = file.child_rows();
            println!("File:        {path}");
            println!(
                "Size:        {} bytes ({:.3} MB)",
                meta.len(),
                meta.len() as f64 / 1e6
            );
            println!(
                "Rows:        {} parent{}{}",
                pr,
                if cr > 0 {
                    format!(", {cr} child")
                } else {
                    String::new()
                },
                if pr > 0 {
                    format!(" ({:.3} B/parent row)", meta.len() as f64 / pr as f64)
                } else {
                    String::new()
                }
            );
            println!(
                "Blocks:      {} (target {})",
                file.num_blocks(),
                raw.block_target
            );
            println!("\nSlots ({}):", schema.num_slots());
            println!(
                "  {:>2}  {:<18} {:<6} {:<8} {:>5}  {:<12} {:<12} {:<10}",
                "#", "name", "axis", "kind", "scale", "predictor", "refs", "context"
            );
            for i in 0..schema.num_slots() {
                let sl = &raw.slots[i];
                let refs = match (sl.ref_a, sl.ref_b) {
                    (0xFF, 0xFF) => "-".to_string(),
                    (a, 0xFF) => format!("{a}"),
                    (a, b) => format!("{a},{b}"),
                };
                println!(
                    "  {:>2}  {:<18} {:<6} {:<8} {:>5}  {:<12} {:<12} {:<10}",
                    i,
                    schema.slot_name(i),
                    if sl.axis == 0 { "parent" } else { "child" },
                    kind_name(sl.phys_kind),
                    sl.scale,
                    op_name(sl.pred_op),
                    refs,
                    ctx_name(sl.ctx_mode),
                );
            }
        }
        "verify" => {
            let t0 = Instant::now();
            let batch = aura::read(path)
                .verify_crc(true)
                .finish()
                .expect("verification failed");
            println!(
                "OK: verified {} parent rows, {} child rows in {:.2} ms",
                batch.parent_rows(),
                batch.child_rows(),
                t0.elapsed().as_secs_f64() * 1e3
            );
        }
        "bench" => {
            let threads: usize = args.get(3).and_then(|s| s.parse().ok()).unwrap_or(1);
            let f = aura::File::open(path).expect("failed to open .aura file");
            let pr = f.parent_rows().max(1);
            let reps = if pr > 10_000_000 { 5 } else { 20 };

            /* Warmup */
            let _ = f
                .query()
                .threads(threads)
                .verify_crc(false)
                .finish()
                .unwrap();
            let mut best_mat = f64::MAX;
            for _ in 0..reps {
                let t0 = Instant::now();
                let b = f
                    .query()
                    .threads(threads)
                    .verify_crc(false)
                    .finish()
                    .unwrap();
                std::hint::black_box(b.parent_rows());
                best_mat = best_mat.min(t0.elapsed().as_secs_f64());
            }

            let mut best_scan = f64::MAX;
            for _ in 0..reps {
                let t0 = Instant::now();
                let mut sc = aura::scan(path).unwrap();
                let mut rows = 0usize;
                while let Some(blk) = sc.next_block().unwrap() {
                    rows += blk.parent_rows();
                }
                std::hint::black_box(rows);
                best_scan = best_scan.min(t0.elapsed().as_secs_f64());
            }

            println!(
                "Materialize ({threads}T): {:.2} ns/row ({:.1}M rows/s)",
                best_mat * 1e9 / pr as f64,
                (pr as f64 / 1e6) / best_mat
            );
            println!(
                "L2 Scan     (1T): {:.2} ns/row ({:.1}M rows/s)",
                best_scan * 1e9 / pr as f64,
                (pr as f64 / 1e6) / best_scan
            );
        }
        _ => {
            usage();
            std::process::exit(2);
        }
    }
}
