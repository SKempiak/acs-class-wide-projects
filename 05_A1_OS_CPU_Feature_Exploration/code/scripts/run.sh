#!/usr/bin/env bash
# run.sh — experiment driver for Project A1 (SMT co-scheduling, THP/TLB, and their interaction).
#
#   scripts/run.sh <experiment>     one of:
#       smt_pairs     Mechanism 1: slowdown matrix, primary kernel x co-runner kernel, sibling vs other core
#       smt_ports     Mechanism 1 follow-up: FMA pairs with per-port dispatch counters
#       smt_sweep     Mechanism 1: pointer-chase working-set sweep, alone / sibling / other core
#       thp_sweep     Mechanism 2: chase + gather, 4 KiB vs 2 MiB pages, footprint 1 MiB .. 4 GiB
#       fault         Mechanism 2 cost side: first-touch time, fault latency tail, sparse-touch bloat
#       interaction   SMT x TLB: chase with TLB-hungry / compute-only co-runner, primary on 2 MiB pages
#       interaction4k the same with the primary on 4 KiB pages
#       pitfall       AI-resilience checkpoint: page policy without/late madvise; unpinned "SMT" pairs;
#                     windows with vs. without ACPI-GPE-burst synchronisation (firmware stolen time)
#   scripts/run.sh all              every experiment above, in that order
#   scripts/run.sh process          scripts/process.py: newest raw run of each experiment -> data/processed
#
# Timed runs on the shared machine must hold the shared lock and avoid CPUs 0/10:
#   flock -w 3600 /tmp/claude-1000/s/135918132432/scratchpad/bench.lock scripts/run.sh smt_pairs
# This script runs every benchmark under `taskset -c $CPUSET` (default 1-9,11-19), with the
# primary thread on CPU $CPU (2), its SMT sibling $SIB (12) and another physical core $OTHER (3).
#
# Each run writes data/raw/<experiment>/<YYYYmmdd-HHMMSS>/{raw.csv,env.txt,commands.txt}.
# Knobs (environment): REPS=7 REPS_TLB=5 (thp_sweep, interaction) MS=200 WARM_MS=50 CPU=2 SIB=12 OTHER=3 CPUSET=1-9,11-19 SEED=20261210
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT="$(pwd)"
COMMON="$(cd ../../00_common/code && pwd)"
BENCH="$ROOT/build/a1bench"; FAULT="$ROOT/build/faultbench"
REPS="${REPS:-7}"; MS="${MS:-200}"; WARM_MS="${WARM_MS:-50}"
CPU="${CPU:-2}"; SIB="${SIB:-12}"; OTHER="${OTHER:-3}"; CPUSET="${CPUSET:-1-9,11-19}"
SEED="${SEED:-20261210}"
# GPE_SYNC=0 (default): free-running windows. 1 = start each window after an ACPI burst (the
# superseded design of the first batch; the pitfall experiment shows why it was dropped).
GPE_SYNC="${GPE_SYNC:-0}"
TS="$(date +%Y%m%d-%H%M%S)"

need() { for b in "$BENCH" "$FAULT"; do [ -x "$b" ] || { echo "missing $b; run make" >&2; exit 1; }; done; }

start() {
  EXP="$1"
  RAWDIR="$ROOT/data/raw/$EXP/$TS"; mkdir -p "$RAWDIR"
  RAW="$RAWDIR/raw.csv"; : > "$RAW"
  CMDS="$RAWDIR/commands.txt"; : > "$CMDS"
  echo "[$EXP] -> $RAWDIR"
  {
    echo "# experiment: $EXP   start: $(date -Is)"
    echo "# load average BEFORE the run: $(cat /proc/loadavg)"
    "$COMMON/scripts/collect_env.sh" 2>/dev/null || true
    echo "# THP enabled: $(cat /sys/kernel/mm/transparent_hugepage/enabled)"
    echo "# THP defrag:  $(cat /sys/kernel/mm/transparent_hugepage/defrag)"
    echo "# khugepaged defrag: $(cat /sys/kernel/mm/transparent_hugepage/khugepaged/defrag)"
    echo "# nr_hugepages: $(cat /proc/sys/vm/nr_hugepages)"
    echo "# SMT active: $(cat /sys/devices/system/cpu/smt/active 2>/dev/null)  siblings of CPU $CPU: $(cat /sys/devices/system/cpu/cpu$CPU/topology/thread_siblings_list)"
    echo "# CPU $CPU / $SIB / $OTHER core_id: $(cat /sys/devices/system/cpu/cpu{$CPU,$SIB,$OTHER}/topology/core_id | paste -sd/)"
    echo "# governor: $(cat /sys/devices/system/cpu/cpu$CPU/cpufreq/scaling_governor)  EPP: $(cat /sys/devices/system/cpu/cpu$CPU/cpufreq/energy_performance_preference 2>/dev/null)  no_turbo: $(cat /sys/devices/system/cpu/intel_pstate/no_turbo 2>/dev/null)"
    echo "# scaling_cur_freq (kHz) CPU $CPU/$SIB/$OTHER: $(cat /sys/devices/system/cpu/cpu{$CPU,$SIB,$OTHER}/cpufreq/scaling_cur_freq | paste -sd/)"
    echo "# perf_event_paranoid: $(cat /proc/sys/kernel/perf_event_paranoid)  nmi_watchdog: $(cat /proc/sys/kernel/nmi_watchdog)"
    grep -E 'MemTotal|MemAvailable|AnonHugePages' /proc/meminfo | sed 's/^/# /'
    echo "# git: $(git -C "$ROOT" rev-parse --short HEAD 2>/dev/null) $(git -C "$ROOT" status --porcelain -- . 2>/dev/null | wc -l) modified/untracked files under code/"
    echo "# build: $(make -s -C "$ROOT" print-cflags)"
    echo "# knobs: REPS=$REPS MS=$MS WARM_MS=$WARM_MS CPU=$CPU SIB=$SIB OTHER=$OTHER CPUSET=$CPUSET SEED=$SEED"
    echo "# note: CPUs 0/10 are the shared development CPUs (other agents' builds); timed runs hold a lock"
    echo "# top CPU consumers before the run (pid psr %cpu elapsed command):"
    ps -eo pid,psr,pcpu,etime,comm --sort=-pcpu | head -12 | sed 's/^/#   /'
  } > "$RAWDIR/env.txt" 2>&1
}
finish() {
  { echo "# end: $(date -Is)  load average after: $(cat /proc/loadavg)"
    echo "# top CPU consumers after the run:"
    ps -eo pid,psr,pcpu,etime,comm --sort=-pcpu | head -12 | sed 's/^/#   /'; } >> "$RAWDIR/env.txt"
}

# b <args>: one a1bench invocation appended to raw.csv (header only for the first one).
b() {
  local hdr=(); [ -s "$RAW" ] || hdr=(--header)
  local cmd=(taskset -c "$CPUSET" "$BENCH" --cpu "$CPU" --sib "$SIB" --other "$OTHER" --reps "$REPS"
             --ms "$MS" --warm-ms "$WARM_MS" --seed "$SEED" --gpe-sync "$GPE_SYNC" "$@" "${hdr[@]}")
  echo "${cmd[*]}" >> "$CMDS"
  "${cmd[@]}" >> "$RAW"
}

# ---------------------------------------------------------------- experiments
# Kernel specs for the SMT matrix: name@footprint. 2 MiB pages so the TLB does not confound
# the cache/port effects (the TLB is studied separately below).
SMT_SPECS="fma_dep fma_indep chase@16k chase@192k chase@512m stream@512m"
smt_pairs() {
  start smt_pairs
  local co="none"; for s in $SMT_SPECS; do co="$co,$s"; done
  for s in $SMT_SPECS; do
    local k="${s%@*}" bytes=1m; [ "$s" != "$k" ] && bytes="${s#*@}"
    b --tag "$s" --kernels "$k" --bytes "$bytes" --pages 2m --co "$co" --place sib,other --ev cache
  done
  finish
}

# Follow-up to smt_pairs: per-port dispatch counters for the FMA pairs (why does a fma_dep sibling
# slow fma_indep by 1.37x when it uses only 1/8 of the FMA ports?).
smt_ports() {
  start smt_ports
  b --tag ports --kernels fma_indep,fma_dep --co none,fma_dep,fma_indep,chase@16k --pages 2m --place sib --ev ports,ports2
  finish
}

SWEEP_SIZES="16k 32k 64k 96k 128k 160k 192k 224k 256k 384k 512k 1m 2m 4m 8m 16m 64m 256m"
smt_sweep() {
  start smt_sweep
  for s in $SWEEP_SIZES; do
    b --tag "chase@$s" --kernels chase --bytes "$s" --pages 2m --co none,chase --place sib,other --ev cache
  done
  finish
}

THP_SIZES="1m 2m 4m 8m 16m 32m 64m 128m 256m 512m 1g 2g 4g"
thp_sweep() {
  local REPS="${REPS_TLB:-5}"   # 2 event sets x 5 reps = 10 windows per point (fits the 15-min lock budget)
  start thp_sweep
  for s in $THP_SIZES; do
    b --tag "thp@$s" --kernels chase,gather --bytes "$s" --pages 4k,2m --co none --ev tlb,stlb
  done
  finish
}

fault() {
  start fault
  local cmd=(taskset -c "$CPUSET" "$FAULT" --cpu "$CPU" --bytes 64m,256m,1g,4g --pages 4k,2m,default
             --modes dense,sparse --stride 2m --reps "$REPS" --header)
  echo "${cmd[*]}" >> "$CMDS"
  "${cmd[@]}" >> "$RAW"
  finish
}

# Interaction: the primary chase with (i) a TLB-hungry co-runner (same kernel, own buffer of the
# same size and page size), (ii) the same with the OTHER page size, (iii) compute only (fma_indep),
# each on the SMT sibling and on another physical core.
interaction() {
  local REPS="${REPS_TLB:-5}"
  start interaction
  for f in 256m 512m 1g 1536m 2g; do
    b --tag "int@$f" --kernels chase --bytes "$f" --pages 2m --co none,chase,chase:4k,fma_indep --place sib,other --ev tlb,stlb
  done
  b --tag "int@3g" --kernels chase --bytes 3g --pages 2m --co none,chase,fma_indep --place sib,other --ev tlb,stlb
  finish
}

# The 4 KiB-page primary of the interaction, at the same footprints as the 2 MiB rows (a separate
# lock acquisition; process.py merges the newest interaction and interaction4k runs).
interaction4k() {
  local REPS="${REPS_TLB:-5}"
  start interaction4k
  for f in 256m 512m 1g 1536m 2g; do
    b --tag "int4k@$f" --kernels chase --bytes "$f" --pages 4k --co none,chase,chase:2m,fma_indep --place sib,other --ev tlb,stlb
  done
  b --tag "int4k@3g" --kernels chase --bytes 3g --pages 4k --co none,chase,fma_indep --place sib,other --ev tlb,stlb
  finish
}

pitfall() {
  start pitfall
  # (a) page policy: "4k" without madvise (THP=always) or with madvise after first touch.
  for f in 64m 1g; do
    b --tag "pages@$f" --kernels chase --bytes "$f" --pages 4k,2m,default,late --co none --ev tlb
  done
  # (b) "SMT interference" measured with unpinned threads (the scheduler picks the CPUs).
  REPS=$((REPS * 2)) b --tag unpinned --kernels fma_indep --co fma_indep --place sib,other,unpinned --ev cache
  REPS=$((REPS * 2)) b --tag unpinned --kernels chase --bytes 192k --pages 2m --co chase --place sib,other,unpinned --ev cache
  # (c) firmware stolen time: identical L1-resident runs with and without GPE-burst synchronisation.
  REPS=30 b --tag gpesync --kernels chase --bytes 16k --pages 2m --co none --ev cache --gpe-sync 1
  REPS=30 b --tag nosync --kernels chase --bytes 16k --pages 2m --co none --ev cache --gpe-sync 0
  # (d) where the missing wall time goes: spin on CPU $CPU and $OTHER, ref-cycles vs getrusage vs IRQs.
  local cmd=(taskset -c "$CPUSET" "$ROOT/build/stolenprobe" --cpu "$CPU" --cpu2 "$OTHER" --windows 60 --ms "$MS" --header)
  echo "${cmd[*]} > stolen.csv" >> "$CMDS"
  "${cmd[@]}" > "$RAWDIR/stolen.csv"
  finish
}

process() { python3 "$ROOT/scripts/process.py"; }

need
case "${1:-}" in
  smt_pairs|smt_ports|smt_sweep|thp_sweep|fault|interaction|interaction4k|pitfall) "$1" ;;
  all) smt_pairs; smt_ports; smt_sweep; thp_sweep; fault; interaction; interaction4k; pitfall ;;
  process) process ;;
  *) sed -n '2,20p' "$0"; exit 1 ;;
esac
