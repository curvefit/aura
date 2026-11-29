/* Aura (.aura, format version 2) core
   - Two-axis relational model (Parent + optional Child groups)
   - Causal Column DAG (256-bit deps_mask) + Seeded Block-Local Keyed State (BookHT + 256-tick TZCNT BBO)
   - VPSHUFB (15+1 Hot/Cold 32-way ANS) + VPCLMULQDQ Prefix-XOR + Bias-Magic Float64 + Streaming Stores
   - Zero external dependencies (standard C11 + pthreads + optional x86_64 AVX2/BMI2/PCLMUL or AArch64 NEON
     intrinsics)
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
#include "core/container.c"
#include "core/reader.c"
