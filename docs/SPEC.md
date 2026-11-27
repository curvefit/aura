# Aura Binary Format Specification (`.aura` v1)

Aura is a two-axis, causal-DAG and seeded-state columnar event format designed for sequential and hierarchical time-series data (trades, quotes, OHLCV bars, L2/L3 order books, and custom event schemas).

It separates **user ergonomics** (`write`, `read`, `scan`, plain-English column types, or zero-configuration `AUTO` discovery) from a compact physical representation co-designed around `VPSHUFB` (`_mm256_shuffle_epi8` / NEON `vtbl`), `VPCLMULQDQ`, and `TZCNT`/`BZHI`.

---

## 1. Design Principles

1. **Two Relational Axes (`Parent` and optional `Child`):**
   - **1-Axis (`Parent` only):** Flat event/bar tables (trades, quotes, OHLCV bars, metrics).
   - **2-Axis (`Parent -> Child` groups):** Hierarchical events where each parent row owns `n_g` child items in group `g` (e.g., 1 book message -> `n_bid` bids + `n_ask` asks, or 1 packet -> `k` order actions).
2. **Causal Column DAG (`deps_mask`):**
   - Each slot declares a total integer transform (`int64 -> int64` wrapping modulo $2^{64}$) referencing only earlier slots (`ref_a`, `ref_b`, `ctx_slot`, `cond_slot`).
   - Transitive dependencies fit in a single `uint64_t deps_mask` per slot. Projecting any subset of columns ORs their `deps_mask` bits in $O(1)$ and skips all other lanes via byte length.
3. **Seeded Block-Local Keyed State (`HT`):**
   - Every block (~65,536 rows/items) is 100% self-contained and parallelizable across CPU cores.
   - Stateful slots (`OP_STATE`) seed a per-block open-addressed hash table `HT[key -> (curr, prev)]` at block start (~2–4 KB compressed), eliminating block-boundary cold misses and enabling 1–3 ms point-in-time random access with materialized `depth=K` snapshots.
4. **Strict Two-Phase Decoupling Inside L2 Cache:**
   - **Phase 1 (Stateless SIMD Lane Unpack):** Residual lanes decode independently using `VPSHUFB` `15+1` hot/cold 32-way ANS (`L_SHUF32`), 64-item SIMD bitpacking (`L_PACK64`), `L_CONST`, `L_SPARSE`, or `L_BYTES16`.
   - **Phase 2 (Causal & Stateful Replay):** Residuals are reconstructed into caller buffers, views (`depth=K`), or reusable L2-resident `scan` batches.

---

## 2. Container Layout

```text
+-----------------------------------------------------------------------+
| Prefix (16 B): "AURA" | ver=1 | flags | num_slots(u16)                |
|                header_len(u32) | header_crc32(u32)                    |
+-----------------------------------------------------------------------+
| Header (header_len B):                                                |
|   block_target(uv) | num_groups(u8) | group_names[]                   |
|   ts_slot(i8) | key_mode(u8) | meta_count(uv) | meta_kv[]             |
|   Slot Descriptors [0 .. num_slots - 1]                               |
|   Per-slot String Dictionaries (for STR slots)                        |
+-----------------------------------------------------------------------+
| Block 0 | Block 1 | ... | Block B - 1                                 |
+-----------------------------------------------------------------------+
| Block Directory (at index_offset):                                    |
|   Per block: offset_delta(uv), byte_len(uv), parent_rows(uv),         |
|              child_rows(uv if 2-axis), min_ts(sv), ts_span(uv),       |
|              block_crc32(u32)                                         |
+-----------------------------------------------------------------------+
| Trailer (20 B): index_offset(u64) | num_blocks(u32)                   |
|                 index_crc32(u32) | "AIX1"(4 B)                        |
+-----------------------------------------------------------------------+
```

All multi-byte fixed fields are little-endian. Variable-length unsigned integers (`uv`) use LEB128; signed integers (`sv`) use zigzag + LEB128: `zz(x) = (x << 1) ^ (x >> 63)`.

---

## 3. Slot Descriptor

Each slot in `0 .. num_slots - 1` (`num_slots <= 64`) is encoded in the Header:

| Field | Type | Description |
|---|---|---|
| `name` | `uv` + UTF-8 | Column name |
| `phys_kind` | `u8` | `0=INT64`, `1=FLOAT64`, `2=BOOL`, `3=BYTES16`, `4=STR` |
| `axis` | `u8` | `0=Parent`, `1=Child` |
| `scale` | `u8` | Decimal scale $k \in [0, 18]$ ($10^{-k}$), or `255` for raw IEEE-754 bits |
| `slot_flags` | `u8` | `0x01=UNSIGNED`, `0x02=NULLABLE`, `0x04=OMIT_WHEN_ZERO`, `0x08=SHIFT_M1`, `0x10=SNAP_CLEAR` |
| `pred_op` | `u8` | Causal predictor opcode (`0..11`, below) |
| `ref_a` | `u8` | Reference slot A (`0xFF` if none; must be `< slot_idx`) |
| `ref_b` | `u8` | Reference slot B (`0xFF` if none; must be `< slot_idx`) |
| `ctx_mode` | `u8` | Structural context rule (`0..6`, below) |
| `ctx_slot` | `u8` | Context source slot (`0xFF` if none; must be `< slot_idx`) |
| `cond_slot` | `u8` | Condition slot for `OMIT_WHEN_ZERO` (`0xFF` if none; must be `< slot_idx`) |

### 3.1 Predictor Opcodes (`pred_op`)

All arithmetic uses 64-bit two's-complement wrapping (`wdiff(a, b) = (int64_t)((uint64_t)a - (uint64_t)b)`), guaranteeing lossless `int64 -> int64` invertibility on dirty inputs.

| Code | Name | Definition | Seeded? |
|---:|---|---|---|
| `0` | `RAW` | $r_i = x_i$ | No |
| `1` | `STEP` | $r_i = x_i - x_{i-1}$ | Row 0 |
| `2` | `GRID` | $r_i = x_i - 2x_{i-1} + x_{i-2}$ | Rows 0, 1 |
| `3` | `SIGNED_STEP` | $r_i = (x_i - x_{i-1}) \cdot (1 - 2s_i)$ where $s_i = (\text{ref\_a}_i \ne 0)$ | Row 0 |
| `4` | `FLIP` | $r_i = x_i \oplus x_{i-1}$ (`BOOL` $0/1$) | Row 0 |
| `5` | `DIFF` | $r_i = x_i - \text{ref\_a}_i$ | No |
| `6` | `DIFF_PREV` | $r_i = x_i - \text{ref\_a}_{i-1}$ ($i \ge 1$) | Row 0 |
| `7` | `CLAMP_HI` | $r_i = x_i - \max(\text{ref\_a}_i, \text{ref\_b}_i)$ | No |
| `8` | `CLAMP_LO` | $r_i = \min(\text{ref\_a}_i, \text{ref\_b}_i) - x_i$ | No |
| `9` | `PRODUCT` | $r_i = x_i - \text{round}(\text{ref\_a}_i \cdot \text{ref\_b}_i / 10^{\Delta s})$ | No |
| `10` | `LADDER` | Group-ordered child price steps anchored to live BBO (if `STATE` active) or previous lead price; intra-group steps coded as $\text{dir}_g \cdot (p_k - p_{k-1}) - 1$ | Per-group lead |
| `11` | `STATE` | Transition against `HT[key -> (curr, prev)]`: `0`=wipe (`x=0`), `1`=undo (`x=prev`), `2`=same (`x=curr`), `3+zz(x-curr)`=delta | Block `HT` seed |

### 3.2 Structural Context Modes (`ctx_mode`)

Contexts depend strictly on already-decoded parent/structural lanes, keeping entropy decoding 100% decoupled from stateful replay:
- `0` (`NONE`): 1 context.
- `1` (`ZERO2`): 2 contexts (`ctx_slot` step/residual `== 0` vs `!= 0`).
- `2` (`DT6`): 6 contexts from `dt = ctx_slot[i] - ctx_slot[i-1]`: `{0}`, `{1}`, `{2..3}`, `{4..15}`, `{16..127}`, `{other}`.
- `3` (`DT_FLIP4`): 4 contexts: `2 * (dt == 0) + (ref_a[i] ^ ref_a[i-1])`.
- `4` (`SIGN3`): 3 contexts: `ctx_slot` residual `< 0`, `== 0`, `> 0`.
- `5` (`DEPTH8`): 8 child contexts: `4 * is_snapshot + depth_bucket(rank_in_group)` (`0`, `1..2`, `3..7`, `8+`).
- `6` (`PRICE_PATH5`): 5 contexts from price-path direction (`up`, `zero_up`, `down`, `zero_down`, `init`).

---

## 4. Block & Lane Encoding

Each block stores:
1. `parent_rows (uv)`, plus for 2-axis schemas `child_rows (uv)`, per-group count lanes `counts[g][0..M)`, and optional `HT` resting state seed (`K_seed` sorted keys + initial value lanes per `OP_STATE` slot).
2. Scalar row-0 (and row-1 for `GRID`) seeds for seeded Axis-0 slots.
3. One length-prefixed lane (`uv byte_len` + payload) per slot.

### Lane Payload Modes
- `0` (`L_EMPTY`): 0 items.
- `1` (`L_CONST`): `sv value` (all items equal `value`; `0` for `GRID` constant-step timestamps or exact `PRODUCT` columns).
- `2` (`L_SPARSE`): `u8 nctx`, `sv default[nctx]`, `uv n_exc`, delta-coded exception indices + `sv` values.
- `3` (`L_BYTES16`): Fixed 16-byte items (`mode 0` raw `16*n` bytes; `mode 1` 16B constant bitmask + 16B template + packed variable bits).
- `4` (`L_PACK64`): 64-value bit-packed mini-blocks (`sv min_val`, `uv gcd`, 1 width byte per 64 items + packed bits) for high-entropy numeric lanes.
- `5` (`L_CDE`): Dictionary + Escape + Copy + `VPSHUFB` 32-way ANS:
  - Per-lane flags: `CF_UNSIGNED`, `CF_SENTINEL` (reserves `n_special` codes `0..S_sp-1` before `unzz`/GCD/$10^e$), `CF_DECIMAL` ($10^e$ factor), `CF_SUB2` (2 sub-MSB mantissa bits in escape class), `CF_COPY` (recent distance copies).
  - Symbol stream uses **`CODER_SHUF32`** (`<= 15` hot symbols + `1` cold escape symbol decoded via register `VPSHUFB` binary/parallel lookup + `VPERMD` branchless renormalization) with automatic fallback to `CODER_IL32` when `nctx * S > 16` and multi-context tables apply.
