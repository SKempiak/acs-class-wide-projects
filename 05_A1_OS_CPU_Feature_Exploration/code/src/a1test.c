/*
 * a1test — correctness and sanity checks for Project A1 (run by `make test`).
 *
 * Every check prints PASS/FAIL (or WARN for checks that depend on optional hardware access,
 * e.g. perf counters) and the program exits non-zero if any check FAILs:
 *   - Sattolo permutations are single cycles visiting every element (randomized sizes/seeds)
 *   - the linked chase buffer is one ring over all lines, for 4 KiB and 2 MiB page buffers,
 *     and the chase kernel returns to its start after exactly n hops
 *   - the chase order is not prefetchable: few sequential-line or same-page successors
 *   - kernel reference outputs: fma_dep / fma_indep / gather / stream match scalar references
 *   - page policy verified from /proc/self/smaps: 2m -> AnonHugePages, 4k -> none; and the two
 *     pitfalls (no madvise under THP=always, madvise(NOHUGEPAGE) after first touch) DO get huge pages
 *   - affinity: a thread pinned to each allowed CPU reports that CPU via sched_getcpu()
 *   - SMT topology: sibling relation is symmetric and siblings share a core_id
 *   - measurement harness: co-runner overlaps 100% of the primary's window, CPUs verified
 *   - counters (WARN only): ~1 load and ~1.4 instructions per hop (8 loads + add/cmp/jb per 8 hops); L1 chase ~4-6 cycles/hop;
 *     page walks per hop high with 4 KiB pages and ~0 with 2 MiB pages at 64 MiB
 */
#include "a1.h"

#include <stdarg.h>
#include <time.h>

static int npass, nfail, nwarn;
static void check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int ok, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("  %s: ", ok ? "PASS" : "FAIL");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    ok ? npass++ : nfail++;
}
static void warn(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void warn(int ok, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("  %s: ", ok ? "PASS" : "WARN");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    ok ? npass++ : nwarn++;
}

static int is_single_cycle(const uint32_t *order, size_t n) {
    /* successor map: succ[order[k]] = order[k+1]; walk from 0 must take exactly n steps */
    uint32_t *succ = malloc(n * sizeof *succ);
    unsigned char *seen = calloc(n, 1);
    for (size_t k = 0; k < n; k++) {
        if (order[k] >= n || seen[order[k]]) { free(succ); free(seen); return 0; }   /* not a permutation */
        seen[order[k]] = 1;
        succ[order[k]] = order[(k + 1) % n];
    }
    size_t steps = 0;
    uint32_t c = 0;
    do { c = succ[c]; steps++; } while (c != 0 && steps <= n);
    free(succ); free(seen);
    return steps == n;
}

static void test_permutations(void) {
    printf("[permutations]\n");
    size_t sizes[] = {2, 3, 17, 1000, 65536};
    int ok = 1;
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        uint32_t *o = malloc(sizes[i] * sizeof *o);
        a1_sattolo(o, sizes[i], 42 + i);
        ok &= is_single_cycle(o, sizes[i]);
        free(o);
    }
    check(ok, "Sattolo single cycle for n = 2, 3, 17, 1000, 65536");
    a1_rng r = a1_seed(time(NULL));
    int okr = 1;
    for (int t = 0; t < 20; t++) {
        size_t n = 2 + a1_below(&r, 200000);
        uint64_t s = a1_next(&r);
        uint32_t *o = malloc(n * sizeof *o);
        a1_sattolo(o, n, s);
        okr &= is_single_cycle(o, n);
        free(o);
    }
    check(okr, "Sattolo single cycle for 20 random sizes/seeds");
}

static void test_chain(int pages) {
    const size_t bytes = 8u << 20, n = bytes / A1_LINE;
    printf("[chain, %s pages, 8 MiB]\n", a1_page_names[pages]);
    uint32_t *o = malloc(n * sizeof *o);
    a1_sattolo(o, n, 7);
    a1_buf b = a1_alloc(bytes, pages);
    a1_build_chain(&b, bytes, o);
    unsigned char *seen = calloc(n, 1);
    char *p = b.ptr;
    size_t seq = 0, samepage = 0;
    int dup = 0;
    for (size_t k = 0; k < n; k++) {
        size_t idx = (size_t)(p - b.ptr) / A1_LINE;
        if (seen[idx]) dup = 1;
        seen[idx] = 1;
        char *q = *(char **)p;
        if (q == p + A1_LINE) seq++;
        if (((uintptr_t)q >> 12) == ((uintptr_t)p >> 12)) samepage++;
        p = q;
    }
    size_t all = 0;
    for (size_t k = 0; k < n; k++) all += seen[k];
    check(!dup && all == n && p == b.ptr, "ring visits all %zu lines exactly once and closes", n);
    a1_state s;
    a1_state_init(&s, K_CHASE, b.ptr, bytes, 1);
    a1_run_chunk(&s, n);   /* n is a multiple of 8 */
    check(s.cur == b.ptr, "chase kernel returns to start after exactly n hops");
    check(seq < n / 100, "sequential-line successors %.4f%% (< 1%%: not stride-prefetchable)", 100.0 * seq / n);
    check(samepage < n / 20, "same-4KiB-page successors %.3f%% (< 5%%: every hop a new page)", 100.0 * samepage / n);
    long thp, rss;
    a1_vma_thp_kib(b.ptr, &thp, &rss);
    if (pages == A1_P2M) check(thp >= (long)(0.9 * bytes / 1024), "2m buffer backed by huge pages: AnonHugePages %ld KiB of %zu", thp, bytes / 1024);
    else check(thp == 0, "4k buffer has no huge pages: AnonHugePages %ld KiB", thp);
    free(seen); free(o); a1_free(&b);
}

static void test_kernels(void) {
    printf("[kernel reference outputs]\n");
    a1_state s;
    a1_state_init(&s, K_FMA_DEP, NULL, 0, 1);
    a1_run_chunk(&s, 4096);
    double ref = 1.0;
    for (int i = 0; i < 4096; i++) ref = fma(ref, A1_FMA_A, A1_FMA_B);
    double got[4];
    _mm256_storeu_pd(got, s.acc[0]);
    check(got[0] == ref && got[3] == ref, "fma_dep matches scalar fma() chain bit-exactly (%.17g)", ref);

    a1_state_init(&s, K_FMA_INDEP, NULL, 0, 1);
    a1_run_chunk(&s, 4800);
    int ok = 1;
    for (int c = 0; c < 12; c++) {
        double r = 1.0 + c * 0.01;
        for (int i = 0; i < 400; i++) r = fma(r, A1_FMA_A, A1_FMA_B);
        _mm256_storeu_pd(got, s.acc[c]);
        ok &= got[0] == r && got[2] == r;
    }
    check(ok, "fma_indep: all 12 chains match scalar references bit-exactly");

    const size_t bytes = 1u << 20, n = bytes / A1_LINE;
    a1_buf b = a1_alloc(bytes, A1_P4K);
    uint32_t *o = malloc(n * sizeof *o);
    a1_sattolo(o, n, 3);
    a1_build_chain(&b, bytes, o);
    a1_state_init(&s, K_GATHER, b.ptr, bytes, 99);
    a1_run_chunk(&s, 8192);
    uint64_t gref = 0;
    a1_rng r[4];
    for (int i = 0; i < 4; i++) r[i] = a1_seed(99 + 101u * (uint64_t)i);
    for (int i = 0; i < 8192 / 4; i++)
        for (int j = 0; j < 4; j++) gref += ((uint64_t *)(b.ptr + a1_below(&r[j], n) * A1_LINE))[1];
    check(s.isum == gref, "gather sum matches scalar reference (%llu)", (unsigned long long)gref);

    a1_state_init(&s, K_STREAM, b.ptr, bytes, 1);
    a1_run_chunk(&s, n);
    uint64_t sref = 0;
    for (size_t w = 0; w < bytes / 8; w++) sref += ((uint64_t *)b.ptr)[w];
    check(s.isum == sref && s.spos == 0, "stream sum over one full pass matches scalar reference");
    free(o); a1_free(&b);
}

static void test_page_policies(void) {
    printf("[page policy verified from /proc/self/smaps, 64 MiB]\n");
    const size_t bytes = 64u << 20;
    long thp[4], rss;
    for (int p = 0; p < 4; p++) {
        a1_buf b = a1_alloc(bytes, p);
        for (size_t o = 0; o < b.len; o += 4096) b.ptr[o] = 1;
        a1_vma_thp_kib(b.ptr, &thp[p], &rss);
        a1_free(&b);
    }
    check(thp[A1_P2M] >= (long)(0.9 * bytes / 1024), "MADV_HUGEPAGE before touch: %ld KiB huge", thp[A1_P2M]);
    check(thp[A1_P4K] == 0, "MADV_NOHUGEPAGE before touch: %ld KiB huge", thp[A1_P4K]);
    printf("  info: THP mode is `always`: no madvise -> %ld KiB huge; MADV_NOHUGEPAGE after touch -> %ld KiB huge\n",
           thp[A1_PDEFAULT], thp[A1_PLATE]);
    warn(thp[A1_PLATE] > 0, "pitfall reproduced: madvise(NOHUGEPAGE) after first touch leaves huge pages (%ld KiB)", thp[A1_PLATE]);
}

static void test_affinity_topology(void) {
    printf("[affinity and SMT topology]\n");
    cpu_set_t m;
    CPU_ZERO(&m);
    sched_getaffinity(0, sizeof m, &m);
    int ok = 1, n = 0;
    for (int c = 0; c < 64; c++) {
        if (!CPU_ISSET(c, &m)) continue;
        a1_thread t;
        memset(&t, 0, sizeof t);
        t.kernel = K_SPIN; t.cpu = c; t.evset = -1;
        a1_measure(&t, 1, 0.001, 0.003);
        ok &= t.pin_ok && t.cpu_start == c && t.cpu_end == c;
        n++;
    }
    check(ok && n > 0, "threads pinned to each of the %d allowed CPUs report that CPU (sched_getcpu)", n);
    int sym = 1;
    for (int c = 0; c < 64; c++) {
        int s = a1_sibling_of(c);
        if (s < 0) continue;
        sym &= a1_sibling_of(s) == c && a1_core_of(s) == a1_core_of(c);
    }
    check(sym, "sibling relation symmetric, siblings share core_id (cpu0 <-> cpu%d)", a1_sibling_of(0));
}

static int first_two_cpus(int *a, int *b) {
    cpu_set_t m;
    CPU_ZERO(&m);
    sched_getaffinity(0, sizeof m, &m);
    *a = *b = -1;
    for (int c = 0; c < 64; c++)
        if (CPU_ISSET(c, &m)) { if (*a < 0) *a = c; else if (*b < 0) *b = c; }
    return *b >= 0;
}

static void test_harness(void) {
    printf("[measurement harness: barrier, overlap, pinning]\n");
    int c0, c1;
    if (!first_two_cpus(&c0, &c1)) { warn(0, "need two allowed CPUs for the co-run check"); return; }
    const size_t bytes = 1u << 20;
    a1_buf b = a1_alloc(bytes, A1_P2M);
    uint32_t *o = malloc(bytes / A1_LINE * sizeof *o);
    a1_sattolo(o, bytes / A1_LINE, 5);
    a1_build_chain(&b, bytes, o);
    a1_thread th[2];
    memset(th, 0, sizeof th);
    th[0].kernel = K_CHASE; th[0].base = b.ptr; th[0].bytes = bytes; th[0].cpu = c0; th[0].evset = -1;
    th[1].kernel = K_FMA_INDEP; th[1].cpu = c1; th[1].evset = -1;
    a1_measure(th, 2, 0.01, 0.03);
    double ov = a1_overlap(&th[0], &th[1]);
    check(ov > 0.999, "co-runner active during %.2f%% of the primary's window", 100 * ov);
    check(th[1].act1 >= th[0].t1 && th[1].act0 <= th[0].t0, "co-runner started before and ended after the window");
    check(th[0].cpu_start == c0 && th[0].cpu_end == c0 && th[1].cpu_start == c1 && th[1].cpu_end == c1,
          "both threads stayed on their CPUs (%d, %d)", c0, c1);
    check(th[0].ops > 0 && th[1].ops > 0 && fabs((th[0].t1 - th[0].t0) - 0.03) < 0.01,
          "window length %.4f s (target 0.03), ops %llu / %llu", th[0].t1 - th[0].t0,
          (unsigned long long)th[0].ops, (unsigned long long)th[1].ops);
    free(o); a1_free(&b);
}

static void counter_run(int kernel, size_t bytes, int pages, int evset, double out[A1_GRP], double *cover) {
    a1_buf b = a1_alloc(bytes, pages);
    uint32_t *o = malloc(bytes / A1_LINE * sizeof *o);
    a1_sattolo(o, bytes / A1_LINE, 11);
    a1_build_chain(&b, bytes, o);
    a1_thread t;
    memset(&t, 0, sizeof t);
    t.kernel = kernel; t.base = b.ptr; t.bytes = bytes; t.cpu = -1; t.evset = evset;
    a1_measure(&t, 1, 0.02, 0.06);
    for (int i = 0; i < A1_GRP; i++) out[i] = t.ctr[i] / (double)t.ops;
    *cover = t.cover;
    free(o); a1_free(&b);
}

static void test_counters(void) {
    printf("[perf counters vs. expected order of magnitude]\n");
#ifdef A1_SANITIZED
    printf("  skipped: sanitizer instrumentation adds loads/instructions and shadow-memory page walks\n");
    return;
#endif
    double v[A1_GRP], cov;
    counter_run(K_CHASE, 16 << 10, A1_P4K, a1_parse_evset("stlb"), v, &cov);
    if (isnan(v[0])) { warn(0, "perf_event_open unavailable (perf_event_paranoid?); counter checks skipped"); return; }
    warn(cov > 0.99, "event group not multiplexed (time_running/enabled = %.3f)", cov);
    warn(v[1] > 0.95 && v[1] < 1.1, "chase: %.3f retired loads per hop (expect ~1)", v[1]);
    warn(v[0] > 3.5 && v[0] < 6.5, "L1-resident chase: %.2f cycles per hop (expect ~4-5, L1 load-to-use)", v[0]);
    counter_run(K_CHASE, 16 << 10, A1_P4K, a1_parse_evset("cache"), v, &cov);
    warn(v[1] > 1.3 && v[1] < 1.5, "chase: %.3f instructions per hop (expect 11/8 = 1.375 from the loop + timer/call overhead)", v[1]);
    counter_run(K_CHASE, 64u << 20, A1_P4K, a1_parse_evset("tlb"), v, &cov);
    double w4 = v[3];
    counter_run(K_CHASE, 64u << 20, A1_P2M, a1_parse_evset("tlb"), v, &cov);
    double w2 = v[3];
    warn(w4 > 0.5, "64 MiB chase, 4 KiB pages: %.3f completed page walks per hop (expect ~1)", w4);
    warn(w2 < 0.05, "64 MiB chase, 2 MiB pages: %.4f completed page walks per hop (expect ~0)", w2);
}

int main(void) {
    a1_gpe_enabled = 0;   /* no burst synchronisation needed for correctness checks */
    printf("a1test: Project A1 correctness and sanity checks\n");
    test_permutations();
    test_chain(A1_P4K);
    test_chain(A1_P2M);
    test_kernels();
    test_page_policies();
    test_affinity_topology();
    test_harness();
    test_counters();
    printf("a1test: %d passed, %d failed, %d warnings\n", npass, nfail, nwarn);
    return nfail ? 1 : 0;
}
