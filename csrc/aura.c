/* Aura (.aura, format 1.0 / wire version 11) core
   - Two-axis relational model (Parent + optional Child groups)
   - Causal Column DAG (dynamic deps_mask, up to AURA_MAX_COLUMNS) + order books by price level number, per block
     (level table, starting book, replay into arrays indexed by level number)
   - Optional named attachment section (skipped by normal readers)
   - VPSHUFB (15+1 Hot/Cold 32-way ANS) + VPCLMULQDQ Prefix-XOR + Bias-Magic Float64 + Streaming Stores
   - Zero external dependencies (C11 + optional x86_64 AVX2/AVX-512 or AArch64 NEON intrinsics)
*/

/* The unity build: the core is one translation unit. Every function is static and the speed depends on inlining
   across modules, so the modules under core/ are included here in order (each one may call only those before it,
   or what internal.h declares). tools/amalgamate.py writes the same thing as one file (dist/aura.c). */
#include "core/internal.h"

#include "core/util.c"
#include "core/isa.c"
#include "core/checksum.c"
#include "core/rans.c"
#include "core/lane_encode.c"
#include "core/lane_decode.c"
#include "core/simd.c"
#include "core/book.c"
#include "core/schema.c"
#include "core/predictors.c"
#include "core/planner.c"
#include "core/block_encode.c"
#include "core/book_replay.c"
#include "core/block_decode.c"
#include "core/threading.c"
#include "core/writer.c"
#include "core/typed_writer.c"
#include "core/book_input.c"
#include "core/container.c"
#include "core/reader.c"
#include "core/read_surface.c"
#include "core/row_filter.c"
#include "core/plan.c"
#include "core/join.c"
#include "core/ohlcv.c"

/* The decode path once more, compiled for AVX2: the decode side of the predictors, the output strips, the lanes,
   the book replay and the blocks. Ordinary loops in them then use AVX2 instead of baseline x86-64 (SSE2), as a
   -mavx2 build would, while the rest of the library and AURA_ISA=scalar keep the baseline code. decode_names.h
   renames the functions of this pass (name_avx2_pass); decode_block_isa picks the pass at run time. The target is
   AURA_TGT_AVX2_PASS (internal.h): no FMA, so nothing rounds differently from the baseline pass. AArch64 has one
   pass (NEON is part of the base architecture). */
#if defined(AURA_X86)
#if defined(__clang__)
#pragma clang attribute push(__attribute__((target("avx2,bmi,bmi2,popcnt"))), apply_to = function)
#else
#pragma GCC push_options
#pragma GCC target("avx2,bmi,bmi2,popcnt")
#endif
#define AURA_VARIANT avx2
#include "core/decode_names.h"
#include "core/simd.c"
#include "core/predictors.c"
#include "core/lane_decode.c"
#include "core/book_replay.c"
#include "core/block_decode.c"
#if defined(__clang__)
#pragma clang attribute pop
#else
#pragma GCC pop_options
#endif
#endif
