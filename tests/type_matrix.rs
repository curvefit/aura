//! Cross-binding byte identity: the rows of `cross_binding_table` in `python/tests/test_typed.py`, built here
//! with the same formulas, written with the typed writer, must give the files whose SHA-256 the Python test
//! also checks (`tests/type_matrix.json`).

use aura::{Batch, Column, File, FilterValue, WriteOptions, RAW_FLOAT_SCALE};

const N: i64 = 300;

fn columns() -> Vec<(&'static str, Column, Option<Vec<u8>>)> {
    let i: Vec<i64> = (0..N).collect();
    let blob: Vec<Vec<u8>> = i.iter().map(|&x| vec![(x % 256) as u8, 1, 2]).collect();
    vec![
        (
            "ts",
            Column::Int64(i.iter().map(|x| 1_700_000_000_000 + x * 250).collect()),
            None,
        ),
        (
            "i64",
            Column::Int64(i.iter().map(|x| (x * 7919) % 1000 - 500).collect()),
            None,
        ),
        (
            "px",
            Column::Float64 {
                values: i.iter().map(|x| ((x * 37) % 1000) as f64 / 100.0).collect(),
                scale: RAW_FLOAT_SCALE,
            },
            None,
        ),
        (
            "raw",
            Column::Float64 {
                values: i.iter().map(|&x| x as f64 * 0.1).collect(),
                scale: RAW_FLOAT_SCALE,
            },
            None,
        ),
        (
            "flag",
            Column::Bool(i.iter().map(|x| x % 3 == 0).collect()),
            None,
        ),
        (
            "sym",
            Column::strings(i.iter().map(|x| format!("s{}", x % 7))),
            None,
        ),
        (
            "blob",
            Column::Binary {
                ids: (0..N as i32).collect(),
                dict: blob,
            },
            None,
        ),
        (
            "id",
            Column::Bytes16(
                i.iter()
                    .map(|&x| std::array::from_fn(|k| ((x + k as i64) % 256) as u8))
                    .collect(),
            ),
            None,
        ),
        (
            "dec",
            Column::Fixed64 {
                values: i.iter().map(|x| x * 3).collect(),
                scale: 2,
            },
            None,
        ),
        (
            "opt",
            Column::Int64(i.iter().map(|x| x * 2).collect()),
            Some(i.iter().map(|x| u8::from(x % 5 == 0)).collect()),
        ),
        // text stored as numbers, each with a value that is not of its form in the first block and a later one
        (
            "itext",
            Column::strings(i.iter().map(|&x| {
                if x == 10 || x == 200 {
                    "n/a".to_string()
                } else {
                    (x * 7919 - 1_000_000).to_string()
                }
            })),
            None,
        ),
        (
            "utext",
            Column::strings(i.iter().map(|&x| {
                if x == 10 || x == 200 {
                    "?".to_string()
                } else {
                    format!(
                        "{:08x}-{:04x}-4{:03x}-a{:03x}-{:012x}",
                        x * 40503,
                        x % 65536,
                        x % 4096,
                        x * 7 % 4096,
                        x * 2654435761
                    )
                }
            })),
            None,
        ),
        (
            "ttext",
            Column::strings(i.iter().map(|&x| {
                if x == 10 || x == 200 {
                    "09:61".to_string()
                } else {
                    format!("09:{:02}:{:02}.{:03}", x / 60 % 60, x % 60, x * 7 % 1000)
                }
            })),
            None,
        ),
    ]
}

/// `relations_table` of python/tests/test_typed.py: a price walk, a flag that follows its moves (wrong on every
/// 97th row), a bar's open as the previous close, a volume and its notional
fn relations() -> Vec<(&'static str, Column, Option<Vec<u8>>)> {
    let n: i64 = 4000;
    let mut p = Vec::with_capacity(n as usize);
    let mut acc = 10_000i64;
    for i in 0..n {
        acc += (i * 2_654_435_761) % 7 - 3;
        p.push(acc);
    }
    let mut side = vec![false; n as usize];
    for k in 1..n as usize {
        side[k] = if p[k] > p[k - 1] {
            true
        } else if p[k] < p[k - 1] {
            false
        } else {
            side[k - 1]
        };
        if k % 97 == 0 {
            side[k] = !side[k];
        }
    }
    let close: Vec<f64> = p.iter().map(|&x| x as f64 / 100.0).collect();
    let mut open = vec![close[0]];
    open.extend_from_slice(&close[..close.len() - 1]);
    let vol: Vec<f64> = (0..n)
        .map(|i| ((i * 40503) % 5000 + 1) as f64 / 1000.0)
        .collect();
    let notional: Vec<f64> = vol.iter().zip(&close).map(|(v, c)| v * c).collect();
    let raw = |values: Vec<f64>| Column::Float64 {
        values,
        scale: RAW_FLOAT_SCALE,
    };
    vec![
        (
            "ts",
            Column::Int64((0..n).map(|i| 1_700_000_000_000 + i * 60_000).collect()),
            None,
        ),
        ("side", Column::Bool(side), None),
        ("open", raw(open), None),
        ("close", raw(close), None),
        ("vol", raw(vol), None),
        ("notional", raw(notional), None),
    ]
}

fn batch(cols: Vec<(&'static str, Column, Option<Vec<u8>>)>) -> Batch {
    let mut nulls = Vec::new();
    let mut plain = Vec::new();
    for (name, c, n) in cols {
        if let Some(n) = n {
            nulls.push((name, n));
        }
        plain.push((name, c));
    }
    let mut b = Batch::new(plain).unwrap();
    for (name, n) in nulls {
        b = b.with_nulls(name, n).unwrap();
    }
    b
}

#[test]
fn rust_writes_the_bytes_python_writes() {
    let text = std::fs::read_to_string(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/type_matrix.json"
    ))
    .unwrap();
    let want = |name: &str| -> String {
        let key = format!("\"{name}\": \"");
        let at = text.find(&key).unwrap_or_else(|| panic!("{name} missing")) + key.len();
        text[at..at + 64].to_string()
    };
    let all = aura::write_to_vec(&batch(columns())).unwrap();
    assert_eq!(sha256_hex(&all), want("all"), "the whole table");
    for col in columns() {
        let name = col.0;
        let bytes = aura::write_to_vec_with(&batch(vec![col]), &WriteOptions::new().block_size(64))
            .unwrap();
        assert_eq!(sha256_hex(&bytes), want(name), "column {name}");
    }
    let rel = aura::write_to_vec(&batch(relations())).unwrap();
    assert_eq!(sha256_hex(&rel), want("relations"), "the related columns");
    // a book through the book input, no role stated (python/tests/test_typed.py::book_table)
    let n = 3000i64;
    let side: Vec<&str> = (0..n)
        .map(|m| if m % 2 == 0 { "bid" } else { "ask" })
        .collect();
    let price: Vec<f64> = (0..n)
        .map(|m| {
            if m % 2 == 0 {
                100.0 - ((m * 7) % 13) as f64 * 0.25
            } else {
                101.0 + ((m * 5) % 11) as f64 * 0.25
            }
        })
        .collect();
    let book = Batch::new(vec![
        (
            "ts",
            Column::Int64((0..n).map(|m| 1_700_000_000_000 + (m / 2) * 250).collect()),
        ),
        ("side", Column::strings(side)),
        ("price", Column::raw_f64(price)),
        ("qty", Column::Int64((0..n).map(|m| (m * 5) % 9).collect())),
    ])
    .unwrap();
    let bytes =
        aura::write_to_vec_with(&book, &WriteOptions::new().book(aura::Book::new())).unwrap();
    assert_eq!(
        sha256_hex(&bytes),
        want("book"),
        "a book through the book input"
    );
    // the book's plan carries the book decision: a plain write call with it gives the same file
    let plan = aura::File::from_bytes(bytes.clone())
        .unwrap()
        .plan()
        .unwrap();
    let again = aura::write_to_vec_with(&book, &WriteOptions::new().plan(&plan)).unwrap();
    assert_eq!(sha256_hex(&again), want("book"), "a book from its plan");
    // a table's plan keeps the table a table, whatever the call says about a book
    let plain = aura::write_to_vec(&book).unwrap();
    let plain_plan = aura::File::from_bytes(plain.clone())
        .unwrap()
        .plan()
        .unwrap();
    let opts = WriteOptions::new()
        .book(aura::Book::new())
        .plan(&plain_plan);
    assert_eq!(aura::write_to_vec_with(&book, &opts).unwrap(), plain);
    // and through the command line tool: the table as CSV, the book file as --plan
    let dir = std::env::temp_dir().join(format!("aura-book-plan-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let p = |name: &str| dir.join(name).to_str().unwrap().to_string();
    std::fs::write(p("book.aura"), &bytes).unwrap();
    std::fs::write(p("book.csv"), csv(&book)).unwrap();
    cli(&[
        "write",
        &p("book.csv"),
        &p("again.aura"),
        "--plan",
        &p("book.aura"),
    ]);
    assert_eq!(
        sha256_hex(&std::fs::read(p("again.aura")).unwrap()),
        want("book"),
        "aura write --plan of a book"
    );
}

/// `lcg` of python/tests/test_plans.py: n numbers 0 .. 2^31 - 1 from one linear congruential generator
fn lcg(n: usize, seed: u64) -> Vec<i64> {
    let mut x = seed;
    (0..n)
        .map(|_| {
            x = x
                .wrapping_mul(6364136223846793005)
                .wrapping_add(1442695040888963407);
            (x >> 33) as i64
        })
        .collect()
}

fn cumsum(start: i64, steps: impl Iterator<Item = i64>) -> Vec<i64> {
    let mut acc = start;
    steps
        .map(|d| {
            acc += d;
            acc
        })
        .collect()
}

/// `trades_table` of python/tests/test_plans.py
fn trades(seed: u64) -> Batch {
    let n = 6000;
    let r = lcg(4 * n, seed);
    let (r0, r1, r2, r3) = (&r[..n], &r[n..2 * n], &r[2 * n..3 * n], &r[3 * n..]);
    let ts = cumsum(
        1_700_000_000_000_000,
        r0.iter().map(|x| if x % 5 == 0 { 0 } else { x % 1000 }),
    );
    let price: Vec<f64> = cumsum(2_000_000, r1.iter().map(|x| x % 5 - 2))
        .iter()
        .map(|&p| p as f64 / 100.0)
        .collect();
    Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("price", Column::raw_f64(price)),
        (
            "qty",
            Column::raw_f64(r2.iter().map(|x| (x % 5000 + 1) as f64 / 1000.0).collect()),
        ),
        (
            "buy",
            Column::Bool(r1.iter().map(|x| x % 5 - 2 > 0).collect()),
        ),
        (
            "id",
            Column::Int64(cumsum(900_000, r3.iter().map(|x| x % 3 + 1))),
        ),
        (
            "venue",
            Column::strings(
                r3.iter()
                    .map(|x| ["XA", "XB", "XC"][((x >> 8) % 3) as usize]),
            ),
        ),
    ])
    .unwrap()
}

/// `quotes_table` of python/tests/test_plans.py
fn quotes() -> Batch {
    let n = 6000;
    let r = lcg(4 * n, 2);
    let (r0, r1, r2, r3) = (&r[..n], &r[n..2 * n], &r[2 * n..3 * n], &r[3 * n..]);
    let bid_t = cumsum(500_000, r0.iter().map(|x| x % 3 - 1));
    let bid: Vec<f64> = bid_t.iter().map(|&b| b as f64 / 1000.0).collect();
    let ask: Vec<f64> = bid_t
        .iter()
        .zip(r1)
        .map(|(b, x)| (b + 1 + x % 3) as f64 / 1000.0)
        .collect();
    let mid: Vec<f64> = bid.iter().zip(&ask).map(|(b, a)| (b + a) / 2.0).collect();
    Batch::new(vec![
        (
            "ts",
            Column::Int64(cumsum(1_700_000_000_000, r2.iter().map(|x| x % 50))),
        ),
        ("bid", Column::raw_f64(bid)),
        ("ask", Column::raw_f64(ask)),
        (
            "bid_size",
            Column::Int64(r3.iter().map(|x| (x % 400) * 25).collect()),
        ),
        (
            "ask_size",
            Column::Int64(r1.iter().map(|x| (x % 400) * 25).collect()),
        ),
        ("mid", Column::raw_f64(mid)),
    ])
    .unwrap()
}

/// The relations python/tests/test_plans.py states for the quotes (`QUOTE_RELATIONS`)
fn quote_relations(o: WriteOptions) -> WriteOptions {
    o.scale("bid", 3)
        .predict("ask", "diff", &["bid"])
        .predict("mid", "float_expr", &["bid", "ask"])
        .plain("bid_size")
}

#[test]
fn rust_writes_the_plans_notes_and_relations_python_writes() {
    let text = std::fs::read_to_string(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/type_matrix.json"
    ))
    .unwrap();
    let want = |name: &str| -> String {
        let key = format!("\"{name}\": \"");
        let at = text.find(&key).unwrap_or_else(|| panic!("{name} missing")) + key.len();
        text[at..at + 64].to_string()
    };
    let write = |b: &Batch, o: WriteOptions| aura::write_to_vec_with(b, &o).unwrap();
    let (q, tr) = (quotes(), trades(1));
    let plain_trades = write(&tr, WriteOptions::new());
    assert_eq!(sha256_hex(&plain_trades), want("trades"), "trades");
    let plain_quotes = write(&q, WriteOptions::new());
    assert_eq!(sha256_hex(&plain_quotes), want("quotes"), "quotes");
    assert_eq!(
        sha256_hex(&write(
            &q,
            WriteOptions::new().description("cross-binding quotes")
        )),
        want("notes"),
        "a description in the notes area"
    );
    // the plan text is the same text in every binding; a saved plan of the same rows gives the automatic file
    let plan = aura::File::from_bytes(plain_trades.clone())
        .unwrap()
        .plan()
        .unwrap();
    assert_eq!(sha256_hex(plan.as_bytes()), want("trades_plan"), "{plan}");
    assert_eq!(write(&tr, WriteOptions::new().plan(&plan)), plain_trades);
    assert_eq!(
        sha256_hex(&write(&trades(77), WriteOptions::new().plan(&plan))),
        want("plan_other_rows"),
        "a saved plan on other rows"
    );
    assert_eq!(
        sha256_hex(&write(&q, quote_relations(WriteOptions::new()))),
        want("stated"),
        "stated relations"
    );
    assert_eq!(
        sha256_hex(&write(&q, WriteOptions::new().no_discover())),
        want("no_discover"),
        "no discovery"
    );
    assert_eq!(
        sha256_hex(&write(
            &q,
            quote_relations(WriteOptions::new().no_discover())
        )),
        want("stated_no_discover"),
        "stated relations without discovery"
    );
    // what the writer found: the report's plan is the file's plan, and a saved plan costs the planner no work
    let rep = aura::suggest(&q, &WriteOptions::new()).unwrap();
    assert!(rep.text.starts_with(&rep.plan) && rep.text.contains("# mid: float_expr(bid,ask)"));
    assert!(rep.work[2] > 0, "{:?}", rep.work);
    let again = aura::suggest(&q, &WriteOptions::new().plan(&rep.plan)).unwrap();
    assert_eq!(again.work, [0, 0, 0]);
    assert_eq!(again.plan, rep.plan);
}

fn cli(args: &[&str]) -> std::process::Output {
    let o = std::process::Command::new(env!("CARGO_BIN_EXE_aura"))
        .args(args)
        .output()
        .unwrap();
    assert!(
        o.status.success(),
        "aura {args:?}: {}",
        String::from_utf8_lossy(&o.stderr)
    );
    o
}

/// A batch as CSV text: numbers in their shortest form that reads back to the same value
fn csv(b: &Batch) -> String {
    let mut out: String = b
        .columns()
        .iter()
        .map(|c| c.name())
        .collect::<Vec<_>>()
        .join(",");
    out.push('\n');
    for r in 0..b.parent_rows() {
        let cells: Vec<String> = b
            .columns()
            .iter()
            .map(|c| match c.data() {
                Column::Int64(v) => v[r].to_string(),
                Column::Float64 { values, .. } => format!("{:?}", values[r]),
                Column::Bool(v) => v[r].to_string(),
                Column::Str { ids, dict } => dict[ids[r] as usize].clone(),
                _ => unreachable!(),
            })
            .collect();
        out.push_str(&cells.join(","));
        out.push('\n');
    }
    out
}

#[test]
fn the_command_line_tool_writes_the_bytes_python_writes() {
    let text = std::fs::read_to_string(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/type_matrix.json"
    ))
    .unwrap();
    let want = |name: &str| -> String {
        let key = format!("\"{name}\": \"");
        let at = text.find(&key).unwrap_or_else(|| panic!("{name} missing")) + key.len();
        text[at..at + 64].to_string()
    };
    let dir = std::env::temp_dir().join(format!("aura-cli-identity-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let p = |name: &str| dir.join(name).to_str().unwrap().to_string();
    let sha = |name: &str| sha256_hex(&std::fs::read(dir.join(name)).unwrap());
    let (q, tr) = (quotes(), trades(1));

    // from CSV and from an .aura file: the same table, the bytes of the automatic write
    std::fs::write(p("trades.csv"), csv(&tr)).unwrap();
    std::fs::write(p("trades77.csv"), csv(&trades(77))).unwrap();
    std::fs::write(p("quotes.csv"), csv(&q)).unwrap();
    cli(&["write", &p("trades.csv"), &p("trades.aura")]);
    assert_eq!(sha("trades.aura"), want("trades"), "CSV in");
    cli(&["write", &p("trades.aura"), &p("trades2.aura")]);
    assert_eq!(sha("trades2.aura"), want("trades"), ".aura in");
    // a CSV file without a header line, booleans written True / False: the same table, the same bytes
    let body = csv(&tr)
        .lines()
        .skip(1)
        .map(|l| l.replace("true", "True").replace("false", "FALSE") + "\n")
        .collect::<String>();
    std::fs::write(p("trades_nohead.csv"), body).unwrap();
    let names: Vec<&str> = tr.columns().iter().map(|c| c.name()).collect();
    cli(&[
        "write",
        &p("trades_nohead.csv"),
        &p("trades3.aura"),
        "--names",
        &names.join(","),
    ]);
    assert_eq!(sha("trades3.aura"), want("trades"), "CSV without a header");
    cli(&["write", &p("quotes.csv"), &p("quotes.aura")]);
    assert_eq!(sha("quotes.aura"), want("quotes"));

    // a saved plan as an .aura file and as the text of `plan export`, on other rows
    let plan = cli(&["plan", "export", &p("trades.aura")]).stdout;
    assert_eq!(sha256_hex(&plan), want("trades_plan"));
    std::fs::write(p("trades.plan"), &plan).unwrap();
    for (k, plan_file) in ["trades.aura", "trades.plan"].iter().enumerate() {
        let out = format!("planned{k}.aura");
        cli(&[
            "write",
            &p("trades77.csv"),
            &p(&out),
            "--plan",
            &p(plan_file),
        ]);
        assert_eq!(sha(&out), want("plan_other_rows"), "--plan {plan_file}");
    }
    // `suggest` prints the plan, then what it found; its whole output is a plan too
    let found = cli(&["suggest", &p("quotes.csv")]).stdout;
    let found_text = String::from_utf8(found.clone()).unwrap();
    assert!(
        found_text.contains("\n# mid: float_expr(bid,ask)") && found_text.contains("bytes/row"),
        "{found_text}"
    );
    std::fs::write(p("quotes.suggested"), &found).unwrap();
    cli(&[
        "write",
        &p("quotes.csv"),
        &p("quotes_planned.aura"),
        "--plan",
        &p("quotes.suggested"),
    ]);
    assert_eq!(sha("quotes_planned.aura"), want("quotes"));

    // a description, stated relations, no discovery
    cli(&[
        "write",
        &p("quotes.csv"),
        &p("notes.aura"),
        "--description",
        "cross-binding quotes",
    ]);
    assert_eq!(sha("notes.aura"), want("notes"));
    let stated = [
        "--scale",
        "bid=3",
        "--relation",
        "ask=diff(bid)",
        "--relation",
        "mid=float_expr(bid,ask)",
        "--plain",
        "bid_size",
    ];
    let mut args = vec!["write".to_string(), p("quotes.csv"), p("stated.aura")];
    args.extend(stated.iter().map(|x| x.to_string()));
    cli(&args.iter().map(|x| x.as_str()).collect::<Vec<_>>());
    assert_eq!(sha("stated.aura"), want("stated"));
    cli(&["write", &p("quotes.csv"), &p("nd.aura"), "--no-discover"]);
    assert_eq!(sha("nd.aura"), want("no_discover"));
    args[2] = p("stated_nd.aura");
    args.push("--no-discover".to_string());
    cli(&args.iter().map(|x| x.as_str()).collect::<Vec<_>>());
    assert_eq!(sha("stated_nd.aura"), want("stated_no_discover"));

    // notes: shown, edited in place (only the 512 bytes change), reported by info
    let shown = String::from_utf8(cli(&["notes", "show", &p("notes.aura")]).stdout).unwrap();
    assert!(
        shown.len() == 512 && shown.contains("\ndescription: cross-binding quotes\n"),
        "{shown}"
    );
    let before = std::fs::read(p("notes.aura")).unwrap();
    cli(&["notes", "edit", &p("notes.aura"), "--description", "edited"]);
    let after = std::fs::read(p("notes.aura")).unwrap();
    assert_eq!(before.len(), after.len());
    assert!(
        before[..16] == after[..16]
            && before[528..] == after[528..]
            && before[16..528] != after[16..528]
    );
    let info = String::from_utf8(cli(&["info", &p("notes.aura")]).stdout).unwrap();
    assert!(info.contains("Description:  edited"), "{info}");
    cli(&["verify", &p("notes.aura")]);
    cli(&[
        "notes",
        "edit",
        &p("notes.aura"),
        "--description",
        "cross-binding quotes",
    ]);
    assert_eq!(
        sha("notes.aura"),
        want("notes"),
        "the notes are a function of the file and the description"
    );
    // a damaged notes area: info says so, the data reads, `notes show` fails with the reason
    let mut bad = after.clone();
    bad[40] ^= 0x10;
    std::fs::write(p("damaged.aura"), &bad).unwrap();
    let info = String::from_utf8(cli(&["info", &p("damaged.aura")]).stdout).unwrap();
    assert!(info.contains("Notes:        damaged"), "{info}");
    cli(&["verify", &p("damaged.aura")]);
    cli(&["head", &p("damaged.aura")]);
    let o = std::process::Command::new(env!("CARGO_BIN_EXE_aura"))
        .args(["notes", "show", &p("damaged.aura")])
        .output()
        .unwrap();
    assert!(!o.status.success() && String::from_utf8_lossy(&o.stderr).contains("is damaged"));
    // a plan that does not fit: the first mismatch, exit status 1, nothing written
    let o = std::process::Command::new(env!("CARGO_BIN_EXE_aura"))
        .args([
            "write",
            &p("quotes.csv"),
            &p("never.aura"),
            "--plan",
            &p("trades.plan"),
        ])
        .output()
        .unwrap();
    let err = String::from_utf8_lossy(&o.stderr).into_owned();
    assert!(
        !o.status.success() && err.contains("the saved plan does not fit the table"),
        "{err}"
    );
    assert!(!dir.join("never.aura").exists());
}

fn unhex(h: &str) -> Vec<u8> {
    (0..h.len() / 2)
        .map(|k| u8::from_str_radix(&h[2 * k..2 * k + 2], 16).unwrap())
        .collect()
}

/// tests/filter_matrix.txt (written and checked by python/tests/test_typed.py against a brute-force filter):
/// the same file and values through Rust give the same rows, in a read and in a scan
#[test]
fn rust_filters_the_rows_python_filters() {
    let text = std::fs::read_to_string(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/tests/filter_matrix.txt"
    ))
    .unwrap();
    let bytes =
        aura::write_to_vec_with(&batch(columns()), &WriteOptions::new().block_size(64)).unwrap();
    let f = File::from_bytes(bytes.clone()).unwrap();
    let ts_of =
        |v: &[i64]| -> Vec<i64> { v.iter().map(|&x| (x - 1_700_000_000_000) / 250).collect() };
    let mut cases = 0;
    for line in text.lines() {
        let parts: Vec<&str> = line.split('\t').collect();
        let (name, vals, rows) = (parts[0], parts[1], parts[2]);
        let values: Vec<FilterValue> = vals
            .split('|')
            .filter(|v| !v.is_empty())
            .map(|v| {
                let (k, x) = v.split_once(':').unwrap();
                match k {
                    "null" => FilterValue::Null,
                    "bool" => FilterValue::Bool(x == "1"),
                    "int" => FilterValue::Int(x.parse().unwrap()),
                    "float" => FilterValue::Float(x.parse().unwrap()),
                    "dec" => FilterValue::Decimal(x.to_string()),
                    "text" => FilterValue::Text(String::from_utf8(unhex(x)).unwrap()),
                    "bytes" => FilterValue::Bytes(unhex(x)),
                    _ => panic!("{v}"),
                }
            })
            .collect();
        let want: Vec<i64> = rows
            .split(',')
            .filter(|r| !r.is_empty())
            .map(|r| r.parse().unwrap())
            .collect();
        let got = f
            .query()
            .columns(&["ts"])
            .filter(name, values.clone())
            .finish()
            .unwrap();
        let ts = match got.column("ts").unwrap() {
            Column::Int64(v) => v.clone(),
            other => panic!("{other:?}"),
        };
        assert_eq!(ts_of(&ts), want, "{line}");
        let mut sc = File::from_bytes(bytes.clone())
            .unwrap()
            .into_scanner()
            .unwrap()
            .with_columns(&["ts"])
            .unwrap()
            .filter(name, values);
        let mut scanned = Vec::new();
        while let Some(b) = sc.next_block().unwrap() {
            scanned.extend_from_slice(b.i64_slice(0).unwrap());
        }
        assert_eq!(ts_of(&scanned), want, "scan {line}");
        cases += 1;
    }
    assert!(cases >= 20);
    let e = f.query().filter("sym", [3i64]).finish().err().unwrap();
    assert!(e.to_string().contains("where['sym']: expected str"), "{e}");
}

/// SHA-256 (FIPS 180-4), for the test only: the crate has no dependencies.
fn sha256_hex(data: &[u8]) -> String {
    const K: [u32; 64] = [
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4,
        0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe,
        0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f,
        0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
        0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc,
        0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
        0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116,
        0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2,
    ];
    let mut h: [u32; 8] = [
        0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
        0x5be0cd19,
    ];
    let mut msg = data.to_vec();
    msg.push(0x80);
    while msg.len() % 64 != 56 {
        msg.push(0);
    }
    msg.extend_from_slice(&((data.len() as u64) * 8).to_be_bytes());
    for chunk in msg.chunks(64) {
        let mut w = [0u32; 64];
        for t in 0..16 {
            w[t] = u32::from_be_bytes(chunk[4 * t..4 * t + 4].try_into().unwrap());
        }
        for t in 16..64 {
            let s0 = w[t - 15].rotate_right(7) ^ w[t - 15].rotate_right(18) ^ (w[t - 15] >> 3);
            let s1 = w[t - 2].rotate_right(17) ^ w[t - 2].rotate_right(19) ^ (w[t - 2] >> 10);
            w[t] = w[t - 16]
                .wrapping_add(s0)
                .wrapping_add(w[t - 7])
                .wrapping_add(s1);
        }
        let mut v = h;
        for t in 0..64 {
            let s1 = v[4].rotate_right(6) ^ v[4].rotate_right(11) ^ v[4].rotate_right(25);
            let ch = (v[4] & v[5]) ^ (!v[4] & v[6]);
            let t1 = v[7]
                .wrapping_add(s1)
                .wrapping_add(ch)
                .wrapping_add(K[t])
                .wrapping_add(w[t]);
            let s0 = v[0].rotate_right(2) ^ v[0].rotate_right(13) ^ v[0].rotate_right(22);
            let maj = (v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]);
            let t2 = s0.wrapping_add(maj);
            v = [
                t1.wrapping_add(t2),
                v[0],
                v[1],
                v[2],
                v[3].wrapping_add(t1),
                v[4],
                v[5],
                v[6],
            ];
        }
        for k in 0..8 {
            h[k] = h[k].wrapping_add(v[k]);
        }
    }
    h.iter().map(|x| format!("{x:08x}")).collect()
}

#[test]
fn sha256_of_abc() {
    assert_eq!(
        sha256_hex(b"abc"),
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"
    );
}

/// Text stored as numbers reads back as the same strings, the values that are not of the form included, and a
/// time-range read keeps the right rows of them.
#[test]
fn text_forms_read_back_exactly() {
    let text = |c: &Column| -> Vec<String> {
        match c {
            Column::Str { ids, dict } => ids.iter().map(|&k| dict[k as usize].clone()).collect(),
            _ => panic!("not a string column"),
        }
    };
    let all = aura::write_to_vec(&batch(columns())).unwrap();
    let f = aura::File::from_bytes(all).unwrap();
    let got = f.query().finish().unwrap();
    for (name, col, _) in columns() {
        if !name.ends_with("text") {
            continue;
        }
        assert_eq!(text(got.column(name).unwrap()), text(&col), "column {name}");
    }
    let some = f
        .query()
        .range(1_700_000_000_000 + 9 * 250..=1_700_000_000_000 + 201 * 250)
        .finish()
        .unwrap();
    for (name, col, _) in columns() {
        if name.ends_with("text") {
            assert_eq!(
                text(some.column(name).unwrap()),
                text(&col)[9..=201].to_vec(),
                "column {name}"
            );
        }
    }
}
