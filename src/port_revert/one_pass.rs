//! A Parquet file read front to back, once, and what is done with its rows on the way.
//!
//! [`Front`] reads a file a row group at a time, hashes its bytes and decodes each row group from memory. It gives
//! [`Step`]s: the rows, then what is known at the end. [`hashed`] adds the rows to a hash, [`Compared`] holds two such
//! streams against each other, and [`Spare`] puts the work on threads.

use std::cell::Cell;
use std::sync::{mpsc, Arc};
use std::thread::Scope;

use arrow_array::cast::AsArray;
use arrow_array::types::{ByteArrayType, LargeBinaryType, LargeUtf8Type};
use arrow_array::{Array, ArrayRef, RecordBatch};
use arrow_schema::{DataType, Field, Schema};
use bytes::{Buf, Bytes};
use parquet::errors::ParquetError;
use parquet::file::metadata::RowGroupMetaData;
use parquet::file::reader::{ChunkReader, Length};

use super::content_hash::{Bytes256, ContentHash};
use super::parquet_io::{pq, Input, Source, Stream};
use crate::error::{Error, Result};

/// The largest row group read whole. A file with a larger one, or with row groups out of order, is read in pieces as they
/// are asked for, and once more for its hash.
const GROUP_BYTES: u64 = 512 << 20;
/// Bytes read at a time where no row group is.
const PIECE_BYTES: u64 = 16 << 20;

/// The SHA-256 and the length of a file.
pub(super) type FileHash = ([u8; 32], u64);

/// The rows of a table and, after the last ones, what is known then.
pub(super) enum Step<E> {
    Rows(RecordBatch),
    End(E),
}

/// Threads left to give to the stages of a pipeline. The items of a stage end with its first error.
pub(super) struct Spare(Cell<usize>);

impl Spare {
    /// Of `threads`, one is the caller's.
    pub(super) fn of(threads: usize) -> Self {
        Self(Cell::new(threads.saturating_sub(1)))
    }

    /// `items`, made ahead on a thread of their own while there is one left.
    pub(super) fn ahead<'scope, 'env: 'scope, T: Send + 'env>(
        &self,
        scope: &'scope Scope<'scope, 'env>,
        items: Stream<'env, T>,
    ) -> Stream<'env, T> {
        if self.0.get() == 0 {
            return items;
        }
        self.0.set(self.0.get() - 1);
        let (tx, rx) = mpsc::sync_channel(1);
        scope.spawn(move || send(items, || &tx));
        Box::new(rx.into_iter())
    }

    /// What `work` makes of `items`, in their order, made ahead by the threads that are left: with two or more, one
    /// makes the items and up to `most` others work on them.
    pub(super) fn spread<'scope, 'env: 'scope, T: Send + 'env, U: Send + 'env>(
        &self,
        scope: &'scope Scope<'scope, 'env>,
        most: usize,
        items: Stream<'env, T>,
        work: impl Fn(T) -> Result<U> + Send + Sync + 'env,
    ) -> Stream<'env, U> {
        let workers = most.min(self.0.get().saturating_sub(1));
        if workers == 0 {
            return self.ahead(scope, Box::new(items.map(move |x| work(x?))));
        }
        self.0.set(self.0.get() - 1 - workers);
        // item i goes to worker i mod n and its result comes back from there, which keeps the order
        let work = Arc::new(work);
        let (mut todo, mut done) = (Vec::new(), Vec::new());
        for _ in 0..workers {
            let (tx, items) = mpsc::sync_channel::<Result<T>>(1);
            let (results, rx) = mpsc::sync_channel(1);
            let work = work.clone();
            scope.spawn(move || send(items.into_iter().map(|x| work(x?)), || &results));
            todo.push(tx);
            done.push(rx);
        }
        scope.spawn(move || {
            let mut to = todo.iter().cycle();
            send(items, || to.next().expect("a worker"));
        });
        let mut from = 0;
        Box::new(std::iter::from_fn(move || {
            from += 1;
            done[(from - 1) % done.len()].recv().ok() // closed: the last item is behind us
        }))
    }
}

/// Send every item to who is next, up to the first error or until nobody wants them.
fn send<'t, T: 't>(
    items: impl Iterator<Item = Result<T>>,
    mut next: impl FnMut() -> &'t mpsc::SyncSender<Result<T>>,
) {
    for x in items {
        let failed = x.is_err();
        if next().send(x).is_err() || failed {
            break;
        }
    }
}

/// Bytes of a Parquet file in memory, from `at` on.
#[derive(Clone)]
pub(super) struct Held {
    at: u64,
    bytes: Bytes,
}

impl Held {
    fn range(&self, start: u64, len: usize) -> parquet::errors::Result<Bytes> {
        let from = start
            .checked_sub(self.at)
            .and_then(|s| usize::try_from(s).ok());
        from.and_then(|s| Some(s..s.checked_add(len)?))
            .filter(|r| r.end <= self.bytes.len())
            .map(|r| self.bytes.slice(r))
            .ok_or_else(|| ParquetError::EOF("bytes outside their row group".into()))
    }
}

impl Length for Held {
    fn len(&self) -> u64 {
        self.at + self.bytes.len() as u64
    }
}

impl ChunkReader for Held {
    type T = bytes::buf::Reader<Bytes>;
    fn get_read(&self, start: u64) -> parquet::errors::Result<Self::T> {
        let left = self.len().saturating_sub(start) as usize;
        Ok(self.range(start, left)?.reader())
    }
    fn get_bytes(&self, start: u64, length: usize) -> parquet::errors::Result<Bytes> {
        self.range(start, length)
    }
}

impl Input for Held {
    type Reader = Held;
    fn open(&self) -> Result<Held> {
        Ok(self.clone())
    }
}

/// Where the column chunks of a row group lie, from the first byte to the last.
fn span(group: &RowGroupMetaData) -> (u64, u64) {
    let ranges = group.columns().iter().map(|c| c.byte_range());
    let ends = ranges.map(|(start, len)| (start, start.saturating_add(len)));
    let both = ends.reduce(|a, b| (a.0.min(b.0), a.1.max(b.1)));
    both.unwrap_or((0, 0))
}

/// A Parquet file to be read once, front to back.
pub(super) struct Front<'a, I: Input + ?Sized> {
    pub(super) source: Source<'a, I>,
    reader: I::Reader,
    len: u64,
    /// The footer as it was when the file was opened, with the length and the magic behind it.
    footer: Bytes,
}

impl<'a, I: Input + ?Sized> Front<'a, I> {
    pub(super) fn open(input: &'a I) -> Result<Self> {
        let reader = input.open()?;
        let source = Source::of(input, &reader)?; // it starts with the footer: there is one
        let len = reader.len();
        let bytes = |n: u64| reader.get_bytes(len - n, n as usize);
        let end = bytes(8).map_err(pq("read Parquet file"))?;
        let size = u32::from_le_bytes([end[0], end[1], end[2], end[3]]);
        let footer = bytes(len.min(8 + u64::from(size))).map_err(pq("read Parquet file"))?;
        Ok(Self {
            source,
            reader,
            len,
            footer,
        })
    }

    /// Whether every row group lies behind the one before it and fits in memory.
    fn in_order(&self) -> bool {
        let (mut at, footer) = (0, self.len - self.footer.len() as u64);
        self.source.groups().iter().all(|g| {
            let (start, end) = span(g);
            let fits = at <= start && end <= footer && end - start <= GROUP_BYTES;
            at = end;
            fits
        })
    }

    /// The table's batches, and at the end the SHA-256 and the length of the file.
    pub(super) fn steps(&self) -> Stream<'_, Step<FileHash>> {
        let mut read = Reading {
            front: self,
            in_order: self.in_order(),
            group: 0,
            at: 0,
            sha: Bytes256::default(),
            rows: Box::new(std::iter::empty()),
            ended: false,
        };
        Box::new(std::iter::from_fn(move || {
            let step = read.next().transpose();
            read.ended |= !matches!(step, Some(Ok(Step::Rows(_)))); // an error ends it too
            step
        }))
    }
}

/// How far [`Front::steps`] is.
struct Reading<'f, 'a, I: Input + ?Sized> {
    front: &'f Front<'a, I>,
    in_order: bool,
    group: usize,
    at: u64,
    sha: Bytes256,
    rows: Stream<'static, RecordBatch>,
    ended: bool,
}

impl<I: Input + ?Sized> Reading<'_, '_, I> {
    fn next(&mut self) -> Result<Option<Step<FileHash>>> {
        let source = &self.front.source;
        if self.ended {
            return Ok(None);
        }
        loop {
            if let Some(batch) = self.rows.next() {
                return Ok(Some(Step::Rows(batch?)));
            }
            let Some(group) = source.groups().get(self.group) else {
                return Ok(Some(Step::End(self.end()?)));
            };
            self.rows = if self.in_order {
                let (start, end) = span(group);
                self.pass_over(start)?;
                let bytes = self.take(end - start)?;
                let held = Held { at: start, bytes };
                let schema = source.schema.clone();
                Source::of_group(&held, schema, group.clone())?.checked_group(0)?
            } else {
                source.checked_group(self.group)?
            };
            self.group += 1;
        }
    }

    /// The next `n` bytes of the file, hashed.
    fn take(&mut self, n: u64) -> Result<Bytes> {
        let bytes = self.front.reader.get_bytes(self.at, n as usize);
        let bytes = bytes.map_err(pq("read Parquet file"))?;
        self.sha.add(&bytes);
        self.at += n;
        Ok(bytes)
    }

    fn pass_over(&mut self, to: u64) -> Result<()> {
        while self.at < to {
            self.take((to - self.at).min(PIECE_BYTES))?;
        }
        Ok(())
    }

    fn end(&mut self) -> Result<FileHash> {
        let front = self.front;
        // out of order nothing was hashed yet: now all of it
        self.pass_over(front.len - front.footer.len() as u64)?;
        if self.take(front.footer.len() as u64)? != front.footer || front.reader.len() != front.len
        {
            return Err(Error::custom("the file changed while it was read"));
        }
        Ok(std::mem::take(&mut self.sha).finish())
    }
}

/// `steps` with the rows added to a hash, which comes at the end as well.
pub(super) fn hashed<'s, E: Send + 's>(
    mut steps: Stream<'s, Step<E>>,
    wide: &Schema,
) -> Result<Stream<'s, Step<(E, ContentHash)>>> {
    let mut hash = Some(ContentHash::new(wide)?);
    Ok(Box::new(std::iter::from_fn(move || {
        let step = match steps.next()? {
            Ok(Step::Rows(batch)) => match hash.as_mut()?.add(&batch) {
                Ok(()) => Ok(Step::Rows(batch)),
                Err(e) => Err(e),
            },
            Ok(Step::End(e)) => Ok(Step::End((e, hash.take()?))),
            Err(e) => Err(e),
        };
        Some(step)
    })))
}

/// Whether two schemas are the same in all that Arrow says of them, the order flag of dictionaries too.
pub(super) fn same_schema(a: &Schema, b: &Schema) -> bool {
    fn ordered(f: &Field, out: &mut Vec<bool>) {
        out.extend(f.dict_is_ordered());
        match f.data_type() {
            DataType::List(f) | DataType::LargeList(f) => ordered(f, out),
            DataType::Struct(fields) => fields.iter().for_each(|f| ordered(f, out)),
            _ => {}
        }
    }
    let flags = |s: &Schema| {
        let mut out = Vec::new();
        s.fields().iter().for_each(|f| ordered(f, &mut out));
        out
    };
    a == b && flags(a) == flags(b)
}

/// Two streams of the same table's rows, cut differently: an error names the first row and the column that differ.
pub(super) struct Compared {
    names: Vec<String>,
    /// Rows compared so far.
    pub(super) rows: u64,
    left: Option<RecordBatch>,
    right: Option<RecordBatch>,
}

impl Compared {
    pub(super) fn new(schema: &Schema) -> Self {
        let names = schema.fields().iter().map(|f| f.name().clone());
        Self {
            names: names.collect(),
            rows: 0,
            left: None,
            right: None,
        }
    }

    /// Compare the rows of `left` and `right` up to the ends of both, which are returned.
    pub(super) fn run<L, R>(
        mut self,
        mut left: Stream<'_, Step<L>>,
        mut right: Stream<'_, Step<R>>,
    ) -> Result<(u64, L, R)> {
        let (mut left_end, mut right_end) = (None, None);
        loop {
            fill(&mut left, &mut self.left, &mut left_end)?;
            fill(&mut right, &mut self.right, &mut right_end)?;
            let (Some(a), Some(b)) = (&self.left, &self.right) else {
                break;
            };
            let n = a.num_rows().min(b.num_rows());
            self.compare(&a.slice(0, n), &b.slice(0, n))?;
            self.rows += n as u64;
            let rest = |x: &RecordBatch| x.slice(n, x.num_rows() - n);
            (self.left, self.right) = (Some(rest(a)), Some(rest(b)));
        }
        match (self.left, self.right, left_end, right_end) {
            (None, None, Some(l), Some(r)) => Ok((self.rows, l, r)),
            (left, _, _, _) => Err(Error::custom(format!(
                "the {} has only {} rows",
                if left.is_some() {
                    "source"
                } else {
                    "restored table"
                },
                self.rows
            ))),
        }
    }

    fn compare(&self, a: &RecordBatch, b: &RecordBatch) -> Result<()> {
        if a.num_columns() != self.names.len() || b.num_columns() != self.names.len() {
            return Err(Error::custom("the tables have different columns"));
        }
        for (c, name) in self.names.iter().enumerate() {
            let (a, b) = (a.column(c), b.column(c));
            if same_values(a, b) {
                continue;
            }
            // the first row that differs: the rows before `same` do not, one of the `n` after it does
            let (mut same, mut n) = (0, a.len());
            while n > 1 {
                let half = n / 2;
                if same_values(&a.slice(same, half), &b.slice(same, half)) {
                    same += half;
                    n -= half;
                } else {
                    n = half;
                }
            }
            return Err(Error::custom(format!(
                "column '{name}' differs in row {} (counted from 0)",
                self.rows + same as u64
            )));
        }
        Ok(())
    }
}

/// Arrow's `==` of two arrays, and for texts where each of them ends: of texts without nulls it compares only all their
/// bytes in one piece. Texts inside lists and structs are left to the hash of the whole table.
fn same_values(a: &ArrayRef, b: &ArrayRef) -> bool {
    fn same_lengths<T: ByteArrayType<Offset = i64>>(a: &ArrayRef, b: &ArrayRef) -> bool {
        let (a, b) = (a.as_bytes::<T>().offsets(), b.as_bytes::<T>().offsets());
        a.lengths().eq(b.lengths())
    }
    a == b
        && (a.null_count() > 0
            || match a.data_type() {
                DataType::LargeUtf8 => same_lengths::<LargeUtf8Type>(a, b),
                DataType::LargeBinary => same_lengths::<LargeBinaryType>(a, b),
                _ => true,
            })
}

/// Make sure there are rows in `held`, unless the stream is at its end.
fn fill<E>(
    steps: &mut Stream<'_, Step<E>>,
    held: &mut Option<RecordBatch>,
    end: &mut Option<E>,
) -> Result<()> {
    while held.as_ref().is_none_or(|b| b.num_rows() == 0) {
        *held = None;
        match steps.next().transpose()? {
            Some(Step::Rows(b)) => *held = Some(b),
            Some(Step::End(e)) => *end = Some(e),
            None => break,
        }
    }
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::super::parquet_io::{port_parquet, verify_port};
    use super::*;
    use crate::{File, WriteOptions, Writer};
    use arrow_array::builder::{Int64Builder, ListBuilder};
    use arrow_array::types::Int64Type;
    use arrow_array::{ArrayRef, Int64Array, ListArray, StringArray};
    use parquet::arrow::ArrowWriter;
    use parquet::file::metadata::{LevelHistogram, ParquetMetaDataReader, ParquetMetaDataWriter};
    use parquet::file::properties::WriterProperties;
    use std::io::Read;
    use std::sync::atomic::{AtomicU32, Ordering};

    /// Parquet bytes that count how often each of them is read.
    struct Counting {
        bytes: Bytes,
        reads: Arc<Vec<AtomicU32>>,
        /// The last bytes read later are others, as when somebody writes the file.
        changes: bool,
    }

    struct Counted {
        bytes: Bytes,
        reads: Arc<Vec<AtomicU32>>,
        changes: bool,
        at: usize,
    }

    impl Counting {
        fn new(bytes: &Bytes) -> Self {
            let reads = bytes.iter().map(|_| AtomicU32::new(0));
            Self {
                bytes: bytes.clone(),
                reads: Arc::new(reads.collect()),
                changes: false,
            }
        }

        /// The least and the most often that a byte of `range` was read.
        fn times(&self, range: std::ops::Range<usize>) -> (u32, u32) {
            let of = self.reads[range].iter().map(|n| n.load(Ordering::Relaxed));
            (of.clone().min().unwrap(), of.max().unwrap())
        }
    }

    impl Input for Counting {
        type Reader = Counted;
        fn open(&self) -> Result<Counted> {
            Ok(Counted {
                bytes: self.bytes.clone(),
                reads: self.reads.clone(),
                changes: self.changes,
                at: 0,
            })
        }
    }

    impl Length for Counted {
        fn len(&self) -> u64 {
            self.bytes.len() as u64
        }
    }

    impl Read for Counted {
        fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
            let n = buf.len().min(self.bytes.len() - self.at);
            buf[..n].copy_from_slice(&self.bytes[self.at..self.at + n]);
            for (i, b) in (self.at..).zip(&mut buf[..n]) {
                let before = self.reads[i].fetch_add(1, Ordering::Relaxed);
                // the third time the footer is read is the hash's
                if self.changes && before >= 2 {
                    *b ^= 1;
                }
            }
            self.at += n;
            Ok(n)
        }
    }

    impl ChunkReader for Counted {
        type T = Counted;
        fn get_read(&self, start: u64) -> parquet::errors::Result<Counted> {
            Ok(Counted {
                bytes: self.bytes.clone(),
                reads: self.reads.clone(),
                changes: self.changes,
                at: start as usize,
            })
        }
        fn get_bytes(&self, start: u64, length: usize) -> parquet::errors::Result<Bytes> {
            let mut out = vec![0; length];
            self.get_read(start)?.read_exact(&mut out)?;
            Ok(out.into())
        }
    }

    /// Numbers with nulls, texts, and lists with null lists, null items and empty lists.
    fn table(rows: i64) -> RecordBatch {
        let numbers = (0..rows).map(|i| (i % 7 != 0).then_some(i * 31 % 1009));
        let texts = (0..rows).map(|i| (i % 5 != 0).then(|| format!("text {}", i * 17 % 301)));
        let mut lists = ListBuilder::new(Int64Builder::new());
        for i in 0..rows {
            for k in 0..i % 4 {
                lists.values().append_option((k != 2).then_some(i + k));
            }
            lists.append(i % 11 != 0);
        }
        RecordBatch::try_from_iter_with_nullable([
            (
                "n",
                Arc::new(numbers.collect::<Int64Array>()) as ArrayRef,
                true,
            ),
            ("s", Arc::new(texts.collect::<StringArray>()), true),
            ("l", Arc::new(lists.finish()), true),
        ])
        .unwrap()
    }

    fn parquet_of(batch: &RecordBatch, group_rows: usize) -> Bytes {
        let props = WriterProperties::builder().set_max_row_group_size(group_rows);
        let mut w = ArrowWriter::try_new(Vec::new(), batch.schema(), Some(props.build())).unwrap();
        w.write(batch).unwrap();
        w.into_inner().unwrap().into()
    }

    /// Where the footer starts.
    fn footer_at(file: &[u8]) -> usize {
        let (_, len) = file[..file.len() - 4].split_last_chunk().unwrap();
        file.len() - 8 - u32::from_le_bytes(*len) as usize
    }

    /// The file with its row groups passed through `change`, in the footer only.
    fn with_groups(
        file: &Bytes,
        change: impl Fn(Vec<RowGroupMetaData>) -> Vec<RowGroupMetaData>,
    ) -> Bytes {
        let meta = ParquetMetaDataReader::new().parse_and_finish(file).unwrap();
        let groups = change(meta.row_groups().to_vec());
        let meta = meta.into_builder().set_row_groups(groups).build();
        let mut out = file[..footer_at(file)].to_vec();
        ParquetMetaDataWriter::new(&mut out, &meta)
            .finish()
            .unwrap();
        out.into()
    }

    /// Port and check; the `.aura` file's bytes.
    fn port<I: Input>(input: &I, threads: usize) -> Result<Vec<u8>> {
        let open = || Writer::open_memory(&WriteOptions::new().block_size(1000));
        let (w, p) = port_parquet(input, None, &open, (&[], false), threads)?;
        let file = File::from_bytes(w.finish_into_vec()?)?;
        verify_port(&file, &p, threads)?;
        Ok(file.into_bytes())
    }

    /// The source was read four times: for its hash, twice for the hash of its columns, and to write it
    #[test]
    fn a_port_reads_every_byte_once() {
        let file = parquet_of(&table(10_000), 1500);
        let footer = footer_at(&file);
        for threads in [1, 4] {
            let input = Counting::new(&file);
            port(&input, threads).unwrap();
            assert_eq!(input.times(0..footer), (1, 1), "{threads} threads");
            let (_, most) = input.times(footer..file.len());
            assert!(most <= 4, "the footer: {most} times");
        }
    }

    /// Row groups that do not lie in the order of their rows are read where they are, and the file once more for its hash
    #[test]
    fn row_groups_out_of_order() {
        let file = parquet_of(&table(4_000), 900);
        let turned = with_groups(&file, |mut groups| {
            groups.reverse();
            groups
        });
        let input = Counting::new(&turned);
        let aura = port(&input, 3).unwrap();
        assert!(input.times(4..footer_at(&turned)).1 <= 3);
        let aura = File::from_bytes(aura).unwrap();
        let sha = super::super::hex_sha256(&super::super::sha256_bytes(&turned));
        assert_eq!(aura.metadata()["source.orig_sha256"], sha.as_bytes());
        let first = aura.query().columns(&["n"]).finish().unwrap();
        let first = first.column("n").unwrap().as_i64().unwrap()[1];
        assert_eq!(first, 3601 * 31 % 1009, "the last row group comes first");
    }

    /// What the footer says of the nulls in lists is a hint: without it, or with a wrong one, the file is the same
    #[test]
    fn hints_about_lists_do_not_change_the_file() {
        let file = parquet_of(&table(5_000), 900);
        let said = |of: fn(&LevelHistogram) -> Option<LevelHistogram>| {
            with_groups(&file, |groups| {
                let group = |g: RowGroupMetaData| {
                    let columns = g.columns().to_vec().into_iter().map(|c| {
                        let levels = c.definition_level_histogram().and_then(of);
                        let c = c.into_builder().set_definition_level_histogram(levels);
                        c.build().unwrap()
                    });
                    let columns = columns.collect();
                    g.into_builder().set_column_metadata(columns).build()
                };
                groups.into_iter().map(|g| group(g).unwrap()).collect()
            })
        };
        // the attachment has the hash of the source's bytes, which differ
        let blocks = |aura: Vec<u8>| {
            let f = File::from_bytes(aura).unwrap();
            let place = |b| f.block_info(b).map(|b| (b.offset, b.len)).unwrap();
            let (start, (last, len)) = (place(0).0, place(f.num_blocks() - 1));
            let bytes = f.into_bytes();
            bytes[start as usize..(last + len) as usize].to_vec()
        };
        let all_valid = |h: &LevelHistogram| {
            let mut levels = vec![0; h.len()];
            *levels.last_mut().unwrap() = h.values().iter().sum();
            Some(LevelHistogram::from(levels))
        };
        let want = blocks(port(&file, 2).unwrap());
        for other in [said(|h| Some(h.clone())), said(|_| None), said(all_valid)] {
            assert!(blocks(port(&other, 2).unwrap()) == want);
        }
    }

    /// The hash of the bytes and the rows come from one read, so a file that somebody writes meanwhile is found out
    #[test]
    fn a_file_that_changes_is_refused() {
        let input = Counting {
            changes: true,
            ..Counting::new(&parquet_of(&table(100), 50))
        };
        let e = port(&input, 1).unwrap_err().to_string();
        assert!(e.contains("changed while it was read"), "{e}");
    }

    /// A damaged footer is an error, not a panic of the library
    #[test]
    fn places_below_zero_are_refused() {
        let file = parquet_of(&table(100), 50);
        let damaged = with_groups(&file, |groups| {
            let group = |g: RowGroupMetaData| {
                let mut columns = g.columns().to_vec();
                let c = columns
                    .remove(0)
                    .into_builder()
                    .set_total_compressed_size(-5);
                columns.insert(0, c.build().unwrap());
                g.into_builder().set_column_metadata(columns).build()
            };
            groups.into_iter().map(|g| group(g).unwrap()).collect()
        });
        let e = port(&damaged, 1).unwrap_err().to_string();
        assert!(e.contains("a negative place or size"), "{e}");
    }

    /// Work spread over threads comes back in order, and an error ends it: what is behind it is not waited for
    #[test]
    fn work_on_threads_keeps_its_order() {
        for threads in 1..6 {
            let run = |bad: u32| {
                std::thread::scope(|s| {
                    let spare = Spare::of(threads);
                    let items: Stream<u32> = Box::new((0..100).map(Ok));
                    let work = move |x| match x == bad {
                        true => Err(Error::custom(format!("item {x}"))),
                        false => Ok(x * 2),
                    };
                    let out = spare.spread(s, 3, spare.ahead(s, items), work);
                    out.collect::<Result<Vec<_>>>()
                })
            };
            assert_eq!(run(100).unwrap(), Vec::from_iter((0..100).map(|x| x * 2)));
            assert!(run(37).unwrap_err().to_string().contains("item 37"));
        }
    }

    fn cut<'a>(batch: &RecordBatch, sizes: &[usize]) -> Stream<'a, Step<&'static str>> {
        let (mut at, mut out) = (0, Vec::new());
        for n in sizes {
            out.push(Ok(Step::Rows(batch.slice(at, *n))));
            at += n;
        }
        out.push(Ok(Step::End("end")));
        Box::new(out.into_iter())
    }

    #[test]
    fn a_comparison_names_the_first_difference() {
        let batch = table(100);
        let run = |other: &RecordBatch, a: &[usize], b: &[usize]| {
            Compared::new(&batch.schema()).run(cut(&batch, a), cut(other, b))
        };
        let (rows, a, b) = run(&batch, &[100], &[0, 1, 30, 0, 69]).unwrap();
        assert_eq!((rows, a, b), (100, "end", "end"));
        for (a, b, says) in [
            (&[100][..], &[99][..], "the source has only 99 rows"),
            (&[3, 4], &[100], "the restored table has only 7 rows"),
            (&[], &[1], "the restored table has only 0 rows"),
        ] {
            let e = run(&batch, a, b).unwrap_err().to_string();
            assert!(e.contains(says), "{e}");
        }
        // one item of one list
        let mut lists: Vec<_> = (0..100).map(|i| Some(vec![Some(i)])).collect();
        let list = |l: &[Option<Vec<Option<i64>>>]| {
            let l = ListArray::from_iter_primitive::<Int64Type, _, _>(l.iter().cloned());
            RecordBatch::try_from_iter([("l", Arc::new(l) as ArrayRef)]).unwrap()
        };
        let one = list(&lists);
        lists[77] = Some(vec![Some(-1)]);
        let other = list(&lists);
        let sizes = (&[50, 50][..], &[33, 33, 34][..]);
        let compared = Compared::new(&one.schema()).run(cut(&one, sizes.0), cut(&other, sizes.1));
        let e = compared.unwrap_err().to_string();
        assert!(e.contains("column 'l' differs in row 77"), "{e}");
    }

    /// The same bytes cut into other texts are another column, which Arrow's comparison of texts without nulls passes
    #[test]
    fn a_text_that_ends_elsewhere_differs() {
        let of = |texts: &[&str], binary: bool| {
            let bytes = texts.iter().map(|t| t.as_bytes());
            let a: ArrayRef = match binary {
                true => Arc::new(arrow_array::LargeBinaryArray::from_iter_values(bytes)),
                false => Arc::new(arrow_array::LargeStringArray::from(texts.to_vec())),
            };
            RecordBatch::try_from_iter([("s", a)]).unwrap()
        };
        for binary in [false, true] {
            let a = of(&["x", "AB", "C", "DE"], binary);
            let b = of(&["x", "A", "BCD", "E"], binary);
            assert!(a == b, "Arrow tells them apart now: same_values has no use");
            let run = |b| Compared::new(&a.schema()).run(cut(&a, &[4]), cut(b, &[4]));
            assert_eq!(run(&a).unwrap().0, 4);
            let e = run(&b).unwrap_err().to_string();
            assert!(e.contains("column 's' differs in row 1"), "{e}");
        }
    }

    /// A dictionary's order flag is not part of Arrow's comparison of fields
    #[test]
    fn schemas_with_another_dictionary_order_differ() {
        let of = |ordered| {
            let words = DataType::Dictionary(Box::new(DataType::Int32), Box::new(DataType::Utf8));
            #[allow(deprecated)]
            let f = Field::new_dict("w", words, true, 0, ordered);
            Schema::new(vec![f])
        };
        assert!(of(true) == of(false) && !same_schema(&of(true), &of(false)));
        assert!(same_schema(&of(true), &of(true)));
    }
}
