//! The `aura` binary: help, version, errors without panics, info, head, verify and bench (findings 12,
//! 13 and 24 of the Rust report).

use std::path::{Path, PathBuf};
use std::process::{Command, Output};

use aura::{Batch, Col, Column, Schema, Writer};

fn aura(args: &[&str]) -> Output {
    Command::new(env!("CARGO_BIN_EXE_aura"))
        .args(args)
        .output()
        .unwrap()
}

fn stdout(o: &Output) -> String {
    String::from_utf8_lossy(&o.stdout).into_owned()
}

fn stderr(o: &Output) -> String {
    String::from_utf8_lossy(&o.stderr).into_owned()
}

fn tmp_dir(tag: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("aura-cli-{tag}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn s(p: &Path) -> &str {
    p.to_str().unwrap()
}

/// Flat file with every kind, a null, a string with a tab, metadata and a time column.
fn flat_file(dir: &Path) -> PathBuf {
    let p = dir.join("flat.aura");
    let schema = Schema::new([
        Col::timestamp("ts"),
        Col::side("side"),
        Col::price("price", 2),
        Col::qty("qty", 3).nullable(),
        Col::string("sym"),
        Col::uuid("id"),
        Col::float_raw("f"),
    ])
    .unwrap();
    let b = Batch::new(vec![
        ("ts", Column::Int64(vec![1000, 1001, 1005])),
        ("side", Column::Bool(vec![true, false, true])),
        (
            "price",
            Column::Fixed64 {
                values: vec![10050, -5, 7],
                scale: 2,
            },
        ),
        (
            "qty",
            Column::Fixed64 {
                values: vec![1500, 0, 2],
                scale: 3,
            },
        ),
        (
            "sym",
            Column::Str {
                ids: vec![0, 1, 0],
                dict: vec!["ES\tZ6".into(), "NQ".into()],
            },
        ),
        ("id", Column::Bytes16(vec![[0xab; 16], [0; 16], [1; 16]])),
        ("f", Column::raw_f64(vec![0.5, f64::NAN, -2.0])),
    ])
    .unwrap()
    .with_nulls("qty", vec![0, 1, 0])
    .unwrap();
    let mut w = Writer::create(&p, &schema).unwrap();
    w.set_metadata("venue", b"CME").unwrap();
    w.set_metadata("source", b"test").unwrap();
    w.write_batch(&b).unwrap();
    w.finish().unwrap();
    p
}

fn book_file(dir: &Path) -> PathBuf {
    let p = dir.join("book.aura");
    let b = Batch::new_grouped(
        vec![
            ("ts", Column::Int64(vec![10, 20, 30])),
            ("is_snapshot", Column::Bool(vec![true, false, false])),
        ],
        vec![("bids", -1, vec![2, 0, 0]), ("asks", 1, vec![1, 0, 1])],
        vec![
            (
                "price",
                Column::Fixed64 {
                    values: vec![9990, 9980, 10010, 10020],
                    scale: 2,
                },
            ),
            (
                "qty",
                Column::Fixed64 {
                    values: vec![5, 7, 3, 4],
                    scale: 0,
                },
            ),
        ],
    )
    .unwrap();
    let mut w = Writer::create(&p, &Schema::book(2, 0).unwrap()).unwrap();
    w.write_batch(&b).unwrap();
    w.finish().unwrap();
    p
}

#[test]
fn help_and_version() {
    for args in [&["--help"][..], &["-h"], &["help"]] {
        let o = aura(args);
        assert!(o.status.success(), "{args:?}");
        assert!(stdout(&o).starts_with("Usage: aura <command>"), "{args:?}");
        assert!(stdout(&o).contains("head <file> [-n N]"));
        assert!(stdout(&o).contains("bench <file> [--threads N]"));
        assert!(!stdout(&o).contains("from-parquet"));
        assert!(
            !stdout(&o).contains("--relation"),
            "the write options are in 'aura write --help'"
        );
        assert!(stderr(&o).is_empty());
    }
    // a command's help: its own options
    let o = aura(&["info", "--help"]);
    assert!(o.status.success() && stdout(&o).starts_with("Usage: aura info <file>"));
    for cmd in ["write", "suggest"] {
        let o = aura(&[cmd, "--help"]);
        assert!(o.status.success() && stdout(&o).starts_with("Usage: aura write <in> <out>"));
        assert!(stdout(&o).contains("--relation") && stdout(&o).contains("--names a,b,c"));
    }
    for v in ["--version", "-V"] {
        let o = aura(&[v]);
        assert!(o.status.success());
        assert_eq!(
            stdout(&o).trim(),
            format!("aura {}", env!("CARGO_PKG_VERSION"))
        );
    }
}

#[test]
fn user_errors_exit_1_with_a_message_and_no_panic() {
    let d = tmp_dir("errors");
    let text = d.join("notes.txt");
    std::fs::write(&text, "not an aura file").unwrap();
    let good = flat_file(&d);
    let missing = d.join("missing.aura");
    let not_found = if cfg!(windows) {
        "cannot find the file"
    } else {
        "No such file or directory"
    };
    let cases: Vec<(Vec<&str>, &str)> = vec![
        (vec![], "missing command"),
        (vec!["frob"], "unknown command 'frob'"),
        (vec!["info"], "'info' needs a file"),
        (vec!["info", s(&missing)], not_found),
        (vec!["verify", s(&missing)], not_found),
        (vec!["info", s(&d)], "is a directory"),
        (vec!["info", s(&text)], "not an Aura file"),
        (
            vec!["info", s(&good), "extra"],
            "unexpected argument 'extra'",
        ),
        (
            vec!["bench", s(&good), "--threads", "abc"],
            "invalid --threads value 'abc'",
        ),
        (
            vec!["bench", s(&good), "--threads", "-3"],
            "invalid --threads value '-3'",
        ),
        (vec!["bench", s(&good), "--threads", "0"], "from 1 to 64"),
        (
            vec!["bench", s(&good), "--threads", "3000000000"],
            "from 1 to 64",
        ),
        (vec!["bench", s(&good), "--threads"], "needs a value"),
        (vec!["bench", s(&good), "4"], "unexpected argument '4'"),
        (vec!["head", s(&good), "-n", "x"], "invalid -n value 'x'"),
        (
            vec!["head", s(&good), "--rows", "3"],
            "unknown option '--rows'",
        ),
    ];
    for (args, want) in cases {
        let o = aura(&args);
        assert_eq!(o.status.code(), Some(1), "{args:?}: {}", stderr(&o));
        let e = stderr(&o);
        assert!(e.starts_with("error: "), "{args:?}: {e}");
        assert!(e.contains(want), "{args:?}: {e}");
        assert!(
            !e.contains("panicked") && !e.contains("RUST_BACKTRACE"),
            "{e}"
        );
    }

    // a damaged block: info still opens it, verify reports the CRC error
    let mut bytes = std::fs::read(&good).unwrap();
    let f = aura::File::from_bytes(bytes.clone()).unwrap();
    let bi = f.block_info(0).unwrap();
    bytes[(bi.offset + bi.len / 2) as usize] ^= 0x40;
    let bad = d.join("bad.aura");
    std::fs::write(&bad, &bytes).unwrap();
    let o = aura(&["verify", s(&bad)]);
    assert_eq!(o.status.code(), Some(1));
    assert!(
        stderr(&o).contains("failed verification: CRC32 checksum mismatch"),
        "{}",
        stderr(&o)
    );
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn info_shows_columns_time_range_size_and_metadata() {
    let d = tmp_dir("info");
    let p = flat_file(&d);
    let o = aura(&["info", s(&p)]);
    assert!(o.status.success(), "{}", stderr(&o));
    let out = stdout(&o);
    eprintln!("{out}");
    let size = std::fs::metadata(&p).unwrap().len();
    assert!(
        out.contains(&format!("Size:         {size} bytes")),
        "{out}"
    );
    assert!(out.contains("bytes/row"));
    assert!(out.contains("Rows:         3\n"));
    assert!(out.contains("Blocks:       1"));
    assert!(out.contains("Time column:  ts, range 1000 .. 1005"));
    assert!(out.contains("Metadata:     source, venue"));
    assert!(out.contains("Columns (7):"));
    assert!(out.contains("Other bytes:  "));
    assert!(out.contains("share"));
    for h in [
        "name",
        "kind",
        "decimals",
        "nullable",
        "predictor",
        "context",
        "axis",
    ] {
        assert!(out.contains(h), "header {h}");
    }
    let qty = out.lines().find(|l| l.contains(" qty ")).unwrap();
    for w in ["int64", "3", "yes", "parent"] {
        assert!(qty.split_whitespace().any(|x| x == w), "{qty}");
    }
    let f = out.lines().find(|l| l.contains(" f ")).unwrap();
    assert!(f.contains("float64") && f.contains("raw"), "{f}");

    let o = aura(&["info", s(&book_file(&d))]);
    let out = stdout(&o);
    assert!(out.contains("Rows:         3 parent, 4 child"), "{out}");
    assert!(
        out.contains("Groups:       bids (descending), asks (ascending)"),
        "{out}"
    );
    assert!(out.contains("ladder") && out.contains("state"), "{out}");
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn head_prints_tab_separated_rows() {
    let d = tmp_dir("head");
    let p = flat_file(&d);
    let o = aura(&["head", s(&p)]);
    assert!(o.status.success(), "{}", stderr(&o));
    let out = stdout(&o);
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(lines[0], "ts\tside\tprice\tqty\tsym\tid\tf");
    assert_eq!(
        lines[1],
        "1000\ttrue\t100.50\t1.500\tES\\tZ6\tabababab-abab-abab-abab-abababababab\t0.5"
    );
    assert_eq!(
        lines[2],
        "1001\tfalse\t-0.05\t\\N\tNQ\t00000000-0000-0000-0000-000000000000\tNaN"
    );
    assert_eq!(
        lines[3],
        "1005\ttrue\t0.07\t0.002\tES\\tZ6\t01010101-0101-0101-0101-010101010101\t-2"
    );
    assert_eq!(lines.len(), 4);

    let o = aura(&["head", s(&p), "-n", "1"]);
    assert_eq!(stdout(&o).lines().count(), 2);
    let o = aura(&["head", "-n", "0", s(&p)]);
    assert_eq!(stdout(&o).lines().count(), 1);

    let o = aura(&["head", s(&book_file(&d))]);
    let out = stdout(&o);
    let lines: Vec<&str> = out.lines().collect();
    assert_eq!(lines[0], "ts\tis_snapshot\tgroup\tprice\tqty");
    assert_eq!(lines[1], "10\ttrue\tbids\t99.90\t5");
    assert_eq!(lines[2], "10\ttrue\tbids\t99.80\t7");
    assert_eq!(lines[3], "10\ttrue\tasks\t100.10\t3");
    assert_eq!(lines[4], "20\tfalse\t\t\t");
    assert_eq!(lines[5], "30\tfalse\tasks\t100.20\t4");
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn verify_and_bench_succeed_on_good_files() {
    let d = tmp_dir("verify");
    let p = book_file(&d);
    let o = aura(&["verify", s(&p)]);
    assert!(o.status.success(), "{}", stderr(&o));
    assert!(stdout(&o).starts_with("OK: 3 parent rows, 4 child rows, 1 blocks verified"));
    let o = aura(&["bench", s(&p), "--threads", "2"]);
    assert!(o.status.success(), "{}", stderr(&o));
    assert!(
        stdout(&o).contains("Full read (2 threads)"),
        "{}",
        stdout(&o)
    );
    let o = aura(&["bench", s(&p)]);
    assert!(stdout(&o).contains("Full read (1 thread)"));
    let _ = std::fs::remove_dir_all(&d);
}

/// `aura write --book`: a plain table written again as a book through the core's book input (docs/SPEC.md 7.9),
/// the same bytes as the library writes; without --book the table stays plain
#[test]
fn write_rewrites_a_table_as_a_book() {
    let d = tmp_dir("write");
    let src = d.join("updates.aura");
    let mut ts = Vec::new();
    let mut px = Vec::new();
    let mut side = Vec::new();
    for m in 0..300i64 {
        for k in 0..2i64 {
            ts.push(10_000 + m);
            side.push(if k == 0 { "bid" } else { "ask" });
            px.push(if k == 0 { 5_000 - m % 4 } else { 5_010 + m % 3 });
        }
    }
    let qty: Vec<i64> = (0..600).map(|i| 1 + i % 7).collect();
    let b = Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("side", Column::strings(side)),
        ("price", Column::Int64(px)),
        ("qty", Column::Int64(qty)),
    ])
    .unwrap();
    aura::write(&src, &b).unwrap();
    let out = d.join("book.aura");
    let o = aura(&[
        "write",
        s(&src),
        s(&out),
        "--book",
        "--ts",
        "ts",
        "--side",
        "side",
    ]);
    assert!(o.status.success(), "{}", stderr(&o));
    let f = aura::File::open(&out).unwrap();
    assert_eq!(f.schema().num_groups(), 2);
    let lib = aura::write_to_vec_with(
        &b,
        &aura::WriteOptions::new()
            .time_column("ts")
            .book(aura::Book::new().side("side")),
    )
    .unwrap();
    assert_eq!(std::fs::read(&out).unwrap(), lib);
    // `aura info` names each role, stated or found
    let o = aura(&["info", s(&out)]);
    let info = stdout(&o);
    for want in [
        "Book role:    time: 'ts' stated",
        "Book role:    side: 'side' stated",
        "Book role:    price: 'price' found",
        "Book role:    quantity: 'qty' found",
        "Book role:    snapshot flag: none found",
    ] {
        assert!(info.contains(want), "{want}\n{info}");
    }
    let plain = d.join("plain.aura");
    let o = aura(&["write", s(&src), s(&plain)]);
    assert!(o.status.success(), "{}", stderr(&o));
    assert_eq!(aura::File::open(&plain).unwrap().schema().num_groups(), 0);
    let o = aura(&["write", s(&out), s(&plain)]);
    assert!(
        !o.status.success() && stderr(&o).contains("plain table"),
        "{}",
        stderr(&o)
    );
    let o = aura(&["write", s(&src)]);
    assert!(!o.status.success() && stderr(&o).contains("input file and an output file"));
}
