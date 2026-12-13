# AI_NOTES — Project A3 (Approximate Membership Filters)

Running log kept by the AI sub-agent (Claude Opus 5.5, dispatched by the author — the
orchestrator, who wrote the prompts in `04_prompts/track_a/`). Every entry is something that actually
happened while building this project; the report's AI-use note is summarised from this file.

## 2026-12-10

- Read the shared brief, the A3 prompt, the assignment PDF and the reference projects
  (`02_...`, `03_...`): layout, `run.sh` structure, `\csvq` helpers, report sections.
- Wrote `src/amq.h`/`src/amq.c` (blocked + classic Bloom, XOR 8/12/16 with peeling, cuckoo
  8/12/16 with partial-key hashing and rollback on failed insert) and `src/amqtest.c`.
- **Bug found by the first test run (blocked Bloom bit positions).** Bit positions are 9-bit
  chunks of a 64-bit mixed word, 7 per word. For k > 7 the first version re-mixed the
  *exhausted* word (`x` after seven `>>= 9` is 0 or 1), so positions 8..k took one of only two
  patterns for every key. At the 0.1 % target (k = 11) the measured FPR was 0.00126 vs the model
  0.00100 (1 M keys, 2 M negatives) and only 36.7 % of bits were set instead of 43.8 %. Targets
  with k <= 7 (5 %, 1 %) were unaffected, which is why it looked fine at first. Fix: word r is
  `fmix64((h ^ C) + r * golden)`, a fresh mix of the key hash. The buggy derivation is kept
  behind `AMQ_BB_WEAK_REMIX` for the pitfall section.
- **Test tolerance too loose.** The first FPR acceptance band (model x 1.35 + 5 sigma) *passed* the
  buggy filter. Tightened to model +-10 % +- 4 sigma, and added "detector" tests asserting that the
  weak-remix Bloom and the correlated-bits cuckoo variant FAIL the band (so the check can catch
  the bug class it is meant for).

## 2026-12-10 19:55 — infrastructure done, timed runs started

- Wrote `amqbench.c` (modes fpr/lookup/threads/cuckoo/build/overfill/timer), `run.sh`,
  `process.py`, `validate.sh`; `make test` = 87 unit tests + ASan/UBSan + QUICK end-to-end gate.
- **Test bug:** the first correlated-cuckoo "detector" test counted false negatives over all keys;
  with correlated bits many inserts *fail* (all keys of a bucket share a fingerprint), so failed
  keys were miscounted as false negatives. Now counts only successfully inserted keys.
- **Counter multiplexing:** wrapping lookup runs in `perf stat` (3 events) while amqbench opens its
  own 4-event group made the in-process group multiplex, and the code (correctly) reported NaN.
  Lookup-mode runs are no longer wrapped; they report effective GHz from their own cycles count.
- Edited `run.sh` while a chained `run.sh lookup` was running (bash reads scripts lazily) —
  must check the chain log for a parse error at the end of that run; rerun `process.py` regardless.
- fpr run 20261210-195136 done: every filter within a few % of its model. Blocked Bloom is
  0.4/0.9/1.9 % ABOVE the textbook Poisson model at 5/1/0.1 % (CI excludes the model at 0.1 %).
  Hypothesis (Jensen: the model uses E[fill]^k, but with 512-bit blocks the fill varies) checked
  with an exact occupancy DP: measured/exact = 0.99–1.00. Added `bbloom_exact.csv`.

### Hypotheses written BEFORE the lookup / cuckoo / build / thp / threads / pitfall data
- Lookup: at 1 M all filters are L3-resident (<= 4 MiB), batch cost ~5–15 ns. At 40 M (> L3)
  the batch cost is set by misses / memory-level parallelism (~10 outstanding L1D misses):
  blocked Bloom 1 line ~10 ns, cuckoo 2 lines ~20 ns, XOR 3 lines ~25–30 ns, classic Bloom
  positives k=7 lines ~60 ns but negatives only ~2 lines (early exit at fill ~0.5).
  Negatives: blocked Bloom saves compute but its early exit is a data-dependent branch, so a
  50/50 mix may be *slower* than all-positive (mispredictions); XOR and cuckoo flat within ~5 %.
  Latency (serialised single lookups): p50 at 40 M ~ one DRAM latency (80–100 ns) for every filter,
  because the probes of one lookup are independent and overlap; p50/batch ratio = MLP, 3–8x at 40 M.
- Cuckoo insert: flat ns/insert until load ~0.8, then evictions/insert rise steeply; first failure
  at load 0.95–0.97; f=8 maybe slightly earlier (only 255 distinct alternate offsets); delete cost
  ~ lookup cost, slightly higher at high load (more keys sit in their second bucket); FPR ~ 8a/2^f.
- XOR build: ~100 ns/key at 1 M rising to ~250 ns/key at 20 M (construction array 16 B/slot
  leaves L3); <= 1 retry at >= 1 M keys. Bloom insert ~ its lookup cost.
- THP off at 40 M: +10–30 % lookup time from dTLB page walks (STLB reach 6 MiB with 4 KiB pages),
  more for XOR (3 probes) than blocked Bloom (1 probe).
- Threads (read-only): near-linear on 1–8 physical cores; at 40 M, XOR with 3 lines/lookup at
  8 threads may approach DRAM bandwidth (~47 GB/s peak, 2 x DDR4-2933); 16 threads (SMT) +20–40 %
  for DRAM-bound lookups (more outstanding misses), little for L3-resident ones.
- Pitfalls: weak remix ~1.25x FPR at 0.1 % (k=9 uses 2 remix words... positions 8,9 degenerate),
  no change at 5 % (k<=7); correlated cuckoo bits: FPR near the fraction of non-empty buckets
  (~1 at high load); lost victim: ~1 false negative per failed insert.
- **validate.sh lost the unit-test log:** it tee'd amqtest's output to stderr and the `if` discarded
  stderr, so the archived `make_test.txt` had no unit-test lines (tests.csv showed -1). Fixed by
  writing to a temp file and printing it; the archived test run was repeated.
- **Latency-sample bias caught before the lookup run started:** the per-lookup latency loop timed
  the LAST 200 k queries of the batch, whose filter lines had just been touched; at 40 M keys a
  good part of those 13–38 MiB of lines would still be in the 20 MiB L3, flattering p50/p99.
  Changed to the FIRST 200 k queries (touched ~8 M lookups earlier). Rebuilt atomically
  (compile to a temp name + mv) while the chained run was still waiting for the lock.

## 2026-12-10 20:10–20:40 — lookup data in, writing
- Lookup hypothesis REFUTED for the Bloom filters at 40 M: blocked Bloom (1 line) is ~2x slower
  than XOR8 (3 lines). Misses per lookup match the probe count, but ns/lookup tracks
  instructions/lookup (out-of-order window limits overlap across lookups). Reported as such.
- **Self-correction (unsupported number):** the first draft of the cache section quoted a slope of
  "about 0.35 ns per instruction" estimated by eye; the real least-squares fit (added to
  process.py as `ins_fit.csv`) is 0.27 ns/instruction, r = 0.86. Text now quotes the CSV.
- **Self-correction (wrong expectation in prose):** the draft said L1D misses would be "one per
  lookup" for blocked Bloom; measured 2.1. Text now reports the measurement and labels the
  next-line-prefetcher explanation as unverified.
- **Stale method text:** methodology still said latency used the LAST 200 k queries after that
  was changed to the FIRST 200 k; fixed.
- pgfplots: `bar width` inside groupplot options needs the `/pgf/` prefix (LaTeX error, fixed).
- Report length: the first full draft was 27 pages against the 12–18 page target; prompts
  appendix set in two columns, sections trimmed.

## 2026-12-10 20:40–21:25 — remaining data, final build
- All timed runs done (lock held 11.4 min total). `make test`: 87/87 unit, 87/87 ASan+UBSan, 13/13 gates.
- Hypotheses refuted or partly refuted and reported as such: cuckoo insert is not flat below load 0.8
  (doubles by 0.5); f=8 does not fail earlier; THP-off costs 0.96–1.19x, not 1.1–1.3x, and XOR is
  not hurt more than blocked Bloom; correlated cuckoo bits do not cause early insert failures at
  load 0.6 (only the FPR explodes); cuckoo12/16 negatives at 40 M are 11–13 % cheaper (unexplained);
  XOR12 packing is slower than XOR16 except at 10 M.
- **Self-corrections in prose:** "about twice as slow" for uncorrected timer readings replaced by the
  CSV ratio (1.5x); "XOR p99 within 1.4x of p50" replaced by the CSV range (1.16–1.26x); "p95 ~ 110 ns"
  replaced by the measured 83–210 ns range; the methodology's "sized to fit an hour" replaced by the
  measured lock time; build text no longer claims a hand-computed "2–4x".
- LaTeX: `##1` needed for `\pgfplotsinvokeforeach` inside `\IfDataExists`; multicol around the
  prompt listings exhausted TeX main memory, replaced by `\twocolumn` for that appendix.
- Length: final PDF is 26 pages (target "roughly 12–18"); cut from 28 by trimming, still over.
