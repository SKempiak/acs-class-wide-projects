# Track A — what each prompt produced

Every prompt in this folder was written by the author (the orchestrator) and given verbatim
to a Claude Opus 5.5 sub-agent; the dispatch message is in `README.md`. Full per-project
logs of what broke and was corrected are in each project's `AI_NOTES.md` and its report's
AI-use note. All numbers come from runs on the test host (i9-10900F, SMT on, powersave, turbo on).

| Prompt | Result | Orchestrator review |
|---|---|---|
| `00_shared_brief.md` | Common conventions followed by all four agents: one folder each, `make test`, raw+processed data with `env.txt`/`commands.txt`, CSV-driven numbers, verbatim prompts in the appendix. The `flock` lock serialised every timed run; no two timed runs overlapped. | Residual noise source found by A2: the lock covered CPUs 1–9 but not their SMT siblings, where other agents' unpinned work (e.g. `pdflatex`) could land. Disclosed in A2 §6.1. |
| `A1_01_os_cpu_features.md` | SMT pairs/sweep/ports, THP sweep + fault cost, SMT × TLB interaction, three measured pitfalls; 31+25+25+10 tests. | Verified the claimed ACPI GPE 42 storm independently (≈70 events/s). Found the main batch had used GPE-synchronised windows that the agent's own pitfall test showed were worse → `A1_02`. |
| `A1_02_review_free_running_rerun.md` | Main batch re-run free-running; noisy windows 37–45 % → 26–27 % (interaction 14 → 24 %); headlines unchanged within a few %; 4 KiB interaction extended to 6 footprints, which narrowed the SMT × huge-page claim to ≤ 2 GiB. | Accepted. |
| `A2_01_dense_vs_sparse_matmul.md` | Scalar/AVX2/tiled GEMM, CSR-SpMM with N-tile, schedules, break-even at three structures and two shapes, working set, two-roof roofline, conversion amortisation, gather pitfall (35× slower); 49 238 checks. | Same configuration reported as 600 and ~790 GFLOP/s at 8T in two runs → `A2_02`. |
| `A2_02_review_rerun_8t.md` | Cause measured, not guessed: all-core clock falls 4.56 → 3.2–3.5 GHz within ~6 s of sustained AVX2 load, and busy SMT siblings cost ~⅓ at equal clock (801 vs 544 GFLOP/s); harness paths equivalent. 8T cross-over now reported as a range (uniform 12.6–16.3 %). | Accepted. |
| `A3_01_approximate_membership_filters.md` | Blocked/classic Bloom, XOR 8/12/16, cuckoo 8/12/16; 0 false negatives over 1.35×10⁹ probes; FPR within 0.96–1.07× of model; lookup/tail vs negative share at 1M/5M/10M/40M; load-factor, THP, threads; shipped-and-caught blocked-Bloom hash bug as the pitfall. | Checked coverage of the required set sizes × negative shares. Accepted without follow-up. |
| `A4_01_concurrent_hash_table.md` | Coarse / 1024-stripe / striped-rwlock table; 118 tests, TSan suite with two deliberate bugs (TSan misses check-then-act; targeted test catches 16–20/20); false sharing up to 34× with HITM; Karp–Flatt with a cycle-inflation model. | Accepted without follow-up. |
