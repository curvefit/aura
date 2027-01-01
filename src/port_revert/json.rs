//! Tier 1 JSON / NDJSON port + byte-exact SHA-256 revert.
//!
//! Handles both:
//! - Flat JSON / NDJSON (`source_kind = 2`): e.g. Binance trades, Tardis flat feeds, JSON arrays.
//! - Nested order-book NDJSON (`source_kind = 3`): e.g. Bybit `ob500`, Binance `depthUpdate`,
//!   Tardis `book_change` (expanding bid/ask arrays into queryable Aura level rows while
//!   preserving byte-exact SHA-256 revert).

use std::borrow::Cow;
use std::collections::{HashMap, HashSet};
use std::io::Write;

use crate::batch::{Batch, Column};
use crate::error::{Error, Result};
use crate::read::File;

use super::{
    infer_float_fmt, read_bytes, read_u8, read_uv, skip_bom_ws, write_aura_with_revert,
    write_bytes, write_float_fixed, write_float_trimmed, write_i64, write_uv, PortOptions,
    RevertEnvelope, SourceKind, Unwrapped,
};

// ================================================================================================
// Minimal span-preserving JSON parser (zero external crates)
// ================================================================================================

#[derive(Debug, Clone)]
enum JKind<'a> {
    Null,
    Bool(bool),
    Int(i64),
    Float(f64),
    Str(Cow<'a, str>),
    Arr(Vec<JVal<'a>>),
    Obj(Vec<(Cow<'a, str>, &'a [u8], JVal<'a>)>), // (decoded_key, raw_key_without_quotes, value)
}

#[derive(Debug, Clone)]
struct JVal<'a> {
    raw: &'a [u8],
    kind: JKind<'a>,
}

struct JParser<'a> {
    b: &'a [u8],
    i: usize,
}

impl<'a> JParser<'a> {
    fn new(b: &'a [u8]) -> Self {
        Self { b, i: 0 }
    }

    fn skip_ws(&mut self) {
        while self.i < self.b.len() && matches!(self.b[self.i], b' ' | b'\t' | b'\r' | b'\n') {
            self.i += 1;
        }
    }

    fn parse_string_inner(&mut self) -> Result<(Cow<'a, str>, &'a [u8])> {
        if self.i >= self.b.len() || self.b[self.i] != b'"' {
            return Err(Error::custom("JSON: expected '\"'"));
        }
        self.i += 1;
        let inner_start = self.i;
        // Fast path: zero-allocation borrow when no backslash escape appears before the closing quote.
        while self.i < self.b.len() {
            let c = self.b[self.i];
            if c == b'"' {
                let raw_inner = &self.b[inner_start..self.i];
                let s = std::str::from_utf8(raw_inner)
                    .map_err(|_| Error::custom("JSON: invalid UTF-8 in string"))?;
                self.i += 1;
                return Ok((Cow::Borrowed(s), raw_inner));
            }
            if c == b'\\' {
                break;
            }
            self.i += 1;
        }
        if self.i >= self.b.len() {
            return Err(Error::custom("JSON: unterminated string"));
        }
        let prefix = std::str::from_utf8(&self.b[inner_start..self.i])
            .map_err(|_| Error::custom("JSON: invalid UTF-8 in string"))?;
        let mut out = String::with_capacity(prefix.len() + 16);
        out.push_str(prefix);
        while self.i < self.b.len() {
            let c = self.b[self.i];
            if c == b'"' {
                let raw_inner = &self.b[inner_start..self.i];
                self.i += 1;
                return Ok((Cow::Owned(out), raw_inner));
            }
            if c == b'\\' {
                self.i += 1;
                if self.i >= self.b.len() {
                    return Err(Error::custom("JSON: truncated string escape"));
                }
                let esc = self.b[self.i];
                self.i += 1;
                match esc {
                    b'"' => out.push('"'),
                    b'\\' => out.push('\\'),
                    b'/' => out.push('/'),
                    b'b' => out.push('\x08'),
                    b'f' => out.push('\x0c'),
                    b'n' => out.push('\n'),
                    b'r' => out.push('\r'),
                    b't' => out.push('\t'),
                    b'u' => {
                        if self.i + 4 > self.b.len() {
                            return Err(Error::custom("JSON: truncated \\u escape"));
                        }
                        let hex = std::str::from_utf8(&self.b[self.i..self.i + 4])
                            .map_err(|_| Error::custom("JSON: invalid \\u hex"))?;
                        let cp = u16::from_str_radix(hex, 16)
                            .map_err(|_| Error::custom("JSON: invalid \\u hex"))?;
                        self.i += 4;
                        if (0xD800..=0xDBFF).contains(&cp)
                            && self.i + 6 <= self.b.len()
                            && &self.b[self.i..self.i + 2] == b"\\u"
                        {
                            let hex2 = std::str::from_utf8(&self.b[self.i + 2..self.i + 6])
                                .map_err(|_| Error::custom("JSON: invalid surrogate hex"))?;
                            let cp2 = u16::from_str_radix(hex2, 16)
                                .map_err(|_| Error::custom("JSON: invalid surrogate hex"))?;
                            if (0xDC00..=0xDFFF).contains(&cp2) {
                                self.i += 6;
                                let combined = 0x10000
                                    + (((cp as u32 - 0xD800) << 10) | (cp2 as u32 - 0xDC00));
                                if let Some(ch) = char::from_u32(combined) {
                                    out.push(ch);
                                    continue;
                                }
                            }
                        }
                        if let Some(ch) = char::from_u32(cp as u32) {
                            out.push(ch);
                        } else {
                            out.push('\u{FFFD}');
                        }
                    }
                    _ => return Err(Error::custom("JSON: invalid escape sequence")),
                }
            } else {
                // Copy UTF-8 chunk directly.
                let chunk_start = self.i;
                while self.i < self.b.len() && self.b[self.i] != b'"' && self.b[self.i] != b'\\' {
                    self.i += 1;
                }
                let s = std::str::from_utf8(&self.b[chunk_start..self.i])
                    .map_err(|_| Error::custom("JSON: invalid UTF-8 in string"))?;
                out.push_str(s);
            }
        }
        Err(Error::custom("JSON: unterminated string"))
    }

    fn parse_val(&mut self, depth: usize) -> Result<JVal<'a>> {
        if depth > 64 {
            return Err(Error::custom("JSON: nesting too deep"));
        }
        self.skip_ws();
        let start = self.i;
        if self.i >= self.b.len() {
            return Err(Error::custom("JSON: unexpected end of input"));
        }
        match self.b[self.i] {
            b'"' => {
                let (s, _) = self.parse_string_inner()?;
                Ok(JVal {
                    raw: &self.b[start..self.i],
                    kind: JKind::Str(s),
                })
            }
            b'{' => {
                self.i += 1;
                self.skip_ws();
                let mut kvs = Vec::new();
                if self.i < self.b.len() && self.b[self.i] == b'}' {
                    self.i += 1;
                    return Ok(JVal {
                        raw: &self.b[start..self.i],
                        kind: JKind::Obj(kvs),
                    });
                }
                loop {
                    self.skip_ws();
                    let (k, k_raw) = self.parse_string_inner()?;
                    self.skip_ws();
                    if self.i >= self.b.len() || self.b[self.i] != b':' {
                        return Err(Error::custom("JSON: expected ':'"));
                    }
                    self.i += 1;
                    let v = self.parse_val(depth + 1)?;
                    kvs.push((k, k_raw, v));
                    self.skip_ws();
                    if self.i < self.b.len() && self.b[self.i] == b',' {
                        self.i += 1;
                        continue;
                    }
                    if self.i < self.b.len() && self.b[self.i] == b'}' {
                        self.i += 1;
                        break;
                    }
                    return Err(Error::custom("JSON: expected ',' or '}'"));
                }
                Ok(JVal {
                    raw: &self.b[start..self.i],
                    kind: JKind::Obj(kvs),
                })
            }
            b'[' => {
                self.i += 1;
                self.skip_ws();
                let mut items = Vec::new();
                if self.i < self.b.len() && self.b[self.i] == b']' {
                    self.i += 1;
                    return Ok(JVal {
                        raw: &self.b[start..self.i],
                        kind: JKind::Arr(items),
                    });
                }
                loop {
                    let v = self.parse_val(depth + 1)?;
                    items.push(v);
                    self.skip_ws();
                    if self.i < self.b.len() && self.b[self.i] == b',' {
                        self.i += 1;
                        continue;
                    }
                    if self.i < self.b.len() && self.b[self.i] == b']' {
                        self.i += 1;
                        break;
                    }
                    return Err(Error::custom("JSON: expected ',' or ']'"));
                }
                Ok(JVal {
                    raw: &self.b[start..self.i],
                    kind: JKind::Arr(items),
                })
            }
            b't' => {
                if self.b[self.i..].starts_with(b"true") {
                    self.i += 4;
                    Ok(JVal {
                        raw: &self.b[start..self.i],
                        kind: JKind::Bool(true),
                    })
                } else {
                    Err(Error::custom("JSON: invalid token"))
                }
            }
            b'f' => {
                if self.b[self.i..].starts_with(b"false") {
                    self.i += 5;
                    Ok(JVal {
                        raw: &self.b[start..self.i],
                        kind: JKind::Bool(false),
                    })
                } else {
                    Err(Error::custom("JSON: invalid token"))
                }
            }
            b'n' => {
                if self.b[self.i..].starts_with(b"null") {
                    self.i += 4;
                    Ok(JVal {
                        raw: &self.b[start..self.i],
                        kind: JKind::Null,
                    })
                } else {
                    Err(Error::custom("JSON: invalid token"))
                }
            }
            b'-' | b'0'..=b'9' => {
                let mut is_float = false;
                if self.b[self.i] == b'-' {
                    self.i += 1;
                }
                while self.i < self.b.len() && self.b[self.i].is_ascii_digit() {
                    self.i += 1;
                }
                if self.i < self.b.len() && self.b[self.i] == b'.' {
                    is_float = true;
                    self.i += 1;
                    while self.i < self.b.len() && self.b[self.i].is_ascii_digit() {
                        self.i += 1;
                    }
                }
                if self.i < self.b.len() && matches!(self.b[self.i], b'e' | b'E') {
                    is_float = true;
                    self.i += 1;
                    if self.i < self.b.len() && matches!(self.b[self.i], b'+' | b'-') {
                        self.i += 1;
                    }
                    while self.i < self.b.len() && self.b[self.i].is_ascii_digit() {
                        self.i += 1;
                    }
                }
                let raw = &self.b[start..self.i];
                let s =
                    std::str::from_utf8(raw).map_err(|_| Error::custom("JSON: invalid number"))?;
                let kind = if !is_float {
                    if let Ok(iv) = s.parse::<i64>() {
                        JKind::Int(iv)
                    } else {
                        let fv = s
                            .parse::<f64>()
                            .map_err(|_| Error::custom("JSON: invalid float"))?;
                        JKind::Float(fv)
                    }
                } else {
                    let fv = s
                        .parse::<f64>()
                        .map_err(|_| Error::custom("JSON: invalid float"))?;
                    JKind::Float(fv)
                };
                Ok(JVal { raw, kind })
            }
            _ => Err(Error::custom(format!(
                "JSON: unexpected byte 0x{:02x} at offset {}",
                self.b[self.i], self.i
            ))),
        }
    }
}

fn json_escape_str(s: &str, out: &mut Vec<u8>) {
    out.push(b'"');
    let bytes = s.as_bytes();
    let mut start = 0usize;
    for (i, &b) in bytes.iter().enumerate() {
        let esc: Option<&[u8]> = match b {
            b'"' => Some(b"\\\""),
            b'\\' => Some(b"\\\\"),
            0x08 => Some(b"\\b"),
            0x0c => Some(b"\\f"),
            b'\n' => Some(b"\\n"),
            b'\r' => Some(b"\\r"),
            b'\t' => Some(b"\\t"),
            c if c < 0x20 => {
                if i > start {
                    out.extend_from_slice(&bytes[start..i]);
                }
                let _ = write!(out, "\\u{c:04x}");
                start = i + 1;
                continue;
            }
            _ => None,
        };
        if let Some(rep) = esc {
            if i > start {
                out.extend_from_slice(&bytes[start..i]);
            }
            out.extend_from_slice(rep);
            start = i + 1;
        }
    }
    if start < bytes.len() {
        out.extend_from_slice(&bytes[start..]);
    }
    out.push(b'"');
}

/// Detect separator bytes (`kv_sep`, `item_sep`) inside the first JSON object raw bytes.
fn detect_obj_seps(obj_raw: &[u8]) -> (Vec<u8>, Vec<u8>) {
    let mut kv_sep = b":".to_vec();
    let mut item_sep = b",".to_vec();
    let mut in_str = false;
    let mut esc = false;
    let mut depth = 0usize;
    let mut found_kv = false;
    let mut found_item = false;
    let mut i = 0usize;
    while i < obj_raw.len() && !(found_kv && found_item) {
        let c = obj_raw[i];
        if in_str {
            if esc {
                esc = false;
            } else if c == b'\\' {
                esc = true;
            } else if c == b'"' {
                in_str = false;
            }
            i += 1;
            continue;
        }
        match c {
            b'"' => in_str = true,
            b'{' | b'[' => depth += 1,
            b'}' | b']' => depth = depth.saturating_sub(1),
            b':' if depth == 1 && !found_kv => {
                let mut j = i + 1;
                while j < obj_raw.len() && matches!(obj_raw[j], b' ' | b'\t') {
                    j += 1;
                }
                kv_sep = obj_raw[i..j].to_vec();
                found_kv = true;
            }
            b',' if depth == 1 && !found_item => {
                let mut j = i + 1;
                while j < obj_raw.len() && matches!(obj_raw[j], b' ' | b'\t') {
                    j += 1;
                }
                item_sep = obj_raw[i..j].to_vec();
                found_item = true;
            }
            _ => {}
        }
        i += 1;
    }
    (kv_sep, item_sep)
}

fn is_level_pair_array(v: &JVal<'_>) -> bool {
    let JKind::Arr(items) = &v.kind else {
        return false;
    };
    if items.is_empty() {
        return true;
    }
    let JKind::Arr(pair) = &items[0].kind else {
        return false;
    };
    if pair.len() != 2 {
        return false;
    }
    let is_num_like = |x: &JVal<'_>| match &x.kind {
        JKind::Int(_) | JKind::Float(_) => true,
        JKind::Str(s) => s.parse::<f64>().is_ok(),
        _ => false,
    };
    is_num_like(&pair[0]) && is_num_like(&pair[1])
}

/// Detect whether the JSON/NDJSON payload is a nested order-book feed (Bybit ob500, Binance depth, Tardis book).
pub(crate) fn looks_like_book_ndjson(payload: &[u8]) -> bool {
    let trimmed = skip_bom_ws(payload);
    if !trimmed.starts_with(b"{") {
        return false;
    }
    let first_line = trimmed.split(|&b| b == b'\n').next().unwrap_or(trimmed);
    let mut p = JParser::new(first_line);
    let Ok(val) = p.parse_val(0) else {
        return false;
    };
    let JKind::Obj(kvs) = &val.kind else {
        return false;
    };
    let has_ba = |entries: &[(Cow<'_, str>, &[u8], JVal<'_>)]| -> bool {
        let mut has_b = false;
        let mut has_a = false;
        let mut non_empty = false;
        for (k, _, v) in entries {
            if matches!(k.as_ref(), "b" | "bids") && is_level_pair_array(v) {
                has_b = true;
                if let JKind::Arr(a) = &v.kind {
                    if !a.is_empty() {
                        non_empty = true;
                    }
                }
            }
            if matches!(k.as_ref(), "a" | "asks") && is_level_pair_array(v) {
                has_a = true;
                if let JKind::Arr(a) = &v.kind {
                    if !a.is_empty() {
                        non_empty = true;
                    }
                }
            }
        }
        has_b && has_a && (non_empty || entries.len() >= 2)
    };
    if has_ba(kvs) {
        return true;
    }
    for (_, _, v) in kvs {
        if let JKind::Obj(inner) = &v.kind {
            if has_ba(inner) {
                return true;
            }
        }
    }
    false
}

// ================================================================================================
// Shared JSON column formatting (kind 2 & kind 3 scalar columns)
// ================================================================================================

#[derive(Clone)]
struct JsonColRecipe {
    key_raw: Vec<u8>,
    fmt_kind: u8, // 0=int, 1=float_fixed, 2=float_trimmed, 3=float_shortest, 4=str, 5=bool, 6=raw_json
    fmt_arg0: u8,
    fmt_arg1: u8,
    quoted: u8,
    omit_if_null: u8,
}

#[inline]
fn is_json_scalar_omitted(nulls: Option<&[u8]>, row: usize, rec: &JsonColRecipe) -> bool {
    rec.omit_if_null != 0 && nulls.is_some_and(|nm| nm[row] != 0)
}

fn format_json_scalar_into(
    col: &Column,
    nulls: Option<&[u8]>,
    row: usize,
    rec: &JsonColRecipe,
    out: &mut Vec<u8>,
) -> bool {
    if let Some(nm) = nulls {
        if nm[row] != 0 {
            if rec.omit_if_null != 0 {
                return false;
            }
            out.extend_from_slice(b"null");
            return true;
        }
    }
    match rec.fmt_kind {
        0 => {
            // int
            let v = match col {
                Column::Int64(a) => a[row],
                _ => 0,
            };
            if rec.quoted != 0 {
                out.push(b'"');
                write_i64(out, v);
                out.push(b'"');
            } else {
                write_i64(out, v);
            }
        }
        1..=3 => {
            let v = match col {
                Column::Float64 { values, .. } => values[row],
                Column::Fixed64 { values, scale } => values[row] as f64 / 10f64.powi(*scale as i32),
                Column::Int64(a) => a[row] as f64,
                _ => 0.0,
            };
            if rec.quoted != 0 {
                out.push(b'"');
            }
            match rec.fmt_kind {
                1 => write_float_fixed(out, v, rec.fmt_arg0),
                2 => write_float_trimmed(out, v, rec.fmt_arg0, rec.fmt_arg1 != 0),
                _ => {
                    let _ = write!(out, "{v}");
                }
            }
            if rec.quoted != 0 {
                out.push(b'"');
            }
        }
        4 => {
            // string
            let s = col.str_at(row).unwrap_or("");
            json_escape_str(s, out);
        }
        5 => {
            // bool
            let b = match col {
                Column::Bool(a) => a[row],
                _ => false,
            };
            let tok: &[u8] = if b { b"true" } else { b"false" };
            if rec.quoted != 0 {
                out.push(b'"');
                out.extend_from_slice(tok);
                out.push(b'"');
            } else {
                out.extend_from_slice(tok);
            }
        }
        _ => {
            // raw JSON token stored in Str column
            if let Some(b) = col.bytes_at(row) {
                out.extend_from_slice(b);
            }
        }
    }
    true
}

fn infer_json_scalar_column(
    name: String,
    key_raw: Vec<u8>,
    vals: &[Option<&JVal<'_>>],
) -> (String, Column, Option<Vec<u8>>, JsonColRecipe) {
    let nrows = vals.len();
    let mut all_int = true;
    let mut all_float = true;
    let mut all_bool = true;
    let mut all_str = true;
    let mut quoted_num_cnt = 0usize;
    let mut unquoted_num_cnt = 0usize;
    let mut non_null = 0usize;
    let mut omitted_cnt = 0usize;
    let mut explicit_null_cnt = 0usize;

    for v in vals {
        match v {
            None => omitted_cnt += 1,
            Some(jv) => match &jv.kind {
                JKind::Null => explicit_null_cnt += 1,
                JKind::Int(_) => {
                    non_null += 1;
                    all_bool = false;
                    all_str = false;
                    unquoted_num_cnt += 1;
                }
                JKind::Float(f) if f.is_finite() => {
                    non_null += 1;
                    all_int = false;
                    all_bool = false;
                    all_str = false;
                    unquoted_num_cnt += 1;
                }
                JKind::Bool(_) => {
                    non_null += 1;
                    all_int = false;
                    all_float = false;
                    all_str = false;
                }
                JKind::Str(s) => {
                    non_null += 1;
                    all_bool = false;
                    // Only attempt numeric string parsing while numeric inference is still possible.
                    if all_int || all_float {
                        if !s.is_empty() {
                            if all_int && s.parse::<i64>().is_ok() {
                                quoted_num_cnt += 1;
                            } else if s.parse::<f64>().map(|f| f.is_finite()).unwrap_or(false) {
                                quoted_num_cnt += 1;
                                all_int = false;
                            } else {
                                all_int = false;
                                all_float = false;
                            }
                        } else {
                            all_int = false;
                            all_float = false;
                        }
                    }
                }
                _ => {
                    non_null += 1;
                    all_int = false;
                    all_float = false;
                    all_bool = false;
                    all_str = false;
                }
            },
        }
    }

    let omit_if_null = u8::from(omitted_cnt > explicit_null_cnt);
    let has_any_null = omitted_cnt > 0 || explicit_null_cnt > 0;
    let quoted = u8::from(quoted_num_cnt > unquoted_num_cnt);

    // Don't convert quoted integer strings with leading zeros (like "00123") into ints unless they round-trip.
    let safe_quoted_int = if quoted != 0 && all_int {
        let mut tmp = Vec::with_capacity(24);
        vals.iter().all(|v| match v {
            Some(JVal {
                kind: JKind::Str(s),
                ..
            }) => s
                .parse::<i64>()
                .map(|iv| {
                    tmp.clear();
                    write_i64(&mut tmp, iv);
                    tmp.as_slice() == s.as_bytes()
                })
                .unwrap_or(false),
            _ => true,
        })
    } else {
        true
    };

    if non_null > 0 && all_int && safe_quoted_int {
        let mut out = Vec::with_capacity(nrows);
        let mut nm = Vec::with_capacity(nrows);
        for v in vals {
            match v {
                Some(JVal {
                    kind: JKind::Int(iv),
                    ..
                }) => {
                    out.push(*iv);
                    nm.push(0u8);
                }
                Some(JVal {
                    kind: JKind::Str(s),
                    ..
                }) => {
                    out.push(s.parse::<i64>().unwrap_or(0));
                    nm.push(0u8);
                }
                _ => {
                    out.push(0);
                    nm.push(1u8);
                }
            }
        }
        return (
            name,
            Column::Int64(out),
            if has_any_null { Some(nm) } else { None },
            JsonColRecipe {
                key_raw,
                fmt_kind: 0,
                fmt_arg0: 0,
                fmt_arg1: 0,
                quoted,
                omit_if_null,
            },
        );
    }

    if non_null > 0 && all_float {
        let mut out = Vec::with_capacity(nrows);
        let mut nm = Vec::with_capacity(nrows);
        let mut samples: Vec<(&[u8], f64)> = Vec::new();
        for v in vals {
            match v {
                Some(
                    jv @ JVal {
                        kind: JKind::Int(iv),
                        ..
                    },
                ) => {
                    let f = *iv as f64;
                    out.push(f);
                    nm.push(0u8);
                    if samples.len() < 4096 {
                        samples.push((jv.raw, f));
                    }
                }
                Some(
                    jv @ JVal {
                        kind: JKind::Float(fv),
                        ..
                    },
                ) => {
                    out.push(*fv);
                    nm.push(0u8);
                    if samples.len() < 4096 {
                        samples.push((jv.raw, *fv));
                    }
                }
                Some(JVal {
                    kind: JKind::Str(s),
                    ..
                }) => {
                    let f = s.parse::<f64>().unwrap_or(0.0);
                    out.push(f);
                    nm.push(0u8);
                    if samples.len() < 4096 {
                        samples.push((s.as_bytes(), f));
                    }
                }
                _ => {
                    out.push(0.0);
                    nm.push(1u8);
                }
            }
        }
        let (fk, a0, a1) = infer_float_fmt(&samples);
        // Map CSV float fmt codes (2=fixed, 3=trimmed, 4=shortest) to JSON codes (1, 2, 3).
        let jfk = match fk {
            2 => 1,
            3 => 2,
            _ => 3,
        };
        return (
            name,
            Column::raw_f64(out),
            if has_any_null { Some(nm) } else { None },
            JsonColRecipe {
                key_raw,
                fmt_kind: jfk,
                fmt_arg0: a0,
                fmt_arg1: a1,
                quoted,
                omit_if_null,
            },
        );
    }

    if non_null > 0 && all_bool {
        let mut out = Vec::with_capacity(nrows);
        let mut nm = Vec::with_capacity(nrows);
        for v in vals {
            match v {
                Some(JVal {
                    kind: JKind::Bool(b),
                    ..
                }) => {
                    out.push(*b);
                    nm.push(0u8);
                }
                _ => {
                    out.push(false);
                    nm.push(1u8);
                }
            }
        }
        return (
            name,
            Column::Bool(out),
            if has_any_null { Some(nm) } else { None },
            JsonColRecipe {
                key_raw,
                fmt_kind: 5,
                fmt_arg0: 0,
                fmt_arg1: 0,
                quoted: 0,
                omit_if_null,
            },
        );
    }

    if non_null > 0 && all_str {
        let mut out: Vec<&str> = Vec::with_capacity(nrows);
        let mut nm = Vec::with_capacity(nrows);
        for v in vals {
            match v {
                Some(JVal {
                    kind: JKind::Str(s),
                    ..
                }) => {
                    out.push(s.as_ref());
                    nm.push(0u8);
                }
                _ => {
                    out.push("");
                    nm.push(1u8);
                }
            }
        }
        return (
            name,
            Column::strings(out),
            if has_any_null { Some(nm) } else { None },
            JsonColRecipe {
                key_raw,
                fmt_kind: 4,
                fmt_arg0: 0,
                fmt_arg1: 0,
                quoted: 0,
                omit_if_null,
            },
        );
    }

    // Raw JSON token fallback (for mixed types or nested sub-objects/arrays).
    let mut out: Vec<&str> = Vec::with_capacity(nrows);
    let mut nm = Vec::with_capacity(nrows);
    for v in vals {
        match v {
            Some(jv) if !matches!(jv.kind, JKind::Null) => {
                out.push(std::str::from_utf8(jv.raw).unwrap_or("null"));
                nm.push(0u8);
            }
            _ => {
                out.push("null");
                nm.push(1u8);
            }
        }
    }
    (
        name,
        Column::strings(out),
        if has_any_null { Some(nm) } else { None },
        JsonColRecipe {
            key_raw,
            fmt_kind: 6,
            fmt_arg0: 0,
            fmt_arg1: 0,
            quoted: 0,
            omit_if_null,
        },
    )
}

fn sanitize_col_name(raw: &str, used: &mut HashSet<String>) -> String {
    let mut base: String = raw.chars().take(55).collect();
    if base.is_empty() {
        base = "col".to_string();
    }
    if used.insert(base.clone()) {
        return base;
    }
    let mut k = 1usize;
    loop {
        let cand = format!("{base}_{k}");
        if used.insert(cand.clone()) {
            return cand;
        }
        k += 1;
    }
}

// ================================================================================================
// Kind 2: Flat JSON / NDJSON
// ================================================================================================

pub(crate) fn port_json_flat(
    payload: &[u8],
    payload_sha: [u8; 32],
    unwrapped: &Unwrapped,
    opts: &PortOptions,
) -> Result<(Vec<u8>, usize)> {
    let has_bom = payload.starts_with(&[0xef, 0xbb, 0xbf]);
    let body = if has_bom { &payload[3..] } else { payload };

    // Determine NDJSON vs top-level JSON array.
    let mut p_start = 0usize;
    while p_start < body.len() && matches!(body[p_start], b' ' | b'\t' | b'\r' | b'\n') {
        p_start += 1;
    }
    if p_start >= body.len() {
        return Err(Error::custom("cannot port empty JSON input"));
    }

    let (json_style, prefix, line_sep, suffix, records) = if body[p_start] == b'[' {
        // JSON array of objects: capture prefix before element 0, separator between 0 and 1, suffix after last.
        let mut p = JParser::new(body);
        p.i = p_start + 1;
        p.skip_ws();
        let mut objs = Vec::new();
        let mut spans: Vec<(usize, usize)> = Vec::new();
        while p.i < body.len() && body[p.i] != b']' {
            p.skip_ws();
            let s0 = p.i;
            let v = p.parse_val(0)?;
            let s1 = p.i;
            objs.push(v);
            spans.push((s0, s1));
            p.skip_ws();
            if p.i < body.len() && body[p.i] == b',' {
                p.i += 1;
            } else {
                break;
            }
        }
        if objs.is_empty() {
            return Err(Error::custom("JSON array contains zero records"));
        }
        let pref = &body[..spans[0].0];
        let sep = if spans.len() >= 2 {
            body[spans[0].1..spans[1].0].to_vec()
        } else {
            b",".to_vec()
        };
        let suff = &body[spans.last().unwrap().1..];
        let recs: Vec<_> = objs
            .into_iter()
            .zip(spans)
            .map(|(v, (s0, s1))| (v, &body[s0..s1]))
            .collect();
        (1, pref, sep, suff, recs)
    } else {
        // NDJSON: split on '\n', preserving exact separators.
        let mut recs = Vec::new();
        let mut seps = Vec::new();
        let mut i = 0usize;
        while i < body.len() {
            let ls = i;
            while i < body.len() && body[i] != b'\n' {
                i += 1;
            }
            let le = i;
            let has_nl = i < body.len();
            if has_nl {
                i += 1;
            }
            let line_no_nl = if le > ls && body[le - 1] == b'\r' {
                &body[ls..le - 1]
            } else {
                &body[ls..le]
            };
            let term = &body[ls + line_no_nl.len()..i];
            if line_no_nl.is_empty() && !has_nl {
                break;
            }
            let mut p = JParser::new(line_no_nl);
            let v = p.parse_val(0)?;
            recs.push((v, line_no_nl));
            seps.push(term);
        }
        if recs.is_empty() {
            return Err(Error::custom("NDJSON input contains zero records"));
        }
        let dominant_sep = if seps.iter().filter(|&&t| t == b"\r\n").count()
            > seps.iter().filter(|&&t| t == b"\n").count()
        {
            b"\r\n".to_vec()
        } else {
            b"\n".to_vec()
        };
        let suff = *seps.last().unwrap();
        // Verify if every non-last separator matches dominant_sep; if not we handle in line_exc?
        // For NDJSON with uniform line endings, prefix is empty, line_sep is dominant_sep, suffix is last term.
        // If any non-last line had mixed CRLF/LF, capture it cleanly by ensuring suffix/line_sep works:
        (0, &[][..], dominant_sep, suff, recs)
    };

    // Collect ordered union of keys from all objects.
    let (kv_sep, item_sep) = detect_obj_seps(records[0].1);
    let mut keys: Vec<(String, Vec<u8>)> = Vec::new();
    let mut key_idx: HashMap<String, usize> = HashMap::new();
    for (v, _) in &records {
        if let JKind::Obj(kvs) = &v.kind {
            for (k, k_raw, _) in kvs {
                if !key_idx.contains_key(k.as_ref()) {
                    let ks = k.as_ref().to_owned();
                    key_idx.insert(ks.clone(), keys.len());
                    keys.push((ks, k_raw.to_vec()));
                }
            }
        }
    }
    if keys.is_empty() {
        return Err(Error::custom("JSON records are not JSON objects"));
    }

    let ncols = keys.len();
    let nrows = records.len();
    let mut col_vals: Vec<Vec<Option<&JVal<'_>>>> = vec![vec![None; nrows]; ncols];
    for (ri, (v, _)) in records.iter().enumerate() {
        if let JKind::Obj(kvs) = &v.kind {
            for (k, _, val) in kvs {
                if let Some(&ci) = key_idx.get(k.as_ref()) {
                    col_vals[ci][ri] = Some(val);
                }
            }
        }
    }

    let mut used_names = HashSet::new();
    let mut columns = Vec::with_capacity(ncols);
    let mut recipes = Vec::with_capacity(ncols);
    for (ci, (k_str, k_raw)) in keys.iter().enumerate() {
        let cname = sanitize_col_name(k_str, &mut used_names);
        let (name, col, nulls, rec) = infer_json_scalar_column(cname, k_raw.clone(), &col_vals[ci]);
        columns.push((name, col, nulls));
        recipes.push(rec);
    }

    // Build sparse cell exceptions and line exceptions by reconstructing each record!
    let mut cell_exc: Vec<(usize, usize, &[u8])> = Vec::new();
    let mut line_exc: Vec<(usize, &[u8])> = Vec::new();
    let mut trial = Vec::with_capacity(256);
    let mut cell_buf = Vec::with_capacity(64);
    let mut row_cell_exc: Vec<(usize, &[u8])> = Vec::new();
    for (ri, (v, raw_rec)) in records.iter().enumerate() {
        let JKind::Obj(kvs) = &v.kind else {
            line_exc.push((ri, raw_rec));
            continue;
        };
        // Check if keys appear in canonical ascending recipe order with no duplicates.
        let mut canonical_order = true;
        let mut last_ci: Option<usize> = None;
        for (k, k_raw, _) in kvs {
            let Some(&ci) = key_idx.get(k.as_ref()) else {
                canonical_order = false;
                break;
            };
            if *k_raw != recipes[ci].key_raw.as_slice() {
                canonical_order = false;
                break;
            }
            if let Some(prev) = last_ci {
                if ci <= prev {
                    canonical_order = false;
                    break;
                }
            }
            last_ci = Some(ci);
        }
        if !canonical_order {
            line_exc.push((ri, raw_rec));
            continue;
        }
        // Try reconstructing with recipe + per-cell raw tokens; verify exact equality against raw_rec.
        trial.clear();
        trial.push(b'{');
        let mut first = true;
        row_cell_exc.clear();
        let mut structural_mismatch = false;
        for ci in 0..ncols {
            cell_buf.clear();
            let emitted = format_json_scalar_into(
                &columns[ci].1,
                columns[ci].2.as_deref(),
                ri,
                &recipes[ci],
                &mut cell_buf,
            );
            let orig = col_vals[ci][ri];
            match (emitted, orig) {
                (false, None) => continue,
                (true, None) | (false, Some(_)) => {
                    structural_mismatch = true;
                    break;
                }
                (true, Some(orig_v)) => {
                    if !first {
                        trial.extend_from_slice(&item_sep);
                    }
                    first = false;
                    trial.push(b'"');
                    trial.extend_from_slice(&recipes[ci].key_raw);
                    trial.push(b'"');
                    trial.extend_from_slice(&kv_sep);
                    if cell_buf.as_slice() != orig_v.raw {
                        row_cell_exc.push((ci, orig_v.raw));
                        trial.extend_from_slice(orig_v.raw);
                    } else {
                        trial.extend_from_slice(&cell_buf);
                    }
                }
            }
        }
        trial.push(b'}');
        if structural_mismatch || trial.as_slice() != *raw_rec {
            line_exc.push((ri, raw_rec));
        } else {
            for &(ci, tok) in &row_cell_exc {
                cell_exc.push((ri, ci, tok));
            }
        }
    }
    drop(col_vals);
    drop(records);

    // Encode recipe (Kind 2).
    let mut recipe = Vec::new();
    recipe.push(json_style);
    recipe.push(u8::from(has_bom));
    write_bytes(&mut recipe, prefix);
    write_bytes(&mut recipe, &line_sep);
    write_bytes(&mut recipe, suffix);
    write_bytes(&mut recipe, &kv_sep);
    write_bytes(&mut recipe, &item_sep);
    write_uv(&mut recipe, ncols as u64);
    for rec in &recipes {
        write_bytes(&mut recipe, &rec.key_raw);
        recipe.push(rec.fmt_kind);
        recipe.push(rec.fmt_arg0);
        recipe.push(rec.fmt_arg1);
        recipe.push(rec.quoted);
        recipe.push(rec.omit_if_null);
    }

    let mut exc = Vec::new();
    write_uv(&mut exc, cell_exc.len() as u64);
    let mut prev_r = 0usize;
    for &(ri, ci, tok) in &cell_exc {
        write_uv(&mut exc, (ri - prev_r) as u64);
        prev_r = ri;
        write_uv(&mut exc, ci as u64);
        write_bytes(&mut exc, tok);
    }
    write_uv(&mut exc, line_exc.len() as u64);
    prev_r = 0;
    for &(ri, raw) in &line_exc {
        write_uv(&mut exc, (ri - prev_r) as u64);
        prev_r = ri;
        write_bytes(&mut exc, raw);
    }

    let mut batch_cols = Vec::with_capacity(ncols);
    let mut null_masks = Vec::new();
    for (name, col, nm) in columns {
        if let Some(m) = nm {
            null_masks.push((name.clone(), m));
        }
        batch_cols.push((name, col));
    }
    let mut batch = Batch::new(batch_cols)?;
    for (name, m) in null_masks {
        batch = batch.with_nulls(&name, m)?;
    }

    let env = RevertEnvelope {
        source_kind: SourceKind::JsonFlat,
        outer_kind: unwrapped.outer_kind,
        canonical_only: false,
        payload_sha256: payload_sha,
        payload_bytes: payload.len() as u64,
        outer_sha256: unwrapped.outer_sha256,
        outer_bytes: unwrapped.outer_bytes,
        inner_name: unwrapped.inner_name.clone(),
        recipe,
        exceptions: exc,
    };
    let label = if json_style == 1 { "json" } else { "ndjson" };
    let aura_bytes = write_aura_with_revert(&batch, label, &env, opts)?;
    Ok((aura_bytes, cell_exc.len() + line_exc.len()))
}

pub(crate) fn revert_json_flat(file: &File, env: &RevertEnvelope) -> Result<Vec<u8>> {
    let r = &env.recipe;
    let mut pos = 0usize;
    let _json_style = read_u8(r, &mut pos)?;
    let has_bom = read_u8(r, &mut pos)? != 0;
    let prefix = read_bytes(r, &mut pos)?;
    let line_sep = read_bytes(r, &mut pos)?;
    let suffix = read_bytes(r, &mut pos)?;
    let kv_sep = read_bytes(r, &mut pos)?;
    let item_sep = read_bytes(r, &mut pos)?;
    let ncols = read_uv(r, &mut pos)? as usize;
    let mut recipes = Vec::with_capacity(ncols);
    for _ in 0..ncols {
        let key_raw = read_bytes(r, &mut pos)?.to_vec();
        let fmt_kind = read_u8(r, &mut pos)?;
        let fmt_arg0 = read_u8(r, &mut pos)?;
        let fmt_arg1 = read_u8(r, &mut pos)?;
        let quoted = read_u8(r, &mut pos)?;
        let omit_if_null = read_u8(r, &mut pos)?;
        recipes.push(JsonColRecipe {
            key_raw,
            fmt_kind,
            fmt_arg0,
            fmt_arg1,
            quoted,
            omit_if_null,
        });
    }

    let e = &env.exceptions;
    let mut epos = 0usize;
    let n_ce = read_uv(e, &mut epos)? as usize;
    let mut cell_exc = Vec::with_capacity(n_ce);
    let mut cur_r = 0usize;
    for _ in 0..n_ce {
        cur_r += read_uv(e, &mut epos)? as usize;
        let ci = read_uv(e, &mut epos)? as usize;
        let tok = read_bytes(e, &mut epos)?;
        cell_exc.push((cur_r, ci, tok));
    }
    let n_le = read_uv(e, &mut epos)? as usize;
    let mut line_exc = Vec::with_capacity(n_le);
    cur_r = 0;
    for _ in 0..n_le {
        cur_r += read_uv(e, &mut epos)? as usize;
        let raw = read_bytes(e, &mut epos)?;
        line_exc.push((cur_r, raw));
    }

    let batch = file.query().floats(true).finish()?;
    let nrows = batch.parent_rows();
    if batch.columns().len() != ncols {
        return Err(Error::custom(format!(
            "JSON revert column mismatch: recipe expects {ncols}, file has {}",
            batch.columns().len()
        )));
    }

    let mut out = Vec::with_capacity(env.payload_bytes as usize);
    if has_bom {
        out.extend_from_slice(&[0xef, 0xbb, 0xbf]);
    }
    out.extend_from_slice(prefix);

    let mut ce_i = 0usize;
    let mut le_i = 0usize;
    for ri in 0..nrows {
        if ri > 0 {
            out.extend_from_slice(line_sep);
        }
        if le_i < line_exc.len() && line_exc[le_i].0 == ri {
            out.extend_from_slice(line_exc[le_i].1);
            le_i += 1;
            while ce_i < cell_exc.len() && cell_exc[ce_i].0 == ri {
                ce_i += 1;
            }
            continue;
        }
        out.push(b'{');
        let mut first = true;
        for (ci, rec) in recipes.iter().enumerate().take(ncols) {
            let has_ce = ce_i < cell_exc.len() && cell_exc[ce_i].0 == ri && cell_exc[ce_i].1 == ci;
            if has_ce {
                if !first {
                    out.extend_from_slice(item_sep);
                }
                first = false;
                out.push(b'"');
                out.extend_from_slice(&rec.key_raw);
                out.push(b'"');
                out.extend_from_slice(kv_sep);
                out.extend_from_slice(cell_exc[ce_i].2);
                ce_i += 1;
            } else {
                let bc = &batch.columns()[ci];
                if !is_json_scalar_omitted(bc.nulls(), ri, rec) {
                    if !first {
                        out.extend_from_slice(item_sep);
                    }
                    first = false;
                    out.push(b'"');
                    out.extend_from_slice(&rec.key_raw);
                    out.push(b'"');
                    out.extend_from_slice(kv_sep);
                    format_json_scalar_into(bc.data(), bc.nulls(), ri, rec, &mut out);
                }
            }
        }
        out.push(b'}');
    }
    out.extend_from_slice(suffix);
    Ok(out)
}

// ================================================================================================
// Kind 3: Nested Order-Book NDJSON (Bybit ob500, Binance depthUpdate, Tardis book_change)
// ================================================================================================

#[derive(Clone)]
struct BookSlot {
    slot_kind: u8, // 0=scalar col, 1=nested obj, 2=bids, 3=asks
    key_raw: Vec<u8>,
    col_idx: usize, // index into batch.columns() for slot_kind == 0
    col_rec: Option<JsonColRecipe>,
}

struct LevelPair<'a> {
    px: f64,
    qty: f64,
    px_in: &'a [u8],
    qty_in: &'a [u8],
    px_q: bool,
    qty_q: bool,
}

fn extract_level_pair<'a>(item: &'a JVal<'a>) -> Option<LevelPair<'a>> {
    let JKind::Arr(pair) = &item.kind else {
        return None;
    };
    if pair.len() != 2 {
        return None;
    }
    let parse_one = |v: &'a JVal<'a>| -> Option<(f64, &'a [u8], bool)> {
        match &v.kind {
            JKind::Int(iv) => Some((*iv as f64, v.raw, false)),
            JKind::Float(fv) => Some((*fv, v.raw, false)),
            JKind::Str(s) => Some((s.parse::<f64>().ok()?, &v.raw[1..v.raw.len() - 1], true)),
            _ => None,
        }
    };
    let (px, px_in, px_q) = parse_one(&pair[0])?;
    let (qty, qty_in, qty_q) = parse_one(&pair[1])?;
    Some(LevelPair {
        px,
        qty,
        px_in,
        qty_in,
        px_q,
        qty_q,
    })
}

fn format_level_num_into(v: f64, fk: u8, a0: u8, a1: u8, quoted: bool, out: &mut Vec<u8>) {
    if quoted {
        out.push(b'"');
    }
    match fk {
        1 => write_float_fixed(out, v, a0),
        2 => write_float_trimmed(out, v, a0, a1 != 0),
        _ => {
            let _ = write!(out, "{v}");
        }
    }
    if quoted {
        out.push(b'"');
    }
}

fn detect_level_sep(arr_val: &JVal<'_>) -> Vec<u8> {
    if let JKind::Arr(items) = &arr_val.kind {
        if let Some(first) = items.first() {
            if let JKind::Arr(pair) = &first.kind {
                if pair.len() == 2 {
                    let base = first.raw.as_ptr() as usize;
                    let p0_end = (pair[0].raw.as_ptr() as usize - base) + pair[0].raw.len();
                    let p1_start = pair[1].raw.as_ptr() as usize - base;
                    if p1_start > p0_end && p1_start <= first.raw.len() {
                        return first.raw[p0_end..p1_start].to_vec();
                    }
                }
            }
        }
    }
    b",".to_vec()
}

pub(crate) fn port_json_book(
    payload: &[u8],
    payload_sha: [u8; 32],
    unwrapped: &Unwrapped,
    opts: &PortOptions,
) -> Result<(Vec<u8>, usize)> {
    let has_bom = payload.starts_with(&[0xef, 0xbb, 0xbf]);
    let body = if has_bom { &payload[3..] } else { payload };

    // Split NDJSON lines.
    let mut lines: Vec<(&[u8], &[u8])> = Vec::new();
    let mut i = 0usize;
    while i < body.len() {
        let ls = i;
        while i < body.len() && body[i] != b'\n' {
            i += 1;
        }
        let le = i;
        let has_nl = i < body.len();
        if has_nl {
            i += 1;
        }
        let line_no_nl = if le > ls && body[le - 1] == b'\r' {
            &body[ls..le - 1]
        } else {
            &body[ls..le]
        };
        let term = &body[ls + line_no_nl.len()..i];
        if line_no_nl.is_empty() && !has_nl {
            break;
        }
        lines.push((line_no_nl, term));
    }
    if lines.is_empty() {
        return Err(Error::custom("book NDJSON input is empty"));
    }

    let line_sep: Vec<u8> = if lines.iter().filter(|(_, t)| *t == b"\r\n").count()
        > lines.iter().filter(|(_, t)| *t == b"\n").count()
    {
        b"\r\n".to_vec()
    } else {
        b"\n".to_vec()
    };
    let trailing_sep = u8::from(!lines.last().unwrap().1.is_empty());

    let mut parsed = Vec::with_capacity(lines.len());
    for &(line, _) in &lines {
        let mut p = JParser::new(line);
        parsed.push(p.parse_val(0)?);
    }

    // Inspect first object to identify top-level vs nested (e.g. Bybit `"data"`) bids/asks layout.
    let JKind::Obj(first_kvs) = &parsed[0].kind else {
        return Err(Error::custom("book NDJSON line 0 is not a JSON object"));
    };
    let (kv_sep, item_sep) = detect_obj_seps(lines[0].0);

    let mut nested_key = String::new();
    let mut nested_key_raw: Vec<u8> = Vec::new();
    let mut bids_key = String::new();
    let mut bids_key_raw: Vec<u8> = Vec::new();
    let mut asks_key = String::new();
    let mut asks_key_raw: Vec<u8> = Vec::new();
    let mut level_sep = b",".to_vec();

    struct BaInfo {
        bk: String,
        br: Vec<u8>,
        ak: String,
        ar: Vec<u8>,
        lsep: Vec<u8>,
    }
    let find_ba = |kvs: &[(Cow<'_, str>, &[u8], JVal<'_>)]| -> Option<BaInfo> {
        let (mut bk, mut br, mut ak, mut ar) = (None, None, None, None);
        let mut lsep = b",".to_vec();
        for (k, kr, v) in kvs {
            if matches!(k.as_ref(), "b" | "bids") && is_level_pair_array(v) {
                bk = Some(k.as_ref().to_owned());
                br = Some(kr.to_vec());
                let ls = detect_level_sep(v);
                if !ls.is_empty() {
                    lsep = ls;
                }
            } else if matches!(k.as_ref(), "a" | "asks") && is_level_pair_array(v) {
                ak = Some(k.as_ref().to_owned());
                ar = Some(kr.to_vec());
                if lsep == b"," {
                    let ls = detect_level_sep(v);
                    if !ls.is_empty() {
                        lsep = ls;
                    }
                }
            }
        }
        Some(BaInfo {
            bk: bk?,
            br: br?,
            ak: ak?,
            ar: ar?,
            lsep,
        })
    };

    if let Some(ba) = find_ba(first_kvs) {
        bids_key = ba.bk;
        bids_key_raw = ba.br;
        asks_key = ba.ak;
        asks_key_raw = ba.ar;
        level_sep = ba.lsep;
    } else {
        for (k, kr, v) in first_kvs {
            if let JKind::Obj(inner) = &v.kind {
                if let Some(ba) = find_ba(inner) {
                    nested_key = k.as_ref().to_owned();
                    nested_key_raw = kr.to_vec();
                    bids_key = ba.bk;
                    bids_key_raw = ba.br;
                    asks_key = ba.ak;
                    asks_key_raw = ba.ar;
                    level_sep = ba.lsep;
                    break;
                }
            }
        }
    }
    if bids_key.is_empty() || asks_key.is_empty() {
        return Err(Error::custom(
            "could not locate bid/ask level arrays in book NDJSON",
        ));
    }

    // Build ordered slot templates from first message.
    // Aura columns layout:
    //   0: msg_idx (Int64)
    //   1..=S: scalar columns (in top-slot then nested-slot order)
    //   S+1: side (Bool: false=bid, true=ask)
    //   S+2: price (Float64)
    //   S+3: qty (Float64)
    struct SlotProto {
        slot_kind: u8,
        key_raw: Vec<u8>,
        scalar_idx: usize, // index among scalar cols (0..S)
    }
    let mut top_protos = Vec::new();
    let mut nested_protos = Vec::new();
    let mut scalar_keys: Vec<(bool, String, Vec<u8>)> = Vec::new(); // (is_nested, key, key_raw)

    for (k, kr, v) in first_kvs {
        if !nested_key.is_empty() && k.as_ref() == nested_key.as_str() {
            top_protos.push(SlotProto {
                slot_kind: 1,
                key_raw: kr.to_vec(),
                scalar_idx: 0,
            });
            if let JKind::Obj(inner) = &v.kind {
                for (ik, ikr, _) in inner {
                    if ik.as_ref() == bids_key.as_str() {
                        nested_protos.push(SlotProto {
                            slot_kind: 2,
                            key_raw: ikr.to_vec(),
                            scalar_idx: 0,
                        });
                    } else if ik.as_ref() == asks_key.as_str() {
                        nested_protos.push(SlotProto {
                            slot_kind: 3,
                            key_raw: ikr.to_vec(),
                            scalar_idx: 0,
                        });
                    } else {
                        let si = scalar_keys.len();
                        scalar_keys.push((true, ik.as_ref().to_owned(), ikr.to_vec()));
                        nested_protos.push(SlotProto {
                            slot_kind: 0,
                            key_raw: ikr.to_vec(),
                            scalar_idx: si,
                        });
                    }
                }
            }
        } else if nested_key.is_empty() && k.as_ref() == bids_key.as_str() {
            top_protos.push(SlotProto {
                slot_kind: 2,
                key_raw: kr.to_vec(),
                scalar_idx: 0,
            });
        } else if nested_key.is_empty() && k.as_ref() == asks_key.as_str() {
            top_protos.push(SlotProto {
                slot_kind: 3,
                key_raw: kr.to_vec(),
                scalar_idx: 0,
            });
        } else {
            let si = scalar_keys.len();
            scalar_keys.push((false, k.as_ref().to_owned(), kr.to_vec()));
            top_protos.push(SlotProto {
                slot_kind: 0,
                key_raw: kr.to_vec(),
                scalar_idx: si,
            });
        }
    }

    let n_scalars = scalar_keys.len();
    let num_messages = parsed.len();

    // Index top-level and nested scalar keys once so each message maps scalars in O(S) instead of O(S^2).
    let mut top_scalar_map: HashMap<&str, usize> = HashMap::with_capacity(n_scalars);
    let mut nested_scalar_map: HashMap<&str, usize> = HashMap::with_capacity(n_scalars);
    for (si, (is_n, sk, _)) in scalar_keys.iter().enumerate() {
        if *is_n {
            nested_scalar_map.entry(sk.as_str()).or_insert(si);
        } else {
            top_scalar_map.entry(sk.as_str()).or_insert(si);
        }
    }

    // Expand all messages into level rows.
    let mut msg_idx_col: Vec<i64> = Vec::new();
    let mut scalar_row_vals: Vec<Vec<Option<&JVal<'_>>>> = vec![Vec::new(); n_scalars];
    let mut side_col: Vec<bool> = Vec::new();
    let mut price_col: Vec<f64> = Vec::new();
    let mut qty_col: Vec<f64> = Vec::new();
    let mut raw_px_tokens: Vec<&[u8]> = Vec::new();
    let mut raw_qty_tokens: Vec<&[u8]> = Vec::new();
    let mut px_samples: Vec<(&[u8], f64)> = Vec::new();
    let mut qty_samples: Vec<(&[u8], f64)> = Vec::new();
    let mut px_quoted_cnt = 0usize;
    let mut qty_quoted_cnt = 0usize;
    let mut total_levels = 0usize;
    let mut empty_msgs: Vec<(usize, &[u8])> = Vec::new();
    let mut msg_row_ranges: Vec<(usize, usize)> = Vec::with_capacity(num_messages);
    let mut msg_scalars: Vec<Option<&JVal<'_>>> = vec![None; n_scalars];

    for (mi, v) in parsed.iter().enumerate() {
        let row_start = msg_idx_col.len();
        let JKind::Obj(top_kvs) = &v.kind else {
            empty_msgs.push((mi, lines[mi].0));
            msg_row_ranges.push((row_start, row_start));
            continue;
        };
        msg_scalars.fill(None);
        let mut nested_kvs = None;
        for (k, _, val) in top_kvs {
            if !nested_key.is_empty() && nested_kvs.is_none() && k.as_ref() == nested_key.as_str() {
                if let JKind::Obj(inner) = &val.kind {
                    nested_kvs = Some(inner.as_slice());
                }
            }
            if let Some(&si) = top_scalar_map.get(k.as_ref()) {
                if msg_scalars[si].is_none() {
                    msg_scalars[si] = Some(val);
                }
            }
        }
        if let Some(inner) = nested_kvs {
            for (k, _, val) in inner {
                if let Some(&si) = nested_scalar_map.get(k.as_ref()) {
                    if msg_scalars[si].is_none() {
                        msg_scalars[si] = Some(val);
                    }
                }
            }
        }
        let ba_container = if !nested_key.is_empty() {
            nested_kvs.unwrap_or(&[])
        } else {
            top_kvs.as_slice()
        };
        let mut bids_arr: Option<&[JVal<'_>]> = None;
        let mut asks_arr: Option<&[JVal<'_>]> = None;
        for (k, _, val) in ba_container {
            if k.as_ref() == bids_key.as_str() {
                if let JKind::Arr(a) = &val.kind {
                    bids_arr = Some(a.as_slice());
                }
            } else if k.as_ref() == asks_key.as_str() {
                if let JKind::Arr(a) = &val.kind {
                    asks_arr = Some(a.as_slice());
                }
            }
        }

        for (arr_opt, is_ask) in [(bids_arr, false), (asks_arr, true)] {
            let Some(arr) = arr_opt else { continue };
            for item in arr {
                if let Some(lp) = extract_level_pair(item) {
                    let JKind::Arr(pair) = &item.kind else {
                        continue;
                    };
                    msg_idx_col.push(mi as i64);
                    for si in 0..n_scalars {
                        scalar_row_vals[si].push(msg_scalars[si]);
                    }
                    side_col.push(is_ask);
                    price_col.push(lp.px);
                    qty_col.push(lp.qty);
                    raw_px_tokens.push(pair[0].raw);
                    raw_qty_tokens.push(pair[1].raw);
                    if px_samples.len() < 4096 {
                        px_samples.push((lp.px_in, lp.px));
                    }
                    if qty_samples.len() < 4096 {
                        qty_samples.push((lp.qty_in, lp.qty));
                    }
                    if lp.px_q {
                        px_quoted_cnt += 1;
                    }
                    if lp.qty_q {
                        qty_quoted_cnt += 1;
                    }
                    total_levels += 1;
                }
            }
        }

        let row_end = msg_idx_col.len();
        if row_end == row_start {
            empty_msgs.push((mi, lines[mi].0));
        }
        msg_row_ranges.push((row_start, row_end));
    }

    if total_levels == 0 {
        return Err(Error::custom(
            "book NDJSON contains zero bid/ask level updates",
        ));
    }

    let level_quoted: u8 = u8::from(px_quoted_cnt * 2 >= total_levels)
        | (u8::from(qty_quoted_cnt * 2 >= total_levels) << 1);
    let (pfk_raw, pa0, pa1) = infer_float_fmt(&px_samples);
    let (qfk_raw, qa0, qa1) = infer_float_fmt(&qty_samples);
    let pfk = match pfk_raw {
        2 => 1,
        3 => 2,
        _ => 3,
    };
    let qfk = match qfk_raw {
        2 => 1,
        3 => 2,
        _ => 3,
    };

    let mut used_names = HashSet::new();
    used_names.insert("msg_idx".to_string());
    used_names.insert("side".to_string());
    used_names.insert("price".to_string());
    used_names.insert("qty".to_string());

    let mut scalar_cols: Vec<(String, Column, Option<Vec<u8>>, JsonColRecipe)> =
        Vec::with_capacity(n_scalars);
    for si in 0..n_scalars {
        let cname = sanitize_col_name(&scalar_keys[si].1, &mut used_names);
        let (name, col, nm, rec) =
            infer_json_scalar_column(cname, scalar_keys[si].2.clone(), &scalar_row_vals[si]);
        scalar_cols.push((name, col, nm, rec));
    }
    drop(msg_scalars);
    drop(scalar_row_vals);
    drop(parsed);

    // Build final top_slots and nested_slots with column indices into batch_cols (scalar si -> col_idx 1 + si).
    let top_slots: Vec<BookSlot> = top_protos
        .iter()
        .map(|sp| BookSlot {
            slot_kind: sp.slot_kind,
            key_raw: sp.key_raw.clone(),
            col_idx: if sp.slot_kind == 0 {
                1 + sp.scalar_idx
            } else {
                0
            },
            col_rec: if sp.slot_kind == 0 {
                Some(scalar_cols[sp.scalar_idx].3.clone())
            } else {
                None
            },
        })
        .collect();
    let nested_slots: Vec<BookSlot> = nested_protos
        .iter()
        .map(|sp| BookSlot {
            slot_kind: sp.slot_kind,
            key_raw: sp.key_raw.clone(),
            col_idx: if sp.slot_kind == 0 {
                1 + sp.scalar_idx
            } else {
                0
            },
            col_rec: if sp.slot_kind == 0 {
                Some(scalar_cols[sp.scalar_idx].3.clone())
            } else {
                None
            },
        })
        .collect();

    // Check every message & level against reconstructed output to record minimal sparse exceptions!
    let mut level_exc: Vec<(usize, u8, &[u8])> = Vec::new();
    let mut msg_exc: Vec<(usize, &[u8])> = Vec::new();
    let mut trial = Vec::with_capacity(512);
    let mut lvl_buf = Vec::with_capacity(32);
    let mut cur_lvl_exc: Vec<(usize, u8)> = Vec::new();

    let emit_levels = |r0: usize,
                       r1: usize,
                       want_ask: bool,
                       out: &mut Vec<u8>,
                       lvl_buf: &mut Vec<u8>,
                       cur_lvl_exc: &mut Vec<(usize, u8)>| {
        out.push(b'[');
        let mut first = true;
        for ri in r0..r1 {
            if side_col[ri] != want_ask {
                continue;
            }
            if !first {
                out.extend_from_slice(&item_sep);
            }
            first = false;
            out.push(b'[');
            lvl_buf.clear();
            format_level_num_into(
                price_col[ri],
                pfk,
                pa0,
                pa1,
                (level_quoted & 1) != 0,
                lvl_buf,
            );
            if lvl_buf.as_slice() != raw_px_tokens[ri] {
                cur_lvl_exc.push((ri, 0));
                out.extend_from_slice(raw_px_tokens[ri]);
            } else {
                out.extend_from_slice(lvl_buf);
            }
            out.extend_from_slice(&level_sep);
            lvl_buf.clear();
            format_level_num_into(qty_col[ri], qfk, qa0, qa1, (level_quoted & 2) != 0, lvl_buf);
            if lvl_buf.as_slice() != raw_qty_tokens[ri] {
                cur_lvl_exc.push((ri, 1));
                out.extend_from_slice(raw_qty_tokens[ri]);
            } else {
                out.extend_from_slice(lvl_buf);
            }
            out.push(b']');
        }
        out.push(b']');
    };

    for mi in 0..num_messages {
        let (r0, r1) = msg_row_ranges[mi];
        if r0 == r1 {
            // Already recorded in empty_msgs.
            continue;
        }
        trial.clear();
        cur_lvl_exc.clear();
        trial.push(b'{');
        let mut first_top = true;
        for slot in &top_slots {
            match slot.slot_kind {
                0 => {
                    let si = slot.col_idx - 1;
                    let rec = slot.col_rec.as_ref().unwrap();
                    if !is_json_scalar_omitted(scalar_cols[si].2.as_deref(), r0, rec) {
                        if !first_top {
                            trial.extend_from_slice(&item_sep);
                        }
                        first_top = false;
                        trial.push(b'"');
                        trial.extend_from_slice(&slot.key_raw);
                        trial.push(b'"');
                        trial.extend_from_slice(&kv_sep);
                        format_json_scalar_into(
                            &scalar_cols[si].1,
                            scalar_cols[si].2.as_deref(),
                            r0,
                            rec,
                            &mut trial,
                        );
                    }
                }
                1 => {
                    if !first_top {
                        trial.extend_from_slice(&item_sep);
                    }
                    first_top = false;
                    trial.push(b'"');
                    trial.extend_from_slice(&slot.key_raw);
                    trial.push(b'"');
                    trial.extend_from_slice(&kv_sep);
                    trial.push(b'{');
                    let mut first_in = true;
                    for islot in &nested_slots {
                        match islot.slot_kind {
                            0 => {
                                let si = islot.col_idx - 1;
                                let rec = islot.col_rec.as_ref().unwrap();
                                if !is_json_scalar_omitted(scalar_cols[si].2.as_deref(), r0, rec) {
                                    if !first_in {
                                        trial.extend_from_slice(&item_sep);
                                    }
                                    first_in = false;
                                    trial.push(b'"');
                                    trial.extend_from_slice(&islot.key_raw);
                                    trial.push(b'"');
                                    trial.extend_from_slice(&kv_sep);
                                    format_json_scalar_into(
                                        &scalar_cols[si].1,
                                        scalar_cols[si].2.as_deref(),
                                        r0,
                                        rec,
                                        &mut trial,
                                    );
                                }
                            }
                            2 => {
                                if !first_in {
                                    trial.extend_from_slice(&item_sep);
                                }
                                first_in = false;
                                trial.push(b'"');
                                trial.extend_from_slice(&islot.key_raw);
                                trial.push(b'"');
                                trial.extend_from_slice(&kv_sep);
                                emit_levels(
                                    r0,
                                    r1,
                                    false,
                                    &mut trial,
                                    &mut lvl_buf,
                                    &mut cur_lvl_exc,
                                );
                            }
                            3 => {
                                if !first_in {
                                    trial.extend_from_slice(&item_sep);
                                }
                                first_in = false;
                                trial.push(b'"');
                                trial.extend_from_slice(&islot.key_raw);
                                trial.push(b'"');
                                trial.extend_from_slice(&kv_sep);
                                emit_levels(
                                    r0,
                                    r1,
                                    true,
                                    &mut trial,
                                    &mut lvl_buf,
                                    &mut cur_lvl_exc,
                                );
                            }
                            _ => {}
                        }
                    }
                    trial.push(b'}');
                }
                2 => {
                    if !first_top {
                        trial.extend_from_slice(&item_sep);
                    }
                    first_top = false;
                    trial.push(b'"');
                    trial.extend_from_slice(&slot.key_raw);
                    trial.push(b'"');
                    trial.extend_from_slice(&kv_sep);
                    emit_levels(r0, r1, false, &mut trial, &mut lvl_buf, &mut cur_lvl_exc);
                }
                3 => {
                    if !first_top {
                        trial.extend_from_slice(&item_sep);
                    }
                    first_top = false;
                    trial.push(b'"');
                    trial.extend_from_slice(&slot.key_raw);
                    trial.push(b'"');
                    trial.extend_from_slice(&kv_sep);
                    emit_levels(r0, r1, true, &mut trial, &mut lvl_buf, &mut cur_lvl_exc);
                }
                _ => {}
            }
        }
        trial.push(b'}');

        if trial.as_slice() != lines[mi].0 {
            msg_exc.push((mi, lines[mi].0));
        } else {
            cur_lvl_exc.sort_unstable();
            for &(ri, fld) in &cur_lvl_exc {
                let tok = if fld == 0 {
                    raw_px_tokens[ri]
                } else {
                    raw_qty_tokens[ri]
                };
                level_exc.push((ri, fld, tok));
            }
        }
    }

    drop(raw_px_tokens);
    drop(raw_qty_tokens);
    drop(msg_row_ranges);
    drop(lines);

    // Assemble Batch by moving full columns directly (no full-column deep clones).
    let mut batch_cols: Vec<(String, Column)> = Vec::with_capacity(n_scalars + 4);
    let mut null_masks: Vec<(String, Vec<u8>)> = Vec::new();
    batch_cols.push(("msg_idx".to_string(), Column::Int64(msg_idx_col)));
    for (name, col, nm, _) in scalar_cols {
        if let Some(m) = nm {
            null_masks.push((name.clone(), m));
        }
        batch_cols.push((name, col));
    }
    batch_cols.push(("side".to_string(), Column::Bool(side_col)));
    batch_cols.push(("price".to_string(), Column::raw_f64(price_col)));
    batch_cols.push(("qty".to_string(), Column::raw_f64(qty_col)));

    // Encode Kind 3 recipe.
    let encode_slots = |out: &mut Vec<u8>, slots: &[BookSlot]| {
        write_uv(out, slots.len() as u64);
        for s in slots {
            out.push(s.slot_kind);
            write_bytes(out, &s.key_raw);
            if s.slot_kind == 0 {
                let rec = s.col_rec.as_ref().unwrap();
                write_uv(out, s.col_idx as u64);
                out.push(rec.fmt_kind);
                out.push(rec.fmt_arg0);
                out.push(rec.fmt_arg1);
                out.push(rec.quoted);
                out.push(rec.omit_if_null);
            }
        }
    };

    let mut recipe = Vec::new();
    recipe.push(u8::from(has_bom));
    write_bytes(&mut recipe, &line_sep);
    recipe.push(trailing_sep);
    write_bytes(&mut recipe, &kv_sep);
    write_bytes(&mut recipe, &item_sep);
    write_bytes(&mut recipe, &nested_key_raw);
    write_bytes(&mut recipe, &bids_key_raw);
    write_bytes(&mut recipe, &asks_key_raw);
    recipe.push(level_quoted);
    recipe.extend_from_slice(&[pfk, pa0, pa1, qfk, qa0, qa1]);
    write_bytes(&mut recipe, &level_sep);
    write_uv(&mut recipe, num_messages as u64);
    encode_slots(&mut recipe, &top_slots);
    encode_slots(&mut recipe, &nested_slots);

    // Encode exceptions.
    let mut exc = Vec::new();
    write_uv(&mut exc, empty_msgs.len() as u64);
    let mut prev = 0usize;
    for &(mi, raw) in &empty_msgs {
        write_uv(&mut exc, (mi - prev) as u64);
        prev = mi;
        write_bytes(&mut exc, raw);
    }
    write_uv(&mut exc, level_exc.len() as u64);
    prev = 0;
    for &(ri, fld, tok) in &level_exc {
        write_uv(&mut exc, (ri - prev) as u64);
        prev = ri;
        exc.push(fld);
        write_bytes(&mut exc, tok);
    }
    write_uv(&mut exc, msg_exc.len() as u64);
    prev = 0;
    for &(mi, raw) in &msg_exc {
        write_uv(&mut exc, (mi - prev) as u64);
        prev = mi;
        write_bytes(&mut exc, raw);
    }

    let mut batch = Batch::new(batch_cols)?;
    for (name, m) in null_masks {
        batch = batch.with_nulls(&name, m)?;
    }

    let env = RevertEnvelope {
        source_kind: SourceKind::JsonBook,
        outer_kind: unwrapped.outer_kind,
        canonical_only: false,
        payload_sha256: payload_sha,
        payload_bytes: payload.len() as u64,
        outer_sha256: unwrapped.outer_sha256,
        outer_bytes: unwrapped.outer_bytes,
        inner_name: unwrapped.inner_name.clone(),
        recipe,
        exceptions: exc,
    };
    let aura_bytes = write_aura_with_revert(&batch, "book-ndjson", &env, opts)?;
    Ok((
        aura_bytes,
        empty_msgs.len() + level_exc.len() + msg_exc.len(),
    ))
}

pub(crate) fn revert_json_book(file: &File, env: &RevertEnvelope) -> Result<Vec<u8>> {
    let r = &env.recipe;
    let mut pos = 0usize;
    let has_bom = read_u8(r, &mut pos)? != 0;
    let line_sep = read_bytes(r, &mut pos)?;
    let trailing_sep = read_u8(r, &mut pos)? != 0;
    let kv_sep = read_bytes(r, &mut pos)?;
    let item_sep = read_bytes(r, &mut pos)?;
    let _nested_key_raw = read_bytes(r, &mut pos)?;
    let _bids_key_raw = read_bytes(r, &mut pos)?;
    let _asks_key_raw = read_bytes(r, &mut pos)?;
    let level_quoted = read_u8(r, &mut pos)?;
    let pfk = read_u8(r, &mut pos)?;
    let pa0 = read_u8(r, &mut pos)?;
    let pa1 = read_u8(r, &mut pos)?;
    let qfk = read_u8(r, &mut pos)?;
    let qa0 = read_u8(r, &mut pos)?;
    let qa1 = read_u8(r, &mut pos)?;
    let level_sep = read_bytes(r, &mut pos)?;
    let num_messages = read_uv(r, &mut pos)? as usize;

    let decode_slots = |buf: &[u8], p: &mut usize| -> Result<Vec<BookSlot>> {
        let n = read_uv(buf, p)? as usize;
        let mut slots = Vec::with_capacity(n);
        for _ in 0..n {
            let slot_kind = read_u8(buf, p)?;
            let key_raw = read_bytes(buf, p)?.to_vec();
            let (col_idx, col_rec) = if slot_kind == 0 {
                let ci = read_uv(buf, p)? as usize;
                let fk = read_u8(buf, p)?;
                let a0 = read_u8(buf, p)?;
                let a1 = read_u8(buf, p)?;
                let q = read_u8(buf, p)?;
                let oin = read_u8(buf, p)?;
                (
                    ci,
                    Some(JsonColRecipe {
                        key_raw: key_raw.clone(),
                        fmt_kind: fk,
                        fmt_arg0: a0,
                        fmt_arg1: a1,
                        quoted: q,
                        omit_if_null: oin,
                    }),
                )
            } else {
                (0, None)
            };
            slots.push(BookSlot {
                slot_kind,
                key_raw,
                col_idx,
                col_rec,
            });
        }
        Ok(slots)
    };
    let top_slots = decode_slots(r, &mut pos)?;
    let nested_slots = decode_slots(r, &mut pos)?;

    let e = &env.exceptions;
    let mut epos = 0usize;
    let n_empty = read_uv(e, &mut epos)? as usize;
    let mut empty_msgs: Vec<(usize, &[u8])> = Vec::with_capacity(n_empty);
    let mut cur = 0usize;
    for _ in 0..n_empty {
        cur += read_uv(e, &mut epos)? as usize;
        empty_msgs.push((cur, read_bytes(e, &mut epos)?));
    }
    let n_lexc = read_uv(e, &mut epos)? as usize;
    let mut level_exc: HashMap<(usize, u8), &[u8]> = HashMap::with_capacity(n_lexc);
    cur = 0;
    for _ in 0..n_lexc {
        cur += read_uv(e, &mut epos)? as usize;
        let fld = read_u8(e, &mut epos)?;
        let tok = read_bytes(e, &mut epos)?;
        level_exc.insert((cur, fld), tok);
    }
    let n_mexc = read_uv(e, &mut epos)? as usize;
    let mut msg_exc: Vec<(usize, &[u8])> = Vec::with_capacity(n_mexc);
    cur = 0;
    for _ in 0..n_mexc {
        cur += read_uv(e, &mut epos)? as usize;
        msg_exc.push((cur, read_bytes(e, &mut epos)?));
    }

    let batch = file.query().floats(true).finish()?;
    let ncols = batch.columns().len();
    if ncols < 4 {
        return Err(Error::custom("book NDJSON revert: expected >= 4 columns"));
    }
    let msg_idx = batch.columns()[0]
        .data()
        .as_i64()
        .ok_or_else(|| Error::custom("book NDJSON revert: missing msg_idx column"))?;
    let side = match batch.columns()[ncols - 3].data() {
        Column::Bool(b) => b.as_slice(),
        _ => return Err(Error::custom("book NDJSON revert: missing side column")),
    };
    let price = batch.columns()[ncols - 2]
        .data()
        .as_f64()
        .ok_or_else(|| Error::custom("book NDJSON revert: missing price column"))?;
    let qty = batch.columns()[ncols - 1]
        .data()
        .as_f64()
        .ok_or_else(|| Error::custom("book NDJSON revert: missing qty column"))?;

    // Index row ranges per message.
    let mut ranges: Vec<(usize, usize)> = vec![(0, 0); num_messages];
    let mut ri = 0usize;
    while ri < msg_idx.len() {
        let mi = msg_idx[ri] as usize;
        let start = ri;
        while ri < msg_idx.len() && msg_idx[ri] as usize == mi {
            ri += 1;
        }
        if mi < num_messages {
            ranges[mi] = (start, ri);
        }
    }

    let has_level_exc = !level_exc.is_empty();
    let emit_levels = |r0: usize, r1: usize, want_ask: bool, out: &mut Vec<u8>| {
        out.push(b'[');
        let mut first = true;
        for k in r0..r1 {
            if side[k] != want_ask {
                continue;
            }
            if !first {
                out.extend_from_slice(item_sep);
            }
            first = false;
            out.push(b'[');
            if has_level_exc {
                if let Some(&tok) = level_exc.get(&(k, 0)) {
                    out.extend_from_slice(tok);
                } else {
                    format_level_num_into(price[k], pfk, pa0, pa1, (level_quoted & 1) != 0, out);
                }
            } else {
                format_level_num_into(price[k], pfk, pa0, pa1, (level_quoted & 1) != 0, out);
            }
            out.extend_from_slice(level_sep);
            if has_level_exc {
                if let Some(&tok) = level_exc.get(&(k, 1)) {
                    out.extend_from_slice(tok);
                } else {
                    format_level_num_into(qty[k], qfk, qa0, qa1, (level_quoted & 2) != 0, out);
                }
            } else {
                format_level_num_into(qty[k], qfk, qa0, qa1, (level_quoted & 2) != 0, out);
            }
            out.push(b']');
        }
        out.push(b']');
    };

    let mut out = Vec::with_capacity(env.payload_bytes as usize);
    if has_bom {
        out.extend_from_slice(&[0xef, 0xbb, 0xbf]);
    }
    let mut empty_i = 0usize;
    let mut mexc_i = 0usize;
    for (mi, &(r0, r1)) in ranges.iter().enumerate().take(num_messages) {
        if mi > 0 {
            out.extend_from_slice(line_sep);
        }
        while mexc_i < msg_exc.len() && msg_exc[mexc_i].0 < mi {
            mexc_i += 1;
        }
        while empty_i < empty_msgs.len() && empty_msgs[empty_i].0 < mi {
            empty_i += 1;
        }
        if mexc_i < msg_exc.len() && msg_exc[mexc_i].0 == mi {
            out.extend_from_slice(msg_exc[mexc_i].1);
            mexc_i += 1;
            continue;
        }
        if empty_i < empty_msgs.len() && empty_msgs[empty_i].0 == mi {
            out.extend_from_slice(empty_msgs[empty_i].1);
            empty_i += 1;
            continue;
        }
        out.push(b'{');
        let mut first_top = true;
        for slot in &top_slots {
            match slot.slot_kind {
                0 => {
                    let bc = &batch.columns()[slot.col_idx];
                    let rec = slot.col_rec.as_ref().unwrap();
                    if !is_json_scalar_omitted(bc.nulls(), r0, rec) {
                        if !first_top {
                            out.extend_from_slice(item_sep);
                        }
                        first_top = false;
                        out.push(b'"');
                        out.extend_from_slice(&slot.key_raw);
                        out.push(b'"');
                        out.extend_from_slice(kv_sep);
                        format_json_scalar_into(bc.data(), bc.nulls(), r0, rec, &mut out);
                    }
                }
                1 => {
                    if !first_top {
                        out.extend_from_slice(item_sep);
                    }
                    first_top = false;
                    out.push(b'"');
                    out.extend_from_slice(&slot.key_raw);
                    out.push(b'"');
                    out.extend_from_slice(kv_sep);
                    out.push(b'{');
                    let mut first_in = true;
                    for islot in &nested_slots {
                        match islot.slot_kind {
                            0 => {
                                let bc = &batch.columns()[islot.col_idx];
                                let rec = islot.col_rec.as_ref().unwrap();
                                if !is_json_scalar_omitted(bc.nulls(), r0, rec) {
                                    if !first_in {
                                        out.extend_from_slice(item_sep);
                                    }
                                    first_in = false;
                                    out.push(b'"');
                                    out.extend_from_slice(&islot.key_raw);
                                    out.push(b'"');
                                    out.extend_from_slice(kv_sep);
                                    format_json_scalar_into(
                                        bc.data(),
                                        bc.nulls(),
                                        r0,
                                        rec,
                                        &mut out,
                                    );
                                }
                            }
                            2 => {
                                if !first_in {
                                    out.extend_from_slice(item_sep);
                                }
                                first_in = false;
                                out.push(b'"');
                                out.extend_from_slice(&islot.key_raw);
                                out.push(b'"');
                                out.extend_from_slice(kv_sep);
                                emit_levels(r0, r1, false, &mut out);
                            }
                            3 => {
                                if !first_in {
                                    out.extend_from_slice(item_sep);
                                }
                                first_in = false;
                                out.push(b'"');
                                out.extend_from_slice(&islot.key_raw);
                                out.push(b'"');
                                out.extend_from_slice(kv_sep);
                                emit_levels(r0, r1, true, &mut out);
                            }
                            _ => {}
                        }
                    }
                    out.push(b'}');
                }
                2 => {
                    if !first_top {
                        out.extend_from_slice(item_sep);
                    }
                    first_top = false;
                    out.push(b'"');
                    out.extend_from_slice(&slot.key_raw);
                    out.push(b'"');
                    out.extend_from_slice(kv_sep);
                    emit_levels(r0, r1, false, &mut out);
                }
                3 => {
                    if !first_top {
                        out.extend_from_slice(item_sep);
                    }
                    first_top = false;
                    out.push(b'"');
                    out.extend_from_slice(&slot.key_raw);
                    out.push(b'"');
                    out.extend_from_slice(kv_sep);
                    emit_levels(r0, r1, true, &mut out);
                }
                _ => {}
            }
        }
        out.push(b'}');
    }
    if trailing_sep {
        out.extend_from_slice(line_sep);
    }
    Ok(out)
}
