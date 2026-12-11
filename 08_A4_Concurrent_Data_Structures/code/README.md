# Project A4 — Concurrent Data Structures and Memory Coherence

A separately chained hash table (64-bit keys, 16-byte values) with three synchronization
strategies, its correctness/stress/race-detection suite, a false-sharing microbenchmark, and the
scripts and data behind the report `../latex/08_A4_Concurrent_Data_Structures.pdf`.

## Files

| File | Purpose |
|---|---|
| `src/ht.h`, `src/ht.c` | The table: design, invariants I1–I3, lock ordering, memory-safety and `size()` semantics are documented at the top of `ht.h`. Strategies `coarse` (one mutex), `striped` (S mutexes), `rwlock` (S rwlocks). Bug builds: `-DBUG_UNLOCKED_SIZE`, `-DBUG_CHECK_THEN_ACT` |
| `src/htbench.c` | Benchmark: one configuration × one repetition → one CSV row (throughput, sampled latency percentiles, per-thread perf counters, end-of-run invariant check) |
| `src/htstress.c` | Tests: `seq` (vs. sequential reference), `disjoint` (per-thread key partitions, deterministic final state), `overlap` (shared keys, per-key insert/erase logs at 200 quiescent checkpoints), `insrace` (all threads insert the same keys) |
| `src/fsbench.c` | False sharing: per-thread counters packed / 64 B / 128 B apart, plain or atomic increments |
| `src/benchutil.[ch]` | perf_event_open counter groups (user space), spin barrier, rdtscp, TSC calibration |
| `scripts/run.sh` | Experiment driver (one sub-command per experiment, interleaved repetitions) |
| `scripts/process.py` | raw → processed CSVs (median/IQR, speedups, Amdahl fit, Karp–Flatt), Python stdlib only |
| `scripts/validate.sh`, `scripts/tsan.sh`, `scripts/asan.sh` | `make test`, `make tsan`, `make asan` |
| `data/raw/<experiment>/<timestamp>/` | `raw.csv` (one row per run), `env.txt`, `build.txt`, `commands.txt`, `configs.txt` |
| `data/processed/*.csv` | what the report reads (synced to `../latex/data/`) |

## Build and test

```bash
make                         # build/{htbench,htstress,fsbench}: gcc -std=gnu11 -O2 -march=native
taskset -c 0,10 make test    # functional + stress tests, all strategies/paddings/allocators (~5 s)
taskset -c 0,10 make tsan    # ThreadSanitizer suite + the two bug builds + detection rates (~1 min)
taskset -c 0,10 make asan    # ASan/UBSan stress tests (malloc allocator, catches use-after-free)
```

## Run the experiments

Each timed experiment was run on its own under the shared machine lock:

```bash
L=/tmp/claude-1000/s/135918132432/scratchpad/bench.lock
for e in scaling_lookup scaling_mixed scaling_erase scaling_insert stripes skew knobs falseshare; do
  flock -w 3600 $L scripts/run.sh $e
done
../../00_common/code/scripts/sync_data.sh 08_A4_Concurrent_Data_Structures   # -> ../latex/data/
make -C ../.. a4                                                             # report
```

| Experiment | What it measures | Report section |
|---|---|---|
| `scaling_{lookup,mixed,erase,insert}` | coarse / striped / rwlock × n ∈ {1e4, 1e5, 1e6} × T ∈ {1, 2, 4, 8, 16} | Throughput & scaling, latency, counters, Amdahl |
| `stripes` | striped, T=8, n=1e5: S ∈ {1 … 4096} × stripe padding {0, 64, 128} (false sharing inside the table) | Stripes, padding and skew |
| `skew` | Zipf s ∈ {0, 0.99, 1.2}, all strategies, T ∈ {1, 8}, n=1e6 (hot stripe) | Stripes, padding and skew |
| `knobs` | global atomic size counter vs per-stripe; pool vs malloc nodes; latency sampling on/off | Stripes, padding and skew |
| `falseshare` | fsbench: packed / pad64 / pad128 × plain / atomic × 2, 4, 8 cores and an SMT pair | False sharing |

`scripts/run.sh process` regenerates every processed CSV from the newest raw run of each experiment; the `scaling_*` experiments pool all their runs (`scaling_mixed` was measured twice, see the report).

### Knobs

`htbench --strategy coarse|striped|rwlock --stripes S --pad 0|64|128 --n N --threads T --cpus LIST
--workload lookup|mixed|erase|insert --zipf s --size-mode stripe|global --alloc pool|malloc
--duration-ms 300 --warmup-ms 100 --lat-every 64 --seed X --rep R --main-cpu 9`

`run.sh` environment: `REPS` (5), `DUR_MS` (300), `WARM_MS` (100), `SEED`, `STRIPES` (1024),
`FS_ITERS` (2e7); `QUICK=1 DATA=<scratch>` is a smoke test on CPUs 0/10 only.

CPU placement: workers on physical cores 1..8 (T ≤ 8); T = 16 adds the SMT siblings 11..18; the
main thread on CPU 9; CPUs 0/10 are never used for timed runs.

## Requirements covered

- Coarse mutex baseline + lock striping + striped rwlock (third strategy), same table code
- Invariants, lock ordering/deadlock freedom, memory safety, size() semantics (ht.h, report §3)
- Randomized multi-threaded stress tests vs a sequential reference; TSan clean for every strategy;
  TSan catching a racy build and missing an atomicity bug (report §4)
- False sharing: counters (packed/64/128 B) and stripe locks (packed/padded), with HITM counters
- Lookup-only, insert-only, erase-heavy, 70/30 mixed; n = 1e4…1e6; T = 1, 2, 4, 8, 16 (SMT)
- Throughput, speedup, p50/p95/p99/p99.9 latency, cycles, instructions, LLC misses, HITM, RFOs
- Amdahl fit and Karp–Flatt per strategy/workload; negative cases; AI-resilience bug
- No GPU part: the machine has no CUDA toolkit.
