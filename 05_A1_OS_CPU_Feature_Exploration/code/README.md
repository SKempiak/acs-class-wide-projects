# Project A1 — Advanced OS and CPU Feature Exploration

Two mechanisms and one interaction, measured on an Intel i9-10900F (Comet Lake, SMT on, no root):

1. **SMT co-scheduling via CPU affinity** — a primary thread pinned to CPU 2 runs alone, with a
   co-runner on its SMT sibling (CPU 12) or on another physical core (CPU 3).
2. **Transparent huge pages and the TLB** — random-access kernels on 4 KiB vs 2 MiB pages
   (`madvise` before first touch, verified in `/proc/self/smaps`), footprint 1 MiB – 4 GiB, plus
   the cost side (first-touch time, fault-latency tail, sparse-touch memory bloat).
3. **Interaction SMT × TLB** — the chase with a TLB-hungry or compute-only sibling, on 4 KiB vs
   2 MiB pages, with page-walk counters per access.

The report is `../latex/` (`make a1` from the repository root).

## Files

| File | Purpose |
|---|---|
| `src/a1.h` | Page-policy allocation + smaps verification, Sattolo ring, kernels, `perf_event_open` groups, co-run harness (barrier, common window, overlap check, GPE-burst sync) |
| `src/a1bench.c` | The benchmark for mechanism 1, mechanism 2 and the interaction (one CSV row per window) |
| `src/faultbench.c` | First-touch / page-fault cost and sparse-touch bloat, 4k vs 2m vs default |
| `src/a1test.c` | Correctness and sanity checks (`make test`) |
| `src/stolenprobe.c` | Spins on two cores and reports the fraction of each window the core actually ran user code (`ref-cycles:u` / TSC), with and without GPE-burst sync — evidence for firmware stolen time |
| `scripts/run.sh` | One sub-command per experiment; writes `data/raw/<exp>/<timestamp>/` |
| `scripts/validate.sh` | `make test`: a1test, ASan/UBSan and TSan builds, a1bench/faultbench smoke checks, `perf stat` cross-check |
| `scripts/process.py` | Raw → `data/processed/*.csv` (Python 3 stdlib only; median and IQR) |

## Build and test

```
make            # build/a1bench build/faultbench build/a1test build/stolenprobe (gcc -O2 -march=native, -Wall -Wextra)
taskset -c 0,10 make test
```

## Run

Timed runs on the shared test machine hold the shared lock and avoid CPUs 0/10:

```
flock -w 3600 /tmp/claude-1000/s/135918132432/scratchpad/bench.lock scripts/run.sh smt_pairs
#   … likewise smt_sweep, thp_sweep, fault, interaction, pitfall  (or `scripts/run.sh all` alone)
scripts/run.sh process                      # -> data/processed/
../../00_common/code/scripts/sync_data.sh 05_A1_OS_CPU_Feature_Exploration   # -> ../latex/data/
make -C ../.. a1                            # report
```

| Experiment | What it measures | Report section |
|---|---|---|
| `smt_pairs` | slowdown matrix: 6 primary kernels × 6 co-runners × {sibling, other core} | Mechanism 1 |
| `smt_ports` | follow-up: FMA pairs with execution-port counters (port 0/1/5 uops) | Mechanism 1 |
| `smt_sweep` | pointer chase 16 KiB – 256 MiB, alone / sibling / other core | Mechanism 1 |
| `thp_sweep` | chase + gather, 4k vs 2m, 1 MiB – 4 GiB, walk counters | Mechanism 2 |
| `fault` | first-touch time, per-touch latency tail, bloat | Mechanism 2 (cost) |
| `interaction` | chase (2 MiB pages) + {TLB-hungry, other-page-size, FMA} co-runner, 256 MiB – 3 GiB | Interaction |
| `interaction4k` | the same with the primary on 4 KiB pages (merged with `interaction` by process.py) | Interaction |
| `pitfall` | page policy without/late `madvise`; unpinned pairs; GPE sync on/off; `stolenprobe` | AI-resilience checkpoint |

## Knobs

Environment variables of `run.sh`: `REPS=7` (repetitions), `REPS_TLB=5` (thp_sweep, interaction,
each with two counter sets), `MS=200` (window), `WARM_MS=50`, `CPU=2 SIB=12 OTHER=3`,
`CPUSET=1-9,11-19`, `SEED=20261210`, `GPE_SYNC=0` (free-running windows; 1 = start each window after an ACPI
burst, the superseded design of the first batch). `a1bench --help`-style usage is printed on a bad option;
the main options are `--kernels`, `--bytes`, `--pages 4k,2m,default,late`, `--co none,chase@1g:4k,…`,
`--place sib,other,unpinned`, `--ev cache,tlb,stlb,mem,ports,ports2`, `--gpe-sync 1|0`.

## Data layout

```
data/raw/<experiment>/<YYYYmmdd-HHMMSS>/raw.csv       one row per measured window (a1bench/faultbench output)
data/raw/<experiment>/<YYYYmmdd-HHMMSS>/env.txt       environment, load average and top processes before/after
data/raw/<experiment>/<YYYYmmdd-HHMMSS>/commands.txt  exact commands
data/raw/superseded/                                   first run (wall clock only) and the GPE-synchronised batch (-> sync_*.csv, rerun_compare.csv)
data/raw/validate/                                     saved `make test` output
data/processed/*.csv                                   inputs of every figure, table and quoted number
```

Key raw columns: `ns_per_op`, `cycles_per_op` (and every other counter `*_per_op`; `nan` when not
in the row's event set), `ghz` (= cycles:u / wall time), `pin_ok`, `cpu_start/cpu_end`,
`overlap` (fraction of the primary's window the co-runner was active), `ctxsw`, `thp_kib` /
`buf_kib` (huge pages actually granted), `gpe` (ACPI events inside the window), `run_frac`
(= ref-cycles:u / (wall × TSC): fraction of the window the core ran user code; firmware stolen
time lowers it) and `core_ghz` (= cycles / ref-cycles × TSC). The report uses
`nsr = ns_per_op × run_frac`, the time per operation while the core was running.
