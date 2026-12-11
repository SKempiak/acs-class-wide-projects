#!/usr/bin/env bash
# run.sh — experiment driver for Project A3 (Approximate Membership Filters).
#
#   scripts/run.sh <experiment> [<experiment> ...]   any of:
#       fpr lookup lookup_branch cuckoo cuckoo_big build thp threads pitfall
#   scripts/run.sh all          every experiment, in that order
#   scripts/run.sh tests        make test (validate.sh) with its output archived in data/raw/tests/
#   scripts/run.sh process      only re-run scripts/process.py on the newest raw runs
#
# Each experiment invokes build/amqbench (one CSV row per measurement) and writes
#   data/raw/<experiment>/<YYYYmmdd-HHMMSS>/
#       raw*.csv       per-repetition rows
#       env.txt        00_common collect_env.sh snapshot + load average before the run
#       build.txt      git commit/dirty state, compiler, CFLAGS, pinning knobs
#       commands.txt   every command line, in order
#       perfstat_*.txt `perf stat -e cycles:u,instructions:u,task-clock` of each invocation
#                      (effective GHz = cycles:u / task-clock; turbo and powersave are on).
#                      Not for lookup-mode runs: those count cycles/instructions/LLC/dTLB misses
#                      in-process around every timed batch and report effective GHz per row.
#       validate.txt   output of `build/amqtest --quick` run just before the experiment
# and then runs scripts/process.py, which reduces every experiment's newest raw run to
# data/processed/*.csv (medians + IQR, pooled FPR with Wilson 95 % intervals).
# 00_common/code/scripts/sync_data.sh 07_A3_Approximate_Membership_Filters copies them to ../latex/data/.
#
# CPU-sharing protocol of the Track A machine: CPUs 0 and 10 are development cores and are
# never used here. Single-threaded runs pin to CPU_PIN (default 2); the thread-scaling run
# uses physical cores 1..8 (and their SMT siblings 11..18 for 16 threads). Timed runs are
# serialised by the caller with   flock -w 3600 <lockfile> scripts/run.sh <experiment>
#
# Knobs (environment): CPU_PIN (2), REPS (5), SEED (20261210), VALIDATE (1: amqtest --quick before
# each experiment), QUICK=1 (tiny sizes, needs DATA=<scratch dir>; NOT for real data).
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT="$(pwd)"
CODE_ROOT="$(cd ../../00_common/code && pwd)"
BENCH="$ROOT/build/amqbench"
DATA="${DATA:-$ROOT/data}"
CPU_PIN="${CPU_PIN:-2}"
REPS="${REPS:-5}"
SEED="${SEED:-20261210}"
TS="$(date +%Y%m%d-%H%M%S)"
QUICK="${QUICK:-0}"
VALIDATE="${VALIDATE:-1}"
if [ "$QUICK" = 1 ]; then
  [ "$DATA" != "$ROOT/data" ] || { echo "QUICK=1 needs DATA=<scratch dir>" >&2; exit 2; }
  REPS=1
fi
# sizes (QUICK shrinks everything by ~100x)
if [ "$QUICK" = 1 ]; then
  NS="10000,50000,100000"; NBIG="100000"; NEG=200000; Q=200000; LAT=20000
  NB_SMALL=4096; NB_BIG=16384; BUILD_NS="10000,20000,50000,100000"
else
  NS="1000000,5000000,10000000"; NBIG="40000000"; NEG=10000000; Q=8000000; LAT=200000
  NB_SMALL=262144; NB_BIG=4194304; BUILD_NS="1000000,2000000,5000000,10000000,20000000"
fi
FILTERS_LOOKUP="bbloom:0.01,bloom:0.01,xor8,xor12,xor16,cuckoo8,cuckoo12,cuckoo16"

[ -x "$BENCH" ] || { echo "missing $BENCH; run make" >&2; exit 1; }
command -v python3 >/dev/null || { echo "python3 is required for scripts/process.py" >&2; exit 1; }

start_experiment() {
  local exp="$1"
  RAWDIR="$DATA/raw/$exp/$TS"; mkdir -p "$RAWDIR"
  echo "[$exp] -> $RAWDIR"
  {
    "$CODE_ROOT/scripts/collect_env.sh" 2>/dev/null || true
    echo
    echo "load average before the run: $(cat /proc/loadavg)"
    echo "date: $(date '+%F %T %Z')"
  } > "$RAWDIR/env.txt"
  {
    echo "experiment: $exp"
    echo "timestamp:  $TS"
    echo "git commit: $(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "git dirty:  $(git -C "$ROOT" status --porcelain -- . 2>/dev/null | wc -l) changed path(s) under code/"
    echo "src sha256: $(cat "$ROOT"/src/*.c "$ROOT"/src/*.h | sha256sum | cut -d' ' -f1)"
    echo "compiler:   $(${CC:-cc} --version 2>/dev/null | head -1)"
    echo "CFLAGS:     $(make -s -C "$ROOT" print-cflags 2>/dev/null)"
    echo "CPU_PIN=$CPU_PIN REPS=$REPS SEED=$SEED QUICK=$QUICK"
    echo "THP enabled: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null)"
    echo "perf_event_paranoid: $(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null)"
    echo "governor: $(cat /sys/devices/system/cpu/cpu$CPU_PIN/cpufreq/scaling_governor 2>/dev/null)" \
         "no_turbo: $(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null)" \
         "smt: $(cat /sys/devices/system/cpu/smt/active 2>/dev/null)"
  } > "$RAWDIR/build.txt"
  : > "$RAWDIR/commands.txt"
  NINV=0
  if [ "$VALIDATE" = 1 ]; then
    taskset -c "$CPU_PIN" "$ROOT/build/amqtest" --quick > "$RAWDIR/validate.txt" 2>&1 \
      || echo "[$exp] WARNING: amqtest --quick reported failures (see validate.txt)" >&2
  fi
}

# bench <raw-file> <amqbench args...>: log, run under perf stat, append rows (header once)
bench() {
  local out="$RAWDIR/$1"; shift
  NINV=$((NINV + 1))
  local ps="$RAWDIR/perfstat_${NINV}.txt"
  local cmd=(perf stat -x, -o "$ps" -e cycles:u,instructions:u,task-clock "$BENCH" "$@")
  # lookup-mode runs open their own 4-event counter group around each timed batch (and report
  # effective GHz per row); an outer perf stat would compete for the PMU and force multiplexing
  if [ "$1" = lookup ]; then cmd=("$BENCH" "$@"); fi
  echo "${cmd[*]} >> $(basename "$out")" >> "$RAWDIR/commands.txt"
  if [ -s "$out" ]; then "${cmd[@]}" >> "$out"; else "${cmd[@]}" --header >> "$out"; fi
}
pin() { echo "--cpu $CPU_PIN"; }

# ---------------------------------------------------------------- experiments
exp_fpr() {
  start_experiment fpr
  # space vs accuracy at the three targets / widths, three set sizes, 3 seeds each
  local f="bbloom:0.05,bbloom:0.01,bbloom:0.001,bloom:0.05,bloom:0.01,bloom:0.001"
  f="$f,xor8,xor12,xor16,cuckoo8,cuckoo12,cuckoo16,cuckoo8~0.95,cuckoo12~0.95,cuckoo16~0.95"
  bench raw.csv fpr $(pin) --n "$NS" --filters "$f" --reps 3 --neg "$NEG" --seed "$SEED"
  # Bloom bits/entry sweep (blocked vs classic, optimal k) at the smallest size
  local s=""
  for b in 4 6 8 10 12 14 16 18 20 22; do s="$s,bbloom@$b,bloom@$b"; done
  bench raw_sweep.csv fpr $(pin) --n "${NS%%,*}" --filters "${s#,}" --reps 3 --neg "$NEG" --seed "$((SEED + 100))"
}

exp_lookup() {
  start_experiment lookup
  bench raw.csv lookup $(pin) --n "$NS,$NBIG" --filters "$FILTERS_LOOKUP" --shares 0,50,90 \
    --reps "$REPS" --queries "$Q" --lat-samples "$LAT" --seed "$SEED"
}

exp_lookup_branch() {   # same lookups, second counter group: branch-misses + L1D misses
  start_experiment lookup_branch
  bench raw.csv lookup $(pin) --n "${NS%%,*},${NS##*,}" --filters "$FILTERS_LOOKUP" --shares 0,50,90 \
    --reps 3 --queries "$Q" --lat-samples 1000 --events branch --seed "$SEED"
}

exp_cuckoo() {
  start_experiment cuckoo
  # cache-resident table (2^18 buckets = 1 Mi slots) up to 100 % attempted load, 2.5 % steps
  bench raw.csv cuckoo $(pin) --nbuckets "$NB_SMALL" --filters 8,12,16 --reps "$REPS" \
    --step 0.025 --max-load 1.0 --neg 1000000 --seed "$SEED"
}
exp_cuckoo_big() {   # separate lock acquisition (<= 15 min each)
  start_experiment cuckoo_big
  # DRAM-sized table (2^22 buckets = 16 Mi slots); failures cost 500 DRAM-missing kicks each,
  # so stop at 97.5 % attempted load and use 3 reps to fit the time budget
  bench raw.csv cuckoo $(pin) --nbuckets "$NB_BIG" --filters 8,12,16 --reps 3 \
    --step 0.025 --max-load 0.975 --neg 1000000 --seed "$((SEED + 7))"
}

exp_build() {
  start_experiment build
  bench raw.csv build $(pin) --n "$BUILD_NS" --reps "$REPS" --seed "$SEED" \
    --filters "xor8,xor12,xor16,bbloom:0.01,bloom:0.01,cuckoo8,cuckoo12,cuckoo16"
}

exp_thp() {
  start_experiment thp
  # DRAM-sized filters, 50 % negatives; THP requested (MADV_HUGEPAGE) vs refused (MADV_NOHUGEPAGE)
  # per filter array and verified from /proc/self/smaps (thp_frac column); policies alternate.
  local f="bbloom:0.01,bloom:0.01,xor8,xor16,cuckoo8,cuckoo16"
  for i in 1 2; do
    for p in on off; do
      bench raw.csv lookup $(pin) --n "$NBIG" --filters "$f" --shares 50 --reps 2 --queries "$Q" \
        --lat-samples "$LAT" --thp "$p" --seed "$SEED"
    done
  done
}

exp_threads() {
  start_experiment threads
  local cpus="1,2,3,4,5,6,7,8,11,12,13,14,15,16,17,18"   # physical cores 1..8, then SMT siblings
  bench raw.csv threads --n "${NS%%,*},${NS##*,},$NBIG" --filters "bbloom:0.01,xor8,xor16,cuckoo8,cuckoo16" \
    --threads 1,2,4,8,16 --cpus "$cpus" --shares 50 --reps "$REPS" --queries "$((Q / 2))" --seed "$SEED"
}

exp_pitfall() {
  start_experiment pitfall
  # (1) the blocked-Bloom remix bug we shipped first, (2) correlated cuckoo index/fingerprint bits
  bench raw_fpr.csv fpr $(pin) --n "${NS%%,*},${NS##*,}" --reps 3 --neg "$NEG" --seed "$((SEED + 200))" \
    --filters "bbloom:0.001,bbloom:0.001/weak,bbloom:0.01,bbloom:0.01/weak,cuckoo8,cuckoo8/corr,cuckoo12,cuckoo12/corr"
  # (3) lost-victim bug: fill to 100 % of the slots with rollback vs drop-the-victim
  bench raw_overfill.csv overfill $(pin) --nbuckets "$NB_SMALL" --filters 8,12,16 --reps "$REPS" --seed "$SEED"
  # (4) timer: rdtscp vs clock_gettime around single lookups, vs the batch cost per lookup
  bench raw_timer.csv timer $(pin) --n "${NS%%,*},$NBIG" --filters "xor8,bbloom:0.01,cuckoo8" --reps 3 \
    --lat-samples "$LAT" --seed "$SEED"
}

exp_tests() {   # correctness gate (not timed; runs on the development cores 0/10)
  start_experiment tests
  echo "taskset -c 0,10 scripts/validate.sh" >> "$RAWDIR/commands.txt"
  CPU_PIN=0 taskset -c 0,10 "$ROOT/scripts/validate.sh" > "$RAWDIR/make_test.txt" 2>&1 \
    || echo "[tests] FAILURES, see $RAWDIR/make_test.txt" >&2
}

process() { python3 "$ROOT/scripts/process.py" --data "$DATA"; }

# ---------------------------------------------------------------- main
[ $# -ge 1 ] || { sed -n '2,30p' "$0"; exit 2; }
exps=("$@")
[ "${exps[0]}" = all ] && exps=(fpr lookup lookup_branch cuckoo cuckoo_big build thp threads pitfall)
for e in "${exps[@]}"; do
  case "$e" in
    fpr|lookup|lookup_branch|cuckoo|cuckoo_big|build|thp|threads|pitfall|tests) "exp_$e" ;;
    process) ;;
    *) echo "unknown experiment: $e" >&2; exit 2 ;;
  esac
done
process
