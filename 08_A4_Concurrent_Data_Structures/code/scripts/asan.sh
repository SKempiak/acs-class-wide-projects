#!/usr/bin/env bash
# asan.sh — `make asan`: AddressSanitizer + UndefinedBehaviorSanitizer run of the stress tests.
# The malloc allocator is used so that a use-after-free of an erased node would be reported (the
# pool allocator recycles nodes and would hide it); the pool is run once as well.
set -uo pipefail
cd "$(dirname "$0")/.."
# record the pass count for the report (data/processed/test_summary.csv, one row per suite)
record_summary() {   # record_summary <suite> <passed> <failed>
  local f="${DATA:-data}/processed/test_summary.csv"; mkdir -p "$(dirname "$f")"
  [ -f "$f" ] || echo "suite,passed,failed,date" > "$f"
  { grep -v "^$1," "$f"; echo "$1,$2,$3,$(date +%F)"; } > "$f.tmp" && mv "$f.tmp" "$f"
}
export ASAN_OPTIONS="detect_leaks=0" UBSAN_OPTIONS="halt_on_error=1 print_stacktrace=1"
pass=0; fail=0
for args in "--strategy coarse --alloc malloc" "--strategy striped --stripes 16 --pad 0 --alloc malloc" \
            "--strategy striped --stripes 1024 --alloc malloc" "--strategy rwlock --stripes 16 --alloc malloc" \
            "--strategy striped --stripes 64 --alloc pool"; do
  # shellcheck disable=SC2086
  out="$(build/htstress-asan $args --threads 4 --ops 50000 --keys 64 2>&1)"; rc=$?
  echo "$out" | grep -E '^(PASS|FAIL)|ERROR: AddressSanitizer|runtime error' | head -6
  # count stress tests (PASS lines) that ran without any sanitizer report
  if [ $rc -eq 0 ] && ! grep -qE 'ERROR: AddressSanitizer|runtime error' <<<"$out"; then
    pass=$((pass + $(grep -c '^PASS' <<<"$out")))
  else
    fail=$((fail + 1)); echo "FAIL (rc=$rc) $args"
  fi
done
echo "asan.sh: $pass passed, $fail failed"
record_summary make_asan "$pass" "$fail"
[ "$fail" -eq 0 ]
