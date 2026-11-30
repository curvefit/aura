#!/usr/bin/env bash
# Build the hostile-file fuzzer with ASan + UBSan, make its seed files and run it.
#
#   tests/fuzz/run.sh [SECONDS] [ISA] [WORKERS]        from the repository root
#
#   SECONDS  how long to fuzz (default 60)
#   ISA      the instruction set to run, AURA_ISA (default scalar; avx2, avx512 or neon where the CPU has it)
#   WORKERS  processes, each with its own seed number (default 2)
#
# Environment: CC (default gcc; clang works), AURA_FUZZ_DIR (work folder, default build/fuzz), AURA_FUZZ_SEED
# (first seed number, default 1: worker w uses AURA_FUZZ_SEED + w, so a run can be repeated exactly),
# AURA_FUZZ_PIN (a taskset core list for the workers), PYTHON (default python3).
#
# Exit status 1 when a worker found something: the inputs are in $AURA_FUZZ_DIR/crashes-<isa>/, the sanitizer
# reports in $AURA_FUZZ_DIR/logs-<isa>/. Reproduce one with
#   AURA_ISA=<isa> $AURA_FUZZ_DIR/fuzz_hostile --file <seed number> <input>
set -u
secs="${1:-60}"
isa="${2:-scalar}"
workers="${3:-2}"
cc="${CC:-gcc}"
dir="${AURA_FUZZ_DIR:-build/fuzz}"
first="${AURA_FUZZ_SEED:-1}"
py="${PYTHON:-python3}"
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"

mkdir -p "$dir/seeds" "$dir/crashes-$isa" "$dir/logs-$isa" || exit 2
extra=""
case "$("$cc" --version 2>/dev/null | head -n 1)" in
    *clang*) ;;
    *) extra="--param=asan-use-after-return=0" ;;  # gcc: see CONTRIBUTING.md, the sanitizer build
esac
echo "[run] building $dir/fuzz_hostile with $cc"
"$cc" -O1 -g -std=c11 -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer $extra \
    -I"$root/csrc" "$here/fuzz_hostile.c" "$root/csrc/aura.c" -o "$dir/fuzz_hostile" -lpthread -lm || exit 2
echo "[run] making the seed files"
"$py" "$here/make_seeds.py" "$dir/seeds" > "$dir/seeds.log" || { cat "$dir/seeds.log"; exit 2; }
tail -n 1 "$dir/seeds.log"

# allocator_may_return_null with a cap: a file that asks for an absurd buffer must get AURA_ERR_NOMEM, not a crash
export ASAN_OPTIONS="detect_leaks=0:abort_on_error=1:allocator_may_return_null=1:max_allocation_size_mb=1024:hard_rss_limit_mb=4000"
export UBSAN_OPTIONS="print_stacktrace=1:abort_on_error=1"
export AURA_ISA="$isa"
export AURA_FUZZ_CRASH_DIR="$dir/crashes-$isa"
pin=()
if [ -n "${AURA_FUZZ_PIN:-}" ]; then pin=(taskset -c "$AURA_FUZZ_PIN"); fi

status=0
# the committed inputs of earlier findings, and the seeds as they are, must read clean before anything is mutated
regress=("$here"/regress/*.bin)
if [ -e "${regress[0]}" ]; then
    "${pin[@]}" "$dir/fuzz_hostile" --file 1 "${regress[@]}" > "$dir/logs-$isa/regress.log" 2>&1 || status=1
    echo "[run] ${#regress[@]} regression inputs: $([ $status = 0 ] && echo clean || echo FOUND, see $dir/logs-$isa/regress.log)"
fi
"${pin[@]}" "$dir/fuzz_hostile" --file 1 "$dir"/seeds/*.aura > "$dir/logs-$isa/seeds.log" 2>&1 || status=1
echo "[run] seeds as they are: $([ $status = 0 ] && echo clean || echo FOUND, see $dir/logs-$isa/)"
[ $status = 0 ] || { tail -n 60 "$dir/logs-$isa/"*.log; exit 1; }

echo "[run] fuzzing: $secs s, AURA_ISA=$isa, $workers workers, seed numbers from $((first + 1))"
pids=()
for w in $(seq 1 "$workers"); do
    "${pin[@]}" "$dir/fuzz_hostile" "$dir/seeds" "$((first + w))" "$secs" "$dir/crashes-$isa" > "$dir/logs-$isa/worker$w.log" 2>&1 &
    pids+=($!)
done
for w in $(seq 1 "$workers"); do
    wait "${pids[$((w - 1))]}"
    rc=$?
    line="$(grep '^\[fuzz\] seed=' "$dir/logs-$isa/worker$w.log" | tail -n 1)"
    echo "[run] worker $w exit $rc: $line"
    if [ $rc != 0 ]; then
        status=1
        echo "[run] ---- last lines of $dir/logs-$isa/worker$w.log"
        tail -n 80 "$dir/logs-$isa/worker$w.log"
    fi
done
found="$(ls "$dir/crashes-$isa" | wc -l)"
echo "[run] findings in $dir/crashes-$isa: $found"
[ "$found" = 0 ] || status=1
exit $status
