//! The reference files of `tests/reference/` (see its README.md), through the Rust crate: (a) writing each case's
//! input with its call gives the committed `.aura` file byte for byte; (b) reading the committed file gives the
//! committed expected tables, replay arrays and books; (c) the refused files are refused with their error.
//!
//! The cases are read from `tests/reference/index.txt`, the line form of `manifest.json` (the crate has no JSON
//! parser). The typed writer and `aura_read` are called through `aura::ffi`, because the safe API's `Column` has no
//! variant for most logical types (int8, float32, decimals, timestamps with a zone, UUIDs, ...): the reference
//! inputs are Arrow-layout buffers, which is what `AuraArrayIn` takes. The replay arrays and the refusals go through
//! the safe API (`File::replay`, `File::from_bytes`, `ReadBuilder::finish`).

use std::ffi::{c_char, c_void, CStr, CString};
use std::path::PathBuf;
use std::ptr;

use aura::ffi;
use aura::{ErrorKind, File, Indexes, Sizes};

const REGENERATE: &str =
    "if the format or the writer's choices changed on purpose, regenerate with \
tools/make_reference.py and commit (a format change also bumps AURA_VERSION and updates docs/SPEC.md); \
if not, this is a bug";

/// `tests/reference/`, or the folder `AURA_REFERENCE_DIR` names (a changed copy, to see a check fail)
fn folder() -> PathBuf {
    match std::env::var_os("AURA_REFERENCE_DIR") {
        Some(p) => PathBuf::from(p),
        None => PathBuf::from(env!("CARGO_MANIFEST_DIR"))
            .join("tests")
            .join("reference"),
    }
}

fn file(path: &str) -> Vec<u8> {
    std::fs::read(folder().join(path)).unwrap_or_else(|e| panic!("tests/reference/{path}: {e}"))
}

fn unhex(s: &str) -> Option<Vec<u8>> {
    match s {
        "-" => None,
        "=" => Some(Vec::new()),
        _ => Some(
            (0..s.len())
                .step_by(2)
                .map(|i| u8::from_str_radix(&s[i..i + 2], 16).unwrap())
                .collect(),
        ),
    }
}

fn range(a: &str, b: &str) -> Option<(usize, usize)> {
    if a == "-" {
        None
    } else {
        Some((a.parse().unwrap(), b.parse().unwrap()))
    }
}

#[derive(Debug, Clone)]
struct Col {
    name: Vec<u8>,
    ty: String,
    unit: String,
    hold: String,
    index_type: String,
    ordered: u8,
    width: u8,
    precision: u8,
    scale: u8,
    fixed_width: u32,
    tz: Option<Vec<u8>>,
    null_count: i64,
    values: Option<(usize, usize)>,
    validity: Option<(usize, usize)>,
    offsets: Option<(usize, usize)>,
    offset_width: usize,
}

#[derive(Debug, Clone)]
struct Table {
    blob: String,
    rows: usize,
    cols: Vec<Col>,
}

#[derive(Debug)]
struct Rel {
    kind: u8,
    code: u8,
    column: Option<Vec<u8>>,
    ref_a: Option<Vec<u8>>,
    ref_b: Option<Vec<u8>>,
    values: Vec<(String, String)>,
}

#[derive(Debug)]
enum ReadArgs {
    Window((String, String), (String, String)),
    Rows(Vec<u64>),
}

/// A replay array of a block: name, NumPy dtype, offset and length in the book's blob
type Array = (String, String, usize, usize);

#[derive(Debug, Default)]
struct Book {
    blob: String,
    group_rows: (usize, usize),
    values: Vec<String>,
    top: Vec<(String, usize, usize)>,
    fin: Vec<(String, usize, usize)>,
    blocks: Vec<([usize; 4], Vec<Array>)>,
}

#[derive(Debug)]
struct Case {
    name: String,
    flags: u32,
    block_rows: u32,
    profile: u8,
    plan: Option<String>,
    description: Option<Vec<u8>>,
    meta: Vec<(Vec<u8>, Vec<u8>)>,
    rels: Vec<Rel>,
    input: Table,
    aura: String,
    expected: Option<Table>,
    reads: Vec<(ReadArgs, Table)>,
    book: Option<Book>,
}

struct Refused {
    file: String,
    error: String,
    stage: String,
}

fn parse_index() -> (Vec<Case>, Vec<Refused>) {
    let text = String::from_utf8(file("index.txt")).unwrap();
    let lines: Vec<Vec<&str>> = text
        .lines()
        .filter(|l| !l.starts_with('#') && !l.is_empty())
        .map(|l| l.split(' ').collect())
        .collect();
    let mut cases = Vec::new();
    let mut refused = Vec::new();
    let mut i = 0;
    let table = |i: &mut usize, w: &[&str]| -> Table {
        let n: usize = w[3].parse().unwrap();
        let mut cols = Vec::new();
        for k in 0..n {
            let c = &lines[*i + 1 + k];
            assert_eq!(c[0], "col");
            cols.push(Col {
                name: unhex(c[1]).unwrap(),
                ty: c[2].to_string(),
                unit: c[3].to_string(),
                hold: c[4].to_string(),
                index_type: c[5].to_string(),
                ordered: c[6].parse().unwrap(),
                width: c[7].parse().unwrap(),
                precision: c[8].parse().unwrap(),
                scale: c[9].parse().unwrap(),
                fixed_width: c[10].parse().unwrap(),
                tz: unhex(c[11]),
                null_count: c[12].parse().unwrap(),
                values: range(c[13], c[14]),
                validity: range(c[15], c[16]),
                offsets: range(c[17], c[18]),
                offset_width: c[19].parse().unwrap(),
            });
        }
        *i += n;
        Table {
            blob: w[1].to_string(),
            rows: w[2].parse().unwrap(),
            cols,
        }
    };
    let mut cur: Option<Case> = None;
    let mut pending_read: Option<ReadArgs> = None;
    while i < lines.len() {
        let w = &lines[i];
        match w[0] {
            "case" => {
                cur = Some(Case {
                    name: w[1].to_string(),
                    flags: 0,
                    block_rows: 0,
                    profile: 0,
                    plan: None,
                    description: None,
                    meta: Vec::new(),
                    rels: Vec::new(),
                    input: Table {
                        blob: String::new(),
                        rows: 0,
                        cols: Vec::new(),
                    },
                    aura: String::new(),
                    expected: None,
                    reads: Vec::new(),
                    book: None,
                })
            }
            "options" => {
                let c = cur.as_mut().unwrap();
                c.flags = w[1].parse().unwrap();
                c.block_rows = w[2].parse().unwrap();
                c.profile = w[3].parse().unwrap();
                c.plan = (w[4] != "-").then(|| w[4].to_string());
                c.description = unhex(w[5]);
            }
            "meta" => cur
                .as_mut()
                .unwrap()
                .meta
                .push((unhex(w[1]).unwrap(), unhex(w[2]).unwrap())),
            "rel" => {
                let nv: usize = w[6].parse().unwrap();
                let values = (0..nv)
                    .map(|k| (w[7 + 2 * k].to_string(), w[8 + 2 * k].to_string()))
                    .collect();
                cur.as_mut().unwrap().rels.push(Rel {
                    kind: w[1].parse().unwrap(),
                    code: w[2].parse().unwrap(),
                    column: unhex(w[3]),
                    ref_a: unhex(w[4]),
                    ref_b: unhex(w[5]),
                    values,
                });
            }
            "input" => cur.as_mut().unwrap().input = table(&mut i, w),
            "aura" => cur.as_mut().unwrap().aura = w[1].to_string(),
            "expected" => {
                if w[1] != "input" {
                    cur.as_mut().unwrap().expected = Some(table(&mut i, w));
                }
            }
            "read" => {
                pending_read = Some(if w[1] == "window" {
                    ReadArgs::Window(
                        (w[2].to_string(), w[3].to_string()),
                        (w[4].to_string(), w[5].to_string()),
                    )
                } else {
                    ReadArgs::Rows(w[2..].iter().map(|x| x.parse().unwrap()).collect())
                })
            }
            "readtable" => {
                let t = table(&mut i, w);
                cur.as_mut()
                    .unwrap()
                    .reads
                    .push((pending_read.take().unwrap(), t));
            }
            "book" => {
                cur.as_mut().unwrap().book = Some(Book {
                    blob: w[1].to_string(),
                    ..Default::default()
                })
            }
            "grouprows" => {
                cur.as_mut().unwrap().book.as_mut().unwrap().group_rows =
                    (w[1].parse().unwrap(), w[2].parse().unwrap())
            }
            "values" => {
                cur.as_mut().unwrap().book.as_mut().unwrap().values = w[1..]
                    .iter()
                    .map(|h| String::from_utf8(unhex(h).unwrap()).unwrap())
                    .collect()
            }
            "top" | "final" => {
                let b = cur.as_mut().unwrap().book.as_mut().unwrap();
                let e = (
                    w[1].to_string(),
                    w[2].parse().unwrap(),
                    w[3].parse().unwrap(),
                );
                if w[0] == "top" {
                    b.top.push(e)
                } else {
                    b.fin.push(e)
                }
            }
            "block" => {
                let b = cur.as_mut().unwrap().book.as_mut().unwrap();
                let h = [1, 2, 3, 4].map(|k| w[k].parse().unwrap());
                b.blocks.push((h, Vec::new()));
            }
            "array" => {
                let b = cur.as_mut().unwrap().book.as_mut().unwrap();
                b.blocks.last_mut().unwrap().1.push((
                    w[1].to_string(),
                    w[2].to_string(),
                    w[3].parse().unwrap(),
                    w[4].parse().unwrap(),
                ));
            }
            "end" => cases.push(cur.take().unwrap()),
            "refused" => refused.push(Refused {
                file: w[1].to_string(),
                error: w[2].to_string(),
                stage: w[3].to_string(),
            }),
            other => panic!("index.txt: unknown line {other}"),
        }
        i += 1;
    }
    (cases, refused)
}

// ------------------------------------------------------------------------------------------------ the core's types
const TYPES: [&str; 24] = [
    "null",
    "bool",
    "int8",
    "int16",
    "int32",
    "int64",
    "uint8",
    "uint16",
    "uint32",
    "uint64",
    "float16",
    "float32",
    "float64",
    "decimal",
    "timestamp",
    "date32",
    "date64",
    "time32",
    "time64",
    "duration",
    "string",
    "binary",
    "fixed_binary",
    "uuid",
];

fn type_code(name: &str) -> u8 {
    TYPES.iter().position(|t| *t == name).unwrap() as u8
}

fn logical(c: &Col) -> ffi::AuraLogical {
    let mut l = ffi::AuraLogical::of(type_code(&c.ty));
    l.unit = ["s", "ms", "us", "ns"]
        .iter()
        .position(|u| *u == c.unit)
        .unwrap_or(0) as u8;
    l.hold = match c.hold.as_str() {
        "large" => 1,
        "view" => 2,
        "dict" => 3,
        _ => 0,
    };
    if l.hold == 3 {
        l.dict_index = type_code(&c.index_type);
        l.dict_ordered = c.ordered;
    }
    l.dec_width = c.width;
    l.dec_precision = c.precision;
    l.dec_scale = c.scale;
    l.fixed_width = c.fixed_width;
    if let Some(tz) = &c.tz {
        for (k, b) in tz.iter().enumerate() {
            l.tz[k] = *b as c_char;
        }
    }
    l
}

/// Bytes per row of a fixed-width type (0: null, bool, text)
fn width(c: &Col) -> usize {
    match c.ty.as_str() {
        "int8" | "uint8" => 1,
        "int16" | "uint16" | "float16" => 2,
        "int32" | "uint32" | "float32" | "date32" | "time32" => 4,
        "int64" | "uint64" | "float64" | "date64" | "time64" | "timestamp" | "duration" => 8,
        "decimal" => c.width as usize,
        "fixed_binary" => c.fixed_width as usize,
        "uuid" => 16,
        _ => 0,
    }
}

fn part(blob: &[u8], r: Option<(usize, usize)>) -> Option<&[u8]> {
    r.map(|(o, n)| &blob[o..o + n])
}

// ------------------------------------------------------------------------------------------------ (a) writing
fn write_case(c: &Case) -> Result<Vec<u8>, String> {
    let blob = file(&c.input.blob);
    let names: Vec<CString> = c
        .input
        .cols
        .iter()
        .map(|k| CString::new(k.name.clone()).unwrap())
        .collect();
    let specs: Vec<ffi::AuraColumnSpec> = c
        .input
        .cols
        .iter()
        .zip(&names)
        .map(|(k, n)| ffi::AuraColumnSpec {
            name: n.as_ptr(),
            type_: logical(k),
        })
        .collect();
    let arrays: Vec<ffi::AuraArrayIn> = c
        .input
        .cols
        .iter()
        .map(|k| {
            let ptr_of = |r: Option<(usize, usize)>| {
                part(&blob, r).map_or(ptr::null(), |s| s.as_ptr() as *const c_void)
            };
            ffi::AuraArrayIn {
                values: if k.ty == "null" {
                    ptr::null()
                } else {
                    ptr_of(k.values)
                },
                offsets: ptr_of(k.offsets),
                validity: ptr_of(k.validity) as *const u8,
                offset: 0,
                flags: if k.offset_width == 8 { 0x04 } else { 0 }, // AURA_IN_OFFSETS64
                dict_offsets: ptr::null(),
                dict_bytes: ptr::null(),
                dict_len: 0,
            }
        })
        .collect();
    let meta_keys: Vec<CString> = c
        .meta
        .iter()
        .map(|(k, _)| CString::new(k.clone()).unwrap())
        .collect();
    let meta: Vec<ffi::AuraMeta> = c
        .meta
        .iter()
        .zip(&meta_keys)
        .map(|((_, v), k)| ffi::AuraMeta {
            key: k.as_ptr(),
            value: v.as_ptr(),
            value_len: v.len() as u32,
        })
        .collect();
    let cstr = |b: &Option<Vec<u8>>| b.as_ref().map(|x| CString::new(x.clone()).unwrap());
    let rel_names: Vec<[Option<CString>; 3]> = c
        .rels
        .iter()
        .map(|r| [cstr(&r.column), cstr(&r.ref_a), cstr(&r.ref_b)])
        .collect();
    let texts: Vec<Vec<Vec<u8>>> = c
        .rels
        .iter()
        .map(|r| {
            r.values
                .iter()
                .map(|(k, v)| {
                    if k == "text" {
                        unhex(v).unwrap()
                    } else {
                        Vec::new()
                    }
                })
                .collect()
        })
        .collect();
    let values: Vec<Vec<ffi::AuraValue>> = c
        .rels
        .iter()
        .zip(&texts)
        .map(|(r, t)| {
            r.values
                .iter()
                .zip(t)
                .map(|((k, v), tb)| {
                    let mut a = ffi::AuraValue {
                        kind: 0,
                        nanos: 0,
                        i: 0,
                        u: 0,
                        f: 0.0,
                        text: ptr::null(),
                        len: 0,
                    };
                    match k.as_str() {
                        "text" => {
                            a.kind = ffi::AURA_V_TEXT;
                            a.text = tb.as_ptr() as *const c_char;
                            a.len = tb.len() as i64;
                        }
                        "bool" => {
                            a.kind = ffi::AURA_V_BOOL;
                            a.i = v.parse().unwrap();
                        }
                        _ => {
                            a.kind = ffi::AURA_V_INT;
                            a.i = v.parse().unwrap();
                        }
                    }
                    a
                })
                .collect()
        })
        .collect();
    let opt_ptr = |x: &Option<CString>| x.as_ref().map_or(ptr::null(), |s| s.as_ptr());
    let rels: Vec<ffi::AuraRelation> = c
        .rels
        .iter()
        .zip(&rel_names)
        .zip(&values)
        .map(|((r, n), v)| ffi::AuraRelation {
            kind: r.kind,
            code: r.code,
            column: opt_ptr(&n[0]),
            values: if v.is_empty() {
                ptr::null()
            } else {
                v.as_ptr()
            },
            nvalues: v.len() as u32,
            ref_a: opt_ptr(&n[1]),
            ref_b: opt_ptr(&n[2]),
        })
        .collect();
    let desc = cstr(&c.description);
    let mut plan_ptr: *mut u8 = ptr::null_mut();
    let mut plan_len: i64 = 0;
    if let Some(p) = &c.plan {
        let text = CString::new(file(p)).unwrap();
        let rc = unsafe { ffi::aura_plan_parse(text.as_ptr(), &mut plan_ptr, &mut plan_len) };
        if rc != 0 {
            return Err(format!("{}: the saved plan does not parse ({rc})", c.name));
        }
    }
    let opt = ffi::AuraWriteOptions {
        flags: c.flags,
        block_rows: c.block_rows,
        profile: c.profile,
        meta: if meta.is_empty() {
            ptr::null()
        } else {
            meta.as_ptr()
        },
        nmeta: meta.len() as u32,
        relations: if rels.is_empty() {
            ptr::null()
        } else {
            rels.as_ptr()
        },
        nrelations: rels.len() as u32,
        description: opt_ptr(&desc),
        plan: plan_ptr,
        plan_len,
    };
    let last_error = || {
        unsafe { CStr::from_ptr(ffi::aura_last_error()) }
            .to_string_lossy()
            .into_owned()
    };
    let mut w: *mut ffi::AuraWriter = ptr::null_mut();
    let mut rc = unsafe { ffi::aura_writer_open(&mut w, ptr::null(), ptr::null(), 0, &opt) };
    if rc == 0 {
        rc = unsafe {
            ffi::aura_writer_write_named(
                w,
                specs.as_ptr(),
                arrays.as_ptr(),
                specs.len() as u32,
                c.input.rows as i64,
            )
        };
    }
    if rc == 0 {
        rc = unsafe { ffi::aura_writer_finish(w) };
    }
    let out = if rc == 0 {
        let mut n: i64 = 0;
        let p = unsafe { ffi::aura_writer_buf_data(w, &mut n) };
        Ok(unsafe { std::slice::from_raw_parts(p, n as usize) }.to_vec())
    } else {
        Err(format!(
            "{}: the write failed ({rc}): {}",
            c.name,
            last_error()
        ))
    };
    if !w.is_null() {
        unsafe { ffi::aura_writer_close(w) };
    }
    if !plan_ptr.is_null() {
        unsafe { ffi::aura_free(plan_ptr as *mut c_void) };
    }
    out
}

#[test]
fn the_writer_gives_the_reference_bytes() {
    let (cases, _) = parse_index();
    assert!(!cases.is_empty());
    let mut bad = Vec::new();
    for c in &cases {
        let want = file(&c.aura);
        match write_case(c) {
            Ok(got) if got == want => {}
            Ok(got) => {
                let k = got.iter().zip(&want).take_while(|(a, b)| a == b).count();
                bad.push(format!(
                    "the writer's bytes for case {} changed ({} bytes written, {} committed, first difference at \
                     byte {k}): {REGENERATE}",
                    c.name,
                    got.len(),
                    want.len()
                ));
            }
            Err(e) => bad.push(e),
        }
    }
    assert!(bad.is_empty(), "{}", bad.join("\n"));
}

// ------------------------------------------------------------------------------------------------ (b) reading
/// A column as the reference layout's canonical buffers: (null count, validity, values, offsets).
type Canon = (i64, Option<Vec<u8>>, Vec<u8>, Option<Vec<u8>>);

fn bitmap(bits: &[bool]) -> Vec<u8> {
    let mut out = vec![0u8; bits.len().div_ceil(8)];
    for (r, b) in bits.iter().enumerate() {
        if *b {
            out[r / 8] |= 1 << (r % 8);
        }
    }
    out
}

fn bit(p: *const u8, r: usize) -> bool {
    unsafe { *p.add(r / 8) >> (r % 8) & 1 == 1 }
}

/// One output column of `aura_read` (out_flags 0: the Arrow layout of its type) in the canonical form. `large`: the
/// expected offsets are 8 bytes.
fn canon(o: &ffi::AuraArrayOut, want: &Col) -> Canon {
    let n = o.length as usize;
    let ty = TYPES[o.type_.type_ as usize];
    if ty == "null" {
        return (n as i64, None, Vec::new(), None);
    }
    let nulls: Vec<bool> = (0..n)
        .map(|r| o.null_count > 0 && !bit(o.validity, r))
        .collect();
    let validity =
        (o.null_count > 0).then(|| bitmap(&nulls.iter().map(|x| !x).collect::<Vec<_>>()));
    let text = !o.offsets.is_null();
    if ty == "bool" {
        let v: Vec<bool> = (0..n)
            .map(|r| !nulls[r] && bit(o.values as *const u8, r))
            .collect();
        return (o.null_count, validity, bitmap(&v), None);
    }
    if text {
        let off = |r: usize| -> usize {
            unsafe {
                if o.offsets_width == 8 {
                    *(o.offsets as *const i64).add(r) as usize
                } else {
                    *(o.offsets as *const i32).add(r) as usize
                }
            }
        };
        let mut bytes = Vec::new();
        let mut offs = vec![0i64];
        for (r, null) in nulls.iter().enumerate() {
            if !null {
                let (a, b) = (off(r), off(r + 1));
                bytes.extend_from_slice(unsafe {
                    std::slice::from_raw_parts((o.values as *const u8).add(a), b - a)
                });
            }
            offs.push(bytes.len() as i64);
        }
        if ty == "fixed_binary" || ty == "uuid" {
            return (
                o.null_count,
                validity,
                fixed_rows(&bytes, &offs, &nulls, width(want)),
                None,
            );
        }
        let ob: Vec<u8> = if want.offset_width == 8 {
            offs.iter().flat_map(|x| x.to_le_bytes()).collect()
        } else {
            offs.iter()
                .flat_map(|x| (*x as i32).to_le_bytes())
                .collect()
        };
        return (o.null_count, validity, bytes, Some(ob));
    }
    let w = width(want);
    let mut v = unsafe { std::slice::from_raw_parts(o.values as *const u8, n * w) }.to_vec();
    for (r, null) in nulls.iter().enumerate() {
        if *null {
            v[r * w..(r + 1) * w].fill(0);
        }
    }
    (o.null_count, validity, v, None)
}

fn fixed_rows(bytes: &[u8], offs: &[i64], nulls: &[bool], w: usize) -> Vec<u8> {
    let mut out = vec![0u8; nulls.len() * w];
    for r in 0..nulls.len() {
        if !nulls[r] {
            out[r * w..(r + 1) * w].copy_from_slice(&bytes[offs[r] as usize..offs[r + 1] as usize]);
        }
    }
    out
}

fn expected(t: &Table) -> Vec<(Vec<u8>, Canon)> {
    let blob = file(&t.blob);
    t.cols
        .iter()
        .map(|c| {
            (
                c.name.clone(),
                (
                    c.null_count,
                    part(&blob, c.validity).map(|x| x.to_vec()),
                    part(&blob, c.values)
                        .map(|x| x.to_vec())
                        .unwrap_or_default(),
                    part(&blob, c.offsets).map(|x| x.to_vec()),
                ),
            )
        })
        .collect()
}

struct Opened {
    f: *mut ffi::AuraFile,
    _data: Vec<u8>,
}

impl Drop for Opened {
    fn drop(&mut self) {
        unsafe { ffi::aura_file_close(self.f) };
    }
}

fn open(data: Vec<u8>) -> Result<Opened, i32> {
    let mut f: *mut ffi::AuraFile = ptr::null_mut();
    let rc = unsafe { ffi::aura_file_open_mem(&mut f, data.as_ptr(), data.len() as i64, 1) };
    if rc != 0 {
        return Err(rc);
    }
    Ok(Opened { f, _data: data })
}

fn bound(v: &(String, String)) -> ffi::AuraValue {
    let mut a = ffi::AuraValue {
        kind: ffi::AURA_V_INT,
        nanos: 0,
        i: 0,
        u: 0,
        f: 0.0,
        text: ptr::null(),
        len: 0,
    };
    match v.0.as_str() {
        "int" => a.i = v.1.parse().unwrap(),
        "uint" => {
            a.kind = ffi::AURA_V_UINT;
            a.u = v.1.parse().unwrap();
        }
        _ => {
            a.kind = ffi::AURA_V_FLOAT;
            a.f = f64::from_le_bytes(unhex(&v.1).unwrap().try_into().unwrap());
        }
    }
    a
}

/// aura_read of a file: (rows, the output columns); `cols` gives the expected type of each name.
fn read(
    f: &Opened,
    args: Option<&ReadArgs>,
    view: u8,
    depth: u32,
    flags: u32,
) -> Result<(usize, *mut ffi::AuraResult), String> {
    let (start, end) = match args {
        Some(ReadArgs::Window(a, b)) => (Some(bound(a)), Some(bound(b))),
        _ => (None, None),
    };
    let rows: &[u64] = match args {
        Some(ReadArgs::Rows(r)) => r,
        _ => &[],
    };
    let opt = ffi::AuraReadOptions {
        columns: ptr::null(),
        ncolumns: 0,
        start: start.as_ref().map_or(ptr::null(), |x| x as *const _),
        end: end.as_ref().map_or(ptr::null(), |x| x as *const _),
        where_: ptr::null(),
        nwhere: 0,
        view,
        depth,
        out_flags: flags,
        nthreads: 0,
        verify_crc: 1,
        allocator: ptr::null(),
        rows: if rows.is_empty() {
            ptr::null()
        } else {
            rows.as_ptr()
        },
        nrows: rows.len() as u64,
    };
    let mut r: *mut ffi::AuraResult = ptr::null_mut();
    let rc = unsafe { ffi::aura_read(f.f, &opt, &mut r) };
    if rc != 0 {
        return Err(format!("aura_read failed ({rc})"));
    }
    Ok((unsafe { ffi::aura_result_rows(r) } as usize, r))
}

fn compare_table(
    case: &str,
    what: &str,
    f: &Opened,
    args: Option<&ReadArgs>,
    want: &Table,
) -> Vec<String> {
    let mut bad = Vec::new();
    let (rows, r) = match read(f, args, ffi::AURA_VIEW_TABLE, 0, 0) {
        Ok(x) => x,
        Err(e) => {
            return vec![format!(
                "the reader's {what} of case {case}: {e}; {REGENERATE}"
            )]
        }
    };
    let ncols = unsafe { ffi::aura_result_ncolumns(r) } as usize;
    let exp = expected(want);
    if rows != want.rows || ncols != exp.len() {
        bad.push(format!(
            "the reader's {what} of case {case} has {rows} rows and {ncols} columns, expected {} and {}; {REGENERATE}",
            want.rows,
            exp.len()
        ));
    } else {
        for (k, (name, e)) in exp.iter().enumerate() {
            let o = unsafe { &*ffi::aura_result_column(r, k as u32) };
            let got_name = unsafe { CStr::from_ptr(o.name) }.to_bytes().to_vec();
            if &got_name != name {
                bad.push(format!(
                    "the reader's {what} of case {case}: column {k} is {got_name:?}; {REGENERATE}"
                ));
                continue;
            }
            let g = canon(o, &want.cols[k]);
            for (same, part) in [
                (g.0 == e.0, "null count"),
                (g.1 == e.1, "validity"),
                (g.2 == e.2, "values"),
                (g.3 == e.3, "offsets"),
            ] {
                if !same {
                    bad.push(format!(
                        "the reader's {what} of case {case} changed in column {:?} ({part}); {REGENERATE}",
                        String::from_utf8_lossy(name)
                    ));
                }
            }
        }
    }
    unsafe { ffi::aura_result_free(r) };
    bad
}

fn i64s(blob: &[u8], at: usize, len: usize) -> Vec<i64> {
    blob[at..at + len]
        .chunks(8)
        .map(|c| i64::from_le_bytes(c.try_into().unwrap()))
        .collect()
}

fn sizes_bytes(s: Sizes<'_>) -> (String, Vec<u8>) {
    match s {
        Sizes::U32(v) => (
            "<u4".into(),
            v.iter().flat_map(|x| x.to_le_bytes()).collect(),
        ),
        Sizes::I64(v) => (
            "<i8".into(),
            v.iter().flat_map(|x| x.to_le_bytes()).collect(),
        ),
    }
}

fn u32s(v: &[u32]) -> (String, Vec<u8>) {
    (
        "<u4".into(),
        v.iter().flat_map(|x| x.to_le_bytes()).collect(),
    )
}

fn check_book(c: &Case, bk: &Book, data: &[u8], f: &Opened) -> Vec<String> {
    let mut bad = Vec::new();
    let blob = file(&bk.blob);
    let msg = format!("the replay arrays of case {} changed; {REGENERATE}", c.name);
    let file_ = File::from_bytes(data.to_vec()).unwrap();
    let rep = file_.replay(0).unwrap();
    if rep.value_names() != bk.values.as_slice() || rep.num_blocks() != bk.blocks.len() {
        return vec![msg];
    }
    let mut group_rows = Vec::new();
    for (b, (head, arrays)) in rep.blocks().zip(&bk.blocks) {
        group_rows.extend_from_slice(b.group_rows);
        if [b.row0, b.group0, b.bid_levels, b.levels] != *head {
            bad.push(format!("{msg} (block at row {})", head[0]));
            continue;
        }
        let mut got: Vec<(String, (String, Vec<u8>))> = vec![
            (
                "index".into(),
                match b.index {
                    Indexes::U16(v) => (
                        "<u2".into(),
                        v.iter().flat_map(|x| x.to_le_bytes()).collect(),
                    ),
                    Indexes::U32(v) => u32s(v),
                },
            ),
            ("size".into(), sizes_bytes(b.size)),
            (
                "price".into(),
                (
                    "<i8".into(),
                    b.price.iter().flat_map(|x| x.to_le_bytes()).collect(),
                ),
            ),
            ("start".into(), sizes_bytes(b.start)),
            ("clear_group".into(), u32s(b.clear_group)),
            ("clear_index".into(), u32s(b.clear_index)),
        ];
        for (j, v) in b.value.iter().enumerate() {
            if let Some(v) = v {
                got.push((format!("value:{}", bk.values[j]), sizes_bytes(v.rows())));
                got.push((
                    format!("value_start:{}", bk.values[j]),
                    sizes_bytes(v.start()),
                ));
            }
        }
        if b.values < 2 && bk.values.len() == 1 {
            // one value: the arrays list it as value and value_start too
            got.push((format!("value:{}", bk.values[0]), sizes_bytes(b.size)));
            got.push((
                format!("value_start:{}", bk.values[0]),
                sizes_bytes(b.start),
            ));
        }
        for (name, dtype, at, len) in arrays {
            match got.iter().find(|(n, _)| n == name) {
                Some((_, (dt, bytes)))
                    if dt == dtype && bytes.as_slice() == &blob[*at..at + len] => {}
                _ => bad.push(format!("{msg} (block at row {}, {name})", head[0])),
            }
        }
    }
    let want_gr = i64s(&blob, bk.group_rows.0, bk.group_rows.1);
    if group_rows != want_gr {
        bad.push(format!("{msg} (group rows)"));
    }
    // the best bid and ask after every message (depth 1) and the book after the last message (depth 64), in ticks
    for (depth, what) in [
        (1u32, "best bid and ask"),
        (64, "book after the last message"),
    ] {
        let (rows, r) = match read(f, None, ffi::AURA_VIEW_DEPTH, depth, ffi::AURA_OUT_TICKS) {
            Ok(x) => x,
            Err(e) => {
                bad.push(format!("the {what} of case {}: {e}", c.name));
                continue;
            }
        };
        let ncols = unsafe { ffi::aura_result_ncolumns(r) };
        let mut lists = std::collections::HashMap::new();
        for k in 0..ncols {
            let o = unsafe { &*ffi::aura_result_column(r, k) };
            let name = unsafe { CStr::from_ptr(o.name) }
                .to_string_lossy()
                .into_owned();
            if o.list_size == depth {
                let v = unsafe {
                    std::slice::from_raw_parts(o.values as *const i64, rows * depth as usize)
                };
                lists.insert(name, v.to_vec());
            }
        }
        unsafe { ffi::aura_result_free(r) };
        if depth == 1 {
            for (name, at, len) in &bk.top {
                if lists.get(name) != Some(&i64s(&blob, *at, *len)) {
                    bad.push(format!(
                        "the {what} of case {} changed ({name}); {REGENERATE}",
                        c.name
                    ));
                }
            }
        } else if rows > 0 {
            let get = |n: &str| {
                let (_, at, len) = bk.fin.iter().find(|x| x.0 == n).unwrap();
                i64s(&blob, *at, *len)
            };
            let (side, px, qty) = (get("side"), get("price"), get("qty"));
            for (s, name) in [(0, "bid"), (1, "ask")] {
                let want: Vec<(i64, i64)> = (0..side.len())
                    .filter(|&k| side[k] == s)
                    .map(|k| (px[k], qty[k]))
                    .collect();
                let p = &lists[&format!("{name}_px")][(rows - 1) * 64..];
                let q = &lists[&format!("{name}_qty")][(rows - 1) * 64..];
                let got: Vec<(i64, i64)> = p
                    .iter()
                    .zip(q)
                    .filter(|(_, q)| **q != 0)
                    .map(|(a, b)| (*a, *b))
                    .collect();
                if got != want {
                    bad.push(format!(
                        "the {what} of case {} changed ({name}); {REGENERATE}",
                        c.name
                    ));
                }
            }
        }
    }
    bad
}

#[test]
fn the_reader_gives_the_expected_outputs() {
    let (cases, _) = parse_index();
    let mut bad = Vec::new();
    for c in &cases {
        let data = file(&c.aura);
        let f = match open(data.clone()) {
            Ok(f) => f,
            Err(rc) => {
                bad.push(format!(
                    "case {}: the committed file does not open ({rc}); {REGENERATE}",
                    c.name
                ));
                continue;
            }
        };
        let want = c.expected.as_ref().unwrap_or(&c.input);
        bad.extend(compare_table(&c.name, "table", &f, None, want));
        for (args, t) in &c.reads {
            let what = match args {
                ReadArgs::Window(..) => "window read",
                ReadArgs::Rows(..) => "rows read",
            };
            bad.extend(compare_table(&c.name, what, &f, Some(args), t));
        }
        if let Some(bk) = &c.book {
            bad.extend(check_book(c, bk, &data, &f));
        }
    }
    assert!(bad.is_empty(), "{}", bad.join("\n"));
}

// ------------------------------------------------------------------------------------------------ (c) refusing
#[test]
fn the_refused_files_are_refused() {
    let (_, refused) = parse_index();
    assert!(!refused.is_empty());
    for r in &refused {
        let want = match r.error.as_str() {
            "AURA_ERR_VERSION" => ErrorKind::UnsupportedVersion,
            "AURA_ERR_CRC" => ErrorKind::Checksum,
            "AURA_ERR_CORRUPT" => ErrorKind::Corrupt,
            e => panic!("unknown error {e}"),
        };
        let opened = File::from_bytes(file(&r.file));
        let got = if r.stage == "open" {
            opened.err().map(|e| e.kind())
        } else {
            let f = opened
                .unwrap_or_else(|e| panic!("{} should open and fail at the read: {e}", r.file));
            f.query().verify_crc(true).finish().err().map(|e| e.kind())
        };
        assert_eq!(got, Some(want), "{}: expected {}", r.file, r.error);
    }
}
