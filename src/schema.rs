use std::ffi::{CStr, CString};
use std::os::raw::c_char;

use crate::error::{Error, Result};
use crate::ffi;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Axis {
    Parent = 0,
    Child = 1,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Profile {
    Fast = 0,
    Default = 1,
    Small = 2,
}

/// Plain-English column definition for streaming or custom schemas.
#[derive(Debug, Clone)]
pub struct Col {
    pub name: String,
    pub axis: Axis,
    pub phys_kind: u8,
    pub scale: u8,
    pub flags: u8,
    pub pred_op: u8,
    pub ref_a: Option<u8>,
    pub ref_b: Option<u8>,
    pub ctx_mode: u8,
    pub ctx_slot: Option<u8>,
    pub cond_slot: Option<u8>,
    pub domain: u8,
}

impl Col {
    pub(crate) fn base(name: &str, phys_kind: u8, scale: u8, domain: u8) -> Self {
        Self {
            name: name.to_string(),
            axis: Axis::Parent,
            phys_kind,
            scale,
            flags: 0,
            pred_op: ffi::AURA_OP_AUTO,
            ref_a: None,
            ref_b: None,
            ctx_mode: ffi::AURA_CTX_AUTO,
            ctx_slot: None,
            cond_slot: None,
            domain,
        }
    }

    pub fn timestamp(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 1);
        c.pred_op = ffi::AURA_OP_STEP;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    pub fn grid_timestamp(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 1);
        c.pred_op = ffi::AURA_OP_GRID;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    pub fn side(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_BOOL, 0, 0)
    }

    pub fn flag(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_BOOL, 0, 0)
    }

    pub fn price(name: &str, decimals: u8) -> Self {
        Self::base(name, ffi::AURA_KIND_INT64, decimals, 2)
    }

    pub fn qty(name: &str, decimals: u8) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, decimals, 3);
        c.flags |= ffi::AURA_SF_UNSIGNED;
        c
    }

    pub fn count(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 5);
        c.flags |= ffi::AURA_SF_UNSIGNED;
        c
    }

    pub fn seq(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_INT64, 0, 4);
        c.pred_op = ffi::AURA_OP_STEP;
        c
    }

    pub fn int(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_INT64, 0, 0)
    }

    pub fn float(name: &str, decimals: u8) -> Self {
        Self::base(name, ffi::AURA_KIND_FLOAT64, decimals, 0)
    }

    pub fn float_raw(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_FLOAT64, 255, 0)
    }

    pub fn uuid(name: &str) -> Self {
        let mut c = Self::base(name, ffi::AURA_KIND_BYTES16, 0, 0);
        c.pred_op = ffi::AURA_OP_RAW;
        c.ctx_mode = ffi::AURA_CTX_NONE;
        c
    }

    pub fn string(name: &str) -> Self {
        Self::base(name, ffi::AURA_KIND_STR, 0, 0)
    }

    pub fn child(mut self) -> Self {
        self.axis = Axis::Child;
        self
    }

    pub fn nullable(mut self) -> Self {
        self.flags |= ffi::AURA_SF_NULLABLE;
        self
    }

    pub fn snapshot_flag(mut self) -> Self {
        self.flags |= ffi::AURA_SF_SNAP_CLEAR;
        self
    }
}

/// Logical & physical schema (can be built from presets, custom `Col`s, or inferred automatically).
#[derive(Clone)]
pub struct Schema {
    pub(crate) raw: ffi::AuraSchema,
}

impl Schema {
    pub fn new(cols: impl IntoIterator<Item = Col>) -> Result<Self> {
        let mut raw = unsafe {
            let mut s = std::mem::zeroed::<ffi::AuraSchema>();
            ffi::aura_schema_init(&mut s);
            s
        };
        for c in cols {
            let cname =
                CString::new(c.name.as_str()).map_err(|_| Error::custom("invalid column name"))?;
            let idx = unsafe {
                ffi::aura_schema_add_slot(
                    &mut raw,
                    cname.as_ptr(),
                    c.phys_kind,
                    c.axis as u8,
                    c.scale,
                    c.flags,
                    c.pred_op,
                    c.ref_a.unwrap_or(0xFF),
                    c.ref_b.unwrap_or(0xFF),
                    c.ctx_mode,
                    c.ctx_slot.unwrap_or(0xFF),
                )
            };
            if idx < 0 {
                return Err(Error::from_code(idx));
            }
            let u = idx as usize;
            raw.slots[u].cond_slot = c.cond_slot.unwrap_or(0xFF);
            raw.slots[u].unit_domain = c.domain;
            if raw.ts_slot < 0 && c.axis == Axis::Parent && c.domain == 1 {
                raw.ts_slot = idx as i16;
            }
        }
        Ok(Self { raw })
    }

    pub fn with_groups(mut self, groups: &[(&str, i8)]) -> Result<Self> {
        if groups.len() > ffi::AURA_MAX_GROUPS {
            return Err(Error::custom("too many child groups"));
        }
        self.raw.num_groups = groups.len() as u8;
        for (i, (name, dir)) in groups.iter().enumerate() {
            let bytes = name.as_bytes();
            if bytes.is_empty() || bytes.len() >= ffi::AURA_MAX_NAME {
                return Err(Error::custom("invalid group name"));
            }
            for (j, &b) in bytes.iter().enumerate() {
                self.raw.group_names[i][j] = b as c_char;
            }
            self.raw.group_dirs[i] = *dir;
        }
        Ok(self)
    }

    pub fn with_block_size(mut self, rows: u32) -> Self {
        self.raw.block_target = rows;
        self
    }

    pub fn with_profile(mut self, profile: Profile) -> Self {
        self.raw.profile = profile as u8;
        self
    }

    /// Standard Trades preset (`ts`, `side`, `price`, `qty`, optional `seq`).
    pub fn trades(price_decimals: u8, qty_decimals: u8, with_seq: bool) -> Result<Self> {
        let mut s = Self::new([
            Col::timestamp("ts"),
            Col {
                pred_op: ffi::AURA_OP_FLIP,
                ctx_mode: ffi::AURA_CTX_DT6,
                ctx_slot: Some(0),
                ..Col::side("side")
            },
            Col {
                pred_op: ffi::AURA_OP_SIGNED_STEP,
                ref_a: Some(1),
                ctx_mode: ffi::AURA_CTX_DT_FLIP4,
                ctx_slot: Some(0),
                ..Col::price("price", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_RAW,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::qty("qty", qty_decimals)
            },
        ])?;
        if with_seq {
            let c = CString::new("seq").unwrap();
            let idx = unsafe {
                ffi::aura_schema_add_slot(
                    &mut s.raw,
                    c.as_ptr(),
                    ffi::AURA_KIND_INT64,
                    0,
                    0,
                    0,
                    ffi::AURA_OP_STEP,
                    0xFF,
                    0xFF,
                    ffi::AURA_CTX_DT6,
                    0,
                )
            };
            s.raw.slots[idx as usize].unit_domain = 4;
        }
        Ok(s)
    }

    /// Standard OHLCV Candles preset (`ts`, `open`, `close`, `high`, `low`, `volume`).
    pub fn candles(price_decimals: u8, qty_decimals: u8) -> Result<Self> {
        Self::new([
            Col::grid_timestamp("ts"),
            Col {
                pred_op: ffi::AURA_OP_STEP,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("open", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_DIFF,
                ref_a: Some(1),
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("close", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_CLAMP_HI,
                ref_a: Some(1),
                ref_b: Some(2),
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("high", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_CLAMP_LO,
                ref_a: Some(1),
                ref_b: Some(2),
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("low", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_RAW,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::qty("volume", qty_decimals)
            },
        ])
    }

    /// Standard Top-of-Book Quotes (BBO) preset (`ts`, `bid_px`, `ask_px`, `bid_qty`, `ask_qty`).
    pub fn quotes(price_decimals: u8, qty_decimals: u8) -> Result<Self> {
        Self::new([
            Col::timestamp("ts"),
            Col {
                pred_op: ffi::AURA_OP_STEP,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("bid_px", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_DIFF,
                ref_a: Some(1),
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::price("ask_px", price_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_RAW,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::qty("bid_qty", qty_decimals)
            },
            Col {
                pred_op: ffi::AURA_OP_RAW,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::qty("ask_qty", qty_decimals)
            },
        ])
    }

    /// Standard 2-Axis L2 Order Book preset (`ts`, `is_snapshot`, child `bids`/`asks`: `price`, `qty`).
    pub fn book(price_decimals: u8, qty_decimals: u8) -> Result<Self> {
        let mut s = Self::new([
            Col::timestamp("ts"),
            Col {
                pred_op: ffi::AURA_OP_FLIP,
                ctx_mode: ffi::AURA_CTX_NONE,
                ..Col::flag("is_snapshot").snapshot_flag()
            },
            Col {
                pred_op: ffi::AURA_OP_LADDER,
                ctx_mode: ffi::AURA_CTX_DEPTH8,
                ..Col::price("price", price_decimals).child()
            },
            Col {
                pred_op: ffi::AURA_OP_STATE,
                ref_a: Some(2),
                ctx_mode: ffi::AURA_CTX_DEPTH8,
                ..Col::qty("qty", qty_decimals).child()
            },
        ])?
        .with_groups(&[("bids", -1), ("asks", 1)])?;
        s.raw.key_mode = ffi::AURA_KEY_GROUP_PRICE;
        Ok(s)
    }

    pub fn num_slots(&self) -> usize {
        self.raw.num_slots as usize
    }

    pub fn num_groups(&self) -> usize {
        self.raw.num_groups as usize
    }

    pub fn slot_name(&self, idx: usize) -> &str {
        if idx >= self.num_slots() {
            return "";
        }
        unsafe {
            CStr::from_ptr(self.raw.slots[idx].name.as_ptr())
                .to_str()
                .unwrap_or("")
        }
    }

    pub fn raw(&self) -> &ffi::AuraSchema {
        &self.raw
    }
}
