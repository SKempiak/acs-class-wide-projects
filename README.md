# ACS — Advanced Computer Systems Projects

Code, measured data and reports for the three ECSE 4320/6320 (Fall 2026) class-wide projects.
Every number in the reports comes from a measurement committed in this repository, and each
report's appendix gives the commands that reproduce it.

| Project | What it measures | Report | Project folder (`code/` + `latex/`) |
|---|---|---|---|
| 1. SIMD Advantage Profiling | Scalar vs. auto-vectorized kernels (SAXPY, dot product, elementwise multiply, 3-point stencil) across data types, sizes, alignment and stride; roofline analysis | [PDF](01_SIMD_Advantage_Profiling/latex/SIMD_Advantage_Profiling.pdf) | [`01_SIMD_Advantage_Profiling/`](01_SIMD_Advantage_Profiling/) |
| 2. Cache & Memory Performance Profiling | Latency and bandwidth of L1, L2, L3 and DRAM; access pattern, read/write mix, TLB and huge pages, loaded latency and Little's Law; cross-checked with Intel MLC | [PDF](02_Cache_and_Memory_Performance_Profiling/latex/Cache_and_Memory_Performance_Profiling.pdf) | [`02_Cache_and_Memory_Performance_Profiling/`](02_Cache_and_Memory_Performance_Profiling/) |
| 3. SSD Performance Profiling | NVMe latency, IOPS and throughput vs. block size, read/write mix and queue depth; tail latency, working set and SLC-cache behaviour; cross-checked with FIO | [PDF](03_SSD_Performance_Profiling/latex/SSD_Performance_Profiling.pdf) | [`03_SSD_Performance_Profiling/`](03_SSD_Performance_Profiling/) |

## Track A projects (due December 11, 2026)

| Project | What it studies | Report | Folder |
|---|---|---|---|
| A1. OS & CPU feature exploration | SMT co-scheduling via affinity, transparent huge pages and the TLB, and their interaction (SMT × shared STLB); perf counters, page-size verification, firmware stolen time | [PDF](05_A1_OS_CPU_Feature_Exploration/latex/05_A1_OS_CPU_Feature_Exploration.pdf) | [`05_A1_OS_CPU_Feature_Exploration/`](05_A1_OS_CPU_Feature_Exploration/) |
| A2. Dense vs. sparse matrix multiplication | Scalar/SIMD/tiled GEMM vs. our CSR-SpMM; SIMD × threading, density break-even, working set, roofline, conversion amortization | [PDF](06_A2_Dense_vs_Sparse_Matrix_Multiplication/latex/06_A2_Dense_vs_Sparse_Matrix_Multiplication.pdf) | [`06_A2_Dense_vs_Sparse_Matrix_Multiplication/`](06_A2_Dense_vs_Sparse_Matrix_Multiplication/) |
| A3. Approximate membership filters | Blocked Bloom, XOR and cuckoo filters: bits/entry vs FPR, lookup throughput and tails vs negative share, load factor, cache/TLB, threads | [PDF](07_A3_Approximate_Membership_Filters/latex/07_A3_Approximate_Membership_Filters.pdf) | [`07_A3_Approximate_Membership_Filters/`](07_A3_Approximate_Membership_Filters/) |
| A4. Concurrent data structures | Hash table with coarse lock vs. lock striping vs. striped rwlocks; stress + TSan, false sharing (HITM), scaling, Amdahl | [PDF](08_A4_Concurrent_Data_Structures/latex/08_A4_Concurrent_Data_Structures.pdf) | [`08_A4_Concurrent_Data_Structures/`](08_A4_Concurrent_Data_Structures/) |

Track A was measured in December 2026 with SMT **on**, the `powersave` governor and turbo on
(no root on the host); each report's methodology section states this. The author orchestrated the
four projects and wrote every prompt given to the AI sub-agents; the prompts are in
[`04_prompts/track_a/`](04_prompts/track_a/) and are quoted verbatim in each report's appendix.
Build any of them with `make a1|a2|a3|a4`, all four with `make final-tracka`.

## Test machine

Intel Core i9-10900F (10 cores, SMT off, turbo off, `performance` governor), 2 × 32 GiB DDR4,
Micron 2210 512 GB QLC NVMe SSD, Arch Linux (kernel 7.2.9), GCC 16.2.1, FIO 3.42.
The full environment table is in each report.

## Where to find what

This README is an overview. The READMEs below hold the details:

| README | Contents |
|---|---|
| [`00_common/code/README.md`](00_common/code/README.md) | Code layout, building, shared tools, the requirements common to all projects |
| `<project>/code/README.md` | That project's experiments, run commands, knobs, required system settings and rubric |
| [`00_common/latex/README.md`](00_common/latex/README.md) | Report layout, draft vs. final builds, how figures are plotted from the CSVs |
| [`AI_USE_LOG.md`](AI_USE_LOG.md) | Log of AI tool use for all projects (class-wide and Track A), summarized in each report's AI-use note |
| [`04_prompts/RESULTS.md`](04_prompts/RESULTS.md) | The prompts given to the AI coding agent and what each produced |

## Layout

```
<project>/
  code/       benchmark sources, run and validation scripts, raw and processed data
  latex/      LaTeX report and its PDF; figures are plotted directly from the processed CSVs
common/
  code/       C helpers, summarize tool, environment and data-sync scripts shared by all projects
  latex/      preamble, macros, environment table and bibliography shared by all reports
AI_USE_LOG.md AI-use log for all projects (class-wide and Track A)
04_prompts/   prompts given to the AI coding agent, with RESULTS.md
Makefile      builds all code and reports
```

## Quick start

```bash
make                              # build every benchmark
make tools                        # build the summarize tool used by the run scripts
make -C <project>/code test       # run one project's validation tests
make final                        # rebuild all three reports in final mode
```

Timed runs need root-only settings (governor, turbo, SMT); each report's methodology section lists them.
The SSD benchmarks write only to disposable files under `ACS_SCRATCH` and refuse raw block
devices. Set `ACS_SCRATCH` to a directory on the drive under test; the default,
`SSD_Performance_Profiling/code/data/scratch/`, is wherever the repository lives.
