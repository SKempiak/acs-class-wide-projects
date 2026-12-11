#!/usr/bin/env bash
# validate.sh — `make test` for Project A1. Exits non-zero if any check fails.
#
#   1. build/a1test        correctness/sanity checks (permutation, ring, reference outputs,
#                          page policy from smaps, affinity, co-run overlap, counter magnitudes)
#   2. build/a1test_asan   the same under AddressSanitizer + UndefinedBehaviorSanitizer
#   3. build/a1test_tsan   the same under ThreadSanitizer (start barrier / shared flags)
#   4. a1bench smoke run   every row pinned where asked (pin_ok=1), co-runner overlap = 1,
#                          2m rows backed by AnonHugePages, 4k rows by none
#   5. faultbench smoke    2m region gets huge pages and fewer faults than 4k
#   6. perf cross-check    in-process walk counter vs. `perf stat -e dtlb_load_misses.walk_completed:u`
# Run it on the development CPUs:  taskset -c 0,10 make test
set -uo pipefail
cd "$(dirname "$0")/.."
B=build
fail=0; pass=0
ok()  { echo "  PASS: $1"; pass=$((pass+1)); }
bad() { echo "  FAIL: $1" >&2; fail=$((fail+1)); }
chk() { if awk "BEGIN{exit !($1)}"; then ok "$2"; else bad "$2"; fi; }

cpus=$(taskset -pc $$ | awk -F': ' '{print $2}')
c0=$(echo "$cpus" | tr ',-' '  ' | awk '{print $1}')
c1=$(python3 -c "
import os; s=sorted(os.sched_getaffinity(0)); print(s[1] if len(s)>1 else s[0])")
echo "validate.sh $(date '+%F %T')  allowed CPUs: $cpus (using $c0, $c1)"

for t in a1test a1test_asan a1test_tsan; do
  echo "[$t]"
  if out=$(TSAN_OPTIONS=halt_on_error=1 "$B/$t" 2>&1); then
    echo "$out" | tail -1; ok "$t ($(echo "$out" | tail -1 | sed 's/a1test: //'))"
  else
    echo "$out" | grep -E 'FAIL|ERROR|WARNING: ThreadSanitizer' | head; bad "$t"
  fi
done

echo "[a1bench smoke]"
csv=$("$B/a1bench" --cpu "$c0" --sib "$c1" --other "$c1" --kernels chase --bytes 16m --pages 4k,2m \
        --co none,chase,fma_indep --place sib --ev tlb --reps 1 --ms 20 --warm-ms 5 --header)
col() { echo "$csv" | awk -F, -v c="$1" 'NR==1{for(i=1;i<=NF;i++) if($i==c) k=i; next} {print $k}'; }
rows=$(echo "$csv" | tail -n +2 | wc -l)
chk "$rows == 6" "a1bench wrote 6 rows ($rows)"
chk "$(col pin_ok | sort -u | paste -sd' ')+0 == 1" "all rows pin_ok = 1 (sched_getcpu matched)"
ov=$(col overlap | grep -v nan | sort -g | head -1)
chk "$ov >= 0.999" "co-runner overlap of the measured window >= 0.999 (min $ov)"
thp2=$(echo "$csv" | awk -F, 'NR==1{for(i=1;i<=NF;i++){if($i=="pages")p=i; if($i=="thp_kib")t=i}; next} $p=="2m"{print $t}' | sort -g | head -1)
thp4=$(echo "$csv" | awk -F, 'NR==1{for(i=1;i<=NF;i++){if($i=="pages")p=i; if($i=="thp_kib")t=i}; next} $p=="4k"{print $t}' | sort -g | tail -1)
chk "$thp2 >= 16384 && $thp4 == 0" "2m rows fully huge ($thp2 KiB), 4k rows none ($thp4 KiB)"

echo "[faultbench smoke]"
f=$("$B/faultbench" --cpu "$c0" --bytes 64m --pages 4k,2m --modes dense --reps 1 --header)
fcol() { echo "$f" | awk -F, -v c="$1" -v p="$2" 'NR==1{for(i=1;i<=NF;i++){if($i==c)k=i; if($i=="pages")q=i}; next} $q==p{print $k}'; }
chk "$(fcol thp_kib 2m) >= 65536 && $(fcol thp_kib 4k) == 0" "faultbench: 2m policy huge, 4k not"
chk "$(fcol minflt 2m) * 50 < $(fcol minflt 4k)" "2 MiB pages fault far less often ($(fcol minflt 2m) vs $(fcol minflt 4k) faults)"

echo "[perf stat cross-check of the in-process walk counter]"
if command -v perf >/dev/null; then
  tmp=$(mktemp)
  perf stat -x, -e dtlb_load_misses.walk_completed:u -o "$tmp" -- "$B/a1bench" --cpu "$c0" --kernels chase \
     --bytes 64m --pages 4k --co none --ev tlb --reps 1 --ms 100 --warm-ms 0 --header > "$tmp.csv"
  ext=$(awk -F, '/walk_completed/{print $1}' "$tmp")
  inproc=$(awk -F, 'NR==1{for(i=1;i<=NF;i++){if($i=="walk_done_per_op")w=i; if($i=="ops")o=i}; next} {printf "%.0f", $w*$o}' "$tmp.csv")
  echo "  perf stat (whole process) = $ext walks; in-process window = $inproc walks"
  # perf stat also counts the build and warm-up, so it must be >= the window count, same order.
  chk "$ext >= $inproc && $inproc > 0.05 * $ext" "in-process count <= perf stat count, same order of magnitude"
  rm -f "$tmp" "$tmp.csv"
else
  echo "  (perf not installed; skipped)"
fi

echo "validate.sh: $pass passed, $fail failed"
[ "$fail" -eq 0 ]
