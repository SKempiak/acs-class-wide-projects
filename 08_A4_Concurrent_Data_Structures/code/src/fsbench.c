/*
 * fsbench — false sharing between per-thread counters.
 *
 * T threads each increment their *own* 64-bit counter `iters` times. Only the placement of the
 * counters changes:
 *   packed   counters 8 B apart  (up to 8 threads share one 64 B line)
 *   pad64    counters 64 B apart (one line each; adjacent lines form 128 B pairs)
 *   pad128   counters 128 B apart (one 128 B adjacent-line pair each)
 * and the increment:
 *   plain    volatile load + store  (x = x + 1; no lock prefix)
 *   atomic   atomic_fetch_add relaxed (lock xadd)
 * Logically the threads share nothing, so any slowdown of packed vs padded is coherence traffic
 * caused by the hardware sharing granularity (the cache line), which the perf counters
 * (HITM loads, RFOs) show directly. On an SMT sibling pair there is no coherence transfer (shared L1),
 * so the group counts machine_clears.memory_ordering instead of L3 misses: pipeline flushes when the
 * sibling's store hits a line this thread has loaded speculatively. Fixed work per thread; one CSV row.
 */
#define _GNU_SOURCE
#include "benchutil.h"
#include "common.h"

#include <getopt.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAXT 64

typedef struct {
    _Alignas(64) int id, cpu;
    uint64_t *ctr;
    uint64_t iters;
    int atomic;
    double t0, t1;
    pc_group pc;
    int pin_ok;
} fw;

static spin_barrier bar;
static int use_perf = 1;

static void *fmain(void *arg) {
    fw *w = arg;
    int sense = 0;
    w->pin_ok = acs_pin_cpu(w->cpu) == 0;
    if (use_perf) pc_open_clears(&w->pc);
    /* warm-up: own the line once */
    for (int i = 0; i < 1000; i++) __atomic_fetch_add(w->ctr, 0, __ATOMIC_RELAXED);
    spin_barrier_wait(&bar, &sense);
    w->t0 = acs_now_sec();
    pc_start(&w->pc);
    if (w->atomic) {
        for (uint64_t i = 0; i < w->iters; i++) __atomic_fetch_add(w->ctr, 1, __ATOMIC_RELAXED);
    } else {
        volatile uint64_t *c = w->ctr;
        for (uint64_t i = 0; i < w->iters; i++) *c = *c + 1;
    }
    pc_stop(&w->pc);
    w->t1 = acs_now_sec();
    spin_barrier_wait(&bar, &sense);
    if (use_perf) pc_close(&w->pc);
    return NULL;
}

int main(int argc, char **argv) {
    const char *layout = "packed", *op = "plain", *cpulist = NULL;
    int threads = 2, rep = 0, header = 0, main_cpu = 9;
    uint64_t iters = 20000000;
    static struct option lo[] = {{"layout", 1, 0, 'l'}, {"op", 1, 0, 'o'}, {"threads", 1, 0, 't'},
                                 {"cpus", 1, 0, 'c'}, {"iters", 1, 0, 'i'}, {"rep", 1, 0, 'r'},
                                 {"main-cpu", 1, 0, 'M'}, {"no-perf", 0, 0, 'P'}, {"header", 0, 0, 'h'},
                                 {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (c) {
        case 'l': layout = optarg; break;
        case 'o': op = optarg; break;
        case 't': threads = atoi(optarg); break;
        case 'c': cpulist = optarg; break;
        case 'i': iters = (uint64_t)strtod(optarg, 0); break;
        case 'r': rep = atoi(optarg); break;
        case 'M': main_cpu = atoi(optarg); break;
        case 'P': use_perf = 0; break;
        case 'h': header = 1; break;
        default:
            fprintf(stderr, "usage: fsbench --layout packed|pad64|pad128 --op plain|atomic --threads T "
                            "[--cpus LIST] [--iters N] [--rep R] [--header]\n");
            return 2;
        }
    }
    const char *H = "layout,op,threads,cpus,stride,iters,rep,elapsed_s,ns_per_inc,minc_per_s,cycles,instructions,"
                    "ref_cycles,hitm,mo_clears,rfo,ghz,cyc_per_inc,hitm_per_kinc,rfo_per_kinc,clears_per_kinc,counts_ok,pin_ok";
    if (header) { puts(H); if (argc == 2) return 0; }
    size_t stride = !strcmp(layout, "packed") ? 8 : !strcmp(layout, "pad64") ? 64 : !strcmp(layout, "pad128") ? 128 : 0;
    int atomic = !strcmp(op, "atomic");
    if (!stride || (!atomic && strcmp(op, "plain")) || threads < 1 || threads > MAXT) return 2;
    int cpus[MAXT];
    if (cpulist) { if (parse_cpulist(cpulist, cpus, MAXT) != threads) return 2; }
    else for (int i = 0; i < threads; i++) cpus[i] = 1 + i;
    if (main_cpu >= 0) acs_pin_cpu(main_cpu);
    double tsc_hz = tsc_hz_calibrate();

    /* counters in one 128-byte-aligned block, so "packed" really is inside one line */
    char *block = aligned_alloc(128, 128 * (size_t)threads + 128);
    memset(block, 0, 128 * (size_t)threads + 128);
    fw *W = aligned_alloc(64, sizeof(fw) * threads);
    memset(W, 0, sizeof(fw) * threads);
    spin_barrier_init(&bar, threads);
    pthread_t th[MAXT];
    for (int i = 0; i < threads; i++) {
        W[i].id = i; W[i].cpu = cpus[i]; W[i].ctr = (uint64_t *)(block + i * stride);
        W[i].iters = iters; W[i].atomic = atomic;
        pthread_create(&th[i], NULL, fmain, &W[i]);
    }
    for (int i = 0; i < threads; i++) pthread_join(th[i], NULL);

    double s0 = 1e300, e1 = 0;
    uint64_t pcs[PC_N] = {0};
    int pc_ok = use_perf, pin_ok = 1, counts_ok = 1;
    for (int i = 0; i < threads; i++) {
        if (W[i].t0 < s0) s0 = W[i].t0;
        if (W[i].t1 > e1) e1 = W[i].t1;
        pin_ok &= W[i].pin_ok;
        if (*W[i].ctr != iters) counts_ok = 0;
        if (!W[i].pc.ok) pc_ok = 0; else for (int j = 0; j < PC_N; j++) pcs[j] += W[i].pc.val[j];
    }
    double el = e1 - s0, tot = (double)iters * threads;
    char cl[256]; int off = 0;
    for (int i = 0; i < threads; i++) off += snprintf(cl + off, sizeof cl - off, "%s%d", i ? " " : "", cpus[i]);
    /* ns_per_inc: wall time per increment as seen by one thread (elapsed / iters) */
    printf("%s,%s,%d,%s,%zu,%llu,%d,%.6f,%.4f,%.3f,", layout, op, threads, cl, stride, (unsigned long long)iters,
           rep, el, el / (double)iters * 1e9, tot / el / 1e6);
    if (pc_ok)
        printf("%llu,%llu,%llu,%llu,%llu,%llu,%.4f,%.3f,%.4f,%.4f,%.4f,", (unsigned long long)pcs[0],
               (unsigned long long)pcs[1], (unsigned long long)pcs[2], (unsigned long long)pcs[3],
               (unsigned long long)pcs[4], (unsigned long long)pcs[5],
               pcs[2] ? tsc_hz / 1e9 * (double)pcs[0] / (double)pcs[2] : 0.0, pcs[0] / tot,
               pcs[3] / tot * 1000, pcs[5] / tot * 1000, pcs[4] / tot * 1000);
    else
        printf("NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,");
    printf("%d,%d\n", counts_ok, pin_ok);
    return counts_ok ? 0 : 1;
}
