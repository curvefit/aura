//! Record iteration speed of a DBN file already in RAM, with the `dbn` crate.
//!
//!     dbn-iter FILE --kind trades|mbp1|mbo [--zstd] [--mode decoder|raw] [--rounds 9] [--core N]
//!
//! The file is read into memory first (not timed). Each round then walks every record and folds two
//! fields into a checksum (trades and order-by-order records: price and size; MBP-1: best bid and ask
//! price), so the loop cannot be optimised away. `--mode decoder` is the crate's own record decoder
//! (`dbn::decode::dbn::Decoder::decode_record`, what a Rust user writes; zstd files are decompressed
//! inside the loop); `--mode raw` walks the bytes of an uncompressed file by record length with no
//! decoder at all, the ceiling of any DBN reader. One JSON object on stdout; per round the wall seconds
//! and the user-space cycles and instructions of the thread (perf_event_open).

use dbn::decode::dbn::Decoder as DbnDecoder;
use dbn::decode::DecodeRecord;
use dbn::{MboMsg, Mbp1Msg, TradeMsg};
use serde_json::json;
use std::io::Cursor;
use std::time::Instant;

struct Counters {
    fds: [i32; 2],
}

impl Counters {
    fn open() -> Option<Counters> {
        let mk = |config: u64| -> i32 {
            let mut attr = [0u8; 128];
            attr[0..4].copy_from_slice(&0u32.to_ne_bytes()); // PERF_TYPE_HARDWARE
            attr[4..8].copy_from_slice(&128u32.to_ne_bytes());
            attr[8..16].copy_from_slice(&config.to_ne_bytes());
            // bit 0 disabled, bit 5 exclude_kernel, bit 6 exclude_hv
            attr[40..48].copy_from_slice(&((1u64) | (1 << 5) | (1 << 6)).to_ne_bytes());
            unsafe { libc::syscall(libc::SYS_perf_event_open, attr.as_ptr(), 0, -1, -1, 0) as i32 }
        };
        let fds = [mk(0), mk(1)]; // cycles, instructions
        if fds.iter().any(|&f| f < 0) {
            return None;
        }
        Some(Counters { fds })
    }
    fn start(&self) {
        for &f in &self.fds {
            unsafe {
                libc::ioctl(f, 0x2403); // PERF_EVENT_IOC_RESET
                libc::ioctl(f, 0x2400); // PERF_EVENT_IOC_ENABLE
            }
        }
    }
    fn stop(&self) -> (u64, u64) {
        let mut v = [0u64; 2];
        for (i, &f) in self.fds.iter().enumerate() {
            unsafe {
                libc::ioctl(f, 0x2401); // PERF_EVENT_IOC_DISABLE
                libc::read(f, &mut v[i] as *mut u64 as *mut libc::c_void, 8);
            }
        }
        (v[0], v[1])
    }
}

fn arg(args: &[String], name: &str) -> Option<String> {
    args.iter()
        .position(|a| a == name)
        .and_then(|i| args.get(i + 1).cloned())
}

/// One pass with the crate's decoder; returns (records, checksum).
fn pass_decoder(buf: &[u8], kind: &str, zstd: bool) -> (u64, u64) {
    let (mut n, mut sum) = (0u64, 0u64);
    macro_rules! run {
        ($ty:ty, $f:expr) => {{
            if zstd {
                let mut d = DbnDecoder::with_zstd_buffer(Cursor::new(buf)).unwrap();
                while let Some(r) = d.decode_record::<$ty>().unwrap() {
                    n += 1;
                    sum = sum.wrapping_add($f(r));
                }
            } else {
                let mut d = DbnDecoder::new(Cursor::new(buf)).unwrap();
                while let Some(r) = d.decode_record::<$ty>().unwrap() {
                    n += 1;
                    sum = sum.wrapping_add($f(r));
                }
            }
        }};
    }
    match kind {
        "trades" => run!(TradeMsg, |r: &TradeMsg| (r.price as u64)
            .wrapping_add(r.size as u64)),
        "mbp1" => run!(Mbp1Msg, |r: &Mbp1Msg| (r.levels[0].bid_px as u64)
            .wrapping_add(r.levels[0].ask_px as u64)),
        "mbo" => run!(MboMsg, |r: &MboMsg| (r.price as u64)
            .wrapping_add(r.size as u64)),
        _ => panic!("unknown kind {kind}"),
    }
    (n, sum)
}

/// One pass over the raw record bytes of an uncompressed file (record length from the first header).
fn pass_raw(recs: &[u8], kind: &str) -> (u64, u64) {
    let len = recs[0] as usize * 4;
    let (po, so, bo): (usize, usize, usize) = match kind {
        // price i64 @16, size u32 @24 (trades, mbo @24 / @32); mbp1: bid_px @48, ask_px @56
        "trades" => (16, 24, 0),
        "mbo" => (24, 32, 0),
        "mbp1" => (48, 56, 0),
        _ => panic!("unknown kind {kind}"),
    };
    let (mut n, mut sum) = (0u64, 0u64);
    let mut off = 0usize;
    while off + len <= recs.len() {
        let r = &recs[off..];
        let a = i64::from_le_bytes(r[po..po + 8].try_into().unwrap()) as u64;
        let b = if kind == "mbp1" {
            i64::from_le_bytes(r[so..so + 8].try_into().unwrap()) as u64
        } else {
            u32::from_le_bytes(r[so..so + 4].try_into().unwrap()) as u64
        };
        sum = sum.wrapping_add(a).wrapping_add(b).wrapping_add(bo as u64);
        n += 1;
        off += len;
    }
    (n, sum)
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let path = &args[1];
    let kind = arg(&args, "--kind").expect("--kind");
    let zstd = args.iter().any(|a| a == "--zstd");
    let mode = arg(&args, "--mode").unwrap_or_else(|| "decoder".into());
    let rounds: usize = arg(&args, "--rounds")
        .map(|s| s.parse().unwrap())
        .unwrap_or(9);
    if let Some(core) = arg(&args, "--core") {
        unsafe {
            let mut set: libc::cpu_set_t = std::mem::zeroed();
            libc::CPU_SET(core.parse().unwrap(), &mut set);
            assert_eq!(
                libc::sched_setaffinity(0, std::mem::size_of_val(&set), &set),
                0
            );
        }
    }
    let buf = std::fs::read(path).unwrap(); // into RAM, not timed
    let recs_off = if mode == "raw" {
        assert!(!zstd, "raw mode needs an uncompressed file");
        8 + u32::from_le_bytes(buf[4..8].try_into().unwrap()) as usize
    } else {
        0
    };
    let counters = Counters::open();
    let mut res = Vec::new();
    for round in 0..rounds + 1 {
        // round 0 is the warm-up
        if let Some(c) = &counters {
            c.start();
        }
        let t0 = Instant::now();
        let (n, sum) = if mode == "raw" {
            pass_raw(&buf[recs_off..], &kind)
        } else {
            pass_decoder(&buf, &kind, zstd)
        };
        let secs = t0.elapsed().as_secs_f64();
        let (cyc, ins) = counters.as_ref().map(|c| c.stop()).unwrap_or((0, 0));
        if round > 0 {
            res.push(json!({"records": n, "checksum": sum, "seconds": secs, "cycles": cyc, "instructions": ins}));
        }
    }
    println!(
        "{}",
        json!({"file": path, "kind": kind, "zstd": zstd, "mode": mode, "file_bytes": buf.len(), "rounds": res})
    );
}
