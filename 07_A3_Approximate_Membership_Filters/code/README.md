# Project A3 — Approximate Membership Filters (code)

A blocked Bloom filter baseline (plus a classic Bloom filter for comparison), a static
3-wise **XOR filter** and a dynamic **cuckoo filter**, behind one C API over 64-bit keys,
with a benchmark driver, tests and the scripts that produced every number in the report
(`../latex/07_A3_Approximate_Membership_Filters.pdf`).

## Files

| File | Purpose |
|---|---|
| `src/amq.h`, `src/amq.c` | The filters and the common API (`amq_create`, `amq_insert`, `amq_query`, `amq_delete`, `amq_bits_per_entry`, `amq_stats`), hashing, sizing models, THP-aware allocation |
| `src/amqbench.c` | Benchmark driver: modes `fpr`, `lookup`, `threads`, `cuckoo`, `build`, `overfill`, `timer` (CSV on stdout) |
| `src/amqtest.c` | Unit tests (`build/amqtest`, and `build/amqtest_san` = same tests under ASan + UBSan) |
| `scripts/run.sh` | One sub-command per experiment; writes `data/raw/<exp>/<timestamp>/` and calls `process.py` |
| `scripts/process.py` | Raw → processed CSVs (median + IQR; pooled FPR with Wilson 95 % CI); Python 3 stdlib only |
| `scripts/validate.sh` | `make test`: unit tests, sanitizer run, QUICK end-to-end run of every experiment + invariants |
| `data/raw/` | Raw runs (committed): `raw*.csv`, `env.txt`, `build.txt`, `commands.txt`, `perfstat_*.txt`, `validate.txt` |
| `data/processed/` | Processed CSVs read by the report (synced to `../latex/data/`) |

## Build and test

```bash
make -C 07_A3_Approximate_Membership_Filters/code          # build/amqbench, build/amqtest, build/amqtest_san
taskset -c 0,10 make -C 07_A3_Approximate_Membership_Filters/code test   # ~1-2 min, exit != 0 on failure
```

GCC 16.2.1, `-std=gnu11 -O2 -g -Wall -Wextra` (no `-march=native`); the sanitizer build uses
`-O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined`.

## Filters and API (summary; details in `src/amq.h` and the report)

| Filter | Spec string | Layout | Insert / delete |
|---|---|---|---|
| Blocked Bloom | `bbloom:<target FPR>` or `bbloom@<bits/key>` | one 64-byte block per key, k bits inside it; k and size chosen by the Poisson block model | insert; no delete |
| Classic Bloom | `bloom:<target>` / `bloom@<bits/key>` | m bits, k positions by double hashing | insert; no delete |
| XOR filter | `xor8`, `xor12`, `xor16` | floor(1.23 n)+32 slots in 3 segments; 12-bit fingerprints **bit-packed** (1.5 bytes/slot) | static build (peeling, retries with new seed); no insert/delete |
| Cuckoo filter | `cuckoo8`, `cuckoo12`, `cuckoo16` (`~A`: fill to load A) | power-of-two buckets of 4 slots; 12-bit buckets packed in 6 bytes | insert (≤ 500 kicks, **rollback** on failure), delete |

One hash per key: `h = fmix64(key ^ splitmix64(seed))` (murmur3 finalizer). Test keys are a
bijective scramble of an index; positives use indices < 2^63, negatives ≥ 2^63, so the sets are
disjoint by construction.

## Experiments (`scripts/run.sh <exp>`)

Timed runs on the shared Track A machine were serialised with
`flock -w 3600 <lock> scripts/run.sh <exp>`; single-threaded runs pin to `CPU_PIN=2`, thread
scaling uses CPUs 1–8 (+ SMT siblings 11–18 for 16 threads). CPUs 0/10 are never used.

| Experiment | What it measures | Processed CSVs |
|---|---|---|
| `fpr` | bits/entry vs achieved FPR (10^7 negatives, 3 seeds) for every filter at targets 5/1/0.1 % and widths 8/12/16, n = 1, 5, 10 M; Bloom bits/key sweep | `fpr.csv`, `fpr_sweep.csv`, `bloom_penalty.csv`, `theory.csv` |
| `lookup` | throughput, p50/p95/p99/p99.9 latency (rdtscp per lookup), cycles/instructions/LLC/dTLB misses per lookup vs negative share 0/50/90 %, n = 1, 5, 10, 40 M | `lookup.csv`, `lookup_ratio.csv` |
| `lookup_branch` | same lookups, counter group with branch misses and L1D misses | `lookup_branch.csv` |
| `cuckoo` | cuckoo insert/delete throughput, evictions, failures, FPR vs load (2^18 buckets, to 100 %) | `cuckoo_small.csv`, `cuckoo_small_summary.csv` |
| `cuckoo_big` | the same with 2^22 buckets (DRAM-sized), to 97.5 % | `cuckoo_big.csv`, `cuckoo_big_summary.csv` |
| `build` | XOR build / Bloom and cuckoo insert throughput vs n (1–20 M) | `build.csv` |
| `thp` | lookups on 40 M-key filters with THP requested vs refused (verified in `/proc/self/smaps`) | `thp.csv`, `thp_ratio.csv` |
| `threads` | read-only lookup throughput, 1/2/4/8/16 threads | `threads.csv` |
| `pitfall` | blocked-Bloom remix bug, correlated cuckoo bits, lost-victim bug, timer overhead | `pitfall_fpr.csv`, `overfill.csv`, `timer.csv` |

`process.py` always reduces the newest run of each experiment (pin one with
`--run <exp>=<timestamp>`), and records which raw run fed which CSV in `runs.csv`;
`perfstat.csv` lists the effective GHz of every invocation.

Knobs (environment): `CPU_PIN` (2), `REPS` (5), `SEED` (20261210), `VALIDATE` (1),
`QUICK=1 DATA=<dir>` (tiny sizes for smoke tests, not for real data). Sizes, filter lists and
repetitions per experiment are set at the top of `run.sh` and in each `exp_*` function.

## Rebuilding the report

```bash
00_common/code/scripts/sync_data.sh 07_A3_Approximate_Membership_Filters
make a3                                                       # draft (rubric boxes)
cd 07_A3_Approximate_Membership_Filters/latex && latexmk -g -usepretex='\def\acsfinal{}' main.tex
```
