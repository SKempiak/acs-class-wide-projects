/*
 * bench.c — timing driver for one configuration (dense GEMM or CSR-SpMM).
 *
 *   mmbench --op dense|csr --variant scalar|simd|tiled [--layout row|col]
 *           --M m --N n --K k [--density d] [--gen uniform|powerlaw|banded] [--seed s]
 *           [--threads t] [--sched static|dynamic] [--chunk c] [--tile w]
 *           [--mc --kc --nc] [--reps r] [--warmup w] [--min-time sec]
 *           [--counters none|llc] [--tag name] [--header]
 *
 * One CSV row per timed repetition goes to stdout. Each repetition runs the kernel `iters`
 * times back to back (iters calibrated during warm-up so that a repetition lasts >= min-time)
 * and reports the time per call. Before timing, the result of the warm-up call is checked
 * against a double-precision dot product at 64 random (i, j) positions (error bound as in the
 * test suite); a mismatch aborts the run, so every reported time belongs to a correct kernel.
 *
 * Threads are placed by the OpenMP runtime from OMP_PLACES / OMP_PROC_BIND (set by
 * scripts/run.sh); the CPUs actually used are recorded in the `cpus` column.
 */
#define _GNU_SOURCE
#include "mm.h"
#include "pmu.h"
#include "common.h"

#include <getopt.h>
#include <sys/resource.h>
#include <time.h>
#include <math.h>
#include <omp.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *op, *variant, *layout, *tag, *counters;
    int M, N, K, threads, dynamic, chunk, tile, reps, warmup, header;
    double density, min_time;
    gen_kind gen;
    uint64_t seed;
    tile_cfg tc;
} opts_t;

static void usage(void) {
    fprintf(stderr, "see the header of src/bench.c for usage\n");
    exit(2);
}

static void run_kernel(const opts_t *o, const float *A, const csr_t *S, const float *B,
                       const float *Bcm, float *C) {
    if (!strcmp(o->op, "dense")) {
        if (!strcmp(o->variant, "scalar")) gemm_scalar(o->M, o->N, o->K, A, B, C, o->threads);
        else if (!strcmp(o->variant, "simd")) gemm_simd(o->M, o->N, o->K, A, B, C, o->threads);
        else gemm_tiled(o->M, o->N, o->K, A, B, C, o->threads, &o->tc);
    } else if (!strcmp(o->layout, "col")) {
        if (!strcmp(o->variant, "scalar")) spmm_csr_colB_scalar(S, Bcm, o->N, C, o->threads);
        else spmm_csr_colB_simd(S, Bcm, o->N, C, o->threads);
    } else {
        if (!strcmp(o->variant, "scalar")) spmm_csr_scalar(S, B, o->N, C, o->threads);
        else spmm_csr_simd(S, B, o->N, C, o->threads, o->tile);
    }
}

/* returns the number of sampled entries outside the error bound */
static int spot_check(const opts_t *o, const float *A, const float *B, const float *C) {
    uint64_t s = o->seed * 7919 + 17;
    int bad = 0;
    const double u = 0x1.0p-24;
    for (int t = 0; t < 64 && o->M > 0 && o->N > 0; t++) {
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        const int i = (int)((s >> 33) % (uint64_t)o->M);
        s = s * 6364136223846793005ull + 1442695040888963407ull;
        const int j = (int)((s >> 33) % (uint64_t)o->N);
        double ref = 0, abs_ = 0;
        for (int k = 0; k < o->K; k++) {
            const double p = (double)A[(size_t)i * o->K + k] * B[(size_t)k * o->N + j];
            ref += p;
            abs_ += fabs(p);
        }
        const double tol = 2.0 * o->K * u * abs_ + 1e-30;
        if (!(fabs((double)C[(size_t)i * o->N + j] - ref) <= tol)) {
            if (bad < 3)
                fprintf(stderr, "spot check FAILED at (%d,%d): got %.9g ref %.9g tol %.3g\n", i, j,
                        C[(size_t)i * o->N + j], ref, tol);
            bad++;
        }
    }
    return bad;
}

static long thp_kb(void) {
    FILE *f = fopen("/proc/self/smaps_rollup", "r");
    if (!f) return -1;
    char line[256];
    long kb = -1;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "AnonHugePages: %ld kB", &kb) == 1) break;
    fclose(f);
    return kb;
}

int main(int argc, char **argv) {
    opts_t o = {.op = "dense", .variant = "tiled", .layout = "row", .tag = "run", .counters = "cycles",
                .M = 512, .N = 512, .K = 512, .threads = 1, .dynamic = 0, .chunk = 0, .tile = 0,
                .reps = 5, .warmup = 1, .density = 1.0, .min_time = 0.05, .gen = GEN_UNIFORM,
                .seed = 42, .tc = {TILE_DEFAULT_MC, TILE_DEFAULT_KC, TILE_DEFAULT_NC}};
    static struct option lo[] = {
        {"op", 1, 0, 'o'}, {"variant", 1, 0, 'v'}, {"layout", 1, 0, 'l'}, {"M", 1, 0, 'M'},
        {"N", 1, 0, 'N'}, {"K", 1, 0, 'K'}, {"density", 1, 0, 'd'}, {"gen", 1, 0, 'g'},
        {"seed", 1, 0, 's'}, {"threads", 1, 0, 't'}, {"sched", 1, 0, 'S'}, {"chunk", 1, 0, 'c'},
        {"tile", 1, 0, 'w'}, {"mc", 1, 0, 1}, {"kc", 1, 0, 2}, {"nc", 1, 0, 3}, {"reps", 1, 0, 'r'},
        {"warmup", 1, 0, 'W'}, {"min-time", 1, 0, 'm'}, {"counters", 1, 0, 'C'}, {"tag", 1, 0, 'T'},
        {"header", 0, 0, 'h'}, {0, 0, 0, 0}};
    int ch;
    while ((ch = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (ch) {
        case 'o': o.op = optarg; break;
        case 'v': o.variant = optarg; break;
        case 'l': o.layout = optarg; break;
        case 'M': o.M = atoi(optarg); break;
        case 'N': o.N = atoi(optarg); break;
        case 'K': o.K = atoi(optarg); break;
        case 'd': o.density = atof(optarg); break;
        case 'g': if (gen_parse(optarg, &o.gen)) usage(); break;
        case 's': o.seed = strtoull(optarg, NULL, 10); break;
        case 't': o.threads = atoi(optarg); break;
        case 'S': o.dynamic = !strcmp(optarg, "dynamic"); break;
        case 'c': o.chunk = atoi(optarg); break;
        case 'w': o.tile = atoi(optarg); break;
        case 1: o.tc.mc = atoi(optarg); break;
        case 2: o.tc.kc = atoi(optarg); break;
        case 3: o.tc.nc = atoi(optarg); break;
        case 'r': o.reps = atoi(optarg); break;
        case 'W': o.warmup = atoi(optarg); break;
        case 'm': o.min_time = atof(optarg); break;
        case 'C': o.counters = optarg; break;
        case 'T': o.tag = optarg; break;
        case 'h': o.header = 1; break;
        default: usage();
        }
    }
    const int is_dense = !strcmp(o.op, "dense");
    if ((!is_dense && strcmp(o.op, "csr")) || o.M < 1 || o.N < 1 || o.K < 1 || o.threads < 1) usage();
    if (is_dense && strcmp(o.variant, "scalar") && strcmp(o.variant, "simd") && strcmp(o.variant, "tiled")) usage();
    if (!is_dense && strcmp(o.variant, "scalar") && strcmp(o.variant, "simd")) usage();
    if (is_dense) o.layout = "row";
    mm_set_schedule(o.dynamic, o.chunk);

    if (o.header)
        printf("tag,op,variant,layout,gen,M,N,K,density_req,density,nnz,threads,sched,chunk,tile,"
               "mc,kc,nc,rep,iters,time_s,gflops_useful,gflops_dense,conv_s,ghz,cycles,instr,"
               "llc_ref,llc_miss,thp_kb,rowmax,imb_static,cpus,ghz_task,oncpu,nivcsw,sys_frac\n");

    /* which CPUs did the OpenMP threads land on? */
    char cpus[256] = "";
    {
        int cpu_of[256];
        int nt = o.threads < 256 ? o.threads : 256;
#pragma omp parallel num_threads(nt)
        cpu_of[omp_get_thread_num()] = sched_getcpu();
        for (int t = 0; t < nt; t++) {
            char b[16];
            snprintf(b, sizeof b, "%s%d", t ? "+" : "", cpu_of[t]);
            strncat(cpus, b, sizeof cpus - strlen(cpus) - 1);
        }
    }

    const size_t szA = (size_t)o.M * o.K, szB = (size_t)o.K * o.N, szC = (size_t)o.M * o.N;
    float *A = mm_alloc(sizeof(float) * szA);
    float *B = mm_alloc(sizeof(float) * szB);
    float *C = mm_alloc(sizeof(float) * szC);
    float *Bcm = NULL;
    gen_dense(A, o.M, o.K, o.density, o.gen, o.seed);
    gen_full(B, szB, o.seed);
    memset(C, 0, sizeof(float) * szC);
    if (!is_dense && !strcmp(o.layout, "col")) {
        Bcm = mm_alloc(sizeof(float) * szB);
        for (int k = 0; k < o.K; k++)
            for (int j = 0; j < o.N; j++) Bcm[(size_t)j * o.K + k] = B[(size_t)k * o.N + j];
    }
    csr_t S;
    if (csr_from_dense(&S, A, o.M, o.K, o.threads) != 0) { fprintf(stderr, "nnz overflow\n"); return 1; }
    const char *why;
    if (csr_validate(&S, &why) != 0) { fprintf(stderr, "invalid CSR: %s\n", why); return 1; }
    const double density = (double)S.nnz / ((double)o.M * o.K);
    /* row-length skew: longest row, and the nnz imbalance (max/mean) of the contiguous row
     * blocks that schedule(static) gives `threads` threads (libgomp: the first M % T threads
     * get one extra row) */
    int32_t rowmax = 0;
    double imb = 1.0;
    {
        int64_t blkmax = 0;
        const int T = o.threads, q = o.M / T, rr = o.M % T;
        int row = 0;
        for (int t = 0; t < T; t++) {
            const int len = q + (t < rr);
            const int64_t nz = (int64_t)S.row_ptr[row + len] - S.row_ptr[row];
            if (nz > blkmax) blkmax = nz;
            row += len;
        }
        for (int i = 0; i < o.M; i++)
            if (S.row_ptr[i + 1] - S.row_ptr[i] > rowmax) rowmax = S.row_ptr[i + 1] - S.row_ptr[i];
        if (S.nnz > 0) imb = (double)blkmax / ((double)S.nnz / T);
    }

    /* warm-up (+ correctness spot check) and calibration */
    double t1 = 0;
    for (int w = 0; w < (o.warmup > 0 ? o.warmup : 1); w++) {
        const double t0 = acs_now_sec();
        run_kernel(&o, A, &S, B, Bcm, C);
        t1 = acs_now_sec() - t0;
    }
    if (spot_check(&o, A, B, C)) { fprintf(stderr, "result check failed; no data emitted\n"); return 3; }
    long iters = 1;
    if (o.min_time > 0 && t1 > 0 && t1 < o.min_time) iters = (long)ceil(o.min_time / t1);

    pmu_t pmu;
    const int npmu = pmu_open(&pmu, o.counters);
    const double flops_dense = 2.0 * o.M * (double)o.N * o.K;
    const double flops_useful = 2.0 * (double)S.nnz * o.N;
    for (int r = 0; r < o.reps; r++) {
        double conv = NAN;
        if (!is_dense) {   /* dense -> CSR, timed on its own, with the same thread count */
            csr_free(&S);
            const double c0 = acs_now_sec();
            csr_from_dense(&S, A, o.M, o.K, o.threads);
            conv = acs_now_sec() - c0;
        }
        uint64_t cnt[PMU_MAX];
        /* on-CPU accounting (added for the A2_02 follow-up): master-thread CPU time (task clock),
         * whole-process CPU time and involuntary context switches around the timed loop. With
         * OMP_WAIT_POLICY=active every thread is runnable for the whole loop, so
         * oncpu = process CPU time / (threads x wall) < 1 means threads were descheduled. */
        struct timespec m0, m1, p0, p1;
        struct rusage ru0, ru1;
        getrusage(RUSAGE_SELF, &ru0);
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &p0);
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &m0);
        pmu_start(&pmu);
        const double t0 = acs_now_sec();
        for (long it = 0; it < iters; it++) run_kernel(&o, A, &S, B, Bcm, C);
        const double dt = acs_now_sec() - t0;
        pmu_stop(&pmu, cnt);
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &m1);
        clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &p1);
        getrusage(RUSAGE_SELF, &ru1);
        const double mcpu = (m1.tv_sec - m0.tv_sec) + 1e-9 * (m1.tv_nsec - m0.tv_nsec);
        const double pcpu = (p1.tv_sec - p0.tv_sec) + 1e-9 * (p1.tv_nsec - p0.tv_nsec);
        const double oncpu = pcpu / (o.threads * dt);
        const long nivcsw = ru1.ru_nivcsw - ru0.ru_nivcsw;
#define TV(t) ((t).tv_sec + 1e-6 * (t).tv_usec)
        const double ut = TV(ru1.ru_utime) - TV(ru0.ru_utime), st = TV(ru1.ru_stime) - TV(ru0.ru_stime);
#undef TV
        const double sysf = ut + st > 0 ? st / (ut + st) : 0.0;
        char ghzt[32] = "NA";
        if (npmu >= 1 && cnt[0] != UINT64_MAX && mcpu > 0)
            snprintf(ghzt, sizeof ghzt, "%.4f", (double)cnt[0] / mcpu * 1e-9);
        acs_consume_f64(acs_checksum_f32(C, szC < 4096 ? szC : 4096));
        const double per = dt / iters;
        char ghz[32] = "NA", cy[32] = "NA", in[32] = "NA", lr[32] = "NA", lm[32] = "NA";
        if (npmu >= 1 && cnt[0] != UINT64_MAX) {
            snprintf(ghz, sizeof ghz, "%.4f", (double)cnt[0] / dt * 1e-9);
            snprintf(cy, sizeof cy, "%.6g", (double)cnt[0] / iters);
        }
        if (npmu >= 4) {
            snprintf(in, sizeof in, "%.6g", (double)cnt[1] / iters);
            snprintf(lr, sizeof lr, "%.6g", (double)cnt[2] / iters);
            snprintf(lm, sizeof lm, "%.6g", (double)cnt[3] / iters);
        }
        char convs[32] = "NA";
        if (!isnan(conv)) snprintf(convs, sizeof convs, "%.6e", conv);
        printf("%s,%s,%s,%s,%s,%d,%d,%d,%g,%.6g,%d,%d,%s,%d,%d,%d,%d,%d,%d,%ld,%.6e,%.4f,%.4f,%s,%s,"
               "%s,%s,%s,%s,%ld,%d,%.4f,%s,%s,%.4f,%ld,%.4f\n",
               o.tag, o.op, o.variant, o.layout, gen_name(o.gen), o.M, o.N, o.K, o.density, density,
               S.nnz, o.threads, o.dynamic ? "dynamic" : "static", o.dynamic ? o.chunk : 0,
               is_dense ? 0 : o.tile, is_dense ? o.tc.mc : 0, is_dense ? o.tc.kc : 0,
               is_dense ? o.tc.nc : 0, r, iters, per, flops_useful / per * 1e-9,
               flops_dense / per * 1e-9, convs, ghz, cy, in, lr, lm, thp_kb(), rowmax, imb, cpus, ghzt, oncpu, nivcsw, sysf);
        fflush(stdout);
    }
    pmu_close(&pmu);
    csr_free(&S);
    mm_free(A); mm_free(B); mm_free(C); mm_free(Bcm);
    return 0;
}
