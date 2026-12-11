/*
 * probe.c — measured roofs for the roofline: peak FMA throughput and STREAM-like bandwidth.
 *
 *   mmprobe --kind fma|stream --threads t [--reps r] [--n floats_per_array] [--iters i] [--header]
 *
 * fma    : every thread runs 12 independent ymm FMA chains (latency 4 x 2 ports = 8 needed to
 *          saturate), 2*8*12 FLOP per iteration; reports GFLOP/s summed over threads.
 * stream : three float arrays of n elements, first-touched in parallel with the same static
 *          schedule the kernels use; kernels read (sum), copy (c=a), triad (a=b+s*c), reported
 *          in GB/s (1e9 B/s) with the STREAM byte convention (read 4n, copy 8n, triad 12n;
 *          write-allocate traffic not counted). Each timed sample runs `passes` (20) sweeps back
 *          to back so it lasts >= ~0.1 s (a single 128 MiB sweep is only ~5 ms: too short).
 * --suffix s appends s to the kernel name (run.sh uses "_l3" for the cache-resident 4 MiB arrays).
 * Threads are placed by OMP_PLACES / OMP_PROC_BIND (scripts/run.sh). One CSV row per rep.
 */
#define _GNU_SOURCE
#include "common.h"
#include "pmu.h"

#include <getopt.h>
#include <immintrin.h>
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static double fma_chain(long iters) {
    __m256 x = _mm256_set1_ps(0.9999999f), y = _mm256_set1_ps(1e-7f);
    __m256 a0 = _mm256_set1_ps(1.0f), a1 = a0, a2 = a0, a3 = a0, a4 = a0, a5 = a0;
    __m256 a6 = a0, a7 = a0, a8 = a0, a9 = a0, a10 = a0, a11 = a0;
    for (long i = 0; i < iters; i++) {
        a0 = _mm256_fmadd_ps(a0, x, y); a1 = _mm256_fmadd_ps(a1, x, y);
        a2 = _mm256_fmadd_ps(a2, x, y); a3 = _mm256_fmadd_ps(a3, x, y);
        a4 = _mm256_fmadd_ps(a4, x, y); a5 = _mm256_fmadd_ps(a5, x, y);
        a6 = _mm256_fmadd_ps(a6, x, y); a7 = _mm256_fmadd_ps(a7, x, y);
        a8 = _mm256_fmadd_ps(a8, x, y); a9 = _mm256_fmadd_ps(a9, x, y);
        a10 = _mm256_fmadd_ps(a10, x, y); a11 = _mm256_fmadd_ps(a11, x, y);
        __asm__ volatile("" : "+x"(a0), "+x"(a1), "+x"(a2), "+x"(a3), "+x"(a4), "+x"(a5));
        __asm__ volatile("" : "+x"(a6), "+x"(a7), "+x"(a8), "+x"(a9), "+x"(a10), "+x"(a11));
    }
    __m256 s = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(a0, a1), _mm256_add_ps(a2, a3)),
                             _mm256_add_ps(_mm256_add_ps(a4, a5), _mm256_add_ps(a6, a7)));
    s = _mm256_add_ps(s, _mm256_add_ps(_mm256_add_ps(a8, a9), _mm256_add_ps(a10, a11)));
    float out[8];
    _mm256_storeu_ps(out, s);
    return out[0];
}

/* 4 independent ymm accumulators: the reduction must not be latency-bound */
static double read_sum(const float *a, long n) {
    __m256 s0 = _mm256_setzero_ps(), s1 = s0, s2 = s0, s3 = s0;
    long i = 0;
    for (; i + 32 <= n; i += 32) {
        s0 = _mm256_add_ps(s0, _mm256_load_ps(a + i));
        s1 = _mm256_add_ps(s1, _mm256_load_ps(a + i + 8));
        s2 = _mm256_add_ps(s2, _mm256_load_ps(a + i + 16));
        s3 = _mm256_add_ps(s3, _mm256_load_ps(a + i + 24));
    }
    float out[8];
    _mm256_storeu_ps(out, _mm256_add_ps(_mm256_add_ps(s0, s1), _mm256_add_ps(s2, s3)));
    double s = 0;
    for (int k = 0; k < 8; k++) s += out[k];
    for (; i < n; i++) s += a[i];
    return s;
}

int main(int argc, char **argv) {
    const char *kind = "fma", *suffix = "";
    int threads = 1, reps = 5, header = 0, passes = 20;
    long n = 1L << 25, iters = 50000000;
    static struct option lo[] = {{"kind", 1, 0, 'k'}, {"threads", 1, 0, 't'}, {"reps", 1, 0, 'r'},
                                 {"n", 1, 0, 'n'}, {"iters", 1, 0, 'i'}, {"header", 0, 0, 'h'}, {"passes", 1, 0, 'p'}, {"suffix", 1, 0, 'x'},
                                 {0, 0, 0, 0}};
    int ch;
    while ((ch = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (ch) {
        case 'k': kind = optarg; break;
        case 't': threads = atoi(optarg); break;
        case 'r': reps = atoi(optarg); break;
        case 'n': n = atol(optarg); break;
        case 'i': iters = atol(optarg); break;
        case 'h': header = 1; break;
        case 'p': passes = atoi(optarg); break;
        case 'x': suffix = optarg; break;
        default: fprintf(stderr, "see src/probe.c\n"); return 2;
        }
    }
    if (header) printf("kind,kernel,threads,rep,value,unit,ghz\n");
    pmu_t pmu;
    const int np = pmu_open(&pmu, "cycles");
    uint64_t cnt[PMU_MAX];

    if (!strcmp(kind, "fma")) {
        double sink = 0;
        for (int r = -1; r < reps; r++) {        /* r = -1: warm-up */
            pmu_start(&pmu);
            const double t0 = acs_now_sec();
#pragma omp parallel num_threads(threads) reduction(+ : sink)
            sink += fma_chain(iters);
            const double dt = acs_now_sec() - t0;
            pmu_stop(&pmu, cnt);
            if (r < 0) continue;
            const double gf = (double)threads * iters * 12 * 16 / dt * 1e-9;
            printf("fma,fma12,%d,%d,%.3f,GFLOP/s,%.4f\n", threads, r, gf,
                   np && cnt[0] != UINT64_MAX ? cnt[0] / dt * 1e-9 : 0.0);
        }
        acs_consume_f64(sink);
    } else if (!strcmp(kind, "stream")) {
        float *a = aligned_alloc(64, sizeof(float) * n), *b = aligned_alloc(64, sizeof(float) * n),
              *c = aligned_alloc(64, sizeof(float) * n);
        if (!a || !b || !c) { fprintf(stderr, "oom\n"); return 1; }
#pragma omp parallel for num_threads(threads) schedule(static)
        for (long i = 0; i < n; i++) { a[i] = 1.0f; b[i] = 2.0f; c[i] = 0.5f; }
        const char *names[3] = {"read", "copy", "triad"};
        const double bytes[3] = {4.0 * n, 8.0 * n, 12.0 * n};
        for (int r = -1; r < reps; r++) {
            for (int kk = 0; kk < 3; kk++) {
                double s = 0;
                pmu_start(&pmu);
                const double t0 = acs_now_sec();
                for (int pass = 0; pass < passes; pass++) {
                if (kk == 0) {
#pragma omp parallel num_threads(threads) reduction(+ : s)
                    {
                        const int t = omp_get_thread_num(), T = omp_get_num_threads();
                        long lo = n * t / T / 32 * 32, hi = t == T - 1 ? n : n * (t + 1) / T / 32 * 32;
                        s += read_sum(a + lo, hi - lo);
                    }
                } else if (kk == 1) {
#pragma omp parallel for num_threads(threads) schedule(static)
                    for (long i = 0; i < n; i++) c[i] = a[i];
                } else {
#pragma omp parallel for num_threads(threads) schedule(static)
                    for (long i = 0; i < n; i++) a[i] = b[i] + 0.5f * c[i];
                }
                }
                const double dt = acs_now_sec() - t0;
                pmu_stop(&pmu, cnt);
                acs_consume_f64(s + c[n / 2] + a[n / 3]);
                if (r < 0) continue;
                printf("stream,%s%s,%d,%d,%.3f,GB/s,%.4f\n", names[kk], suffix, threads, r, passes * bytes[kk] / dt * 1e-9,
                       np && cnt[0] != UINT64_MAX ? cnt[0] / dt * 1e-9 : 0.0);
            }
        }
        free(a); free(b); free(c);
    } else {
        fprintf(stderr, "unknown kind\n");
        return 2;
    }
    pmu_close(&pmu);
    return 0;
}
