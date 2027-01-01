//! `aura port` and `aura revert` of Parquet files with list columns: child rows, a book's two sides, and what is refused.
#![cfg(feature = "parquet")]

use std::path::PathBuf;
use std::process::Command;
use std::sync::Arc;

use arrow_array::builder::{
    BooleanBuilder, Float64Builder, Int64Builder, LargeListBuilder, LargeStringBuilder,
    ListBuilder, StringBuilder, StringDictionaryBuilder,
};
use arrow_array::types::Int32Type;
use arrow_array::{
    Array, ArrayRef, BooleanArray, FixedSizeListArray, Int32Array, Int64Array, ListArray,
    NullArray, RecordBatch, StructArray, TimestampMicrosecondArray,
};
use arrow_buffer::{NullBuffer, OffsetBuffer};
use arrow_schema::{DataType, Field, Fields, Schema};
use aura::{
    port_bytes, revert_bytes, Book, File, LevelColumn, PortOptions, RevertOptions, WriteOptions,
};
use parquet::arrow::arrow_reader::ParquetRecordBatchReaderBuilder;
use parquet::arrow::ArrowWriter;
use parquet::file::properties::WriterProperties;

fn parquet_of(batch: &RecordBatch, group_rows: usize) -> Vec<u8> {
    let props = WriterProperties::builder().set_max_row_group_size(group_rows);
    let mut w = ArrowWriter::try_new(Vec::new(), batch.schema(), Some(props.build())).unwrap();
    w.write(batch).unwrap();
    w.into_inner().unwrap()
}

fn rows_of(parquet: &[u8]) -> RecordBatch {
    let r = ParquetRecordBatchReaderBuilder::try_new(bytes::Bytes::copy_from_slice(parquet));
    let r = r.unwrap().with_batch_size(1 << 20);
    let schema = r.schema().clone();
    let batches: Vec<_> = r.build().unwrap().map(Result::unwrap).collect();
    concat(&schema, &batches)
}

/// The batches as one
fn concat(schema: &Arc<Schema>, batches: &[RecordBatch]) -> RecordBatch {
    if batches.is_empty() {
        return RecordBatch::new_empty(schema.clone());
    }
    let columns = (0..schema.fields().len()).map(|c| {
        let data: Vec<_> = batches.iter().map(|b| b.column(c).to_data()).collect();
        let rows = data.iter().map(|d| d.len()).sum();
        let mut out =
            arrow_data::transform::MutableArrayData::new(data.iter().collect(), false, rows);
        for (k, d) in data.iter().enumerate() {
            out.extend(k, 0, d.len());
        }
        arrow_array::make_array(out.freeze())
    });
    RecordBatch::try_new(schema.clone(), columns.collect()).unwrap()
}

fn to_parquet(threads: usize) -> RevertOptions {
    RevertOptions {
        target_format: Some("parquet".into()),
        threads,
        ..Default::default()
    }
}

fn level(name: &str, bids: &str, asks: &str) -> LevelColumn {
    LevelColumn {
        name: name.into(),
        bids: bids.into(),
        asks: asks.into(),
    }
}

/// Port and revert: the file comes back as it was, the same whatever the threads. Gives the `.aura` file.
fn trip(batch: &RecordBatch, group_rows: usize, opts: &PortOptions) -> File {
    let src = parquet_of(batch, group_rows);
    assert_eq!(&rows_of(&src), batch, "the test's own Parquet file");
    let mut first = None;
    for threads in [1, 3] {
        let opts = PortOptions {
            threads,
            ..opts.clone()
        };
        let (aura, rep) = port_bytes(&src, Some("t.parquet"), &opts).unwrap();
        assert!(rep.verified);
        let (back, rrep) = revert_bytes(&aura, &to_parquet(threads)).unwrap();
        assert!(rrep.verified);
        assert_eq!(rrep.sha256, rep.payload_sha256);
        let back = rows_of(&back);
        assert_eq!(back.schema(), batch.schema());
        assert_eq!(&back, batch);
        assert!(first.get_or_insert_with(|| aura.clone()) == &aura);
        let dir = std::env::temp_dir();
        let (process, thread) = (std::process::id(), std::thread::current().id());
        let path = |kind| dir.join(format!("aura_lists_{process}_{thread:?}.{kind}"));
        let (file, source) = (path("aura"), path("parquet"));
        std::fs::write(&file, &aura).unwrap();
        std::fs::write(&source, &src).unwrap();
        let found = aura::check_file(&file, Some(&source), threads).unwrap();
        assert!(found.same_file == Some(true) && found.rows == batch.num_rows() as u64);
        std::fs::remove_file(&file).unwrap();
        std::fs::remove_file(&source).unwrap();
    }
    File::from_bytes(first.unwrap()).unwrap()
}

/// Row `r`: a null list, an empty one, or up to 6 items of which some are null
fn shape(r: usize) -> Option<usize> {
    match r % 11 {
        3 => None,
        n => Some((n * 5 + r / 1000) % 7),
    }
}

/// Lists of every shape and of several types, more rows than a block holds
fn every_shape(rows: usize) -> RecordBatch {
    let mut ints = ListBuilder::new(Int64Builder::new());
    let mut text = LargeListBuilder::new(LargeStringBuilder::new());
    let mut flags = ListBuilder::new(BooleanBuilder::new());
    let mut names = ListBuilder::new(StringDictionaryBuilder::<Int32Type>::new());
    let mut full = ListBuilder::new(Float64Builder::new()).with_field(Arc::new(
        Field::new("px", DataType::Float64, false)
            .with_metadata([("unit".to_string(), "é".to_string())].into()),
    ));
    for r in 0..rows {
        if let Some(n) = shape(r) {
            for i in 0..n {
                let v = (r * 31 + i) as i64;
                ints.values().append_option((v % 5 != 0).then_some(v - 40));
                text.values()
                    .append_option((v % 3 != 0).then(|| "ab".repeat(i)));
            }
        }
        ints.append(shape(r).is_some());
        text.append(shape(r).is_some());
        for i in 0..r % 3 {
            flags
                .values()
                .append_option((i + r % 5 != 1).then_some(r % 2 == 0));
            names.values().append_value(["bid", "ask", ""][(r + i) % 3]);
            full.values().append_value(r as f64 * 0.01 + i as f64);
        }
        flags.append(true);
        names.append(true);
        full.append(true);
    }
    // structs: null ones, and nulls in their fields
    let lens: Vec<usize> = (0..rows).map(|r| shape(r + 5).unwrap_or(0)).collect();
    let items: usize = lens.iter().sum();
    let fields = Fields::from(vec![
        Field::new("a", DataType::Int32, true),
        Field::new(
            "t",
            DataType::Timestamp(arrow_schema::TimeUnit::Microsecond, Some("UTC".into())),
            true,
        ),
    ]);
    let valid = NullBuffer::from_iter((0..items).map(|i| i % 9 != 4));
    let a: Int32Array = (0..items)
        .map(|i| (valid.is_valid(i) && i % 4 != 1).then_some(i as i32))
        .collect();
    let t: TimestampMicrosecondArray = (0..items)
        .map(|i| {
            valid
                .is_valid(i)
                .then_some(1_700_000_000_000_000 + i as i64)
        })
        .collect();
    let columns: Vec<ArrayRef> = vec![Arc::new(a), Arc::new(t.with_timezone("UTC"))];
    let structs = StructArray::new(fields.clone(), columns, Some(valid));
    let structs = ListArray::new(
        Arc::new(Field::new("item", DataType::Struct(fields), true)),
        OffsetBuffer::from_lengths(lens),
        Arc::new(structs),
        Some(NullBuffer::from_iter(
            (0..rows).map(|r| shape(r + 5).is_some()),
        )),
    );
    // items of no type: all null
    let lens = (0..rows).map(|r| r % 3);
    let nothing = NullArray::new(lens.clone().sum());
    let nothing = ListArray::new(
        Arc::new(Field::new("item", DataType::Null, true)),
        OffsetBuffer::from_lengths(lens),
        Arc::new(nothing),
        None,
    );
    let id: Int64Array = (0..rows as i64)
        .map(|r| (r % 7 != 0).then_some(r))
        .collect();
    let columns: Vec<(&str, ArrayRef, bool)> = vec![
        ("ints", Arc::new(ints.finish()), true),
        ("id", Arc::new(id), true),
        ("text", Arc::new(text.finish()), true),
        ("flags", Arc::new(flags.finish()), false),
        ("structs", Arc::new(structs), true),
        ("names", Arc::new(names.finish()), false),
        ("full", Arc::new(full.finish()), true),
        ("nothing", Arc::new(nothing), true),
        (
            "ints.length",
            Arc::new((0..rows as i64).collect::<Int64Array>()),
            true,
        ),
    ];
    let schema: Vec<Field> = columns
        .iter()
        .map(|(n, a, null)| {
            Field::new(*n, a.data_type().clone(), *null)
                .with_metadata([("of".to_string(), n.to_string())].into())
        })
        .collect();
    let schema = Schema::new(schema).with_metadata([("k".to_string(), "v".to_string())].into());
    let columns = columns.into_iter().map(|c| c.1).collect();
    RecordBatch::try_new(Arc::new(schema), columns).unwrap()
}

#[test]
fn lists_of_every_shape_come_back() {
    for rows in [0, 1, 12, 150_000] {
        let batch = every_shape(rows);
        let file = trip(&batch, 40_000, &PortOptions::default());
        assert_eq!(file.parent_rows(), rows);
        assert!(!file.schema().is_order_book());
        if rows > 100_000 {
            assert!(file.num_blocks() > 2);
        }
        let schema = file.schema();
        assert_eq!(schema.group_names(), ["items"]);
        // lists without nulls need no column but their items; names stay unique
        assert_eq!(schema.column_index("full.length"), None);
        assert_eq!(schema.column_index("structs.valid").is_some(), rows > 1);
        assert_eq!(schema.column_index("ints.length_2").is_some(), rows > 1);
    }
}

/// Two sides in lists: the bids' and the asks' prices and sizes, sizes 0 where a level goes
struct Sides {
    batch: RecordBatch,
    /// The best bid and ask after every row.
    best: Vec<(f64, f64)>,
}

fn sides(rows: i64) -> Sides {
    let (mut bid_px, mut ask_px) = (
        ListBuilder::new(Float64Builder::new()),
        ListBuilder::new(Float64Builder::new()),
    );
    let (mut bid_sz, mut ask_sz) = (
        ListBuilder::new(Int64Builder::new()),
        ListBuilder::new(Int64Builder::new()),
    );
    let (mut bid_n, mut ask_n) = (
        ListBuilder::new(Int64Builder::new()),
        ListBuilder::new(Int64Builder::new()),
    );
    let mut best = Vec::new();
    for r in 0..rows {
        // a level under (over) a level: the outer one always rests, the inner one comes and goes
        let mid = 10_000 + r / 500;
        let inner = r % 2 == 0;
        let on = |x: bool| i64::from(x) * 5;
        for (px, sz, dir) in [
            (&mut bid_px, &mut bid_sz, -1),
            (&mut ask_px, &mut ask_sz, 1),
        ] {
            for (off, size) in [(1, on(inner)), (3, 7)] {
                px.values().append_value((mid + dir * off) as f64 / 100.0);
                sz.values().append_value(size);
            }
            px.append(true);
            sz.append(true);
        }
        // the third list is there on some rows only
        for n in [&mut bid_n, &mut ask_n] {
            if r % 3 == 0 {
                n.values().append_slice(&[r % 4, 1]);
            }
            n.append(true);
        }
        let off = if inner { 1 } else { 3 };
        best.push(((mid - off) as f64 / 100.0, (mid + off) as f64 / 100.0));
    }
    let batch = RecordBatch::try_from_iter([
        (
            "ts",
            Arc::new(
                (0..rows)
                    .map(|r| 1_700_000_000_000 + r)
                    .collect::<Int64Array>(),
            ) as ArrayRef,
        ),
        (
            "snap",
            Arc::new((0..rows).map(|_| Some(true)).collect::<BooleanArray>()) as ArrayRef,
        ),
        ("bid_px", Arc::new(bid_px.finish()) as ArrayRef),
        ("bid_sz", Arc::new(bid_sz.finish()) as ArrayRef),
        ("ask_px", Arc::new(ask_px.finish()) as ArrayRef),
        ("ask_sz", Arc::new(ask_sz.finish()) as ArrayRef),
        ("bid_n", Arc::new(bid_n.finish()) as ArrayRef),
        ("ask_n", Arc::new(ask_n.finish()) as ArrayRef),
    ])
    .unwrap();
    Sides { batch, best }
}

fn levels() -> Vec<LevelColumn> {
    vec![
        level("price", "bid_px", "ask_px"),
        level("size", "bid_sz", "ask_sz"),
        level("orders", "bid_n", "ask_n"),
    ]
}

#[test]
fn two_sides_are_an_order_book() {
    let Sides { batch, best } = sides(100_000);
    let book = Book::new().price("price").qty("size").snapshot("snap");
    let opts = PortOptions {
        write: WriteOptions::new().time_column("ts").book(book),
        levels: levels(),
        ..Default::default()
    };
    let file = trip(&batch, 30_000, &opts);
    assert!(file.schema().is_order_book());
    assert!(file.num_blocks() > 1);
    let top = file.query().depth(1).unwrap();
    let got: Vec<(f64, f64)> = top.bid_px.into_iter().zip(top.ask_px).collect();
    assert!(got == best);
    let orders = file.query().finish().unwrap();
    let orders = orders.get("orders").unwrap();
    // bids then asks, null where the lists were empty
    assert_eq!(orders.data().as_i64().unwrap()[..4], [0, 1, 0, 1]);
    assert!((0..12).all(|i| orders.is_null(i) == (i >= 4)));

    // without the roles the same sides are plain columns
    let opts = PortOptions {
        levels: levels(),
        ..Default::default()
    };
    let file = trip(&batch, 30_000, &opts);
    assert!(!file.schema().is_order_book());
    assert_eq!(file.schema().group_names(), ["bids", "asks"]);
    assert_eq!(file.schema().group_direction(0), Some(0)); // nothing checked their order
    assert_eq!(file.schema().time_column(), Some("ts"));
    let (text, ok) = file.notes();
    assert!(
        ok && text.contains("rows: 100000, with 400000 child rows"),
        "{text}"
    );
}

/// Lists named like a book's price and size are no book unless the caller says so, negative sizes and all
#[test]
fn names_make_no_book() {
    for rows in [1000, 90_000i64] {
        let mut size = ListBuilder::new(Int64Builder::new());
        let mut price = ListBuilder::new(Int64Builder::new());
        for r in 0..rows {
            for i in 0..2 {
                let last = r == rows - 1;
                size.values().append_value(if last { -1 } else { r % 9 });
                price.values().append_value(100 + (r + i) % 13);
            }
            size.append(true);
            price.append(true);
        }
        let batch = RecordBatch::try_from_iter([
            ("price", Arc::new(price.finish()) as ArrayRef),
            ("size", Arc::new(size.finish()) as ArrayRef),
        ])
        .unwrap();
        let file = trip(&batch, 1 << 20, &PortOptions::default());
        assert!(!file.schema().is_order_book());
        assert!(!file.plan().unwrap().contains("ladder"));
    }
}

/// The fields of a list of structs pair up one by one
#[test]
fn lists_of_structs_as_sides() {
    let side = |sign: i64| {
        let fields = Fields::from(vec![
            Field::new("px", DataType::Int64, false),
            Field::new("sz", DataType::Int64, false),
        ]);
        let px: Int64Array = (0..300).map(|i| 1000 + sign * (1 + i % 3)).collect();
        let sz: Int64Array = (0..300).map(|i| 1 + i % 5).collect();
        let s = StructArray::new(fields.clone(), vec![Arc::new(px), Arc::new(sz)], None);
        let item = Field::new("item", DataType::Struct(fields), false);
        let lens = OffsetBuffer::from_lengths([3; 100]);
        Arc::new(ListArray::new(Arc::new(item), lens, Arc::new(s), None)) as ArrayRef
    };
    let ts = Arc::new((0..100).collect::<Int64Array>()) as ArrayRef;
    let batch = RecordBatch::try_from_iter([("ts", ts), ("b", side(-1)), ("a", side(1))]).unwrap();
    let opts = PortOptions {
        write: WriteOptions::new().book(Book::new().price("px").qty("sz").no_snapshot()),
        levels: vec![level("px", "b.px", "a.px"), level("sz", "b.sz", "a.sz")],
        ..Default::default()
    };
    let file = trip(&batch, 1 << 20, &opts);
    let top = file.query().depth(1).unwrap();
    assert_eq!((top.bid_px[99], top.ask_px[99]), (999.0, 1001.0));
}

/// Trades of a message in a list of structs: the side follows the price's moves. After the first half no message has
/// any, for more than a block: the writer crashed on the side there, and the reader could not read what it wrote
#[test]
fn blocks_without_items() {
    let (rows, busy) = (110_000, 40_000);
    let mut random = 1u64;
    let mut next = || {
        random = random
            .wrapping_mul(6_364_136_223_846_793_005)
            .wrapping_add(1_442_695_040_888_963_407);
        random >> 62
    };
    let (mut at, mut side) = (10_000i64, "sell");
    let (mut price, mut sides) = (Vec::new(), Vec::new());
    for _ in 0..2 * busy {
        match next() {
            0 => (at, side) = (at - 1, "sell"),
            1 => (at, side) = (at + 1, "buy"),
            _ => {}
        }
        price.push(at);
        sides.push(side);
    }
    let fields = Fields::from(vec![
        Field::new("price", DataType::Int64, true),
        Field::new("side", DataType::Utf8, true),
    ]);
    let columns: Vec<ArrayRef> = vec![
        Arc::new(Int64Array::from(price)),
        Arc::new(arrow_array::StringArray::from(sides)),
    ];
    let trades = StructArray::new(fields, columns, None);
    let item = Arc::new(Field::new("item", trades.data_type().clone(), true));
    let lens = OffsetBuffer::from_lengths((0..rows).map(|r| if r < busy { 2 } else { 0 }));
    let trades = ListArray::new(item, lens, Arc::new(trades), None);
    let batch = RecordBatch::try_from_iter([("trades", Arc::new(trades) as ArrayRef)]).unwrap();
    for block in [1000, 65_536] {
        let opts = PortOptions {
            write: WriteOptions::new().block_size(block),
            ..Default::default()
        };
        let file = trip(&batch, 1 << 20, &opts);
        assert!(file.plan().unwrap().contains("pred=follow"));
        let last = file.block_info(file.num_blocks() - 1).unwrap();
        assert_eq!(last.child_rows, 0);
        for threads in [1, 3] {
            for name in ["trades.price", "trades.side"] {
                let alone = file.query().columns(&[name]).threads(threads).finish();
                assert_eq!(alone.unwrap().child_rows(), 2 * busy, "{name}");
            }
        }
    }
}

#[test]
fn what_cannot_be_kept_is_refused() {
    let error = |batch: &RecordBatch, opts: &PortOptions| {
        let e = port_bytes(&parquet_of(batch, 1000), Some("t.parquet"), opts).unwrap_err();
        e.to_string()
    };
    let default = PortOptions::default();
    let one = |a: ArrayRef| RecordBatch::try_from_iter([("deep", a)]).unwrap();

    let mut nested = ListBuilder::new(ListBuilder::new(Int64Builder::new()));
    nested.values().values().append_value(1);
    nested.values().append(true);
    nested.append(true);
    let item = Arc::new(Field::new("item", DataType::Int64, true));
    let fixed = FixedSizeListArray::new(item, 2, Arc::new(Int64Array::from(vec![1, 2])), None);
    let field = Arc::new(Field::new("x", DataType::Int64, true));
    let of_struct = StructArray::from(vec![(
        field,
        Arc::new(Int64Array::from(vec![1])) as ArrayRef,
    )]);
    let mut map =
        arrow_array::builder::MapBuilder::new(None, StringBuilder::new(), Int64Builder::new());
    map.keys().append_value("k");
    map.values().append_value(1);
    map.append(true).unwrap();
    let refused: [ArrayRef; 4] = [
        Arc::new(nested.finish()),
        Arc::new(fixed),
        Arc::new(of_struct),
        Arc::new(map.finish()),
    ];
    for a in refused {
        let e = error(&one(a), &default);
        assert!(e.contains("column 'deep'") && e.contains("support"), "{e}");
    }

    let batch = sides(10).batch;
    let with = |levels: Vec<LevelColumn>, book: Option<Book>| {
        let write = WriteOptions::new();
        let write = match book {
            Some(b) => write.book(b),
            None => write,
        };
        PortOptions {
            write,
            levels,
            ..Default::default()
        }
    };
    let roles = || Some(Book::new().price("price").qty("size").no_snapshot());
    for (opts, says) in [
        (with(vec![], roles()), "needs its two sides"),
        (
            with(levels()[..2].to_vec(), None),
            "list 'bid_n' has no side",
        ),
        (
            with(vec![level("p", "bid_px", "nope")], None),
            "no list 'nope'",
        ),
        (with(vec![level("p", "bid_px", "ask_sz")], None), "one type"),
        (with(vec![level("ts", "bid_px", "ask_px")], None), "taken"),
        (
            with(
                vec![
                    level("p", "bid_px", "ask_px"),
                    level("q", "bid_px", "ask_sz"),
                ],
                None,
            ),
            "already has a side",
        ),
        // the lists of 'orders' are shorter than the others on some rows
        (
            with(
                levels(),
                Some(Book::new().price("price").qty("orders").no_snapshot()),
            ),
            "nulls",
        ),
        (
            with(
                levels(),
                Some(Book::new().price("cost").qty("size").no_snapshot()),
            ),
            "'cost'",
        ),
    ] {
        let e = error(&batch, &opts);
        assert!(e.contains(says), "{says}: {e}");
    }
    let flat = batch.project(&[0]).unwrap();
    let e = error(&flat, &with(levels(), None));
    assert!(e.contains("no list columns"), "{e}");
    let e = port_bytes(b"a,b\n1,2\n", Some("t.csv"), &with(levels(), None)).unwrap_err();
    assert!(e.to_string().contains("Parquet"), "{e}");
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

#[test]
fn the_command_line_takes_the_sides() {
    let dir = Dir::new("lists_cli");
    let (src, out, back) = (
        dir.path("t.parquet"),
        dir.path("t.aura"),
        dir.path("b.parquet"),
    );
    let batch = sides(1000).batch;
    std::fs::write(&src, parquet_of(&batch, 1000)).unwrap();
    let sides = [
        "port",
        &src,
        &out,
        "--level",
        "price=bid_px,ask_px",
        "--level",
        "size=bid_sz,ask_sz",
        "--level",
        "orders=bid_n,ask_n",
    ];
    let book = ["--price", "price", "--qty", "size", "--snapshot", "snap"];
    let (ok, said) = aura(&[&sides[..], &book].concat());
    assert!(ok && said.contains("verified=true"), "{said}");
    let (ok, said) = aura(&["revert", &out, &back, "--to", "parquet"]);
    assert!(ok && said.contains("verified=true"), "{said}");
    assert_eq!(rows_of(&std::fs::read(&back).unwrap()), batch);
    let both = [&sides[3..], &book, &["--no-snapshot"]].concat();
    for (args, says) in [
        (&both[..], "not both"),
        (&["--price", "price"], "--level NAME=BIDS,ASKS"),
        (&["--level", "price=bid_px"], "--level takes NAME=BIDS,ASKS"),
        (
            &["--level", "=bid_px,ask_px"],
            "--level takes NAME=BIDS,ASKS",
        ),
    ] {
        let (ok, said) = aura(&[&["port", &src, &out][..], args].concat());
        assert!(!ok && said.contains(says), "{said}");
    }

    // a price that the scale of the first rows does not hold comes when blocks are on the disk: nothing stays behind
    let mut px = ListBuilder::new(Float64Builder::new());
    for r in 0..200_000 {
        let odd = r == 199_999;
        px.values()
            .append_value(if odd { 0.123 } else { 1.0 + (r % 7) as f64 });
        px.append(true);
    }
    let px = Arc::new(px.finish()) as ArrayRef;
    let ts = Arc::new((0..200_000).collect::<Int64Array>()) as ArrayRef;
    let columns =
        ["ts", "b", "a", "bq", "aq"].map(|n| (n, if n == "ts" { ts.clone() } else { px.clone() }));
    let late = RecordBatch::try_from_iter(columns).unwrap();
    std::fs::write(&src, parquet_of(&late, 1 << 20)).unwrap();
    let names = || {
        let names = std::fs::read_dir(&dir.0).unwrap();
        let mut names: Vec<_> = names.map(|e| e.unwrap().file_name()).collect();
        names.sort();
        names
    };
    let before = names();
    let (ok, said) = aura(&[
        "port",
        &src,
        &out,
        "--level",
        "p=b,a",
        "--level",
        "q=bq,aq",
        "--price",
        "p",
        "--qty",
        "q",
        "--no-snapshot",
    ]);
    assert!(!ok && said.contains("0.123"), "{said}");
    assert_eq!(names(), before, "a failed port left a file");
}

/// 640 MB of list items in a small file, with room for 400 MB of private memory in the process
#[cfg(target_os = "linux")]
#[test]
fn lists_port_and_revert_in_bounded_memory() {
    let dir = Dir::new("lists_bounded");
    let (src, out, back) = (
        dir.path("a.parquet"),
        dir.path("a.aura"),
        dir.path("b.parquet"),
    );
    let rows = 1 << 20;
    let list = |at: i64| {
        let items: Int64Array = (0..5 * rows as i64).map(|i| at + (i >> 12)).collect();
        let item = Arc::new(Field::new("item", DataType::Int64, true));
        let lens = OffsetBuffer::from_lengths(vec![5; rows]);
        Arc::new(ListArray::new(item, lens, Arc::new(items), None)) as ArrayRef
    };
    let batch = |at: i64| {
        let a = list(at);
        RecordBatch::try_from_iter(["a", "b", "c", "d"].map(|n| (n, a.clone()))).unwrap()
    };
    let file = std::fs::File::create(&src).unwrap();
    let mut w = ArrowWriter::try_new(file, batch(0).schema(), None).unwrap();
    for at in 0..4 {
        w.write(&batch(at)).unwrap();
    }
    w.close().unwrap();
    for args in [
        format!("port '{src}' '{out}'"),
        format!("revert '{out}' '{back}' --to parquet"),
    ] {
        let bin = env!("CARGO_BIN_EXE_aura");
        let o = Command::new("sh")
            .arg("-c")
            .arg(format!(
                "ulimit -d 400000 && exec '{bin}' {args} --threads 2"
            ))
            .output()
            .unwrap();
        let said = String::from_utf8_lossy(&o.stderr);
        assert!(o.status.success(), "{args}: {said}");
    }
}
