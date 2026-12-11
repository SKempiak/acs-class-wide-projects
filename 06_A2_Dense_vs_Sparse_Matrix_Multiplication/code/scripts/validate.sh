#!/usr/bin/env bash
# validate.sh — everything `make test` runs (development cores 0/10 only; ~1 minute).
#
#   1. build/mmtest            full correctness suite (dense, CSR, conversion, validator, generators)
#   2. build/asan/mmtest       the suite (12 shapes) under -fsanitize=address,undefined
#   3. build/tsan/*            ThreadSanitizer: a race-free OpenMP control program and the kernel
#                              groups (3 shapes, 1-2 threads). libgomp is not TSan-instrumented, so
#                              its barriers are invisible to TSan; if the control program is also
#                              flagged, TSan reports are false positives and are NOT counted as
#                              failures (race-freedom is then shown by the bitwise multi-thread
#                              checks of step 1). Report counts are printed either way.
#   4. build/mmbench smoke     every kernel variant once (its built-in 64-point result check must
#                              pass) and build/mmprobe once
# Exits non-zero if steps 1, 2 or 4 fail.
set -uo pipefail
cd "$(dirname "$0")/.."
OUT="${VALIDATE_OUT:-build/validate}"; mkdir -p "$OUT"
export OMP_PLACES='{0},{10}' OMP_PROC_BIND=close
DEV="taskset -c 0,10"
fail=0
summary=()

echo "== 1. correctness suite (build/mmtest)"
if $DEV ./build/mmtest | tee "$OUT/mmtest.txt"; then summary+=("mmtest:      $(grep TOTAL "$OUT/mmtest.txt")")
else fail=1; summary+=("mmtest:      FAILED ($(grep TOTAL "$OUT/mmtest.txt"))"); fi

echo "== 2. ASan + UBSan"
SAN_ASAN="-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all"
if $DEV make -s --no-print-directory BUILD=build/asan SAN="$SAN_ASAN" build/asan/mmtest >/dev/null &&
   A2_TEST_SHAPES=12 $DEV ./build/asan/mmtest > "$OUT/asan.txt" 2>&1; then
  summary+=("asan+ubsan:  $(grep TOTAL "$OUT/asan.txt"), no sanitizer errors")
else fail=1; summary+=("asan+ubsan:  FAILED (see $OUT/asan.txt)"); tail -20 "$OUT/asan.txt"; fi

echo "== 3. ThreadSanitizer"
if $DEV make -s BUILD=build/tsan SAN="-fsanitize=thread" build/tsan/mmtest build/tsan/tsan_control >/dev/null; then
  $DEV ./build/tsan/tsan_control > "$OUT/tsan_control.txt" 2>&1
  nctl=$(grep -c "WARNING: ThreadSanitizer" "$OUT/tsan_control.txt")
  A2_TEST_ONLY=kernels A2_TEST_SHAPES=3 A2_TEST_MAXT=2 OMP_WAIT_POLICY=passive \
    $DEV ./build/tsan/mmtest > "$OUT/tsan.txt" 2>&1
  tsan_rc=$?
  nk=$(grep -c "WARNING: ThreadSanitizer" "$OUT/tsan.txt")
  if [ "$nctl" -gt 0 ]; then
    summary+=("tsan:        $(grep TOTAL "$OUT/tsan.txt" | sed 's/TOTAL: //'); $nk reports on the kernels, $nctl on the race-free control"
              "             -> libgomp false positives (uninstrumented barriers); not counted, see report")
  else
    [ "$nk" -eq 0 ] || fail=1
    summary+=("tsan:        $nk reports on the kernels (control clean)")
  fi
  # the functional checks inside the TSan build must still pass (exit code is 66 when TSan
  # reported anything, so look at the suite's own TOTAL line; tsan_rc=$tsan_rc)
  grep -q "TOTAL: \([0-9]*\) / \1 " "$OUT/tsan.txt" || { fail=1; summary+=("tsan build: functional checks FAILED"); }
else summary+=("tsan:        could not build (skipped)"); fi

echo "== 4. benchmark smoke runs"
nb=0; nbok=0
smoke() { nb=$((nb + 1)); if $DEV ./build/mmbench --reps 1 --min-time 0 --threads 2 "$@" > /dev/null; then nbok=$((nbok + 1)); else echo "smoke FAILED: $*"; fi; }
for v in scalar simd tiled; do smoke --op dense --variant "$v" --M 131 --N 77 --K 95 --density 0.3; done
for g in uniform powerlaw banded; do
  for w in 0 8 16 32 64; do smoke --op csr --variant simd --tile "$w" --gen "$g" --M 200 --N 99 --K 150 --density 0.05 --sched dynamic --chunk 4; done
  smoke --op csr --variant scalar --gen "$g" --M 200 --N 99 --K 150 --density 0.05
  smoke --op csr --variant scalar --layout col --gen "$g" --M 200 --N 99 --K 150 --density 0.05
  smoke --op csr --variant simd --layout col --gen "$g" --M 200 --N 99 --K 150 --density 0.05
done
nb=$((nb + 2))
$DEV ./build/mmprobe --kind fma --threads 2 --reps 1 --iters 100000 > /dev/null && nbok=$((nbok + 1))
$DEV ./build/mmprobe --kind stream --threads 2 --reps 1 --n 1000000 > /dev/null && nbok=$((nbok + 1))
[ "$nbok" -eq "$nb" ] || fail=1
summary+=("smoke runs:  $nbok / $nb passed (each bench run verifies 64 sampled entries)")

echo
echo "== summary"
printf '%s\n' "${summary[@]}"
[ "$fail" -eq 0 ] && echo "ALL CHECKS PASSED" || echo "SOME CHECKS FAILED"
exit "$fail"
