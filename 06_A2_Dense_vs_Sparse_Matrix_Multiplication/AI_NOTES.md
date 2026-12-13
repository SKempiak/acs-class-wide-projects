# A2 — AI notes (running log)

Written by the Claude Opus 5.5 sub-agent that implemented, measured and drafted Project A2,
dispatched by the Track A orchestrator — the author, who wrote the prompts in
`04_prompts/track_a/`. Newest entries at the
bottom. "Caught by" says what exposed each mistake.

## 2026-12-10 — implementation

- Read the shared brief, the A2 prompt, the assignment PDF section and the reference projects
  (02, 03) before writing code. Layout follows them: `code/{Makefile,src,scripts,data}`,
  `latex/{main.tex,sections,data}`.
- Kernels: `scalar_kernels.c` (separate TU, `-fno-tree-vectorize -fno-tree-slp-vectorize`,
  verified by `make check-scalar` with objdump), `simd_kernels.c` (AVX2/FMA intrinsics:
  naive i-k-j, packed 6x16 micro-kernel GEMM, CSR-SpMM with register tile, column-major-B
  gather variant). Conversion, validator and generators in `csr.c`.

### Mistakes caught and corrected

1. **Power-law skew test was wrong, not the generator.** The first `make test` failed
   `power-law max row 512 not skewed (mean 51.2)`: at 10 % density the longest row is capped at
   K = 512, so "max > 10 x mean" cannot hold. The check now uses `max >= min(K, 8 x mean)`.
   Caught by: the test suite itself.
2. **STREAM read kernel would have been latency-bound.** The first draft of `probe.c` summed
   floats into a `double` with an OpenMP `reduction`, which without `-ffast-math` is a single
   dependent add chain per thread (~4 cycles per element), i.e. it would have measured adder
   latency, not DRAM bandwidth. Replaced by a 4-accumulator AVX read loop before any timed run.
   Caught by: reading the code back before the first measurement (no data was produced with it).
3. **ThreadSanitizer run hung / was uninformative.** The first TSan run of the full suite (9
   threads on 2 development CPUs, libgomp spinning) did not finish within 100 s and produced
   reports in `csr_from_dense` between a worker's write inside a parallel-for and the master's
   read after the region. libgomp is not TSan-instrumented, so its barrier/join is invisible.
   Added `src/tsan_control.c`, a trivially race-free OpenMP program: TSan flags it too (3
   reports), which shows the reports are false positives. `make test` now runs TSan on a short
   kernel-only suite with `OMP_WAIT_POLICY=passive`, prints the counts, and does not count them
   as failures; race freedom is argued by construction and checked by the bitwise
   1-vs-2..9-thread and static-vs-dynamic comparisons of the main suite.
   Caught by: running it.
4. **`OMP_PLACES` default in `run.sh` was malformed.** `"${OMP_PLACES:-{1},{2},...}"` ends at the
   first `}`, so libgomp got `{1,{2},...}}`, printed `Invalid value for environment variable
   OMP_PLACES` and silently ran **unpinned**. Fixed by putting the default in a variable; the
   bench now records the CPU of every OpenMP thread (`cpus` column) so pinning is verified in
   the data rather than assumed. Caught by: the QUICK smoke run's stderr, before any timed run.
5. **perf stat cross-check multiplexed.** Running `perf stat` with 4 events around a bench
   process that also opened its own 4-event group gave 72-90 % multiplexing. The bench got a
   `--counters none` mode for those runs. Caught by: the percentage column in perf's output.

## 2026-12-10 — first timed batch (probes, baseline, schedule, scaling)

6. **STREAM samples were too short.** The first `probes` run (raw/probes/<first run>) timed one
   sweep of a 128 MiB array per sample (~5 ms). The data showed it: 8-thread read bandwidth
   (25.6 GB/s) no higher than 1-thread (24.6 GB/s), 2-thread copy *lower* than 1-thread, and IQRs
   up to 50 % of the median — thread wake-up and one-off effects dominate a 5 ms window. Each
   sample now runs 20 sweeps back to back (`--passes`); `probes` was re-run and the first run is
   kept but superseded. Caught by: reading the processed probe table.
7. **Default CSR schedule `dynamic,16` was a guess that the data refuted.** I had picked chunk 16
   as the default for all non-schedule experiments before measuring. The `schedule` run shows
   that on the degree-sorted power-law matrix chunk 16 still leaves 8 threads at ~2x speedup at
   1 % (the first chunk holds the heaviest rows), while `dynamic,1` reaches ~3.8x; on uniform
   matrices chunks 1 and 16 are equal within the IQR. Default changed to `dynamic,1` for
   `breakeven`/`pitfall`. The `scaling` run (uniform only) had already started with chunk 16;
   kept, because the uniform data shows no difference.
8. Schedule labels were written as `dynamic,16`, which broke the CSV (comma inside a field).
   Now `dynamic-16`.

## 2026-12-10 — break-even batch

9. **A DRAM-only roofline was the wrong model for small/medium SpMM.** With only the DRAM read
   roof, CSR points at 0.1–1 % density came out *above* the attainable bound (up to 1.9x at 8
   threads). Cause: B is 16 MiB < 20 MiB L3 and the bench repeats the multiply, so B is served
   from L3, not DRAM. Added an L3-resident bandwidth probe (3 x 4 MiB arrays, `read_l3`) before
   the probes re-run, and the roofline now shows both roofs. Caught by: the
   `frac_of_attainable_best > 1` column in roofline.csv.
10. After the `--passes 20` fix the probe re-run gives DRAM read 24.9 GB/s (1T) rising to
    40.9 GB/s (4T, 87 % of the 46.9 GB/s theoretical), i.e. the first run's flat ~25 GB/s was an
    artifact, as suspected. 8T/9T are noisier (IQR 28–36 GB/s at 8T); the 9-thread L3 probe ran
    at a recorded ~2 GHz on the master thread, an anomaly we report rather than explain.

## 2026-12-10 — working set, pitfall, report text

11. **perf stat output was collected but never processed.** `run.sh working_set` wrote
    `perf_*.txt` files, but nothing read them, so the "cross-check" existed only on disk. Added
    a `perf_check.csv` table to `process.py` (whole-process counts per kernel call vs. in-process
    medians). Instructions agree within 1.5-5 %; the generic `LLC-loads` event is 3.6-10x lower
    than `LONGEST_LAT_CACHE.REFERENCE` (demand loads only vs. all L3 lookups), so the two event
    definitions are not interchangeable. Caught by: writing the working-set text and asking where
    the cross-check numbers come from.
12. **Two hypotheses were refuted by the data and the text says so.** (a) CSR at 1 % did not slow
    down when B left L2; it got faster up to n = 1024 because small-n runs are loop-overhead bound.
    (b) The column-major gather kernel was expected not to scale with threads; it scales about as
    well as the row-major kernel (latency-bound per core, not L3-bandwidth-bound).
13. A draft sentence claimed a 12 % CSR loss between n = 1536 and 2048; the CSV says 26.3 -> 24.1
    GFLOP/s (8.5 %). Replaced by the two values read from the CSV.

## 2026-12-10 — follow-up A2_02: the two 8-thread dense numbers

14. **I reported two different 8T tiled-dense numbers (600 vs. ~790 GFLOP/s) without resolving
    them, and blamed "the short run" for part of the gap without checking.** The orchestrator's
    review caught it. Follow-up: `run.sh dense8t` (3 runs x 7 interleaved repetitions, both
    harness paths plus crossed density/counter settings), `run.sh sustained` (60 s of 8T load
    with package temperature and the kernel's APERF/MPERF frequency), `run.sh smt` (siblings
    11-18 idle vs. spinning). Findings: the harness paths are equivalent (density of A and the
    counter group change nothing); the scaling run ran in a low all-core clock regime (sustained
    8-core AVX2 load drops 4.5 -> 3.2-3.5 GHz within ~6 s at 53-65 C, so not thermal); and busy
    SMT siblings cost ~32 % at an unchanged clock, which my "effective GHz" metric could not see.
    The 8T cross-over is now given as a range (12.6-16.3 % uniform).
15. **My "effective frequency" (cycles:u / wall) conflated clock with being descheduled**, and
    the prompt asked for cycles:u / task-clock. bench.c now also records cycles:u over the master
    thread's CPU time, the on-CPU share of all threads, involuntary context switches and the
    system-time share. In the follow-up runs on-CPU was >= 0.98 and both GHz values agree within
    1 %, so the earlier GHz values were not distorted by preemption.
16. A bug in my first `/proc/stat` snapshot indexing (raw.csv line count includes the header)
    shifted sibling-busy values by one sample, so "busy" and "idle" came out swapped in the SMT
    test; caught because the controlled test (siblings spinning) read 0 % busy. Fixed in
    process.py (documented mapping).
