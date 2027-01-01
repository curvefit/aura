//! One-shot `aura port` and byte-exact `aura revert` with SHA-256 verification.
//!
//! See `docs/port-revert.md` for the binary `source.revert` attachment specification,
//! metadata keys, and Tier 1 / Tier 2 / Tier 3 verification guarantees.

mod arrow_ipc;
#[cfg(feature = "parquet")]
mod content_hash;
mod csv;
mod dbn;
mod json;
#[cfg(feature = "parquet")]
mod lists;
#[cfg(feature = "parquet")]
mod one_pass;
#[cfg(feature = "parquet")]
mod parquet_io;

use std::borrow::Cow;
use std::fs;
#[cfg(feature = "compression")]
use std::io::Read;
use std::path::Path;
use std::sync::atomic::{AtomicU64, Ordering};

use crate::error::{Error, Result};
use crate::read::File;
use crate::writer::{AttachmentCodec, WriteOptions, Writer};

/// Attachment name used by `aura port` and `aura revert`.
pub const REVERT_ATTACHMENT_NAME: &str = "source.revert";

const SRVT_MAGIC: &[u8; 4] = b"SRVT";
const SRVT_VERSION: u8 = 1;
const FLAG_HAS_OUTER: u8 = 0x01;
const FLAG_CANONICAL_ONLY: u8 = 0x02;

/// Source format kind recorded in the `source.revert` attachment.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum SourceKind {
    /// CSV / TSV delimited text (Tier 1, byte-exact SHA-256).
    Csv = 1,
    /// Flat JSON / NDJSON records (Tier 1, byte-exact SHA-256).
    JsonFlat = 2,
    /// Nested order-book JSON / NDJSON such as Bybit `ob500`, Binance depth, or Tardis book (Tier 1, byte-exact SHA-256).
    JsonBook = 3,
    /// Raw Databento Binary Encoding v1/v2/v3 (Tier 2, byte-exact SHA-256).
    Dbn = 4,
    /// Uncompressed Arrow IPC File or Stream (Tier 2, byte-exact SHA-256).
    ArrowIpc = 5,
    /// Lossless columnar format: Parquet, `tparquet`, or Vortex (Tier 3b, hash of the table's content).
    Columnar = 6,
}

impl SourceKind {
    /// Parse a wire code byte into a [`SourceKind`].
    pub fn from_u8(v: u8) -> Result<Self> {
        match v {
            1 => Ok(Self::Csv),
            2 => Ok(Self::JsonFlat),
            3 => Ok(Self::JsonBook),
            4 => Ok(Self::Dbn),
            5 => Ok(Self::ArrowIpc),
            6 => Ok(Self::Columnar),
            _ => Err(Error::custom(format!(
                "unsupported source.revert kind code {v}"
            ))),
        }
    }

    /// Short human-readable label.
    pub fn label(self) -> &'static str {
        match self {
            Self::Csv => "csv",
            Self::JsonFlat => "ndjson",
            Self::JsonBook => "book-ndjson",
            Self::Dbn => "dbn",
            Self::ArrowIpc => "arrow-ipc",
            Self::Columnar => "columnar",
        }
    }
}

/// Outer compression / archive container stripped during `aura port`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u8)]
pub enum OuterKind {
    /// Uncompressed input.
    None = 0,
    /// Gzip (`.gz`).
    Gzip = 1,
    /// Zstandard (`.zst` / `.zstd`).
    Zstd = 2,
    /// ZIP archive (`.zip`).
    Zip = 3,
}

impl OuterKind {
    /// Parse a wire code byte into an [`OuterKind`].
    pub fn from_u8(v: u8) -> Result<Self> {
        match v {
            0 => Ok(Self::None),
            1 => Ok(Self::Gzip),
            2 => Ok(Self::Zstd),
            3 => Ok(Self::Zip),
            _ => Err(Error::custom(format!(
                "unsupported source.revert outer container code {v}"
            ))),
        }
    }

    /// Short human-readable label (`None` when uncompressed).
    pub fn label(self) -> Option<&'static str> {
        match self {
            Self::None => None,
            Self::Gzip => Some("gzip"),
            Self::Zstd => Some("zstd"),
            Self::Zip => Some("zip"),
        }
    }
}

/// Options for [`port_file`] and [`port_bytes`].
#[derive(Debug, Clone, Default)]
pub struct PortOptions {
    /// Underlying `.aura` writer options (profile, block size, description, relations, etc.).
    pub write: WriteOptions,
    /// Entry name to extract when porting a multi-entry `.zip` archive.
    pub entry: Option<String>,
    /// Optional explicit format override (otherwise inferred from magic bytes and filename).
    pub kind_hint: Option<SourceKind>,
    /// About how many CPUs to work on (0, the default: every CPU the process may run on); with 1 no thread is
    /// started. The file does not depend on it.
    pub threads: usize,
    /// For a Parquet source whose list columns are the two sides of an order book: the level columns they make, every
    /// list in one of them. Empty (the default): the lists' items are child rows of one group, a column each. With
    /// [`WriteOptions::book`] in `write` (its price and quantity name level columns) the file is an order book of one
    /// instrument's one feed that can be replayed; without it the levels are plain columns.
    pub levels: Vec<LevelColumn>,
    /// Leave out the check that reads the written file back: for a caller that holds it to the source with
    /// [`check_file`] before it relies on it. [`PortReport::verified`] is `false` then.
    pub no_verify: bool,
}

/// A level column made of one list column of each side ([`PortOptions::levels`]). A list of structs is one list per
/// field, named `list.field`.
#[derive(Debug, Clone, PartialEq, Eq)]
pub struct LevelColumn {
    /// The level column's name in the `.aura` file.
    pub name: String,
    /// The source's list with the bids' values.
    pub bids: String,
    /// The source's list with the asks' values, of the same type.
    pub asks: String,
}

/// Summary returned by [`port_file`] and [`port_bytes`].
#[derive(Debug, Clone)]
pub struct PortReport {
    /// Detected source format.
    pub source_kind: SourceKind,
    /// Outer compression wrapper, if any.
    pub outer_kind: OuterKind,
    /// SHA-256 of the inner payload (Tier 1/2/3a) or `ACAN2` hash of the table's content (Tier 3b).
    pub payload_sha256: [u8; 32],
    /// Byte length of the inner payload (0 for Tier 3b canonical hash mode).
    pub payload_bytes: u64,
    /// Exact SHA-256 of the outer compressed archive when `outer_kind != OuterKind::None`.
    pub outer_sha256: Option<[u8; 32]>,
    /// Byte length of the outer archive when `outer_kind != OuterKind::None`.
    pub outer_bytes: Option<u64>,
    /// Inner payload name when extracted from an archive.
    pub inner_name: Option<String>,
    /// Size of the written `.aura` file in bytes.
    pub aura_bytes: u64,
    /// Number of sparse exception entries stored in `source.revert`.
    pub exceptions: usize,
    /// Whether the written file was read back and restores its source: `true` on `Ok`, unless
    /// [`PortOptions::no_verify`] left that out.
    pub verified: bool,
}

/// Options for [`revert_file`] and [`revert_bytes`].
#[derive(Debug, Clone)]
pub struct RevertOptions {
    /// Explicit target format for columnar export (e.g. `"parquet"` or `"vortex"`).
    pub target_format: Option<String>,
    /// Verify reconstructed bytes against the recorded SHA-256 (default `true`).
    pub verify: bool,
    /// Codec of a Parquet target: `"zstd"` (the default), `"gzip"` or `"brotli"`, each with an optional
    /// `":LEVEL"`, or `"snappy"`, `"lz4"`, `"none"`.
    pub compression: Option<String>,
    /// About how many CPUs to work on (0, the default: every CPU the process may run on); with 1 no thread is
    /// started.
    pub threads: usize,
}

impl Default for RevertOptions {
    fn default() -> Self {
        Self {
            target_format: None,
            verify: true,
            compression: None,
            threads: 0,
        }
    }
}

/// Summary returned by [`revert_file`] and [`revert_bytes`].
#[derive(Debug, Clone)]
pub struct RevertReport {
    /// Source format reconstructed.
    pub source_kind: SourceKind,
    /// Outer wrapper recorded when the file was ported.
    pub outer_kind: OuterKind,
    /// SHA-256 of the restored payload, or for Tier 3b the hash of the table's content that the file records: `ACAN2`,
    /// `ACAN1` in a file whose recipe is of version 1.
    pub sha256: [u8; 32],
    /// Byte length of the restored file.
    pub bytes_written: u64,
    /// Outer archive SHA-256 recorded in metadata when ported from `.gz`/`.zst`/`.zip`.
    pub outer_sha256: Option<[u8; 32]>,
    /// Inner payload name recorded in metadata, if any.
    pub inner_name: Option<String>,
    /// Whether the restored file was checked against the hash recorded when it was ported. `false` when it was
    /// not, as for a Parquet export of a file that was never Parquet and so records no hash.
    pub verified: bool,
}

/// Holds this thread's calls into the core to `threads` threads until it is dropped.
struct ThreadLimit(i32);

impl ThreadLimit {
    fn new(threads: usize) -> Self {
        let n = i32::try_from(threads).unwrap_or(i32::MAX);
        Self(unsafe { crate::ffi::aura_set_threads(n) })
    }
}

impl Drop for ThreadLimit {
    fn drop(&mut self) {
        unsafe { crate::ffi::aura_set_threads(self.0) };
    }
}

/// A port or a revert onto its own input would put a file that cannot be had back in the place of it.
fn refuse_itself(input: &Path, output: &Path) -> Result<()> {
    match (fs::canonicalize(input), fs::canonicalize(output)) {
        (Ok(a), Ok(b)) if a == b => Err(Error::custom(format!(
            "the output '{}' is the input itself",
            output.display()
        ))),
        _ => Ok(()),
    }
}

/// A file being made beside its target: removed when dropped, unless it was landed.
struct TempFile<'a> {
    tmp: std::path::PathBuf,
    target: &'a Path,
}

impl<'a> TempFile<'a> {
    /// A name of its own for every call, in the target's folder.
    fn beside(target: &'a Path) -> Self {
        static CALLS: AtomicU64 = AtomicU64::new(0);
        let call = CALLS.fetch_add(1, Ordering::Relaxed);
        let name = format!(".aura-port-{}-{call}.tmp", std::process::id());
        Self {
            tmp: target.with_file_name(name),
            target,
        }
    }

    /// An error about the temporary file as one about the target: the caller never named the other.
    #[cfg(feature = "parquet")]
    fn name_target(&self, mut e: Error) -> Error {
        let (tmp, target) = (self.tmp.display(), self.target.display());
        e.message = e.message.replace(&tmp.to_string(), &target.to_string());
        if e.path() == Some(&self.tmp) {
            e = e.with_path(self.target);
        }
        e
    }

    /// Put the finished file in the target's place: on the disk first, the file and then its new name.
    fn land(self) -> Result<()> {
        let write_err = |e| Error::io("cannot write", self.target, e);
        let file = fs::OpenOptions::new().write(true).open(&self.tmp);
        file.and_then(|f| f.sync_all()).map_err(write_err)?;
        fs::rename(&self.tmp, self.target)
            .map_err(|e| Error::io("cannot replace", self.target, e))?;
        #[cfg(unix)]
        {
            let folder = match self.target.parent() {
                Some(p) if !p.as_os_str().is_empty() => p,
                _ => Path::new("."),
            };
            // as the core's writer does: a file system that cannot sync a folder is no error, a failing disk is
            let synced = fs::File::open(folder).and_then(|f| f.sync_all());
            if let Some(e) = synced.err().filter(|e| e.raw_os_error() == Some(5)) {
                return Err(Error::io("cannot sync the folder of", self.target, e));
            }
        }
        Ok(())
    }
}

impl Drop for TempFile<'_> {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.tmp); // gone once landed
    }
}

// ================================================================================================
// FIPS-180-4 SHA-256 (hardware-accelerated via `sha2` when enabled, pure-Rust fallback otherwise)
// ================================================================================================

/// Incremental SHA-256 hasher delegating to `sha2` (already enabled by `parquet`) for ARMv8 SHA2 /
/// x86 SHA-NI acceleration when available.
#[cfg(feature = "parquet")]
#[derive(Clone)]
pub(crate) struct Sha256(sha2::Sha256);

#[cfg(feature = "parquet")]
impl Sha256 {
    pub(crate) fn new() -> Self {
        use sha2::Digest;
        Self(sha2::Sha256::new())
    }

    pub(crate) fn update(&mut self, data: &[u8]) {
        use sha2::Digest;
        self.0.update(data);
    }

    pub(crate) fn finalize(self) -> [u8; 32] {
        use sha2::Digest;
        self.0.finalize().into()
    }
}

/// Incremental SHA-256 hasher (zero external dependencies).
#[cfg(not(feature = "parquet"))]
#[derive(Clone)]
pub(crate) struct Sha256 {
    h: [u32; 8],
    buf: [u8; 64],
    buf_len: usize,
    total_len: u64,
}

#[cfg(not(feature = "parquet"))]
const SHA256_K: [u32; 64] = [
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
];

#[cfg(not(feature = "parquet"))]
impl Sha256 {
    pub(crate) fn new() -> Self {
        Self {
            h: [
                0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab,
                0x5be0cd19,
            ],
            buf: [0u8; 64],
            buf_len: 0,
            total_len: 0,
        }
    }

    fn compress(h: &mut [u32; 8], block: &[u8; 64]) {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([
                block[4 * i],
                block[4 * i + 1],
                block[4 * i + 2],
                block[4 * i + 3],
            ]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16]
                .wrapping_add(s0)
                .wrapping_add(w[i - 7])
                .wrapping_add(s1);
        }
        let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut hh] = *h;
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let t1 = hh
                .wrapping_add(s1)
                .wrapping_add(ch)
                .wrapping_add(SHA256_K[i])
                .wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let t2 = s0.wrapping_add(maj);
            hh = g;
            g = f;
            f = e;
            e = d.wrapping_add(t1);
            d = c;
            c = b;
            b = a;
            a = t1.wrapping_add(t2);
        }
        let delta = [a, b, c, d, e, f, g, hh];
        for (dst, v) in h.iter_mut().zip(delta) {
            *dst = dst.wrapping_add(v);
        }
    }

    pub(crate) fn update(&mut self, mut data: &[u8]) {
        self.total_len = self.total_len.wrapping_add(data.len() as u64);
        if self.buf_len > 0 {
            let take = (64 - self.buf_len).min(data.len());
            self.buf[self.buf_len..self.buf_len + take].copy_from_slice(&data[..take]);
            self.buf_len += take;
            data = &data[take..];
            if self.buf_len == 64 {
                let blk = self.buf;
                Self::compress(&mut self.h, &blk);
                self.buf_len = 0;
            }
        }
        while data.len() >= 64 {
            let mut blk = [0u8; 64];
            blk.copy_from_slice(&data[..64]);
            Self::compress(&mut self.h, &blk);
            data = &data[64..];
        }
        if !data.is_empty() {
            self.buf[..data.len()].copy_from_slice(data);
            self.buf_len = data.len();
        }
    }

    pub(crate) fn finalize(mut self) -> [u8; 32] {
        let bits = self.total_len.wrapping_mul(8);
        self.buf[self.buf_len] = 0x80;
        self.buf_len += 1;
        if self.buf_len > 56 {
            self.buf[self.buf_len..64].fill(0);
            let blk = self.buf;
            Self::compress(&mut self.h, &blk);
            self.buf_len = 0;
        }
        self.buf[self.buf_len..56].fill(0);
        self.buf[56..64].copy_from_slice(&bits.to_be_bytes());
        let blk = self.buf;
        Self::compress(&mut self.h, &blk);
        let mut out = [0u8; 32];
        for (i, word) in self.h.iter().enumerate() {
            out[4 * i..4 * i + 4].copy_from_slice(&word.to_be_bytes());
        }
        out
    }
}

/// Compute the SHA-256 digest of a byte slice.
pub fn sha256_bytes(data: &[u8]) -> [u8; 32] {
    let mut h = Sha256::new();
    h.update(data);
    h.finalize()
}

/// Format a 32-byte SHA-256 digest as 64 lowercase hexadecimal characters.
pub fn hex_sha256(digest: &[u8; 32]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut out = String::with_capacity(64);
    for &b in digest {
        out.push(HEX[(b >> 4) as usize] as char);
        out.push(HEX[(b & 0x0f) as usize] as char);
    }
    out
}

// ================================================================================================
// Binary `source.revert` envelope + LEB128 helpers
// ================================================================================================

pub(crate) fn write_uv(out: &mut Vec<u8>, mut v: u64) {
    loop {
        let mut b = (v & 0x7f) as u8;
        v >>= 7;
        if v != 0 {
            b |= 0x80;
        }
        out.push(b);
        if v == 0 {
            break;
        }
    }
}

pub(crate) fn read_uv(data: &[u8], pos: &mut usize) -> Result<u64> {
    let mut v: u64 = 0;
    let mut shift = 0u32;
    loop {
        if *pos >= data.len() {
            return Err(Error::custom(
                "truncated varint in source.revert attachment",
            ));
        }
        let b = data[*pos];
        *pos += 1;
        if shift >= 64 || (shift == 63 && (b & 0x7f) > 1) {
            return Err(Error::custom("varint overflow in source.revert attachment"));
        }
        v |= ((b & 0x7f) as u64) << shift;
        if (b & 0x80) == 0 {
            return Ok(v);
        }
        shift += 7;
    }
}

pub(crate) fn read_u8(data: &[u8], pos: &mut usize) -> Result<u8> {
    if *pos >= data.len() {
        return Err(Error::custom("truncated source.revert attachment"));
    }
    let b = data[*pos];
    *pos += 1;
    Ok(b)
}

pub(crate) fn read_u64_le(data: &[u8], pos: &mut usize) -> Result<u64> {
    if *pos + 8 > data.len() {
        return Err(Error::custom("truncated u64 in source.revert attachment"));
    }
    let mut arr = [0u8; 8];
    arr.copy_from_slice(&data[*pos..*pos + 8]);
    *pos += 8;
    Ok(u64::from_le_bytes(arr))
}

pub(crate) fn write_bytes(out: &mut Vec<u8>, b: &[u8]) {
    write_uv(out, b.len() as u64);
    out.extend_from_slice(b);
}

pub(crate) fn read_bytes<'a>(data: &'a [u8], pos: &mut usize) -> Result<&'a [u8]> {
    let len = read_uv(data, pos)? as usize;
    if *pos + len > data.len() {
        return Err(Error::custom(
            "truncated byte slice in source.revert attachment",
        ));
    }
    let s = &data[*pos..*pos + len];
    *pos += len;
    Ok(s)
}

/// Parsed `source.revert` attachment envelope.
#[derive(Debug, Clone)]
pub(crate) struct RevertEnvelope {
    pub source_kind: SourceKind,
    pub outer_kind: OuterKind,
    pub canonical_only: bool,
    pub payload_sha256: [u8; 32],
    pub payload_bytes: u64,
    pub outer_sha256: Option<[u8; 32]>,
    pub outer_bytes: Option<u64>,
    pub inner_name: Option<String>,
    pub recipe: Vec<u8>,
    pub exceptions: Vec<u8>,
}

impl RevertEnvelope {
    pub(crate) fn encode(&self) -> Vec<u8> {
        let mut out = Vec::with_capacity(64 + self.recipe.len() + self.exceptions.len());
        out.extend_from_slice(SRVT_MAGIC);
        out.push(SRVT_VERSION);
        out.push(self.source_kind as u8);
        out.push(self.outer_kind as u8);
        let mut flags = 0u8;
        if self.outer_kind != OuterKind::None {
            flags |= FLAG_HAS_OUTER;
        }
        if self.canonical_only {
            flags |= FLAG_CANONICAL_ONLY;
        }
        out.push(flags);
        out.extend_from_slice(&self.payload_sha256);
        out.extend_from_slice(&self.payload_bytes.to_le_bytes());
        if (flags & FLAG_HAS_OUTER) != 0 {
            out.extend_from_slice(&self.outer_sha256.unwrap_or([0u8; 32]));
            out.extend_from_slice(&self.outer_bytes.unwrap_or(0).to_le_bytes());
            write_bytes(
                &mut out,
                self.inner_name.as_deref().unwrap_or("").as_bytes(),
            );
        }
        write_bytes(&mut out, &self.recipe);
        write_bytes(&mut out, &self.exceptions);
        out
    }

    pub(crate) fn decode(data: &[u8]) -> Result<Self> {
        if data.len() < 48 || &data[..4] != SRVT_MAGIC {
            return Err(Error::custom(
                "invalid source.revert magic (expected 'SRVT')",
            ));
        }
        let ver = data[4];
        if ver != SRVT_VERSION {
            return Err(Error::custom(format!(
                "unsupported source.revert schema version {ver} (expected {SRVT_VERSION})"
            )));
        }
        let source_kind = SourceKind::from_u8(data[5])?;
        let outer_kind = OuterKind::from_u8(data[6])?;
        let flags = data[7];
        if (flags & !(FLAG_HAS_OUTER | FLAG_CANONICAL_ONLY)) != 0 {
            return Err(Error::custom(format!(
                "unsupported source.revert flags 0x{flags:02x}"
            )));
        }
        let mut payload_sha256 = [0u8; 32];
        payload_sha256.copy_from_slice(&data[8..40]);
        let mut pos = 40;
        let payload_bytes = read_u64_le(data, &mut pos)?;
        let (outer_sha256, outer_bytes, inner_name) = if (flags & FLAG_HAS_OUTER) != 0 {
            if pos + 32 > data.len() {
                return Err(Error::custom("truncated outer_sha256 in source.revert"));
            }
            let mut osha = [0u8; 32];
            osha.copy_from_slice(&data[pos..pos + 32]);
            pos += 32;
            let obytes = read_u64_le(data, &mut pos)?;
            let name_b = read_bytes(data, &mut pos)?;
            let name_s = String::from_utf8(name_b.to_vec())
                .map_err(|_| Error::custom("invalid UTF-8 inner_name in source.revert"))?;
            (
                Some(osha),
                Some(obytes),
                if name_s.is_empty() {
                    None
                } else {
                    Some(name_s)
                },
            )
        } else {
            (None, None, None)
        };
        let recipe = read_bytes(data, &mut pos)?.to_vec();
        let exceptions = read_bytes(data, &mut pos)?.to_vec();
        if pos != data.len() {
            return Err(Error::custom("trailing bytes in source.revert attachment"));
        }
        Ok(Self {
            source_kind,
            outer_kind,
            canonical_only: (flags & FLAG_CANONICAL_ONLY) != 0,
            payload_sha256,
            payload_bytes,
            outer_sha256,
            outer_bytes,
            inner_name,
            recipe,
            exceptions,
        })
    }
}

// ================================================================================================
// Shared numeric formatting helpers (bit-identical behavior in Rust and Python)
// ================================================================================================

/// Append decimal ASCII representation of `v` directly into `out` with zero heap allocation.
#[inline]
pub(crate) fn write_i64(out: &mut Vec<u8>, v: i64) {
    let mut buf = [0u8; 20];
    let mut n = v.unsigned_abs();
    let mut i = buf.len();
    loop {
        i -= 1;
        buf[i] = b'0' + (n % 10) as u8;
        n /= 10;
        if n == 0 {
            break;
        }
    }
    if v < 0 {
        i -= 1;
        buf[i] = b'-';
    }
    out.extend_from_slice(&buf[i..]);
}

/// Format `f64` with `decimals` fixed fractional digits directly into `out` (cross-language deterministic).
pub(crate) fn write_float_fixed(out: &mut Vec<u8>, v: f64, decimals: u8) {
    use std::io::Write;
    if !v.is_finite() {
        let _ = write!(out, "{v}");
        return;
    }
    let _ = write!(out, "{v:.*}", decimals as usize);
}

/// Format `f64` with up to `max_dec` decimals directly into `out`, stripping trailing fractional zeros.
pub(crate) fn write_float_trimmed(out: &mut Vec<u8>, v: f64, max_dec: u8, keep_dot0: bool) {
    use std::io::Write;
    if !v.is_finite() {
        let _ = write!(out, "{v}");
        return;
    }
    let start = out.len();
    let _ = write!(out, "{v:.*}", max_dec as usize);
    if max_dec > 0 && out[start..].contains(&b'.') {
        while out.len() > start && out.last() == Some(&b'0') {
            out.pop();
        }
        if out.len() > start && out.last() == Some(&b'.') {
            if keep_dot0 {
                out.push(b'0');
            } else {
                out.pop();
            }
        }
    }
}

/// Infer the best float formatting rule `(fmt_kind, arg0, arg1)` for a slice of raw token strings
/// matching parsed `f64` values:
/// - `2` = fixed decimals (`arg0 = d`)
/// - `3` = trimmed decimals (`arg0 = max_d`, `arg1 = keep_dot0`)
/// - `4` = shortest (`f64::to_string`)
pub(crate) fn infer_float_fmt(samples: &[(&[u8], f64)]) -> (u8, u8, u8) {
    use std::io::Write;
    if samples.is_empty() {
        return (4, 0, 0);
    }
    let mut dec_counts = [0usize; 19];
    let mut max_dec = 0u8;
    let mut dot0_yes = 0usize;
    let mut dot0_no = 0usize;
    let check_n = samples.len().min(4096);
    for &(raw, _) in &samples[..check_n] {
        if let Ok(s) = std::str::from_utf8(raw) {
            if !s.contains(['e', 'E']) {
                if let Some(dot) = s.find('.') {
                    let frac = s.len() - dot - 1;
                    if frac <= 18 {
                        dec_counts[frac] += 1;
                        if (frac as u8) > max_dec {
                            max_dec = frac as u8;
                        }
                        if &s[dot..] == ".0" {
                            dot0_yes += 1;
                        }
                    }
                } else {
                    dec_counts[0] += 1;
                    dot0_no += 1;
                }
            }
        }
    }
    // Evaluate fixed(best_d), trimmed(max_dec, keep_dot0), and shortest on the sample.
    let best_d = dec_counts
        .iter()
        .enumerate()
        .max_by_key(|&(_, &c)| c)
        .map(|(i, _)| i as u8)
        .unwrap_or(0);
    let keep_dot0 = u8::from(dot0_yes > dot0_no);
    let candidates = [
        (2u8, best_d, 0u8),
        (3u8, max_dec.min(15), keep_dot0),
        (3u8, max_dec.min(15), 1 - keep_dot0),
        (4u8, 0u8, 0u8),
    ];
    let mut best = (4u8, 0u8, 0u8);
    let mut best_hits = 0usize;
    let mut buf = Vec::with_capacity(32);
    for cand in candidates {
        let mut hits = 0usize;
        for &(raw, val) in &samples[..check_n] {
            buf.clear();
            match cand.0 {
                2 => write_float_fixed(&mut buf, val, cand.1),
                3 => write_float_trimmed(&mut buf, val, cand.1, cand.2 != 0),
                _ => {
                    let _ = write!(&mut buf, "{val}");
                }
            }
            if buf.as_slice() == raw {
                hits += 1;
            }
        }
        if hits > best_hits {
            best_hits = hits;
            best = cand;
        }
    }
    best
}

// ================================================================================================
// Outer compression unwrapping (.gz, .zst, .zip)
// ================================================================================================

struct Unwrapped {
    outer_kind: OuterKind,
    outer_sha256: Option<[u8; 32]>,
    outer_bytes: Option<u64>,
    inner_name: Option<String>,
}

fn unwrap_outer<'a>(
    raw: &'a [u8],
    name_hint: Option<&str>,
    entry: Option<&str>,
) -> Result<(Unwrapped, Cow<'a, [u8]>)> {
    let lower = name_hint.unwrap_or("").to_ascii_lowercase();
    let is_gz = raw.len() >= 2 && raw[0] == 0x1f && raw[1] == 0x8b;
    let is_zst = raw.len() >= 4 && raw[..4] == [0x28, 0xb5, 0x2f, 0xfd];
    let is_zip = raw.len() >= 4 && raw[..4] == [0x50, 0x4b, 0x03, 0x04];

    if is_gz || lower.ends_with(".gz") {
        let osha = sha256_bytes(raw);
        let payload = decompress_gzip(raw)?;
        let inner = name_hint.and_then(|n| {
            let base = Path::new(n).file_name()?.to_str()?;
            base.strip_suffix(".gz")
                .or_else(|| base.strip_suffix(".GZ"))
                .map(str::to_owned)
        });
        return Ok((
            Unwrapped {
                outer_kind: OuterKind::Gzip,
                outer_sha256: Some(osha),
                outer_bytes: Some(raw.len() as u64),
                inner_name: inner,
            },
            Cow::Owned(payload),
        ));
    }

    if is_zst || lower.ends_with(".zst") || lower.ends_with(".zstd") {
        let osha = sha256_bytes(raw);
        let payload = decompress_zstd(raw)?;
        let inner = name_hint.and_then(|n| {
            let base = Path::new(n).file_name()?.to_str()?;
            base.strip_suffix(".zst")
                .or_else(|| base.strip_suffix(".zstd"))
                .or_else(|| base.strip_suffix(".ZST"))
                .map(str::to_owned)
        });
        return Ok((
            Unwrapped {
                outer_kind: OuterKind::Zstd,
                outer_sha256: Some(osha),
                outer_bytes: Some(raw.len() as u64),
                inner_name: inner,
            },
            Cow::Owned(payload),
        ));
    }

    if is_zip || lower.ends_with(".zip") {
        let osha = sha256_bytes(raw);
        let (inner, payload) = extract_zip_entry(raw, entry)?;
        return Ok((
            Unwrapped {
                outer_kind: OuterKind::Zip,
                outer_sha256: Some(osha),
                outer_bytes: Some(raw.len() as u64),
                inner_name: Some(inner),
            },
            Cow::Owned(payload),
        ));
    }

    Ok((
        Unwrapped {
            outer_kind: OuterKind::None,
            outer_sha256: None,
            outer_bytes: None,
            inner_name: name_hint
                .and_then(|n| Path::new(n).file_name()?.to_str().map(str::to_owned)),
        },
        Cow::Borrowed(raw),
    ))
}

#[cfg(feature = "compression")]
fn decompress_gzip(raw: &[u8]) -> Result<Vec<u8>> {
    let mut dec = flate2::read::MultiGzDecoder::new(raw);
    let mut out = Vec::new();
    dec.read_to_end(&mut out)
        .map_err(|e| Error::custom(format!("gzip decompression failed: {e}")))?;
    Ok(out)
}

#[cfg(not(feature = "compression"))]
fn decompress_gzip(_raw: &[u8]) -> Result<Vec<u8>> {
    Err(Error::custom(
        "gzip support requires building aura with the 'compression' feature",
    ))
}

#[cfg(feature = "compression")]
fn decompress_zstd(raw: &[u8]) -> Result<Vec<u8>> {
    let mut dec = zstd::stream::read::Decoder::new(raw)
        .map_err(|e| Error::custom(format!("zstd decoder init failed: {e}")))?;
    let mut out = Vec::new();
    dec.read_to_end(&mut out)
        .map_err(|e| Error::custom(format!("zstd decompression failed: {e}")))?;
    Ok(out)
}

#[cfg(not(feature = "compression"))]
fn decompress_zstd(_raw: &[u8]) -> Result<Vec<u8>> {
    Err(Error::custom(
        "zstd support requires building aura with the 'compression' feature",
    ))
}

/// Minimal standards-compliant ZIP reader (parses EOCD + Central Directory, supports Stored=0 and Deflate=8).
fn extract_zip_entry(raw: &[u8], wanted: Option<&str>) -> Result<(String, Vec<u8>)> {
    if raw.len() < 22 {
        return Err(Error::custom("invalid zip archive: too short"));
    }
    // Locate End of Central Directory (signature 0x06054b50) searching backwards up to 65557 bytes.
    let search_start = raw.len().saturating_sub(65557);
    let mut eocd = None;
    for i in (search_start..=raw.len() - 22).rev() {
        if raw[i..i + 4] == [0x50, 0x4b, 0x05, 0x06] {
            let comment_len = u16::from_le_bytes([raw[i + 20], raw[i + 21]]) as usize;
            if i + 22 + comment_len == raw.len() {
                eocd = Some(i);
                break;
            }
        }
    }
    let eocd = eocd.ok_or_else(|| Error::custom("invalid zip archive: missing EOCD"))?;
    let total_entries = u16::from_le_bytes([raw[eocd + 10], raw[eocd + 11]]) as usize;
    let cd_size = u32::from_le_bytes([
        raw[eocd + 12],
        raw[eocd + 13],
        raw[eocd + 14],
        raw[eocd + 15],
    ]) as usize;
    let cd_off = u32::from_le_bytes([
        raw[eocd + 16],
        raw[eocd + 17],
        raw[eocd + 18],
        raw[eocd + 19],
    ]) as usize;
    if cd_off + cd_size > raw.len() {
        return Err(Error::custom(
            "invalid zip archive: central directory out of bounds",
        ));
    }

    struct ZipEnt {
        name: String,
        method: u16,
        comp_size: usize,
        uncomp_size: usize,
        local_off: usize,
    }
    let mut entries = Vec::new();
    let mut pos = cd_off;
    for _ in 0..total_entries {
        if pos + 46 > raw.len() || raw[pos..pos + 4] != [0x50, 0x4b, 0x01, 0x02] {
            return Err(Error::custom("invalid zip central directory header"));
        }
        let method = u16::from_le_bytes([raw[pos + 10], raw[pos + 11]]);
        let comp_size =
            u32::from_le_bytes([raw[pos + 20], raw[pos + 21], raw[pos + 22], raw[pos + 23]])
                as usize;
        let uncomp_size =
            u32::from_le_bytes([raw[pos + 24], raw[pos + 25], raw[pos + 26], raw[pos + 27]])
                as usize;
        let name_len = u16::from_le_bytes([raw[pos + 28], raw[pos + 29]]) as usize;
        let extra_len = u16::from_le_bytes([raw[pos + 30], raw[pos + 31]]) as usize;
        let comment_len = u16::from_le_bytes([raw[pos + 32], raw[pos + 33]]) as usize;
        let local_off =
            u32::from_le_bytes([raw[pos + 42], raw[pos + 43], raw[pos + 44], raw[pos + 45]])
                as usize;
        if pos + 46 + name_len + extra_len + comment_len > raw.len() {
            return Err(Error::custom("truncated zip central directory entry"));
        }
        let name = String::from_utf8_lossy(&raw[pos + 46..pos + 46 + name_len]).into_owned();
        pos += 46 + name_len + extra_len + comment_len;
        if !name.ends_with('/') {
            entries.push(ZipEnt {
                name,
                method,
                comp_size,
                uncomp_size,
                local_off,
            });
        }
    }

    let chosen = match wanted {
        Some(w) => entries
            .iter()
            .find(|e| e.name == w)
            .ok_or_else(|| Error::custom(format!("zip archive does not contain entry '{w}'")))?,
        None => {
            if entries.is_empty() {
                return Err(Error::custom("zip archive contains no file entries"));
            }
            if entries.len() > 1 {
                let names: Vec<&str> = entries.iter().take(6).map(|e| e.name.as_str()).collect();
                return Err(Error::custom(format!(
                    "zip archive has {} file entries ({}); specify one with --entry NAME",
                    entries.len(),
                    names.join(", ")
                )));
            }
            &entries[0]
        }
    };

    let lo = chosen.local_off;
    if lo + 30 > raw.len() || raw[lo..lo + 4] != [0x50, 0x4b, 0x03, 0x04] {
        return Err(Error::custom("invalid zip local file header"));
    }
    let l_name_len = u16::from_le_bytes([raw[lo + 26], raw[lo + 27]]) as usize;
    let l_extra_len = u16::from_le_bytes([raw[lo + 28], raw[lo + 29]]) as usize;
    let data_start = lo + 30 + l_name_len + l_extra_len;
    let data_end = data_start + chosen.comp_size;
    if data_end > raw.len() {
        return Err(Error::custom("truncated zip entry payload"));
    }
    let comp = &raw[data_start..data_end];
    let payload = match chosen.method {
        0 => comp.to_vec(),
        8 => decompress_deflate(comp, chosen.uncomp_size)?,
        m => {
            return Err(Error::custom(format!(
                "unsupported zip compression method {m} in '{}'",
                chosen.name
            )))
        }
    };
    Ok((chosen.name.clone(), payload))
}

#[cfg(feature = "compression")]
fn decompress_deflate(comp: &[u8], hint_len: usize) -> Result<Vec<u8>> {
    let mut dec = flate2::read::DeflateDecoder::new(comp);
    let mut out = Vec::with_capacity(hint_len);
    dec.read_to_end(&mut out)
        .map_err(|e| Error::custom(format!("zip deflate decompression failed: {e}")))?;
    Ok(out)
}

#[cfg(not(feature = "compression"))]
fn decompress_deflate(_comp: &[u8], _hint_len: usize) -> Result<Vec<u8>> {
    Err(Error::custom(
        "zip deflate support requires building aura with the 'compression' feature",
    ))
}

// ================================================================================================
// Format detection & top-level port / revert entrypoints
// ================================================================================================

fn detect_source_kind(payload: &[u8], inner_name: Option<&str>) -> SourceKind {
    if payload.len() >= 8 && &payload[..3] == b"DBN" {
        return SourceKind::Dbn;
    }
    if arrow_ipc::looks_like_arrow_ipc(payload) {
        return SourceKind::ArrowIpc;
    }
    if payload.len() >= 4 && (&payload[..4] == b"PAR1" || &payload[..4] == b"VTXF") {
        return SourceKind::Columnar;
    }
    let lower = inner_name.unwrap_or("").to_ascii_lowercase();
    if lower.ends_with(".dbn") {
        return SourceKind::Dbn;
    }
    if lower.ends_with(".arrow") || lower.ends_with(".ipc") || lower.ends_with(".feather") {
        return SourceKind::ArrowIpc;
    }
    if lower.ends_with(".parquet")
        || lower.ends_with(".pq")
        || lower.ends_with(".tparquet")
        || lower.ends_with(".vortex")
    {
        return SourceKind::Columnar;
    }
    let trimmed = skip_bom_ws(payload);
    if trimmed.starts_with(b"{") || trimmed.starts_with(b"[") {
        if json::looks_like_book_ndjson(payload) {
            return SourceKind::JsonBook;
        }
        return SourceKind::JsonFlat;
    }
    SourceKind::Csv
}

pub(crate) fn skip_bom_ws(mut b: &[u8]) -> &[u8] {
    if b.starts_with(&[0xef, 0xbb, 0xbf]) {
        b = &b[3..];
    }
    while let Some(&c) = b.first() {
        if c == b' ' || c == b'\t' || c == b'\r' || c == b'\n' {
            b = &b[1..];
        } else {
            break;
        }
    }
    b
}

pub(crate) fn apply_source_meta(
    w: &mut Writer,
    kind_label: &str,
    env: &RevertEnvelope,
) -> Result<()> {
    w.set_metadata("source.kind", kind_label.as_bytes())?;
    w.set_metadata("source.sha256", hex_sha256(&env.payload_sha256).as_bytes())?;
    if let Some(olabel) = env.outer_kind.label() {
        w.set_metadata("source.outer", olabel.as_bytes())?;
    }
    if let Some(osha) = env.outer_sha256 {
        w.set_metadata("source.outer_sha256", hex_sha256(&osha).as_bytes())?;
    }
    if let Some(ref name) = env.inner_name {
        if env.outer_kind != OuterKind::None {
            w.set_metadata("source.inner_name", name.as_bytes())?;
        }
    }
    Ok(())
}

/// Port an input file (CSV/TSV, JSON/NDJSON, Bybit/Binance/Tardis book JSON, raw DBN, uncompressed
/// Arrow IPC, `.gz`/`.zst`/`.zip` wrapped inputs, or Parquet when enabled) into a `.aura` file
/// containing a verified `source.revert` attachment.
pub fn port_file(
    input: impl AsRef<Path>,
    output: impl AsRef<Path>,
    opts: &PortOptions,
) -> Result<PortReport> {
    let input = input.as_ref();
    let output = output.as_ref();
    refuse_itself(input, output)?;
    // The output lands only when it is complete and checked.
    let temp = TempFile::beside(output);
    #[cfg(feature = "parquet")]
    if opts.kind_hint.is_none_or(|k| k == SourceKind::Columnar) && is_parquet(input)? {
        let report = port_parquet_file(input, &temp.tmp, opts).map_err(|e| temp.name_target(e))?;
        temp.land()?;
        return Ok(report);
    }
    let raw = fs::read(input).map_err(|e| Error::io("cannot read", input, e))?;
    let (aura_bytes, report) = port_bytes(&raw, input.to_str(), opts)?;
    fs::write(&temp.tmp, &aura_bytes).map_err(|e| Error::io("cannot write", output, e))?;
    temp.land()?;
    Ok(report)
}

/// Whether the file starts as a Parquet file does.
#[cfg(feature = "parquet")]
fn is_parquet(path: &Path) -> Result<bool> {
    let mut magic = Vec::new();
    fs::File::open(path)
        .and_then(|f| std::io::Read::read_to_end(&mut std::io::Read::take(f, 4), &mut magic))
        .map_err(|e| Error::io("cannot read", path, e))?;
    Ok(magic == b"PAR1")
}

/// The threads `threads` stands for: 0 is one per CPU the process may run on.
#[cfg(feature = "parquet")]
fn thread_count(threads: usize) -> usize {
    match threads {
        0 => std::thread::available_parallelism().map_or(1, |n| n.get()),
        n => n,
    }
}

/// Port a Parquet file in memory bounded by its row groups and the blocks, not by its size.
#[cfg(feature = "parquet")]
fn port_parquet_file(input: &Path, output: &Path, opts: &PortOptions) -> Result<PortReport> {
    let _limit = ThreadLimit::new(opts.threads);
    let threads = thread_count(opts.threads);
    let levels = (&opts.levels[..], opts.write.is_book());
    let open = || Writer::open(output, &opts.write);
    let (w, ported) = parquet_io::port_parquet(input, input.to_str(), &open, levels, threads)?;
    w.finish()?;
    if !opts.no_verify {
        let written = File::open(output)?.spill_beside(output)?;
        parquet_io::verify_port(&written, &ported, threads)?;
    }
    let len = fs::metadata(output).map_err(|e| Error::io("cannot read", output, e))?;
    Ok(PortReport {
        source_kind: SourceKind::Columnar,
        outer_kind: OuterKind::None,
        payload_sha256: ported.hash,
        payload_bytes: 0,
        outer_sha256: None,
        outer_bytes: None,
        inner_name: input
            .file_name()
            .and_then(|n| n.to_str())
            .map(str::to_owned),
        aura_bytes: len.len(),
        exceptions: 0,
        verified: !opts.no_verify,
    })
}

/// Port in-memory source bytes into an `.aura` buffer containing a verified `source.revert`
/// attachment. Asserts reconstructed `sha256 == source_sha256` before returning.
pub fn port_bytes(
    raw: &[u8],
    name_hint: Option<&str>,
    opts: &PortOptions,
) -> Result<(Vec<u8>, PortReport)> {
    let _limit = ThreadLimit::new(opts.threads);
    let (unwrapped, payload) = unwrap_outer(raw, name_hint, opts.entry.as_deref())?;
    let kind = opts
        .kind_hint
        .unwrap_or_else(|| detect_source_kind(&payload, unwrapped.inner_name.as_deref()));
    if !opts.levels.is_empty() && kind != SourceKind::Columnar {
        return Err(Error::custom(format!(
            "level columns are made of the list columns of a Parquet file; the source is {}",
            kind.label()
        )));
    }
    let payload_sha = sha256_bytes(&payload);
    let payload_len = payload.len() as u64;

    let (aura_bytes, expected_sha, exceptions, canonical_only) = match kind {
        SourceKind::Csv => {
            let (bytes, exc) = csv::port_csv(&payload, payload_sha, &unwrapped, opts)?;
            (bytes, payload_sha, exc, false)
        }
        SourceKind::JsonFlat => {
            let (bytes, exc) = json::port_json_flat(&payload, payload_sha, &unwrapped, opts)?;
            (bytes, payload_sha, exc, false)
        }
        SourceKind::JsonBook => {
            let (bytes, exc) = json::port_json_book(&payload, payload_sha, &unwrapped, opts)?;
            (bytes, payload_sha, exc, false)
        }
        SourceKind::Dbn => {
            let (bytes, exc) = dbn::port_dbn(&payload, payload_sha, &unwrapped, opts)?;
            (bytes, payload_sha, exc, false)
        }
        SourceKind::ArrowIpc => {
            let (bytes, exc) = arrow_ipc::port_arrow_ipc(&payload, payload_sha, &unwrapped, opts)?;
            (bytes, payload_sha, exc, false)
        }
        SourceKind::Columnar => {
            #[cfg(feature = "parquet")]
            {
                let threads = thread_count(opts.threads);
                let (w, ported) = parquet_io::port_parquet(
                    &bytes::Bytes::copy_from_slice(&payload),
                    unwrapped.inner_name.as_deref(),
                    &|| Writer::open_memory(&opts.write),
                    (&opts.levels, opts.write.is_book()),
                    threads,
                )?;
                let file = File::from_bytes(w.finish_into_vec()?)?;
                if !opts.no_verify {
                    parquet_io::verify_port(&file, &ported, threads)?;
                }
                (file.into_bytes(), ported.hash, 0, true)
            }
            #[cfg(not(feature = "parquet"))]
            {
                return Err(Error::custom(
                    "porting Parquet/tparquet/Vortex in the Rust binary requires building with \
                     `--features parquet`, or use `aura.port()` in Python",
                ));
            }
        }
    };

    // Mandatory write-side verification: open the freshly built `.aura` bytes without copying,
    // reconstruct once, and reuse the verified SHA-256 computed by `revert_from_file`.
    if !canonical_only && !opts.no_verify {
        let revert = RevertOptions {
            threads: opts.threads,
            ..Default::default()
        };
        let (rebuilt, rev_rep) = revert_bytes(&aura_bytes, &revert)?;
        let got_sha = rev_rep.sha256;
        if got_sha != expected_sha || rebuilt.len() != payload.len() {
            return Err(Error::custom(format!(
                "write-side revert verification failed for {}: expected sha256 {} ({} bytes), got {} ({} bytes)",
                kind.label(),
                hex_sha256(&expected_sha),
                payload.len(),
                hex_sha256(&got_sha),
                rebuilt.len(),
            )));
        }
        debug_assert!(rev_rep.verified);
    }

    let report = PortReport {
        source_kind: kind,
        outer_kind: unwrapped.outer_kind,
        payload_sha256: expected_sha,
        payload_bytes: if canonical_only { 0 } else { payload_len },
        outer_sha256: unwrapped.outer_sha256,
        outer_bytes: unwrapped.outer_bytes,
        inner_name: unwrapped.inner_name,
        aura_bytes: aura_bytes.len() as u64,
        exceptions,
        verified: !opts.no_verify,
    };
    Ok((aura_bytes, report))
}

/// Revert an `.aura` file containing a `source.revert` attachment back to its byte-exact original
/// payload (or `--to parquet|vortex` for columnar targets) and verify its SHA-256.
pub fn revert_file(
    input: impl AsRef<Path>,
    output: impl AsRef<Path>,
    opts: &RevertOptions,
) -> Result<RevertReport> {
    let input = input.as_ref();
    let output = output.as_ref();
    refuse_itself(input, output)?;
    let file = File::open(input)?;
    let temp = TempFile::beside(output);
    #[cfg(feature = "parquet")]
    if opts.target_format.as_deref().is_some_and(is_parquet_target) {
        let file = file.spill_beside(output)?;
        let _limit = ThreadLimit::new(opts.threads);
        let threads = thread_count(opts.threads);
        let write_err = |e| Error::io("cannot write", output, e);
        let mut out = fs::File::create(&temp.tmp).map_err(write_err)?;
        let expected = parquet_io::write_parquet(&file, &mut out, opts, threads)?;
        let len = out.metadata().map_err(write_err)?.len();
        let report = parquet_io::verify_parquet(temp.tmp.as_path(), len, expected, opts, threads)
            .map_err(|e| temp.name_target(e))?;
        temp.land()?;
        return Ok(report);
    }
    let (bytes, report) = revert_from_file(&file, opts)?;
    fs::write(&temp.tmp, &bytes).map_err(|e| Error::io("cannot write", output, e))?;
    temp.land()?;
    Ok(report)
}

/// What [`check_file`] found out about a file that passed.
#[derive(Debug, Clone)]
pub struct CheckReport {
    /// Source format the file restores.
    pub source_kind: SourceKind,
    /// The hash recorded when the file was ported, which what was restored has: the SHA-256 of the source's payload,
    /// or for [`SourceKind::Columnar`] the hash of the table's content.
    pub sha256: [u8; 32],
    /// Rows of the table (parent rows, where there are child rows).
    pub rows: u64,
    /// Whether what a revert gives back is the source's payload byte for byte. `false` for [`SourceKind::Columnar`]: a
    /// Parquet file with the same table.
    pub byte_exact: bool,
    /// Whether the source that the file was held against is byte for byte the one that was ported (`None` without
    /// one). A Parquet file with other bytes passes when it has the same table.
    pub same_file: Option<bool>,
}

/// Restore the source of a ported file without writing it anywhere, and hold what was restored to the hash recorded in
/// the file and, when `source` is given, to that file. An `Ok` says that nothing differs:
///
/// - CSV, JSON, DBN and Arrow IPC sources: the restored payload has the recorded SHA-256, and is byte for byte the
///   payload of `source` (of a `.gz`, `.zst` or `.zip` source: what is inside).
/// - Parquet sources: the table was decoded, written as Parquet and read back in memory, and has the recorded hash, the
///   source's Arrow schema, and its metadata keys where the source has them; with `source` every value, null, list and
///   row in its order is the same there, floats bit for bit. The bytes of the Parquet file (its codec, encodings, pages,
///   row groups, statistics and writer's name) are not kept by a port and not compared.
///
/// A Parquet source and the `.aura` file are each read once, front to back (a file with a recipe of version 1 a
/// second time, column by column), in memory bounded by the source's row groups and the file's blocks. The other kinds
/// are held in memory.
pub fn check_file(
    input: impl AsRef<Path>,
    source: Option<&Path>,
    threads: usize,
) -> Result<CheckReport> {
    let input = input.as_ref();
    let file = File::open(input)?;
    let att = file.read_attachment(REVERT_ATTACHMENT_NAME).map_err(|e| {
        Error::custom(format!(
            "cannot read '{REVERT_ATTACHMENT_NAME}' attachment: {e}"
        ))
    })?;
    let env = RevertEnvelope::decode(&att)?;
    if env.source_kind == SourceKind::Columnar {
        #[cfg(feature = "parquet")]
        {
            let _limit = ThreadLimit::new(threads);
            let found = parquet_io::check(&file, source, thread_count(threads))?;
            return Ok(CheckReport {
                source_kind: env.source_kind,
                sha256: found.hash,
                rows: found.rows,
                byte_exact: false,
                same_file: source.map(|_| found.same_file),
            });
        }
        #[cfg(not(feature = "parquet"))]
        return Err(Error::custom(
            "checking a file ported from Parquet in the Rust binary requires building with `--features parquet`",
        ));
    }
    let opts = RevertOptions {
        threads,
        ..Default::default()
    };
    let (payload, report) = revert_from_file(&file, &opts)?;
    let same_file = match source {
        None => None,
        Some(path) => {
            let raw = fs::read(path).map_err(|e| Error::io("cannot read", path, e))?;
            let entry = env.inner_name.as_deref();
            let entry = entry.filter(|_| env.outer_kind == OuterKind::Zip);
            let (of_source, src_payload) = unwrap_outer(&raw, path.to_str(), entry)?;
            if src_payload.as_ref() != payload.as_slice() {
                let same = src_payload.iter().zip(&payload);
                let same = same.take_while(|(a, b)| a == b).count();
                return Err(Error::custom(format!(
                    "the restored payload ({} bytes) is not that of the source ({} bytes): byte {same} differs \
                     (counted from 0)",
                    payload.len(),
                    src_payload.len()
                )));
            }
            Some(of_source.outer_sha256 == env.outer_sha256)
        }
    };
    Ok(CheckReport {
        source_kind: env.source_kind,
        sha256: report.sha256,
        rows: file.parent_rows() as u64,
        byte_exact: true,
        same_file,
    })
}

fn is_parquet_target(target: &str) -> bool {
    target.eq_ignore_ascii_case("parquet") || target.eq_ignore_ascii_case("tparquet")
}

/// Revert an in-memory `.aura` byte slice and verify its SHA-256.
pub fn revert_bytes(aura_bytes: &[u8], opts: &RevertOptions) -> Result<(Vec<u8>, RevertReport)> {
    File::with_bytes(aura_bytes, |file| revert_from_file(file, opts))
}

pub(crate) fn revert_from_file(
    file: &File,
    opts: &RevertOptions,
) -> Result<(Vec<u8>, RevertReport)> {
    let _limit = ThreadLimit::new(opts.threads);
    if let Some(ref target) = opts.target_format {
        let t = target.to_ascii_lowercase();
        if is_parquet_target(target) {
            #[cfg(feature = "parquet")]
            {
                let threads = thread_count(opts.threads);
                let mut out = Vec::new();
                let expected = parquet_io::write_parquet(file, &mut out, opts, threads)?;
                let out = bytes::Bytes::from(out);
                let len = out.len() as u64;
                let report = parquet_io::verify_parquet(&out, len, expected, opts, threads)?;
                return Ok((Vec::from(out), report));
            }
            #[cfg(not(feature = "parquet"))]
            {
                return Err(Error::custom(
                    "`aura revert --to parquet` in the Rust binary requires building with \
                     `--features parquet`, or use `aura.revert(..., to='parquet')` in Python",
                ));
            }
        }
        if t == "vortex" {
            return Err(Error::custom(
                "`aura revert --to vortex` requires Python with the `vortex` package (`aura.revert(..., to='vortex')`)",
            ));
        }
        return Err(Error::custom(format!(
            "unsupported revert target '{target}' (expected parquet or vortex)"
        )));
    }

    let raw_att = file.read_attachment(REVERT_ATTACHMENT_NAME).map_err(|e| {
        Error::custom(format!(
            "cannot read '{REVERT_ATTACHMENT_NAME}' attachment: {e}"
        ))
    })?;
    let env = RevertEnvelope::decode(&raw_att)?;
    if env.canonical_only {
        return Err(Error::custom(
            "this file was ported from a columnar format (Parquet/Vortex); pass `--to parquet` or `--to vortex`",
        ));
    }

    let rebuilt = match env.source_kind {
        SourceKind::Csv => csv::revert_csv(file, &env)?,
        SourceKind::JsonFlat => json::revert_json_flat(file, &env)?,
        SourceKind::JsonBook => json::revert_json_book(file, &env)?,
        SourceKind::Dbn => dbn::revert_dbn(file, &env)?,
        SourceKind::ArrowIpc => arrow_ipc::revert_arrow_ipc(file, &env)?,
        SourceKind::Columnar => {
            return Err(Error::custom(
                "pass `--to parquet` or `--to vortex` to revert a columnar source",
            ))
        }
    };

    let got_sha = sha256_bytes(&rebuilt);
    if opts.verify && (got_sha != env.payload_sha256 || (rebuilt.len() as u64) != env.payload_bytes)
    {
        return Err(Error::custom(format!(
            "SHA-256 verification failed on revert: expected {} ({} bytes), got {} ({} bytes)",
            hex_sha256(&env.payload_sha256),
            env.payload_bytes,
            hex_sha256(&got_sha),
            rebuilt.len()
        )));
    }

    let report = RevertReport {
        source_kind: env.source_kind,
        outer_kind: env.outer_kind,
        sha256: got_sha,
        bytes_written: rebuilt.len() as u64,
        outer_sha256: env.outer_sha256,
        inner_name: env.inner_name,
        verified: got_sha == env.payload_sha256 && (rebuilt.len() as u64) == env.payload_bytes,
    };
    Ok((rebuilt, report))
}

/// Helper to build a finished `.aura` byte buffer from a `Batch`, `RevertEnvelope`, and options.
pub(crate) fn write_aura_with_revert(
    batch: &crate::batch::Batch,
    kind_label: &str,
    env: &RevertEnvelope,
    opts: &PortOptions,
) -> Result<Vec<u8>> {
    let mut w = Writer::open_memory(&opts.write)?;
    apply_source_meta(&mut w, kind_label, env)?;
    w.write_batch(batch)?;
    let att_bytes = env.encode();
    w.add_attachment(REVERT_ATTACHMENT_NAME, AttachmentCodec::Auto, &att_bytes)?;
    w.finish_into_vec()
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Two calls in one process shared a name when their targets differed in the extension only
    #[test]
    fn temporary_files_have_names_of_their_own() {
        let targets = ["out/x.parquet", "out/x.csv", "out/x.csv"].map(Path::new);
        let names = targets.map(|t| TempFile::beside(t).tmp.clone());
        assert!(names[0] != names[1] && names[1] != names[2]);
        assert!(names.iter().all(|n| n.parent() == Some(Path::new("out"))));
    }
}
