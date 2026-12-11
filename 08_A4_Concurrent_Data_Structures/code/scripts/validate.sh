#!/usr/bin/env bash
# validate.sh — `make test`: functional and randomized stress tests of the hash table.
#
# Runs build/htstress (seq / disjoint / overlap, see src/htstress.c) over every strategy, several
# stripe counts and paddings, both node allocators and both size modes, with more threads than
# CPUs so that preemption inside critical sections is exercised. Then checks that the
# benchmark's own end-of-run invariant check passes for every workload. Prints a pass count and
# exits non-zero on any failure.
#
# Intended to run on the development cores:  taskset -c 0,10 make test   (about 20 s)
set -uo pipefail
cd "$(dirname "$0")/.."
# record the pass count for the report (data/processed/test_summary.csv, one row per suite)
record_summary() {   # record_summary <suite> <passed> <failed>
  local f="${DATA:-data}/processed/test_summary.csv"; mkdir -p "$(dirname "$f")"
  [ -f "$f" ] || echo "suite,passed,failed,date" > "$f"
  { grep -v "^$1," "$f"; echo "$1,$2,$3,$(date +%F)"; } > "$f.tmp" && mv "$f.tmp" "$f"
}
ST=build/htstress
HB=build/htbench
[ -x "$ST" ] && [ -x "$HB" ] || { echo "run make first" >&2; exit 1; }

pass=0; fail=0
run() {   # run <args...>: one htstress invocation, count its PASS/FAIL lines
  local out
  out="$("$ST" "$@" 2>&1)"; local rc=$?
  echo "$out"
  pass=$((pass + $(grep -c '^PASS' <<<"$out")))
  fail=$((fail + $(grep -c '^FAIL' <<<"$out")))
  if [ $rc -ne 0 ] && ! grep -q '^FAIL' <<<"$out"; then fail=$((fail + 1)); echo "FAIL (exit $rc) htstress $*"; fi
}

echo "== htstress: seq / disjoint / overlap per configuration =="
for alloc in pool malloc; do
  run --strategy coarse              --alloc $alloc --threads 8 --ops 100000 --keys 64   --seed 11
  for S in 1 16 1024; do
    for pad in 0 64 128; do
      run --strategy striped --stripes $S --pad $pad --alloc $alloc --threads 8 --ops 100000 --keys 64 --seed $((S + pad))
    done
  done
  run --strategy rwlock --stripes 16   --alloc $alloc --threads 8 --ops 100000 --keys 64   --seed 21
  run --strategy rwlock --stripes 1024 --alloc $alloc --threads 8 --ops 100000 --keys 64   --seed 22
done
echo "== overlap with a larger key range (less contention, more chains) =="
for s in coarse striped rwlock; do
  run --strategy $s --stripes 256 --threads 8 --ops 200000 --keys 4096 --test overlap --seed 31
done
echo "== global size counter mode =="
run --strategy striped --stripes 64 --size-mode global --threads 8 --ops 100000 --keys 64 --seed 41
echo "== 16 threads on 2 CPUs (heavy preemption), hot keys =="
for s in coarse striped rwlock; do
  run --strategy $s --stripes 16 --threads 16 --ops 50000 --keys 16 --test overlap --seed 51
done

echo "== htbench end-of-run invariant check (each workload, each strategy) =="
for w in lookup mixed erase insert; do
  for s in coarse striped rwlock; do
    row="$("$HB" --strategy $s --stripes 64 --n 20000 --threads 4 --cpus 0,10,0,10 --main-cpu -1 \
           --workload $w --duration-ms 40 --warmup-ms 10 --no-perf 2>&1)"; rc=$?
    ok="$(awk -F, 'NR==1{print $(NF-3)}' <<<"$row")"   # check_ok column
    if [ $rc -eq 0 ] && [ "$ok" = 1 ]; then
      pass=$((pass + 1)); echo "PASS htbench  workload=$w strategy=$s check_ok=1"
    else
      fail=$((fail + 1)); echo "FAIL htbench  workload=$w strategy=$s rc=$rc row=$row"
    fi
  done
done

echo
echo "validate.sh: $pass passed, $fail failed"
record_summary make_test "$pass" "$fail"
[ "$fail" -eq 0 ]
