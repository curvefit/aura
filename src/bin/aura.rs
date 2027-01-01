//! `aura` command-line tool: inspect, verify, print, benchmark and write `.aura` files.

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
  verify <file> --against <source> [--require-same-file] [--threads N]
                               Also restore the source and compare it with <source>; nothing is written
                               ('aura verify --help' says what that proves)
  head <file> [-n N]           Print the first N rows (default 10) as tab-separated text
  ohlcv <file> <interval> --price C [options]
                               Synthesize OHLCV bars at any interval ('aura ohlcv --help' for options)
  bench <file> [--threads N]   Time a full read (N decoder threads, 1 to 64, default 1) and a block scan
  write <in> <out> [options]   Write the table of <in> (an .aura file or a CSV file) as <out> (see below)
  port <in> <out> [options]    Losslessly port CSV/TSV/JSON/NDJSON/DBN/Arrow/Parquet (or .gz/.zst/.zip) with SHA-256 revert recipe
                               ('aura port --help' for the options)
  revert <in.aura> <out> [options]
                               Restore original payload from source.revert attachment and verify SHA-256
                               ('aura revert --help' for the options; --check writes nothing)
  suggest <in> [options]       What write would choose for <in>, without writing: the plan and its relations
  plan export <file>           Print the plan of a file as text (write --plan takes it)
  notes show <file>            Print the notes area: the 512 bytes of text at the start of the file
  notes edit <file> --description TEXT
                               Rewrite the notes area in place with a new description (nothing else changes)
  join <out> <in>...           Join files coded alike into <out>, block by block (no re-encoding)
  append <file> <in>...        Append files to <file> block by block (it is replaced in one step)
  repair <in> <out>            Write what can be read of a damaged or unfinished file as <out>
  help                         Show this help

Options:
  -h, --help                   Show this help
  -V, --version                Show the version

head prints a header line with the column names, then one line per row. Nulls print as \\N; tabs,
newlines and backslashes inside strings print as \\t, \\n and \\\\. In a 2-axis file (an order book)
each line is one child row with its parent row's values and its group; a parent row without child
rows prints once with empty child fields.

Run 'aura <command> --help' for the options of one command ('aura write --help' for write and suggest).";

const WRITE_HELP: &str = "\
Usage: aura write <in> <out> [options]
       aura suggest <in> [options]

write options: --book (the table is an order book of level updates, one row per level: the core finds the
roles not given), --ts C, --no-ts (no time column), --side C, --price C, --qty C, --snapshot C, --no-snapshot,
--message C (a column whose change starts a message; may repeat), --fold (opt-in: a wide snapshot table, one
price and one quantity column per level, stored as a book against the previous snapshot: smaller files, slower reads, as
every read replays the book; by default its level columns are stored as they are and read directly),
--block-size N (rows per block; messages for a book). A book whose roles the values and names do not decide is an error naming what to state;
`aura info` lists each role as stated or found.

write and suggest read <in> as an .aura file (a plain table) or as CSV: a header line of column names, commas,
double quotes around a field that holds a comma, a quote (doubled) or a line break. --names a,b,c names the
columns of a CSV file without a header line (--no-header alone names them c0, c1, ...). A CSV column is int64
when every cell is an integer, else float64 when every cell is a number, else bool when every cell is true or
false in any case (true, True, TRUE), 1 or 0, with at least one word, else text; an empty cell is a null (in a
text column: the empty string). Other inputs (Arrow IPC, Parquet) are
not read by this tool: write them with the Python package.

More write options: --plan FILE (a saved plan: an .aura file, whose plan is used, or the text of `aura plan
export` or `aura suggest`; the table is stored the way the plan says and nothing is discovered; the plan must
name the table's columns with their types; a plan made for other data costs size, never data; the plan of an
order book carries its roles, so the output is that book again),
--relation 'COL=PRED(REF,REF)' (a predictor you know, by the names `aura info` prints, like 'ask=diff(bid)' or
'mid=float_expr(bid,ask)'; may repeat), --plain COL, --scale COL=N (a float column's decimals),
--key COL (record per-block min/max or value set for COL so where= queries skip blocks; Format 1.2; may repeat),
--no-discover (only stated relations; every other column is stored plain; --discover asks for discovery, which
is the default), --description TEXT (one line for
the notes area), --profile fast|default|small (encoder effort: small codes harder, usually but not always
smaller), --report (print what was chosen, as suggest does).";

const PORT_HELP: &str = "\
Usage: aura port <in> <out> [options]

--ts C (the time column; without it: the first timestamp column, else the first integer or date column named like a
time), --no-ts (no time column), --key C (record per-block min/max or value set for C so where= queries skip blocks;
Format 1.2; may repeat), --block-size N (rows per block), --profile fast|default|small, --description TEXT (one line
for the notes area), --entry NAME (the entry of a .zip with several files), --threads N (work on about N CPUs, 1 to
64; default: every CPU the process may run on; the file does not depend on it).

List columns of a Parquet file (of values, or of structs of values) are stored as child rows of their rows. When they
are the two sides of an order book, say so: --level NAME=BIDS,ASKS (may repeat, one for every pair of lists) makes one
level column of the bids' and the asks' list; a list of structs is named by its fields, 'list.field'. With --price NAME
and --qty NAME (two of these level columns), --snapshot C (a boolean column: the row lists the whole book) or
--no-snapshot, the file is an order book that can be replayed. That needs a file that is one instrument's one feed,
prices that are prices (not offsets) and quantities that are not negative; without them the levels are plain columns.

The written file is read back and checked against the source before it lands at <out>; --no-verify leaves that out (the
line printed says verified=false), for a caller that runs `aura verify <out> --against <in>` before it relies on <out>.
A Parquet file is read once, front to back, and ported in bounded memory, with room beside <out> for the distinct
values of its long text columns while the command runs; the other formats are held in memory.";

const REVERT_HELP: &str = "\
Usage: aura revert <in.aura> <out> [options]
       aura revert <in.aura> --check [--threads N]

--to parquet|vortex (the format of a file ported from one of them; vortex needs the Python package),
--compression CODEC (of a Parquet file: zstd, gzip or brotli, each with an optional :LEVEL as in zstd:9, or snappy,
lz4, none; default zstd), --no-verify (write the file even when it does not match the recorded hash),
--threads N (work on about N CPUs, 1 to 64; default: every CPU the process may run on).

The restored file is checked against the hash recorded in the source.revert attachment. A file without one (it was not
ported from Parquet) is exported all the same, and the line printed says verified=false: there is nothing to check it
against.

--check restores the source without writing it, and checks it the same way. For a CSV, JSON, DBN or Arrow IPC source that
proves that the payload comes back byte for byte (SHA-256). For a Parquet source it proves that a table with the recorded
hash comes back: every value (floats bit for bit), null, list and row in its order, the Arrow schema, the metadata and
where its keys are. It does not prove the bytes of the Parquet file, which are not kept: its codec, encodings, pages,
row groups, statistics and the writer's name. 'aura verify <in.aura> --against <source>' compares with the source itself.";

const OHLCV_HELP: &str = "\
Usage: aura ohlcv <file> <interval> --price COL [options]

Synthesize OHLCV bars (ts, open, high, low, close, volume, count) directly from a trade file at any
arbitrary interval. Only the time, price and optional quantity columns are decoded; blocks outside
[--start, --end] or excluded by Format 1.2 key statistics are skipped.

<interval> is a duration string ('100ms', '1s', '5s', '1m', '7m', '4h', '1d', '1w') or a positive
integer in the time column's native unit.

Options:
  --price COL          Price column name (required)
  --qty COL            Quantity / volume column name (optional; omitted => volume is 0)
  --ts COL             Override time column name (default: the file's indexed time column)
  --start T            Inclusive start bound (integer ticks or ISO-8601 timestamp)
  --end T              Inclusive end bound (integer ticks or ISO-8601 timestamp)
  --where COL=V1|V2    Row equality / membership filter (may repeat)
  --ticks              Keep exact unscaled int64 ticks when stored columns support them
  --threads N          Worker threads (1 to 64; default: automatic)
  --no-verify          Skip per-block CRC-32 verification
  --out FILE.aura      Write synthesized bars as an .aura file instead of printing TSV";

const VERIFY_HELP: &str = "\
Usage: aura verify <file>
       aura verify <file> --against <source> [--require-same-file] [--threads N]

Check every CRC and decode every block. With --against, also restore the source in memory and compare it with the file
<source>, which is read once, front to back; nothing is written. 'error:' and exit status 1 when anything differs.

What 'verified=true' proves then:
- a CSV, JSON, DBN or Arrow IPC source: <file> gives back the payload of <source> byte for byte (of a .gz, .zst or .zip:
  what is inside, not the archive).
- a Parquet source: <file> gives back the same table. Every value of every column is compared with <source>, floats bit
  for bit, with the nulls, the lists and the order of the rows; so are the column names, the Arrow types, the field
  and schema metadata and where its keys are; and the table has the hash that the port recorded, so a later
  'aura revert' accepts it. It does not prove the bytes of the Parquet file, which are not kept: its codec,
  encodings, pages, row groups, statistics and the writer's name.
'same_file=true' says that <source> is, by its SHA-256, the very file that was ported. 'same_file=false', with a warning,
says that it is another file with the same content. With --require-same-file that is an error, exit status 1: for a
caller that deletes <source>, or that means this file and no other.

Both files are read by this program: an independent reader (for Parquet, aura.content_hash of the Python package, which
reads with pyarrow) gives the hash that this prints without a word of it.";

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

/// `aura <command> --help`: the options of write and suggest, port and revert, else the command's line of the usage
fn command_help(cmd: &str) -> String {
    if cmd == "write" || cmd == "suggest" {
        return WRITE_HELP.to_string();
    }
    if cmd == "port" {
        return PORT_HELP.to_string();
    }
    if cmd == "revert" {
        return REVERT_HELP.to_string();
    }
    if cmd == "verify" {
        return VERIFY_HELP.to_string();
    }
    if cmd == "ohlcv" {
        return OHLCV_HELP.to_string();
    }
    let at = format!("  {cmd} ");
    let lines: Vec<&str> = USAGE.lines().collect();
    match lines.iter().position(|l| l.starts_with(&at)) {
        Some(k) => {
            let mut out = format!("Usage: aura {}", lines[k].trim_start());
            for l in &lines[k + 1..] {
                if !l.starts_with("                 ") {
                    break;
                }
                out.push_str(&format!("\n{}", l.trim_start()));
            }
            out
        }
        None => USAGE.to_string(),
    }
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
        return print_out(&command_help(&cmd.to_string_lossy()));
    }
    match cmd.to_str() {
        Some("info") => info(&one_file(rest, "info")?),
        Some("verify") => verify_cmd(rest),
        Some("head") => {
            let (file, opts) = file_and_options(rest, "head", &["-n"])?;
            let n = match opts.first() {
                Some((_, v)) => parse_count(v, "-n", 0, usize::MAX)?,
                None => 10,
            };
            head(&file, n)
        }
        Some("ohlcv") => ohlcv_cmd(rest),
        Some("bench") => {
            let (file, opts) = file_and_options(rest, "bench", &["--threads"])?;
            let threads = match opts.first() {
                Some((_, v)) => parse_count(v, "--threads", 1, 64)?,
                None => 1,
            };
            bench(&file, threads)
        }
        Some("write") => write_cmd(rest, false),
        Some("suggest") => write_cmd(rest, true),
        Some("port") => port_cmd(rest),
        Some("repair") => {
            if rest.len() != 2 {
                return Err(usage_error("'repair' needs the damaged file and the file to write"));
            }
            let r = aura::repair(std::path::PathBuf::from(&rest[0]), std::path::PathBuf::from(&rest[1]))?;
            print_out(&format!(
                "{}: kept {} blocks ({} rows, {} level rows), dropped {} blocks ({} rows, {} level rows){}{}",
                if r.scanned != 0 { "directory lost, blocks found by reading" } else { "directory intact" },
                r.blocks_kept,
                r.rows_kept,
                r.level_rows_kept,
                r.blocks_dropped,
                r.rows_dropped,
                r.level_rows_dropped,
                if r.bytes_unread > 0 { format!(", {} bytes after the last block unread", r.bytes_unread) } else { String::new() },
                if r.attachments_dropped > 0 { format!(", {} attachments dropped", r.attachments_dropped) } else { String::new() },
            ))
        }
        Some("join") | Some("append") => {
            if rest.len() < 2 {
                return Err(usage_error(format!(
                    "'{}' needs a file and at least one file to add",
                    cmd.to_string_lossy()
                )));
            }
            let first = std::path::PathBuf::from(&rest[0]);
            let ins: Vec<std::path::PathBuf> =
                rest[1..].iter().map(std::path::PathBuf::from).collect();
            if cmd == "join" {
                aura::join(&first, &ins)?;
            } else {
                aura::append(&first, &ins)?;
            }
            Ok(())
        }
        Some("revert") => revert_cmd(rest),
        Some("plan") => match rest.first().and_then(|a| a.to_str()) {
            Some("export") => {
                let file = File::open(one_file(&rest[1..], "plan export")?)?;
                print_text(&file.plan()?)
            }
            _ => Err(usage_error("'plan' needs a subcommand: plan export <file>")),
        },
        Some("notes") => match rest.first().and_then(|a| a.to_str()) {
            Some("show") => notes_show(&one_file(&rest[1..], "notes show")?),
            Some("edit") => {
                let (file, opts) = file_and_options(&rest[1..], "notes edit", &["--description"])?;
                let Some((_, text)) = opts.first() else {
                    return Err(usage_error("'notes edit' needs --description TEXT"));
                };
                aura::edit_notes(&file, Some(text.as_str()))?;
                Ok(())
            }
            _ => Err(usage_error(
                "'notes' needs a subcommand: notes show <file>, notes edit <file> --description TEXT",
            )),
        },
        _ => Err(usage_error(format!(
            "unknown command '{}'",
            cmd.to_string_lossy()
        ))),
    }
}

/// `aura notes show <file>`: the notes area as it is, and whether its checksum holds
fn notes_show(path: &Path) -> CliResult {
    let (text, ok) = File::open(path)?.notes();
    print_text(&text)?;
    if !ok {
        return Err(cli_err(format!(
            "the notes area of '{}' is damaged (its checksum line does not match); the data is not affected: \
             'aura notes edit' writes it again",
            path.display()
        )));
    }
    Ok(())
}

/// A CSV cell as a boolean: true or false in any case, 1 or 0
fn csv_bool(c: &str) -> Option<bool> {
    if c.eq_ignore_ascii_case("true") || c == "1" {
        Some(true)
    } else if c.eq_ignore_ascii_case("false") || c == "0" {
        Some(false)
    } else {
        None
    }
}

/// One CSV record from `text` at `*at` (RFC 4180: commas, double quotes, doubled quotes inside quotes)
fn csv_record(text: &str, at: &mut usize) -> Option<Vec<(String, bool)>> {
    let b = text.as_bytes();
    if *at >= b.len() {
        return None;
    }
    let mut out = Vec::new();
    let (mut cell, mut quoted) = (Vec::new(), false);
    loop {
        if *at < b.len() && b[*at] == b'"' && cell.is_empty() && !quoted {
            quoted = true;
            *at += 1;
            while *at < b.len() {
                if b[*at] == b'"' {
                    *at += 1;
                    if *at < b.len() && b[*at] == b'"' {
                        cell.push(b'"');
                        *at += 1;
                        continue;
                    }
                    break;
                }
                cell.push(b[*at]);
                *at += 1;
            }
            continue;
        }
        let end = *at >= b.len();
        if end || b[*at] == b',' || b[*at] == b'\n' || b[*at] == b'\r' {
            out.push((String::from_utf8_lossy(&cell).into_owned(), quoted));
            cell.clear();
            quoted = false;
            if end {
                return Some(out);
            }
            let c = b[*at];
            *at += 1;
            if c == b',' {
                continue;
            }
            if c == b'\r' && *at < b.len() && b[*at] == b'\n' {
                *at += 1;
            }
            return Some(out);
        }
        cell.push(b[*at]);
        *at += 1;
    }
}

/// A CSV file as a table: the column types are found from the cells (see USAGE)
/// `names`: the columns of a file without a header line (`--names`; empty with `--no-header`: c0, c1, ...)
fn read_csv(path: &Path, names: Option<&[String]>) -> Result<aura::Batch, CliError> {
    let text = std::fs::read_to_string(path)
        .map_err(|e| cli_err(format!("cannot read '{}': {e}", path.display())))?;
    let mut at = 0;
    let header: Vec<(String, bool)> = match names {
        Some(names) => {
            let width = csv_record(&text, &mut 0).map_or(0, |r| r.len());
            if names.is_empty() {
                (0..width).map(|k| (format!("c{k}"), false)).collect()
            } else {
                if width != 0 && width != names.len() {
                    return Err(cli_err(format!(
                        "'{}' line 1: {width} fields, --names gives {}",
                        path.display(),
                        names.len()
                    )));
                }
                names.iter().map(|n| (n.clone(), false)).collect()
            }
        }
        None => match csv_record(&text, &mut at) {
            Some(h) => h,
            None => {
                return Err(cli_err(format!(
                "'{}' is empty: a CSV file starts with a line of column names (or give --names)",
                path.display()
            )))
            }
        },
    };
    let n = header.len();
    let mut cells: Vec<Vec<(String, bool)>> = vec![Vec::new(); n];
    let mut row = usize::from(names.is_none());
    while let Some(rec) = csv_record(&text, &mut at) {
        row += 1;
        if rec.len() == 1 && rec[0].0.is_empty() && !rec[0].1 {
            continue; // an empty line
        }
        if rec.len() != n {
            return Err(cli_err(format!(
                "'{}' line {row}: {} fields, the header has {n}",
                path.display(),
                rec.len()
            )));
        }
        for (c, v) in cells.iter_mut().zip(rec) {
            c.push(v);
        }
    }
    let mut cols = Vec::new();
    let mut nulls = Vec::new();
    for ((name, _), col) in header.into_iter().zip(cells) {
        let empty = |c: &(String, bool)| c.0.is_empty() && !c.1;
        let filled = || col.iter().filter(|c| !empty(c));
        let null: Vec<u8> = col.iter().map(|c| empty(c) as u8).collect();
        let any = filled().next().is_some();
        let data = if any && filled().all(|c| !c.1 && c.0.parse::<i64>().is_ok()) {
            aura::Column::Int64(col.iter().map(|c| c.0.parse().unwrap_or(0)).collect())
        } else if any && filled().all(|c| !c.1 && c.0.parse::<f64>().is_ok()) {
            aura::Column::raw_f64(col.iter().map(|c| c.0.parse().unwrap_or(0.0)).collect())
        } else if any
            && filled().all(|c| !c.1 && csv_bool(&c.0).is_some())
            && filled().any(|c| c.0 != "0" && c.0 != "1")
        {
            aura::Column::Bool(col.iter().map(|c| csv_bool(&c.0) == Some(true)).collect())
        } else {
            cols.push((
                name,
                aura::Column::strings(col.iter().map(|c| c.0.as_str())),
            ));
            continue; // text: an empty cell is the empty string
        };
        if null.iter().any(|&x| x != 0) {
            nulls.push((name.clone(), null));
        }
        cols.push((name, data));
    }
    let mut b = aura::Batch::new(cols)?;
    for (name, null) in nulls {
        b = b.with_nulls(&name, null)?;
    }
    Ok(b)
}

/// The table of an input file: an .aura file (by its first bytes) or CSV
fn read_table(path: &Path, names: Option<&[String]>) -> Result<aura::Batch, CliError> {
    let mut magic = [0u8; 4];
    let is_aura = std::fs::File::open(path)
        .and_then(|mut f| io::Read::read_exact(&mut f, &mut magic))
        .map(|_| &magic == b"AURA")
        .map_err(|e| cli_err(format!("cannot open '{}': {e}", path.display())));
    if !matches!(is_aura, Ok(true)) && path.extension().is_some_and(|e| e == "aura") {
        File::open(path)?; // not an Aura file after all: the library's message says why
    }
    if is_aura? {
        let file = File::open(path)?;
        if file.schema().num_groups() > 0 {
            return Err(cli_err(format!(
                "'{}' holds messages and levels; 'write' takes a plain table",
                path.display()
            )));
        }
        // floats as raw doubles: how they are stored is decided again by this write (or by its plan)
        let batch = file.query().floats(true).finish()?;
        let mut cols = Vec::new();
        let mut nulls = Vec::new();
        for c in batch.columns() {
            if let Some(n) = c.nulls() {
                nulls.push((c.name().to_string(), n.to_vec()));
            }
            cols.push((
                c.name().to_string(),
                match c.data() {
                    aura::Column::Float64 { values, .. } => aura::Column::raw_f64(values.clone()),
                    other => other.clone(),
                },
            ));
        }
        let mut b = aura::Batch::new(cols)?;
        for (name, n) in nulls {
            b = b.with_nulls(&name, n)?;
        }
        return Ok(b);
    }
    read_csv(path, names)
}

/// `--plan FILE`: the plan of an .aura file, or a plan text
fn plan_of(path: &Path) -> Result<String, CliError> {
    let bytes = std::fs::read(path)
        .map_err(|e| cli_err(format!("cannot read the plan '{}': {e}", path.display())))?;
    if bytes.starts_with(b"AURA") {
        return Ok(File::open(path)?.plan()?);
    }
    String::from_utf8(bytes).map_err(|_| {
        cli_err(format!(
            "the plan '{}' is neither an .aura file nor text",
            path.display()
        ))
    })
}

/// `--relation 'COL=PRED(REF,REF)'`
fn relation(opts: aura::WriteOptions, v: &str) -> Result<aura::WriteOptions, CliError> {
    let bad = || {
        usage_error(format!(
            "--relation '{v}': expected COL=PRED or COL=PRED(REF) or COL=PRED(REF,REF)"
        ))
    };
    let (col, how) = v.split_once('=').ok_or_else(bad)?;
    let (pred, refs) = match how.split_once('(') {
        Some((p, r)) => (p, r.strip_suffix(')').ok_or_else(bad)?),
        None => (how, ""),
    };
    let refs: Vec<&str> = refs.split(',').filter(|r| !r.is_empty()).collect();
    if col.is_empty() || pred.is_empty() {
        return Err(bad());
    }
    Ok(opts.predict(col, pred, &refs))
}

/// `aura write <in> <out> [options]`: the table of `in` written through the library's writer; `aura suggest <in>
/// [options]` (`suggest`): what that write would choose, nothing written
fn write_cmd(rest: &[OsString], suggest: bool) -> CliResult {
    let cmd = if suggest { "suggest" } else { "write" };
    let mut files: Vec<PathBuf> = Vec::new();
    let mut opts = aura::WriteOptions::new();
    let mut book: Option<aura::Book> = None;
    let mut report = suggest;
    let mut names: Option<Vec<String>> = None;
    let (mut ts, mut no_ts) = (false, false);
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
            "--no-ts" => no_ts = true,
            "--no-discover" => opts = opts.no_discover(),
            "--discover" => opts = opts.discover(),
            "--report" => report = true,
            "--no-header" => {
                names.get_or_insert_with(Vec::new);
            }
            "--ts" | "--side" | "--price" | "--qty" | "--snapshot" | "--message"
            | "--block-size" | "--plan" | "--relation" | "--plain" | "--scale" | "--key"
            | "--description" | "--profile" | "--names" => {
                let v = value(i)?;
                i += 1;
                match a.as_str() {
                    "--ts" => {
                        ts = true;
                        opts = opts.time_column(&v);
                    }
                    "--side" => book = Some(b().side(&v)),
                    "--price" => book = Some(b().price(&v)),
                    "--qty" => book = Some(b().qty(&v)),
                    "--snapshot" => book = Some(b().snapshot(&v)),
                    "--message" => book = Some(b().message_column(&v)),
                    "--plan" => opts = opts.plan(&plan_of(Path::new(&rest[i]))?),
                    "--relation" => opts = relation(opts, &v)?,
                    "--plain" => opts = opts.plain(&v),
                    "--key" => opts = opts.key(&v),
                    "--description" => opts = opts.description(&v),
                    "--names" => names = Some(v.split(',').map(str::to_string).collect()),
                    "--scale" => {
                        let (col, d) = v
                            .split_once('=')
                            .ok_or_else(|| usage_error("--scale needs COL=N"))?;
                        opts = opts.scale(col, parse_count(d, "--scale", 0, 18)? as u8);
                    }
                    "--profile" => {
                        opts = opts.profile(match v.as_str() {
                            "fast" => aura::Profile::Fast,
                            "default" => aura::Profile::Default,
                            "small" => aura::Profile::Small,
                            _ => return Err(usage_error("--profile is fast, default or small")),
                        })
                    }
                    _ => {
                        opts = opts.block_size(parse_count(&v, "--block-size", 16, 1 << 24)? as u32)
                    }
                }
            }
            s if s.starts_with('-') && s.len() > 1 => {
                return Err(usage_error(format!("unknown option '{s}' for '{cmd}'")))
            }
            _ => files.push(PathBuf::from(&rest[i])),
        }
        i += 1;
    }
    if files.len() != if suggest { 1 } else { 2 } {
        return Err(usage_error(if suggest {
            "'suggest' needs an input file"
        } else {
            "'write' needs an input file and an output file"
        }));
    }
    opts = no_ts_option(opts, ts, no_ts)?;
    let batch = read_table(&files[0], names.as_deref())?;
    if let Some(b) = book {
        opts = opts.book(b);
    }
    if suggest {
        return print_text(&aura::suggest(&batch, &opts)?.text);
    }
    if report {
        let rep = aura::write_report(&files[1], &batch, &opts)?;
        print_text(&rep.text)?;
        return print_out(&format!(
            "# planner work: {} candidates screened, {} estimated, {} lanes priced",
            rep.work[0], rep.work[1], rep.work[2]
        ));
    }
    aura::write_with(&files[1], &batch, &opts)?;
    Ok(())
}

/// Text that ends with its own line break
fn print_text(text: &str) -> CliResult {
    let mut out = io::stdout().lock();
    out.write_all(text.as_bytes())?;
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
    let (_, notes_ok) = file.notes();
    if !notes_ok {
        line("Notes:        damaged (the checksum line of the notes area does not match; the data is not affected; 'aura notes edit' writes it again)".to_string());
    } else if let Some(d) = file.description() {
        line(format!("Description:  {d}"));
    }
    if let Some(b) = file.book_note() {
        line(format!("Book note:    {b}"));
    }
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
    let atts = file.attachments();
    if !atts.is_empty() {
        let summary: Vec<String> = atts
            .iter()
            .map(|a| {
                let codec = match a.codec {
                    0 => "raw".to_string(),
                    1 => "rans".to_string(),
                    c => format!("codec({c})"),
                };
                format!("{} ({codec}, {} -> {} B)", a.name, a.raw_len, a.stored_len)
            })
            .collect();
        line(format!("Attachments:  {}", summary.join(", ")));
    }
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

/// `aura verify <file> [--against <source> [--require-same-file] [--threads N]]`
fn verify_cmd(args: &[OsString]) -> CliResult {
    let (mut files, mut source, mut threads) = (Vec::new(), None, None);
    let mut same_file = false;
    let mut i = 0;
    while i < args.len() {
        if args[i] == "--against" {
            i += 1;
            let v = args.get(i);
            source = Some(v.ok_or_else(|| usage_error("--against needs the source file"))?);
        } else if args[i] == "--require-same-file" {
            same_file = true;
        } else if args[i] == "--threads" {
            i += 1;
            threads = Some(thread_option(args.get(i))?);
        } else {
            files.push(args[i].clone());
        }
        i += 1;
    }
    let path = one_file(&files, "verify")?;
    match source {
        Some(source) => verify_against(&path, Path::new(source), same_file, threads.unwrap_or(0)),
        None if threads.is_some() || same_file => Err(usage_error(
            "--threads and --require-same-file go with --against",
        )),
        None => verify(&path),
    }
}

/// Check the CRCs of the attachments and decode those that the core can, and say how many there are.
fn verify_attachments(f: &File, path: &Path) -> Result<String, CliError> {
    let atts = f.attachments();
    for a in &atts {
        f.attachment_stored(&a.name, true).map_err(|e| {
            cli_err(format!(
                "'{}' failed verification on attachment '{}': {e}",
                path.display(),
                a.name
            ))
        })?;
        if a.codec <= 1 {
            f.read_attachment(&a.name).map_err(|e| {
                cli_err(format!(
                    "'{}' failed decoding attachment '{}': {e}",
                    path.display(),
                    a.name
                ))
            })?;
        }
    }
    Ok(if atts.is_empty() {
        String::new()
    } else {
        format!(", {} attachment(s)", atts.len())
    })
}

fn verify(path: &Path) -> CliResult {
    let t0 = Instant::now();
    let f = File::open(path)?;
    let b = f
        .query()
        .verify_crc(true)
        .finish()
        .map_err(|e| cli_err(format!("'{}' failed verification: {e}", path.display())))?;
    let att_note = verify_attachments(&f, path)?;
    print_out(&format!(
        "OK: {} parent rows, {} child rows, {} blocks{att_note} verified in {:.2} ms",
        b.parent_rows(),
        b.child_rows(),
        f.num_blocks(),
        t0.elapsed().as_secs_f64() * 1e3
    ))
}

/// What a check that passed has proved, for the lines of `revert --check` and `verify --against`.
fn proved(rep: &aura::CheckReport) -> &'static str {
    if rep.byte_exact {
        "proved: the source's payload comes back byte for byte"
    } else {
        "proved: the same table comes back (values, nulls, row order, Arrow schema, metadata); the Parquet file's own \
         bytes are not kept"
    }
}

fn verify_against(path: &Path, source: &Path, same_file: bool, threads: usize) -> CliResult {
    verify_attachments(&File::open(path)?, path)?;
    let rep = aura::check_file(path, Some(source), threads).map_err(|e| {
        cli_err(format!(
            "'{}' does not restore '{}': {e}",
            path.display(),
            source.display()
        ))
    })?;
    if rep.same_file != Some(true) {
        let other = format!(
            "'{}' is not the file that was ported: it has another SHA-256 than the one recorded in '{}'",
            source.display(),
            path.display()
        );
        if same_file {
            return Err(cli_err(format!("{other} (--require-same-file)")));
        }
        eprintln!("warning: {other}; it is another file with the same content");
    }
    print_out(&format!(
        "checked {} against {} (kind={}, rows={}, sha256={}, same_file={}, verified=true)\n{}",
        path.display(),
        source.display(),
        rep.source_kind.label(),
        rep.rows,
        aura::hex_sha256(&rep.sha256),
        rep.same_file == Some(true),
        proved(&rep)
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
    // as text: 10^scale may be beyond 128 bits
    let digits = format!("{:0>1$}", ticks.unsigned_abs(), usize::from(scale) + 1);
    let (whole, places) = digits.split_at(digits.len() - usize::from(scale));
    let sign = if ticks < 0 { "-" } else { "" };
    format!("{sign}{whole}.{places}")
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

fn thread_option(v: Option<&OsString>) -> Result<usize, CliError> {
    let v = v.ok_or_else(|| usage_error("--threads needs a number"))?;
    parse_count(&v.to_string_lossy(), "--threads", 1, 64)
}

/// `--no-ts`: a file without a time column, which `--ts` cannot name as well
fn no_ts_option(
    opts: aura::WriteOptions,
    ts: bool,
    no_ts: bool,
) -> Result<aura::WriteOptions, CliError> {
    match (ts, no_ts) {
        (true, true) => Err(usage_error("give --ts or --no-ts, not both")),
        (_, true) => Ok(opts.no_time_column()),
        _ => Ok(opts),
    }
}

/// `--level NAME=BIDS,ASKS`
fn level_option(v: &str) -> Result<aura::LevelColumn, CliError> {
    let parts = v.split_once('=');
    let parts = parts.and_then(|(name, lists)| Some((name, lists.split_once(',')?)));
    match parts {
        Some((name, (bids, asks))) if ![name, bids, asks].contains(&"") => Ok(aura::LevelColumn {
            name: name.to_string(),
            bids: bids.to_string(),
            asks: asks.to_string(),
        }),
        _ => Err(usage_error(format!(
            "--level takes NAME=BIDS,ASKS, got '{v}'"
        ))),
    }
}

fn port_cmd(args: &[OsString]) -> CliResult {
    let mut pos: Vec<PathBuf> = Vec::new();
    let (mut ts, mut no_ts) = (false, false);
    let mut opts = aura::PortOptions::default();
    let mut book: Option<aura::Book> = None;
    let (mut snapshot, mut no_snapshot) = (false, false);
    let mut i = 0usize;
    while i < args.len() {
        let a = args[i].to_string_lossy();
        match a.as_ref() {
            "--entry" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--entry needs an archive entry name"))?;
                opts.entry = Some(v.to_string_lossy().into_owned());
            }
            "--profile" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--profile needs fast|default|small"))?;
                let p = match v.to_string_lossy().as_ref() {
                    "fast" => aura::Profile::Fast,
                    "default" => aura::Profile::Default,
                    "small" => aura::Profile::Small,
                    other => return Err(usage_error(format!("unknown profile '{other}'"))),
                };
                opts.write = opts.write.profile(p);
            }
            "--block-size" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--block-size needs a row count"))?;
                let n = parse_count(&v.to_string_lossy(), "--block-size", 16, 1 << 24)? as u32;
                opts.write = opts.write.block_size(n);
            }
            "--description" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--description needs text"))?;
                opts.write = opts.write.description(&v.to_string_lossy());
            }
            "--ts" | "--key" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error(format!("{a} needs a column name")))?
                    .to_string_lossy();
                if a == "--ts" {
                    ts = true;
                    opts.write = opts.write.time_column(&v);
                } else {
                    opts.write = opts.write.key(&v);
                }
            }
            "--no-ts" => no_ts = true,
            "--level" | "--price" | "--qty" | "--snapshot" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error(format!("{a} needs a value")))?
                    .to_string_lossy();
                let of_book = book.take();
                book = match a.as_ref() {
                    "--level" => {
                        opts.levels.push(level_option(&v)?);
                        of_book
                    }
                    "--price" => Some(of_book.unwrap_or_default().price(&v)),
                    "--qty" => Some(of_book.unwrap_or_default().qty(&v)),
                    _ => {
                        snapshot = true;
                        Some(of_book.unwrap_or_default().snapshot(&v))
                    }
                };
            }
            "--no-snapshot" => {
                no_snapshot = true;
                book = Some(book.take().unwrap_or_default().no_snapshot());
            }
            "--threads" => {
                i += 1;
                opts.threads = thread_option(args.get(i))?;
            }
            "--no-verify" => opts.no_verify = true,
            s if s.starts_with('-') => {
                return Err(usage_error(format!("unknown option '{s}' for 'port'")));
            }
            _ => pos.push(PathBuf::from(&args[i])),
        }
        i += 1;
    }
    if pos.len() != 2 {
        return Err(usage_error(
            "usage: aura port <input> <output.aura> [options]",
        ));
    }
    opts.write = no_ts_option(opts.write, ts, no_ts)?;
    if snapshot && no_snapshot {
        return Err(usage_error("state --snapshot or --no-snapshot, not both"));
    }
    if let Some(book) = book {
        if opts.levels.is_empty() {
            return Err(usage_error(
                "--price, --qty and --snapshot need the level columns of the book: --level NAME=BIDS,ASKS",
            ));
        }
        opts.write = opts.write.book(book);
    }
    let rep = aura::port_file(&pos[0], &pos[1], &opts)?;
    let mut msg = format!(
        "ported {} -> {} (kind={}, sha256={}, aura={} B, exceptions={}, verified={})",
        pos[0].display(),
        pos[1].display(),
        rep.source_kind.label(),
        aura::hex_sha256(&rep.payload_sha256),
        rep.aura_bytes,
        rep.exceptions,
        rep.verified
    );
    if let Some(osha) = rep.outer_sha256 {
        msg.push_str(&format!(
            ", outer={} sha256={}",
            rep.outer_kind.label().unwrap_or("archive"),
            aura::hex_sha256(&osha)
        ));
    }
    print_out(&msg)
}

fn revert_cmd(args: &[OsString]) -> CliResult {
    let mut pos: Vec<PathBuf> = Vec::new();
    let mut opts = aura::RevertOptions::default();
    let mut check = false;
    let mut i = 0usize;
    while i < args.len() {
        let a = args[i].to_string_lossy();
        match a.as_ref() {
            "--to" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--to needs a target format (parquet|vortex)"))?;
                opts.target_format = Some(v.to_string_lossy().into_owned());
            }
            "--no-verify" => {
                opts.verify = false;
            }
            "--check" => check = true,
            "--compression" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--compression needs a codec"))?;
                opts.compression = Some(v.to_string_lossy().into_owned());
            }
            "--threads" => {
                i += 1;
                opts.threads = thread_option(args.get(i))?;
            }
            s if s.starts_with('-') => {
                return Err(usage_error(format!("unknown option '{s}' for 'revert'")));
            }
            _ => pos.push(PathBuf::from(&args[i])),
        }
        i += 1;
    }
    if check {
        if pos.len() != 1 || !opts.verify {
            return Err(usage_error(
                "usage: aura revert <input.aura> --check (it writes no file, and always checks)",
            ));
        }
        let rep = aura::check_file(&pos[0], None, opts.threads)?;
        return print_out(&format!(
            "checked {} (kind={}, rows={}, sha256={}, verified=true)\n{}",
            pos[0].display(),
            rep.source_kind.label(),
            rep.rows,
            aura::hex_sha256(&rep.sha256),
            proved(&rep)
        ));
    }
    if pos.len() != 2 {
        return Err(usage_error(
            "usage: aura revert <input.aura> <output> [options]",
        ));
    }
    let rep = aura::revert_file(&pos[0], &pos[1], &opts)?;
    let mut msg = format!(
        "reverted {} -> {} (kind={}, bytes={}, sha256={}, verified={})",
        pos[0].display(),
        pos[1].display(),
        rep.source_kind.label(),
        rep.bytes_written,
        aura::hex_sha256(&rep.sha256),
        rep.verified
    );
    if let Some(osha) = rep.outer_sha256 {
        msg.push_str(&format!(", outer_sha256={}", aura::hex_sha256(&osha)));
    }
    print_out(&msg)
}

fn parse_time_bound_arg(s: &str) -> aura::TimeBound {
    if let Ok(v) = s.parse::<i64>() {
        aura::TimeBound::Int(v)
    } else if let Ok(v) = s.parse::<u64>() {
        aura::TimeBound::UInt(v)
    } else {
        aura::TimeBound::Text(s.to_string())
    }
}

fn ohlcv_cmd(args: &[OsString]) -> CliResult {
    let mut pos: Vec<OsString> = Vec::new();
    let mut price: Option<String> = None;
    let mut qty: Option<String> = None;
    let mut ts_col: Option<String> = None;
    let mut start: Option<aura::TimeBound> = None;
    let mut end: Option<aura::TimeBound> = None;
    let mut filters: Vec<(String, Vec<aura::FilterValue>)> = Vec::new();
    let mut ticks = false;
    let mut threads: usize = 0;
    let mut verify_crc = true;
    let mut out_path: Option<PathBuf> = None;

    let mut i = 0usize;
    while i < args.len() {
        let a = args[i].to_string_lossy();
        match a.as_ref() {
            "--price" => {
                i += 1;
                price = Some(
                    args.get(i)
                        .ok_or_else(|| usage_error("--price needs a column name"))?
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            "--qty" => {
                i += 1;
                qty = Some(
                    args.get(i)
                        .ok_or_else(|| usage_error("--qty needs a column name"))?
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            "--ts" => {
                i += 1;
                ts_col = Some(
                    args.get(i)
                        .ok_or_else(|| usage_error("--ts needs a column name"))?
                        .to_string_lossy()
                        .into_owned(),
                );
            }
            "--start" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--start needs a time bound"))?
                    .to_string_lossy();
                start = Some(parse_time_bound_arg(&v));
            }
            "--end" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--end needs a time bound"))?
                    .to_string_lossy();
                end = Some(parse_time_bound_arg(&v));
            }
            "--where" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--where needs COL=VAL"))?
                    .to_string_lossy();
                let (col, rhs) = v
                    .split_once('=')
                    .ok_or_else(|| usage_error(format!("--where takes COL=VAL, got '{v}'")))?;
                if col.is_empty() {
                    return Err(usage_error(format!("--where missing column name in '{v}'")));
                }
                let vals: Vec<aura::FilterValue> = rhs
                    .split('|')
                    .map(|part| {
                        if let Ok(iv) = part.parse::<i64>() {
                            aura::FilterValue::Int(iv)
                        } else if let Ok(fv) = part.parse::<f64>() {
                            aura::FilterValue::Float(fv)
                        } else {
                            aura::FilterValue::Text(part.to_string())
                        }
                    })
                    .collect();
                filters.push((col.to_string(), vals));
            }
            "--ticks" => ticks = true,
            "--no-verify" => verify_crc = false,
            "--threads" => {
                i += 1;
                threads = thread_option(args.get(i))?;
            }
            "--out" => {
                i += 1;
                let v = args
                    .get(i)
                    .ok_or_else(|| usage_error("--out needs an output path"))?;
                out_path = Some(PathBuf::from(v));
            }
            s if s.starts_with('-') => {
                return Err(usage_error(format!("unknown option '{s}' for 'ohlcv'")));
            }
            _ => pos.push(args[i].clone()),
        }
        i += 1;
    }

    if pos.len() != 2 {
        return Err(usage_error(
            "usage: aura ohlcv <file> <interval> --price COL [options]",
        ));
    }
    let price = price.ok_or_else(|| usage_error("--price COL is required for 'ohlcv'"))?;
    let path = PathBuf::from(&pos[0]);
    let iv_str = pos[1].to_string_lossy();
    let iv = if let Ok(v) = iv_str.parse::<i64>() {
        aura::OhlcvInterval::Ticks(v)
    } else {
        aura::OhlcvInterval::Text(iv_str.into_owned())
    };

    let mut b = aura::ohlcv(&path, iv)
        .price(price)
        .ticks(ticks)
        .threads(threads)
        .verify_crc(verify_crc);
    if let Some(q) = qty {
        b = b.qty(q);
    }
    if let Some(t) = ts_col {
        b = b.ts(t);
    }
    match (start, end) {
        (Some(s), Some(e)) => b = b.range(s..=e),
        (Some(s), None) => b = b.range(s..),
        (None, Some(e)) => b = b.range(..=e),
        (None, None) => {}
    }
    for (col, vals) in filters {
        b = b.filter_in(col, vals);
    }

    let bars = b.finish()?;
    if let Some(out) = out_path {
        let to_col = |vals: aura::OhlcvValues, scale: u8| -> aura::Column {
            match vals {
                aura::OhlcvValues::Float(v) => aura::Column::raw_f64(v),
                aura::OhlcvValues::Ticks(v) => {
                    if scale == 0 {
                        aura::Column::Int64(v)
                    } else {
                        aura::Column::Fixed64 { values: v, scale }
                    }
                }
            }
        };
        let batch = aura::Batch::new(vec![
            ("ts", aura::Column::Int64(bars.ts)),
            ("open", to_col(bars.open, bars.price_scale)),
            ("high", to_col(bars.high, bars.price_scale)),
            ("low", to_col(bars.low, bars.price_scale)),
            ("close", to_col(bars.close, bars.price_scale)),
            ("volume", to_col(bars.volume, bars.qty_scale)),
            ("count", aura::Column::Int64(bars.count)),
        ])?;
        aura::write_with(&out, &batch, &aura::WriteOptions::new().time_column("ts"))?;
        return print_out(&format!(
            "wrote {} ({} bars from {} trades, interval={})",
            out.display(),
            bars.bars,
            bars.rows_scanned,
            bars.interval
        ));
    }

    let stdout = io::stdout();
    let mut w = BufWriter::new(stdout.lock());
    writeln!(w, "ts\topen\thigh\tlow\tclose\tvolume\tcount")?;
    if bars.is_ticks {
        let o = bars.open.as_ticks().unwrap();
        let h = bars.high.as_ticks().unwrap();
        let l = bars.low.as_ticks().unwrap();
        let c = bars.close.as_ticks().unwrap();
        let v = bars.volume.as_ticks().unwrap();
        for k in 0..bars.bars {
            writeln!(
                w,
                "{}\t{}\t{}\t{}\t{}\t{}\t{}",
                bars.ts[k], o[k], h[k], l[k], c[k], v[k], bars.count[k]
            )?;
        }
    } else {
        let o = bars.open.as_f64().unwrap();
        let h = bars.high.as_f64().unwrap();
        let l = bars.low.as_f64().unwrap();
        let c = bars.close.as_f64().unwrap();
        let v = bars.volume.as_f64().unwrap();
        for k in 0..bars.bars {
            writeln!(
                w,
                "{}\t{}\t{}\t{}\t{}\t{}\t{}",
                bars.ts[k], o[k], h[k], l[k], c[k], v[k], bars.count[k]
            )?;
        }
    }
    w.flush()?;
    Ok(())
}
