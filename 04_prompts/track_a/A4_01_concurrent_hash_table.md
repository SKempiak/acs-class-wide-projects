# A4 prompt 01 — Concurrent data structures and memory coherence (130 pts)

Read `04_prompts/track_a/00_shared_brief.md` first; it is part of this prompt. Your folder is
`08_A4_Concurrent_Data_Structures/` (root `make a4`). Grading: correctness and implementation 25,
synchronization comparison 25, stress/race/false-sharing tests 20, experimental rigor 20,
analysis and insight 25, report and AI-use quality 15.

## What to build (C11, pthreads, GCC)

A **hash table** with separate chaining, 64-bit integer keys and fixed-size values (e.g. 8- or
16-byte payload), API `insert(k,v)` (insert-or-update; return whether new), `find(k,&v)`,
`erase(k)`, `size()`. Fixed bucket count chosen from the dataset size (load factor ≈ 1; no
resizing — state this as a design decision and why it keeps lock ordering trivial). Node
allocation from a per-thread pool or `malloc` — measure and say which.

Synchronization strategies (same table code, selected at compile or run time):
1. **Coarse**: one global `pthread_mutex_t` (mandatory baseline).
2. **Lock striping**: S stripes (knob, e.g. 64…4096), bucket b protected by lock b mod S; each
   lock on its own cache line (padded).
3. Optional third if time allows (adds analysis points): striped **reader-writer locks**
   (`pthread_rwlock_t`) or a spinlock variant — pick one and justify; do not do more than one.

Document in the report: invariants (key unique in table; node in exactly the chain of
hash(k) mod B; size == sum of chain lengths when quiescent), lock ordering (every operation takes
exactly one stripe lock → no ordering cycle → no deadlock; `size()` semantics under concurrency:
a relaxed atomic counter or per-stripe counters summed — specify what consistency it gives),
memory-safety assumptions (erase frees a node only while holding the stripe lock that every
reader of that chain must also hold, so no use-after-free; no lock-free traversal).

## Correctness and stress testing (20 + 25 pts)

- Sequential reference (simple sorted array or a separate single-threaded table) and a
  randomized multi-threaded stress test: T threads perform random insert/find/erase; to compare
  with a sequential reference, give each thread a disjoint key partition (deterministic final
  state) **and** run an overlapping-key test checked by invariants (final contents consistent
  with per-key operation logs: e.g. per-key insert/erase success counts must alternate; final
  presence = net successful inserts − erases ∈ {0,1}).
- **ThreadSanitizer** build (`make tsan`) running the stress tests for every strategy, clean.
  Also show TSan **catching** a deliberately racy variant (e.g. a `-DBUG_UNLOCKED_SIZE` build
  with a non-atomic size counter, or a check-then-act insert that drops the lock between find and
  insert) — this doubles as "a concurrency bug AI-generated code could easily miss".
- **False-sharing experiment**: (a) per-thread counters packed in one cache line vs padded to
  64 B (and optionally 128 B: the L2 adjacent-line prefetcher on Intel pairs lines — measure
  whether 64 B padding is enough); (b) stripe lock array unpadded vs padded inside the table.
  Use `perf stat` with `mem_load_l3_hit_retired.xsnp_hitm:u` (cross-core HITM snoops — check the
  exact event name with `perf list`), `cycles:u`, `instructions:u` to show the coherence traffic.
- `make test` runs the functional and stress tests (pass counts), `make tsan` the TSan suite.

## Workloads and evaluation (20 + 25 pts)

- Workloads: lookup-only, insert-only, erase-heavy (or update-heavy), mixed 70 % find / 30 % write
  (split writes between insert and erase so size stays stable). Keys uniform random in a key
  space of 2× the dataset size (so ~50 % of finds hit — state it); optionally one skewed
  (Zipf-like hot-key) run to expose a contention hot spot on one stripe.
- Dataset sizes 10⁴, 10⁵, 10⁶ (10⁴ fits in L1/L2, 10⁶ does not fit in L3 with chaining — say
  where each sits).
- Threads 1, 2, 4, 8 on distinct physical cores 1..8, plus 16 using SMT siblings (11..18) as an
  explicitly labelled SMT point. Fixed operation count per run or fixed duration — pick one,
  justify; ≥ 5 repetitions, median + IQR.
- Metrics: throughput (Mops/s), speedup vs the same strategy at 1T and vs coarse at 1T, p95/p99
  per-operation latency from sampled `rdtscp` timings (report timer overhead), and `perf stat`
  counters (cycles, instructions, LLC misses, HITM) for selected configurations.

## Required analysis

- Why striping helps or hurts relative to coarse locking (single-thread overhead, lock cache-line
  ping-pong, critical-section length vs coherence latency, the 10⁴ vs 10⁶ difference).
- Contention points and coherence hot spots (global lock line, size counter, hot stripe under
  skew), backed by HITM counts.
- **Amdahl's Law**: fit the serial fraction from measured speedups for each strategy/workload
  (state the fit method) and explain coarse ≈ fully serial; explain why measured speedup can fall
  below Amdahl (coherence costs grow with T — Amdahl assumes constant serial cost).
- Negative/failure case: e.g. striping at 1T or 2T loses to coarse, or rwlocks lose to mutexes on
  short critical sections, or SMT threads add nothing / hurt.
- AI-resilience: the concurrency bug or false-sharing issue AI code easily misses, demonstrated.

## Report sections (suggested)

Introduction; Methodology; Design (data structure, strategies, invariants, lock ordering,
memory safety); Correctness, stress tests and TSan; False sharing; Throughput & scaling per
workload; Latency tails; Counters & coherence; Amdahl analysis; Negative case / AI-resilience
bug; Limitations; AI-use note; Conclusion; Appendix: reproducibility + verbatim prompts.
