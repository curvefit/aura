//! Tier 1 CSV / TSV port + byte-exact SHA-256 revert.

use std::collections::HashMap;
use std::io::Write;

use crate::batch::{Batch, Column};
use crate::error::{Error, Result};
use crate::read::File;

use super::{
    infer_float_fmt, read_bytes, read_u8, read_uv, write_aura_with_revert, write_bytes,
    write_float_fixed, write_float_trimmed, write_i64, write_uv, PortOptions, RevertEnvelope,
    SourceKind, Unwrapped,
};

struct ParsedRow<'a> {
    raw_line: &'a [u8], // includes line terminator
    term: &'a [u8],     // b"\n", b"\r\n", or b""
    cell_start: usize,
    cell_len: usize,
}

const CELL_QUOTED_BIT: u32 = 1 << 31;
const CELL_KIND_MASK: u32 = !CELL_QUOTED_BIT;
const CELL_UNQUOTED_UTF8: u32 = 0;
const CELL_QUOTED_UTF8: u32 = 1;
const CELL_QUOTED_EOF_UTF8: u32 = 2;
const CELL_OWNED_BASE: u32 = 3;

/// Compact 16-byte cell descriptor borrowing directly from `body` in the common case,
/// referencing `owned_unesc` only for cells with escaped quotes or non-UTF-8 bytes.
#[derive(Clone, Copy)]
struct ParsedCell {
    start: usize,
    len: u32,
    tag: u32,
}

impl ParsedCell {
    #[inline]
    fn quoted(self) -> bool {
        (self.tag & CELL_QUOTED_BIT) != 0
    }

    #[inline]
    fn raw(self, body: &[u8]) -> &[u8] {
        &body[self.start..self.start + self.len as usize]
    }

    #[inline]
    fn unescaped<'a>(self, body: &'a [u8], owned: &'a [String]) -> &'a str {
        let end = self.start + self.len as usize;
        match self.tag & CELL_KIND_MASK {
            CELL_UNQUOTED_UTF8 => std::str::from_utf8(&body[self.start..end]).unwrap_or(""),
            CELL_QUOTED_UTF8 => std::str::from_utf8(&body[self.start + 1..end - 1]).unwrap_or(""),
            CELL_QUOTED_EOF_UTF8 => std::str::from_utf8(&body[self.start + 1..end]).unwrap_or(""),
            k => owned[(k - CELL_OWNED_BASE) as usize].as_str(),
        }
    }
}

fn detect_delimiter(body: &[u8]) -> u8 {
    // Inspect first up to 16 non-empty lines outside double quotes.
    let cands = *b",\t;|";
    let mut best = b',';
    let mut best_score = 0i64;
    let lines: Vec<&[u8]> = body
        .split(|&b| b == b'\n')
        .filter(|l| !l.is_empty() && l != b"\r")
        .take(16)
        .collect();
    if lines.is_empty() {
        return b',';
    }
    for &delim in &cands {
        let mut counts = Vec::with_capacity(lines.len());
        for &line in &lines {
            let mut in_q = false;
            let mut c = 0usize;
            for &b in line {
                if b == b'"' {
                    in_q = !in_q;
                } else if b == delim && !in_q {
                    c += 1;
                }
            }
            counts.push(c);
        }
        let first = counts[0];
        if first == 0 {
            continue;
        }
        let consistent = counts.iter().all(|&c| c == first);
        let score = (first as i64) * 100 + if consistent { 10_000 } else { 0 };
        if score > best_score {
            best_score = score;
            best = delim;
        }
    }
    best
}

fn push_owned_cell(owned_unesc: &mut Vec<String>, s: String, quoted: bool) -> Result<u32> {
    let idx = owned_unesc.len();
    let max_owned = (CELL_KIND_MASK - CELL_OWNED_BASE) as usize;
    if idx > max_owned {
        return Err(Error::custom(
            "CSV contains too many escaped or non-UTF-8 cells",
        ));
    }
    owned_unesc.push(s);
    let base = CELL_OWNED_BASE + idx as u32;
    Ok(if quoted { CELL_QUOTED_BIT | base } else { base })
}

fn parse_csv_rows(
    body: &[u8],
    delim: u8,
    quote: u8,
) -> Result<(Vec<ParsedRow<'_>>, Vec<ParsedCell>, Vec<String>)> {
    let n = body.len();
    let first_nl = body.iter().position(|&b| b == b'\n').unwrap_or(n);
    let (est_rows, est_cells) = if first_nl > 0 {
        let est_cols = body[..first_nl]
            .iter()
            .filter(|&&b| b == delim)
            .count()
            .saturating_add(1);
        let er = (n / (first_nl + 1)).saturating_add(16).min(n / 2 + 16);
        let ec = er.saturating_mul(est_cols).min(n + 16);
        (er, ec)
    } else {
        (0, 0)
    };
    let mut rows = Vec::with_capacity(est_rows);
    let mut all_cells = Vec::with_capacity(est_cells);
    let mut owned_unesc: Vec<String> = Vec::new();
    let mut i = 0usize;
    while i < n {
        let line_start = i;
        let row_cell_start = all_cells.len();
        loop {
            let cell_start = i;
            if quote != 0 && i < n && body[i] == quote {
                i += 1;
                let inner_start = i;
                while i < n && body[i] != quote {
                    i += 1;
                }
                let tag = if i < n {
                    let inner_end = i;
                    i += 1;
                    if i == n || body[i] == delim || body[i] == b'\n' || body[i] == b'\r' {
                        let inner = &body[inner_start..inner_end];
                        if std::str::from_utf8(inner).is_ok() {
                            CELL_QUOTED_BIT | CELL_QUOTED_UTF8
                        } else {
                            push_owned_cell(
                                &mut owned_unesc,
                                String::from_utf8_lossy(inner).into_owned(),
                                true,
                            )?
                        }
                    } else {
                        let mut unesc = Vec::with_capacity((inner_end - inner_start) + 16);
                        unesc.extend_from_slice(&body[inner_start..inner_end]);
                        if body[i] == quote {
                            unesc.push(quote);
                            i += 1;
                            while i < n {
                                if body[i] == quote {
                                    i += 1;
                                    if i < n && body[i] == quote {
                                        unesc.push(quote);
                                        i += 1;
                                    } else {
                                        break;
                                    }
                                } else {
                                    unesc.push(body[i]);
                                    i += 1;
                                }
                            }
                        }
                        // Consume any trailing bytes before delimiter/newline (rare malformed quoting).
                        while i < n && body[i] != delim && body[i] != b'\n' && body[i] != b'\r' {
                            unesc.push(body[i]);
                            i += 1;
                        }
                        let s = match String::from_utf8(unesc) {
                            Ok(s) => s,
                            Err(e) => String::from_utf8_lossy(e.as_bytes()).into_owned(),
                        };
                        push_owned_cell(&mut owned_unesc, s, true)?
                    }
                } else {
                    let inner = &body[inner_start..n];
                    if std::str::from_utf8(inner).is_ok() {
                        CELL_QUOTED_BIT | CELL_QUOTED_EOF_UTF8
                    } else {
                        push_owned_cell(
                            &mut owned_unesc,
                            String::from_utf8_lossy(inner).into_owned(),
                            true,
                        )?
                    }
                };
                let len = u32::try_from(i - cell_start)
                    .map_err(|_| Error::custom("CSV cell exceeds 4 GiB"))?;
                all_cells.push(ParsedCell {
                    start: cell_start,
                    len,
                    tag,
                });
            } else {
                while i < n && body[i] != delim && body[i] != b'\n' && body[i] != b'\r' {
                    i += 1;
                }
                let raw = &body[cell_start..i];
                let tag = if std::str::from_utf8(raw).is_ok() {
                    CELL_UNQUOTED_UTF8
                } else {
                    push_owned_cell(
                        &mut owned_unesc,
                        String::from_utf8_lossy(raw).into_owned(),
                        false,
                    )?
                };
                let len = u32::try_from(i - cell_start)
                    .map_err(|_| Error::custom("CSV cell exceeds 4 GiB"))?;
                all_cells.push(ParsedCell {
                    start: cell_start,
                    len,
                    tag,
                });
            }
            if i < n && body[i] == delim {
                i += 1;
                continue;
            }
            let term_start = i;
            if i < n && body[i] == b'\r' {
                i += 1;
                if i < n && body[i] == b'\n' {
                    i += 1;
                }
            } else if i < n && body[i] == b'\n' {
                i += 1;
            }
            let term = &body[term_start..i];
            rows.push(ParsedRow {
                raw_line: &body[line_start..i],
                term,
                cell_start: row_cell_start,
                cell_len: all_cells.len() - row_cell_start,
            });
            break;
        }
    }
    Ok((rows, all_cells, owned_unesc))
}

fn is_numeric_or_bool(s: &str) -> bool {
    let t = s.trim();
    if t.is_empty() {
        return false;
    }
    t.parse::<i64>().is_ok()
        || t.parse::<f64>().is_ok()
        || t.eq_ignore_ascii_case("true")
        || t.eq_ignore_ascii_case("false")
}

fn looks_like_header(
    body: &[u8],
    rows: &[ParsedRow<'_>],
    all_cells: &[ParsedCell],
    owned_unesc: &[String],
) -> bool {
    if rows.len() < 2 {
        return false;
    }
    let first = &all_cells[rows[0].cell_start..rows[0].cell_start + rows[0].cell_len];
    if first.is_empty() {
        return false;
    }
    // Every header cell should be non-empty and not purely numeric; at least one cell in row 1 is numeric/bool
    // or all header cells are unique non-numeric identifiers.
    let all_non_num = first.iter().all(|&c| {
        let s = c.unescaped(body, owned_unesc);
        !s.is_empty() && !is_numeric_or_bool(s)
    });
    if !all_non_num {
        return false;
    }
    let mut seen = std::collections::HashSet::new();
    for &c in first {
        if !seen.insert(c.unescaped(body, owned_unesc)) {
            return false;
        }
    }
    true
}

fn is_null_token(s: &str) -> bool {
    s.is_empty() || matches!(s, "NULL" | "null" | "None" | "NA" | "N/A" | "\\N")
}

fn parse_bool_cell(s: &str) -> Option<bool> {
    if s.eq_ignore_ascii_case("true") {
        Some(true)
    } else if s.eq_ignore_ascii_case("false") {
        Some(false)
    } else {
        None
    }
}

#[derive(Clone)]
struct CsvColRecipe {
    fmt_kind: u8,
    fmt_arg0: u8,
    fmt_arg1: u8,
    quote_policy: u8,
    null_tok: Vec<u8>,
    true_tok: Vec<u8>,
    false_tok: Vec<u8>,
}

fn write_quoted_csv(raw: &[u8], delim: u8, quote: u8, policy: u8, out: &mut Vec<u8>) {
    if quote == 0 || policy == 0 {
        out.extend_from_slice(raw);
        return;
    }
    let needs = policy == 2
        || raw
            .iter()
            .any(|&b| b == delim || b == quote || b == b'\n' || b == b'\r');
    if !needs {
        out.extend_from_slice(raw);
        return;
    }
    out.push(quote);
    for &b in raw {
        if b == quote {
            out.push(quote);
        }
        out.push(b);
    }
    out.push(quote);
}

#[allow(clippy::too_many_arguments)]
fn format_csv_cell_into(
    col: &Column,
    nulls: Option<&[u8]>,
    row: usize,
    rec: &CsvColRecipe,
    delim: u8,
    quote: u8,
    scratch: &mut Vec<u8>,
    out: &mut Vec<u8>,
) {
    if let Some(nm) = nulls {
        if nm[row] != 0 {
            out.extend_from_slice(&rec.null_tok);
            return;
        }
    }
    let direct = quote == 0 || rec.quote_policy == 0;
    match col {
        Column::Int64(v) => {
            if direct {
                write_i64(out, v[row]);
            } else {
                scratch.clear();
                write_i64(scratch, v[row]);
                write_quoted_csv(scratch, delim, quote, rec.quote_policy, out);
            }
        }
        Column::Fixed64 { values, scale } => {
            let f = values[row] as f64 / 10f64.powi(*scale as i32);
            let dst = if direct {
                &mut *out
            } else {
                scratch.clear();
                &mut *scratch
            };
            match rec.fmt_kind {
                2 => write_float_fixed(dst, f, rec.fmt_arg0),
                3 => write_float_trimmed(dst, f, rec.fmt_arg0, rec.fmt_arg1 != 0),
                _ => {
                    let _ = write!(dst, "{f}");
                }
            }
            if !direct {
                write_quoted_csv(scratch, delim, quote, rec.quote_policy, out);
            }
        }
        Column::Float64 { values, .. } => {
            let f = values[row];
            let dst = if direct {
                &mut *out
            } else {
                scratch.clear();
                &mut *scratch
            };
            match rec.fmt_kind {
                2 => write_float_fixed(dst, f, rec.fmt_arg0),
                3 => write_float_trimmed(dst, f, rec.fmt_arg0, rec.fmt_arg1 != 0),
                _ => {
                    let _ = write!(dst, "{f}");
                }
            }
            if !direct {
                write_quoted_csv(scratch, delim, quote, rec.quote_policy, out);
            }
        }
        Column::Bool(v) => {
            let raw = if v[row] {
                rec.true_tok.as_slice()
            } else {
                rec.false_tok.as_slice()
            };
            write_quoted_csv(raw, delim, quote, rec.quote_policy, out);
        }
        Column::Str { ids, dict } => {
            write_quoted_csv(
                dict[ids[row] as usize].as_bytes(),
                delim,
                quote,
                rec.quote_policy,
                out,
            );
        }
        Column::Binary { ids, dict } => {
            write_quoted_csv(
                &dict[ids[row] as usize],
                delim,
                quote,
                rec.quote_policy,
                out,
            );
        }
        _ => {
            write_quoted_csv(&[], delim, quote, rec.quote_policy, out);
        }
    }
}

pub(crate) fn port_csv(
    payload: &[u8],
    payload_sha: [u8; 32],
    unwrapped: &Unwrapped,
    opts: &PortOptions,
) -> Result<(Vec<u8>, usize)> {
    let has_bom = payload.starts_with(&[0xef, 0xbb, 0xbf]);
    let body = if has_bom { &payload[3..] } else { payload };
    let delim = detect_delimiter(body);
    let quote = b'"';
    let (rows, all_cells, owned_unesc) = parse_csv_rows(body, delim, quote)?;
    if rows.is_empty() {
        return Err(Error::custom("cannot port an empty CSV/TSV file"));
    }

    let has_header = looks_like_header(body, &rows, &all_cells, &owned_unesc);
    let (header_line, data_rows): (&[u8], &[ParsedRow<'_>]) = if has_header {
        let h = &rows[0];
        let h_no_term = &h.raw_line[..h.raw_line.len() - h.term.len()];
        (h_no_term, &rows[1..])
    } else {
        (&[][..], &rows[..])
    };

    if data_rows.is_empty() {
        return Err(Error::custom(
            "CSV/TSV file contains a header but zero data rows",
        ));
    }

    let ncols = if has_header {
        rows[0].cell_len
    } else {
        data_rows[0].cell_len
    };
    if ncols == 0 {
        return Err(Error::custom("CSV/TSV file has 0 columns"));
    }

    // Build unique sanitized Aura column names (at most 63 bytes each).
    let mut col_names: Vec<String> = Vec::with_capacity(ncols);
    let mut used = std::collections::HashSet::new();
    let row0_cells = &all_cells[rows[0].cell_start..rows[0].cell_start + rows[0].cell_len];
    for (c, &cell) in row0_cells.iter().enumerate().take(ncols) {
        let raw_name = if has_header {
            cell.unescaped(body, &owned_unesc).trim()
        } else {
            ""
        };
        let mut base = if raw_name.is_empty() {
            format!("c{c}")
        } else {
            raw_name.chars().take(55).collect::<String>()
        };
        if !used.insert(base.clone()) {
            let mut k = 1usize;
            loop {
                let cand = format!("{base}_{k}");
                if used.insert(cand.clone()) {
                    base = cand;
                    break;
                }
                k += 1;
            }
        }
        col_names.push(base);
    }

    // Detect dominant line ending and trailing newline.
    let mut crlf_cnt = 0usize;
    let mut lf_cnt = 0usize;
    for r in &rows {
        if r.term == b"\r\n" {
            crlf_cnt += 1;
        } else if r.term == b"\n" {
            lf_cnt += 1;
        }
    }
    let line_ending: u8 = u8::from(crlf_cnt > lf_cnt);
    let expected_term: &[u8] = if line_ending == 1 { b"\r\n" } else { b"\n" };
    let trailing_newline: u8 = u8::from(!rows.last().unwrap().term.is_empty());

    let nrows = data_rows.len();
    let mut columns: Vec<(String, Column, Option<Vec<u8>>)> = Vec::with_capacity(ncols);
    let mut recipes: Vec<CsvColRecipe> = Vec::with_capacity(ncols);

    for c in 0..ncols {
        // Infer type and extract values in a single pass across rows.
        let mut all_int = true;
        let mut all_float = true;
        let mut all_bool = true;
        let mut non_null = 0usize;
        let mut quoted_cnt = 0usize;
        let mut null_spellings: HashMap<&[u8], usize> = HashMap::new();
        let mut true_spellings: HashMap<&[u8], usize> = HashMap::new();
        let mut false_spellings: HashMap<&[u8], usize> = HashMap::new();

        let mut int_vals: Vec<i64> = Vec::new();
        let mut float_vals: Vec<f64> = Vec::new();
        let mut samples: Vec<(&[u8], f64)> = Vec::new();
        let mut bool_vals: Vec<bool> = Vec::new();
        let mut nulls: Vec<u8> = Vec::new();
        let mut has_null = false;

        for (ri, r) in data_rows.iter().enumerate() {
            if r.cell_len != ncols {
                if !has_null {
                    nulls = vec![0u8; nrows];
                    has_null = true;
                }
                nulls[ri] = 1;
                if all_int && !int_vals.is_empty() {
                    int_vals.push(0);
                } else if !all_int && all_float && !float_vals.is_empty() {
                    float_vals.push(0.0);
                }
                if all_bool && !bool_vals.is_empty() {
                    bool_vals.push(false);
                }
                continue;
            }
            let cell = all_cells[r.cell_start + c];
            if cell.quoted() {
                quoted_cnt += 1;
            }
            let s = cell.unescaped(body, &owned_unesc);
            if is_null_token(s) {
                *null_spellings.entry(cell.raw(body)).or_insert(0) += 1;
                if !has_null {
                    nulls = vec![0u8; nrows];
                    has_null = true;
                }
                nulls[ri] = 1;
                if all_int && !int_vals.is_empty() {
                    int_vals.push(0);
                } else if !all_int && all_float && !float_vals.is_empty() {
                    float_vals.push(0.0);
                }
                if all_bool && !bool_vals.is_empty() {
                    bool_vals.push(false);
                }
                continue;
            }
            non_null += 1;
            if all_int {
                if let Ok(iv) = s.parse::<i64>() {
                    if int_vals.is_empty() {
                        int_vals = Vec::with_capacity(nrows);
                        int_vals.resize(ri, 0);
                    }
                    int_vals.push(iv);
                    all_bool = false;
                    continue;
                }
                all_int = false;
                int_vals = Vec::new();
                if all_float {
                    match s.parse::<f64>() {
                        Ok(v) if v.is_finite() => {
                            float_vals = Vec::with_capacity(nrows);
                            for prev_r in &data_rows[..ri] {
                                if prev_r.cell_len != ncols {
                                    float_vals.push(0.0);
                                } else {
                                    let ps = all_cells[prev_r.cell_start + c]
                                        .unescaped(body, &owned_unesc);
                                    if is_null_token(ps) {
                                        float_vals.push(0.0);
                                    } else {
                                        let pv = ps.parse::<f64>().unwrap_or(0.0);
                                        float_vals.push(pv);
                                        if samples.len() < 4096 {
                                            samples.push((ps.as_bytes(), pv));
                                        }
                                    }
                                }
                            }
                            float_vals.push(v);
                            if samples.len() < 4096 {
                                samples.push((s.as_bytes(), v));
                            }
                            all_bool = false;
                            continue;
                        }
                        _ => {
                            all_float = false;
                        }
                    }
                }
            } else if all_float {
                match s.parse::<f64>() {
                    Ok(v) if v.is_finite() => {
                        float_vals.push(v);
                        if samples.len() < 4096 {
                            samples.push((s.as_bytes(), v));
                        }
                        continue;
                    }
                    _ => {
                        all_float = false;
                        float_vals = Vec::new();
                        samples.clear();
                    }
                }
            }
            if all_bool {
                match parse_bool_cell(s) {
                    Some(b) => {
                        if b {
                            *true_spellings.entry(s.as_bytes()).or_insert(0) += 1;
                        } else {
                            *false_spellings.entry(s.as_bytes()).or_insert(0) += 1;
                        }
                        if bool_vals.is_empty() {
                            bool_vals = Vec::with_capacity(nrows);
                            bool_vals.resize(ri, false);
                        }
                        bool_vals.push(b);
                    }
                    None => {
                        all_bool = false;
                        bool_vals = Vec::new();
                    }
                }
            }
        }

        let quote_policy: u8 = if quoted_cnt == nrows {
            2
        } else if quoted_cnt == 0 {
            0
        } else {
            1
        };

        let null_tok: Vec<u8> = null_spellings
            .into_iter()
            .max_by_key(|&(_, cnt)| cnt)
            .map(|(k, _)| k.to_vec())
            .unwrap_or_default();

        if non_null > 0 && all_int {
            columns.push((
                col_names[c].clone(),
                Column::Int64(int_vals),
                if has_null { Some(nulls) } else { None },
            ));
            recipes.push(CsvColRecipe {
                fmt_kind: 1,
                fmt_arg0: 0,
                fmt_arg1: 0,
                quote_policy,
                null_tok,
                true_tok: Vec::new(),
                false_tok: Vec::new(),
            });
        } else if non_null > 0 && all_float {
            let (fk, a0, a1) = infer_float_fmt(&samples);
            columns.push((
                col_names[c].clone(),
                Column::raw_f64(float_vals),
                if has_null { Some(nulls) } else { None },
            ));
            recipes.push(CsvColRecipe {
                fmt_kind: fk,
                fmt_arg0: a0,
                fmt_arg1: a1,
                quote_policy,
                null_tok,
                true_tok: Vec::new(),
                false_tok: Vec::new(),
            });
        } else if non_null > 0 && all_bool {
            let true_tok = true_spellings
                .into_iter()
                .max_by_key(|&(_, cnt)| cnt)
                .map(|(k, _)| k.to_vec())
                .unwrap_or_else(|| b"true".to_vec());
            let false_tok = false_spellings
                .into_iter()
                .max_by_key(|&(_, cnt)| cnt)
                .map(|(k, _)| k.to_vec())
                .unwrap_or_else(|| b"false".to_vec());
            columns.push((
                col_names[c].clone(),
                Column::Bool(bool_vals),
                if has_null { Some(nulls) } else { None },
            ));
            recipes.push(CsvColRecipe {
                fmt_kind: 5,
                fmt_arg0: 0,
                fmt_arg1: 0,
                quote_policy,
                null_tok,
                true_tok,
                false_tok,
            });
        } else {
            let mut strs = Vec::with_capacity(nrows);
            for r in data_rows {
                if r.cell_len == ncols {
                    strs.push(all_cells[r.cell_start + c].unescaped(body, &owned_unesc));
                } else {
                    strs.push("");
                }
            }
            columns.push((col_names[c].clone(), Column::strings(strs), None));
            recipes.push(CsvColRecipe {
                fmt_kind: 0,
                fmt_arg0: 0,
                fmt_arg1: 0,
                quote_policy,
                null_tok: Vec::new(),
                true_tok: Vec::new(),
                false_tok: Vec::new(),
            });
        }
    }

    // Collect sparse cell exceptions and row exceptions.
    let mut cell_exc: Vec<(usize, usize, &[u8])> = Vec::new();
    let mut row_exc: Vec<(usize, &[u8])> = Vec::new();
    let mut scratch = Vec::with_capacity(64);
    let mut formatted = Vec::with_capacity(64);

    for (ri, r) in data_rows.iter().enumerate() {
        let is_last = ri + 1 == nrows;
        let want_term: &[u8] = if is_last && trailing_newline == 0 {
            b""
        } else {
            expected_term
        };
        if r.cell_len != ncols || r.term != want_term {
            row_exc.push((ri, r.raw_line));
            continue;
        }
        let row_cells = &all_cells[r.cell_start..r.cell_start + ncols];
        for c in 0..ncols {
            formatted.clear();
            format_csv_cell_into(
                &columns[c].1,
                columns[c].2.as_deref(),
                ri,
                &recipes[c],
                delim,
                quote,
                &mut scratch,
                &mut formatted,
            );
            let raw = row_cells[c].raw(body);
            if formatted.as_slice() != raw {
                cell_exc.push((ri, c, raw));
            }
        }
    }
    // Release parse buffers before assembling the Aura Batch and writing the output buffer.
    drop(rows);
    drop(all_cells);
    drop(owned_unesc);

    // Encode CSV recipe.
    let mut recipe = vec![
        delim,
        quote,
        u8::from(has_bom),
        line_ending,
        trailing_newline,
        u8::from(has_header),
    ];
    if has_header {
        write_bytes(&mut recipe, header_line);
    }
    write_uv(&mut recipe, ncols as u64);
    for rec in &recipes {
        recipe.push(rec.fmt_kind);
        recipe.push(rec.fmt_arg0);
        recipe.push(rec.fmt_arg1);
        recipe.push(rec.quote_policy);
        write_bytes(&mut recipe, &rec.null_tok);
        if rec.fmt_kind == 5 {
            write_bytes(&mut recipe, &rec.true_tok);
            write_bytes(&mut recipe, &rec.false_tok);
        }
    }

    // Encode sparse exceptions.
    let mut exc = Vec::new();
    write_uv(&mut exc, cell_exc.len() as u64);
    let mut prev_r = 0usize;
    for &(ri, ci, raw) in &cell_exc {
        write_uv(&mut exc, (ri - prev_r) as u64);
        prev_r = ri;
        write_uv(&mut exc, ci as u64);
        write_bytes(&mut exc, raw);
    }
    write_uv(&mut exc, row_exc.len() as u64);
    prev_r = 0;
    for &(ri, raw_line) in &row_exc {
        write_uv(&mut exc, (ri - prev_r) as u64);
        prev_r = ri;
        write_bytes(&mut exc, raw_line);
    }

    // Assemble Aura Batch.
    let mut batch_cols = Vec::with_capacity(ncols);
    let mut null_masks: Vec<(String, Vec<u8>)> = Vec::new();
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
        source_kind: SourceKind::Csv,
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

    let kind_label = if delim == b'\t' { "tsv" } else { "csv" };
    let aura_bytes = write_aura_with_revert(&batch, kind_label, &env, opts)?;
    Ok((aura_bytes, cell_exc.len() + row_exc.len()))
}

pub(crate) fn revert_csv(file: &File, env: &RevertEnvelope) -> Result<Vec<u8>> {
    let r = &env.recipe;
    let mut pos = 0usize;
    let delim = read_u8(r, &mut pos)?;
    let quote = read_u8(r, &mut pos)?;
    let has_bom = read_u8(r, &mut pos)? != 0;
    let line_ending = read_u8(r, &mut pos)?;
    let trailing_newline = read_u8(r, &mut pos)? != 0;
    let has_header = read_u8(r, &mut pos)? != 0;
    let header_line = if has_header {
        read_bytes(r, &mut pos)?
    } else {
        &[][..]
    };
    let ncols = read_uv(r, &mut pos)? as usize;
    let mut recipes = Vec::with_capacity(ncols);
    for _ in 0..ncols {
        let fmt_kind = read_u8(r, &mut pos)?;
        let fmt_arg0 = read_u8(r, &mut pos)?;
        let fmt_arg1 = read_u8(r, &mut pos)?;
        let quote_policy = read_u8(r, &mut pos)?;
        let null_tok = read_bytes(r, &mut pos)?.to_vec();
        let (true_tok, false_tok) = if fmt_kind == 5 {
            (
                read_bytes(r, &mut pos)?.to_vec(),
                read_bytes(r, &mut pos)?.to_vec(),
            )
        } else {
            (Vec::new(), Vec::new())
        };
        recipes.push(CsvColRecipe {
            fmt_kind,
            fmt_arg0,
            fmt_arg1,
            quote_policy,
            null_tok,
            true_tok,
            false_tok,
        });
    }

    // Parse sparse exceptions.
    let e = &env.exceptions;
    let mut epos = 0usize;
    let n_ce = read_uv(e, &mut epos)? as usize;
    let mut cell_exc: Vec<(usize, usize, &[u8])> = Vec::with_capacity(n_ce);
    let mut cur_r = 0usize;
    for _ in 0..n_ce {
        cur_r += read_uv(e, &mut epos)? as usize;
        let ci = read_uv(e, &mut epos)? as usize;
        let raw = read_bytes(e, &mut epos)?;
        cell_exc.push((cur_r, ci, raw));
    }
    let n_re = read_uv(e, &mut epos)? as usize;
    let mut row_exc: Vec<(usize, &[u8])> = Vec::with_capacity(n_re);
    cur_r = 0;
    for _ in 0..n_re {
        cur_r += read_uv(e, &mut epos)? as usize;
        let raw = read_bytes(e, &mut epos)?;
        row_exc.push((cur_r, raw));
    }

    let batch = file.query().floats(true).finish()?;
    let nrows = batch.parent_rows();
    if batch.columns().len() != ncols {
        return Err(Error::custom(format!(
            "CSV revert column mismatch: recipe expects {ncols}, file has {}",
            batch.columns().len()
        )));
    }

    let term: &[u8] = if line_ending == 1 { b"\r\n" } else { b"\n" };
    let mut out = Vec::with_capacity(env.payload_bytes as usize);
    if has_bom {
        out.extend_from_slice(&[0xef, 0xbb, 0xbf]);
    }
    if has_header {
        out.extend_from_slice(header_line);
        out.extend_from_slice(term);
    }

    let mut ce_i = 0usize;
    let mut re_i = 0usize;
    let mut scratch = Vec::with_capacity(64);
    for ri in 0..nrows {
        if re_i < row_exc.len() && row_exc[re_i].0 == ri {
            out.extend_from_slice(row_exc[re_i].1);
            re_i += 1;
            while ce_i < cell_exc.len() && cell_exc[ce_i].0 == ri {
                ce_i += 1;
            }
            continue;
        }
        for (ci, rec) in recipes.iter().enumerate().take(ncols) {
            if ci > 0 {
                out.push(delim);
            }
            if ce_i < cell_exc.len() && cell_exc[ce_i].0 == ri && cell_exc[ce_i].1 == ci {
                out.extend_from_slice(cell_exc[ce_i].2);
                ce_i += 1;
            } else {
                let bc = &batch.columns()[ci];
                format_csv_cell_into(
                    bc.data(),
                    bc.nulls(),
                    ri,
                    rec,
                    delim,
                    quote,
                    &mut scratch,
                    &mut out,
                );
            }
        }
        if ri + 1 < nrows || trailing_newline {
            out.extend_from_slice(term);
        }
    }
    Ok(out)
}
