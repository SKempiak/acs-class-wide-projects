# Track A — shared brief for every sub-agent (part of each project prompt)

You are one of four coding sub-agents working in parallel on the ECSE 4320/6320 **Track A**
projects. An orchestrating Claude Code session (Claude Opus 5.5) wrote this brief and your
project prompt, will review what you produce, and may send follow-up prompts. Everything you
are told lives in this file plus your project file in `04_prompts/track_a/`; both are quoted
verbatim in your report's appendix, so treat them as the specification.

The assignment text is `ECSE4320_6320_TrackA_Projects.pdf` (in `/data/excalidev/repos/ACS/`;
read it with `pdftotext -layout`). It is due **December 11, 2026**. The student earned 100 % on
the class-wide projects with the style already in this repository — match that standard.

## Repository

- Work only in the worktree `/data/excalidev/repos/ACS-trackA` (branch `track-a`).
- Your project lives in **one folder only**, named in your project prompt, with the same layout
  as the class-wide projects:
  ```
  <project>/code/     Makefile, src/, scripts/, data/raw/<experiment>/<YYYYmmdd-HHMMSS>/, data/processed/, README.md
  <project>/latex/    main.tex, latexmkrc, sections/NN_*.tex, data/ (synced CSVs), <project>.pdf
  <project>/AI_NOTES.md   running log of what you (the AI) did, what broke, and what you corrected
  ```
- Shared, read-only for you: `00_common/` (C helpers `common.h/common.c`: timer, aligned alloc,
  pinning, sinks; `tools/summarize.c` for median/IQR; `scripts/sync_data.sh`; LaTeX `preamble`,
  `macros`, `environment_table`, `references.bib`). Use `00_common/latex/system_info_tracka.tex`
  (**not** `system_info.tex`, which describes the October environment). If you need a helper or
  a bibliography entry that is not there, put it in your own folder (e.g. `latex/local_macros.tex`,
  `latex/local.bib` added with a second `\addbibresource`).
- Study the reference projects before writing anything: `02_Cache_and_Memory_Performance_Profiling/`
  and `03_SSD_Performance_Profiling/` (code layout, `run.sh` structure with one sub-command per
  experiment, `env.txt`/`commands.txt` captured per raw run, `validate.sh`/`make test`, report
  sections, the `hypothesis` box, `knobs` table, `\IfDataExists`, pgfplots read straight from
  CSV, and the `\csvget`/`\csvq` helpers in `03_SSD_Performance_Profiling/latex/ssd_macros.tex` so
  that numbers quoted in the text are read from the processed CSVs at compile time).
- Do **not** edit other projects, `00_common/`, the root `Makefile` or root `README.md`, and do
  **not** run `git commit`/`git add` — the orchestrator commits. The root Makefile already has a
  target for your project (`make a1|a2|a3|a4` builds `<project>/latex/main.tex` with latexmk and
  copies the PDF to `<project>/latex/<project>.pdf`).

## Test machine (measured 2026-12-10)

Intel Core i9-10900F (Comet Lake), 10 cores / 20 threads, **SMT on** (logical CPU *n* and *n*+10
are siblings), 1 socket, 1 NUMA node. L1d 32 KiB and L2 256 KiB per core, L3 20 MiB shared.
2 × 32 GiB DDR4 at 2933 MT/s (2 channels). Arch Linux, kernel 7.3.7, GCC 16.2.1, Clang 23.1.5,
`perf` 7.3.8. THP mode `always`, `nr_hugepages = 0`.

Constraints you must work within and document honestly (never pretend otherwise):
- **No root.** Governor is `powersave` (intel_pstate/HWP, EPP balance_performance) and turbo
  is **on**; neither can be changed. Mitigate: warm up before timing, repeat (≥ 5 reps, report
  median and IQR), interleave configurations rather than running all reps of one config back to
  back, and record the frequency you actually got (e.g. `perf stat -e cycles:u,task-clock` →
  effective GHz) so the reader can see drift. Do not claim fixed frequency.
- `perf_event_paranoid = 2`: user-space counters only — use `:u` events on your own process
  (`perf stat -e cycles:u,instructions:u,...`). Keep **≤ 4 events per group**; the NMI watchdog
  holds one counter and more events cause multiplexing / `<not counted>`. Check `perf list` for
  model-specific names (e.g. `dtlb_load_misses.walk_active`, `mem_load_l3_hit_retired.xsnp_hitm`).
- No `valgrind`/Helgrind; ThreadSanitizer (`gcc -fsanitize=thread`) and ASan/UBSan work.
- No BLAS/LAPACK, no numpy/matplotlib. Use C for benchmarks, Python 3 **stdlib only** (or the
  `summarize` tool) for processing, and pgfplots for every plot.
- An RTX 3070 is present but there is **no CUDA toolkit** (`nvcc` missing): skip the optional GPU
  extension and say so in one sentence.
- No hugetlbfs pages can be reserved (needs root); THP via `madvise(MADV_HUGEPAGE)` /
  `MADV_NOHUGEPAGE` works per region and must be **verified** (e.g. `AnonHugePages` in
  `/proc/self/smaps_rollup` or per-mapping in `/proc/self/smaps`), never assumed.

## CPU-sharing protocol (four agents share this machine — follow it exactly)

1. **Core 0 and its sibling 10 are the development cores.** Builds, unit tests, sanitizer runs
   and quick smoke tests run under `taskset -c 0,10` and must stay short (seconds, not minutes).
2. **Every timed measurement run** (anything whose numbers go in the report) runs under the
   shared exclusive lock and **never uses CPUs 0 or 10**:
   ```
   flock -w 3600 /tmp/claude-1000/s/135918132432/scratchpad/bench.lock <your run command>
   ```
   Launch it with the Bash tool's `run_in_background` (the lock can be held by another agent for
   a while) and wait for the completion notification; do not poll in a tight loop.
3. Hold the lock for **≤ 15 minutes at a time** (one experiment per acquisition, then release),
   and keep your project's total timed budget to roughly **60–75 minutes**. Size your sweeps for
   that: choose repetitions and sizes that fit, and say in the report what you cut and why.
4. Each raw run directory records `env.txt` (from `00_common/code/scripts/collect_env.sh` or your
   own equivalent: CPU, governor, turbo, SMT, THP, kernel, compiler, load average **before** the
   run, the effective frequency if measured) and `commands.txt` (the exact commands).
5. State in the methodology section that other development work ran on CPUs 0/10 during the
   measurements and that timed runs were serialised with a lock; this is a known residual noise
   source alongside turbo.

## Report requirements (all four projects)

The common requirements from the PDF are graded in every project. Each must be visible:
1. **AI-use note** (own section): what AI helped with and what was independently tested or
   modified. Be truthful: you (a Claude Opus 5.5 sub-agent dispatched by a Claude Code
   orchestrator) wrote the code, ran the timed experiments and drafted the report; the
   orchestrator wrote the prompts and reviewed results; the student reviews and submits. List the
   concrete mistakes that were caught and corrected (keep `AI_NOTES.md` as you go so this list is
   real, not invented). Point to the appendix with the verbatim prompts.
2. **Hypothesis before every major experiment** — use the `hypothesis` tcolorbox, written from
   first principles with a numeric expectation where possible, then compare it with the data
   (confirmed / refuted / partly, and why).
3. **Controlled methodology** — `\input{../../00_common/latex/environment_table}` with
   `\acspinning` defined; plus flags, thread pinning, repetitions, warm-up, timer, statistics.
4. **Correctness and sanity checks** — reference outputs, randomized tests, invariants,
   sanitizer runs; a `make test` target that runs them and exits non-zero on failure; report
   the pass counts.
5. **Reproducible repository** — `code/README.md` (build, run each experiment, knobs, data
   layout, how to rebuild the report), run scripts, processing scripts, raw data, processed data.
   Every figure and every number in the text traces to a committed CSV; an appendix table maps
   each figure/table to its raw run directory (see the SSD report's `A_reproducibility.tex`).
6. **Negative / failure case** — where the technique does not help, breaks down, or misleads,
   measured, not asserted.
7. **AI-resilience checkpoint / pitfall** — a plausible but flawed benchmark or implementation
   (ideally one that you or a naive AI version actually produced), the measured evidence that it
   is wrong, and the correction.
8. **Appendix "Prompts given to the AI agent"**: include this file and your project prompt
   verbatim with `\lstinputlisting[breaklines]{../../04_prompts/track_a/<file>.md}` (and any
   follow-up prompt files the orchestrator adds later in that folder for your project).

Style: concise, technical, first-person-plural is fine; author/course macros from
`00_common/latex/macros.tex`; title "Project A<n>: <name>"; `\date{December 11, 2026}`. Aim for
roughly 12–18 pages including figures and appendices. Draft mode shows `\rubric{...}{pts}{...}`
boxes — put one at the top of each section mapping it to the grading table so coverage is
obvious, and make sure **every rubric row is visibly addressed**. Plots: readable axis labels
with units, log axes where ranges span decades, legends that do not cover data, IQR error bars
where repetitions exist.

## Honesty rules (non-negotiable)

- Never fabricate, estimate-and-present-as-measured, or "fill in" a number. If an experiment was
  not run, the report says so. If a result contradicts the hypothesis, report it and explain it.
- Every quoted number is read from a CSV at compile time (`\csvq`-style) or copied from one with
  the file named; re-check text against the final data before you finish.
- Prefer fewer, solid experiments over many shaky ones, but cover every required experiment.

## Definition of done

1. `make -C <project>/code` builds warning-free with `-Wall -Wextra`; `make -C <project>/code test`
   passes (run it under `taskset -c 0,10`).
2. All raw data committed under `code/data/raw/`, processed CSVs under `code/data/processed/` and
   synced to `latex/data/`.
3. From the repo root, `make <a1|a2|a3|a4>` builds with no LaTeX errors, and the final-mode build
   (`cd <project>/latex && latexmk -g -usepretex='\def\acsfinal{}' main.tex`) prints no
   `Package acs Warning` (no TODO, no `\tbd`, no missing data). Leave the final-mode PDF at
   `<project>/latex/<project>.pdf`.
4. Look at the rendered PDF pages that contain plots (`pdftoppm -png -r 60 -f N -l N` and view
   the image) to confirm plots are not empty, clipped or unreadable.
5. Finish with a short report to the orchestrator: what was built, headline results (with
   numbers), each rubric row and where it is addressed, anything weak/missing/not run, and the
   list of corrections recorded in `AI_NOTES.md`.
