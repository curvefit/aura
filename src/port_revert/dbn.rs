//! Tier 2 Raw DBN (Databento Binary Encoding v1/v2/v3) port + byte-exact SHA-256 revert.
//!
//! Supports Trades/MBP-0 (48 B), MBO (56 B), MBP-1/TBBO (80 B), MBP-10 (368 B), OHLCV (56 B),
//! optional trailing `ts_out` (8 B), and any other/mixed DBN record type via generic binary
//! storage + sparse record exceptions.

use crate::batch::{Batch, Column};
use crate::error::{Error, Result};
use crate::read::File;

use super::{
    read_bytes, read_u8, read_uv, write_aura_with_revert, write_bytes, write_uv, PortOptions,
    RevertEnvelope, SourceKind, Unwrapped, SRVT_V1,
};

const DBN_LAYOUT_TRADES: u8 = 1; // rtype 0x00, 48 bytes (+8 if ts_out)
const DBN_LAYOUT_MBO: u8 = 2; // rtype 0xA0, 56 bytes (+8 if ts_out)
const DBN_LAYOUT_MBP1: u8 = 3; // rtype 0x01, 80 bytes (+8 if ts_out)
const DBN_LAYOUT_MBP10: u8 = 4; // rtype 0x0A, 368 bytes (+8 if ts_out)
const DBN_LAYOUT_OHLCV: u8 = 5; // rtype 0x20..0x24, 56 bytes (+8 if ts_out)
const DBN_LAYOUT_GENERIC: u8 = 6; // arbitrary homogeneous or mixed DBN records

fn rd_u16(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes([b[off], b[off + 1]])
}
fn rd_u32(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}
fn rd_i32(b: &[u8], off: usize) -> i32 {
    i32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}
fn rd_i64(b: &[u8], off: usize) -> i64 {
    i64::from_le_bytes([
        b[off],
        b[off + 1],
        b[off + 2],
        b[off + 3],
        b[off + 4],
        b[off + 5],
        b[off + 6],
        b[off + 7],
    ])
}

fn wr_u16(out: &mut Vec<u8>, v: u16) {
    out.extend_from_slice(&v.to_le_bytes());
}
fn wr_u32(out: &mut Vec<u8>, v: u32) {
    out.extend_from_slice(&v.to_le_bytes());
}
fn wr_i32(out: &mut Vec<u8>, v: i32) {
    out.extend_from_slice(&v.to_le_bytes());
}
fn wr_i64(out: &mut Vec<u8>, v: i64) {
    out.extend_from_slice(&v.to_le_bytes());
}

fn classify_record(rtype: u8, rec_len: usize) -> (u8, bool) {
    match (rtype, rec_len) {
        (0x00, 48) => (DBN_LAYOUT_TRADES, false),
        (0x00, 56) => (DBN_LAYOUT_TRADES, true),
        (0xA0, 56) => (DBN_LAYOUT_MBO, false),
        (0xA0, 64) => (DBN_LAYOUT_MBO, true),
        (0x01, 80) => (DBN_LAYOUT_MBP1, false),
        (0x01, 88) => (DBN_LAYOUT_MBP1, true),
        (0x0A, 368) => (DBN_LAYOUT_MBP10, false),
        (0x0A, 376) => (DBN_LAYOUT_MBP10, true),
        (0x20..=0x24, 56) => (DBN_LAYOUT_OHLCV, false),
        (0x20..=0x24, 64) => (DBN_LAYOUT_OHLCV, true),
        _ => (DBN_LAYOUT_GENERIC, false),
    }
}

fn expected_rec_len(layout: u8, has_ts_out: bool) -> usize {
    let base = match layout {
        DBN_LAYOUT_TRADES => 48,
        DBN_LAYOUT_MBO => 56,
        DBN_LAYOUT_MBP1 => 80,
        DBN_LAYOUT_MBP10 => 368,
        DBN_LAYOUT_OHLCV => 56,
        _ => 0,
    };
    if base == 0 {
        0
    } else {
        base + if has_ts_out { 8 } else { 0 }
    }
}

pub(crate) fn port_dbn(
    payload: &[u8],
    payload_sha: [u8; 32],
    unwrapped: &Unwrapped,
    opts: &PortOptions,
) -> Result<(Vec<u8>, usize)> {
    if payload.len() < 8 || &payload[..3] != b"DBN" {
        return Err(Error::custom(
            "not a valid raw DBN file (missing 'DBN' magic)",
        ));
    }
    let meta_len = rd_u32(payload, 4) as usize;
    let hdr_end = 8usize
        .checked_add(meta_len)
        .ok_or_else(|| Error::custom("DBN metadata length overflow"))?;
    if hdr_end > payload.len() {
        return Err(Error::custom("DBN file truncated inside metadata header"));
    }
    let dbn_header = &payload[..hdr_end];

    // Walk all DBN records starting at hdr_end.
    let mut records: Vec<&[u8]> = Vec::new();
    let mut pos = hdr_end;
    while pos < payload.len() {
        if pos + 16 > payload.len() {
            return Err(Error::custom("DBN file truncated inside record header"));
        }
        let words = payload[pos] as usize;
        let rlen = words * 4;
        if rlen < 16 || pos + rlen > payload.len() {
            return Err(Error::custom(format!(
                "invalid DBN record length {rlen} at byte offset {pos}"
            )));
        }
        records.push(&payload[pos..pos + rlen]);
        pos += rlen;
    }

    if records.is_empty() {
        return Err(Error::custom("DBN file contains zero records"));
    }

    let first = records[0];
    let default_len_words = first[0];
    let default_rtype = first[1];
    let (layout, has_ts_out) = classify_record(default_rtype, first.len());
    let exp_len = expected_rec_len(layout, has_ts_out);
    let n = records.len();

    let mut ts_event = Vec::with_capacity(n);
    let mut rtype_col = Vec::with_capacity(n);
    let mut publisher_id = Vec::with_capacity(n);
    let mut instrument_id = Vec::with_capacity(n);
    let mut ts_out = if has_ts_out {
        Vec::with_capacity(n)
    } else {
        Vec::new()
    };

    let mut rec_exc: Vec<(usize, &[u8])> = Vec::new();
    let mut batch_cols: Vec<(String, Column)> = Vec::new();

    match layout {
        DBN_LAYOUT_TRADES => {
            let (mut price, mut size, mut action, mut side, mut flags, mut depth) = (
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
            );
            let (mut ts_recv, mut ts_in_delta, mut sequence) = (
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
            );
            for (i, &rec) in records.iter().enumerate() {
                if rec.len() != exp_len || rec[1] != default_rtype {
                    rec_exc.push((i, rec));
                    ts_event.push(rd_i64(rec, 8));
                    rtype_col.push(rec[1] as i64);
                    publisher_id.push(rd_u16(rec, 2) as i64);
                    instrument_id.push(rd_u32(rec, 4) as i64);
                    price.push(0);
                    size.push(0);
                    action.push(0);
                    side.push(0);
                    flags.push(0);
                    depth.push(0);
                    ts_recv.push(0);
                    ts_in_delta.push(0);
                    sequence.push(0);
                    if has_ts_out {
                        ts_out.push(0);
                    }
                    continue;
                }
                rtype_col.push(rec[1] as i64);
                publisher_id.push(rd_u16(rec, 2) as i64);
                instrument_id.push(rd_u32(rec, 4) as i64);
                ts_event.push(rd_i64(rec, 8));
                price.push(rd_i64(rec, 16));
                size.push(rd_u32(rec, 24) as i64);
                action.push(rec[28] as i64);
                side.push(rec[29] as i64);
                flags.push(rec[30] as i64);
                depth.push(rec[31] as i64);
                ts_recv.push(rd_i64(rec, 32));
                ts_in_delta.push(rd_i32(rec, 40) as i64);
                sequence.push(rd_u32(rec, 44) as i64);
                if has_ts_out {
                    ts_out.push(rd_i64(rec, 48));
                }
            }
            batch_cols.extend([
                ("ts_event".into(), Column::Int64(ts_event)),
                ("rtype".into(), Column::Int64(rtype_col)),
                ("publisher_id".into(), Column::Int64(publisher_id)),
                ("instrument_id".into(), Column::Int64(instrument_id)),
                ("price".into(), Column::Int64(price)),
                ("size".into(), Column::Int64(size)),
                ("action".into(), Column::Int64(action)),
                ("side".into(), Column::Int64(side)),
                ("flags".into(), Column::Int64(flags)),
                ("depth".into(), Column::Int64(depth)),
                ("ts_recv".into(), Column::Int64(ts_recv)),
                ("ts_in_delta".into(), Column::Int64(ts_in_delta)),
                ("sequence".into(), Column::Int64(sequence)),
            ]);
            if has_ts_out {
                batch_cols.push(("ts_out".into(), Column::Int64(ts_out)));
            }
        }
        DBN_LAYOUT_MBO => {
            let (
                mut order_id,
                mut price,
                mut size,
                mut flags,
                mut channel_id,
                mut action,
                mut side,
            ) = (
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
            );
            let (mut ts_recv, mut ts_in_delta, mut sequence) = (
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
            );
            for (i, &rec) in records.iter().enumerate() {
                if rec.len() != exp_len || rec[1] != default_rtype {
                    rec_exc.push((i, rec));
                    ts_event.push(rd_i64(rec, 8));
                    rtype_col.push(rec[1] as i64);
                    publisher_id.push(rd_u16(rec, 2) as i64);
                    instrument_id.push(rd_u32(rec, 4) as i64);
                    order_id.push(0);
                    price.push(0);
                    size.push(0);
                    flags.push(0);
                    channel_id.push(0);
                    action.push(0);
                    side.push(0);
                    ts_recv.push(0);
                    ts_in_delta.push(0);
                    sequence.push(0);
                    if has_ts_out {
                        ts_out.push(0);
                    }
                    continue;
                }
                rtype_col.push(rec[1] as i64);
                publisher_id.push(rd_u16(rec, 2) as i64);
                instrument_id.push(rd_u32(rec, 4) as i64);
                ts_event.push(rd_i64(rec, 8));
                order_id.push(rd_i64(rec, 16));
                price.push(rd_i64(rec, 24));
                size.push(rd_u32(rec, 32) as i64);
                flags.push(rec[36] as i64);
                channel_id.push(rec[37] as i64);
                action.push(rec[38] as i64);
                side.push(rec[39] as i64);
                ts_recv.push(rd_i64(rec, 40));
                ts_in_delta.push(rd_i32(rec, 48) as i64);
                sequence.push(rd_u32(rec, 52) as i64);
                if has_ts_out {
                    ts_out.push(rd_i64(rec, 56));
                }
            }
            batch_cols.extend([
                ("ts_event".into(), Column::Int64(ts_event)),
                ("rtype".into(), Column::Int64(rtype_col)),
                ("publisher_id".into(), Column::Int64(publisher_id)),
                ("instrument_id".into(), Column::Int64(instrument_id)),
                ("order_id".into(), Column::Int64(order_id)),
                ("price".into(), Column::Int64(price)),
                ("size".into(), Column::Int64(size)),
                ("flags".into(), Column::Int64(flags)),
                ("channel_id".into(), Column::Int64(channel_id)),
                ("action".into(), Column::Int64(action)),
                ("side".into(), Column::Int64(side)),
                ("ts_recv".into(), Column::Int64(ts_recv)),
                ("ts_in_delta".into(), Column::Int64(ts_in_delta)),
                ("sequence".into(), Column::Int64(sequence)),
            ]);
            if has_ts_out {
                batch_cols.push(("ts_out".into(), Column::Int64(ts_out)));
            }
        }
        DBN_LAYOUT_MBP1 | DBN_LAYOUT_MBP10 => {
            let nlevels = if layout == DBN_LAYOUT_MBP1 { 1 } else { 10 };
            let (mut price, mut size, mut action, mut side, mut flags, mut depth) = (
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
            );
            let (mut ts_recv, mut ts_in_delta, mut sequence) = (
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
            );
            let mut bpx: Vec<Vec<i64>> = (0..nlevels).map(|_| Vec::with_capacity(n)).collect();
            let mut apx: Vec<Vec<i64>> = (0..nlevels).map(|_| Vec::with_capacity(n)).collect();
            let mut bsz: Vec<Vec<i64>> = (0..nlevels).map(|_| Vec::with_capacity(n)).collect();
            let mut asz: Vec<Vec<i64>> = (0..nlevels).map(|_| Vec::with_capacity(n)).collect();
            let mut bct: Vec<Vec<i64>> = (0..nlevels).map(|_| Vec::with_capacity(n)).collect();
            let mut act: Vec<Vec<i64>> = (0..nlevels).map(|_| Vec::with_capacity(n)).collect();

            for (i, &rec) in records.iter().enumerate() {
                if rec.len() != exp_len || rec[1] != default_rtype {
                    rec_exc.push((i, rec));
                    ts_event.push(rd_i64(rec, 8));
                    rtype_col.push(rec[1] as i64);
                    publisher_id.push(rd_u16(rec, 2) as i64);
                    instrument_id.push(rd_u32(rec, 4) as i64);
                    price.push(0);
                    size.push(0);
                    action.push(0);
                    side.push(0);
                    flags.push(0);
                    depth.push(0);
                    ts_recv.push(0);
                    ts_in_delta.push(0);
                    sequence.push(0);
                    for l in 0..nlevels {
                        bpx[l].push(0);
                        apx[l].push(0);
                        bsz[l].push(0);
                        asz[l].push(0);
                        bct[l].push(0);
                        act[l].push(0);
                    }
                    if has_ts_out {
                        ts_out.push(0);
                    }
                    continue;
                }
                rtype_col.push(rec[1] as i64);
                publisher_id.push(rd_u16(rec, 2) as i64);
                instrument_id.push(rd_u32(rec, 4) as i64);
                ts_event.push(rd_i64(rec, 8));
                price.push(rd_i64(rec, 16));
                size.push(rd_u32(rec, 24) as i64);
                action.push(rec[28] as i64);
                side.push(rec[29] as i64);
                flags.push(rec[30] as i64);
                depth.push(rec[31] as i64);
                ts_recv.push(rd_i64(rec, 32));
                ts_in_delta.push(rd_i32(rec, 40) as i64);
                sequence.push(rd_u32(rec, 44) as i64);
                for l in 0..nlevels {
                    let lo = 48 + l * 32;
                    bpx[l].push(rd_i64(rec, lo));
                    apx[l].push(rd_i64(rec, lo + 8));
                    bsz[l].push(rd_u32(rec, lo + 16) as i64);
                    asz[l].push(rd_u32(rec, lo + 20) as i64);
                    bct[l].push(rd_u32(rec, lo + 24) as i64);
                    act[l].push(rd_u32(rec, lo + 28) as i64);
                }
                if has_ts_out {
                    ts_out.push(rd_i64(rec, 48 + nlevels * 32));
                }
            }
            batch_cols.extend([
                ("ts_event".into(), Column::Int64(ts_event)),
                ("rtype".into(), Column::Int64(rtype_col)),
                ("publisher_id".into(), Column::Int64(publisher_id)),
                ("instrument_id".into(), Column::Int64(instrument_id)),
                ("price".into(), Column::Int64(price)),
                ("size".into(), Column::Int64(size)),
                ("action".into(), Column::Int64(action)),
                ("side".into(), Column::Int64(side)),
                ("flags".into(), Column::Int64(flags)),
                ("depth".into(), Column::Int64(depth)),
                ("ts_recv".into(), Column::Int64(ts_recv)),
                ("ts_in_delta".into(), Column::Int64(ts_in_delta)),
                ("sequence".into(), Column::Int64(sequence)),
            ]);
            for l in 0..nlevels {
                batch_cols.push((
                    format!("bid_px_{l:02}"),
                    Column::Int64(std::mem::take(&mut bpx[l])),
                ));
                batch_cols.push((
                    format!("ask_px_{l:02}"),
                    Column::Int64(std::mem::take(&mut apx[l])),
                ));
                batch_cols.push((
                    format!("bid_sz_{l:02}"),
                    Column::Int64(std::mem::take(&mut bsz[l])),
                ));
                batch_cols.push((
                    format!("ask_sz_{l:02}"),
                    Column::Int64(std::mem::take(&mut asz[l])),
                ));
                batch_cols.push((
                    format!("bid_ct_{l:02}"),
                    Column::Int64(std::mem::take(&mut bct[l])),
                ));
                batch_cols.push((
                    format!("ask_ct_{l:02}"),
                    Column::Int64(std::mem::take(&mut act[l])),
                ));
            }
            if has_ts_out {
                batch_cols.push(("ts_out".into(), Column::Int64(ts_out)));
            }
        }
        DBN_LAYOUT_OHLCV => {
            let (mut open, mut high, mut low, mut close, mut volume) = (
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
                Vec::with_capacity(n),
            );
            for (i, &rec) in records.iter().enumerate() {
                if rec.len() != exp_len || rec[1] != default_rtype {
                    rec_exc.push((i, rec));
                    ts_event.push(rd_i64(rec, 8));
                    rtype_col.push(rec[1] as i64);
                    publisher_id.push(rd_u16(rec, 2) as i64);
                    instrument_id.push(rd_u32(rec, 4) as i64);
                    open.push(0);
                    high.push(0);
                    low.push(0);
                    close.push(0);
                    volume.push(0);
                    if has_ts_out {
                        ts_out.push(0);
                    }
                    continue;
                }
                rtype_col.push(rec[1] as i64);
                publisher_id.push(rd_u16(rec, 2) as i64);
                instrument_id.push(rd_u32(rec, 4) as i64);
                ts_event.push(rd_i64(rec, 8));
                open.push(rd_i64(rec, 16));
                high.push(rd_i64(rec, 24));
                low.push(rd_i64(rec, 32));
                close.push(rd_i64(rec, 40));
                volume.push(rd_i64(rec, 48));
                if has_ts_out {
                    ts_out.push(rd_i64(rec, 56));
                }
            }
            batch_cols.extend([
                ("ts_event".into(), Column::Int64(ts_event)),
                ("rtype".into(), Column::Int64(rtype_col)),
                ("publisher_id".into(), Column::Int64(publisher_id)),
                ("instrument_id".into(), Column::Int64(instrument_id)),
                ("open".into(), Column::Int64(open)),
                ("high".into(), Column::Int64(high)),
                ("low".into(), Column::Int64(low)),
                ("close".into(), Column::Int64(close)),
                ("volume".into(), Column::Int64(volume)),
            ]);
            if has_ts_out {
                batch_cols.push(("ts_out".into(), Column::Int64(ts_out)));
            }
        }
        _ => {
            // Generic DBN: header columns + raw body bytes column.
            let mut bodies: Vec<Vec<u8>> = Vec::with_capacity(n);
            let mut body_ids: Vec<i32> = Vec::with_capacity(n);
            let mut body_map: std::collections::HashMap<&[u8], i32> =
                std::collections::HashMap::new();
            for &rec in &records {
                rtype_col.push(rec[1] as i64);
                publisher_id.push(rd_u16(rec, 2) as i64);
                instrument_id.push(rd_u32(rec, 4) as i64);
                ts_event.push(rd_i64(rec, 8));
                let body = &rec[16..];
                let id = if let Some(&id) = body_map.get(body) {
                    id
                } else {
                    let id = bodies.len() as i32;
                    bodies.push(body.to_vec());
                    body_map.insert(body, id);
                    id
                };
                body_ids.push(id);
            }
            batch_cols.extend([
                ("ts_event".into(), Column::Int64(ts_event)),
                ("rtype".into(), Column::Int64(rtype_col)),
                ("publisher_id".into(), Column::Int64(publisher_id)),
                ("instrument_id".into(), Column::Int64(instrument_id)),
                (
                    "body".into(),
                    Column::Binary {
                        ids: body_ids,
                        dict: bodies,
                    },
                ),
            ]);
        }
    }

    let mut recipe = Vec::with_capacity(16 + dbn_header.len());
    recipe.push(layout);
    recipe.push(u8::from(has_ts_out));
    recipe.push(default_len_words);
    recipe.push(default_rtype);
    write_bytes(&mut recipe, dbn_header);

    let mut exc = Vec::new();
    write_uv(&mut exc, rec_exc.len() as u64);
    let mut prev_r = 0usize;
    for &(ri, raw) in &rec_exc {
        write_uv(&mut exc, (ri - prev_r) as u64);
        prev_r = ri;
        write_bytes(&mut exc, raw);
    }

    let batch = Batch::new(batch_cols)?;
    let env = RevertEnvelope {
        version: SRVT_V1,
        source_kind: SourceKind::Dbn,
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

    let aura_bytes = write_aura_with_revert(&batch, "dbn", &env, opts)?;
    Ok((aura_bytes, rec_exc.len()))
}

fn col_i64<'a>(batch: &'a Batch, name: &str) -> Result<&'a [i64]> {
    batch
        .column(name)
        .and_then(Column::as_i64)
        .ok_or_else(|| Error::custom(format!("DBN revert: missing int64 column '{name}'")))
}

pub(crate) fn revert_dbn(file: &File, env: &RevertEnvelope) -> Result<Vec<u8>> {
    let r = &env.recipe;
    let mut pos = 0usize;
    let layout = read_u8(r, &mut pos)?;
    let has_ts_out = read_u8(r, &mut pos)? != 0;
    let default_len_words = read_u8(r, &mut pos)?;
    let _default_rtype = read_u8(r, &mut pos)?;
    let dbn_header = read_bytes(r, &mut pos)?;

    let e = &env.exceptions;
    let mut epos = 0usize;
    let n_exc = read_uv(e, &mut epos)? as usize;
    let mut rec_exc: Vec<(usize, &[u8])> = Vec::with_capacity(n_exc);
    let mut cur_r = 0usize;
    for _ in 0..n_exc {
        cur_r += read_uv(e, &mut epos)? as usize;
        let raw = read_bytes(e, &mut epos)?;
        rec_exc.push((cur_r, raw));
    }

    let batch = file.query().finish()?;
    let n = batch.parent_rows();
    let ts_event = col_i64(&batch, "ts_event")?;
    let rtype = col_i64(&batch, "rtype")?;
    let publisher_id = col_i64(&batch, "publisher_id")?;
    let instrument_id = col_i64(&batch, "instrument_id")?;
    let ts_out = if has_ts_out {
        Some(col_i64(&batch, "ts_out")?)
    } else {
        None
    };

    let mut out = Vec::with_capacity(env.payload_bytes as usize);
    out.extend_from_slice(dbn_header);

    let mut ei = 0usize;
    match layout {
        DBN_LAYOUT_TRADES => {
            let price = col_i64(&batch, "price")?;
            let size = col_i64(&batch, "size")?;
            let action = col_i64(&batch, "action")?;
            let side = col_i64(&batch, "side")?;
            let flags = col_i64(&batch, "flags")?;
            let depth = col_i64(&batch, "depth")?;
            let ts_recv = col_i64(&batch, "ts_recv")?;
            let ts_in_delta = col_i64(&batch, "ts_in_delta")?;
            let sequence = col_i64(&batch, "sequence")?;
            for i in 0..n {
                if ei < rec_exc.len() && rec_exc[ei].0 == i {
                    out.extend_from_slice(rec_exc[ei].1);
                    ei += 1;
                    continue;
                }
                out.push(default_len_words);
                out.push(rtype[i] as u8);
                wr_u16(&mut out, publisher_id[i] as u16);
                wr_u32(&mut out, instrument_id[i] as u32);
                wr_i64(&mut out, ts_event[i]);
                wr_i64(&mut out, price[i]);
                wr_u32(&mut out, size[i] as u32);
                out.push(action[i] as u8);
                out.push(side[i] as u8);
                out.push(flags[i] as u8);
                out.push(depth[i] as u8);
                wr_i64(&mut out, ts_recv[i]);
                wr_i32(&mut out, ts_in_delta[i] as i32);
                wr_u32(&mut out, sequence[i] as u32);
                if let Some(t) = ts_out {
                    wr_i64(&mut out, t[i]);
                }
            }
        }
        DBN_LAYOUT_MBO => {
            let order_id = col_i64(&batch, "order_id")?;
            let price = col_i64(&batch, "price")?;
            let size = col_i64(&batch, "size")?;
            let flags = col_i64(&batch, "flags")?;
            let channel_id = col_i64(&batch, "channel_id")?;
            let action = col_i64(&batch, "action")?;
            let side = col_i64(&batch, "side")?;
            let ts_recv = col_i64(&batch, "ts_recv")?;
            let ts_in_delta = col_i64(&batch, "ts_in_delta")?;
            let sequence = col_i64(&batch, "sequence")?;
            for i in 0..n {
                if ei < rec_exc.len() && rec_exc[ei].0 == i {
                    out.extend_from_slice(rec_exc[ei].1);
                    ei += 1;
                    continue;
                }
                out.push(default_len_words);
                out.push(rtype[i] as u8);
                wr_u16(&mut out, publisher_id[i] as u16);
                wr_u32(&mut out, instrument_id[i] as u32);
                wr_i64(&mut out, ts_event[i]);
                wr_i64(&mut out, order_id[i]);
                wr_i64(&mut out, price[i]);
                wr_u32(&mut out, size[i] as u32);
                out.push(flags[i] as u8);
                out.push(channel_id[i] as u8);
                out.push(action[i] as u8);
                out.push(side[i] as u8);
                wr_i64(&mut out, ts_recv[i]);
                wr_i32(&mut out, ts_in_delta[i] as i32);
                wr_u32(&mut out, sequence[i] as u32);
                if let Some(t) = ts_out {
                    wr_i64(&mut out, t[i]);
                }
            }
        }
        DBN_LAYOUT_MBP1 | DBN_LAYOUT_MBP10 => {
            let nlevels = if layout == DBN_LAYOUT_MBP1 { 1 } else { 10 };
            let price = col_i64(&batch, "price")?;
            let size = col_i64(&batch, "size")?;
            let action = col_i64(&batch, "action")?;
            let side = col_i64(&batch, "side")?;
            let flags = col_i64(&batch, "flags")?;
            let depth = col_i64(&batch, "depth")?;
            let ts_recv = col_i64(&batch, "ts_recv")?;
            let ts_in_delta = col_i64(&batch, "ts_in_delta")?;
            let sequence = col_i64(&batch, "sequence")?;
            let mut bpx = Vec::with_capacity(nlevels);
            let mut apx = Vec::with_capacity(nlevels);
            let mut bsz = Vec::with_capacity(nlevels);
            let mut asz = Vec::with_capacity(nlevels);
            let mut bct = Vec::with_capacity(nlevels);
            let mut act = Vec::with_capacity(nlevels);
            for l in 0..nlevels {
                bpx.push(col_i64(&batch, &format!("bid_px_{l:02}"))?);
                apx.push(col_i64(&batch, &format!("ask_px_{l:02}"))?);
                bsz.push(col_i64(&batch, &format!("bid_sz_{l:02}"))?);
                asz.push(col_i64(&batch, &format!("ask_sz_{l:02}"))?);
                bct.push(col_i64(&batch, &format!("bid_ct_{l:02}"))?);
                act.push(col_i64(&batch, &format!("ask_ct_{l:02}"))?);
            }
            for i in 0..n {
                if ei < rec_exc.len() && rec_exc[ei].0 == i {
                    out.extend_from_slice(rec_exc[ei].1);
                    ei += 1;
                    continue;
                }
                out.push(default_len_words);
                out.push(rtype[i] as u8);
                wr_u16(&mut out, publisher_id[i] as u16);
                wr_u32(&mut out, instrument_id[i] as u32);
                wr_i64(&mut out, ts_event[i]);
                wr_i64(&mut out, price[i]);
                wr_u32(&mut out, size[i] as u32);
                out.push(action[i] as u8);
                out.push(side[i] as u8);
                out.push(flags[i] as u8);
                out.push(depth[i] as u8);
                wr_i64(&mut out, ts_recv[i]);
                wr_i32(&mut out, ts_in_delta[i] as i32);
                wr_u32(&mut out, sequence[i] as u32);
                for l in 0..nlevels {
                    wr_i64(&mut out, bpx[l][i]);
                    wr_i64(&mut out, apx[l][i]);
                    wr_u32(&mut out, bsz[l][i] as u32);
                    wr_u32(&mut out, asz[l][i] as u32);
                    wr_u32(&mut out, bct[l][i] as u32);
                    wr_u32(&mut out, act[l][i] as u32);
                }
                if let Some(t) = ts_out {
                    wr_i64(&mut out, t[i]);
                }
            }
        }
        DBN_LAYOUT_OHLCV => {
            let open = col_i64(&batch, "open")?;
            let high = col_i64(&batch, "high")?;
            let low = col_i64(&batch, "low")?;
            let close = col_i64(&batch, "close")?;
            let volume = col_i64(&batch, "volume")?;
            for i in 0..n {
                if ei < rec_exc.len() && rec_exc[ei].0 == i {
                    out.extend_from_slice(rec_exc[ei].1);
                    ei += 1;
                    continue;
                }
                out.push(default_len_words);
                out.push(rtype[i] as u8);
                wr_u16(&mut out, publisher_id[i] as u16);
                wr_u32(&mut out, instrument_id[i] as u32);
                wr_i64(&mut out, ts_event[i]);
                wr_i64(&mut out, open[i]);
                wr_i64(&mut out, high[i]);
                wr_i64(&mut out, low[i]);
                wr_i64(&mut out, close[i]);
                wr_i64(&mut out, volume[i]);
                if let Some(t) = ts_out {
                    wr_i64(&mut out, t[i]);
                }
            }
        }
        DBN_LAYOUT_GENERIC => {
            let body_col = batch
                .column("body")
                .ok_or_else(|| Error::custom("DBN revert: missing 'body' column"))?;
            for i in 0..n {
                if ei < rec_exc.len() && rec_exc[ei].0 == i {
                    out.extend_from_slice(rec_exc[ei].1);
                    ei += 1;
                    continue;
                }
                let b = body_col
                    .bytes_at(i)
                    .ok_or_else(|| Error::custom("DBN revert: invalid 'body' column"))?;
                let words = ((16 + b.len()) / 4) as u8;
                out.push(words);
                out.push(rtype[i] as u8);
                wr_u16(&mut out, publisher_id[i] as u16);
                wr_u32(&mut out, instrument_id[i] as u32);
                wr_i64(&mut out, ts_event[i]);
                out.extend_from_slice(b);
            }
        }
        other => {
            return Err(Error::custom(format!(
                "unsupported DBN layout code {other} in source.revert"
            )))
        }
    }

    Ok(out)
}
