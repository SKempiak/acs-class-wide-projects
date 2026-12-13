# AI_NOTES — Project A1 (running log)

Written by the Claude Opus 5.5 sub-agent that implemented, ran and drafted this project
(dispatched by the author, who orchestrated Track A and wrote the prompts in `04_prompts/track_a/`).
Entries are in the order they happened. "Correction" entries are the list quoted in the
report's AI-use note.

## 2026-12-10

- Read the shared brief, the A1 prompt, the assignment PDF and the two reference projects
  (`02_Cache_and_Memory...`, `03_SSD...`). Reused ideas (not code files) from
  `02_.../code/src/memprof.h`: 2 MiB-aligned mmap + madvise before first touch, Sattolo ring,
  per-thread `perf_event_open`.
- Checked the machine: SMT siblings are n / n+10 (`thread_siblings_list`), THP `always`,
  defrag `madvise`, `perf_event_paranoid=2`, NMI watchdog on, 53 GiB free, user cgroup
  delegated (`cpu memory pids` in `user@1000.service/cgroup.subtree_control`).
- TLB geometry from CPUID leaf 2 (small helper, leaf 0x18 not supported: max leaf 0x16):
  descriptors 0x03 (DTLB 4K, 64 entries, 4-way), 0x63 (DTLB 2M/4M 32 entries 4-way + 1G 4
  entries), 0xc3 (shared STLB, 4K/2M, 6-way, 1536 entries; 1G 16 entries), 0x76/0xb5 (ITLB).
  So STLB reach is 6 MiB with 4 KiB pages and 3 GiB with 2 MiB pages, as the prompt guessed.
- Event encodings for in-process counting taken from `perf list --details`
  (walk_active = event 0x08 umask 0x10 cmask 1, walk_completed = 0x08/0x0e, stlb_hit = 0x08/0x20,
  mem_load_retired.* = 0xd1, all_loads = 0xd0/0x81).
- Wrote `src/a1.h`, `src/a1bench.c`, `src/faultbench.c`, `src/a1test.c`, `Makefile`.
  `a1test`: 31/31 PASS on CPUs 0,10.

### Corrections

1. **Instruction-count expectation was wrong.** The first `a1test` expected 10/8 = 1.25
   instructions per chase hop; the counter said 1.43. The disassembly shows the 8x-unrolled
   loop has 8 loads + add/cmp/jb = 11 instructions per 8 hops (1.375) plus the per-chunk call
   and clock read. Fixed the expectation (not the measurement).
2. **A frequency "finding" that was really CPU contention.** A smoke test on the development
   core (CPU 0) showed `fma_indep` alone at 3.3 GHz and once at 2.18 GHz vs 4.8 GHz for
   `fma_dep`, and I first read this as the AVX2 frequency licence. The same row had 42 context
   switches in a 0.1 s window: other agents' builds share CPU 0, and `cycles:u / wall time`
   drops when the thread is descheduled. Consequences: (a) every row now records context
   switches (`ctxsw`) and the analysis uses cycles per op (frequency- and preemption-robust)
   next to ns per op; (b) no conclusion is drawn from development-core runs; (c) the AVX-licence
   question is checked on the timed runs instead (see report).
3. **Data race found by ThreadSanitizer.** `make test` runs `a1test` under TSan; it reported
   (intermittently, ~1 run in 3) a race on the shared `g_sink_f64` global of
   `00_common/.../common.c`: primary and co-runner both pushed their results through
   `acs_consume_f64()` at the end of a window. Harmless for timing but a real race; each thread
   now writes a `_Thread_local volatile` sink. Five further TSan runs were clean.
4. **Counter checks are meaningless under sanitizers.** The ASan build reported 2.1 loads and
   10 instructions per hop and 0.3 walks per hop with 2 MiB pages (shadow-memory accesses).
   Counter-magnitude checks are now skipped in sanitizer builds (`-DA1_SANITIZED`) and run only
   in the plain build.
5. **Firmware stolen time invalidated the first timed run.** The first `smt_pairs` run
   (19:43, kept in `data/raw/superseded/`) showed time-based slowdowns with wide IQRs and
   "effective GHz" (`cycles:u`/wall) dropping from ~4.8 to ~3.6 in random rows, while cycles per
   op stayed constant (e.g. `fma_dep`+`fma_dep` on siblings: 1.19x in time, 1.00x in cycles;
   DRAM chase + DRAM chase: 1.25x time, 0.99x cycles). Constant cycles with more wall time means
   the thread lost wall time without being descheduled (1-3 context switches per window).
   `/sys/firmware/acpi/interrupts/gpe42` showed the same ACPI event storm the Project 2 report
   found (and then masked with root): bursts of ~100-140 events about once per second, which we
   cannot mask without root. A `ps` snapshot also showed `rustdesk` (remote desktop) using ~16%
   of a CPU, at that moment on CPU 12 (my sibling CPU). Fixes: (a) `a1_measure` now waits for the
   end of a GPE burst before every window and records the GPE events inside the window (`gpe`
   column, should be 0); (b) env.txt now records a `ps` snapshot of the top CPU consumers before
   and after each run; (c) the stolen-time effect is measured explicitly (pitfall part c: 30
   windows with vs. without synchronisation). The batch was stopped after `smt_pairs` and all
   experiments re-run with synchronisation. Cost: ~1 s per window, so REPS for the two TLB
   experiments went from 7 to 5 to keep each lock acquisition under 15 minutes.
6. **My GPE fix introduced a worse bug, caught by the context-switch column.** The first
   synchronised run showed ~186 context switches per 0.2 s window for the primary thread (0 for
   the co-runner) and effective frequencies down to 2.8 GHz. Cause: I made the main thread poll
   "all windows done?" every 1 ms so it could read the GPE counter right after the window, but the
   main thread is pinned to the primary's CPU (it builds the buffers there), so it preempted the
   primary every millisecond. Now the main thread only sleeps in `pthread_join` and the primary
   reads the GPE counter itself after closing its window. The partial run (65 rows) was deleted
   as invalid. Lesson recorded: every row's `ctxsw` should be ~0-3 and is checked in processing.
7. **"Effective GHz" could not tell a lower clock from stolen time.** In the second synchronised
   run (19:50, moved to `data/raw/superseded/`) `cycles:u`/wall varied from 2.6 to 4.8 GHz with
   0 context switches and 0 GPE events per window, and the primary and a co-runner on a
   *different* physical core always showed the same value (e.g. 2.634/2.632, 4.724/4.723), so the
   effect is package-wide. `cycles:u`/wall cannot distinguish a lower package clock from firmware
   stealing wall time from all cores. Added a separate `ref-cycles:u` counter (fixed counter,
   TSC rate while the thread runs user code): `run_frac` = ref/(wall x TSC) and
   `core_ghz` = cycles/ref x TSC are now in every row. Batch restarted (third time).
8. **The stolen time is invisible to the OS.** With `ref-cycles:u` the core clock turned out
   steady (4.69-4.81 GHz) while the share of wall time spent running user code (`run_frac`)
   varied from 0.69 to 1.00 with 0-3 context switches. A new diagnostic, `stolenprobe`, spins on
   two cores and compares `run_frac` with getrusage: on an otherwise idle CPU, run_frac 0.78 while
   the kernel charged 99.8 % of the wall time as *user* time and ~1000 IRQs/s (the timer). The
   kernel does not see the lost time, which points to firmware (SMM); SMI counts would confirm it
   but `msr/smi/` needs system-wide counting (paranoid 2). Consequence for the analysis:
   slowdowns are computed from `nsr` = ns/op x run_frac (time per op while the thread actually
   ran), which removes the stolen time; raw ns/op stays in every CSV. Added `stolenprobe` to the
   `pitfall` experiment.
9. **Wrong baseline in the interaction slowdowns (processing bug).** The per-repetition slowdown
   divided each row by the "alone" row with the same (process tag, rep, counter set). In the
   interaction experiment one process measures the 4 KiB *and* the 2 MiB buffer, so the 2 MiB
   rows were divided by the 4 KiB alone time: the 2 MiB "alone" row came out at 0.86 instead of
   1.00. Caught because an alone row must have slowdown exactly 1. The baseline key now also
   includes kernel, bytes and page policy; smt_pairs/smt_diag/smt_sweep outputs were byte-identical
   before and after the fix (checked with cmp), only interaction.csv changed.
10. **Port counters added late.** The `fma_indep` + `fma_dep` sibling pair slowed `fma_indep` by
   1.37x instead of the predicted 1.07x. To test an explanation instead of guessing one, I added
   two event sets with per-port dispatch counters (`uops_dispatched_port.port_0/1/5`,
   `resource_stalls.any`) and a separate `smt_ports` run, after the main batch had already
   started; the main batch's binary did not have these sets, the follow-up was run afterwards with
   the rebuilt binary.
11. **The GPE-burst synchronisation was counterproductive — found by the pitfall comparison
   itself.** The final pitfall run measured synchronised and free-running windows side by side.
   `stolenprobe`: synchronised windows (starting 30 ms after a burst) had median run fraction
   0.82 (min 0.50, 24/30 below 0.95) while the free-running windows right after them had 0.99
   (max loss 2.8 %); the L1 chase in a1bench showed the same (wall-time spread 50 % vs 27 %).
   Neither kind of window contained a GPE event, so the stolen time *follows* a burst by up to a
   few hundred ms, and my synchronisation put windows into it. My original assumption (stolen
   time coincides with the burst) had never been tested before the main batch. Consequence: all
   main experiments ran synchronised, 14-45 % of their windows have run fraction < 0.95. They
   remain usable because every configuration was treated alike and interleaved, slowdowns use
   time-while-running (ref-cycles) and are reported next to cycle-based ones, which are
   unaffected (L1 chase 4.139 vs 4.143 cycles/hop). There was no budget left to re-run
   everything unsynchronised; the report states this in Methodology, the pitfall section and
   Limitations instead of presenting the synchronisation as a fix.

## Follow-up after orchestrator review (prompt A1_02_review_free_running_rerun.md)

12. **Main batch re-run free-running.** As asked by the orchestrator's review, the
   GPE-burst synchronisation is now off by default (`a1_gpe_do_sync = 0`, `--gpe-sync 0`,
   `GPE_SYNC=0` in run.sh), while the GPE events inside each window are still counted (before,
   `--gpe-sync 0` also disabled the counting, so free-running rows had gpe = -1). Re-ran
   smt_pairs, thp_sweep, interaction (2 MiB primary), the new interaction4k (4 KiB primary at
   the same six footprints as the 2 MiB rows; before: three), smt_ports and smt_sweep, each in
   its own lock acquisition. Free-running windows need no wait for a burst, so the whole batch
   took far less locked time than the synchronised one. The synchronised runs were moved to
   data/raw/superseded/<exp>_<timestamp> and are processed with the same code into sync_*.csv;
   rerun_compare.csv / Table "rerun" compares the headline results. Note for honesty: free-running
   windows still contain GPE bursts (and stolen time) at random phases — the re-run reduces the
   share of windows with run fraction < 0.95, it does not eliminate it; ref-cycles accounting and
   cycle-based slowdowns stay necessary.
   Result (old synchronised -> new free-running, rerun_compare.csv): windows with run fraction
   < 0.95: smt_pairs 42 -> 26 %, smt_sweep 37 -> 26 %, thp_sweep 45 -> 27 %, but interaction
   14 -> 24 % (that synchronised run had been the luckiest). Headline results within ~4 %:
   fma_indep pair 1.98 -> 2.00, fma_indep+fma_dep 1.37 -> 1.39, DRAM pair 1.00 -> 1.00, stream
   pair 1.85 -> 1.85, THP chase 1.16/1.20/1.45 -> 1.17/1.19/1.41 (1M/1G/4G), 2M walks at 2G with
   hungry sibling 0.255 -> 0.255, huge-page benefit 2G 1.24/1.39 -> 1.22/1.35. Changed more:
   chase-192K pair 3.64 -> 3.26 (L2 misses/hop 0.98 -> 0.85; still in the predicted 3-4x); 4K
   walk cycles at 2G with hungry sibling 152 -> 135 (alone 84 -> 79); SMT sweep 8M other core
   1.36 -> 1.01 (the new value is the one the L3 capacity predicts) and 16M other core
   4.56 -> 1.92 because the *alone* 16M chase took 30 ns instead of 12.5 ns (it sits at the edge
   of the 20 MiB L3, so the ratio depends on the rest of the machine's L3 use; the pair's absolute
   time, ~58 ns, is the same in both runs). The text now quotes the absolute time and calls the
   ratio fragile. New 4K interaction footprints show that at 3 GiB a hungry co-runner on another
   core hurts as much as one on the sibling (L3 competition): benefit 1.27 -> 1.47 (sibling) /
   1.52 (other core), so the "SMT-specific" claim was narrowed to <= 2 GiB.
13. **Two follow-up bugs while re-processing**: (a) the old free-running mode (`--gpe-sync 0`)
   had also switched off the per-window GPE count (gpe = -1); separated into `a1_gpe_do_sync`
   so free-running windows still record bursts. (b) A regex edit to the comparison list in
   process.py broke its syntax (caught by `ast.parse` before running); item names with commas
   would also have broken pgfplotstable, which does not parse quoted CSV fields, so they use ";".
