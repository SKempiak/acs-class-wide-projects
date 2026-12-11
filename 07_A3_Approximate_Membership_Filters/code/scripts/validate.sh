#!/usr/bin/env bash
# validate.sh — correctness gate for A3 (`make test`); exits non-zero on any failure.
#
#   1. build/amqtest           unit tests at 1e3 / 3e4 / 1e6 keys (no false negatives for every
#                              filter and width, FPR within model +-10 % +- 4 sigma, deletes,
#                              failed-insert rollback, XOR build failure path, 12-bit packing,
#                              SWAR lane match, key-stream disjointness, THP verification, and
#                              "detector" tests that the three bug variants ARE caught)
#   2. build/amqtest_san --quick   the same tests under AddressSanitizer + UBSan
#   3. QUICK=1 scripts/run.sh  every experiment end-to-end at tiny sizes into a temp dir,
#                              then invariants on the processed CSVs (no FN anywhere, cuckoo
#                              empty after deleting everything, rollback loses nothing, the
#                              lost-victim variant does lose keys, every XOR build succeeded)
# Runs on the development cores (CPU_PIN, default 0) in ~1 minute.
set -uo pipefail
cd "$(dirname "$0")/.."
CPU_PIN="${CPU_PIN:-0}"
fail=0
pass=0
ok()  { echo "  OK: $1"; pass=$((pass + 1)); }
bad() { echo "  FAIL: $1" >&2; fail=$((fail + 1)); }

echo "== 1. unit tests (build/amqtest)"
taskset -c "$CPU_PIN" build/amqtest > /tmp/amqtest.$$ 2>&1
cat /tmp/amqtest.$$
if tail -1 /tmp/amqtest.$$ | grep -q ' 0 failed'; then ok "amqtest: $(tail -1 /tmp/amqtest.$$)"; else bad "amqtest"; fi
rm -f /tmp/amqtest.$$
echo "== 2. ASan + UBSan (build/amqtest_san --quick)"
if ASAN_OPTIONS=detect_leaks=1 taskset -c "$CPU_PIN" build/amqtest_san --quick > /tmp/amqtest_san.$$ 2>&1 \
   && tail -1 /tmp/amqtest_san.$$ | grep -q ' 0 failed'; then ok "amqtest_san: $(tail -1 /tmp/amqtest_san.$$)"
else bad "amqtest_san (see output below)"; cat /tmp/amqtest_san.$$; fi
rm -f /tmp/amqtest_san.$$

echo "== 3. end-to-end QUICK run of every experiment + invariants"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
if QUICK=1 VALIDATE=0 DATA="$TMP" CPU_PIN="$CPU_PIN" taskset -c "$CPU_PIN" scripts/run.sh all > "$TMP/run.log" 2>&1; then
  ok "run.sh all (QUICK) completed"
else bad "run.sh all (QUICK) failed:"; tail -20 "$TMP/run.log"; fi
P="$TMP/processed"
# col <file> <column>: values of a column (header-addressed)
col() { awk -F, -v c="$2" 'NR==1{for(i=1;i<=NF;i++) if($i==c) k=i; next} k{print $k}' "$P/$1"; }
chk() { if [ "$1" = 1 ]; then ok "$2"; else bad "$2"; fi; }
sum() { awk '{s+=$1} END{print s+0}'; }
[ -s "$P/fpr.csv" ] && chk "$([ "$(col fpr.csv false_neg | sum)" = 0 ] && echo 1)" "fpr: 0 false negatives in $(col fpr.csv false_neg | wc -l) configurations"
[ -s "$P/fpr_sweep.csv" ] && chk "$([ "$(col fpr_sweep.csv false_neg | sum)" = 0 ] && echo 1)" "fpr sweep: 0 false negatives"
[ -s "$P/lookup.csv" ] && chk "$([ "$(col lookup.csv fn_reps | sum)" = 0 ] && echo 1)" "lookup: every positive query hit ($(col lookup.csv fn_reps | wc -l) configurations)"
[ -s "$P/thp.csv" ] && chk "$(awk -F, 'NR>1 && $2=="off" && $6>0 {b=1} END{print b?0:1}' "$P/thp.csv")" "thp: MADV_NOHUGEPAGE regions hold no huge pages"
for t in small big; do
  f="cuckoo_${t}_summary.csv"
  [ -s "$P/$f" ] && chk "$([ "$(col $f false_neg_total | sum)" = 0 ] && [ "$(col $f left_after_delete | sum)" = 0 ] && echo 1)" \
    "cuckoo ($t): no FN after fill, table empty after deleting every stored key"
done
[ -s "$P/cuckoo_small.csv" ] && chk "$(awk -F, 'NR>1 && $1=="delete" && $12>0 {b=1} END{print b?0:1}' "$P/cuckoo_small.csv")" \
  "cuckoo: every delete of a stored key found its fingerprint"
[ -s "$P/overfill.csv" ] && chk "$(awk -F, 'NR>1 && $1=="rollback" && $10!=0 {b=1} NR>1 && $1=="lose_victim" && $10==0 {b=1} END{print b?0:1}' "$P/overfill.csv")" \
  "overfill: rollback loses nothing, lose_victim variant loses keys (detector works)"
[ -s "$P/build.csv" ] && chk "$([ "$(col build.csv failed_builds | sum)" = 0 ] && echo 1)" "build: every XOR build succeeded"
[ -s "$P/pitfall_fpr.csv" ] && chk "$([ "$(col pitfall_fpr.csv false_neg | sum)" = 0 ] && echo 1)" "pitfall FPR runs: 0 false negatives among stored keys"

echo
echo "validate.sh: $pass passed, $fail failed"
[ "$fail" = 0 ]
