/* decode_names.h: the functions of the decode modules (lane_decode.c, book_replay.c, block_decode.c) that csrc/aura.c
   compiles a second time for a SIMD variant. Each name maps to name_<variant>_pass (AURA_VARIANT, e.g. avx2), so the
   second pass defines its own copies, and the calls inside it reach them. A function added to one of those modules
   must be listed here (else the second pass fails to compile: a redefinition); hand-written kernels and the types
   are inside #ifndef AURA_VARIANT and exist once. */
#define AURA_VNAME_(n, v) n##_##v##_pass
#define AURA_VNAME(n, v) AURA_VNAME_(n, v)

/* lane_decode.c */
#define dec_lane_bytes16 AURA_VNAME(dec_lane_bytes16, AURA_VARIANT)
#define skip_lane AURA_VNAME(skip_lane, AURA_VARIANT)
#define rb_bits_safe AURA_VNAME(rb_bits_safe, AURA_VARIANT)
#define cde_bits AURA_VNAME(cde_bits, AURA_VARIANT)
#define cde_item AURA_VNAME(cde_item, AURA_VARIANT)
#define cde_item_plain AURA_VNAME(cde_item_plain, AURA_VARIANT)
#define cde_is_plain AURA_VNAME(cde_is_plain, AURA_VARIANT)
#define cde_resolve_scalar AURA_VNAME(cde_resolve_scalar, AURA_VARIANT)
#define cde_resolve_vec AURA_VNAME(cde_resolve_vec, AURA_VARIANT)
#define dec_lane_rle AURA_VNAME(dec_lane_rle, AURA_VARIANT)
#define dec_lane_split AURA_VNAME(dec_lane_split, AURA_VARIANT)
#define dec_lane_int_ex AURA_VNAME(dec_lane_int_ex, AURA_VARIANT)
#define dec_lane_base AURA_VNAME(dec_lane_base, AURA_VARIANT)
#define dec_lane_int AURA_VNAME(dec_lane_int, AURA_VARIANT)

/* book_replay.c */
#define seed_parse AURA_VNAME(seed_parse, AURA_VARIANT)
#define seed_to_bht AURA_VNAME(seed_to_bht, AURA_VARIANT)
#define flat_max_span AURA_VNAME(flat_max_span, AURA_VARIANT)
#define occ_prev AURA_VNAME(occ_prev, AURA_VARIANT)
#define occ_next AURA_VNAME(occ_next, AURA_VARIANT)
#define dense_replay AURA_VNAME(dense_replay, AURA_VARIANT)
#define flat_bytes AURA_VNAME(flat_bytes, AURA_VARIANT)
#define flat_place AURA_VNAME(flat_place, AURA_VARIANT)
#define flat_window AURA_VNAME(flat_window, AURA_VARIANT)
#define flat_grow AURA_VNAME(flat_grow, AURA_VARIANT)
#define flat_next_gap AURA_VNAME(flat_next_gap, AURA_VARIANT)
#define flat_replay AURA_VNAME(flat_replay, AURA_VARIANT)
#define snap_point AURA_VNAME(snap_point, AURA_VARIANT)
#define snap_side AURA_VNAME(snap_side, AURA_VARIANT)
#define snap_reserve AURA_VNAME(snap_reserve, AURA_VARIANT)
#define snap_park AURA_VNAME(snap_park, AURA_VARIANT)
#define snap_find AURA_VNAME(snap_find, AURA_VARIANT)
#define snap_evict AURA_VNAME(snap_evict, AURA_VARIANT)
#define snap_replay AURA_VNAME(snap_replay, AURA_VARIANT)
#define snap_replay_runs AURA_VNAME(snap_replay_runs, AURA_VARIANT)
#define lead_run8_scalar AURA_VNAME(lead_run8_scalar, AURA_VARIANT)
#define ladder_lead_prices_t AURA_VNAME(ladder_lead_prices_t, AURA_VARIANT)
#define ladder_lead_prices AURA_VNAME(ladder_lead_prices, AURA_VARIANT)

/* block_decode.c */
#define wide_scatter AURA_VNAME(wide_scatter, AURA_VARIANT)
#define ws_ensure_rows AURA_VNAME(ws_ensure_rows, AURA_VARIANT)
#define ws_get_col AURA_VNAME(ws_get_col, AURA_VARIANT)
#define ws_get_null AURA_VNAME(ws_get_null, AURA_VARIANT)
#define dec_exceptions AURA_VNAME(dec_exceptions, AURA_VARIANT)
#define apply_int_exceptions AURA_VNAME(apply_int_exceptions, AURA_VARIANT)
#define apply_exceptions AURA_VNAME(apply_exceptions, AURA_VARIANT)
#define decode_block AURA_VNAME(decode_block, AURA_VARIANT)
