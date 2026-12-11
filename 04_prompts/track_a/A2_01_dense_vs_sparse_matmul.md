# A2 prompt 01 — Dense vs. sparse matrix multiplication (190 pts)

Read `04_prompts/track_a/00_shared_brief.md` first; it is part of this prompt. Your folder is
`06_A2_Dense_vs_Sparse_Matrix_Multiplication/` (root `make a2`). This is the highest-value
Track A project; the grading table is: implementation correctness 60, experimental design 35,
break-even and roofline analysis 45, reproducibility and AI-use 20, report quality 30.

## What to build (C, GCC, OpenMP)

All matrices float32 (state why; optionally float64 for one comparison), 64-byte aligned.

1. **Dense GEMM `C = A·B`** (M×K times K×N), row-major by default, with these variants selectable
   at run time so SIMD and threading effects can be separated:
   - `scalar`: naive i-k-j loop compiled so it does **not** vectorize (separate translation unit
     with `-O3 -fno-tree-vectorize -fno-tree-slp-vectorize`; verify with `objdump`).
   - `simd`: same loop order, AVX2+FMA (`-O3 -march=native`, or explicit `_mm256_fmadd_ps`
     intrinsics — intrinsics give you control; your call, justify it).
   - `tiled`: cache-blocked (tile sizes as knobs, e.g. MC/KC/NC chosen for L1/L2) with an AVX2
     register-blocked micro-kernel. This is the "optimized dense" baseline.
   - Threading: OpenMP over row blocks of C, `OMP_PROC_BIND=close`, `OMP_PLACES` set to physical
     cores 1..9 (not 0); threads 1, 2, 4, 8 (and optionally 9). Each variant × threads gives
     scalar-1T, SIMD-1T, scalar-MT, SIMD-MT — the four quadrants the PDF asks for.
2. **CSR-SpMM `C = A_sparse · B_dense`** (your own kernel; required) — row-parallel:
   for each row i, for each nonzero (k, a_ik): `C[i,:] += a_ik · B[k,:]`.
   - `scalar` and `simd` (AVX2 FMA across the N dimension of the B row) variants, plus an
     inner-loop **tile width** knob over N (e.g. 8, 16, 32, 64, full) so that a C-row tile stays
     in registers/L1 while streaming the row's nonzeros.
   - Threads with OpenMP; compare `schedule(static)` vs `schedule(dynamic, chunk)` on a skewed
     (power-law row length) matrix — robust threading is graded.
   - Optional (only if time allows): CSC variant or column-major B/C layout to show the layout
     effect. At minimum run **row-major vs column-major B** for CSR (column-major B destroys the
     contiguous B-row access) — this is a natural AI-resilience case.
3. **Dense→CSR conversion** (timed separately) and a CSR validator (row_ptr monotone, col indices
   in range and sorted, nnz consistent).
4. **Generators** (seeded, deterministic): uniform random sparsity at a given density;
   power-law/skewed row lengths; banded or block-diagonal structure (to show structure matters at
   equal density).
5. **Peak/bandwidth probes** for the roofline: a single-core and all-core FMA-throughput kernel
   (independent accumulator chains) for peak GFLOP/s, and a STREAM-like read/triad kernel for
   achieved DRAM bandwidth with the same threads/pinning. Measured on this machine, not quoted
   from a datasheet (you may cite the theoretical numbers alongside).

## Correctness (60 pts — make this airtight)

- Reference: naive triple loop in **double** accumulation; compare every variant with relative
  tolerance scaled by K (justify the tolerance; FMA and reordering change rounding).
- Randomized tests over many shapes including rectangular, non-multiples of 8 and of the tile
  sizes, M or N or K = 1, empty rows, all-zero matrix, a fully dense "sparse" matrix, density
  extremes; every thread count; static and dynamic schedules. Dense and sparse results must also
  agree with each other on the same matrix.
- `make test` runs it all (plus a `-fsanitize=address,undefined` build and an OpenMP run under
  ThreadSanitizer if it works with libgomp; if TSan false-positives on libgomp, say so and rely on
  the randomized multi-thread comparisons), and prints pass counts.

## Experiments (each with a hypothesis box first)

Pick sizes that fit the time budget (scalar dense at 4096³ is ~1 min per rep — do not do that
many times; use 1024–2048 for scalar and extrapolate nothing).
1. **Baselines**: scalar vs SIMD single-thread for dense (naive and tiled) and CSR at a mid density.
2. **SIMD × threading decomposition**: speedup of SIMD-only, threads-only and combined vs scalar-1T,
   for dense and for CSR (at e.g. 1 % and 10 %). Show threading scales to the bandwidth limit for
   SpMM but nearly linearly for compute-bound dense GEMM; explain with roofline.
3. **Density break-even** (core result): fixed square size (e.g. 2048, N columns of B = 2048 or a
   smaller N like 256 — think about what matters), density sweep ≈ 0.1 %, 0.2 %, 0.5 %, 1, 2, 5,
   10, 20, 30, 50 %; best dense vs best CSR runtime (and effective GFLOP/s counted as 2·M·N·K for
   dense and 2·nnz·N for sparse — state both "useful" and "dense-equivalent" throughput). Mark the
   cross-over density, interpolated, for 1T and for 8T, and explain why it moves with threads.
   Repeat at a second size or a rectangular shape, and with the skewed/banded structures.
4. **Working-set transitions**: sweep size so that the working set crosses L1/L2/L3/DRAM, for
   dense tiled vs untiled and for CSR; annotate cache boundaries; use `perf stat` (`:u`,
   e.g. `cycles`, `instructions`, `LLC-loads`, `LLC-load-misses`) at a few points.
5. **Roofline**: arithmetic intensity for dense (tiled: compute-bound) and CSR-SpMM (derive bytes
   per FLOP from values+indices+B-row traffic+C traffic; state the cache assumptions, best and
   worst case), plot achieved GFLOP/s vs AI against measured peak and measured bandwidth roofs,
   1T and 8T.
6. **Conversion amortization**: time dense→CSR vs one SpMM; compute how many multiplies are needed
   before conversion pays off at each density.
7. **AI-resilience checkpoint**: an apparently optimized implementation that loses — e.g. CSR with
   column-major B, or `schedule(static)` on the power-law matrix, or SIMD CSR at 0.1 % where the
   row has fewer nonzeros than vector lanes, or "sparse is always faster below X %" ignoring
   conversion. Measure it and explain it with counters/roofline.
8. GPU extension: not possible (no CUDA toolkit) — one sentence.

## Report sections (suggested)

Introduction; Methodology (environment table, flags, pinning, timing, reps); Implementation
(dense variants, CSR kernel, tiling, threading design and why it is race-free); Correctness;
Baselines; SIMD × threading; Density break-even; Working set; Roofline; Conversion cost;
AI-resilience checkpoint / negative case; Anomalies & limitations; Practical recommendations
(when to use sparse, which kernel, thread count); AI-use note; Conclusion; Appendix:
reproducibility + verbatim prompts.
