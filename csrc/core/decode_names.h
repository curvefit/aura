/* decode_names.h: the functions of the decode modules (predictors.c, simd.c, lane_decode.c, book_replay.c,
   block_decode.c) that csrc/aura.c compiles a second time for a SIMD variant. Each name maps to
   name_<variant>_pass (AURA_VARIANT, e.g. avx2), so the second pass defines its own copies and the calls inside it
   reach them. A function added to one of those modules must be listed here, or be inside #ifndef AURA_VARIANT
   (else the second pass fails to compile: a redefinition). Types, data, hand-written kernels and the encoder-only
   functions of predictors.c are inside #ifndef AURA_VARIANT and exist once. */
#define AURA_VNAME_(n, v) n##_##v##_pass
#define AURA_VNAME(n, v) AURA_VNAME_(n, v)

/* predictors.c (the encoder-only functions are not in the second pass) */
#define column_null_lane AURA_VNAME(column_null_lane, AURA_VARIANT)
#define null_fill AURA_VNAME(null_fill, AURA_VARIANT)
#define eval_product_pred AURA_VNAME(eval_product_pred, AURA_VARIANT)
#define op_has_ref_shift AURA_VNAME(op_has_ref_shift, AURA_VARIANT)
#define scale10 AURA_VNAME(scale10, AURA_VARIANT)
#define kht_free AURA_VNAME(kht_free, AURA_VARIANT)
#define kht_grow AURA_VNAME(kht_grow, AURA_VARIANT)
#define kht_get AURA_VNAME(kht_get, AURA_VARIANT)
#define key_direct AURA_VNAME(key_direct, AURA_VARIANT)
#define key_rebuild_row AURA_VNAME(key_rebuild_row, AURA_VARIANT)
#define key_rebuild AURA_VNAME(key_rebuild, AURA_VARIANT)
#define ord64 AURA_VNAME(ord64, AURA_VARIANT)
#define unord64 AURA_VNAME(unord64, AURA_VARIANT)
#define ord32 AURA_VNAME(ord32, AURA_VARIANT)
#define unord32 AURA_VNAME(unord32, AURA_VARIANT)
#define fexpr_value AURA_VNAME(fexpr_value, AURA_VARIANT)
#define fexpr_eval AURA_VNAME(fexpr_eval, AURA_VARIANT)
#define fexpr_pred_ord AURA_VNAME(fexpr_pred_ord, AURA_VARIANT)
#define fexpr_unord AURA_VNAME(fexpr_unord, AURA_VARIANT)
#define fexpr_row AURA_VNAME(fexpr_row, AURA_VARIANT)
#define ctx_count_for_mode AURA_VNAME(ctx_count_for_mode, AURA_VARIANT)
#define build_column_ctx AURA_VNAME(build_column_ctx, AURA_VARIANT)
#define follow_rule AURA_VNAME(follow_rule, AURA_VARIANT)
#define follow_fill AURA_VNAME(follow_fill, AURA_VARIANT)

/* simd.c */
#define simd_prefix_sum_i64 AURA_VNAME(simd_prefix_sum_i64, AURA_VARIANT)
#define simd_prefix_xor_u8 AURA_VNAME(simd_prefix_xor_u8, AURA_VARIANT)
#define simd_prefix_xor_bitmap AURA_VNAME(simd_prefix_xor_bitmap, AURA_VARIANT)
#define pack_u8_to_bitmap AURA_VNAME(pack_u8_to_bitmap, AURA_VARIANT)
#define emit_nulls_col AURA_VNAME(emit_nulls_col, AURA_VARIANT)
#define emit_i64_strip AURA_VNAME(emit_i64_strip, AURA_VARIANT)
#define emit_f64_strip AURA_VNAME(emit_f64_strip, AURA_VARIANT)
#define emit_numeric_col AURA_VNAME(emit_numeric_col, AURA_VARIANT)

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
#define book_parse AURA_VNAME(book_parse, AURA_VARIANT)
#define book_seed AURA_VNAME(book_seed, AURA_VARIANT)
#define book_lvl_check AURA_VNAME(book_lvl_check, AURA_VARIANT)
#define book_prices AURA_VNAME(book_prices, AURA_VARIANT)
#define book_seed_mirror AURA_VNAME(book_seed_mirror, AURA_VARIANT)
#define book_rest_above AURA_VNAME(book_rest_above, AURA_VARIANT)
#define book_rows AURA_VNAME(book_rows, AURA_VARIANT)
#define book_view AURA_VNAME(book_view, AURA_VARIANT)
#define book_replay_t AURA_VNAME(book_replay_t, AURA_VARIANT)
#define book_replay AURA_VNAME(book_replay, AURA_VARIANT)
#define book_view_f64 AURA_VNAME(book_view_f64, AURA_VARIANT)
#define lead_run8_scalar AURA_VNAME(lead_run8_scalar, AURA_VARIANT)
#define book_lvl_lead_t AURA_VNAME(book_lvl_lead_t, AURA_VARIANT)
#define book_lvl_lead AURA_VNAME(book_lvl_lead, AURA_VARIANT)

/* block_decode.c */
#define wide_scatter AURA_VNAME(wide_scatter, AURA_VARIANT)
#define ws_ensure_rows AURA_VNAME(ws_ensure_rows, AURA_VARIANT)
#define ws_get_col AURA_VNAME(ws_get_col, AURA_VARIANT)
#define ws_get_null AURA_VNAME(ws_get_null, AURA_VARIANT)
#define dec_exceptions AURA_VNAME(dec_exceptions, AURA_VARIANT)
#define apply_int_exceptions AURA_VNAME(apply_int_exceptions, AURA_VARIANT)
#define apply_exceptions AURA_VNAME(apply_exceptions, AURA_VARIANT)
#define apply_text_exceptions AURA_VNAME(apply_text_exceptions, AURA_VARIANT)
#define decode_block AURA_VNAME(decode_block, AURA_VARIANT)
