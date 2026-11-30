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
  write <in> <out> [options]   Write the table of the file <in> again as <out> (see below)
  help                         Show this help

Options:
  -h, --help                   Show this help
  -V, --version                Show the version

head prints a header line with the column names, then one line per row. Nulls print as \\N; tabs,
newlines and backslashes inside strings print as \\t, \\n and \\\\. In a 2-axis file (an order book)
each line is one child row with its parent row's values and its group; a parent row without child
rows prints once with empty child fields.

write options: --book (the table is an order book of level updates, one row per level: the core finds the
roles not given), --ts C, --side C, --price C, --qty C, --snapshot C, --no-snapshot, --message C (a column
whose change starts a message; may repeat), --fold (opt-in: a wide snapshot table, one price and one
quantity column per level, stored as a book against the previous snapshot: smaller files, slower reads, as
every read replays the book; by default its level columns are stored as they are and read directly),
--block-size N. A book whose roles the values and names do not decide is an error naming what to state;
`aura info` lists each role as stated or found.";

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
        Some("write") => write_cmd(rest),
        _ => Err(usage_error(format!(
            "unknown command '{}'",
            cmd.to_string_lossy()
        ))),
    }
}

/// `aura write <in> <out> [options]`: the table of `in` (a plain table) written again, as a book with --book
fn write_cmd(rest: &[OsString]) -> CliResult {
    let mut files: Vec<PathBuf> = Vec::new();
    let mut opts = aura::WriteOptions::new();
    let mut book: Option<aura::Book> = None;
    let mut i = 0;
    while i < rest.len() {
        let a = rest[i].to_string_lossy().into_owned();
        let value = |i: usize| -> Result<String, CliError> {
            rest.get(i + 1)
                .map(|v| v.to_string_lossy().into_owned())
                .ok_or_else(|| usage_error(format!("option '{a}' needs a value")))
        };
        let b = || book.clone().unwrap_or_default();
        match a.as_str() {
            "--book" => book = Some(b()),
            "--fold" => opts = opts.fold_snapshots(),
            "--no-snapshot" => book = Some(b().no_snapshot()),
            "--ts" | "--side" | "--price" | "--qty" | "--snapshot" | "--message"
            | "--block-size" => {
                let v = value(i)?;
                i += 1;
                match a.as_str() {
                    "--ts" => opts = opts.time_column(&v),
                    "--side" => book = Some(b().side(&v)),
                    "--price" => book = Some(b().price(&v)),
                    "--qty" => book = Some(b().qty(&v)),
                    "--snapshot" => book = Some(b().snapshot(&v)),
                    "--message" => book = Some(b().message_column(&v)),
                    _ => {
                        opts = opts.block_size(parse_count(&v, "--block-size", 16, 1 << 24)? as u32)
                    }
                }
            }
            s if s.starts_with('-') && s.len() > 1 => {
                return Err(usage_error(format!("unknown option '{s}' for 'write'")))
            }
            _ => files.push(PathBuf::from(&rest[i])),
        }
        i += 1;
    }
    if files.len() != 2 {
        return Err(usage_error(
            "'write' needs an input file and an output file",
        ));
    }
    let file = File::open(&files[0])?;
    if file.schema().num_groups() > 0 {
        return Err(cli_err(format!(
            "'{}' holds messages and levels; 'write' takes a plain table",
            files[0].display()
        )));
    }
    let batch = file.query().finish()?;
    if let Some(b) = book {
        opts = opts.book(b);
    }
    aura::write_with(&files[1], &batch, &opts)?;
    Ok(())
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
            let (lo, hi) = (time_text(lo), time_text(hi));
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
    for (role, how) in file.book_roles() {
        line(format!("Book role:    {role}: {how}"));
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

/// A time of the time column as text (the core gives it in the column's own domain)
fn time_text(v: aura::TimeValue) -> String {
    match v {
        aura::TimeValue::Int(x) => x.to_string(),
        aura::TimeValue::UInt(x) => x.to_string(),
        aura::TimeValue::Float(x) => format!("{x}"),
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

    let _ = f.query().threads(threads).verify_crc(false).finish()?;
    let mut best_mat = f64::MAX;
    for _ in 0..reps {
        let t0 = Instant::now();
        let b = f.query().threads(threads).verify_crc(false).finish()?;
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

/// Text of row `r` of column `column` in a scanned block (the core gives every column in its own type: text
/// formatted, float bit lanes as floats)
fn cell(blk: &aura::ScanBlock<'_>, schema: &Schema, column: usize, r: usize) -> String {
    if blk.nulls(column).is_some_and(|n| n[r] != 0) {
        return "\\N".to_string();
    }
    let sl = &schema.raw().columns[column];
    let t = sl.logical.type_;
    if let Some(b) = blk.text(column, r) {
        return escape(b);
    }
    if let Some(v) = blk.f64_slice(column) {
        return if t == aura::ffi::AURA_T_FLOAT32 {
            format!("{}", v[r] as f32)
        } else {
            format!("{}", v[r])
        };
    }
    if let Some(v) = blk.u8_slice(column) {
        return (if v[r] != 0 { "true" } else { "false" }).to_string();
    }
    if let Some(v) = blk.bytes16_slice(column) {
        return uuid(&v[r]);
    }
    match blk.i128_at(column, r) {
        Some(v) if t == aura::ffi::AURA_T_UINT64 => (v as u64).to_string(),
        Some(v) if t == aura::ffi::AURA_T_DECIMAL => fixed(v, sl.logical.dec_scale),
        Some(v) => fixed(v, sl.scale),
        None => String::new(),
    }
}

fn head(path: &Path, n: usize) -> CliResult {
    let mut sc = aura::scan(path)?;
    let schema = sc.schema().clone();
    let ncolumns = schema.num_columns();
    let mut ordered: Vec<usize> = (0..ncolumns).collect();
    ordered.sort_by_key(|&i| schema.raw().columns[i].position);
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
                let pvals: Vec<String> =
                    parent.iter().map(|&i| cell(&blk, &schema, i, m)).collect();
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
                            row.extend(child.iter().map(|&i| cell(&blk, &schema, i, c_pos)));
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
