//! List columns of a Parquet source in the format's own terms (docs/SPEC.md 1.2): the rows of the source are parent
//! rows and the items of its lists are child rows, side by side in one group, or in the two groups of a book's sides
//! when the caller pairs the lists ([`LevelColumn`]).
//!
//! A group has as many child rows for a parent row as its longest list has items; the rows a shorter list does not
//! have are null in its columns. So the items of a list are its rows before the first null, unless the list holds
//! nulls of its own: then a parent column says how long it is ([`List::length`]).

use std::collections::HashSet;
use std::sync::Arc;

use arrow_array::cast::AsArray;
use arrow_array::types::Int64Type;
use arrow_array::{
    make_array, Array, ArrayRef, BooleanArray, Int64Array, LargeListArray, NullArray, StructArray,
};
use arrow_buffer::{NullBuffer, OffsetBuffer};
use arrow_data::transform::MutableArrayData;
use arrow_schema::{DataType, Field, FieldRef, Schema};

use super::parquet_io::{short_name, wide_type};
use super::{read_bytes, read_u8, read_uv, write_bytes, write_uv, LevelColumn};
use crate::error::{Error, Result};
use crate::ffi::AURA_MAX_NAME;

/// What the lists of a column hold, seen on every row of the source.
pub(super) const NULL_LISTS: u8 = 1;
pub(super) const NULL_ITEMS: u8 = 2;
pub(super) const NULL_STRUCTS: u8 = 4;

/// The item field of a list column.
pub(super) fn item_of(dt: &DataType) -> Option<&FieldRef> {
    match dt {
        DataType::List(f) | DataType::LargeList(f) => Some(f),
        _ => None,
    }
}

/// The columns a list's items are stored as: the item itself, or the fields of a struct.
fn leaves(list: &Field) -> Vec<(String, &Field)> {
    let item = item_of(list.data_type()).expect("a list column");
    match item.data_type() {
        DataType::Struct(fields) => fields
            .iter()
            .map(|f| (format!("{}.{}", list.name(), f.name()), &**f))
            .collect(),
        _ => vec![(list.name().clone(), item)],
    }
}

/// The nulls of a wide list array, as the bits above.
pub(super) fn facts(a: &ArrayRef) -> u8 {
    let Some(list) = a.as_list_opt::<i64>() else {
        return 0;
    };
    let items = list.values();
    let mut seen = if list.null_count() > 0 { NULL_LISTS } else { 0 };
    let null_items = match items.as_struct_opt() {
        Some(s) => {
            if s.null_count() > 0 {
                seen |= NULL_STRUCTS;
            }
            s.columns().iter().any(|c| c.logical_null_count() > 0)
        }
        None => items.logical_null_count() > 0,
    };
    if null_items {
        seen |= NULL_ITEMS;
    }
    seen
}

/// How one list column of the source is stored.
#[derive(Debug, PartialEq)]
pub(super) struct List {
    /// The column in the source's schema.
    column: usize,
    group: usize,
    /// The parent column with the number of items (null: a null list) of a list that holds nulls.
    length: Option<String>,
    /// The child column that is false for the struct items that are null.
    valid: Option<String>,
    /// The child columns of the item, one for each field of a struct.
    items: Vec<String>,
}

/// How the columns of a source with lists are stored.
#[derive(Debug, PartialEq)]
pub(super) struct Layout {
    groups: usize,
    lists: Vec<List>,
}

/// A child column: its name and, per group, the list (index in [`Layout::lists`]) and the leaf it comes from.
struct Child<'a> {
    name: &'a str,
    from: Vec<Option<(usize, Leaf)>>,
}

#[derive(Clone, Copy, PartialEq)]
enum Leaf {
    Item(usize),
    Valid,
}

/// Names not used yet, cut to what the format takes.
struct Names(HashSet<String>);

impl Names {
    fn free(&mut self, base: &str) -> String {
        let mut end = String::new();
        for k in 2.. {
            let mut cut = base.len().min(AURA_MAX_NAME - 1 - end.len());
            while !base.is_char_boundary(cut) {
                cut -= 1;
            }
            let name = format!("{}{end}", &base[..cut]);
            if self.0.insert(name.clone()) {
                return name;
            }
            end = format!("_{k}");
        }
        unreachable!()
    }
}

impl Layout {
    /// The layout of a source, `None` without a list column. `facts` are [`facts`] of its columns.
    pub(super) fn new(
        schema: &Schema,
        levels: &[LevelColumn],
        book: bool,
        facts: &[u8],
    ) -> Result<Option<Self>> {
        let of_lists = schema.fields().iter().enumerate();
        let of_lists = of_lists.filter(|(_, f)| item_of(f.data_type()).is_some());
        let of_lists: Vec<_> = of_lists.map(|(c, f)| (c, leaves(f))).collect();
        if of_lists.is_empty() {
            return match levels.first() {
                None => Ok(None),
                Some(l) => Err(Error::custom(format!(
                    "level column '{}': the source has no list columns",
                    l.name
                ))),
            };
        }
        if book && levels.is_empty() {
            return Err(Error::custom(
                "an order book of list columns needs its two sides: say for every list which level column it is \
                 (--level NAME=BIDS,ASKS)",
            ));
        }
        let parents = schema.fields().iter();
        let parents = parents.filter(|f| item_of(f.data_type()).is_none());
        let mut names = Names(parents.map(|f| short_name(f.name())).collect());

        // the side and the child column of every leaf
        let mut place: Vec<Vec<Option<(usize, String)>>> = of_lists
            .iter()
            .map(|(_, leaves)| vec![None; leaves.len()])
            .collect();
        for l in levels {
            let name = names.free(&l.name);
            if name != l.name {
                return Err(Error::custom(format!(
                    "level column '{}': the name is taken by another column or longer than {} bytes",
                    l.name,
                    AURA_MAX_NAME - 1
                )));
            }
            let mut types = Vec::new();
            for (group, want) in [&l.bids, &l.asks].into_iter().enumerate() {
                let mut found = of_lists.iter().enumerate().flat_map(|(i, (_, leaves))| {
                    leaves.iter().enumerate().map(move |(j, l)| (i, j, l))
                });
                let (i, j, (_, field)) =
                    found.find(|(_, _, (n, _))| n == want).ok_or_else(|| {
                        let all = of_lists.iter().flat_map(|(_, l)| l);
                        Error::custom(format!(
                            "level column '{}': the source has no list '{want}' (its lists: {})",
                            l.name,
                            all.map(|(n, _)| n.as_str()).collect::<Vec<_>>().join(", ")
                        ))
                    })?;
                if place[i][j].is_some() || place[i].iter().flatten().any(|(g, _)| *g != group) {
                    return Err(Error::custom(format!(
                        "level column '{}': list '{want}' already has a side or a level column",
                        l.name
                    )));
                }
                place[i][j] = Some((group, name.clone()));
                types.push(field.data_type());
            }
            if types[0] != types[1] {
                return Err(Error::custom(format!(
                    "level column '{}': '{}' is {} and '{}' is {}; the two sides must have one type",
                    l.name, l.bids, types[0], l.asks, types[1]
                )));
            }
        }
        let mut lists = Vec::new();
        for ((column, leaves), place) in of_lists.iter().zip(place) {
            let list = schema.field(*column).name();
            let mut items = Vec::new();
            let mut group = 0;
            for ((leaf, _), place) in leaves.iter().zip(place) {
                items.push(match place {
                    Some((g, name)) => {
                        group = g;
                        name
                    }
                    None if levels.is_empty() => names.free(leaf),
                    None => {
                        return Err(Error::custom(format!(
                        "list '{leaf}' has no side: with --level every list of the source needs one"
                    )))
                    }
                });
            }
            if items.is_empty() {
                return Err(Error::custom(format!(
                    "column '{list}': a list of a struct without fields cannot be stored"
                )));
            }
            let seen = facts.get(*column).copied().unwrap_or(0);
            lists.push(List {
                column: *column,
                group,
                length: (seen != 0).then(|| names.free(&format!("{list}.length"))),
                valid: (seen & NULL_STRUCTS != 0).then(|| names.free(&format!("{list}.valid"))),
                items,
            });
        }
        let groups = if levels.is_empty() { 1 } else { 2 };
        Ok(Some(Self { groups, lists }))
    }

    pub(super) fn groups(&self) -> usize {
        self.groups
    }

    /// The list stored of column `c` of the source.
    fn list(&self, c: usize) -> Option<(usize, &List)> {
        let mut lists = self.lists.iter().enumerate();
        lists.find(|(_, l)| l.column == c)
    }

    /// The parent columns of the file for these columns of the source, with the type of their values.
    pub(super) fn parents(&self, schema: &Schema, columns: &[usize]) -> Vec<(String, DataType)> {
        let plain = columns.iter().filter(|c| self.list(**c).is_none());
        let plain = plain.map(|c| schema.field(*c));
        let plain = plain.map(|f| (short_name(f.name()), f.data_type().clone()));
        let lists = columns.iter().filter_map(|c| self.list(*c));
        let lengths = lists.filter_map(|(_, l)| l.length.clone());
        plain.chain(lengths.map(|n| (n, DataType::Int64))).collect()
    }

    /// The child columns of the file for these columns of the source, with the type of their values.
    pub(super) fn children(&self, schema: &Schema, columns: &[usize]) -> Vec<(String, DataType)> {
        self.child_columns(columns)
            .iter()
            .map(|child| {
                let (list, leaf) = child.from.iter().flatten().next().expect("a source");
                let leaves = leaves(schema.field(self.lists[*list].column));
                let dt = match leaf {
                    Leaf::Item(k) => leaves[*k].1.data_type().clone(),
                    Leaf::Valid => DataType::Boolean,
                };
                (child.name.to_string(), dt)
            })
            .collect()
    }

    fn child_columns(&self, columns: &[usize]) -> Vec<Child<'_>> {
        let mut out: Vec<Child<'_>> = Vec::new();
        for (i, l) in columns.iter().filter_map(|c| self.list(*c)) {
            let items = l.items.iter().enumerate();
            let items = items.map(|(k, n)| (n, Leaf::Item(k)));
            for (name, leaf) in items.chain(l.valid.iter().map(|n| (n, Leaf::Valid))) {
                let at = out.iter().position(|c| c.name == name);
                let at = at.unwrap_or_else(|| {
                    out.push(Child {
                        name,
                        from: vec![None; self.groups],
                    });
                    out.len() - 1
                });
                out[at].from[l.group] = Some((i, leaf));
            }
        }
        out
    }

    /// A batch of the source (wide types, every column) as the arrays of [`Layout::parents`], the child rows of every
    /// parent row per group, and the arrays of [`Layout::children`].
    #[allow(clippy::type_complexity)]
    pub(super) fn split(
        &self,
        columns: &[ArrayRef],
    ) -> Result<(Vec<ArrayRef>, Vec<Vec<i64>>, Vec<ArrayRef>)> {
        let rows = columns.first().map_or(0, |c| c.len());
        let all: Vec<usize> = (0..columns.len()).collect();
        let lists: Vec<&LargeListArray> = self
            .lists
            .iter()
            .map(|l| columns[l.column].as_list::<i64>())
            .collect();
        // a null list may point at items: it has none
        let len = |a: &LargeListArray, m: usize| match a.is_null(m) {
            true => 0,
            false => a.value_offsets()[m + 1] - a.value_offsets()[m],
        };
        let mut counts = vec![vec![0i64; rows]; self.groups];
        for (l, a) in self.lists.iter().zip(&lists) {
            for (m, n) in counts[l.group].iter_mut().enumerate() {
                *n = (*n).max(len(a, m));
            }
        }
        let total = counts.iter().flatten().sum::<i64>() as usize;

        let plain = all.iter().filter(|c| self.list(**c).is_none());
        let mut parents: Vec<ArrayRef> = plain.map(|c| columns[*c].clone()).collect();
        for (l, a) in self.lists.iter().zip(&lists) {
            if l.length.is_some() {
                let n = (0..rows).map(|m| a.is_valid(m).then(|| len(a, m)));
                parents.push(Arc::new(n.collect::<Int64Array>()));
            }
        }
        let mut children = Vec::new();
        for child in self.child_columns(&all) {
            let (mut sources, mut items) = (Vec::new(), Vec::new());
            for (group, from) in child.from.iter().enumerate() {
                let Some((i, leaf)) = *from else { continue };
                let values = lists[i].values();
                items.push(match (leaf, values.as_struct_opt()) {
                    (Leaf::Item(k), Some(s)) => s.column(k).clone(),
                    (Leaf::Item(_), None) => values.clone(),
                    (Leaf::Valid, _) => {
                        let valid = (0..values.len()).map(|i| Some(values.is_valid(i)));
                        Arc::new(valid.collect::<BooleanArray>())
                    }
                });
                sources.push((group, lists[i]));
            }
            children.push(gather(&items, total, |runs| {
                for m in 0..rows {
                    let mut group = 0;
                    for (k, (g, list)) in sources.iter().enumerate() {
                        runs.nulls((group..*g).map(|g| counts[g][m] as usize).sum());
                        let (at, n) = (list.value_offsets()[m] as usize, len(list, m) as usize);
                        runs.copy(k, at, at + n);
                        runs.nulls(counts[*g][m] as usize - n);
                        group = g + 1;
                    }
                    runs.nulls(counts[group..].iter().map(|c| c[m] as usize).sum());
                }
            }));
        }
        Ok((parents, counts, children))
    }

    /// The columns of the source back, in wide types, from what [`Layout::split`] made of them.
    pub(super) fn join(
        &self,
        schema: &Schema,
        columns: &[usize],
        parents: &[ArrayRef],
        counts: &[&[i64]],
        children: &[ArrayRef],
    ) -> Result<Vec<ArrayRef>> {
        let parent = self.parents(schema, columns);
        let child = self.child_columns(columns);
        let by_name = |name: &str| {
            let of_parent = parent.iter().position(|(n, _)| n == name);
            let of_child = || child.iter().position(|c| c.name == name);
            of_parent
                .map(|k| &parents[k])
                .or_else(|| of_child().map(|k| &children[k]))
                .expect("a column of the layout")
        };
        let columns = columns.iter().map(|&c| {
            let field = schema.field(c);
            match self.list(c) {
                None => Ok(by_name(&short_name(field.name())).clone()),
                Some((_, l)) => l.join(field, counts, by_name),
            }
        });
        columns.collect()
    }

    /// After the schema in the recipe of `source.revert` (docs/port-revert.md, kind 6).
    pub(super) fn encode(&self, out: &mut Vec<u8>) {
        write_uv(out, self.lists.len() as u64);
        out.push(self.groups as u8);
        for l in &self.lists {
            out.push(l.group as u8);
            write_bytes(out, l.length.as_deref().unwrap_or("").as_bytes());
            write_bytes(out, l.valid.as_deref().unwrap_or("").as_bytes());
            write_uv(out, l.items.len() as u64);
            for n in &l.items {
                write_bytes(out, n.as_bytes());
            }
        }
    }

    /// The layout after the schema in `recipe`; the recipe is a claim, like every byte of the file.
    pub(super) fn decode(schema: &Schema, recipe: &[u8], pos: &mut usize) -> Result<Option<Self>> {
        let bad =
            |what: &str| Error::custom(format!("the list columns of 'source.revert': {what}"));
        let fields = schema.fields().iter().enumerate();
        let fields: Vec<_> = fields
            .filter(|(_, f)| item_of(f.data_type()).is_some())
            .collect();
        if *pos == recipe.len() && fields.is_empty() {
            return Ok(None);
        }
        if read_uv(recipe, pos)? != fields.len() as u64 {
            return Err(bad("not the saved schema's"));
        }
        let groups = read_u8(recipe, pos)? as usize;
        if !(1..=2).contains(&groups) {
            return Err(bad("one or two groups expected"));
        }
        let name = |pos: &mut usize| -> Result<String> {
            let b = read_bytes(recipe, pos)?.to_vec();
            String::from_utf8(b).map_err(|_| bad("a name that is not UTF-8"))
        };
        let maybe = |s: String| (!s.is_empty()).then_some(s);
        let mut lists: Vec<List> = Vec::new();
        for (column, field) in fields {
            let group = read_u8(recipe, pos)? as usize;
            let length = maybe(name(pos)?);
            let valid = maybe(name(pos)?);
            let n = read_uv(recipe, pos)?;
            if group >= groups || n == 0 || n != leaves(field).len() as u64 {
                return Err(bad("not the saved schema's"));
            }
            lists.push(List {
                column,
                group,
                length,
                valid,
                items: (0..n).map(|_| name(pos)).collect::<Result<_>>()?,
            });
        }
        let layout = Self { groups, lists };
        // one name is one column: once per group among the children, once among the parents
        let all: Vec<usize> = (0..schema.fields().len()).collect();
        let parents = layout.parents(schema, &all);
        let children = layout.child_columns(&all);
        let mut seen = HashSet::new();
        let names = parents.iter().map(|(n, _)| n.as_str());
        let names = names.chain(children.iter().map(|c| c.name));
        let leaves = layout.lists.iter();
        let leaves: usize = leaves
            .map(|l| l.items.len() + usize::from(l.valid.is_some()))
            .sum();
        let placed: usize = children
            .iter()
            .map(|c| c.from.iter().flatten().count())
            .sum();
        if !names.into_iter().all(|n| seen.insert(n)) || leaves != placed || *pos != recipe.len() {
            return Err(bad("columns named twice"));
        }
        Ok(Some(layout))
    }
}

impl List {
    /// The list column `field` in its wide type.
    fn join<'a>(
        &self,
        field: &Field,
        counts: &[&[i64]],
        by_name: impl Fn(&str) -> &'a ArrayRef,
    ) -> Result<ArrayRef> {
        let damaged = |what: &str| Error::custom(format!("column '{}': {what}", field.name()));
        let items: Vec<&ArrayRef> = self.items.iter().map(|n| by_name(n)).collect();
        // logical: a column of type null is null on every row
        let nulls: Vec<_> = items.iter().map(|a| a.logical_nulls()).collect();
        let null = |k: usize, i: usize| nulls[k].as_ref().is_some_and(|n| n.is_null(i));
        let rows = counts[0].len();
        let lengths = self.length.as_deref().map(&by_name);
        let lengths = lengths.map(|a| a.as_primitive::<Int64Type>());
        let own = counts[self.group];
        let (mut offsets, mut starts) = (Vec::with_capacity(rows + 1), Vec::with_capacity(rows));
        offsets.push(0i64);
        let mut at = 0usize; // the child row a parent row's group starts at
        let mut end = 0i64;
        for m in 0..rows {
            let before: i64 = counts[..self.group].iter().map(|c| c[m]).sum();
            let first = at + before as usize;
            let n = match lengths {
                Some(a) if a.is_null(m) => 0,
                Some(a) => a.value(m),
                None => (0..own[m])
                    .find(|i| null(0, first + *i as usize))
                    .unwrap_or(own[m]),
            };
            if n < 0 || n > own[m] {
                return Err(damaged("a length beyond the rows of its items"));
            }
            starts.push(first);
            end += n;
            offsets.push(end);
            at += counts.iter().map(|c| c[m] as usize).sum::<usize>();
        }
        let len = |m: usize| (offsets[m + 1] - offsets[m]) as usize;
        let take = |a: &ArrayRef| {
            gather(std::slice::from_ref(a), end as usize, |runs| {
                for (m, first) in starts.iter().enumerate() {
                    runs.copy(0, *first, first + len(m));
                }
            })
        };
        let bad = |e| damaged(&format!("its items do not make the saved type: {e}"));
        let DataType::LargeList(item) = wide_type(field.data_type()) else {
            unreachable!("a wide list")
        };
        // the rows after a list are not its items: a value there would be lost
        for (m, first) in starts.iter().enumerate() {
            let mut rest = first + len(m)..first + own[m] as usize;
            if !rest.all(|i| (0..items.len()).all(|k| null(k, i))) {
                return Err(damaged("a value after the end of a list"));
            }
        }
        let columns: Vec<ArrayRef> = items.iter().map(|a| take(a)).collect();
        let values: ArrayRef = match item.data_type() {
            DataType::Struct(fields) => {
                let valid = self.valid.as_deref().map(|n| take(by_name(n)));
                let nulls = valid.map(|v| NullBuffer::new(v.as_boolean().values().clone()));
                let s = StructArray::try_new(fields.clone(), columns, nulls).map_err(bad)?;
                Arc::new(s)
            }
            _ => columns.into_iter().next().expect("one item column"),
        };
        let nulls = lengths.and_then(|a| a.nulls().cloned());
        let offsets = OffsetBuffer::new(offsets.into());
        let list = LargeListArray::try_new(item, offsets, values, nulls).map_err(bad)?;
        Ok(Arc::new(list))
    }
}

/// The runs of rows [`gather`] puts together, a run that goes on from the one before added to it.
struct Runs<'a> {
    out: MutableArrayData<'a>,
    /// The run not copied yet: source, start, end.
    run: (usize, usize, usize),
}

impl Runs<'_> {
    fn copy(&mut self, source: usize, start: usize, end: usize) {
        if start == end {
            return;
        }
        if self.run.0 == source && self.run.2 == start {
            self.run.2 = end;
            return;
        }
        self.flush();
        self.run = (source, start, end);
    }

    fn nulls(&mut self, n: usize) {
        if n > 0 {
            self.flush();
            self.out.extend_nulls(n);
        }
    }

    fn flush(&mut self) {
        let (source, start, end) = self.run;
        if start < end {
            self.out.extend(source, start, end);
        }
        self.run = (source, end, end);
    }
}

/// An array of `rows` rows put together from runs of `sources` and of nulls.
fn gather(sources: &[ArrayRef], rows: usize, fill: impl FnOnce(&mut Runs<'_>)) -> ArrayRef {
    if sources[0].data_type() == &DataType::Null {
        return Arc::new(NullArray::new(rows));
    }
    let data: Vec<_> = sources.iter().map(|a| a.to_data()).collect();
    let mut runs = Runs {
        out: MutableArrayData::new(data.iter().collect(), true, rows),
        run: (0, 0, 0),
    };
    fill(&mut runs);
    runs.flush();
    make_array(runs.out.freeze())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn schema() -> Schema {
        let list = |name: &str, item: DataType| {
            let item = Arc::new(Field::new("item", item, true));
            Field::new(name, DataType::List(item), true)
        };
        let two = vec![
            Field::new("x", DataType::Int64, true),
            Field::new("y", DataType::Utf8, true),
        ];
        Schema::new(vec![
            Field::new("id", DataType::Int64, true),
            list("a", DataType::Int64),
            list("s", DataType::Struct(two.into())),
        ])
    }

    /// The recipe is read from a file nobody vouches for
    #[test]
    fn a_damaged_layout_is_an_error() {
        let schema = schema();
        let facts = [0, NULL_LISTS, NULL_STRUCTS];
        let layout = Layout::new(&schema, &[], false, &facts).unwrap().unwrap();
        let mut recipe = Vec::new();
        layout.encode(&mut recipe);
        let read = |recipe: &[u8]| Layout::decode(&schema, recipe, &mut 0);
        assert_eq!(read(&recipe).unwrap(), Some(layout));
        for cut in 0..recipe.len() {
            assert!(read(&recipe[..cut]).is_err(), "cut at {cut}");
        }
        assert!(read(&[&recipe[..], b"x"].concat()).is_err());
        for at in 0..recipe.len() {
            for bit in 0..8 {
                let mut damaged = recipe.clone();
                damaged[at] ^= 1 << bit;
                let _ = read(&damaged); // another name at most, never a panic
            }
        }
        let twice = |l: &mut Layout| l.lists[1].items[1] = l.lists[0].items[0].clone();
        let mut l = Layout::new(&schema, &[], false, &facts).unwrap().unwrap();
        twice(&mut l);
        recipe.clear();
        l.encode(&mut recipe);
        assert!(read(&recipe).is_err());
    }

    #[test]
    fn rows_that_do_not_make_the_lists_are_an_error() {
        let schema = schema();
        let layout = Layout::new(&schema, &[], false, &[0, 0, 0]);
        let layout = layout.unwrap().unwrap();
        let join = |items: Vec<Option<i64>>| {
            let items: ArrayRef = Arc::new(Int64Array::from(items));
            layout.join(&schema, &[1], &[], &[&[2, 1]], &[items])
        };
        let ok = join(vec![Some(1), None, Some(3)]).unwrap();
        assert_eq!(ok[0].as_list::<i64>().value_offsets(), [0, 1, 2]);
        assert!(join(vec![None, Some(2), Some(3)]).is_err());

        let layout = Layout::new(&schema, &[], false, &[0, NULL_ITEMS, 0]);
        let layout = layout.unwrap().unwrap();
        let join = |lengths: Vec<Option<i64>>| {
            let lengths: ArrayRef = Arc::new(Int64Array::from(lengths));
            let items: ArrayRef = Arc::new(Int64Array::from(vec![Some(1), None, None]));
            layout.join(&schema, &[1], &[lengths], &[&[2, 1]], &[items])
        };
        assert!(join(vec![Some(2), None]).is_ok());
        for bad in [
            vec![Some(3), None],
            vec![Some(-1), None],
            vec![Some(0), None],
        ] {
            assert!(join(bad).is_err());
        }
    }
}
