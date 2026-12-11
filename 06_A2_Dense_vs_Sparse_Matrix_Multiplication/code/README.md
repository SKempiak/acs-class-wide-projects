# Project A2 — Dense vs. Sparse Matrix Multiplication (code)

Dense GEMM (scalar, SIMD, cache-blocked SIMD) and our own CSR-SpMM (scalar, SIMD with a register
tile over N, column-major-B variant) in C with AVX2/FMA intrinsics and OpenMP, plus dense→CSR
conversion, a CSR validator, seeded sparsity generators, roofline probes, a correctness suite and
the experiment scripts. The report is in `../latex/` (`make a2` from the repository root).

## Build and test

```
make                 # build/mmbench, build/mmprobe, build/mmtest   (GCC, -O3 -march=native -fopenmp)
make test            # check-scalar + correctness suite + ASan/UBSan + TSan + bench smoke runs
taskset -c 0,10 make test   # how it was run on the shared test machine (development CPUs)
```

`make check-scalar` disassembles `build/scalar_kernels.o` and fails if any packed FP instruction
appears. `make test` prints pass counts per group and `ALL CHECKS PASSED`, and exits non-zero on
failure. ThreadSanitizer reports on libgomp code are counted and shown but not treated as failures
because a race-free control program (`src/tsan_control.c`) is flagged as well (libgomp is not
TSan-instrumented); see the report, Section "Correctness".

## Source layout

| file | content |
|---|---|
| `src/mm.h` | API and conventions (row-major, float32, C overwritten, thread ownership of C rows) |
| `src/scalar_kernels.c` | naive dense i-k-j, CSR row kernel, CSR column-major-B — compiled without vectorization |
| `src/simd_kernels.c` | AVX2/FMA: naive dense, packed 6×16 micro-kernel GEMM, CSR with register tile, CSR gather |
| `src/csr.c` | aligned alloc, dense↔CSR, validator, generators (uniform, powerlaw, banded), double reference |
| `src/bench.c` | `mmbench`: one configuration, one CSV row per repetition, built-in 64-point result check |
| `src/probe.c` | `mmprobe`: FMA peak (12 chains) and STREAM-like read/copy/triad |
| `src/pmu.c` | `perf_event_open` user-space counter group (cycles, instructions, LLC refs/misses) |
| `src/test.c` | correctness suite (`mmtest`) |
| `src/tsan_control.c` | race-free OpenMP control for interpreting TSan |

## Running the experiments

Each experiment is a sub-command of `scripts/run.sh`. On the shared machine every timed run held
the common lock and avoided CPUs 0/10:

```
flock -w 3600 /tmp/claude-1000/s/135918132432/scratchpad/bench.lock scripts/run.sh probes baseline schedule scaling
flock -w 3600 /tmp/claude-1000/s/135918132432/scratchpad/bench.lock scripts/run.sh breakeven
flock -w 3600 /tmp/claude-1000/s/135918132432/scratchpad/bench.lock scripts/run.sh working_set pitfall
scripts/run.sh tests        # make test output for the report (CPUs 0/10, no lock)
```

| experiment | what it sweeps |
|---|---|
| `probes` | FMA GFLOP/s and STREAM read/copy/triad GB/s at 1, 2, 4, 8, 9 threads |
| `baseline` | 1 thread: dense scalar/simd/tiled at n = 1024, 2048; CSR scalar and SIMD tile 8/16/32/64/full at 1 % and 10 % (n = 2048) |
| `schedule` | power-law (degree-sorted) and uniform, 1 % and 5 %, threads 1–9, static vs dynamic,1/16/64 |
| `scaling` | threads 1, 2, 4, 8, 9 × dense scalar/simd/tiled and CSR scalar/simd at 1 % and 10 % (n = 2048) |
| `breakeven` | 2048³: uniform (10 densities 0.1–50 %), power-law and banded (8 densities); M=K=4096, N=256 uniform; 1 and 8 threads; dense tiled vs CSR SIMD (tile 64 and full); conversion time |
| `working_set` | n = 48 … 4096, 1 thread, dense naive/tiled and CSR 1 %, with counters; `perf stat` cross-check at 4 points |
| `pitfall` | CSR row-major vs column-major B (scalar and gather-SIMD), 0.1/1/5 %, 1 and 8 threads, with counters |
| `dense8t` | follow-up A2_02: tiled dense 1/2/4/8T, scaling-path vs break-even-path settings and crossed 8T variants, 7 interleaved reps, `/proc/stat` sibling activity per sample |
| `sustained` | follow-up: 8T tiled dense back to back for 60 s, package temperature and kernel frequency estimate per sample |
| `smt` | follow-up: 8T tiled dense with SMT siblings 11–18 idle vs running `yes` spinners, 7 interleaved reps |

Knobs (environment variables of `run.sh`): `REPS` (5), `MIN_TIME` (0.05 s per repetition), `SEED`,
`CPUS` (1-9), `TILE` (64), `SCHED`/`CHUNK` (dynamic/16, CSR schedule outside the schedule
experiment), `OMP_PLACES`/`OMP_PROC_BIND`/`OMP_WAIT_POLICY`. `QUICK=1 DATA=/some/scratch` runs a
trimmed smoke version that must not be used for data.

`mmbench` directly (all options in the header of `src/bench.c`):

```
OMP_PLACES='{1},{2},{3},{4},{5},{6},{7},{8},{9}' OMP_PROC_BIND=close taskset -c 1-9 \
  build/mmbench --op csr --variant simd --tile 64 --M 2048 --N 2048 --K 2048 --density 0.01 \
                --gen powerlaw --threads 8 --sched dynamic --chunk 16 --reps 5 --counters llc --header
```

## Data layout

```
data/raw/<experiment>/<YYYYmmdd-HHMMSS>/raw.csv       one row per repetition
                                        env.txt       collect_env.sh + load average before/after
                                        build.txt     git state, compiler, flags, OpenMP env
                                        commands.txt  every command in execution order
                                        perf_*.txt    perf stat cross-check (working_set only)
                                        procstat.csv  per-CPU busy/idle ticks around each call (dense8t, smt)
                                        temps.csv, curfreq.csv  package temperature, scaling_cur_freq (sustained)
data/raw/tests/<run>/validate.txt                     make test output
data/processed/*.csv                                  scripts/process.py (newest run per experiment)
```

`scripts/process.py` (Python 3 stdlib only) rebuilds every processed CSV from the raw data
(`scripts/run.sh process` or `python3 scripts/process.py`). Its docstring lists the columns.
Besides one table per experiment it writes `roofs.csv`, `roofline.csv`, `crossover.csv`,
`scaling_decomp.csv`, `perf_check.csv` (perf stat vs. in-process counters), `noise.csv` (relative
IQR summary of the break-even sweep), `dense8t*.csv`, `scaling_tiled_old.csv`, `smt.csv`, `sustained.csv`
(A2_02 follow-up on the 8-thread dense discrepancy; `dense8t` pools all its runs) and `provenance.csv` (which raw run fed each table).

## Rebuilding the report

```
00_common/code/scripts/sync_data.sh 06_A2_Dense_vs_Sparse_Matrix_Multiplication   # from the repo root
make a2                                                                           # draft
cd 06_A2_Dense_vs_Sparse_Matrix_Multiplication/latex && latexmk -g -usepretex='\def\acsfinal{}' main.tex
```
