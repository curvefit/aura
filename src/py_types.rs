//! Parser and column converters for the Python binding's `aura:types` metadata (`docs/SPEC.md` 9.1).

use std::collections::HashMap;

use crate::batch::Column;
use crate::error::{Error, ErrorKind, Result};
use crate::ffi;
use crate::read::File;
use crate::schema::{Schema, RAW_FLOAT_SCALE};

const NAN_TICKS: i64 = -9_007_199_254_740_000;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum NanMode {
    Null,
    Mark,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum UuidForm {
    Lower,
    Upper,
    HexLower,
    HexUpper,
}

#[derive(Debug, Clone)]
pub struct TemplateSpec {
    pub lit: Vec<u8>,
    pub digits: Vec<i32>,
}

#[derive(Debug, Clone)]
pub enum PyEncoding {
    IntString,
    Template(TemplateSpec),
    Uuid(UuidForm),
    Float32Bits,
    Float16Bits,
}

#[derive(Debug, Clone)]
pub struct PyColumn {
    pub nan: Option<NanMode>,
    pub encoding: Option<PyEncoding>,
    pub is_binary: bool,
    pub is_uint64: bool,
    pub is_float32: bool,
}

#[derive(Debug, Clone)]
pub struct PyTypes {
    order: Vec<String>,
    columns: Vec<Option<PyColumn>>,
}

fn corrupt(why: impl Into<String>) -> Error {
    Error::new(
        ErrorKind::Corrupt,
        format!("file is damaged (aura:types: {})", why.into()),
    )
}

pub fn nan_mark(scale: u8) -> f64 {
    (NAN_TICKS as f64) / 10f64.powi(i32::from(scale))
}

pub fn f16_to_f64(bits: u16) -> f64 {
    let sign = ((bits >> 15) & 1) as u64;
    let exp = ((bits >> 10) & 0x1f) as i32;
    let mant = (bits & 0x03ff) as u32;
    if exp == 0 {
        if mant == 0 {
            return f64::from_bits(sign << 63);
        }
        let v = (mant as f64) * (1.0 / 16_777_216.0);
        return if sign != 0 { -v } else { v };
    }
    if exp == 31 {
        if mant == 0 {
            return if sign != 0 {
                f64::NEG_INFINITY
            } else {
                f64::INFINITY
            };
        }
        let nan_bits = (sign << 63) | (0x7ff8u64 << 48) | ((mant as u64) << 42);
        return f64::from_bits(nan_bits);
    }
    let f_exp = ((exp - 15 + 1023) as u64) << 52;
    let f_mant = (mant as u64) << 42;
    f64::from_bits((sign << 63) | f_exp | f_mant)
}

pub fn format_uuid(b: &[u8; 16], form: UuidForm) -> String {
    let hex: &[u8; 16] = match form {
        UuidForm::Lower | UuidForm::HexLower => b"0123456789abcdef",
        UuidForm::Upper | UuidForm::HexUpper => b"0123456789ABCDEF",
    };
    let dashed = matches!(form, UuidForm::Lower | UuidForm::Upper);
    let mut buf = [0u8; 36];
    let mut pos = 0usize;
    for (i, &byte) in b.iter().enumerate() {
        if dashed && (i == 4 || i == 6 || i == 8 || i == 10) {
            buf[pos] = b'-';
            pos += 1;
        }
        buf[pos] = hex[(byte >> 4) as usize];
        buf[pos + 1] = hex[(byte & 0x0f) as usize];
        pos += 2;
    }
    std::str::from_utf8(&buf[..pos])
        .unwrap_or_default()
        .to_owned()
}

pub fn format_template_one(v: i64, tmpl: &TemplateSpec) -> Result<String> {
    let width = tmpl.lit.len();
    let mut buf = vec![0u8; width];
    let rc = unsafe {
        ffi::aura_template_format(
            &v,
            1,
            tmpl.lit.as_ptr(),
            width as i32,
            tmpl.digits.as_ptr(),
            tmpl.digits.len() as i32,
            buf.as_mut_ptr(),
        )
    };
    if rc != 0 {
        return Err(corrupt("invalid digit template"));
    }
    Ok(String::from_utf8(buf)
        .unwrap_or_else(|e| String::from_utf8_lossy(e.as_bytes()).into_owned()))
}

impl PyTypes {
    pub fn from_file(file: &File, schema: &Schema) -> Result<Option<Self>> {
        let meta = file.metadata();
        let Some(raw) = meta.get("aura:types") else {
            return Ok(None);
        };
        if raw.is_empty() {
            return Ok(None);
        }
        let text = std::str::from_utf8(raw).map_err(|_| corrupt("not UTF-8"))?;
        let doc = parse_json(text).map_err(corrupt)?;
        let JsonVal::Obj(top) = doc else {
            return Err(corrupt("expected JSON object"));
        };
        if let Some(v) = obj_get(&top, "version") {
            if v != &JsonVal::Int(1) {
                return Err(corrupt("unsupported aura:types version"));
            }
        }
        let Some(JsonVal::Arr(cols)) = obj_get(&top, "columns") else {
            return Err(corrupt("missing columns array"));
        };

        let ncolumns = schema.num_columns();
        let mut column_by_name: HashMap<&str, usize> = HashMap::with_capacity(ncolumns);
        for i in 0..ncolumns {
            column_by_name.insert(schema.column_name(i), i);
        }

        let mut order: Vec<String> = Vec::with_capacity(cols.len());
        let mut by_name: HashMap<String, &Vec<(String, JsonVal)>> = HashMap::new();
        for item in cols {
            if let JsonVal::Obj(fields) = item {
                if let Some(JsonVal::Str(nm)) = obj_get(fields, "name") {
                    order.push(nm.clone());
                    by_name.insert(nm.clone(), fields);
                }
            }
        }
        if by_name.is_empty() && !cols.is_empty() {
            return Err(corrupt("columns list has no named entries"));
        }

        let mut columns: Vec<Option<PyColumn>> = vec![None; ncolumns];
        for (nm, fields) in by_name {
            let Some(JsonVal::Str(lg)) = obj_get(fields, "type") else {
                return Err(corrupt(format!("column '{nm}' is missing type")));
            };
            let base =
                parse_logical_base(lg).ok_or_else(|| corrupt(format!("unknown type '{lg}'")))?;
            let Some(&idx) = column_by_name.get(nm.as_str()) else {
                continue;
            };
            let sl = &schema.raw.columns[idx];
            let kind = sl.phys_kind;
            let scale = sl.scale;
            let is_text = is_text_base(&base, lg);
            let is_binary = is_binary_logical(lg);

            let has_int = matches!(obj_get(fields, "int"), Some(JsonVal::Bool(true)));
            let tmpl_val = obj_get(fields, "tmpl").filter(|v| !matches!(v, JsonVal::Null));
            let uuid_val = obj_get(fields, "uuid").filter(|v| !matches!(v, JsonVal::Null));
            let has_bits = matches!(obj_get(fields, "bits"), Some(JsonVal::Bool(true)));
            let n_flags = usize::from(has_int)
                + usize::from(tmpl_val.is_some())
                + usize::from(uuid_val.is_some())
                + usize::from(has_bits);
            if n_flags > 1 {
                return Err(corrupt(format!("column '{nm}' has multiple storage flags")));
            }

            if let Some(ov) = obj_get(fields, "outer") {
                if !matches!(ov, JsonVal::Str(_)) {
                    return Err(corrupt(format!(
                        "column '{nm}' outer type must be a string"
                    )));
                }
            }

            let nan = match obj_get(fields, "nan") {
                None => None,
                Some(JsonVal::Str(s)) if s == "null" => Some(NanMode::Null),
                Some(JsonVal::Str(s)) if s == "mark" => Some(NanMode::Mark),
                _ => return Err(corrupt(format!("column '{nm}' has invalid nan mode"))),
            };
            if nan.is_some()
                && (!matches!(base.as_str(), "double" | "float" | "halffloat")
                    || scale == RAW_FLOAT_SCALE)
            {
                return Err(corrupt(format!(
                    "column '{nm}' nan mode does not fit stored scale"
                )));
            }

            let encoding = if has_int {
                if kind != ffi::AURA_KIND_INT64 || !is_text || is_binary {
                    return Err(corrupt(format!("column '{nm}' invalid int text")));
                }
                Some(PyEncoding::IntString)
            } else if let Some(tv) = tmpl_val {
                if kind != ffi::AURA_KIND_INT64 || !is_text || is_binary {
                    return Err(corrupt(format!("column '{nm}' invalid tmpl")));
                }
                Some(PyEncoding::Template(parse_template(tv)?))
            } else if let Some(uv) = uuid_val {
                if kind != ffi::AURA_KIND_BYTES16 || !is_text || is_binary {
                    return Err(corrupt(format!("column '{nm}' invalid uuid")));
                }
                let JsonVal::Str(us) = uv else {
                    return Err(corrupt(format!("column '{nm}' invalid uuid form")));
                };
                let form = match us.as_str() {
                    "lower" => UuidForm::Lower,
                    "upper" => UuidForm::Upper,
                    "hex-lower" => UuidForm::HexLower,
                    "hex-upper" => UuidForm::HexUpper,
                    _ => return Err(corrupt(format!("column '{nm}' unknown uuid form '{us}'"))),
                };
                Some(PyEncoding::Uuid(form))
            } else if has_bits {
                if kind != ffi::AURA_KIND_INT64 {
                    return Err(corrupt(format!(
                        "column '{nm}' float bits need int64 column"
                    )));
                }
                match base.as_str() {
                    "float" => Some(PyEncoding::Float32Bits),
                    "halffloat" => Some(PyEncoding::Float16Bits),
                    _ => return Err(corrupt(format!("column '{nm}' invalid bits base '{base}'"))),
                }
            } else {
                let fits = match kind {
                    ffi::AURA_KIND_STR => is_text,
                    ffi::AURA_KIND_BOOL => matches!(base.as_str(), "bool" | "null"),
                    ffi::AURA_KIND_BYTES16 => lg == "fixed_size_binary[16]",
                    ffi::AURA_KIND_INT64 => !is_text && base != "bool",
                    ffi::AURA_KIND_FLOAT64 => {
                        matches!(base.as_str(), "double" | "float" | "halffloat")
                            || is_int_base(&base)
                    }
                    _ => false,
                };
                if !fits {
                    return Err(corrupt(format!(
                        "column '{nm}' type '{lg}' does not fit physical kind {kind}"
                    )));
                }
                if base == "decimal" {
                    let Some(dscale) = parse_decimal_scale(lg) else {
                        return Err(corrupt(format!("column '{nm}' bad decimal '{lg}'")));
                    };
                    if kind != ffi::AURA_KIND_INT64 || dscale != scale {
                        return Err(corrupt(format!(
                            "column '{nm}' decimal scale does not match column"
                        )));
                    }
                }
                None
            };

            columns[idx] = Some(PyColumn {
                nan,
                encoding,
                is_binary: kind == ffi::AURA_KIND_STR && is_binary,
                is_uint64: base == "uint64",
                is_float32: base == "float",
            });
        }

        Ok(Some(Self { order, columns }))
    }

    pub fn column(&self, idx: usize) -> Option<&PyColumn> {
        self.columns.get(idx).and_then(Option::as_ref)
    }

    pub fn column_order(&self, schema: &Schema) -> Vec<usize> {
        let ncolumns = schema.num_columns();
        let mut pos: HashMap<&str, usize> = HashMap::with_capacity(self.order.len());
        for (k, nm) in self.order.iter().enumerate() {
            pos.entry(nm.as_str()).or_insert(k);
        }
        let mut indices: Vec<usize> = (0..ncolumns).collect();
        let base_len = self.order.len();
        indices.sort_by_key(|&i| {
            pos.get(schema.column_name(i))
                .copied()
                .unwrap_or(base_len + i)
        });
        indices
    }

    pub fn convert_column(
        &self,
        idx: usize,
        scale: u8,
        col: Column,
        nulls: &mut Option<Vec<u8>>,
    ) -> Result<Column> {
        let Some(ps) = self.column(idx) else {
            return Ok(col);
        };
        if let Some(nan_mode) = ps.nan {
            if let Column::Float64 {
                mut values,
                scale: s,
            } = col
            {
                match nan_mode {
                    NanMode::Mark => {
                        let mark = nan_mark(scale);
                        for v in &mut values {
                            if *v == mark {
                                *v = f64::NAN;
                            }
                        }
                    }
                    NanMode::Null => {
                        if let Some(nb) = nulls.take() {
                            for (v, is_null) in values.iter_mut().zip(nb.iter()) {
                                if *is_null != 0 {
                                    *v = f64::NAN;
                                }
                            }
                        }
                    }
                }
                if ps.is_float32 {
                    for v in &mut values {
                        *v = (*v as f32) as f64;
                    }
                }
                return Ok(Column::Float64 { values, scale: s });
            }
        } else if ps.is_float32 {
            if let Column::Float64 {
                mut values,
                scale: s,
            } = col
            {
                for v in &mut values {
                    *v = (*v as f32) as f64;
                }
                return Ok(Column::Float64 { values, scale: s });
            }
        }

        if let Some(ref enc) = ps.encoding {
            match (enc, col) {
                (PyEncoding::IntString, Column::Int64(vals)) => {
                    return intern_formatted_i64(&vals, nulls.as_deref(), |v| Ok(v.to_string()));
                }
                (PyEncoding::Template(tmpl), Column::Int64(vals)) => {
                    return intern_formatted_i64(&vals, nulls.as_deref(), |v| {
                        format_template_one(v, tmpl)
                    });
                }
                (PyEncoding::Uuid(form), Column::Bytes16(vals)) => {
                    return Ok(intern_formatted_b16(&vals, nulls.as_deref(), *form));
                }
                (PyEncoding::Float32Bits, Column::Int64(vals)) => {
                    let values = vals
                        .into_iter()
                        .map(|v| f32::from_bits(v as u32) as f64)
                        .collect();
                    return Ok(Column::Float64 {
                        values,
                        scale: RAW_FLOAT_SCALE,
                    });
                }
                (PyEncoding::Float16Bits, Column::Int64(vals)) => {
                    let values = vals.into_iter().map(|v| f16_to_f64(v as u16)).collect();
                    return Ok(Column::Float64 {
                        values,
                        scale: RAW_FLOAT_SCALE,
                    });
                }
                (_, other) => return Ok(other),
            }
        }

        if ps.is_binary {
            if let Column::Str { ids, dict } = col {
                return Ok(Column::Binary {
                    ids,
                    dict: dict.into_iter().map(String::into_bytes).collect(),
                });
            }
        }

        Ok(col)
    }
}

fn intern_formatted_i64(
    vals: &[i64],
    nulls: Option<&[u8]>,
    mut fmt: impl FnMut(i64) -> Result<String>,
) -> Result<Column> {
    let mut map: HashMap<i64, i32> = HashMap::new();
    let mut dict: Vec<String> = Vec::new();
    let mut ids: Vec<i32> = Vec::with_capacity(vals.len());
    for (r, &v) in vals.iter().enumerate() {
        if nulls.is_some_and(|nb| nb[r] != 0) {
            ids.push(0);
            continue;
        }
        if let Some(&id) = map.get(&v) {
            ids.push(id);
        } else {
            let id =
                i32::try_from(dict.len()).map_err(|_| Error::from_code(ffi::AURA_ERR_OVERFLOW))?;
            let s = fmt(v)?;
            dict.push(s);
            map.insert(v, id);
            ids.push(id);
        }
    }
    Ok(Column::Str { ids, dict })
}

fn intern_formatted_b16(vals: &[[u8; 16]], nulls: Option<&[u8]>, form: UuidForm) -> Column {
    let mut map: HashMap<[u8; 16], i32> = HashMap::new();
    let mut dict: Vec<String> = Vec::new();
    let mut ids: Vec<i32> = Vec::with_capacity(vals.len());
    for (r, &v) in vals.iter().enumerate() {
        if nulls.is_some_and(|nb| nb[r] != 0) {
            ids.push(0);
            continue;
        }
        if let Some(&id) = map.get(&v) {
            ids.push(id);
        } else {
            let id = i32::try_from(dict.len()).unwrap_or(i32::MAX);
            dict.push(format_uuid(&v, form));
            map.insert(v, id);
            ids.push(id);
        }
    }
    Column::Str { ids, dict }
}

fn parse_template(v: &JsonVal) -> Result<TemplateSpec> {
    let JsonVal::Obj(fields) = v else {
        return Err(corrupt("tmpl must be an object"));
    };
    let Some(JsonVal::Str(lit_hex)) = obj_get(fields, "lit") else {
        return Err(corrupt("tmpl missing lit"));
    };
    let Some(JsonVal::Arr(digs)) = obj_get(fields, "digits") else {
        return Err(corrupt("tmpl missing digits"));
    };
    let lit = decode_hex(lit_hex).ok_or_else(|| corrupt("tmpl lit is not valid hex"))?;
    if lit.is_empty() || lit.len() > 64 || digs.is_empty() || digs.len() > 18 {
        return Err(corrupt("tmpl bounds out of range"));
    }
    let mut digits: Vec<i32> = Vec::with_capacity(digs.len());
    for d in digs {
        let JsonVal::Int(p) = d else {
            return Err(corrupt("tmpl digit position must be an integer"));
        };
        if *p < 0 || (*p as usize) >= lit.len() {
            return Err(corrupt("tmpl digit position out of range"));
        }
        let pi = *p as i32;
        if let Some(&prev) = digits.last() {
            if pi <= prev {
                return Err(corrupt("tmpl digits must be strictly increasing"));
            }
        }
        digits.push(pi);
    }
    Ok(TemplateSpec { lit, digits })
}

fn decode_hex(s: &str) -> Option<Vec<u8>> {
    if s.len() % 2 != 0 {
        return None;
    }
    let bytes = s.as_bytes();
    let mut out = Vec::with_capacity(bytes.len() / 2);
    let hex_val = |b: u8| -> Option<u8> {
        match b {
            b'0'..=b'9' => Some(b - b'0'),
            b'a'..=b'f' => Some(b - b'a' + 10),
            b'A'..=b'F' => Some(b - b'A' + 10),
            _ => None,
        }
    };
    for pair in bytes.chunks_exact(2) {
        out.push((hex_val(pair[0])? << 4) | hex_val(pair[1])?);
    }
    Some(out)
}

fn is_int_base(b: &str) -> bool {
    matches!(
        b,
        "int8" | "int16" | "int32" | "int64" | "uint8" | "uint16" | "uint32" | "uint64"
    )
}

fn is_text_base(b: &str, full: &str) -> bool {
    matches!(
        b,
        "string"
            | "large_string"
            | "string_view"
            | "binary"
            | "large_binary"
            | "binary_view"
            | "dictionary"
            | "fixed_size_binary"
    ) && full != "fixed_size_binary[16]"
}

fn is_binary_logical(lg: &str) -> bool {
    if let Some(rest) = lg.strip_prefix("dictionary<values=") {
        return rest.starts_with("binary")
            || rest.starts_with("large_binary")
            || rest.starts_with("fixed_size_binary");
    }
    matches!(lg, "binary" | "large_binary" | "binary_view")
        || (lg.starts_with("fixed_size_binary[") && lg != "fixed_size_binary[16]")
}

fn parse_decimal_scale(lg: &str) -> Option<u8> {
    let open = lg.find('(')?;
    let close = lg.strip_suffix(')')?.len();
    let inside = &lg[open + 1..close];
    let (_prec_s, scale_s) = inside.split_once(',')?;
    let prec: u32 = _prec_s.trim().parse().ok()?;
    let sc: i32 = scale_s.trim().parse().ok()?;
    if prec == 0 || prec > 76 || !(0..=18).contains(&sc) {
        return None;
    }
    Some(sc as u8)
}

fn parse_logical_base(lg: &str) -> Option<String> {
    if is_int_base(lg)
        || matches!(
            lg,
            "bool"
                | "null"
                | "halffloat"
                | "float"
                | "double"
                | "string"
                | "large_string"
                | "string_view"
                | "binary"
                | "large_binary"
                | "binary_view"
                | "date32[day]"
                | "date64[ms]"
        )
    {
        let end = lg.find('[').unwrap_or(lg.len());
        return Some(lg[..end].to_owned());
    }
    if let Some(inside) = lg
        .strip_prefix("fixed_size_binary[")
        .and_then(|s| s.strip_suffix(']'))
    {
        let n: u32 = inside.parse().ok()?;
        if n > 0 {
            return Some("fixed_size_binary".to_owned());
        }
        return None;
    }
    if let Some(inside) = lg
        .strip_prefix("timestamp[")
        .and_then(|s| s.strip_suffix(']'))
    {
        let unit = inside.split(',').next()?.trim();
        if matches!(unit, "s" | "ms" | "us" | "ns") {
            return Some("timestamp".to_owned());
        }
        return None;
    }
    if let Some(inside) = lg
        .strip_prefix("duration[")
        .and_then(|s| s.strip_suffix(']'))
    {
        if matches!(inside.trim(), "s" | "ms" | "us" | "ns") {
            return Some("duration".to_owned());
        }
        return None;
    }
    if let Some(inside) = lg.strip_prefix("time32[").and_then(|s| s.strip_suffix(']')) {
        if matches!(inside.trim(), "s" | "ms") {
            return Some("time32".to_owned());
        }
        return None;
    }
    if let Some(inside) = lg.strip_prefix("time64[").and_then(|s| s.strip_suffix(']')) {
        if matches!(inside.trim(), "us" | "ns") {
            return Some("time64".to_owned());
        }
        return None;
    }
    for pfx in ["decimal32(", "decimal64(", "decimal128(", "decimal256("] {
        if lg.starts_with(pfx) && lg.ends_with(')') {
            let inside = &lg[pfx.len()..lg.len() - 1];
            let (p_s, s_s) = inside.split_once(',')?;
            let p: u32 = p_s.trim().parse().ok()?;
            let _s: i32 = s_s.trim().parse().ok()?;
            if p > 0 && p <= 76 {
                return Some("decimal".to_owned());
            }
            return None;
        }
    }
    if let Some(inside) = lg
        .strip_prefix("dictionary<")
        .and_then(|s| s.strip_suffix('>'))
    {
        let mut has_val = false;
        for part in inside.split(',') {
            let part = part.trim();
            if let Some(vt) = part.strip_prefix("values=") {
                parse_logical_base(vt.trim())?;
                has_val = true;
            }
        }
        if has_val {
            return Some("dictionary".to_owned());
        }
    }
    None
}

/* ---------- Minimal strict RFC 8259 JSON parser ---------- */

#[derive(Debug, Clone, PartialEq)]
enum JsonVal {
    Null,
    Bool(bool),
    Int(i64),
    Float(f64),
    Str(String),
    Arr(Vec<JsonVal>),
    Obj(Vec<(String, JsonVal)>),
}

fn obj_get<'a>(fields: &'a [(String, JsonVal)], key: &str) -> Option<&'a JsonVal> {
    fields.iter().rev().find(|(k, _)| k == key).map(|(_, v)| v)
}

struct JParser<'a> {
    b: &'a [u8],
    i: usize,
}

fn parse_json(s: &str) -> std::result::Result<JsonVal, &'static str> {
    let mut p = JParser {
        b: s.as_bytes(),
        i: 0,
    };
    let v = p.val(0)?;
    p.ws();
    if p.i != p.b.len() {
        return Err("trailing characters in JSON");
    }
    Ok(v)
}

impl<'a> JParser<'a> {
    fn ws(&mut self) {
        while self.i < self.b.len() && matches!(self.b[self.i], b' ' | b'\t' | b'\r' | b'\n') {
            self.i += 1;
        }
    }

    fn val(&mut self, depth: usize) -> std::result::Result<JsonVal, &'static str> {
        if depth > 16 {
            return Err("JSON nesting too deep");
        }
        self.ws();
        let Some(&c) = self.b.get(self.i) else {
            return Err("unexpected end of JSON");
        };
        match c {
            b'n' => self.lit(b"null", JsonVal::Null),
            b't' => self.lit(b"true", JsonVal::Bool(true)),
            b'f' => self.lit(b"false", JsonVal::Bool(false)),
            b'"' => self.string().map(JsonVal::Str),
            b'[' => self.array(depth + 1),
            b'{' => self.object(depth + 1),
            b'-' | b'0'..=b'9' => self.number(),
            _ => Err("invalid JSON token"),
        }
    }

    fn lit(&mut self, want: &[u8], out: JsonVal) -> std::result::Result<JsonVal, &'static str> {
        if self.b.get(self.i..self.i + want.len()) == Some(want) {
            self.i += want.len();
            Ok(out)
        } else {
            Err("invalid JSON literal")
        }
    }

    fn hex4(&mut self) -> std::result::Result<u16, &'static str> {
        let slice = self
            .b
            .get(self.i..self.i + 4)
            .ok_or("truncated unicode escape")?;
        let mut v = 0u16;
        for &c in slice {
            let d = match c {
                b'0'..=b'9' => c - b'0',
                b'a'..=b'f' => c - b'a' + 10,
                b'A'..=b'F' => c - b'A' + 10,
                _ => return Err("invalid unicode escape"),
            };
            v = (v << 4) | u16::from(d);
        }
        self.i += 4;
        Ok(v)
    }

    fn string(&mut self) -> std::result::Result<String, &'static str> {
        self.i += 1; // '"'
        let mut out = String::new();
        while self.i < self.b.len() {
            let c = self.b[self.i];
            self.i += 1;
            match c {
                b'"' => return Ok(out),
                b'\\' => {
                    let esc = *self.b.get(self.i).ok_or("truncated escape")?;
                    self.i += 1;
                    match esc {
                        b'"' => out.push('"'),
                        b'\\' => out.push('\\'),
                        b'/' => out.push('/'),
                        b'b' => out.push('\u{0008}'),
                        b'f' => out.push('\u{000c}'),
                        b'n' => out.push('\n'),
                        b'r' => out.push('\r'),
                        b't' => out.push('\t'),
                        b'u' => {
                            let u = self.hex4()?;
                            let cp = if (0xD800..=0xDBFF).contains(&u) {
                                if self.b.get(self.i..self.i + 2) != Some(b"\\u") {
                                    return Err("unpaired surrogate");
                                }
                                self.i += 2;
                                let lo = self.hex4()?;
                                if !(0xDC00..=0xDFFF).contains(&lo) {
                                    return Err("invalid low surrogate");
                                }
                                0x10000 + (((u as u32 - 0xD800) << 10) | (lo as u32 - 0xDC00))
                            } else {
                                u32::from(u)
                            };
                            out.push(char::from_u32(cp).ok_or("invalid unicode scalar")?);
                        }
                        _ => return Err("unknown string escape"),
                    }
                }
                0..=0x1f => return Err("control character in string"),
                _ => {
                    let start = self.i - 1;
                    while self.i < self.b.len()
                        && self.b[self.i] != b'"'
                        && self.b[self.i] != b'\\'
                        && self.b[self.i] >= 0x20
                    {
                        self.i += 1;
                    }
                    let chunk = std::str::from_utf8(&self.b[start..self.i])
                        .map_err(|_| "invalid UTF-8 in string")?;
                    out.push_str(chunk);
                }
            }
        }
        Err("unterminated string")
    }

    fn number(&mut self) -> std::result::Result<JsonVal, &'static str> {
        let start = self.i;
        if self.b.get(self.i) == Some(&b'-') {
            self.i += 1;
        }
        match self.b.get(self.i) {
            Some(b'0') => self.i += 1,
            Some(b'1'..=b'9') => {
                self.i += 1;
                while matches!(self.b.get(self.i), Some(b'0'..=b'9')) {
                    self.i += 1;
                }
            }
            _ => return Err("invalid number"),
        }
        let mut is_float = false;
        if self.b.get(self.i) == Some(&b'.') {
            is_float = true;
            self.i += 1;
            if !matches!(self.b.get(self.i), Some(b'0'..=b'9')) {
                return Err("invalid fraction");
            }
            while matches!(self.b.get(self.i), Some(b'0'..=b'9')) {
                self.i += 1;
            }
        }
        if matches!(self.b.get(self.i), Some(b'e' | b'E')) {
            is_float = true;
            self.i += 1;
            if matches!(self.b.get(self.i), Some(b'+' | b'-')) {
                self.i += 1;
            }
            if !matches!(self.b.get(self.i), Some(b'0'..=b'9')) {
                return Err("invalid exponent");
            }
            while matches!(self.b.get(self.i), Some(b'0'..=b'9')) {
                self.i += 1;
            }
        }
        let s = std::str::from_utf8(&self.b[start..self.i]).map_err(|_| "invalid number")?;
        if !is_float {
            if let Ok(iv) = s.parse::<i64>() {
                return Ok(JsonVal::Int(iv));
            }
        }
        let fv = s.parse::<f64>().map_err(|_| "number out of range")?;
        Ok(JsonVal::Float(fv))
    }

    fn array(&mut self, depth: usize) -> std::result::Result<JsonVal, &'static str> {
        self.i += 1; // '['
        self.ws();
        let mut items = Vec::new();
        if self.b.get(self.i) == Some(&b']') {
            self.i += 1;
            return Ok(JsonVal::Arr(items));
        }
        loop {
            items.push(self.val(depth)?);
            self.ws();
            match self.b.get(self.i) {
                Some(b',') => self.i += 1,
                Some(b']') => {
                    self.i += 1;
                    return Ok(JsonVal::Arr(items));
                }
                _ => return Err("expected ',' or ']'"),
            }
        }
    }

    fn object(&mut self, depth: usize) -> std::result::Result<JsonVal, &'static str> {
        self.i += 1; // '{'
        self.ws();
        let mut fields = Vec::new();
        if self.b.get(self.i) == Some(&b'}') {
            self.i += 1;
            return Ok(JsonVal::Obj(fields));
        }
        loop {
            self.ws();
            if self.b.get(self.i) != Some(&b'"') {
                return Err("expected string key");
            }
            let k = self.string()?;
            self.ws();
            if self.b.get(self.i) != Some(&b':') {
                return Err("expected ':'");
            }
            self.i += 1;
            let v = self.val(depth)?;
            fields.push((k, v));
            self.ws();
            match self.b.get(self.i) {
                Some(b',') => self.i += 1,
                Some(b'}') => {
                    self.i += 1;
                    return Ok(JsonVal::Obj(fields));
                }
                _ => return Err("expected ',' or '}'"),
            }
        }
    }
}
