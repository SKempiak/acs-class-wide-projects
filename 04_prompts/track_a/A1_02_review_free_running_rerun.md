# A1 prompt 02 — orchestrator review: re-run the main batch free-running

Your report is accepted and committed (d53dcee). The orchestrator confirmed the ACPI storm
independently (`gpe42` ≈ 70 events/s, > 10⁶ since boot). The weakness that costs rigor points is
the one you found yourself: every main experiment ran in GPE-burst-synchronised mode, which your
own pitfall comparison shows is *worse* (median run fraction 0.82 vs 0.99 free-running), leaving
14–45 % of windows below 0.95.

1. Re-run the main experiments in **free-running** mode (synchronisation off), under the shared
   lock, ≤ 15 min per acquisition, ≤ 50 min total: `smt_pairs`, `thp_sweep`, `interaction`
   (extend the 4 KiB interaction rows to the same footprints as the 2 MiB rows if it fits), and
   `smt_sweep` if budget remains. Keep the same interleaving, repetitions and sanity columns.
2. Make the new runs the primary data; keep the synchronised runs under `data/raw/` as
   superseded and show in one small table that the conclusions agree (or, where they don't, say
   which result changed and why). Report the share of windows with run fraction < 0.95 for the new
   runs.
3. Re-check every sentence that quotes an affected number (abstract, §4–§7, §9, conclusion,
   AI-use note) against the regenerated CSVs; update the pitfall section to say the synchronised
   design was replaced and show the before/after.
4. Add an `AI_NOTES.md` entry, rebuild in final mode (0 acs warnings), check the plot pages and
   reply with a short old → new summary. Page count is fine. Do not commit.
