#!/usr/bin/env bash
# tsan.sh — `make tsan`: race detection with ThreadSanitizer (gcc -fsanitize=thread).
#
#  1. The correct table, every strategy (several stripe counts / paddings, both allocators):
#     the stress tests must PASS and TSan must report nothing.
#  2. -DBUG_UNLOCKED_SIZE (a plain size_t shared by all stripes, see ht.h): TSan must report a
#     data race. We also run the same bug without TSan to see whether the stress invariants alone
#     notice it (lost updates -> ht_size() != number of nodes).
#  3. -DBUG_CHECK_THEN_ACT (lock dropped between lookup and insert): not a data race, so TSan is
#     expected to stay SILENT, while the targeted `insrace` stress test must FAIL. The random-mix
#     `overlap` test is also run on it, for the record: it misses the bug (duplicates are repaired
#     by later erases before any check sees them).
#
# Every case has an expected outcome; the script exits non-zero if any case deviates. Full logs go
# to data/raw/tsan/<timestamp>/, and a summary to data/processed/tsan_summary.csv.
# Run on the development cores:  taskset -c 0,10 make tsan   (about 1 minute)
set -uo pipefail
cd "$(dirname "$0")/.."
# record the pass count for the report (data/processed/test_summary.csv, one row per suite)
record_summary() {   # record_summary <suite> <passed> <failed>
  local f="${DATA:-data}/processed/test_summary.csv"; mkdir -p "$(dirname "$f")"
  [ -f "$f" ] || echo "suite,passed,failed,date" > "$f"
  { grep -v "^$1," "$f"; echo "$1,$2,$3,$(date +%F)"; } > "$f.tmp" && mv "$f.tmp" "$f"
}
TS="$(date +%Y%m%d-%H%M%S)"
OUT="${DATA:-data}/raw/tsan/$TS"; mkdir -p "$OUT"
SUM="${DATA:-data}/processed/tsan_summary.csv"; mkdir -p "$(dirname "$SUM")"
"../../00_common/code/scripts/collect_env.sh" > "$OUT/env.txt" 2>/dev/null || true
{ echo "compiler: $(${CC:-cc} --version | head -1)"; echo "CFLAGS: $(make -s print-cflags) -fsanitize=thread -O1 -g"; } >> "$OUT/env.txt"
: > "$OUT/commands.txt"
export TSAN_OPTIONS="halt_on_error=0 exitcode=66 history_size=4"
echo "case,build,strategy,stripes,pad,alloc,threads,keys,ops,tsan_races,stress_pass,stress_fail,expected,verdict" > "$SUM"

ok=0; bad=0; n=0
# tcase <case> <build> <expect: clean|race|stressfail|racecheck> <htstress args...>
tcase() {
  local name="$1" build="$2" expect="$3"; shift 3
  n=$((n + 1))
  local log="$OUT/$(printf '%02d' $n)_$name.log"
  echo "build/$build $*" >> "$OUT/commands.txt"
  "build/$build" "$@" > "$log" 2>&1
  local races passes fails verdict
  races=$(grep -c 'WARNING: ThreadSanitizer: data race' "$log")
  passes=$(grep -c '^PASS' "$log"); fails=$(grep -c '^FAIL' "$log")
  case "$expect" in
    clean)      [ "$races" -eq 0 ] && [ "$fails" -eq 0 ] && [ "$passes" -gt 0 ] && verdict=as_expected ;;
    race)       [ "$races" -gt 0 ] && verdict=as_expected ;;
    stressfail) [ "$races" -eq 0 ] && [ "$fails" -gt 0 ] && verdict=as_expected ;;
    any)        verdict=as_expected ;;   # informational
  esac
  verdict="${verdict:-UNEXPECTED}"
  [ "$verdict" = as_expected ] && ok=$((ok + 1)) || bad=$((bad + 1))
  # pull knobs out of the args for the summary row
  local strat=striped S=64 pad=64 alloc=pool T=4 keys=64 ops=0 a
  set -- "$@"
  while [ $# -gt 0 ]; do
    case "$1" in
      --strategy) strat="$2"; shift ;; --stripes) S="$2"; shift ;; --pad) pad="$2"; shift ;;
      --alloc) alloc="$2"; shift ;; --threads) T="$2"; shift ;; --keys) keys="$2"; shift ;;
      --ops) ops="$2"; shift ;;
    esac; shift
  done
  [ "$strat" = coarse ] && S=1
  echo "$name,$build,$strat,$S,$pad,$alloc,$T,$keys,$ops,$races,$passes,$fails,$expect,$verdict" >> "$SUM"
  printf '%-14s %-24s %-8s S=%-5s races=%-3s pass=%s fail=%s expect=%-10s -> %s\n' \
    "$name" "$build" "$strat" "$S" "$races" "$passes" "$fails" "$expect" "$verdict"
}

echo "== 1. correct table under TSan: expect no races, all stress tests pass =="
for alloc in pool malloc; do
  tcase correct htstress-tsan clean --strategy coarse                  --alloc $alloc --threads 4 --ops 20000 --keys 64
  tcase correct htstress-tsan clean --strategy striped --stripes 16 --pad 0  --alloc $alloc --threads 4 --ops 20000 --keys 64
  tcase correct htstress-tsan clean --strategy striped --stripes 1024 --pad 64 --alloc $alloc --threads 4 --ops 20000 --keys 64
  tcase correct htstress-tsan clean --strategy rwlock  --stripes 16       --alloc $alloc --threads 4 --ops 20000 --keys 64
done
tcase correct htstress-tsan clean --strategy striped --stripes 64 --size-mode global --threads 4 --ops 20000 --keys 64

echo "== 2. BUG_UNLOCKED_SIZE: expect TSan to report a race =="
tcase bug_size htstress-tsan-bug-size race --strategy striped --stripes 16 --threads 4 --ops 20000 --keys 64 --test overlap
tcase bug_size htstress-tsan-bug-size race --strategy coarse              --threads 4 --ops 20000 --keys 64 --test overlap
echo "   same bug without TSan (informational: do the invariants alone catch the lost updates?)"
for s in coarse striped; do
  tcase bug_size_nosan htstress-bug-size any --strategy $s --stripes 16 --threads 8 --ops 200000 --keys 64 --test overlap
done

echo "== 3. BUG_CHECK_THEN_ACT: expect TSan silent, stress invariants FAIL =="
#    targeted test (all threads insert the same keys at once): must FAIL; TSan must stay silent
tcase bug_cta htstress-tsan-bug-cta stressfail --strategy striped --stripes 16 --threads 4 --keys 64 --test insrace
tcase bug_cta htstress-tsan-bug-cta stressfail --strategy coarse              --threads 4 --keys 64 --test insrace
tcase bug_cta_nosan htstress-bug-cta stressfail --strategy striped --stripes 16 --threads 16 --keys 64 --rounds 500 --test insrace
echo "   random-mix overlap test on the same bug (informational: it is expected to MISS it, see AI_NOTES.md)"
tcase bug_cta_overlap htstress-tsan-bug-cta any --strategy striped --stripes 16 --threads 4 --ops 20000 --keys 64 --test overlap
tcase bug_cta_overlap_nosan htstress-bug-cta any --strategy striped --stripes 16 --threads 8 --ops 1000000 --keys 8 --test overlap

echo "== 4. detection rate of BUG_CHECK_THEN_ACT without TSan (20 independent trials per row) =="
DET="${DATA:-data}/processed/cta_detection.csv"
echo "test,threads,rounds_or_ops,trials,caught,correct_build_failures" > "$DET"
detect() {   # detect <test> <threads> <extra args...>
  local test="$1" T="$2"; shift 2
  local caught=0 falsepos=0 i
  for i in $(seq 1 20); do
    echo "build/htstress-bug-cta --strategy striped --stripes 16 --threads $T --keys 64 --seed $i --test $test $*" >> "$OUT/commands.txt"
    # (capture first: with pipefail, `prog | grep -q` would take the failing program's exit status)
    local o1 o2
    o1="$(build/htstress-bug-cta --strategy striped --stripes 16 --threads "$T" --keys 64 --seed "$i" --test "$test" "$@")"
    o2="$(build/htstress --strategy striped --stripes 16 --threads "$T" --keys 64 --seed "$i" --test "$test" "$@")"
    grep -q '^FAIL' <<<"$o1" && caught=$((caught + 1))
    grep -q '^FAIL' <<<"$o2" && falsepos=$((falsepos + 1))
  done
  echo "$test,$T,$(echo "$*" | awk '{print $2}'),20,$caught,$falsepos" >> "$DET"
  printf '   %-8s T=%-3s %-14s caught %2d/20 (correct build failed %d/20)\n' "$test" "$T" "$*" "$caught" "$falsepos"
}
for T in 4 8 16; do
  detect insrace "$T" --rounds 50
  detect insrace "$T" --rounds 500
done
detect overlap 8 --ops 200000
detect overlap 16 --ops 200000

echo
echo "tsan.sh: $ok of $n cases as expected, $bad unexpected (logs: $OUT, summary: $SUM)"
record_summary make_tsan "$ok" "$bad"
[ "$bad" -eq 0 ]
