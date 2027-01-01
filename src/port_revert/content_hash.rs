//! `ACAN2`, the content hash of a table that one pass over its rows makes (docs/port-revert.md spells its bytes).
//!
//! Every column has SHA-256 states of its own, for its validity bitmap, its lengths and its values, so rows are taken as
//! they come and nothing is read twice. What the states hash does not depend on how the rows were cut into batches or
//! row groups, on where a bitmap starts, or on threads.

use arrow_array::RecordBatch;
use arrow_schema::{DataType, Field, Schema};
use sha2::Digest;

use super::parquet_io::{hash_kv_meta, Feed, Rules, Validity, Values, ValuesOf};
use crate::error::{Error, Result};

/// The running hash of a table whose batches come in wide types (`wide_type`).
pub(super) struct ContentHash {
    columns: Vec<Node>,
    rows: u64,
}

/// The values of a column, of the items of its lists, or of a field of its structs.
struct Node {
    rows: u64,
    valid: u64,
    bits: Validity,
    bitmap: Feed,
    of: NodeOf,
}

/// What the values that are not null are hashed as.
enum NodeOf {
    Null,
    Fixed {
        width: u32,
        values: Feed,
    },
    Text {
        lengths: Feed,
        bytes: Feed,
        total: u64,
    },
    List {
        lengths: Feed,
        items: Box<Node>,
    },
    Struct(Vec<Node>),
}

impl ContentHash {
    /// For a table with the columns of `wide`.
    pub(super) fn new(wide: &Schema) -> Result<Self> {
        let columns = wide.fields().iter().map(|f| Node::new(f.data_type()));
        Ok(Self {
            columns: columns.collect::<Result<_>>()?,
            rows: 0,
        })
    }

    pub(super) fn add(&mut self, batch: &RecordBatch) -> Result<()> {
        if batch.num_columns() != self.columns.len() {
            return Err(Error::custom("a batch with other columns than the table's"));
        }
        for (node, a) in self.columns.iter_mut().zip(batch.columns()) {
            node.add(&Values::of(a)?, &[(0, batch.num_rows())])?;
        }
        self.rows += batch.num_rows() as u64;
        Ok(())
    }

    /// The hash of the rows added as a table with this schema, the caller's.
    pub(super) fn finish(self, schema: &Schema) -> [u8; 32] {
        let mut h = Feed::new();
        h.push(b"ACAN2");
        h.push(&(schema.fields().len() as u32).to_le_bytes());
        h.push(&self.rows.to_le_bytes());
        hash_kv_meta(&mut h, schema.metadata());
        for (field, node) in schema.fields().iter().zip(self.columns) {
            hash_field(&mut h, field);
            node.finish(&mut h);
        }
        h.finish()
    }
}

impl Node {
    fn new(dt: &DataType) -> Result<Self> {
        let fixed = |width| NodeOf::Fixed {
            width,
            values: Feed::new(),
        };
        let of = match dt {
            DataType::Null => NodeOf::Null,
            DataType::Boolean => fixed(1),
            DataType::FixedSizeBinary(w) => fixed(*w as u32),
            DataType::LargeUtf8 | DataType::LargeBinary => NodeOf::Text {
                lengths: Feed::new(),
                bytes: Feed::new(),
                total: 0,
            },
            DataType::LargeList(item) => NodeOf::List {
                lengths: Feed::new(),
                items: Box::new(Self::new(item.data_type())?),
            },
            DataType::Struct(fields) => {
                let nodes = fields.iter().map(|f| Self::new(f.data_type()));
                NodeOf::Struct(nodes.collect::<Result<_>>()?)
            }
            dt => fixed(
                dt.primitive_width()
                    .ok_or_else(|| Error::custom(format!("unsupported Arrow type {dt:?}")))?
                    as u32,
            ),
        };
        Ok(Self {
            rows: 0,
            valid: 0,
            bits: Validity::default(),
            bitmap: Feed::new(),
            of,
        })
    }

    /// Take the rows of `runs`, which are in order.
    fn add(&mut self, a: &Values, runs: &[(usize, usize)]) -> Result<()> {
        for &(s, e) in runs {
            self.rows += (e - s) as u64;
            let nulls = a.nulls.as_ref().map(|n| n.slice(s, e - s));
            self.bits.append(&mut self.bitmap, e - s, nulls.as_ref());
        }
        let valid = a.valid_runs(runs);
        self.valid += valid.iter().map(|(s, e)| (e - s) as u64).sum::<u64>();
        let rows = || valid.iter().flat_map(|&(s, e)| s..e);
        match (&mut self.of, &a.of) {
            (NodeOf::Null, ValuesOf::Null) => {}
            (NodeOf::Fixed { width: 1, values }, ValuesOf::Bool(v)) => {
                rows().for_each(|i| values.push(&[u8::from(v.value(i))]));
            }
            (NodeOf::Fixed { width, values }, ValuesOf::Fixed(bytes, w))
                if *w == *width as usize =>
            {
                for &(s, e) in valid.iter() {
                    values.push(&bytes.as_slice()[s * w..e * w]);
                }
            }
            (
                NodeOf::Text {
                    lengths,
                    bytes,
                    total,
                },
                ValuesOf::Text(offsets, text),
            ) => {
                rows().for_each(|i| lengths.push(&length(offsets, i).to_le_bytes()));
                for &(s, e) in valid.iter() {
                    let text = &text[offsets[s] as usize..offsets[e] as usize];
                    *total += text.len() as u64;
                    bytes.push(text);
                }
            }
            (NodeOf::List { lengths, items }, ValuesOf::List(offsets, of_items)) => {
                rows().for_each(|i| lengths.push(&length(offsets, i).to_le_bytes()));
                let runs = valid
                    .iter()
                    .map(|&(s, e)| (offsets[s] as usize, offsets[e] as usize));
                items.add(of_items, &runs.collect::<Vec<_>>())?;
            }
            (NodeOf::Struct(nodes), ValuesOf::Struct(fields)) if nodes.len() == fields.len() => {
                for (node, f) in nodes.iter_mut().zip(fields) {
                    node.add(f, &valid)?;
                }
            }
            _ => return Err(Error::custom("a batch with other types than the table's")),
        }
        Ok(())
    }

    fn finish(self, h: &mut Feed) {
        let Self {
            rows,
            valid,
            bits,
            mut bitmap,
            of,
        } = self;
        bits.finish(&mut bitmap);
        let tag = match of {
            NodeOf::Null => 0u8,
            NodeOf::Fixed { .. } => 1,
            NodeOf::Text { .. } => 2,
            NodeOf::List { .. } => 3,
            NodeOf::Struct(_) => 4,
        };
        h.push(&[tag]);
        h.push(&rows.to_le_bytes());
        h.push(&valid.to_le_bytes());
        h.push(&bitmap.finish());
        match of {
            NodeOf::Null => {}
            NodeOf::Fixed { width, values } => {
                h.push(&width.to_le_bytes());
                h.push(&values.finish());
            }
            NodeOf::Text {
                lengths,
                bytes,
                total,
            } => {
                h.push(&lengths.finish());
                h.push(&total.to_le_bytes());
                h.push(&bytes.finish());
            }
            NodeOf::List { lengths, items } => {
                h.push(&lengths.finish());
                items.finish(h);
            }
            NodeOf::Struct(nodes) => {
                h.push(&(nodes.len() as u32).to_le_bytes());
                nodes.into_iter().for_each(|n| n.finish(h));
            }
        }
    }
}

/// Hash what a field says, and then the fields inside its type. Every name and type has its length and every type the
/// number of its fields, so no name can look like more than a name.
fn hash_field(h: &mut Feed, field: &Field) {
    let (name, meta) = Rules::Acan1.names(field);
    let (name, inside) = match field.data_type() {
        DataType::List(item) => ("list", std::slice::from_ref(item)),
        DataType::LargeList(item) => ("large_list", std::slice::from_ref(item)),
        DataType::Struct(fields) => ("struct", &fields[..]),
        _ => (name.as_str(), &[][..]),
    };
    for text in [field.name().as_str(), name] {
        h.push(&(text.len() as u32).to_le_bytes());
        h.push(text.as_bytes());
    }
    h.push(&[u8::from(field.is_nullable())]);
    hash_kv_meta(h, &meta);
    h.push(&(inside.len() as u32).to_le_bytes());
    inside.iter().for_each(|f| hash_field(h, f));
}

fn length(offsets: &[i64], i: usize) -> u64 {
    (offsets[i + 1] - offsets[i]) as u64
}

/// SHA-256 and length of bytes that come in pieces.
#[derive(Clone, Default)]
pub(super) struct Bytes256 {
    sha: sha2::Sha256,
    len: u64,
}

impl Bytes256 {
    pub(super) fn add(&mut self, b: &[u8]) {
        self.sha.update(b);
        self.len += b.len() as u64;
    }

    pub(super) fn finish(self) -> ([u8; 32], u64) {
        (self.sha.finalize().into(), self.len)
    }
}

#[cfg(test)]
mod tests {
    use super::super::one_pass::{hashed, Front, Spare};
    use super::super::parquet_io::{acan1_of, last, wide_schema};
    use super::super::{hex_sha256, sha256_bytes};
    use super::*;
    use arrow_array::builder::{
        Int32Builder, Int64Builder, LargeListBuilder, ListBuilder, StringBuilder, StructBuilder,
    };
    use arrow_array::{
        Array, ArrayRef, BooleanArray, Decimal128Array, DictionaryArray, FixedSizeBinaryArray,
        Float64Array, Int64Array, LargeStringArray, NullArray, StringArray, StructArray,
    };
    use arrow_schema::{Field, Fields};
    use bytes::Bytes;
    use parquet::arrow::ArrowWriter;
    use parquet::basic::Compression;
    use parquet::file::properties::{WriterProperties, WriterVersion};
    use std::collections::HashMap;
    use std::sync::Arc;

    fn parquet_of(batch: &RecordBatch, props: WriterProperties) -> Bytes {
        let mut w = ArrowWriter::try_new(Vec::new(), batch.schema(), Some(props)).unwrap();
        w.write(batch).unwrap();
        w.into_inner().unwrap().into()
    }

    /// The hash of a Parquet file's table, read front to back; the file's own hash comes out of the same pass.
    fn acan2_of(file: &Bytes, threads: usize) -> [u8; 32] {
        let front = Front::open(file).unwrap();
        let wide = wide_schema(&front.source.schema);
        let (_, (own, hash)) = std::thread::scope(|s| {
            let spare = Spare::of(threads);
            let steps = spare.ahead(s, front.steps());
            last(spare.ahead(s, hashed(steps, &wide).unwrap())).unwrap()
        });
        assert_eq!(own, (sha256_bytes(file), file.len() as u64));
        hash.finish(&front.source.schema)
    }

    fn meta(pairs: &[(&str, &str)]) -> HashMap<String, String> {
        let pairs = pairs.iter();
        pairs.map(|(k, v)| (k.to_string(), v.to_string())).collect()
    }

    fn pairs_type() -> Fields {
        Fields::from(vec![
            Field::new("x", DataType::Int64, false),
            Field::new("y", DataType::Utf8, true),
        ])
    }

    type Pair = Option<(i64, Option<String>)>;

    /// Lists of structs, a null struct with something under it.
    fn pair_lists(lists: &[Option<Vec<Pair>>], nullable: bool) -> ArrayRef {
        let builders: Vec<Box<dyn arrow_array::builder::ArrayBuilder>> = vec![
            Box::new(Int64Builder::new()),
            Box::new(StringBuilder::new()),
        ];
        let item = Field::new("item", DataType::Struct(pairs_type()), true);
        let of = StructBuilder::new(pairs_type(), builders);
        let mut b = LargeListBuilder::new(of).with_field(item);
        for l in lists {
            for p in l.iter().flatten() {
                let (x, y) = p.clone().unwrap_or((-7, None));
                let s = b.values();
                let xs = s.field_builder::<Int64Builder>(0).unwrap();
                xs.append_value(x);
                let ys = s.field_builder::<StringBuilder>(1).unwrap();
                ys.append_option(y);
                s.append(p.is_some());
            }
            b.append(l.is_some() || !nullable);
        }
        Arc::new(b.finish())
    }

    fn int_lists(lists: &[Option<Vec<Option<i32>>>], item: Field) -> ArrayRef {
        let mut b = ListBuilder::new(Int32Builder::new()).with_field(item);
        for l in lists {
            l.iter()
                .flatten()
                .for_each(|v| b.values().append_option(*v));
            b.append(l.is_some());
        }
        Arc::new(b.finish())
    }

    fn batch(
        fields: Vec<Field>,
        columns: Vec<ArrayRef>,
        kv: HashMap<String, String>,
    ) -> RecordBatch {
        let schema = Schema::new(fields).with_metadata(kv);
        RecordBatch::try_new(Arc::new(schema), columns).unwrap()
    }

    /// The test vectors of docs/port-revert.md, which python/tests/test_content_hash.py makes without this code
    #[test]
    fn the_vectors_of_the_document() {
        let none = || WriterProperties::builder().build();
        let empty = batch(
            vec![Field::new("x", DataType::Int64, true)],
            vec![Arc::new(Int64Array::from(Vec::<i64>::new()))],
            meta(&[]),
        );
        let nan = f64::from_bits(0x7ff8_0000_0000_0001);
        let flat = batch(
            vec![
                Field::new("id", DataType::Int64, false),
                Field::new("s", DataType::Utf8, true).with_metadata(meta(&[("unit", "px")])),
                Field::new("f", DataType::Float64, true),
                Field::new("b", DataType::Boolean, true),
                Field::new("n", DataType::Null, true),
            ],
            vec![
                Arc::new(Int64Array::from(vec![1, -2, 3])),
                Arc::new(StringArray::from(vec![Some("ab"), None, Some("")])),
                Arc::new(Float64Array::from(vec![Some(-0.0), Some(nan), None])),
                Arc::new(BooleanArray::from(vec![Some(true), None, Some(false)])),
                Arc::new(NullArray::new(3)),
            ],
            meta(&[("b", "\u{e9}"), ("a", "1")]),
        );
        let ints = [Some(vec![Some(7), None]), None, Some(vec![])];
        let item = Field::new("item", DataType::Int32, true).with_metadata(meta(&[("m", "2")]));
        let ints = int_lists(&ints, item);
        let pairs = [
            Some(vec![Some((1, Some("a".into()))), None]),
            Some(vec![]),
            Some(vec![Some((2, None))]),
        ];
        let pairs = pair_lists(&pairs, false);
        let lists = batch(
            vec![
                Field::new("l", ints.data_type().clone(), true),
                Field::new("s", pairs.data_type().clone(), false),
            ],
            vec![ints, pairs],
            meta(&[]),
        );
        for (table, want) in [
            (
                empty,
                "1b9062626dcc58054699d8ef8fd6fc18ac5f07f425fcac6c8c94eef20bbe4bcc",
            ),
            (
                flat,
                "d0a7c74beb3588d0867951a9e5209663d964dabbe02eac4ea21eb3fb591ecf34",
            ),
            (
                lists,
                "503e7a702e1a0973946768e0ef6199061fec90e680dd10970c487577936b1407",
            ),
        ] {
            let file = parquet_of(&table, none());
            for threads in [1, 3] {
                assert_eq!(hex_sha256(&acan2_of(&file, threads)), want);
            }
        }
    }

    /// A table with every kind of column, which [`changes`] spoils in one place each.
    #[derive(Clone)]
    struct Table {
        names: [&'static str; 2],
        meta: Vec<(&'static str, &'static str)>,
        field_meta: Vec<(&'static str, &'static str)>,
        item_meta: Vec<(&'static str, &'static str)>,
        nullable: bool,
        ids: Vec<i64>,
        // two columns of one type
        a: Vec<Option<i64>>,
        b: Vec<Option<i64>>,
        floats: Vec<Option<f64>>,
        texts: Vec<Option<String>>,
        large_text: bool,
        bools: Vec<Option<bool>>,
        ints: Vec<Option<Vec<Option<i32>>>>,
        pairs: Vec<Option<Vec<Pair>>>,
    }

    impl Table {
        fn new(rows: usize) -> Self {
            // some number of row r and column c, the same every time
            let n = |r: usize, c: usize| {
                let x = (r * 31 + c * 7919 + 1) as u64;
                (x.wrapping_mul(0x9e37_79b9_7f4a_7c15) >> 40) as usize
            };
            let some = |c: usize| move |r: usize| (n(r, c) % 5 != 0).then(|| n(r, c));
            let ints = |r: usize| {
                let items =
                    (0..n(r, 7) % 4).map(|i| (n(r * 4 + i, 8) % 6 != 0).then_some(i as i32));
                (n(r, 9) % 9 != 0).then(|| items.collect::<Vec<_>>())
            };
            let pair = |r: usize| {
                let y = (n(r, 11) % 3 != 0).then(|| "y".repeat(n(r, 11) % 7));
                (n(r, 12) % 5 != 0).then_some((r as i64, y))
            };
            let pairs = |r: usize| {
                let items = (0..n(r, 13) % 3).map(|i| pair(r * 3 + i));
                (n(r, 14) % 9 != 0).then(|| items.collect::<Vec<_>>())
            };
            let rows = || 0..rows;
            Self {
                names: ["a", "b"],
                meta: vec![("k", "v"), ("a", "1")],
                field_meta: vec![("unit", "1")],
                item_meta: vec![("m", "2")],
                nullable: true,
                ids: rows().map(|r| r as i64 * 3).collect(),
                a: rows().map(|r| some(1)(r).map(|v| v as i64)).collect(),
                b: rows().map(|r| some(2)(r).map(|v| v as i64)).collect(),
                floats: rows().map(|r| some(3)(r).map(|v| v as f64 / 8.0)).collect(),
                texts: rows()
                    .map(|r| some(4)(r).map(|v| format!("{v:04}")[..v % 4].to_string()))
                    .collect(),
                large_text: false,
                bools: rows().map(|r| some(5)(r).map(|v| v % 2 == 0)).collect(),
                ints: rows().map(ints).collect(),
                pairs: rows().map(pairs).collect(),
            }
        }

        fn batch(&self) -> RecordBatch {
            let item = Field::new("item", DataType::Int32, true);
            let ints = int_lists(&self.ints, item.with_metadata(meta(&self.item_meta)));
            let pairs = pair_lists(&self.pairs, true);
            let texts: ArrayRef = match self.large_text {
                true => Arc::new(LargeStringArray::from(self.texts.clone())),
                false => Arc::new(StringArray::from(self.texts.clone())),
            };
            let words: DictionaryArray<arrow_array::types::Int32Type> = self
                .a
                .iter()
                .map(|v| v.map(|v| ["up", "down", ""][v as usize % 3]))
                .collect();
            let wide = self.b.iter().map(|v| v.map(|v| i128::from(v) << 70));
            let wide: Decimal128Array = wide.collect();
            let raw = self.b.iter().map(|v| v.map(|v| (v as u32).to_le_bytes()));
            let raw = FixedSizeBinaryArray::try_from_sparse_iter_with_size(raw, 4).unwrap();
            let columns: Vec<(Field, ArrayRef)> = vec![
                (
                    Field::new("id", DataType::Int64, false).with_metadata(meta(&self.field_meta)),
                    Arc::new(Int64Array::from(self.ids.clone())),
                ),
                (
                    Field::new(self.names[0], DataType::Int64, true),
                    Arc::new(Int64Array::from(self.a.clone())),
                ),
                (
                    Field::new(self.names[1], DataType::Int64, true),
                    Arc::new(Int64Array::from(self.b.clone())),
                ),
                (
                    Field::new("f", DataType::Float64, true),
                    Arc::new(Float64Array::from(self.floats.clone())),
                ),
                (Field::new("s", texts.data_type().clone(), true), texts),
                (
                    Field::new("t", DataType::Boolean, true),
                    Arc::new(BooleanArray::from(self.bools.clone())),
                ),
                (
                    Field::new("l", ints.data_type().clone(), self.nullable),
                    ints,
                ),
                (Field::new("p", pairs.data_type().clone(), true), pairs),
                (
                    Field::new("w", words.data_type().clone(), true),
                    Arc::new(words),
                ),
                (
                    Field::new("d", wide.data_type().clone(), true),
                    Arc::new(wide),
                ),
                (
                    Field::new("r", raw.data_type().clone(), true),
                    Arc::new(raw),
                ),
                (
                    Field::new("n", DataType::Null, true),
                    Arc::new(NullArray::new(self.ids.len())),
                ),
            ];
            let (fields, columns) = columns.into_iter().unzip();
            batch(fields, columns, meta(&self.meta))
        }

        fn file(&self) -> Bytes {
            parquet_of(&self.batch(), WriterProperties::builder().build())
        }
    }

    /// The bytes that are hashed do not say how the rows came: batches of any size, bitmaps that start at any bit
    #[test]
    fn batches_of_any_size_give_one_hash() {
        let rows = 20_000;
        let table = Table::new(rows);
        let file = table.file();
        let want = acan2_of(&file, 1);
        let front = Front::open(&file).unwrap();
        let schema = front.source.schema.clone();
        let whole = front.source.row_group(0, None).unwrap().next();
        let whole = whole.unwrap().unwrap();
        assert_eq!(whole.num_rows(), rows, "one batch");
        for sizes in [&[1][..], &[7], &[8191], &[rows], &[8, 1, 64, 333, 5, 4096]] {
            let mut hash = ContentHash::new(&wide_schema(&schema)).unwrap();
            let (mut at, mut sizes) = (0, sizes.iter().cycle());
            while at < rows {
                let n = (*sizes.next().unwrap()).min(rows - at);
                hash.add(&whole.slice(at, n)).unwrap();
                hash.add(&whole.slice(at, 0)).unwrap();
                at += n;
            }
            assert_eq!(hash.finish(&schema), want, "{sizes:?}");
        }
    }

    /// Nor do they say how the file was written, or how many threads read it
    #[test]
    fn files_of_any_layout_give_one_hash() {
        let table = Table::new(20_000);
        let want = acan2_of(&table.file(), 1);
        for (group, page, codec, dictionary, version) in [
            (
                1000,
                100,
                Compression::SNAPPY,
                true,
                WriterVersion::PARQUET_1_0,
            ),
            (
                7777,
                8191,
                Compression::UNCOMPRESSED,
                false,
                WriterVersion::PARQUET_2_0,
            ),
            (
                19_999,
                20_000,
                Compression::LZ4_RAW,
                true,
                WriterVersion::PARQUET_2_0,
            ),
        ] {
            let props = WriterProperties::builder()
                .set_max_row_group_size(group)
                .set_data_page_row_count_limit(page)
                .set_write_batch_size(page.min(1024))
                .set_compression(codec)
                .set_dictionary_enabled(dictionary)
                .set_writer_version(version);
            let file = parquet_of(&table.batch(), props.build());
            for threads in [1, 2, 5] {
                assert_eq!(acan2_of(&file, threads), want, "{group}, {threads} threads");
            }
        }
    }

    /// A change to a table, by what it is.
    type Change = (&'static str, fn(&mut Table));

    /// Changes that make another table, each as small as it can be.
    const CHANGES: &[Change] = &[
        ("one bit of a value", |t| t.ids[17] ^= 1),
        ("a null becomes zero", |t| {
            let r = t.a.iter().position(|v| v.is_none()).unwrap();
            t.a[r] = Some(0);
        }),
        ("a value becomes null", |t| {
            let r = t.a.iter().position(|v| v.is_some()).unwrap();
            t.a[r] = None;
        }),
        ("a null moves by one row", |t| {
            let r = (1..).find(|r| t.a[*r].is_none() && t.a[r - 1].is_some());
            let r = r.unwrap();
            t.a.swap(r - 1, r);
        }),
        ("0.0 becomes -0.0", |t| t.floats[3] = Some(-0.0)),
        ("another NaN", |t| {
            t.floats[4] = Some(f64::from_bits(0x7ff8_0000_0000_0002))
        }),
        ("the sign of a NaN", |t| {
            t.floats[4] = Some(f64::from_bits(0xfff8_0000_0000_0001))
        }),
        ("two rows swapped", |t| {
            t.ids.swap(100, 101);
            t.a.swap(100, 101);
            t.b.swap(100, 101);
            t.floats.swap(100, 101);
            t.texts.swap(100, 101);
            t.bools.swap(100, 101);
            t.ints.swap(100, 101);
            t.pairs.swap(100, 101);
        }),
        ("the values of two columns of one type swapped", |t| {
            std::mem::swap(&mut t.a, &mut t.b)
        }),
        ("two columns of one type swapped, with their names", |t| {
            std::mem::swap(&mut t.a, &mut t.b);
            t.names.swap(0, 1);
        }),
        ("a column's name", |t| t.names[0] = "A"),
        ("a metadata key", |t| t.meta[0].0 = "K"),
        ("a metadata value", |t| t.meta[0].1 = ""),
        ("a metadata entry less", |t| t.meta.truncate(1)),
        ("a byte between key and value", |t| t.meta[0] = ("kv", "")),
        ("a field's metadata", |t| t.field_meta[0].1 = "2"),
        ("an item's metadata", |t| t.item_meta[0].1 = "3"),
        ("the metadata of the schema on a field", |t| {
            t.field_meta = std::mem::take(&mut t.meta)
        }),
        ("the last row missing", |t| {
            t.ids.pop();
            t.a.pop();
            t.b.pop();
            t.floats.pop();
            t.texts.pop();
            t.bools.pop();
            t.ints.pop();
            t.pairs.pop();
        }),
        ("a byte of a text in the next one", |t| {
            t.texts[5] = Some("a".into());
            t.texts[6] = Some("bc".into());
        }),
        ("an empty text becomes null", |t| t.texts[7] = None),
        ("another text type", |t| t.large_text = true),
        ("a boolean", |t| {
            let r = t.bools.iter().position(|v| *v == Some(false)).unwrap();
            t.bools[r] = Some(true);
        }),
        ("an item in the next list", |t| {
            t.ints[10] = Some(vec![Some(1)]);
            t.ints[11] = Some(vec![Some(2), Some(3)]);
        }),
        ("an empty list becomes null", |t| t.ints[12] = None),
        ("a null item becomes zero", |t| {
            t.ints[13] = Some(vec![Some(0), Some(5)])
        }),
        ("a list without its null item", |t| {
            t.ints[13] = Some(vec![Some(5)])
        }),
        ("a null struct becomes one of a null", |t| {
            t.pairs[14] = Some(vec![Some((0, None)), Some((1, Some("x".into())))])
        }),
        ("the null struct at another place", |t| {
            t.pairs[14] = Some(vec![Some((1, Some("x".into()))), None])
        }),
        ("a field of a struct", |t| {
            t.pairs[14] = Some(vec![None, Some((1, Some("X".into())))])
        }),
    ];

    /// The table that `CHANGES` starts from: at the places they name it has what they change
    fn before() -> Table {
        let mut t = Table::new(1000);
        t.floats[3] = Some(0.0);
        t.floats[4] = Some(f64::from_bits(0x7ff8_0000_0000_0001));
        t.texts[5] = Some("ab".into());
        t.texts[6] = Some("c".into());
        t.texts[7] = Some(String::new());
        t.ints[10] = Some(vec![Some(1), Some(2)]);
        t.ints[11] = Some(vec![Some(3)]);
        t.ints[12] = Some(vec![]);
        t.ints[13] = Some(vec![None, Some(5)]);
        t.pairs[14] = Some(vec![None, Some((1, Some("x".into())))]);
        t
    }

    /// ACAN2 takes and refuses what ACAN1 does
    #[test]
    fn both_hashes_tell_the_same_tables_apart() {
        let table = before();
        let (one, two) = (acan1_of(&table.file()), acan2_of(&table.file(), 1));
        let mut seen = vec![two];
        for (what, change) in CHANGES {
            let mut other = table.clone();
            change(&mut other);
            let file = other.file();
            let (other_one, other_two) = (acan1_of(&file), acan2_of(&file, 1));
            assert!(other_one != one, "{what}: ACAN1 is the same");
            assert!(other_two != two, "{what}: ACAN2 is the same");
            assert!(!seen.contains(&other_two), "{what}: as another change");
            seen.push(other_two);
        }
        // what is the same table in another file, to both
        let mut same = table.clone();
        same.meta.reverse();
        let props = WriterProperties::builder().set_max_row_group_size(77);
        let file = parquet_of(&same.batch(), props.build());
        assert!(acan1_of(&file) == one && acan2_of(&file, 1) == two);
        // what a null hides is not part of the table
        let hidden = |under: i64| {
            let x = Int64Array::new(
                vec![1, under, 3].into(),
                Some(vec![true, false, true].into()),
            );
            let fields = Fields::from(vec![Field::new("x", DataType::Int64, true)]);
            let valid = Some(vec![true, true, false].into());
            let s = StructArray::new(fields, vec![Arc::new(x)], valid);
            let item = Arc::new(Field::new("item", s.data_type().clone(), true));
            let offsets = arrow_buffer::OffsetBuffer::from_lengths([1, 2]);
            let l = arrow_array::LargeListArray::new(item, offsets, Arc::new(s), None);
            let schema = Schema::new(vec![Field::new("l", l.data_type().clone(), false)]);
            let table = RecordBatch::try_new(Arc::new(schema.clone()), vec![Arc::new(l)]).unwrap();
            let mut hash = ContentHash::new(&schema).unwrap();
            hash.add(&table).unwrap();
            hash.finish(&schema)
        };
        assert_eq!(hidden(2), hidden(-9));
    }

    /// A name or a zone that reads like the spelling of a type is still only that: every one has its length
    #[test]
    fn names_cannot_pass_for_fields() {
        let hash = |fields: Vec<Field>| {
            let item = Field::new("item", DataType::Struct(fields.into()), true);
            let list = DataType::LargeList(Arc::new(item));
            let schema = Schema::new(vec![Field::new("l", list, true)]);
            let empty = RecordBatch::new_empty(Arc::new(schema.clone()));
            let mut hash = ContentHash::new(&wide_schema(&schema)).unwrap();
            hash.add(&empty).unwrap();
            (hash.finish(&schema), schema.field(0).data_type().clone())
        };
        let int = |name: &str| Field::new(name, DataType::Int64, false);
        let time = |name: &str, zone: &str| {
            let unit = arrow_schema::TimeUnit::Second;
            Field::new(name, DataType::Timestamp(unit, Some(zone.into())), false)
        };
        let n = "not null";
        for (a, b) in [
            (
                vec![int(&format!("x: int64 {n}, y")), int("z")],
                vec![int("x"), int(&format!("y: int64 {n}, z"))],
            ),
            (
                vec![int(&format!("x: int64 {n}, y"))],
                vec![int("x"), int("y")],
            ),
            (
                vec![
                    time("x", &format!("A] {n}, y: timestamp[s, tz=B")),
                    time("y", "C"),
                ],
                vec![
                    time("x", "A"),
                    time("y", &format!("B] {n}, y: timestamp[s, tz=C")),
                ],
            ),
        ] {
            let ((a, a_type), (b, b_type)) = (hash(a), hash(b));
            let spelled = super::super::parquet_io::canonical_type_str;
            assert_eq!(spelled(&a_type), spelled(&b_type)); // which is what makes them a test
            assert_ne!(a, b);
        }
    }

    /// A batch that is not of the table's types is an error, not a hash of something else
    #[test]
    fn other_types_are_refused() {
        let table = |a: ArrayRef| RecordBatch::try_from_iter([("a", a)]).unwrap();
        let ints = table(Arc::new(Int64Array::from(vec![1])));
        let mut hash = ContentHash::new(&ints.schema()).unwrap();
        hash.add(&ints).unwrap();
        for other in [
            table(Arc::new(arrow_array::Int32Array::from(vec![1]))),
            table(Arc::new(LargeStringArray::from(vec!["1"]))),
            RecordBatch::new_empty(Arc::new(Schema::empty())),
        ] {
            assert!(hash.add(&other).is_err());
        }
    }
}
