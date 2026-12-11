# A1 prompt 01 — Advanced OS and CPU feature exploration (100 pts)

Read `04_prompts/track_a/00_shared_brief.md` first; it is part of this prompt. Your folder is
`05_A1_OS_CPU_Feature_Exploration/` (root `make a1`). Grading: technical depth 25, experimental
rigor 25, analysis and insight 30, AI-use/reproducibility 10, clarity and presentation 10.

## Chosen mechanisms (orchestrator's decision — what this machine supports without root)

**Mechanism 1 — SMT co-scheduling via CPU affinity** (scheduling/isolation × microarchitecture).
Two threads pinned (a) to SMT siblings of one physical core (e.g. CPUs 2 and 12) vs (b) to two
different physical cores (2 and 3) vs (c) alone. Question: how much does sharing a core's
execution ports, L1/L2 and TLBs cost, and does it depend on what the thread does?
Microbenchmarks with distinct bottlenecks (keep them small and well-understood):
- compute-bound: dependent FMA chain (latency-bound, should co-run well) and independent FMA
  chains (port-bound, should halve);
- L1/L2-resident pointer chase or streaming over a working set that fits one core's L2 alone
  but not when the sibling uses the same amount (cache-capacity interference);
- DRAM-bound random pointer chase (latency-bound, SMT hides latency → near-free co-run).
Metric: per-thread throughput (ops/s) and slowdown = T(co-run)/T(alone); `perf stat` `:u`
counters (cycles, instructions → IPC, L1/L2/LLC misses as available). SMT is on and cannot be
turned off (no root) — that is fine: affinity controls placement.

**Mechanism 2 — Transparent huge pages and the TLB** (memory management).
A random-access kernel (pointer chase and/or random gather over a large array) with the buffer
`madvise`d `MADV_HUGEPAGE` vs `MADV_NOHUGEPAGE` (THP mode is `always`, so you must force 4 KiB
pages with `MADV_NOHUGEPAGE` *before first touch*), sweeping the footprint from 1 MiB to ≥ 4 GiB
across the DTLB reach (64 entries × 4 KiB = 256 KiB), STLB reach (1536 × 4 KiB = 6 MiB; with
2 MiB pages ≈ 3 GiB — check what Comet Lake actually has and cite it) and L3. Verify the page
size you got from `/proc/self/smaps` (`AnonHugePages` for the mapping) and record it in the raw
data; count `dTLB-load-misses:u` and `dtlb_load_misses.walk_active:u` / `walk_completed`
(cycles spent walking). Also report the cost side: page-fault/first-touch time with and without
huge pages (THP can make allocation slower or cause memory bloat) — expected failure mode.
hugetlbfs is unavailable (no root, `nr_hugepages=0`): say so.

**Interaction — SMT × TLB/huge pages.** Sibling hyperthreads competitively share the core's
L1 DTLB and STLB (and the page-walk hardware). Run the random-access kernel alone and with a
sibling co-runner that is (i) TLB-hungry (same kernel, its own large buffer) vs (ii) compute-only
(FMA, no memory), each with 4 KiB vs 2 MiB pages, and with the co-runner on a sibling vs on another
physical core. Question: does a TLB-hungry sibling erase/shrink the benefit of huge pages, or do
huge pages matter *more* under SMT because the shared STLB reach is halved? Show it with
walk-cycle counters per access, not only time. State the expected outcome first.

Optional (only if everything else is done): cgroup v2 `cpu.max` or `cpuset` if the user session
has a delegated cgroup (`/sys/fs/cgroup/user.slice/...` writable) — check, and if not, skip
with one sentence.

## Required structure per mechanism

Question, hypothesis (numeric where possible), microbenchmark design, controlled variables,
measured metrics, expected failure mode — then results, counters, explanation.

## Correctness / sanity

- Pointer-chase rings are single cycles visiting every element (verify the permutation);
  checksums consumed through a volatile sink; affinity verified at run time
  (`sched_getcpu()` recorded); co-runner actually ran concurrently for the whole timed window
  (start barrier + overlap check from timestamps); page size verified from smaps; perf counts
  cross-checked against the expected order of magnitude (e.g. ≈1 load per hop).
- `make test` runs these checks and prints pass counts.

## AI-resilience checkpoint (required)

A plausible but flawed design and its correction, measured. Candidates (use the one you actually
hit, or demonstrate one): assuming THP is on because the system says `always` (or calling
`madvise` after the buffer was already touched) so "4 KiB vs 2 MiB" compares identical pages;
a "random" access pattern that is actually prefetchable (stride or LCG with small period), which
hides TLB/DRAM cost; SMT interference measured with unpinned threads so the scheduler spreads
them over separate cores; a co-runner that finishes before the measured thread.

## Report sections (suggested)

Introduction; Methodology; Mechanism 1 (SMT/affinity); Mechanism 2 (THP/TLB); Interaction
(SMT × TLB); Counter analysis; AI-resilience checkpoint; Negative/failure cases; Limitations;
AI-use note; Conclusion; Appendix: reproducibility + verbatim prompts.
