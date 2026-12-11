/*
 * a1.h — helpers shared by the Project A1 programs (header-only).
 *
 *   a1_alloc()/a1_free()   2 MiB-aligned anonymous mapping with an explicit page policy
 *                          (4k = MADV_NOHUGEPAGE, 2m = MADV_HUGEPAGE, both BEFORE first touch;
 *                          "default" = no madvise; "late" = MADV_NOHUGEPAGE AFTER first touch,
 *                          the pitfall). THP is `always` on the test host, so "4k" must be forced.
 *   a1_vma_thp_kib()       AnonHugePages / Rss of the VMA that contains an address (/proc/self/smaps)
 *   a1_sattolo()           single-cycle random permutation (xorshift64*, Lemire range reduction)
 *   a1_build_chain()       link one node per 64 B line of a buffer in permutation order
 *   kernels                fma_dep, fma_indep, chase, gather, stream (chunked; see a1_run_chunk)
 *   a1_ctr_*               one perf_event_open group of <= 4 user-space events for the calling thread
 *   a1_measure()           run a primary kernel on one CPU, optionally with a co-runner on another,
 *                          with a start barrier, a common timed window and an overlap check
 */
#ifndef A1_H
#define A1_H

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "common.h"

#include <errno.h>
#include <immintrin.h>
#include <linux/perf_event.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

#define A1_LINE 64
#define A1_HUGE ((size_t)2 << 20)

static inline void a1_die(const char *msg) { fprintf(stderr, "a1: %s\n", msg); exit(2); }

/* ------------------------------------------------------------------ pages */
enum { A1_P4K = 0, A1_P2M = 1, A1_PDEFAULT = 2, A1_PLATE = 3 };
static const char *const a1_page_names[] = {"4k", "2m", "default", "late"};
static inline int a1_parse_pages(const char *s) {
    for (int i = 0; i < 4; i++) if (!strcmp(s, a1_page_names[i])) return i;
    fprintf(stderr, "a1: unknown page policy '%s' (4k|2m|default|late)\n", s);
    exit(2);
}

typedef struct {
    void  *map; size_t map_len;   /* what to munmap */
    char  *ptr; size_t len;       /* 2 MiB-aligned usable region (len rounded up to 2 MiB) */
    int    pages;
} a1_buf;

/* Allocate; the region is NOT touched except for policy "late" (which touches every page,
 * then calls madvise(MADV_NOHUGEPAGE): too late, THP already decided at fault time). */
static inline a1_buf a1_alloc(size_t bytes, int pages) {
    a1_buf b;
    memset(&b, 0, sizeof b);
    b.len = (bytes + A1_HUGE - 1) / A1_HUGE * A1_HUGE;
    b.map_len = b.len + A1_HUGE;
    b.pages = pages;
    b.map = mmap(NULL, b.map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (b.map == MAP_FAILED) a1_die("mmap failed");
    b.ptr = (char *)(((uintptr_t)b.map + A1_HUGE - 1) & ~(uintptr_t)(A1_HUGE - 1));
    int rc = 0;
    if (pages == A1_P4K) rc = madvise(b.ptr, b.len, MADV_NOHUGEPAGE);
    else if (pages == A1_P2M) rc = madvise(b.ptr, b.len, MADV_HUGEPAGE);
    else if (pages == A1_PLATE) {
        for (size_t o = 0; o < b.len; o += 4096) b.ptr[o] = 1;
        rc = madvise(b.ptr, b.len, MADV_NOHUGEPAGE);
    }
    if (rc) a1_die("madvise failed");
    return b;
}
static inline void a1_free(a1_buf *b) { if (b->map) munmap(b->map, b->map_len); b->map = NULL; }

/* AnonHugePages and Rss (KiB) of the VMA containing addr. -1 if not found. */
static inline void a1_vma_thp_kib(const void *addr, long *thp_kib, long *rss_kib) {
    *thp_kib = -1; *rss_kib = -1;
    FILE *f = fopen("/proc/self/smaps", "r");
    if (!f) return;
    char line[512];
    int in = 0;
    uintptr_t a = (uintptr_t)addr;
    while (fgets(line, sizeof line, f)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx ", &lo, &hi) == 2 && strchr(line, '-') < strchr(line, ' ')) {
            if (in) break;
            in = (a >= lo && a < hi);
            continue;
        }
        if (!in) continue;
        long v;
        if (sscanf(line, "AnonHugePages: %ld kB", &v) == 1) *thp_kib = v;
        else if (sscanf(line, "Rss: %ld kB", &v) == 1) *rss_kib = v;
    }
    fclose(f);
}

/* ------------------------------------------------------------------ randomness */
typedef struct { uint64_t s; } a1_rng;
static inline uint64_t a1_next(a1_rng *r) {
    uint64_t x = r->s;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    r->s = x;
    return x * 0x2545F4914F6CDD1Dull;
}
static inline a1_rng a1_seed(uint64_t seed) {
    a1_rng r = {seed * 0x9E3779B97F4A7C15ull + 0x2545F4914F6CDD1Dull};
    if (!r.s) r.s = 1;
    for (int i = 0; i < 8; i++) a1_next(&r);
    return r;
}
static inline uint64_t a1_below(a1_rng *r, uint64_t n) {   /* uniform in [0, n) */
    return (uint64_t)(((unsigned __int128)a1_next(r) * n) >> 64);
}

/* Sattolo's algorithm: the successor map order[k] -> order[k+1 mod n] is ONE cycle over all n. */
static inline void a1_sattolo(uint32_t *order, size_t n, uint64_t seed) {
    for (size_t k = 0; k < n; k++) order[k] = (uint32_t)k;
    a1_rng r = a1_seed(seed);
    for (size_t i = n - 1; i > 0; i--) {
        size_t j = (size_t)a1_below(&r, i);        /* j < i (Sattolo, not Fisher-Yates) */
        uint32_t t = order[i]; order[i] = order[j]; order[j] = t;
    }
}

/* Link one node per 64 B line: line order[k] points to line order[k+1] (cyclic). The rest of
 * each line holds a small payload for gather/stream. Returns the number of nodes. */
static inline size_t a1_build_chain(a1_buf *b, size_t bytes, const uint32_t *order) {
    size_t n = bytes / A1_LINE;
    char *base = b->ptr;
    for (size_t k = 0; k < n; k++) {
        char *cur = base + (size_t)order[k] * A1_LINE;
        char *nxt = base + (size_t)order[(k + 1) % n] * A1_LINE;
        *(char **)cur = nxt;
        ((uint64_t *)cur)[1] = order[k];   /* payload */
    }
    return n;
}

/* ------------------------------------------------------------------ kernels */
enum { K_NONE = 0, K_FMA_DEP, K_FMA_INDEP, K_CHASE, K_GATHER, K_STREAM, K_SPIN, K_N };
static const char *const a1_kernel_names[K_N] = {"none", "fma_dep", "fma_indep", "chase", "gather", "stream", "spin"};
/* "op" = one 256-bit FMA (fma_*), one dependent load (chase), one random load (gather),
 * one 64 B line read (stream), one dependent integer add (spin). */
static inline int a1_parse_kernel(const char *s) {
    for (int i = 0; i < K_N; i++) if (!strcmp(s, a1_kernel_names[i])) return i;
    fprintf(stderr, "a1: unknown kernel '%s'\n", s);
    exit(2);
}
static inline int a1_kernel_uses_mem(int k) { return k == K_CHASE || k == K_GATHER || k == K_STREAM; }

typedef struct {
    int kernel;
    char *base; size_t bytes; size_t nlines;   /* memory kernels */
    char *cur;                                 /* chase position */
    size_t spos;                               /* stream position (lines) */
    a1_rng rng[4];                             /* gather streams */
    __m256d acc[12];                           /* fma accumulators */
    uint64_t isum;                             /* integer checksum */
} a1_state;

#define A1_FMA_A 0.9999999
#define A1_FMA_B 1e-7

static inline void a1_state_init(a1_state *s, int kernel, char *base, size_t bytes, uint64_t seed) {
    memset(s, 0, sizeof *s);
    s->kernel = kernel; s->base = base; s->bytes = bytes; s->nlines = bytes / A1_LINE;
    s->cur = base;
    for (int i = 0; i < 4; i++) s->rng[i] = a1_seed(seed + 101u * (uint64_t)i);
    for (int i = 0; i < 12; i++) s->acc[i] = _mm256_set1_pd(1.0 + i * 0.01);
}

/* Run `ops` operations (a multiple of 64). Returns nothing; results stay in the state. */
static inline void a1_run_chunk(a1_state *s, uint64_t ops) {
    switch (s->kernel) {
    case K_FMA_DEP: {
        __m256d x = s->acc[0];
        const __m256d a = _mm256_set1_pd(A1_FMA_A), b = _mm256_set1_pd(A1_FMA_B);
        for (uint64_t i = 0; i < ops; i += 8) {
            x = _mm256_fmadd_pd(x, a, b); x = _mm256_fmadd_pd(x, a, b);
            x = _mm256_fmadd_pd(x, a, b); x = _mm256_fmadd_pd(x, a, b);
            x = _mm256_fmadd_pd(x, a, b); x = _mm256_fmadd_pd(x, a, b);
            x = _mm256_fmadd_pd(x, a, b); x = _mm256_fmadd_pd(x, a, b);
        }
        s->acc[0] = x;
        break;
    }
    case K_FMA_INDEP: {
        /* 12 independent chains: needs latency(4) x ports(2) = 8 in flight to saturate. */
        __m256d x0 = s->acc[0], x1 = s->acc[1], x2 = s->acc[2], x3 = s->acc[3], x4 = s->acc[4], x5 = s->acc[5];
        __m256d x6 = s->acc[6], x7 = s->acc[7], x8 = s->acc[8], x9 = s->acc[9], x10 = s->acc[10], x11 = s->acc[11];
        const __m256d a = _mm256_set1_pd(A1_FMA_A), b = _mm256_set1_pd(A1_FMA_B);
        for (uint64_t i = 0; i < ops; i += 12) {
            x0 = _mm256_fmadd_pd(x0, a, b); x1 = _mm256_fmadd_pd(x1, a, b); x2 = _mm256_fmadd_pd(x2, a, b);
            x3 = _mm256_fmadd_pd(x3, a, b); x4 = _mm256_fmadd_pd(x4, a, b); x5 = _mm256_fmadd_pd(x5, a, b);
            x6 = _mm256_fmadd_pd(x6, a, b); x7 = _mm256_fmadd_pd(x7, a, b); x8 = _mm256_fmadd_pd(x8, a, b);
            x9 = _mm256_fmadd_pd(x9, a, b); x10 = _mm256_fmadd_pd(x10, a, b); x11 = _mm256_fmadd_pd(x11, a, b);
        }
        s->acc[0] = x0; s->acc[1] = x1; s->acc[2] = x2; s->acc[3] = x3; s->acc[4] = x4; s->acc[5] = x5;
        s->acc[6] = x6; s->acc[7] = x7; s->acc[8] = x8; s->acc[9] = x9; s->acc[10] = x10; s->acc[11] = x11;
        break;
    }
    case K_CHASE: {
        char *p = s->cur;
        for (uint64_t i = 0; i < ops; i += 8) {
            p = *(char **)p; p = *(char **)p; p = *(char **)p; p = *(char **)p;
            p = *(char **)p; p = *(char **)p; p = *(char **)p; p = *(char **)p;
        }
        s->cur = p;
        break;
    }
    case K_GATHER: {
        /* Independent random loads; 4 interleaved generators so index generation is not a
         * single dependency chain. Indices are uniform over all lines (not prefetchable). */
        const size_t n = s->nlines;
        const char *base = s->base;
        uint64_t sum = s->isum;
        a1_rng r0 = s->rng[0], r1 = s->rng[1], r2 = s->rng[2], r3 = s->rng[3];
        for (uint64_t i = 0; i < ops; i += 4) {
            sum += ((const uint64_t *)(base + a1_below(&r0, n) * A1_LINE))[1];
            sum += ((const uint64_t *)(base + a1_below(&r1, n) * A1_LINE))[1];
            sum += ((const uint64_t *)(base + a1_below(&r2, n) * A1_LINE))[1];
            sum += ((const uint64_t *)(base + a1_below(&r3, n) * A1_LINE))[1];
        }
        s->rng[0] = r0; s->rng[1] = r1; s->rng[2] = r2; s->rng[3] = r3;
        s->isum = sum;
        break;
    }
    case K_STREAM: {
        /* Sequential read of whole lines, wrapping at the end of the buffer. */
        __m256i a0 = _mm256_setzero_si256(), a1 = _mm256_setzero_si256();
        size_t pos = s->spos;
        const size_t n = s->nlines;
        for (uint64_t i = 0; i < ops; i++) {
            const __m256i *l = (const __m256i *)(s->base + pos * A1_LINE);
            a0 = _mm256_add_epi64(a0, _mm256_load_si256(l));
            a1 = _mm256_add_epi64(a1, _mm256_load_si256(l + 1));
            if (++pos == n) pos = 0;
        }
        s->spos = pos;
        a0 = _mm256_add_epi64(a0, a1);
        uint64_t t[4];
        _mm256_storeu_si256((__m256i *)t, a0);
        s->isum += t[0] + t[1] + t[2] + t[3];
        break;
    }
    case K_SPIN: {
        uint64_t x = s->isum;
        for (uint64_t i = 0; i < ops; i++) __asm__ volatile("add $1, %0" : "+r"(x));
        s->isum = x;
        break;
    }
    default: break;
    }
}

/* Fold the kernel's state into one value and push it through a volatile sink. The sink is
 * thread-local: the shared acs_consume_f64() global is written by both threads at the same time,
 * which ThreadSanitizer (rightly) reports as a data race. */
static _Thread_local volatile double a1_sink;
static inline double a1_state_result(const a1_state *s) {
    double r = (double)s->isum + (double)(uintptr_t)s->cur;
    for (int i = 0; i < 12; i++) {
        double t[4];
        _mm256_storeu_pd(t, s->acc[i]);
        r += t[0] + t[1] + t[2] + t[3];
    }
    a1_sink = r;
    return r;
}

/* Ops per chunk: large enough that the clock read (~20 ns) is negligible, small enough
 * (<~0.5 ms) that windows end close to their deadline. */
static inline uint64_t a1_chunk_ops(int k) {
    switch (k) {
    case K_CHASE: case K_GATHER: return 2048;
    case K_STREAM: return 4096;
    default: return 24576;   /* multiple of 8 and 12 */
    }
}

/* ------------------------------------------------------------------ counters */
typedef struct { const char *name; uint32_t type; uint64_t config; } a1_ev;
#define A1_RAW(ev, umask, cmask) ((uint64_t)(ev) | ((uint64_t)(umask) << 8) | ((uint64_t)(cmask) << 24))
/* Event encodings from `perf list --details` on the test host (Comet Lake = Skylake core PMU). */
static const a1_ev a1_events[] = {
    {"cycles", PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES},
    {"instr", PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS},
    {"l1_miss", PERF_TYPE_RAW, A1_RAW(0xd1, 0x08, 0)},        /* mem_load_retired.l1_miss */
    {"l2_miss", PERF_TYPE_RAW, A1_RAW(0xd1, 0x10, 0)},        /* mem_load_retired.l2_miss */
    {"l3_miss", PERF_TYPE_RAW, A1_RAW(0xd1, 0x20, 0)},        /* mem_load_retired.l3_miss */
    {"loads", PERF_TYPE_RAW, A1_RAW(0xd0, 0x81, 0)},          /* mem_inst_retired.all_loads */
    {"walk_active", PERF_TYPE_RAW, A1_RAW(0x08, 0x10, 1)},    /* dtlb_load_misses.walk_active */
    {"walk_done", PERF_TYPE_RAW, A1_RAW(0x08, 0x0e, 0)},      /* dtlb_load_misses.walk_completed */
    {"stlb_hit", PERF_TYPE_RAW, A1_RAW(0x08, 0x20, 0)},       /* dtlb_load_misses.stlb_hit */
    {"walk_pending", PERF_TYPE_RAW, A1_RAW(0x08, 0x10, 0)},   /* dtlb_load_misses.walk_pending */
    {"port0", PERF_TYPE_RAW, A1_RAW(0xa1, 0x01, 0)},          /* uops_dispatched_port.port_0 (cycles) */
    {"port1", PERF_TYPE_RAW, A1_RAW(0xa1, 0x02, 0)},          /* uops_dispatched_port.port_1 (cycles) */
    {"port5", PERF_TYPE_RAW, A1_RAW(0xa1, 0x20, 0)},          /* uops_dispatched_port.port_5 (cycles) */
    {"rs_stall", PERF_TYPE_RAW, A1_RAW(0xa2, 0x01, 0)},       /* resource_stalls.any */
};
#define A1_NEV ((int)(sizeof a1_events / sizeof a1_events[0]))
#define A1_GRP 4
/* Event sets (always <= 4 events per group: the NMI watchdog holds a counter and SMT halves
 * the per-thread general-purpose counters). */
typedef struct { const char *name; const char *ev[A1_GRP]; } a1_evset;
static const a1_evset a1_evsets[] = {
    {"cache", {"cycles", "instr", "l1_miss", "l2_miss"}},
    {"tlb", {"cycles", "instr", "walk_active", "walk_done"}},
    {"stlb", {"cycles", "loads", "stlb_hit", "walk_done"}},
    {"mem", {"cycles", "loads", "l2_miss", "l3_miss"}},
    {"ports", {"cycles", "instr", "port0", "port1"}},
    {"ports2", {"cycles", "port5", "rs_stall", "instr"}},
};
#define A1_NEVSETS ((int)(sizeof a1_evsets / sizeof a1_evsets[0]))
static inline int a1_parse_evset(const char *s) {
    for (int i = 0; i < A1_NEVSETS; i++) if (!strcmp(s, a1_evsets[i].name)) return i;
    fprintf(stderr, "a1: unknown event set '%s'\n", s);
    exit(2);
}

/* fd[] is the 4-event group; ref is a separate single-event group counting ref-cycles:u
 * (CPU_CLK_UNHALTED.REF_TSC, a fixed counter running at the TSC rate while this thread runs
 * user code). ref/(wall x TSC rate) = fraction of wall time the thread actually ran;
 * cycles/ref x TSC rate = true core clock. Together they separate a lower clock from stolen time. */
typedef struct { int fd[A1_GRP]; int n; int ref; } a1_ctr;

static inline const a1_ev *a1_find_ev(const char *name) {
    for (int i = 0; i < A1_NEV; i++) if (!strcmp(a1_events[i].name, name)) return &a1_events[i];
    return NULL;
}

/* Open the event set as ONE group for the calling thread (user space only). On failure all
 * values read as NaN. */
static inline void a1_ctr_open(a1_ctr *c, int set) {
    c->n = 0;
    c->ref = -1;
    if (set >= 0) {
        struct perf_event_attr a;
        memset(&a, 0, sizeof a);
        a.size = sizeof a; a.type = PERF_TYPE_HARDWARE; a.config = PERF_COUNT_HW_REF_CPU_CYCLES;
        a.disabled = 1; a.exclude_kernel = 1; a.exclude_hv = 1;
        c->ref = (int)syscall(SYS_perf_event_open, &a, 0, -1, -1, 0);
    }
    for (int i = 0; i < A1_GRP; i++) c->fd[i] = -1;
    if (set < 0) return;
    for (int i = 0; i < A1_GRP; i++) {
        const a1_ev *e = a1_find_ev(a1_evsets[set].ev[i]);
        struct perf_event_attr a;
        memset(&a, 0, sizeof a);
        a.size = sizeof a; a.type = e->type; a.config = e->config;
        a.disabled = (i == 0); a.exclude_kernel = 1; a.exclude_hv = 1;
        a.read_format = PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
        int fd = (int)syscall(SYS_perf_event_open, &a, 0, -1, i ? c->fd[0] : -1, 0);
        if (fd < 0) {
            for (int j = 0; j < i; j++) close(c->fd[j]);
            for (int j = 0; j < A1_GRP; j++) c->fd[j] = -1;
            return;
        }
        c->fd[i] = fd;
    }
    c->n = A1_GRP;
}
static inline void a1_ctr_start(a1_ctr *c) {
    if (!c->n) return;
    ioctl(c->fd[0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
    if (c->ref >= 0) { ioctl(c->ref, PERF_EVENT_IOC_RESET, 0); ioctl(c->ref, PERF_EVENT_IOC_ENABLE, 0); }
    ioctl(c->fd[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
}
/* out[i] = count of event i (scaled if multiplexed); *cover = time_running/time_enabled. */
static inline void a1_ctr_stop(a1_ctr *c, double out[A1_GRP], double *cover, double *ref) {
    for (int i = 0; i < A1_GRP; i++) out[i] = NAN;
    *cover = NAN;
    *ref = NAN;
    if (!c->n) return;
    ioctl(c->fd[0], PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
    if (c->ref >= 0) {
        ioctl(c->ref, PERF_EVENT_IOC_DISABLE, 0);
        uint64_t rv = 0;
        if (read(c->ref, &rv, sizeof rv) == (ssize_t)sizeof rv) *ref = (double)rv;
    }
    uint64_t v[3 + A1_GRP];
    if (read(c->fd[0], v, sizeof v) != (ssize_t)sizeof v || v[2] == 0) return;
    double sc = (double)v[1] / (double)v[2];
    for (int i = 0; i < A1_GRP && i < (int)v[0]; i++) out[i] = (double)v[3 + i] * sc;
    *cover = (double)v[2] / (double)v[1];
}
static inline void a1_ctr_close(a1_ctr *c) {
    for (int i = 0; i < A1_GRP; i++) if (c->fd[i] >= 0) close(c->fd[i]);
    if (c->ref >= 0) close(c->ref);
    c->n = 0;
}

/* ------------------------------------------------------------------ firmware stolen time */
/* On the test host an ACPI event source (GPE 0x42, unmasked; masking needs root) fires in bursts
 * of ~100-140 events about once per second, and each burst steals wall time from EVERY core
 * (firmware/SMM handling: the time is not charged to any task). a1_gpe_sync() waits for the end
 * of a burst so that a ~0.3 s measurement fits in the quiet gap; the event count is read again
 * after the window and reported, so every row proves (gpe = 0) or flags (gpe > 0) its window. */
static const char *a1_gpe_path = "/sys/firmware/acpi/interrupts/gpe42";
static int a1_gpe_enabled = 1;     /* read the GPE counter at all (0 in the self-test) */
/* Synchronise windows to the end of a GPE burst. Default 0 (free-running) since the pitfall comparison
 * showed that the stolen time FOLLOWS a burst: synchronised windows lost more time (run fraction 0.82
 * vs 0.99). Events inside each window are still counted when a1_gpe_enabled. */
static int a1_gpe_do_sync = 0;
static inline long a1_gpe_count(void) {
    if (!a1_gpe_enabled) return -1;
    FILE *f = fopen(a1_gpe_path, "r");
    long v = -1;
    if (f) { if (fscanf(f, "%ld", &v) != 1) v = -1; fclose(f); }
    return v;
}
static inline void a1_sleep_ms(double ms) {
    struct timespec ts = {(time_t)(ms / 1e3), (long)((ms - 1e3 * (long)(ms / 1e3)) * 1e6)};
    nanosleep(&ts, NULL);
}
/* ------------------------------------------------------------------ measurement */
typedef struct {
    /* in */
    int kernel; char *base; size_t bytes; uint64_t seed;
    int cpu;            /* -1 = not pinned (inherits the process mask) */
    int evset;          /* -1 = no counters */
    /* out */
    int cpu_start, cpu_end;            /* sched_getcpu() at window start/end */
    double t0, t1;                     /* measured window */
    double act0, act1;                 /* first chunk start / last chunk end (whole activity) */
    uint64_t ops;                      /* ops in the measured window */
    double ctr[A1_GRP], cover, ref;    /* ref = ref-cycles:u (TSC-rate ticks while running user code) */
    long nvcsw, nivcsw;                /* context switches during the window (this thread) */
    double result;
    int pin_ok;
} a1_thread;

typedef struct {
    a1_thread *th; int nth;
    double t_start, t_warm_end, t_end;
    long gpe_end;                      /* GPE count read by the primary right after its window */
    atomic_int ready, done;
} a1_shared;

typedef struct { a1_shared *sh; int idx; } a1_arg;

static inline void *a1_worker(void *vp) {
    a1_arg *arg = vp;
    a1_shared *sh = arg->sh;
    a1_thread *t = &sh->th[arg->idx];
    t->pin_ok = 1;
    if (t->cpu >= 0 && acs_pin_cpu(t->cpu) != 0) t->pin_ok = 0;
    a1_state st;
    a1_state_init(&st, t->kernel, t->base, t->bytes, t->seed);
    a1_ctr c;
    a1_ctr_open(&c, t->evset);
    const uint64_t chunk = a1_chunk_ops(t->kernel);
    atomic_fetch_add(&sh->ready, 1);
    while (atomic_load(&sh->ready) < sh->nth) { }             /* start barrier */
    while (acs_now_sec() < sh->t_start) { }
    t->act0 = acs_now_sec();
    while (acs_now_sec() < sh->t_warm_end) a1_run_chunk(&st, chunk);   /* warm-up, co-running */
    struct rusage ru0, ru1;
    getrusage(RUSAGE_THREAD, &ru0);
    t->cpu_start = sched_getcpu();
    a1_ctr_start(&c);
    double t0 = acs_now_sec(), now = t0;
    uint64_t ops = 0;
    while (now < sh->t_end) { a1_run_chunk(&st, chunk); ops += chunk; now = acs_now_sec(); }
    a1_ctr_stop(&c, t->ctr, &t->cover, &t->ref);
    t->t0 = t0; t->t1 = now; t->ops = ops;
    t->cpu_end = sched_getcpu();
    getrusage(RUSAGE_THREAD, &ru1);
    if (arg->idx == 0) sh->gpe_end = a1_gpe_count();
    t->nvcsw = ru1.ru_nvcsw - ru0.ru_nvcsw; t->nivcsw = ru1.ru_nivcsw - ru0.ru_nivcsw;
    atomic_fetch_add(&sh->done, 1);
    /* Keep loading the core until EVERY thread has closed its window, so a co-runner can never
     * finish before the thread it is supposed to disturb. */
    while (atomic_load(&sh->done) < sh->nth) a1_run_chunk(&st, chunk);
    t->act1 = acs_now_sec();
    t->result = a1_state_result(&st);
    a1_ctr_close(&c);
    return NULL;
}

/* Wait (at most ~2.5 s) for a burst to start, then until no event for 30 ms. */
static inline void a1_gpe_sync(void) {
    if (!a1_gpe_do_sync) return;
    long c = a1_gpe_count();
    if (c < 0) return;
    double t0 = acs_now_sec();
    while (a1_gpe_count() == c && acs_now_sec() - t0 < 2.5) a1_sleep_ms(2);
    double quiet = acs_now_sec();
    c = a1_gpe_count();
    while (acs_now_sec() - quiet < 0.03 && acs_now_sec() - t0 < 3.0) {
        a1_sleep_ms(2);
        long n = a1_gpe_count();
        if (n != c) { c = n; quiet = acs_now_sec(); }
    }
}

/* Run nth threads (th[0] = primary) with a common warm-up and measured window. Returns the number
 * of GPE events between the start barrier and the end of the window (-1 if not readable). */
static inline long a1_measure(a1_thread *th, int nth, double warm_s, double meas_s) {
    a1_shared sh;
    memset(&sh, 0, sizeof sh);
    sh.th = th; sh.nth = nth;
    atomic_init(&sh.ready, 0); atomic_init(&sh.done, 0);
    a1_gpe_sync();
    long g0 = a1_gpe_count();
    double now = acs_now_sec();
    sh.t_start = now + 0.02; sh.t_warm_end = sh.t_start + warm_s; sh.t_end = sh.t_warm_end + meas_s;
    pthread_t tid[8];
    a1_arg args[8];
    for (int i = 0; i < nth; i++) {
        args[i].sh = &sh; args[i].idx = i;
        if (pthread_create(&tid[i], NULL, a1_worker, &args[i])) a1_die("pthread_create");
    }
    /* The calling thread only sleeps in pthread_join during the window. (An earlier version polled
     * here every 1 ms; the caller is pinned to the primary's CPU, so it preempted the primary
     * ~190 times per window.) The primary reads the GPE counter itself after its window. */
    for (int i = 0; i < nth; i++) pthread_join(tid[i], NULL);
    long g1 = sh.gpe_end;
    return (g0 < 0 || g1 < 0) ? -1 : g1 - g0;
}

/* Fraction of th[p]'s measured window during which th[q] was active. */
static inline double a1_overlap(const a1_thread *p, const a1_thread *q) {
    double lo = p->t0 > q->act0 ? p->t0 : q->act0;
    double hi = p->t1 < q->act1 ? p->t1 : q->act1;
    double w = p->t1 - p->t0;
    return w > 0 ? (hi > lo ? (hi - lo) / w : 0.0) : 0.0;
}

/* Logical CPU that is the SMT sibling of `cpu` (-1 if none). */
static inline int a1_sibling_of(int cpu) {
    char path[128];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int a = -1, b = -1;
    char sep = 0;
    if (fscanf(f, "%d%c%d", &a, &sep, &b) < 3) b = -1;
    fclose(f);
    return a == cpu ? b : a;
}
static inline int a1_core_of(int cpu) {
    char path[128];
    snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/core_id", cpu);
    FILE *f = fopen(path, "r");
    int v = -1;
    if (f) { if (fscanf(f, "%d", &v) != 1) v = -1; fclose(f); }
    return v;
}

static inline uint64_t a1_tsc(void) { unsigned aux; return __rdtscp(&aux); }
static inline double a1_tsc_ghz(void) {
    double t0 = acs_now_sec(); uint64_t c0 = a1_tsc();
    while (acs_now_sec() - t0 < 0.05) { }
    uint64_t c1 = a1_tsc(); double t1 = acs_now_sec();
    return (double)(c1 - c0) / ((t1 - t0) * 1e9);
}

/* Parse "1g", "512m", "64k" or plain bytes. */
static inline size_t a1_parse_size(const char *s) {
    char *e;
    double v = strtod(s, &e);
    switch (*e) {
    case 'k': case 'K': v *= 1024; break;
    case 'm': case 'M': v *= 1024 * 1024; break;
    case 'g': case 'G': v *= 1024.0 * 1024 * 1024; break;
    default: break;
    }
    return (size_t)v;
}

#endif /* A1_H */
