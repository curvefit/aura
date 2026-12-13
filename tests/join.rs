//! Files joined block by block (docs/SPEC.md 3.12): `join`, `append` and `aura join`.

use aura::{Batch, Column, File, WriteOptions};

fn day(k: i64, first: &str) -> Batch {
    let n = 20_000i64;
    let ts: Vec<i64> = (0..n).map(|i| k * 1_000_000 + i).collect();
    let px: Vec<i64> = (0..n).map(|i| 10_000 + (i * 7 + k) % 50).collect();
    let mut side: Vec<&str> = (0..n)
        .map(|i| if (i * 13 + k) % 3 == 0 { "buy" } else { "sell" })
        .collect();
    side[0] = first;
    Batch::new(vec![
        ("ts", Column::Int64(ts)),
        ("px", Column::Int64(px)),
        ("side", Column::strings(side)),
    ])
    .unwrap()
}

#[test]
fn joined_files_read_as_the_files_one_after_the_other() {
    let dir = std::env::temp_dir().join(format!("aura-join-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let p: Vec<_> = (0..3).map(|k| dir.join(format!("d{k}.aura"))).collect();
    aura::write_with(&p[0], &day(0, "buy"), &WriteOptions::new().block_size(4096)).unwrap();
    let plan = File::open(&p[0]).unwrap().plan().unwrap();
    for (k, first) in [(1, "sell"), (2, "buy")] {
        let o = WriteOptions::new().block_size(4096).plan(&plan);
        aura::write_with(&p[k], &day(k as i64, first), &o).unwrap();
    }
    let out = dir.join("month.aura");
    aura::join(&out, &p).unwrap();
    let got = File::open(&out).unwrap().query().finish().unwrap();
    let ts = got.column("ts").unwrap().as_i64().unwrap();
    assert_eq!(ts.len(), 60_000);
    assert_eq!(ts[20_000], 1_000_000);
    let joined = aura::join_to_vec(&p).unwrap();
    assert_eq!(joined, std::fs::read(&out).unwrap());
    // append: the file replaced by the joined one
    aura::append(&p[0], &p[1..2]).unwrap();
    let a = File::open(&p[0]).unwrap().query().finish().unwrap();
    assert_eq!(a.column("ts").unwrap().as_i64().unwrap().len(), 40_000);
    // the command line
    let cli = dir.join("cli.aura");
    let st = std::process::Command::new(env!("CARGO_BIN_EXE_aura"))
        .arg("join")
        .arg(&cli)
        .args(&p[1..])
        .status()
        .unwrap();
    assert!(st.success());
    assert_eq!(
        File::open(&cli)
            .unwrap()
            .query()
            .finish()
            .unwrap()
            .column("px")
            .unwrap()
            .as_i64()
            .unwrap()
            .len(),
        40_000
    );
    // files coded differently are refused, with what to do
    let other = dir.join("other.aura");
    aura::write(
        &other,
        &Batch::new(vec![("x", Column::Int64(vec![1, 2]))]).unwrap(),
    )
    .unwrap();
    let e = aura::join_to_vec(&[&p[1], &other]).unwrap_err();
    assert!(e.to_string().contains("coded differently"), "{e}");
    std::fs::remove_dir_all(&dir).unwrap();
}
