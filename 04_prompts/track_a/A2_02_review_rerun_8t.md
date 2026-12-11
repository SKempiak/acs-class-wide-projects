# A2 prompt 02 — orchestrator review: resolve the 8-thread dense discrepancy

Your report is accepted and committed (2e068bb). One weakness costs experimental-rigor points:
the tiled dense kernel at 8 threads reads ~600 GFLOP/s in the scaling run (3.65 GHz) but ~790 in
the break-even run, and the 8-thread median relative IQR is 22 %. A grader will see two numbers
for the same configuration and no resolution.

1. Re-run, under the shared lock (≤ 15 min per acquisition, ≤ 30 min total), the 8-thread
   tiled dense configuration that appears in both experiments plus the scaling sweep for tiled
   dense (1, 2, 4, 8 threads), **interleaving** thread counts and the two experiments' settings
   within each repetition, with ≥ 7 repetitions, recording effective GHz (cycles:u / task-clock)
   per sample and the per-thread CPU as before.
2. Find out *why* the two runs differ (frequency? matrix size or tile settings differ between the
   two harness paths? warm-up? OMP placement?) — check rather than guess — and say so in the
   report. If it is frequency, also report GFLOP/s per GHz so the comparison is clock-normalised.
3. Process the new run as the primary source for the 8-thread dense numbers, keep the old raw
   runs (listed as superseded in the appendix table), and re-check every sentence that quotes the
   affected numbers (abstract, §6, §7 cross-over at 8T, §12, conclusion). The cross-over density
   at 8T must be recomputed if the dense 8T time changes.
4. Add an entry to `AI_NOTES.md` and the AI-use note, rebuild in final mode (0 acs warnings),
   check the plot pages, and reply with a short summary of what changed (old → new numbers).
   The page count is fine; do not spend effort trimming. Do not commit.
