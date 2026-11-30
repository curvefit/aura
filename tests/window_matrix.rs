//! The window matrix (`python/tests/window_matrix.json`, written by `python/tests/window_matrix.py` with exact
//! fractions): the same expected rows the Python test checks, here for the time columns the Rust writer can
//! write (int64, float64), with every kind of bound.

use std::collections::BTreeMap;
use std::ops::Bound;

use aura::{Batch, Column, File, TimeBound, WriteOptions, RAW_FLOAT_SCALE};

/// Just enough JSON for the matrix file
#[derive(Debug, Clone)]
enum J {
    Null,
    Num(String),
    Str(String),
    Arr(Vec<J>),
    Obj(BTreeMap<String, J>),
}

fn parse(s: &[u8], p: &mut usize) -> J {
    while s[*p].is_ascii_whitespace() {
        *p += 1;
    }
    match s[*p] {
        b'n' => {
            *p += 4;
            J::Null
        }
        b'"' => {
            let a = *p + 1;
            let mut e = a;
            while s[e] != b'"' {
                e += 1;
            }
            *p = e + 1;
            J::Str(String::from_utf8(s[a..e].to_vec()).unwrap())
        }
        b'[' => {
            *p += 1;
            let mut v = Vec::new();
            loop {
                while s[*p].is_ascii_whitespace() {
                    *p += 1;
                }
                if s[*p] == b']' {
                    *p += 1;
                    return J::Arr(v);
                }
                v.push(parse(s, p));
                while s[*p].is_ascii_whitespace() {
                    *p += 1;
                }
                if s[*p] == b',' {
                    *p += 1;
                }
            }
        }
        b'{' => {
            *p += 1;
            let mut m = BTreeMap::new();
            loop {
                while s[*p].is_ascii_whitespace() || s[*p] == b',' {
                    *p += 1;
                }
                if s[*p] == b'}' {
                    *p += 1;
                    return J::Obj(m);
                }
                let J::Str(k) = parse(s, p) else {
                    panic!("key")
                };
                while s[*p] != b':' {
                    *p += 1;
                }
                *p += 1;
                m.insert(k, parse(s, p));
            }
        }
        _ => {
            let a = *p;
            while !matches!(s[*p], b',' | b']' | b'}') && !s[*p].is_ascii_whitespace() {
                *p += 1;
            }
            J::Num(String::from_utf8(s[a..*p].to_vec()).unwrap())
        }
    }
}

impl J {
    fn get(&self, k: &str) -> &J {
        match self {
            J::Obj(m) => &m[k],
            _ => panic!("not an object"),
        }
    }
    fn arr(&self) -> &[J] {
        match self {
            J::Arr(v) => v,
            _ => panic!("not an array"),
        }
    }
    fn num(&self) -> &str {
        match self {
            J::Num(s) => s,
            _ => panic!("not a number"),
        }
    }
    fn str(&self) -> &str {
        match self {
            J::Str(s) => s,
            _ => panic!("not a string"),
        }
    }
}

fn bound(b: &J) -> Bound<TimeBound> {
    if let J::Null = b {
        return Bound::Unbounded;
    }
    let v = || b.get("value").num();
    Bound::Included(match b.get("kind").str() {
        "int" => TimeBound::Int(v().parse().unwrap()),
        "uint" => TimeBound::UInt(v().parse().unwrap()),
        "float" => TimeBound::Float(v().parse().unwrap()),
        "text" => TimeBound::Text(b.get("text").str().to_string()),
        "date" => TimeBound::Date(b.get("days").num().parse().unwrap()),
        _ => TimeBound::Moment {
            secs: b.get("secs").num().parse().unwrap(),
            nanos: b.get("nanos").num().parse().unwrap(),
        },
    })
}

#[test]
fn window_matrix_through_rust() {
    let text = std::fs::read(concat!(
        env!("CARGO_MANIFEST_DIR"),
        "/python/tests/window_matrix.json"
    ))
    .unwrap();
    let mut p = 0;
    let root = parse(&text, &mut p);
    let mut ran = 0;
    for case in root.get("cases").arr() {
        let ty = case.get("type").str();
        if ty != "int64" && ty != "double" {
            continue; /* the Rust writer has no timestamp, date, uint64 or narrow float columns */
        }
        let vals = case.get("values").arr();
        let n = vals.len();
        let nulls: Vec<u8> = vals
            .iter()
            .map(|v| u8::from(matches!(v, J::Null)))
            .collect();
        let t = if ty == "int64" {
            Column::Int64(
                vals.iter()
                    .map(|v| {
                        if let J::Num(s) = v {
                            s.parse().unwrap()
                        } else {
                            0
                        }
                    })
                    .collect(),
            )
        } else {
            Column::Float64 {
                values: vals
                    .iter()
                    .map(|v| match v {
                        J::Num(s) => s.parse().unwrap(),
                        J::Str(s) if s == "nan" => f64::NAN,
                        _ => 0.0,
                    })
                    .collect(),
                scale: RAW_FLOAT_SCALE,
            }
        };
        let b = Batch::new(vec![
            ("t", t),
            ("v", Column::Int64((0..n as i64).collect())),
        ])
        .unwrap()
        .with_nulls("t", nulls)
        .unwrap();
        let bytes =
            aura::write_to_vec_with(&b, &WriteOptions::new().time_column("t").block_size(16))
                .unwrap();
        let f = File::from_bytes(bytes).unwrap();
        let name = case.get("name").str();
        for (bs, want) in case
            .get("bounds")
            .arr()
            .iter()
            .zip(case.get("expect").arr())
        {
            let (lo, hi) = (bound(&bs.arr()[0]), bound(&bs.arr()[1]));
            let want: Vec<i64> = want
                .arr()
                .iter()
                .map(|x| x.num().parse().unwrap())
                .collect();
            let got = f
                .query()
                .columns(&["v"])
                .range_of((lo.clone(), hi.clone()))
                .finish()
                .unwrap();
            assert_eq!(
                got.column("v").unwrap().as_i64().unwrap(),
                &want[..],
                "{name} {lo:?} {hi:?}"
            );
            ran += 1;
        }
    }
    assert!(ran >= 17, "{ran} windows");
}
