//! A file writer replaces its target only on a successful finish (finding 14 of the Rust report).

use std::path::{Path, PathBuf};

use aura::{ffi, Batch, Col, Column, File, Schema, Writer};

fn tmp_dir(tag: &str) -> PathBuf {
    let d = std::env::temp_dir().join(format!("aura-atomic-{tag}-{}", std::process::id()));
    let _ = std::fs::remove_dir_all(&d);
    std::fs::create_dir_all(&d).unwrap();
    d
}

fn dir_entries(d: &Path) -> Vec<String> {
    let mut v: Vec<String> = std::fs::read_dir(d)
        .unwrap()
        .map(|e| e.unwrap().file_name().to_string_lossy().into_owned())
        .collect();
    v.sort();
    v
}

fn batch(n: i64) -> Batch {
    Batch::new(vec![
        ("ts", Column::Int64((0..n).collect())),
        ("v", Column::Int64((0..n).map(|i| i * 3).collect())),
    ])
    .unwrap()
}

fn schema() -> Schema {
    Schema::new([Col::timestamp("ts"), Col::int("v")]).unwrap()
}

#[test]
fn dropped_or_failed_writer_leaves_the_existing_file_alone() {
    let d = tmp_dir("drop");
    let path = d.join("data.aura");
    aura::write(&path, &batch(100)).unwrap();
    let good = std::fs::read(&path).unwrap();

    // dropped after a batch, without finish
    {
        let mut w = Writer::create(&path, &schema()).unwrap();
        w.write_batch(&batch(5000)).unwrap();
        assert_eq!(
            dir_entries(&d).len(),
            2,
            "temporary file next to the target"
        );
    }
    assert_eq!(std::fs::read(&path).unwrap(), good);
    assert_eq!(dir_entries(&d), ["data.aura"]);

    // a rejected batch, then dropped
    {
        let mut w = Writer::create(&path, &schema()).unwrap();
        let bad = Batch::new(vec![("ts", Column::Int64(vec![1]))]).unwrap();
        assert!(w.write_batch(&bad).is_err());
    }
    assert_eq!(std::fs::read(&path).unwrap(), good);
    assert_eq!(dir_entries(&d), ["data.aura"]);

    // a schema the core refuses (FLIP predictor on an integer column) fails when the writer is created
    let bad_schema = Schema::new([
        Col::timestamp("ts"),
        Col {
            pred_op: ffi::AURA_OP_FLIP,
            ctx_mode: ffi::AURA_CTX_NONE,
            ..Col::int("v")
        },
    ])
    .unwrap();
    assert!(Writer::create(&path, &bad_schema).is_err());
    assert_eq!(std::fs::read(&path).unwrap(), good);
    assert_eq!(dir_entries(&d), ["data.aura"]);

    // finish_into_vec on a file writer is an error and cleans up
    let w = Writer::create(&path, &schema()).unwrap();
    assert!(w.finish_into_vec().is_err());
    assert_eq!(dir_entries(&d), ["data.aura"]);
    assert_eq!(File::open(&path).unwrap().parent_rows(), 100);
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn successful_finish_replaces_the_file() {
    let d = tmp_dir("ok");
    let path = d.join("data.aura");
    aura::write(&path, &batch(100)).unwrap();
    let mut w = Writer::create(&path, &schema()).unwrap();
    w.write_batch(&batch(7)).unwrap();
    // until finish the old file is still the one readers see
    assert_eq!(File::open(&path).unwrap().parent_rows(), 100);
    w.finish().unwrap();
    assert_eq!(File::open(&path).unwrap().parent_rows(), 7);
    assert_eq!(dir_entries(&d), ["data.aura"]);

    // a relative path in the current directory works too
    let rel = Path::new("aura-atomic-relative-test.aura");
    let cwd = std::env::current_dir().unwrap();
    std::env::set_current_dir(&d).unwrap();
    let r = aura::write(rel, &batch(3));
    std::env::set_current_dir(cwd).unwrap();
    r.unwrap();
    assert_eq!(File::open(d.join(rel)).unwrap().parent_rows(), 3);

    // a directory as the target is an error
    let e = Writer::create(&d, &schema()).err().unwrap();
    assert!(e.to_string().contains("is a directory"), "{e}");
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn typed_writer_writes_a_hidden_temporary_file_and_the_core_cleans_it_up() {
    let d = tmp_dir("typed");
    let path = d.join("data.aura");
    aura::write(&path, &batch(100)).unwrap();
    let good = std::fs::read(&path).unwrap();
    {
        let mut w = Writer::open(&path, &aura::WriteOptions::new()).unwrap();
        w.write_batch(&batch(5000)).unwrap();
        let names = dir_entries(&d);
        assert_eq!(names.len(), 2, "{names:?}");
        assert!(
            names[0].starts_with(".data.aura.aura-tmp-") && names[0].len() == 20 + 16,
            "{names:?}"
        );
    }
    assert_eq!(std::fs::read(&path).unwrap(), good);
    assert_eq!(dir_entries(&d), ["data.aura"]);

    let mut w = Writer::open(&path, &aura::WriteOptions::new()).unwrap();
    w.write_batch(&batch(9)).unwrap();
    w.finish().unwrap();
    assert_eq!(File::open(&path).unwrap().parent_rows(), 9);
    assert_eq!(dir_entries(&d), ["data.aura"]);

    // a folder that does not exist: the core's text names it
    let e = aura::write(d.join("no").join("x.aura"), &batch(3))
        .err()
        .unwrap();
    assert!(e.to_string().contains("does not exist"), "{e}");
    assert_eq!(e.kind(), aura::ErrorKind::Io);
    let _ = std::fs::remove_dir_all(&d);
}

#[test]
fn unfinished_writer_with_text_columns_recovers_via_dict_journal() {
    let d = tmp_dir("text-journal");
    let path = d.join("events.aura");
    let opts = aura::WriteOptions::new().block_size(1024).no_discover();

    let make_chunk = |k: i64| -> Batch {
        let n = 3_000i64;
        let ts: Vec<i64> = (0..n).map(|i| k * n + i).collect();
        let sym: Vec<String> = (0..n).map(|i| format!("SYM_{}_{}", k, i % 5)).collect();
        Batch::new(vec![
            ("ts", Column::Int64(ts)),
            ("sym", Column::strings(sym.iter().map(String::as_str))),
        ])
        .unwrap()
    };

    // Snapshot the flushed temporary file and its sibling .dict journal mid-stream, then drop the writer
    let snap_tmp = d.join("saved.tmp");
    let snap_dict = d.join("saved.tmp.dict");
    {
        let mut w = Writer::open(&path, &opts).unwrap();
        for k in 0..4 {
            w.write_batch(&make_chunk(k)).unwrap();
        }
        let names = dir_entries(&d);
        assert_eq!(names.len(), 2, "expected <tmp> and <tmp>.dict: {names:?}");
        assert_eq!(names[1], format!("{}.dict", names[0]));
        std::fs::copy(d.join(&names[0]), &snap_tmp).unwrap();
        std::fs::copy(d.join(&names[1]), &snap_dict).unwrap();
    }
    // Dropping the unfinished writer cleaned up both <tmp> and <tmp>.dict
    assert_eq!(dir_entries(&d), ["saved.tmp", "saved.tmp.dict"]);

    // Repair recovers the flushed blocks and their text values bit-exactly
    let repaired = d.join("repaired.aura");
    let rep = aura::repair(&snap_tmp, &repaired).unwrap();
    assert!(rep.scanned != 0 && rep.blocks_kept > 0 && rep.rows_kept > 0);
    let got = File::open(&repaired).unwrap().query().finish().unwrap();
    assert_eq!(got.parent_rows(), rep.rows_kept as usize);
    let ts_col = got.column("ts").unwrap().as_i64().unwrap();
    let sym_col = got.column("sym").unwrap();
    for (r, &ts_v) in ts_col.iter().enumerate() {
        let idx = r as i64;
        assert_eq!(ts_v, idx);
        let want = format!("SYM_{}_{}", idx / 3_000, (idx % 3_000) % 5);
        assert_eq!(sym_col.str_at(r).unwrap(), want);
    }

    // A normal finish removes both temporary files and leaves only the target
    let clean = d.join("clean.aura");
    let mut w = Writer::open(&clean, &opts).unwrap();
    w.write_batch(&make_chunk(0)).unwrap();
    w.finish().unwrap();
    let leftovers: Vec<_> = dir_entries(&d)
        .into_iter()
        .filter(|n| n.contains(".aura-tmp-"))
        .collect();
    assert!(leftovers.is_empty(), "leftover tmp files: {leftovers:?}");
    let _ = std::fs::remove_dir_all(&d);
}
