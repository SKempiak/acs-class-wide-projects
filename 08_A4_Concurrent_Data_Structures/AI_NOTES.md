# AI_NOTES — Project A4 (Concurrent hash table)

Running log kept by the Claude Opus 5.5 sub-agent that wrote the code, ran the timed
experiments and drafted the report. The orchestrator (a Claude Code session) wrote the
prompts in `04_prompts/track_a/` and reviews the results; the student reviews and submits.
Entries are appended as work happens; "Correction" entries feed the AI-use section.

## 2026-12-10

- Read the shared brief, the A4 prompt, the A4 section of the assignment PDF, and the
  reference projects (02 cache, 03 SSD: run.sh layout, env/commands capture, `\csvq`
  helpers, appendix mapping figures to raw runs).
- Checked `perf` on the host: `{cycles:u,instructions:u,ref-cycles:u,
  mem_load_l3_hit_retired.xsnp_hitm:u,longest_lat_cache.miss:u}` schedules as one group
  with the NMI watchdog active (cycles/instructions/ref-cycles use the fixed counters).
  Raw encodings from `perf list --details`: xsnp_hitm = event 0xd2 umask 0x04,
  longest_lat_cache.miss = 0x2e/0x41, offcore_requests.demand_rfo = 0xb0/0x04.
- Design decisions: fixed bucket count B = n with multiply-shift range reduction
  (load factor exactly 1, no division); coarse = the same code with one stripe (S = 1);
  third strategy = striped `pthread_rwlock_t` (the natural "reads dominate" design; its
  expected failure on short critical sections is a useful negative case).
- Correction (counters): the first htbench run printed `NA` for every perf counter. Cause:
  my `pc_close()` cleared `ok`, and each worker closed its counters before the main thread
  aggregated them. Fixed (values stay valid after close).
- Probe under the lock (CPUs 1,2): packed atomic counters 19.1 ns/inc with 325 HITM loads per
  1000 increments vs 3.9 ns and 0 HITM padded, which confirms the raw HITM encoding counts
  cross-core snoops. On CPUs 0/10 (SMT siblings) HITM is 0, as expected for a shared L1.
- **Correction (my own stress test missed a bug)**: the first version of the `overlap` test
  checked per-key "net inserts - erases in {0,1} == presence" only on the final state.
  With `-DBUG_CHECK_THEN_ACT` it PASSED in every configuration tried (keys 2..64, T 2..8,
  up to 10^6 ops/thread). Reason: a duplicate key is later "repaired". `erase` removes one copy,
  so the table behaves like a multiset and the net count stays consistent. Adding 200
  quiescent checkpoints (barrier + full check) did not catch it in the 4 trials I ran then. The
  later 20-trial measurement (tsan.sh section 4) shows it catches the bug only 4/20 (T=8)
  and 1/20 (T=16) times, because a duplicate lives only until the next erase of that key. Fix: a targeted `insrace` test
  (all threads insert the same keys in the same order, no erases), which catches the bug in
  round 1 at T >= 4 and passes for the correct code. Both the miss and the catch are recorded
  by `make tsan` (tsan_summary.csv).
- Correction (script): the first detection-rate loop in tsan.sh reported 0/20 for every
  row. `set -o pipefail` made `prog | grep -q FAIL && n++` take the failing program's exit
  status. A manual run had shown 9-20/20. Fixed by capturing the output before grepping.

## Hypotheses, written 2026-12-10 19:50 BEFORE any timed run (copied into the report boxes)

- H-FS (false sharing, fsbench): packed atomic counters on 2 cores should be ~5-20x slower than
  padded ones (every lock xadd needs the line in M state; a cross-core transfer costs ~60-100 ns
  vs ~5 ns for an L1-local lock xadd), with roughly one HITM/RFO per increment. Packed *plain*
  increments should suffer less, because the store buffer coalesces/forwards, so lines move less
  often per increment. On an SMT sibling pair, packed costs ~nothing extra (shared L1, no
  coherence transfer), with HITM ~0. pad64 vs pad128: expect little or no difference (the L2
  adjacent-line prefetcher only fetches the buddy line, and it does so for reads).
- H-SCAL (scaling): coarse = fully serialised critical section plus lock-line ping-pong, so its
  throughput should be flat or *drop* with T (speedup < 1 at T >= 2: once the lock line has to
  move between cores every operation, each op costs ~100+ ns of coherence latency instead of the
  ~20-50 ns uncontended op). Striped (S=1024) at 1T should be within ~5-10 % of coarse (same
  code, one more mask). It should scale close to linearly on physical cores for lookups at 1e6
  (memory-latency bound, MLP grows with T): ~6-7x at 8T. At 1e4 (whole table in L2) it should
  scale less well (~4-6x), because the per-op cost is small and the lock-line transfers (1024
  stripes migrating between cores) become a larger fraction. SMT 16T: +10-30 % for 1e6 (latency
  hiding), ~0 or negative for 1e4.
- H-RW (rwlock): pthread_rwlock read-lock is an atomic RMW on the lock word just like a mutex,
  and its critical section is ~20-100 ns, so striped rwlock should be no faster than striped
  mutex even for lookup-only, and slower at 1T (longer lock/unlock paths, ~1.2-1.5x).
- H-STRIPES: throughput rises steeply from S=1 to S~4T-16T (contention removed), then flattens.
  At large S the lock array exceeds L1/L2 (4096 x 64 B = 256 KiB), so there may be a small drop.
  Packed (unpadded) locks hurt at medium S, where neighbouring stripes in one line are used by
  different threads; expect <= 10-20 % difference because a random op touches far more
  bucket/node lines than lock lines.
- H-SKEW: Zipf 0.99/1.2 concentrates ~10-20 % of accesses on a few keys, i.e. a few stripes, so
  striped at 8T should lose a large part of its advantage (hot-stripe lock ping-pong, HITM/op up).
  Coarse should be almost unaffected (it is already serialised, and better cache locality of hot
  keys may even help it). At 1T, skew should *help* (hot keys cached).
- H-LAT: with sampling every 64th op, rdtscp pair overhead ~20-40 cycles. p50 at 1T ~ tens of ns
  (1e4) to ~150-300 ns (1e6, DRAM misses); coarse at 8T: p99 in microseconds (futex sleep/wake on
  the global mutex); striped p99 at 8T within ~2-3x of 1T.
- H-AMDAHL: coarse f ~ 1 (or speedup < 1, which Amdahl cannot express); striped f ~ 0.01-0.05
  for 1e6 lookup, larger for 1e4/write-heavy. Karp-Flatt e(T) should *grow* with T
  (coherence costs grow with T, not constant as Amdahl assumes).
- H-KNOBS: one global atomic size counter = one line written by every insert/erase from every
  core, so at 8T mixed/erase expect a 20-50 % throughput loss vs per-stripe counts and HITM/RFO
  per op up by ~0.3-1. Pool vs malloc: glibc tcache makes malloc fast at 1T (<10 % difference).
  At 8T, cross-thread frees (erase frees nodes another thread allocated) push malloc's chunks to
  remote arenas, so expect malloc to be slower (10-30 %).
- 19:55 falseshare (first run, 5e6 iters/thread, ~20 ms per run) results: packed atomic 5x / 17x
  / 35x slower than pad64 on 2 / 4 / 8 cores (0.37-0.9 HITM per increment); pad128 = pad64.
  Surprise: packed *plain* increments on an SMT sibling pair are 4.4x slower with 0 HITM and 0
  RFO. That is not coherence. I added `machine_clears.memory_ordering:u` to fsbench (in the slot of
  the irrelevant L3-miss event) and measured ~370 clears per 1000 increments on the SMT pair. Also
  the 2-core atomic pad128 point was bimodal (IQR 3.7-6.4 ns) because the runs were too short, so
  FS_ITERS became 2e7 and falseshare is re-run; the first run stays in data/raw as superseded.
- Process slip: I ran `make` (relinking build/htbench) while the timed chain was between
  experiments (19:55:27; scaling_lookup ended 19:55:13, scaling_mixed had not yet acquired the lock).
  No run used a half-written binary, and htbench's behaviour is unchanged (pc_open now wraps
  pc_open_ev). Each run's build.txt records the source sha256 it used. Rule adopted: no rebuilds
  while the chain is running.
- Shared-file issue (not fixed, 00_common is read-only for me): `\acsmissing` in
  00_common/latex/macros.tex prints `\texttt{00_common/...}` with a raw underscore, so any missing
  CSV aborts compilation with 'Missing $ inserted' instead of drawing the placeholder. Worked
  around by making sure every referenced CSV exists. Reported to the orchestrator.
- 20:43 stripes result contradicts my own fsbench conclusion ("64 B padding is enough"): inside the
  table, 128 B-padded stripe locks beat 64 B-padded ones by up to ~40 % at S = 16..256 (T=8) and
  issue fewer RFOs. fsbench could not show this because each counter stays in its owner's cache
  (no misses, so the adjacent-line prefetcher never fires). Stripe lock lines miss constantly, so a
  miss on lock s also prefetches its 128 B buddy (lock s^1), which another core may hold Modified.
  Mechanism consistent with the data, not proven (prefetchers cannot be disabled without root).
  The report's false-sharing section now says the microbenchmark result does not transfer.
- 20:45 Amdahl: Karp-Flatt e(T) for striped *falls* with T (hypothesis "grows" refuted). A
  cycle-inflation model (per-op cycles k(T)/k(1) once lines migrate, S = T/k, e = (k-1)/(T-1))
  reproduces it closely, so it is now in amdahl.csv (k*, kfk*, spredk*).
- mixed/striped/1e6/T=8 was bimodal (median 52, q75 73 Mops/s, low effective clock in some reps).
  scaling_mixed is measured a second time (SEED=20261211) and both runs are pooled (10 reps per
  point), disclosed in the report. Neither run is discarded.
- 21:15 Report-writing self-corrections (caught before the final build):
  * Abstract draft named the CPU "i9-9900K" from memory; the environment macros say i9-10900F
    (10 cores, we use 8). Fixed. Every hardware fact is now taken from system_info_tracka.tex.
  * Knobs text first claimed the T=8 latency-sampling differences were "inside overlapping IQRs";
    checking the CSV showed the mixed and erase IQRs do not overlap. Rewritten: the differences
    have both signs, so they are noise larger than the effect, and the methodology sentence "sampling costs at most
    a few percent" is now limited to T=1.
  * \cdspctq prints a signed change, so "costs \cdspctq %" would have printed negative costs.
    Added \cdslossq (unsigned loss) and switched the five "cost" usages.
  * The SMT HITM explanation in the counters section was speculation stated as fact; now hedged.
  * Page budget: 34 pages in draft. Trimmed duplicate tables (latency and skew tables, T=1 knobs
    rows, coarse/rwlock Amdahl rows, correct-build TSan rows; all still in the CSVs), condensed prose,
    and set the prompt appendix in two columns.
- 21:45 Done: make -B warning-free; make test 118/0 (re-run after the last code build); make a4 OK;
  final-mode build has 0 "Package acs Warning"; PDF is 27 pages (over the ~12-18 guideline, see report).
