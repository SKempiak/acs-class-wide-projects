#!/usr/bin/env bash
# run.sh — experiment driver for Project A2 (Dense vs. Sparse Matrix Multiplication).
#
#   scripts/run.sh <experiment> [<experiment> ...]
#       probes       peak FMA GFLOP/s and STREAM read/copy/triad GB/s, 1..9 threads (roofline roofs)
#       baseline     scalar vs SIMD, 1 thread: dense naive/tiled (n=1024, 2048) and CSR (tile sweep)
#       schedule     static vs dynamic CSR row schedule on the degree-sorted power-law matrix
#       scaling      SIMD x threading decomposition, threads 1,2,4,8,9 (dense and CSR at 1 %, 10 %)
#       breakeven    density sweep, best dense vs best CSR, 1T and 8T; uniform/power-law/banded at
#                    2048^3 and uniform at M=K=4096, N=256; also times dense->CSR conversion
#       working_set  size sweep across L1/L2/L3/DRAM with user-space counters (1 thread)
#       pitfall      CSR with column-major B (inner-product + AVX2 gathers) vs row-major B
#       sustained    follow-up: 8T tiled dense back to back ~60 s, clock and package temperature
#       smt          follow-up: 8T tiled dense with SMT siblings 11..18 idle vs busy (yes spinners)
#       dense8t      follow-up: tiled dense 1-8T, scaling-path vs break-even-path settings, interleaved
#       tests        `make test` (scripts/validate.sh, development CPUs 0/10, NOT under the lock),
#                    output kept as data/raw/tests/<run>/validate.txt for the report's pass counts
#   scripts/run.sh process      re-run scripts/process.py on the committed raw data only
#
# Every timed run must hold the shared lock (see ../README.md):
#   flock -w 3600 /tmp/claude-1000/s/135918132432/scratchpad/bench.lock scripts/run.sh <experiment>
#
# Each experiment writes data/raw/<experiment>/<YYYYmmdd-HHMMSS>/ with
#   raw.csv       one row per timed repetition (bench.c / probe.c schema)
#   env.txt       00_common/code/scripts/collect_env.sh + load average before the run
#   build.txt     git state, compiler, CFLAGS, OpenMP environment
#   commands.txt  every benchmark command, in execution order
# and then runs scripts/process.py, which rebuilds data/processed/*.csv from ALL raw runs
# (the newest run of each experiment wins).
#
# Pinning: the process runs under `taskset -c $CPUS` (default 1-9: the nine physical cores other
# than core 0, whose SMT siblings 10..19 stay idle) and OpenMP threads are bound one per
# physical core with OMP_PLACES={1},{2},...,{9} and OMP_PROC_BIND=close, so T threads use
# cores 1..T. CPU 0/10 are left to development work.
#
# Repetitions are interleaved: the outer loop is the repetition ("round"), the inner loop the
# configurations, each a separate process with its own warm-up call, so slow drift (turbo,
# thermal, other agents) spreads over all configurations instead of biasing one.
#
# Knobs (environment): REPS (5 rounds), MIN_TIME (0.05 s per repetition), SEED (20261210),
# CPUS (1-9), TILE (CSR register-tile width used outside the tile sweep, default 64),
# SCHED / CHUNK (CSR schedule outside the schedule experiment: dynamic / 1; the scaling run of 2026-12-10 used dynamic / 16, chosen before the schedule data existed).
# QUICK=1 DATA=<scratch dir> trims every sweep for a smoke test (NOT for real data).
set -euo pipefail

cd "$(dirname "$0")/.."
ROOT="$(pwd)"
CODE_COMMON="$(cd ../../00_common/code && pwd)"
BENCH="$ROOT/build/mmbench"
PROBE="$ROOT/build/mmprobe"
DATA="${DATA:-$ROOT/data}"

REPS="${REPS:-5}"
MIN_TIME="${MIN_TIME:-0.05}"
SEED="${SEED:-20261210}"
CPUS="${CPUS:-1-9}"
TILE="${TILE:-64}"
SCHED="${SCHED:-dynamic}"
CHUNK="${CHUNK:-1}"
QUICK="${QUICK:-0}"
TS="$(date +%Y%m%d-%H%M%S)"

DEFAULT_PLACES='{1},{2},{3},{4},{5},{6},{7},{8},{9}'   # (a literal "${X:-{1},...}" would end at the first "}")
export OMP_PLACES="${OMP_PLACES:-$DEFAULT_PLACES}"
export OMP_PROC_BIND="${OMP_PROC_BIND:-close}"
export OMP_WAIT_POLICY="${OMP_WAIT_POLICY:-active}"   # dedicated cores while we hold the lock
export OMP_DYNAMIC=false

if [ "$QUICK" = 1 ]; then
  REPS=2; MIN_TIME=0.01
  [ "$DATA" != "$ROOT/data" ] || { echo "QUICK=1 needs DATA=<scratch dir>" >&2; exit 2; }
fi

need() {
  [ -x "$BENCH" ] && [ -x "$PROBE" ] || { echo "run 'make' in $ROOT first" >&2; exit 1; }
}

start_experiment() {
  EXP="$1"
  RAWDIR="$DATA/raw/$EXP/$TS"; mkdir -p "$RAWDIR"
  RAW="$RAWDIR/raw.csv"; : > "$RAW"
  echo "[$EXP] -> $RAWDIR"
  {
    echo "load average before run: $(cat /proc/loadavg)"
    echo "lock: ${FLOCK_NOTE:-run under flock on the shared bench.lock (see README)}"
    "$CODE_COMMON/scripts/collect_env.sh" 2>/dev/null || true
    echo "AnonHugePages (system): $(awk '/AnonHugePages/{print $2" kB"}' /proc/meminfo)"
    echo "cpu MHz now (scaling_cur_freq, cores 1..9): $(for c in 1 2 3 4 5 6 7 8 9; do cat /sys/devices/system/cpu/cpu$c/cpufreq/scaling_cur_freq 2>/dev/null; done | paste -sd' ')"
  } > "$RAWDIR/env.txt"
  {
    echo "experiment: $EXP"
    echo "timestamp:  $TS"
    echo "git commit: $(git -C "$ROOT" rev-parse HEAD 2>/dev/null || echo unknown)"
    echo "git dirty:  $(git -C "$ROOT" status --porcelain -- . 2>/dev/null | wc -l) changed path(s) under code/"
    echo "src sha256: $(cat "$ROOT"/src/*.c "$ROOT"/src/*.h "$ROOT"/Makefile | sha256sum | cut -d' ' -f1)"
    echo "compiler:   $(${CC:-gcc} --version 2>/dev/null | head -1)"
    echo "CFLAGS:     $(make -s -C "$ROOT" print-cflags 2>/dev/null)"
    echo "OMP_PLACES=$OMP_PLACES OMP_PROC_BIND=$OMP_PROC_BIND OMP_WAIT_POLICY=$OMP_WAIT_POLICY"
    echo "taskset CPUS=$CPUS REPS=$REPS MIN_TIME=$MIN_TIME SEED=$SEED TILE=$TILE SCHED=$SCHED CHUNK=$CHUNK QUICK=$QUICK"
    echo "THP enabled: $(cat /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null)"
    echo "perf_event_paranoid: $(cat /proc/sys/kernel/perf_event_paranoid 2>/dev/null)"
  } > "$RAWDIR/build.txt"
  : > "$RAWDIR/commands.txt"
  HEADER_DONE=0
}

# b <bench args...>: one timed process (warm-up + 1 repetition), rows appended to raw.csv
b() {
  local cmd=(taskset -c "$CPUS" "$BENCH" --seed "$SEED" --reps 1 --min-time "$MIN_TIME" "$@")
  echo "${cmd[*]}" >> "$RAWDIR/commands.txt"
  if [ "$HEADER_DONE" = 0 ]; then "${cmd[@]}" --header >> "$RAW"; HEADER_DONE=1
  else "${cmd[@]}" >> "$RAW"; fi
}
p() {
  local cmd=(taskset -c "$CPUS" "$PROBE" --reps 1 "$@")
  echo "${cmd[*]}" >> "$RAWDIR/commands.txt"
  if [ "$HEADER_DONE" = 0 ]; then "${cmd[@]}" --header >> "$RAW"; HEADER_DONE=1
  else "${cmd[@]}" >> "$RAW"; fi
}
finish() {
  echo "[$EXP] done: $(($(wc -l < "$RAW") - 1)) rows; load average after: $(cat /proc/loadavg)" | tee -a "$RAWDIR/env.txt"
}
# bs: like b, but snapshots the per-CPU counters of /proc/stat before and after the call (row index,
# phase, cpuN fields) so process.py can tell how busy the SMT siblings (11..19) of the measured cores
# were during each sample (A2_02 follow-up).
bs() {
  local i; i=$(($(wc -l < "$RAW")))
  awk -v i="$i" -v ph=pre '/^cpu[0-9]/{print i","ph","$1","$2+$3+$4+$7+$8","$5+$6}' /proc/stat >> "$RAWDIR/procstat.csv"
  b "$@"
  awk -v i="$i" -v ph=post '/^cpu[0-9]/{print i","ph","$1","$2+$3+$4+$7+$8","$5+$6}' /proc/stat >> "$RAWDIR/procstat.csv"
}
csr() { b --op csr --sched "$SCHED" --chunk "$CHUNK" "$@"; }

# ------------------------------------------------------------------ experiments
exp_probes() {
  start_experiment probes
  local ts=(1 2 4 8 9)
  for r in $(seq "$REPS"); do
    for t in "${ts[@]}"; do
      p --kind fma --threads "$t"
      p --kind stream --threads "$t" --n $((QUICK == 1 ? 1 << 22 : 1 << 25))
      p --kind stream --threads "$t" --n $((1 << 20)) --passes 400 --suffix _l3   # 3 x 4 MiB: L3-resident
    done
  done
  finish
}

exp_baseline() {
  start_experiment baseline
  local ns=(1024 2048); [ "$QUICK" = 1 ] && ns=(256)
  for r in $(seq "$REPS"); do
    for n in "${ns[@]}"; do
      for v in scalar simd tiled; do b --tag baseline --op dense --variant "$v" --M "$n" --N "$n" --K "$n" --threads 1; done
    done
    local n=${ns[-1]}
    for d in 0.01 0.1; do
      b --tag baseline --op csr --variant scalar --M "$n" --N "$n" --K "$n" --density "$d" --threads 1
      for w in 8 16 32 64 0; do
        b --tag baseline --op csr --variant simd --tile "$w" --M "$n" --N "$n" --K "$n" --density "$d" --threads 1
      done
    done
  done
  finish
}

exp_schedule() {
  start_experiment schedule
  local n=2048; [ "$QUICK" = 1 ] && n=256
  for r in $(seq "$REPS"); do
    for g in powerlaw uniform; do
      for d in 0.01 0.05; do
        for t in 1 2 4 8 9; do
          b --tag schedule --op csr --variant simd --tile "$TILE" --gen "$g" --M "$n" --N "$n" --K "$n" \
            --density "$d" --threads "$t" --sched static
          [ "$t" = 1 ] && continue
          for c in 1 16 64; do
            b --tag schedule --op csr --variant simd --tile "$TILE" --gen "$g" --M "$n" --N "$n" --K "$n" \
              --density "$d" --threads "$t" --sched dynamic --chunk "$c"
          done
        done
      done
    done
  done
  finish
}

exp_scaling() {
  start_experiment scaling
  local n=2048; [ "$QUICK" = 1 ] && n=256
  for r in $(seq "$REPS"); do
    for t in 1 2 4 8 9; do
      for v in scalar simd tiled; do b --tag scaling --op dense --variant "$v" --M "$n" --N "$n" --K "$n" --threads "$t"; done
      for d in 0.01 0.1; do
        csr --tag scaling --variant scalar --M "$n" --N "$n" --K "$n" --density "$d" --threads "$t"
        csr --tag scaling --variant simd --tile "$TILE" --M "$n" --N "$n" --K "$n" --density "$d" --threads "$t"
      done
    done
  done
  finish
}

# dense8t: follow-up (prompt A2_02). Resolves the 8-thread tiled-dense discrepancy between the
# scaling run (~600 GFLOP/s) and the break-even run (~790). Both harness paths are re-run side by
# side, interleaved: every repetition runs every configuration once, in an order rotated by the
# repetition index. Configurations (tag = path):
#   scal   scaling path:   fully dense A (density 1), default counters (cycles), T = 1 2 4 8
#   brk    break-even path: uniform A at density 1 %, --counters llc,          T = 1 2 4 8
#   x_*    8T only, crossing the two factors that differ (A's zero fraction, counter set):
#          d=1 + llc, d=1 % + cycles, d=50 % + llc, d=0.1 % + llc
exp_dense8t() {
  start_experiment dense8t
  local n=2048 reps=7; [ "$QUICK" = 1 ] && { n=256; reps=2; }
  local cfgs=()
  for t in 1 2 4 8; do
    cfgs+=("scal|--density 1|--counters cycles|$t")
    cfgs+=("brk|--gen uniform --density 0.01|--counters llc|$t")
  done
  cfgs+=("x_d1_llc|--density 1|--counters llc|8" "x_d0.01_cyc|--gen uniform --density 0.01|--counters cycles|8"
         "x_d0.5_llc|--gen uniform --density 0.5|--counters llc|8" "x_d0.001_llc|--gen uniform --density 0.001|--counters llc|8")
  local nc=${#cfgs[@]}
  echo "row,phase,cpu,busy_ticks,idle_ticks" > "$RAWDIR/procstat.csv"
  for r in $(seq "$reps"); do
    for k in $(seq 0 $((nc - 1))); do
      IFS='|' read -r tag dens ctr t <<< "${cfgs[$(( (k + 5 * (r - 1)) % nc ))]}"
      # shellcheck disable=SC2086
      bs --tag "$tag" --op dense --variant tiled --M "$n" --N "$n" --K "$n" $dens $ctr --threads "$t"
    done
  done
  finish
}

# sustained: follow-up (prompt A2_02). 8-thread tiled dense back to back for ~60 s (>= 1 s per
# sample) to test whether sustained all-core load lowers the clock (thermal / power limit).
# The package temperature (coretemp temp1, readable without root) is logged before every sample.
exp_sustained() {
  start_experiment sustained
  local n=2048 k=60; [ "$QUICK" = 1 ] && { n=256; k=3; }
  local hw lab tf=/dev/null; hw=$(grep -l coretemp /sys/class/hwmon/hwmon*/name 2>/dev/null | head -1); hw=${hw%/name}
  lab=$(grep -l "Package" "$hw"/temp*_label 2>/dev/null | head -1); [ -n "$lab" ] && tf=${lab%_label}_input
  echo "i,t_s,pkg_temp_mC,cur_khz_cpu1_8" > "$RAWDIR/temps.csv"
  local t0; t0=$(date +%s.%N)
  for i in $(seq "$k"); do
    echo "$i,$(echo "$(date +%s.%N) - $t0" | bc),$(cat "$tf" 2>/dev/null || echo NA),NA" >> "$RAWDIR/temps.csv"
    # kernel's frequency estimate (APERF/MPERF) of cores 1..8, sampled in the middle of the call
    ( sleep 0.6; echo "$i,$(for c in 1 2 3 4 5 6 7 8; do cat /sys/devices/system/cpu/cpu$c/cpufreq/scaling_cur_freq; done | paste -sd' ')" >> "$RAWDIR/curfreq.csv" ) &
    MIN_TIME=1 b --tag sustained --op dense --variant tiled --M "$n" --N "$n" --K "$n" --threads 8
  done
  finish
}

# smt: follow-up (prompt A2_02). Controlled test of SMT-sibling interference: 8T tiled dense with the
# siblings 11..18 of the measured cores 1..8 idle vs. each running a `yes > /dev/null` spinner
# (integer, no AVX), interleaved, 7 repetitions. CPUs 11..18 belong to our locked cores; 0/10 untouched.
exp_smt() {
  start_experiment smt
  local n=2048 reps=7; [ "$QUICK" = 1 ] && { n=256; reps=2; }
  echo "row,phase,cpu,busy_ticks,idle_ticks" > "$RAWDIR/procstat.csv"
  local pids=()
  trap 'kill "${pids[@]}" 2>/dev/null || true' EXIT
  for r in $(seq "$reps"); do
    for mode in idle busy; do
      if [ "$mode" = busy ]; then
        pids=(); for c in 11 12 13 14 15 16 17 18; do taskset -c "$c" yes > /dev/null & pids+=($!); done
        echo "spinners: taskset -c <11..18> yes > /dev/null (pids ${pids[*]})" >> "$RAWDIR/commands.txt"
        sleep 0.2
      fi
      bs --tag "smt_$mode" --op dense --variant tiled --M "$n" --N "$n" --K "$n" --threads 8
      if [ "$mode" = busy ]; then kill "${pids[@]}" 2>/dev/null || true; wait "${pids[@]}" 2>/dev/null || true; fi
    done
  done
  finish
}

exp_breakeven() {
  start_experiment breakeven
  local dens_u=(0.001 0.002 0.005 0.01 0.02 0.05 0.1 0.2 0.3 0.5)
  local dens_s=(0.001 0.005 0.01 0.02 0.05 0.1 0.2 0.5)
  local n=2048 m=4096 nr=256
  if [ "$QUICK" = 1 ]; then n=256; m=512; nr=64; dens_u=(0.01 0.3); dens_s=(0.05); fi
  for r in $(seq "$REPS"); do
    for t in 1 8; do
      for g in uniform powerlaw banded; do
        local dl=("${dens_s[@]}"); [ "$g" = uniform ] && dl=("${dens_u[@]}")
        for d in "${dl[@]}"; do
          b --tag sq --op dense --variant tiled --gen "$g" --M "$n" --N "$n" --K "$n" --density "$d" --threads "$t" --counters llc
          for w in "$TILE" 0; do
            csr --tag sq --variant simd --tile "$w" --gen "$g" --M "$n" --N "$n" --K "$n" --density "$d" --threads "$t" --counters llc
          done
        done
      done
      for d in "${dens_u[@]}"; do
        b --tag rect --op dense --variant tiled --M "$m" --N "$nr" --K "$m" --density "$d" --threads "$t" --counters llc
        for w in "$TILE" 0; do
          csr --tag rect --variant simd --tile "$w" --M "$m" --N "$nr" --K "$m" --density "$d" --threads "$t" --counters llc
        done
      done
    done
  done
  finish
}

exp_working_set() {
  start_experiment working_set
  local ns=(48 64 96 128 192 256 384 512 768 1024 1536 2048 3072 4096)
  [ "$QUICK" = 1 ] && ns=(64 256 512)
  for r in $(seq "$REPS"); do
    for n in "${ns[@]}"; do
      [ "$n" -le 2048 ] && b --tag ws --op dense --variant simd --M "$n" --N "$n" --K "$n" --threads 1 --counters llc
      b --tag ws --op dense --variant tiled --M "$n" --N "$n" --K "$n" --threads 1 --counters llc
      csr --tag ws --variant simd --tile "$TILE" --M "$n" --N "$n" --K "$n" --density 0.01 --threads 1 --counters llc
    done
  done
  # cross-check of the in-process counters with the perf tool itself (whole process, :u events)
  if command -v perf >/dev/null; then
    for n in 512 2048; do
      for v in simd tiled; do
        local cmd=(perf stat -x, -e cycles:u,instructions:u,LLC-loads:u,LLC-load-misses:u -o "$RAWDIR/perf_${v}_${n}.txt"
                   taskset -c "$CPUS" "$BENCH" --seed "$SEED" --reps 1 --min-time "$MIN_TIME" --tag ws_perf
                   --op dense --variant "$v" --M "$n" --N "$n" --K "$n" --threads 1 --counters none)
        echo "${cmd[*]}" >> "$RAWDIR/commands.txt"
        "${cmd[@]}" --header > "$RAWDIR/perf_${v}_${n}.csv"
      done
    done
  fi
  finish
}

exp_pitfall() {
  start_experiment pitfall
  local n=2048; [ "$QUICK" = 1 ] && n=256
  for r in $(seq "$REPS"); do
    for t in 1 8; do
      for d in 0.001 0.01 0.05; do
        csr --tag layout --variant simd --tile "$TILE" --M "$n" --N "$n" --K "$n" --density "$d" --threads "$t" --counters llc
        csr --tag layout --variant scalar --M "$n" --N "$n" --K "$n" --density "$d" --threads "$t" --counters llc
        csr --tag layout --variant scalar --layout col --M "$n" --N "$n" --K "$n" --density "$d" --threads "$t" --counters llc
        csr --tag layout --variant simd --layout col --M "$n" --N "$n" --K "$n" --density "$d" --threads "$t" --counters llc
      done
    done
  done
  finish
}

exp_tests() {
  start_experiment tests
  echo "make test (scripts/validate.sh) on CPUs 0,10" >> "$RAWDIR/commands.txt"
  VALIDATE_OUT="$RAWDIR/validate" taskset -c 0,10 make -s -C "$ROOT" test > "$RAWDIR/validate.txt" 2>&1 \
    || echo "[tests] FAILURES, see $RAWDIR/validate.txt" >&2
  rm -f "$RAW"
  tail -8 "$RAWDIR/validate.txt"
}

need
[ $# -ge 1 ] || { sed -n '2,12p' "$0"; exit 2; }
for e in "$@"; do
  case "$e" in
    probes|baseline|schedule|scaling|breakeven|working_set|pitfall|dense8t|sustained|smt|tests) "exp_$e" ;;
    process) ;;
    all) for x in probes baseline schedule scaling breakeven working_set pitfall; do "exp_$x"; done ;;
    *) echo "unknown experiment: $e" >&2; exit 2 ;;
  esac
done
[ "$QUICK" = 1 ] || python3 "$ROOT/scripts/process.py"
