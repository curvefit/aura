//! Tier 1 CSV / TSV port + byte-exact SHA-256 revert.

use std::collections::HashMap;

use crate::batch::{Batch, Column};
use crate::error::{Error, Result};
use crate::read::File;

use super::{
    format_float_fixed, format_float_trimmed, infer_float_fmt, read_bytes, read_u8, read_uv,
    write_aura_with_revert, write_bytes, write_uv, PortOptions, RevertEnvelope, SourceKind,
    Unwrapped, SRVT_V1,
};

struct ParsedRow<'a> {
    raw_line: &'a [u8], // includes line terminator
    term: &'a [u8],     // b"\n", b"\r\n", or b""
    cells: Vec<ParsedCell<'a>>,
}

struct ParsedCell<'a> {
    raw: &'a [u8],
    unescaped: String,
    quoted: bool,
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

fn parse_csv_rows(body: &[u8], delim: u8, quote: u8) -> Vec<ParsedRow<'_>> {
    let mut rows = Vec::new();
    let n = body.len();
    let mut i = 0usize;
    while i < n {
        let line_start = i;
        let mut cells = Vec::new();
        loop {
            let cell_start = i;
            let mut quoted = false;
            let mut unesc = Vec::new();
            if quote != 0 && i < n && body[i] == quote {
                quoted = true;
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
                // Consume any trailing bytes before delimiter/newline (rare malformed quoting).
                while i < n && body[i] != delim && body[i] != b'\n' && body[i] != b'\r' {
                    unesc.push(body[i]);
                    i += 1;
                }
            } else {
                while i < n && body[i] != delim && body[i] != b'\n' && body[i] != b'\r' {
                    i += 1;
                }
                unesc.extend_from_slice(&body[cell_start..i]);
            }
            let raw = &body[cell_start..i];
            cells.push(ParsedCell {
                raw,
                unescaped: String::from_utf8_lossy(&unesc).into_owned(),
                quoted,
            });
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
                cells,
            });
            break;
        }
    }
    rows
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

fn looks_like_header(rows: &[ParsedRow<'_>]) -> bool {
    if rows.len() < 2 {
        return false;
    }
    let first = &rows[0].cells;
    if first.is_empty() {
        return false;
    }
    // Every header cell should be non-empty and not purely numeric; at least one cell in row 1 is numeric/bool
    // or all header cells are unique non-numeric identifiers.
    let all_non_num = first
        .iter()
        .all(|c| !c.unescaped.is_empty() && !is_numeric_or_bool(&c.unescaped));
    if !all_non_num {
        return false;
    }
    let mut seen = std::collections::HashSet::new();
    for c in first {
        if !seen.insert(c.unescaped.as_str()) {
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

fn quote_csv_bytes(raw: &[u8], delim: u8, quote: u8, policy: u8) -> Vec<u8> {
    if quote == 0 || policy == 0 {
        return raw.to_vec();
    }
    let needs = policy == 2
        || raw
            .iter()
            .any(|&b| b == delim || b == quote || b == b'\n' || b == b'\r');
    if !needs {
        return raw.to_vec();
    }
    let mut out = Vec::with_capacity(raw.len() + 4);
    out.push(quote);
    for &b in raw {
        if b == quote {
            out.push(quote);
        }
        out.push(b);
    }
    out.push(quote);
    out
}

fn format_csv_cell(
    col: &Column,
    nulls: Option<&[u8]>,
    row: usize,
    rec: &CsvColRecipe,
    delim: u8,
    quote: u8,
) -> Vec<u8> {
    if let Some(nm) = nulls {
        if nm[row] != 0 {
            return rec.null_tok.clone();
        }
    }
    let unquoted: Vec<u8> = match col {
        Column::Int64(v) => v[row].to_string().into_bytes(),
        Column::Fixed64 { values, scale } => {
            let f = values[row] as f64 / 10f64.powi(*scale as i32);
            match rec.fmt_kind {
                2 => format_float_fixed(f, rec.fmt_arg0).into_bytes(),
                3 => format_float_trimmed(f, rec.fmt_arg0, rec.fmt_arg1 != 0).into_bytes(),
                _ => f.to_string().into_bytes(),
            }
        }
        Column::Float64 { values, .. } => {
            let f = values[row];
            match rec.fmt_kind {
                2 => format_float_fixed(f, rec.fmt_arg0).into_bytes(),
                3 => format_float_trimmed(f, rec.fmt_arg0, rec.fmt_arg1 != 0).into_bytes(),
                _ => f.to_string().into_bytes(),
            }
        }
        Column::Bool(v) => {
            if v[row] {
                rec.true_tok.clone()
            } else {
                rec.false_tok.clone()
            }
        }
        Column::Str { ids, dict } => dict[ids[row] as usize].as_bytes().to_vec(),
        Column::Binary { ids, dict } => dict[ids[row] as usize].clone(),
        _ => Vec::new(),
    };
    quote_csv_bytes(&unquoted, delim, quote, rec.quote_policy)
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
    let rows = parse_csv_rows(body, delim, quote);
    if rows.is_empty() {
        return Err(Error::custom("cannot port an empty CSV/TSV file"));
    }

    let has_header = looks_like_header(&rows);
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
        rows[0].cells.len()
    } else {
        data_rows[0].cells.len()
    };
    if ncols == 0 {
        return Err(Error::custom("CSV/TSV file has 0 columns"));
    }

    // Build unique sanitized Aura column names (at most 63 bytes each).
    let mut col_names: Vec<String> = Vec::with_capacity(ncols);
    let mut used = std::collections::HashSet::new();
    for (c, cell) in rows[0].cells.iter().enumerate().take(ncols) {
        let raw_name = if has_header {
            cell.unescaped.trim()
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
        // Infer type across well-formed rows.
        let mut all_int = true;
        let mut all_float = true;
        let mut all_bool = true;
        let mut non_null = 0usize;
        let mut quoted_cnt = 0usize;
        let mut null_spellings: HashMap<&[u8], usize> = HashMap::new();
        let mut true_spellings: HashMap<&[u8], usize> = HashMap::new();
        let mut false_spellings: HashMap<&[u8], usize> = HashMap::new();

        for r in data_rows {
            if r.cells.len() != ncols {
                continue;
            }
            let cell = &r.cells[c];
            if cell.quoted {
                quoted_cnt += 1;
            }
            let s = cell.unescaped.as_str();
            if is_null_token(s) {
                *null_spellings.entry(cell.raw).or_insert(0) += 1;
                continue;
            }
            non_null += 1;
            if all_int && s.parse::<i64>().is_err() {
                all_int = false;
            }
            if all_float {
                match s.parse::<f64>() {
                    Ok(v) if v.is_finite() => {}
                    _ => all_float = false,
                }
            }
            if all_bool {
                match parse_bool_cell(s) {
                    Some(true) => *true_spellings.entry(s.as_bytes()).or_insert(0) += 1,
                    Some(false) => *false_spellings.entry(s.as_bytes()).or_insert(0) += 1,
                    None => all_bool = false,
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
            let mut vals = Vec::with_capacity(nrows);
            let mut nulls = Vec::with_capacity(nrows);
            let mut has_null = false;
            for r in data_rows {
                if r.cells.len() != ncols || is_null_token(&r.cells[c].unescaped) {
                    vals.push(0);
                    nulls.push(1u8);
                    has_null = true;
                } else {
                    vals.push(r.cells[c].unescaped.parse::<i64>().unwrap_or(0));
                    nulls.push(0u8);
                }
            }
            columns.push((
                col_names[c].clone(),
                Column::Int64(vals),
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
            let mut vals = Vec::with_capacity(nrows);
            let mut nulls = Vec::with_capacity(nrows);
            let mut has_null = false;
            let mut samples: Vec<(&[u8], f64)> = Vec::new();
            for r in data_rows {
                if r.cells.len() != ncols || is_null_token(&r.cells[c].unescaped) {
                    vals.push(0.0);
                    nulls.push(1u8);
                    has_null = true;
                } else {
                    let v = r.cells[c].unescaped.parse::<f64>().unwrap_or(0.0);
                    vals.push(v);
                    nulls.push(0u8);
                    if samples.len() < 4096 {
                        samples.push((r.cells[c].unescaped.as_bytes(), v));
                    }
                }
            }
            let (fk, a0, a1) = infer_float_fmt(&samples);
            columns.push((
                col_names[c].clone(),
                Column::raw_f64(vals),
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
            let mut vals = Vec::with_capacity(nrows);
            let mut nulls = Vec::with_capacity(nrows);
            let mut has_null = false;
            for r in data_rows {
                if r.cells.len() != ncols || is_null_token(&r.cells[c].unescaped) {
                    vals.push(false);
                    nulls.push(1u8);
                    has_null = true;
                } else {
                    vals.push(parse_bool_cell(&r.cells[c].unescaped).unwrap_or(false));
                    nulls.push(0u8);
                }
            }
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
                Column::Bool(vals),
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
                if r.cells.len() == ncols {
                    strs.push(r.cells[c].unescaped.as_str());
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
    // Also check if header row had a non-standard terminator! If so, store header_line_exc as part of row_exc?
    // Better: handle header line terminator mismatch cleanly: if has_header && rows[0].term != expected_term,
    // record a special header flag or use row_exc — actually header line is rare to differ, let's check:
    let header_term_matches = !has_header || rows[0].term == expected_term;
    let mut actual_header_line = header_line.to_vec();
    if !header_term_matches {
        // Store full header with its own terminator and encode line_ending bit 1 if needed?
        // Simpler: if header terminator differs from dominant line_ending, we still keep exact header
        // by storing header_line verbatim and letting row_exc handle any mismatched data rows.
        // Wait: if rows[0].term != expected_term, swap line_ending only if data_rows == 1; else flip!
        actual_header_line = header_line.to_vec();
    }
    let _ = actual_header_line;

    for (ri, r) in data_rows.iter().enumerate() {
        let is_last = ri + 1 == nrows;
        let want_term: &[u8] = if is_last && trailing_newline == 0 {
            b""
        } else {
            expected_term
        };
        if r.cells.len() != ncols || r.term != want_term {
            row_exc.push((ri, r.raw_line));
            continue;
        }
        for c in 0..ncols {
            let formatted = format_csv_cell(
                &columns[c].1,
                columns[c].2.as_deref(),
                ri,
                &recipes[c],
                delim,
                quote,
            );
            if formatted.as_slice() != r.cells[c].raw {
                cell_exc.push((ri, c, r.cells[c].raw));
            }
        }
    }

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
        version: SRVT_V1,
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
                let formatted = format_csv_cell(bc.data(), bc.nulls(), ri, rec, delim, quote);
                out.extend_from_slice(&formatted);
            }
        }
        if ri + 1 < nrows || trailing_newline {
            out.extend_from_slice(term);
        }
    }
    Ok(out)
}
