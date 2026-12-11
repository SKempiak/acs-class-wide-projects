#!/usr/bin/env bash
# run.sh — experiment driver for Project A4 (concurrent hash table, coherence, false sharing).
#
#   scripts/run.sh <experiment> [<experiment> ...]
#     scaling_lookup scaling_mixed scaling_erase scaling_insert
#                  strategy {coarse, striped, rwlock} x n {1e4,1e5,1e6} x T {1,2,4,8,16}
#     stripes      striped, mixed + lookup, n=1e5, T=8: S {1..4096} x stripe padding {0,64,128}
#     falseshare   fsbench: per-thread counters packed / pad64 / pad128, plain / atomic increments,
#                  on 2, 4, 8 physical cores and on one SMT sibling pair
#     skew         mixed + lookup, n=1e6, Zipf s {0, 0.99, 1.2}, all strategies, T {1, 8}
#     knobs        striped, n=1e5: size counter (per-stripe vs one global atomic), node allocator
#                  (per-thread pool vs malloc), latency sampling on/off (timer overhead)
#   scripts/run.sh process      re-run scripts/process.py on the newest raw run of every experiment
#
# Each experiment writes data/raw/<experiment>/<timestamp>/{raw.csv,env.txt,commands.txt,build.txt}
# and then runs scripts/process.py, which writes data/processed/*.csv;
# 00_common/code/scripts/sync_data.sh 08_A4_Concurrent_Data_Structures copies them to ../latex/data/.
#
# CPU placement (i9-10900F, logical CPU n and n+10 are SMT siblings): workers on physical cores
# 1..8 (T = 1, 2, 4, 8), T = 16 adds their siblings 11..18; the main thread (prefill, timing, no
# measured work) sits on CPU 9. CPUs 0 and 10 are never used (development cores shared with other
# work). Timed runs must be serialised with the shared lock, one experiment per acquisition:
#   flock -w 3600 <scratchpad>/bench.lock scripts/run.sh scaling_mixed
#
# Repetitions are interleaved: every repetition runs every configuration once, in an order shuffled
# with a per-repetition seed, so slow drift (turbo, other load) spreads over all configurations.
# Knobs (environment): REPS (5), DUR_MS (300), WARM_MS (100), SEED (20261210), STRIPES (1024),
#   FS_ITERS (2e7 increments per thread, falseshare),
#   QUICK=1 DATA=<scratch dir>  -> 2 reps, 60 ms, CPUs 0/10 only: smoke test only.
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT="$(pwd)"
COMMON="$(cd ../../00_common/code && pwd)"
DATA="${DATA:-$ROOT/data}"
HB="$ROOT/build/htbench"; FS="$ROOT/build/fsbench"
REPS="${REPS:-5}"; DUR_MS="${DUR_MS:-300}"; WARM_MS="${WARM_MS:-100}"
SEED="${SEED:-20261210}"; STRIPES="${STRIPES:-1024}"; MAIN_CPU=9
TS="$(date +%Y%m%d-%H%M%S)"
if [ "${QUICK:-0}" = 1 ]; then   # smoke test: CPUs 0/10 only, scratch output, numbers meaningless
  REPS=2; DUR_MS=60; WARM_MS=20; MAIN_CPU=10
  [ "$DATA" != "$ROOT/data" ] || { echo "QUICK=1 needs DATA=<scratch dir>" >&2; exit 2; }
fi

dev_cpus() {   # QUICK smoke tests stay on the development CPUs 0/10: T entries alternating 0,10
  local i out=""; for i in $(seq 1 "$1"); do out="$out,$(( (i % 2) ? 0 : 10 ))"; done; echo "${out#,}"
}
cpus_for() {   # thread count -> CPU list
  if [ "${QUICK:-0}" = 1 ]; then dev_cpus "$1"; return; fi
  case "$1" in
    1) echo 1 ;; 2) echo 1,2 ;; 4) echo 1-4 ;; 8) echo 1-8 ;; 16) echo 1-8,11-18 ;;
    *) echo "no CPU list for T=$1" >&2; exit 2 ;;
  esac
}

start_experiment() {
  EXP="$1"
  RAWDIR="$DATA/raw/$EXP/$TS"; mkdir -p "$RAWDIR"
  RAW="$RAWDIR/raw.csv"; : > "$RAW"
  echo "[$EXP] -> $RAWDIR"
  {
    echo "# load average before the run: $(cat /proc/loadavg)"
    echo "# running processes (top CPU users) before the run:"
    ps -eo pcpu,comm --sort=-pcpu | head -6 | sed 's/^/#   /'
    "$COMMON/scripts/collect_env.sh" 2>/dev/null || true
  } > "$RAWDIR/env.txt"
  {
    echo "experiment: $EXP"
    echo "timestamp:  $TS"
    echo "git commit: $(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "git dirty:  $(git -C "$ROOT" status --porcelain -- . 2>/dev/null | wc -l) changed path(s) under code/"
    echo "compiler:   $(${CC:-cc} --version 2>/dev/null | head -1)"
    echo "CFLAGS:     $(make -s -C "$ROOT" print-cflags 2>/dev/null)"
    echo "REPS=$REPS DUR_MS=$DUR_MS WARM_MS=$WARM_MS SEED=$SEED STRIPES=$STRIPES MAIN_CPU=$MAIN_CPU"
    echo "THP enabled: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null)"
    echo "perf_event_paranoid: $(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null)"
    echo "governor: $(cat /sys/devices/system/cpu/cpu1/cpufreq/scaling_governor 2>/dev/null)," \
         "no_turbo=$(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null)"
    echo "sha256 of sources: $(cat "$ROOT"/src/*.c "$ROOT"/src/*.h | sha256sum | cut -d' ' -f1)"
  } > "$RAWDIR/build.txt"
  : > "$RAWDIR/commands.txt"
  START_S=$(date +%s)
}
end_experiment() {
  echo "# finished $(date '+%F %T'), wall time $(( $(date +%s) - START_S )) s;" \
       "load average after: $(cat /proc/loadavg)" >> "$RAWDIR/env.txt"
  python3 "$ROOT/scripts/process.py" --data "$DATA" "$EXP"
}

# run_cmd <cmd...>: log, append one CSV row (header only once)
run_cmd() {
  echo "$*" >> "$RAWDIR/commands.txt"
  if [ -s "$RAW" ]; then "$@" >> "$RAW"; else "$@" --header >> "$RAW"; fi
}

# interleave <config-file> <runner>: every rep runs every config line once, shuffled per rep
interleave() {
  local cfgs="$1" runner="$2" rep line
  local n; n=$(wc -l < "$cfgs")
  for rep in $(seq 1 "$REPS"); do
    echo "[$EXP] rep $rep/$REPS ($n configs)"
    while IFS= read -r line; do
      # shellcheck disable=SC2086
      "$runner" "$rep" $line
    done < <(shuf --random-source=<(yes "$SEED-$rep") "$cfgs")
  done
}

hb_run() {   # hb_run <rep> <htbench args...>
  local rep="$1"; shift
  run_cmd "$HB" "$@" --rep "$rep" --seed "$((SEED + rep))" --main-cpu "$MAIN_CPU" \
          --duration-ms "$DUR_MS" --warmup-ms "$WARM_MS"
}

exp_scaling() {   # exp_scaling <workload>
  local w="$1" cfgs
  start_experiment "scaling_$w"
  cfgs="$RAWDIR/configs.txt"; : > "$cfgs"
  for s in coarse striped rwlock; do
    for n in 10000 100000 1000000; do
      for T in 1 2 4 8 16; do
        echo "--workload $w --strategy $s --stripes $STRIPES --pad 64 --n $n --threads $T --cpus $(cpus_for "$T")" >> "$cfgs"
      done
    done
  done
  interleave "$cfgs" hb_run
  end_experiment
}

exp_stripes() {
  start_experiment stripes
  local cfgs="$RAWDIR/configs.txt"; : > "$cfgs"
  for w in mixed lookup; do
    for S in 1 4 16 64 256 1024 4096; do
      for pad in 0 64 128; do
        echo "--workload $w --strategy striped --stripes $S --pad $pad --n 100000 --threads 8 --cpus $(cpus_for 8)" >> "$cfgs"
      done
    done
  done
  interleave "$cfgs" hb_run
  end_experiment
}

exp_skew() {
  start_experiment skew
  local cfgs="$RAWDIR/configs.txt"; : > "$cfgs"
  for w in mixed lookup; do
    for z in 0 0.99 1.2; do
      for s in coarse striped rwlock; do
        for T in 1 8; do
          echo "--workload $w --strategy $s --stripes $STRIPES --pad 64 --n 1000000 --zipf $z --threads $T --cpus $(cpus_for "$T")" >> "$cfgs"
        done
      done
    done
  done
  interleave "$cfgs" hb_run
  end_experiment
}

exp_knobs() {
  start_experiment knobs
  local cfgs="$RAWDIR/configs.txt"; : > "$cfgs"
  for w in mixed erase insert; do
    for T in 1 8; do
      local base="--workload $w --strategy striped --stripes $STRIPES --pad 64 --n 100000 --threads $T --cpus $(cpus_for "$T")"
      echo "$base --size-mode stripe --alloc pool   --lat-every 64" >> "$cfgs"
      echo "$base --size-mode global --alloc pool   --lat-every 64" >> "$cfgs"
      echo "$base --size-mode stripe --alloc malloc --lat-every 64" >> "$cfgs"
      echo "$base --size-mode stripe --alloc pool   --lat-every 0"  >> "$cfgs"
    done
  done
  echo "--workload mixed --strategy coarse --pad 64 --n 100000 --threads 8 --cpus $(cpus_for 8) --lat-every 0" >> "$cfgs"
  echo "--workload mixed --strategy coarse --pad 64 --n 100000 --threads 8 --cpus $(cpus_for 8) --lat-every 64" >> "$cfgs"
  interleave "$cfgs" hb_run
  end_experiment
}

fs_run() {   # fs_run <rep> <fsbench args...>
  local rep="$1"; shift
  run_cmd "$FS" "$@" --rep "$rep" --main-cpu "$MAIN_CPU"
}
exp_falseshare() {
  start_experiment falseshare
  local cfgs="$RAWDIR/configs.txt"; : > "$cfgs"
  local iters="${FS_ITERS:-20000000}"
  [ "${QUICK:-0}" = 1 ] && iters=500000
  for layout in packed pad64 pad128; do
    for op in plain atomic; do
      for cl in "2:1,2" "4:1-4" "8:1-8" "2:1,11"; do
        local c="${cl#*:}"
        [ "${QUICK:-0}" = 1 ] && c="$(dev_cpus "${cl%%:*}")"
        echo "--layout $layout --op $op --threads ${cl%%:*} --cpus $c --iters $iters" >> "$cfgs"
      done
    done
  done
  interleave "$cfgs" fs_run
  end_experiment
}

[ $# -gt 0 ] || { sed -n '2,32p' "$0"; exit 2; }
[ -x "$HB" ] && [ -x "$FS" ] || { echo "run make first" >&2; exit 1; }
for e in "$@"; do
  case "$e" in
    scaling_lookup) exp_scaling lookup ;; scaling_mixed) exp_scaling mixed ;;
    scaling_erase)  exp_scaling erase ;;  scaling_insert) exp_scaling insert ;;
    stripes) exp_stripes ;; skew) exp_skew ;; knobs) exp_knobs ;; falseshare) exp_falseshare ;;
    process) python3 "$ROOT/scripts/process.py" --data "$DATA" all ;;
    *) echo "unknown experiment $e" >&2; exit 2 ;;
  esac
done
