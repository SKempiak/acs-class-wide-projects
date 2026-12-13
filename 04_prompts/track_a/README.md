# Track A prompts — author (orchestrator) → sub-agent

The author of this repository (the student) orchestrated the four Track A projects from a
Claude Code session (Claude Opus 5.5), contracting the coding, measurement and report drafting
for each project out to its own sub-agent (also Claude Opus 5.5), the four running in parallel
on the test machine. This folder holds **every prompt the author gave a sub-agent, verbatim**;
each report quotes its own prompts in the appendix with `\lstinputlisting`.

| File | Sent to | Purpose |
|---|---|---|
| `00_shared_brief.md` | all four | Repository conventions, machine, CPU-sharing lock protocol, report requirements, honesty rules, definition of done |
| `A1_01_os_cpu_features.md` | A1 agent | Design: SMT/affinity + THP/TLB, interaction SMT × TLB |
| `A2_01_dense_vs_sparse_matmul.md` | A2 agent | Design: dense GEMM variants, CSR-SpMM, break-even, roofline |
| `A3_01_approximate_membership_filters.md` | A3 agent | Design: blocked Bloom, XOR, Cuckoo; FPR, tails, load factor |
| `A4_01_concurrent_hash_table.md` | A4 agent | Design: hash table, coarse vs striped locks, TSan, false sharing, Amdahl |
| `A1_02_review_free_running_rerun.md` | A1 agent | Review: re-run the main batch free-running |
| `A2_02_review_rerun_8t.md` | A2 agent | Review: resolve the 8-thread dense discrepancy |
| `RESULTS.md` | — | What each prompt produced and how it was reviewed |

## Dispatch message

The author started each sub-agent from the orchestrating Claude Code session with this message
(only `<n>` and the project file name differ):

```
You are the sub-agent for Track A project A<n>. Your complete instructions are in two files;
read both in full before doing anything else, and follow them:
  /data/excalidev/repos/ACS-trackA/04_prompts/track_a/00_shared_brief.md
  /data/excalidev/repos/ACS-trackA/04_prompts/track_a/<project prompt file>
Work autonomously until the definition of done in the brief is met, then reply with the final
report described there.
```
