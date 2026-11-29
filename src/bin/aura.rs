//! `aura` command-line tool: inspect, verify, print and benchmark `.aura` files.

use std::ffi::{OsStr, OsString};
use std::io::{self, BufWriter, Write};
use std::path::{Path, PathBuf};
use std::process::ExitCode;
use std::time::Instant;

use aura::{Axis, File, Kind, Schema};

const USAGE: &str = "\
Usage: aura <command> [options]

Commands:
  info <file>                  Columns, rows, blocks, time range, size and metadata
  verify <file>                Check every CRC and decode every block
  head <file> [-n N]           Print the first N rows (default 10) as tab-separated text
  bench <file> [--threads N]   Time a full read (N decoder threads, 1 to 64, default 1) and a block scan
  help                         Show this help

Options:
  -h, --help                   Show this help
  -V, --version                Show the version

head prints a header line with the column names, then one line per row. Nulls print as \\N; tabs,
newlines and backslashes inside strings print as \\t, \\n and \\\\. In a 2-axis file (an order book)
each line is one child row with its parent row's values and its group; a parent row without child
rows prints once with empty child fields.";

/// A user-facing error: printed as `error: <message>`, exit status 1. A closed output pipe (for example
/// `aura head f.aura | head -3`) ends the program quietly with status 0.
struct CliError {
    msg: String,
    broken_pipe: bool,
}

fn cli_err(msg: String) -> CliError {
    CliError {
        msg,
        broken_pipe: false,
    }
}

impl From<aura::Error> for CliError {
    fn from(e: aura::Error) -> Self {
        cli_err(e.to_string())
    }
}

impl From<io::Error> for CliError {
    fn from(e: io::Error) -> Self {
        CliError {
            msg: format!("cannot write output: {e}"),
            broken_pipe: e.kind() == io::ErrorKind::BrokenPipe,
        }
    }
}

type CliResult = Result<(), CliError>;

fn usage_error(msg: impl Into<String>) -> CliError {
    cli_err(format!("{}\nRun 'aura --help' for usage.", msg.into()))
}

fn main() -> ExitCode {
    let args: Vec<OsString> = std::env::args_os().skip(1).collect();
    match run(&args) {
        Ok(()) => ExitCode::SUCCESS,
        Err(e) if e.broken_pipe => ExitCode::SUCCESS,
        Err(e) => {
            eprintln!("error: {}", e.msg);
            ExitCode::FAILURE
        }
    }
}

fn is_help(a: &OsStr) -> bool {
    a == "-h" || a == "--help"
}

fn run(args: &[OsString]) -> CliResult {
    let Some(cmd) = args.first() else {
        return Err(usage_error("missing command"));
    };
    let rest = &args[1..];
    if is_help(cmd) || cmd == "help" {
        return print_out(USAGE);
    }
    if cmd == "-V" || cmd == "--version" {
        return print_out(&format!("aura {}", env!("CARGO_PKG_VERSION")));
    }
    if rest.iter().any(|a| is_help(a)) {
        return print_out(USAGE);
    }
    match cmd.to_str() {
        Some("info") => info(&one_file(rest, "info")?),
        Some("verify") => verify(&one_file(rest, "verify")?),
        Some("head") => {
            let (file, opts) = file_and_options(rest, "head", &["-n"])?;
            let n = match opts.first() {
                Some((_, v)) => parse_count(v, "-n", 0, usize::MAX)?,
                None => 10,
            };
            head(&file, n)
        }
        Some("bench") => {
            let (file, opts) = file_and_options(rest, "bench", &["--threads"])?;
            let threads = match opts.first() {
                Some((_, v)) => parse_count(v, "--threads", 1, 64)?,
                None => 1,
            };
            bench(&file, threads)
        }
        _ => Err(usage_error(format!(
            "unknown command '{}'",
            cmd.to_string_lossy()
        ))),
    }
}

fn print_out(text: &str) -> CliResult {
    let mut out = io::stdout().lock();
    writeln!(out, "{text}")?;
    Ok(())
}

/// Exactly one positional argument, the file.
fn one_file(rest: &[OsString], cmd: &str) -> Result<PathBuf, CliError> {
    let (file, _) = file_and_options(rest, cmd, &[])?;
    Ok(file)
}

/// One positional file argument plus `--name value` options from `allowed` (each at most once).
fn file_and_options(
    rest: &[OsString],
    cmd: &str,
    allowed: &[&str],
) -> Result<(PathBuf, Vec<(String, String)>), CliError> {
    let mut file: Option<PathBuf> = None;
    let mut opts: Vec<(String, String)> = Vec::new();
    let mut i = 0;
    while i < rest.len() {
        let a = &rest[i];
        let s = a.to_string_lossy();
        if s.starts_with('-') && s.len() > 1 {
            let name = s.to_string();
            if !allowed.contains(&name.as_str()) {
                return Err(usage_error(format!("unknown option '{name}' for '{cmd}'")));
            }
            if opts.iter().any(|(n, _)| *n == name) {
                return Err(usage_error(format!("option '{name}' given twice")));
            }
            let Some(v) = rest.get(i + 1) else {
                return Err(usage_error(format!("option '{name}' needs a value")));
            };
            opts.push((name, v.to_string_lossy().into_owned()));
            i += 2;
            continue;
        }
        if file.is_some() {
            return Err(usage_error(format!(
                "unexpected argument '{s}' for '{cmd}'"
            )));
        }
        file = Some(PathBuf::from(a));
        i += 1;
    }
    let file = file.ok_or_else(|| usage_error(format!("'{cmd}' needs a file")))?;
    Ok((file, opts))
}

fn parse_count(v: &str, name: &str, lo: usize, hi: usize) -> Result<usize, CliError> {
    match v.parse::<usize>() {
        Ok(n) if (lo..=hi).contains(&n) => Ok(n),
        _ if hi == usize::MAX => Err(usage_error(format!(
            "invalid {name} value '{v}': expected a whole number of at least {lo}"
        ))),
        _ => Err(usage_error(format!(
            "invalid {name} value '{v}': expected a whole number from {lo} to {hi}"
        ))),
    }
}

fn axis_name(a: Axis) -> &'static str {
    match a {
        Axis::Parent => "parent",
        Axis::Child => "child",
    }
}

fn info(path: &Path) -> CliResult {
    let size = std::fs::metadata(path)
        .map_err(|e| cli_err(format!("cannot open '{}': {e}", path.display())))?
        .len();
    let file = File::open(path)?;
    let schema = file.schema();
    let pr = file.parent_rows();
    let cr = file.child_rows();
    let mut o = String::new();
    let mut line = |s: String| {
        o.push_str(&s);
        o.push('\n');
    };
    line(format!("File:         {}", path.display()));
    let per_row = if pr > 0 {
        format!(", {:.3} bytes/row", size as f64 / pr as f64)
    } else {
        String::new()
    };
    line(format!(
        "Size:         {size} bytes ({:.3} MB){per_row}",
        size as f64 / 1e6
    ));
    if schema.num_groups() > 0 {
        line(format!("Rows:         {pr} parent, {cr} child"));
    } else {
        line(format!("Rows:         {pr}"));
    }
    line(format!(
        "Blocks:       {} (target {} parent rows each)",
        file.num_blocks(),
        schema.raw().block_target
    ));
    match (schema.time_column(), file.time_range()) {
        (Some(name), Some((lo, hi))) => {
            let py = aura::py_types::PyTypes::from_file(&file, &schema)
                .ok()
                .flatten();
            let ti = schema.time_column_index().unwrap_or(0);
            let (lo, hi) = (
                time_text(&schema, py.as_ref(), ti, lo),
                time_text(&schema, py.as_ref(), ti, hi),
            );
            line(format!("Time column:  {name}, range {lo} .. {hi}"))
        }
        (Some(name), None) => line(format!("Time column:  {name} (no rows)")),
        (None, _) => line("Time column:  none".to_string()),
    }
    if schema.num_groups() > 0 {
        let groups: Vec<String> = schema
            .group_names()
            .iter()
            .enumerate()
            .map(|(g, n)| {
                let dir = match schema.group_direction(g) {
                    Some(-1) => "descending",
                    Some(1) => "ascending",
                    _ => "unordered",
                };
                format!("{n} ({dir})")
            })
            .collect();
        line(format!("Groups:       {}", groups.join(", ")));
    }
    let mut keys: Vec<String> = file.metadata().into_keys().collect();
    keys.sort();
    line(format!(
        "Metadata:     {}",
        if keys.is_empty() {
            "none".to_string()
        } else {
            keys.join(", ")
        }
    ));
    let (col_bytes, _) = file.column_bytes()?;
    let other = size.saturating_sub(col_bytes.iter().sum::<u64>());
    line(format!(
        "Other bytes:  {other} (header, block directory, row counts, book seeds)"
    ));
    line(String::new());
    line(format!("Columns ({}):", schema.num_columns()));
    let cols = schema.columns();
    let w = cols.iter().map(|c| c.name.len()).max().unwrap_or(4).max(4);
    line(format!(
        "  {:>3}  {:<w$}  {:<7}  {:>8}  {:<8}  {:<11}  {:<11}  {:<6}  {:>12}  {:>6}",
        "#",
        "name",
        "kind",
        "decimals",
        "nullable",
        "predictor",
        "context",
        "axis",
        "bytes",
        "share"
    ));
    for (i, c) in cols.iter().enumerate() {
        let decimals = match (c.kind, c.decimals) {
            (_, Some(d)) if c.exceptions => format!("{d}+exc"),
            (_, Some(d)) => d.to_string(),
            (Kind::Float64, None) => "raw".to_string(),
            _ => "-".to_string(),
        };
        let bytes = col_bytes.get(i).copied().unwrap_or(0);
        let share = if size > 0 {
            format!("{:.1}%", 100.0 * bytes as f64 / size as f64)
        } else {
            "-".to_string()
        };
        line(format!(
            "  {:>3}  {:<w$}  {:<7}  {:>8}  {:<8}  {:<11}  {:<11}  {:<6}  {:>12}  {:>6}",
            i,
            c.name,
            c.kind.name(),
            decimals,
            if c.nullable { "yes" } else { "no" },
            c.predictor,
            c.context,
            axis_name(c.axis),
            bytes,
            share
        ));
    }
    print_out(o.trim_end())
}

/// A stored value of time column `ti` as text: the value of a raw float, float32, float16 or uint64
/// column, else the integer (ticks).
fn time_text(schema: &Schema, py: Option<&aura::py_types::PyTypes>, ti: usize, v: i64) -> String {
    let sl = &schema.raw().columns[ti];
    let ps = py.and_then(|p| p.column(ti));
    if sl.phys_kind == aura::ffi::AURA_KIND_FLOAT64 && sl.scale == aura::RAW_FLOAT_SCALE {
        format!("{}", f64::from_bits(v as u64))
    } else if sl.column_flags & aura::ffi::AURA_COL_F32 != 0 {
        format!("{}", f32::from_bits(v as u32))
    } else if ps
        .is_some_and(|s| matches!(s.encoding, Some(aura::py_types::PyEncoding::Float16Bits)))
    {
        format!("{}", aura::py_types::f16_to_f64(v as u16))
    } else if ps.is_some_and(|s| s.is_uint64) {
        (v as u64).to_string()
    } else {
        v.to_string()
    }
}

fn verify(path: &Path) -> CliResult {
    let t0 = Instant::now();
    let f = File::open(path)?;
    let b = f
        .query()
        .verify_crc(true)
        .finish()
        .map_err(|e| cli_err(format!("'{}' failed verification: {e}", path.display())))?;
    print_out(&format!(
        "OK: {} parent rows, {} child rows, {} blocks verified in {:.2} ms",
        b.parent_rows(),
        b.child_rows(),
        f.num_blocks(),
        t0.elapsed().as_secs_f64() * 1e3
    ))
}

fn bench(path: &Path, threads: usize) -> CliResult {
    let f = File::open(path)?;
    if f.parent_rows() == 0 {
        return print_out("nothing to time: the file has no rows");
    }
    let pr = f.parent_rows();
    let reps = if pr > 10_000_000 { 5 } else { 20 };

    let _ = f
        .query()
        .raw_columns(true)
        .threads(threads)
        .verify_crc(false)
        .finish()?;
    let mut best_mat = f64::MAX;
    for _ in 0..reps {
        let t0 = Instant::now();
        let b = f
            .query()
            .raw_columns(true)
            .threads(threads)
            .verify_crc(false)
            .finish()?;
        std::hint::black_box(b.parent_rows());
        best_mat = best_mat.min(t0.elapsed().as_secs_f64());
    }

    let mut best_scan = f64::MAX;
    for _ in 0..reps {
        let t0 = Instant::now();
        let mut sc = aura::scan(path)?.verify_crc(false).threads(threads);
        let mut rows = 0usize;
        while let Some(blk) = sc.next_block()? {
            rows += blk.parent_rows();
        }
        std::hint::black_box(rows);
        best_scan = best_scan.min(t0.elapsed().as_secs_f64());
    }

    let plural = if threads == 1 { "" } else { "s" };
    print_out(&format!(
        "Full read ({threads} thread{plural}): {:.2} ns/row ({:.1}M rows/s)\n\
         Block scan ({threads} thread{plural}): {:.2} ns/row ({:.1}M rows/s)\n\
         Best of {reps} runs over {} parent rows (SIMD kernels: {})",
        best_mat * 1e9 / pr as f64,
        (pr as f64 / 1e6) / best_mat,
        best_scan * 1e9 / pr as f64,
        (pr as f64 / 1e6) / best_scan,
        f.parent_rows(),
        simd_kernels()
    ))
}

/// The SIMD kernels the C core was built with ("avx2", "neon", ... or "none").
fn simd_kernels() -> String {
    // SAFETY: aura_simd returns a pointer to a static NUL-terminated string.
    unsafe { std::ffi::CStr::from_ptr(aura::ffi::aura_simd()) }
        .to_string_lossy()
        .into_owned()
}

/* ---------- head ---------- */

/// Exact decimal text of `ticks / 10^scale`.
fn fixed(ticks: i128, scale: u8) -> String {
    if scale == 0 {
        return ticks.to_string();
    }
    let p = 10u128.pow(u32::from(scale));
    let mag = ticks.unsigned_abs();
    let sign = if ticks < 0 { "-" } else { "" };
    format!(
        "{sign}{}.{:0width$}",
        mag / p,
        mag % p,
        width = scale as usize
    )
}

fn escape(bytes: &[u8]) -> String {
    let s = String::from_utf8_lossy(bytes);
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '\\' => out.push_str("\\\\"),
            '\t' => out.push_str("\\t"),
            '\n' => out.push_str("\\n"),
            '\r' => out.push_str("\\r"),
            c => out.push(c),
        }
    }
    out
}

fn uuid(b: &[u8; 16]) -> String {
    let h: String = b.iter().map(|x| format!("{x:02x}")).collect();
    format!(
        "{}-{}-{}-{}-{}",
        &h[0..8],
        &h[8..12],
        &h[12..16],
        &h[16..20],
        &h[20..32]
    )
}

/// Text of row `r` of column `column` in a scanned block.
fn cell(
    blk: &aura::ScanBlock<'_>,
    schema: &Schema,
    py: Option<&aura::py_types::PyTypes>,
    dicts: &[Vec<String>],
    column: usize,
    r: usize,
) -> String {
    let ps = py.and_then(|p| p.column(column));
    if blk.nulls(column).is_some_and(|n| n[r] != 0) {
        if ps.is_some_and(|s| s.nan == Some(aura::py_types::NanMode::Null)) {
            return "NaN".to_string();
        }
        return "\\N".to_string();
    }
    let Some(c) = schema.column(column) else {
        return String::new();
    };
    if let Some(s) = ps {
        if let Some(ref enc) = s.encoding {
            match enc {
                aura::py_types::PyEncoding::IntString => {
                    return blk
                        .i64_slice(column)
                        .map(|v| v[r].to_string())
                        .unwrap_or_default();
                }
                aura::py_types::PyEncoding::Template(tmpl) => {
                    return blk
                        .i64_slice(column)
                        .and_then(|v| aura::py_types::format_template_one(v[r], tmpl).ok())
                        .map(|t| escape(t.as_bytes()))
                        .unwrap_or_default();
                }
                aura::py_types::PyEncoding::Uuid(form) => {
                    return blk
                        .bytes16_slice(column)
                        .map(|v| aura::py_types::format_uuid(&v[r], *form))
                        .unwrap_or_default();
                }
                aura::py_types::PyEncoding::Float32Bits => {
                    return blk
                        .i64_slice(column)
                        .map(|v| format!("{}", f32::from_bits(v[r] as u32)))
                        .unwrap_or_default();
                }
                aura::py_types::PyEncoding::Float16Bits => {
                    return blk
                        .i64_slice(column)
                        .map(|v| format!("{}", aura::py_types::f16_to_f64(v[r] as u16)))
                        .unwrap_or_default();
                }
            }
        }
    }
    match c.kind {
        Kind::Int64 => blk
            .i128_at(column, r)
            .map(|v| {
                let dec = c.decimals.unwrap_or(0);
                if dec == 0 && ps.is_some_and(|s| s.is_uint64) {
                    (v as u64).to_string()
                } else {
                    fixed(v, dec)
                }
            })
            .unwrap_or_default(),
        Kind::Float64 => blk
            .f64_slice(column)
            .map(|v| {
                let mut fv = v[r];
                if let Some(s) = ps {
                    if s.nan == Some(aura::py_types::NanMode::Mark) {
                        if let Some(dec) = c.decimals {
                            if fv == aura::py_types::nan_mark(dec) {
                                fv = f64::NAN;
                            }
                        }
                    }
                    if s.is_float32 {
                        return format!("{}", fv as f32);
                    }
                }
                format!("{fv}")
            })
            .unwrap_or_default(),
        Kind::Bool => blk
            .u8_slice(column)
            .map(|v| (if v[r] != 0 { "true" } else { "false" }).to_string())
            .unwrap_or_default(),
        Kind::Bytes16 => blk
            .bytes16_slice(column)
            .map(|v| uuid(&v[r]))
            .unwrap_or_default(),
        Kind::Str => blk
            .str_ids(column)
            .and_then(|v| usize::try_from(v[r]).ok())
            .and_then(|id| dicts[column].get(id).cloned())
            .unwrap_or_default(),
    }
}

fn head(path: &Path, n: usize) -> CliResult {
    let mut sc = aura::scan(path)?;
    let schema = sc.schema().clone();
    let py = aura::py_types::PyTypes::from_file(sc.file(), &schema)?;
    let ncolumns = schema.num_columns();
    let mut dicts: Vec<Vec<String>> = vec![Vec::new(); ncolumns];
    for (i, d) in dicts.iter_mut().enumerate() {
        if schema.column(i).is_some_and(|c| c.kind == Kind::Str) {
            *d = sc.file().str_dict(i)?.iter().map(escape).collect();
        }
    }
    let ordered = py.as_ref().map_or_else(
        || (0..ncolumns).collect::<Vec<usize>>(),
        |p| p.column_order(&schema),
    );
    let parent: Vec<usize> = ordered
        .iter()
        .copied()
        .filter(|&i| schema.column(i).is_some_and(|c| c.axis == Axis::Parent))
        .collect();
    let child: Vec<usize> = ordered
        .iter()
        .copied()
        .filter(|&i| schema.column(i).is_some_and(|c| c.axis == Axis::Child))
        .collect();
    let groups = schema.group_names();
    let grouped = !groups.is_empty();

    let stdout = io::stdout();
    let mut out = BufWriter::new(stdout.lock());
    let mut emit =
        |fields: Vec<String>| -> io::Result<()> { writeln!(out, "{}", fields.join("\t")) };
    let result = (|| -> Result<(), CliError> {
        let mut header: Vec<String> = parent
            .iter()
            .map(|&i| schema.column_name(i).to_string())
            .collect();
        if grouped {
            header.push("group".to_string());
            header.extend(child.iter().map(|&i| schema.column_name(i).to_string()));
        }
        emit(header)?;
        let mut printed = 0usize;
        while printed < n {
            let Some(blk) = sc.next_block()? else { break };
            let mut c_pos = 0usize;
            for m in 0..blk.parent_rows() {
                if printed >= n {
                    break;
                }
                let pvals: Vec<String> = parent
                    .iter()
                    .map(|&i| cell(&blk, &schema, py.as_ref(), &dicts, i, m))
                    .collect();
                if !grouped {
                    emit(pvals)?;
                    printed += 1;
                    continue;
                }
                let mut any = false;
                for (g, gname) in groups.iter().enumerate() {
                    let cnt = blk
                        .group_counts(g)
                        .and_then(|c| usize::try_from(c[m]).ok())
                        .unwrap_or(0);
                    for _ in 0..cnt {
                        if printed < n && c_pos < blk.child_rows() {
                            let mut row = pvals.clone();
                            row.push((*gname).to_string());
                            row.extend(
                                child
                                    .iter()
                                    .map(|&i| cell(&blk, &schema, py.as_ref(), &dicts, i, c_pos)),
                            );
                            emit(row)?;
                            printed += 1;
                        }
                        c_pos += 1;
                        any = true;
                    }
                }
                if !any && printed < n {
                    let mut row = pvals;
                    row.push(String::new());
                    row.extend(child.iter().map(|_| String::new()));
                    emit(row)?;
                    printed += 1;
                }
            }
        }
        Ok(())
    })();
    result?;
    out.flush()?;
    Ok(())
}
