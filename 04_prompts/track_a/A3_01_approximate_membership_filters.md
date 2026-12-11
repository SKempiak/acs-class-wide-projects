# A3 prompt 01 — Approximate membership filters (180 pts)

Read `04_prompts/track_a/00_shared_brief.md` first; it is part of this prompt. Your folder is
`07_A3_Approximate_Membership_Filters/` (root `make a3`). Grading: implementation 60,
experiment design 35, performance results 40, analysis and insight 30, reproducibility and
AI-use 15.

## What to build (C, GCC)

A small common API (`build`/`insert`, `query`, `delete` where supported, `bits_per_entry`,
`stats`) over 64-bit keys, with one strong, documented hash (e.g. a seeded 64-bit mixer such as
the murmur3/splitmix64 finalizer or wyhash-style mix) from which each filter derives what it
needs (justify independence, e.g. split one 64-bit hash or rehash with different seeds).

1. **Blocked Bloom filter** (baseline): each key maps to one 64-byte cache-line block, k bits set
   within the block (use multiple 64-bit words; derive bit positions from one hash). Size m from
   the target FPR and n; choose k optimally for the blocked case and say how blocking raises the
   FPR versus a classic Bloom at the same bits/entry (you may measure a classic unblocked Bloom
   too, cheaply, as the comparison point — it makes the cache-behaviour story concrete).
2. **XOR filter** (static): 3-wise XOR filter with the peeling build (Graf & Lemire 2020), capacity
   ≈ 1.23·n + 32 slots, fingerprints of **8, 12 and 16 bits** (12-bit: pack or store in uint16 and
   report the bits honestly — say which). Record build time and build retries.
3. **Cuckoo filter** (dynamic): 4-way buckets, partial-key cuckoo hashing
   (i2 = i1 XOR hash(fp)), fingerprints of **8, 12, 16 bits**, bounded evictions (e.g. 500 kicks),
   insert/query/**delete**; count evictions per insert and insertion failures; never let a failed
   insert silently lose a previously stored fingerprint (a classic bug: the evicted victim must
   be kept, e.g. in a one-entry stash, or the failure must be reported correctly — document what
   you do).
(Quotient filter is the third option; you need only two advanced filters — XOR + Cuckoo.)

Optional if time allows: read-only multithreaded lookups (filters are immutable during the
read phase, so lookups are race-free) with threads 1, 2, 4, 8 pinned to physical cores 1..8.
This is listed as "if concurrency is implemented" — do it, it is cheap and adds points.

## Correctness and validation

- **No false negatives**, ever: every inserted key must query true (test at all sizes/widths,
  after deletes of *other* keys, after failed inserts).
- Deletes: insert set S, delete half, remaining half still present; deleted keys' positive rate
  falls to ≈ the FPR; deleting a non-inserted key is handled per the documented semantics.
- XOR: every key queries true after build; build failure path exercised.
- **FPR on an independent negative set**: keys guaranteed disjoint from the positive set
  (e.g. generate from a different seeded stream and filter out collisions with a hash set, or use
  disjoint key ranges *after* hashing — justify). Report the 95 % confidence interval
  (binomial) and use enough negatives (≥ 10⁷ or ≥ 100/FPR) that 0.1 % targets are resolved.
- `make test` runs all of this (plus an ASan/UBSan build) and prints pass counts.

## Experiments (each with a hypothesis box first)

Set sizes 1 M, 5 M, 10 M keys (memory is not a problem: 64 GB). Keep the timed budget in mind.
1. **Space vs. accuracy**: measured bits per entry (actual allocated bytes·8 / n) vs achieved FPR
   for all filters at targets 5 %, 1 %, 0.1 % (Bloom sized per target; for fingerprint filters
   map fingerprint width → FPR and show where each target is/isn't reachable — e.g. 8-bit cuckoo
   ≈ 3 %, XOR8 ≈ 0.39 %). Plot FPR (log) vs bits/entry with the theoretical curves
   (Bloom: (1−e^{−k/b})^k, blocked-Bloom penalty, XOR: 2^{−f}, cuckoo: ≈ 2b/2^f at load α).
2. **Lookup throughput and tail latency vs negative-lookup share** 0 %, 50 %, 90 %, at each set
   size. Throughput from a timed batch of random lookups; latency p50/p95/p99 from per-lookup
   timing with `rdtscp`/`__rdtsc` around *individual* lookups on a sampled subset (subtract and
   report the timer overhead measured with an empty body; convert cycles→ns via the measured TSC
   frequency), and explain why negatives are cheaper for Bloom (early exit) but not for XOR
   (always 3 probes) or cuckoo (always 2 buckets). Random keys so lookups miss cache at 10 M.
3. **Insert/delete throughput vs load factor** for cuckoo: fill in steps (e.g. 10 %→95 %) and
   time each step; record evictions per insert, failure rate and the load at first failure, for
   each fingerprint width. Delete throughput vs load. XOR: build throughput vs n (static).
   Bloom: insert throughput (no delete — explain why).
4. **Cache behaviour**: `perf stat` (`:u`: cycles, instructions, `LLC-load-misses`,
   `dTLB-load-misses`) for lookups at 1 M (fits in L3?) vs 10 M (does not) per filter; relate
   misses per lookup to the probe count of each structure (blocked Bloom 1 line, cuckoo 2, XOR 3).
   Optionally THP on/off via madvise (verified) to show the TLB component.
5. **Thread scaling** of read-only lookups (if implemented).
6. **Pitfall / subtle issue**: describe at least one real one, measured — e.g. a negative set that
   overlaps the positives (inflates FPR), sequential integer keys with a weak hash (FPR far off
   theory), deriving bucket index and fingerprint from the same hash bits (correlated → higher
   FPR), measuring latency with a timer whose overhead dominates, or the cuckoo
   lost-victim-on-failure bug. Ideally one you actually hit; show before/after numbers.

## Report sections (suggested)

Introduction; Methodology; Filter designs (layout, parameters, hash use, delete semantics,
diagram-free but precise); Correctness & validation; Space vs accuracy; Lookup throughput &
tail latency; Insert/delete & load factor; Cache behaviour; Thread scaling; Pitfall;
Negative/failure case (e.g. where the "smaller" filter loses on throughput, or cuckoo at high
load); Static vs dynamic trade-offs and recommendations; Limitations; AI-use note; Conclusion;
Appendix: reproducibility + verbatim prompts.
