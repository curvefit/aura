//! Every instruction-set variant of the core writes the same bytes and reads every file alike, through the
//! Rust binding (python/tests/test_isa.py does the same through Python on many more tables).
//!
//! `AURA_ISA` is read once per process, so the test runs this test binary again per variant: the child
//! (`isa_child`, which does nothing unless `AURA_ISA_CHILD` is set) writes the sample files, or reads the
//! files of every variant and writes what it decoded.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;

use aura::{Batch, Col, Column, File, Schema, Writer};

fn variants() -> Vec<String> {
    // SAFETY: aura_isa_list returns a pointer to a static NUL-terminated string.
    let s = unsafe { std::ffi::CStr::from_ptr(aura::ffi::aura_isa_list()) };
    s.to_str().unwrap().split(',').map(str::to_owned).collect()
}

struct Lcg(u64);
impl Lcg {
    fn next(&mut self) -> u64 {
        self.0 = self
            .0
            .wrapping_mul(6364136223846793005)
            .wrapping_add(1442695040888963407);
        self.0 >> 11
    }
    fn below(&mut self, n: u64) -> u64 {
        self.next() % n
    }
}

fn sample(n: usize, block: u32, seed: u64) -> Vec<u8> {
    let mut r = Lcg(seed);
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::int("trade_id").nullable(),
        Col::price("price", 2),
        Col::float("qty", 8),
        Col::float_raw("raw"),
        Col::flag("buyer_maker"),
        Col::string("symbol"),
        Col::uuid("order"),
    ])
    .unwrap()
    .with_block_size(block);
    let mut ts = 1_700_000_000_000_000i64;
    let mut px = 3_000_000i64;
    let mut tid = 10_000_000i64;
    let (mut c_ts, mut c_id, mut c_px, mut c_q, mut c_raw, mut c_f, mut c_s, mut c_u, mut nulls) = (
        vec![],
        vec![],
        vec![],
        vec![],
        vec![],
        vec![],
        vec![],
        vec![],
        vec![],
    );
    for i in 0..n {
        ts += r.below(5000) as i64;
        px += r.below(11) as i64 - 5;
        tid += 1 + (r.below(100) == 0) as i64;
        c_ts.push(ts);
        c_id.push(tid);
        nulls.push((r.below(50) == 0) as u8);
        c_px.push(if r.below(1000) == 0 { px * 1000 } else { px });
        c_q.push(r.below(1 << 40) as f64 / 1e8);
        c_raw.push((i as f64).sin() * 1e3);
        c_f.push(r.below(3) == 0);
        c_s.push(r.below(4) as i32);
        let mut u = [0u8; 16];
        u[..8].copy_from_slice(&(r.next()).to_le_bytes());
        u[8] = (i % 7) as u8;
        c_u.push(u);
    }
    let b = Batch::new(vec![
        ("ts", Column::Int64(c_ts)),
        ("trade_id", Column::Int64(c_id)),
        (
            "price",
            Column::Fixed64 {
                values: c_px,
                scale: 2,
            },
        ),
        ("qty", Column::decimal_f64(c_q, 8)),
        ("raw", Column::raw_f64(c_raw)),
        ("buyer_maker", Column::Bool(c_f)),
        (
            "symbol",
            Column::Str {
                ids: c_s,
                dict: ["BTCUSDT", "ETHUSDT", "", "a much longer name"]
                    .map(String::from)
                    .to_vec(),
            },
        ),
        ("order", Column::Bytes16(c_u)),
    ])
    .unwrap()
    .with_nulls("trade_id", nulls)
    .unwrap();
    let mut w = Writer::create_memory(&schema).unwrap();
    w.write_batch(&b).unwrap();
    w.finish_into_vec().unwrap()
}

/// What a read decoded, floats as bit patterns
fn decoded(raw: &[u8], floats: bool) -> String {
    let f = File::from_bytes(raw.to_vec()).unwrap();
    let b = f.query().floats(floats).threads(2).finish().unwrap();
    let mut out = String::new();
    for c in b.columns() {
        let data = match c.data() {
            Column::Float64 { values, scale } => {
                format!(
                    "f64/{scale} {:?}",
                    values.iter().map(|v| v.to_bits()).collect::<Vec<_>>()
                )
            }
            other => format!("{other:?}"),
        };
        out += &format!("{} {:?} {}\n", c.name(), c.nulls(), data);
    }
    let mut sc = File::from_bytes(raw.to_vec())
        .unwrap()
        .into_scanner()
        .unwrap();
    let ns = sc.schema().num_columns();
    while let Some(blk) = sc.next_block().unwrap() {
        out += &format!("block {} rows {}\n", blk.block_index(), blk.parent_rows());
        for i in 0..ns {
            let bits = blk
                .f64_slice(i)
                .map(|v| v.iter().map(|x| x.to_bits()).collect::<Vec<_>>());
            out += &format!(
                "{i}: {:?} {:?} {:?} {:?} {:?} {:?}\n",
                blk.i64_slice(i),
                bits,
                blk.u8_slice(i),
                blk.bytes16_slice(i),
                blk.str_ids(i),
                blk.nulls(i)
            );
        }
    }
    out
}

fn files() -> Vec<(&'static str, Vec<u8>)> {
    vec![
        ("trades", sample(100_003, 65_536, 1)),
        ("short_blocks", sample(20_011, 4099, 2)),
    ]
}

#[test]
fn isa_child() {
    let Ok(mode) = std::env::var("AURA_ISA_CHILD") else {
        return;
    };
    let arg = PathBuf::from(std::env::var("AURA_ISA_ARG").unwrap());
    if mode == "write" {
        fs::create_dir_all(&arg).unwrap();
        for (name, raw) in files() {
            fs::write(arg.join(format!("{name}.aura")), raw).unwrap();
        }
    } else {
        let mut out = String::new();
        let mut dirs: Vec<_> = fs::read_dir(&arg)
            .unwrap()
            .map(|e| e.unwrap().path())
            .collect();
        dirs.retain(|p| p.is_dir());
        dirs.sort();
        for d in dirs {
            let mut fls: Vec<_> = fs::read_dir(&d)
                .unwrap()
                .map(|e| e.unwrap().path())
                .collect();
            fls.sort();
            for p in fls {
                let raw = fs::read(&p).unwrap();
                let key = p.file_name().unwrap().to_string_lossy().into_owned();
                out += &format!("== {key}\n{}{}", decoded(&raw, true), decoded(&raw, false));
            }
        }
        fs::write(arg.join(format!("read_{mode}.txt")), out).unwrap();
    }
}

fn child(isa: &str, mode: &str, arg: &Path) -> std::process::Output {
    Command::new(std::env::current_exe().unwrap())
        .args(["--exact", "isa_child", "--test-threads=1"])
        .env("AURA_ISA", isa)
        .env("AURA_ISA_CHILD", mode)
        .env("AURA_ISA_ARG", arg)
        .output()
        .unwrap()
}

#[test]
fn every_variant_writes_the_same_bytes_and_reads_every_file_alike() {
    let vs = variants();
    assert_eq!(vs[0], "scalar");
    let root = std::env::temp_dir().join(format!("aura_isa_{}", std::process::id()));
    let wdir = root.join("written");
    for v in &vs {
        let o = child(v, "write", &wdir.join(v));
        assert!(
            o.status.success(),
            "{v}: {}",
            String::from_utf8_lossy(&o.stderr)
        );
    }
    let names = ["trades.aura", "short_blocks.aura"];
    for n in names {
        let want = fs::read(wdir.join("scalar").join(n)).unwrap();
        for v in &vs {
            assert!(
                fs::read(wdir.join(v).join(n)).unwrap() == want,
                "{v} wrote different bytes for {n}"
            );
        }
    }
    let mut reads = Vec::new();
    for v in &vs {
        let o = child(v, v, &wdir);
        assert!(
            o.status.success(),
            "{v}: {}",
            String::from_utf8_lossy(&o.stderr)
        );
        reads.push(fs::read_to_string(wdir.join(format!("read_{v}.txt"))).unwrap());
    }
    // one section per (writer, file): every section equals the scalar writer's, under every reader
    let reference: Vec<&str> = reads[0].split("== ").filter(|s| !s.is_empty()).collect();
    assert_eq!(reference.len(), names.len() * vs.len());
    let first = |s: &str| s.split_once('\n').map(|(_, rest)| rest.to_owned()).unwrap();
    for (vi, r) in reads.iter().enumerate() {
        let secs: Vec<&str> = r.split("== ").filter(|s| !s.is_empty()).collect();
        assert_eq!(secs.len(), reference.len());
        for (k, s) in secs.iter().enumerate() {
            assert!(
                first(s) == first(reference[k % names.len()]),
                "reader {} differs on {}",
                vs[vi],
                &s[..40]
            );
        }
    }
    let _ = fs::remove_dir_all(&root);
}

#[test]
fn an_unknown_variant_fails_to_open() {
    let o = Command::new(std::env::current_exe().unwrap())
        .args(["--exact", "isa_child", "--test-threads=1"])
        .env("AURA_ISA", "bogus")
        .env("AURA_ISA_CHILD", "write")
        .env(
            "AURA_ISA_ARG",
            std::env::temp_dir().join(format!("aura_isa_bad_{}", std::process::id())),
        )
        .output()
        .unwrap();
    assert!(!o.status.success());
    let err = String::from_utf8_lossy(&o.stdout).into_owned() + &String::from_utf8_lossy(&o.stderr);
    assert!(err.contains("AURA_ISA"), "{err}");
}
