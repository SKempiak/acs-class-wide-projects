/*
 * test.c — correctness suite (make test). Prints one line per test group and a total; exits
 * non-zero if any check fails.
 *
 * Tolerance. Every variant is compared with a triple loop accumulated in double. For a sum of
 * K products computed in float32 in ANY order, with or without FMA, the standard bound is
 *     |c_hat - c| <= gamma_K * sum_k |a_ik b_kj|,   gamma_K = K u / (1 - K u),  u = 2^-24
 * (Higham, Accuracy and Stability of Numerical Algorithms, sec. 3.1). We accept
 *     |c_hat - c| <= 2 K u * sum_k |a_ik b_kj|   (+1e-30 for all-zero rows/columns),
 * i.e. the worst-case bound with a factor-2 margin for the double reference's own rounding.
 * Being relative to sum|a b| (not to |c|) it stays meaningful under cancellation, and scaling
 * with K makes it neither too loose for small K nor spuriously failing for large K. Typical
 * observed errors are 10-1000x below it; a wrong index or a missed tail element produces an
 * error of order |a b| ~ 0.1-1, far above it.
 *
 * Bitwise checks. Each element of C is produced by one thread, in an order that does not
 * depend on the thread count or the schedule, so the result of every kernel must be bitwise
 * identical for 1..9 threads and for static/dynamic schedules. Any data race or lost update
 * shows up as a mismatch here (this complements ThreadSanitizer, see the Makefile).
 */
#include "mm.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
static int grp_pass, grp_fail;
static void group_begin(void) { grp_pass = grp_fail = 0; }
static void group_end(const char *name) {
    printf("  %-58s %6d / %-6d %s\n", name, grp_pass, grp_pass + grp_fail, grp_fail ? "FAIL" : "ok");
    g_pass += grp_pass;
    g_fail += grp_fail;
}
static void check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void check(int ok, const char *fmt, ...) {
    if (ok) { grp_pass++; return; }
    grp_fail++;
    if (grp_fail <= 5) {
        va_list ap;
        va_start(ap, fmt);
        printf("    FAIL: ");
        vprintf(fmt, ap);
        printf("\n");
        va_end(ap);
    }
}

static uint64_t rs = 0x1234567ull;
static int rnd(int lo, int hi) {   /* inclusive */
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17;
    return lo + (int)(rs % (uint64_t)(hi - lo + 1));
}

/* worst |err| / bound over the matrix; <= 1 passes */
static double err_ratio(int M, int N, int K, const float *C, const double *ref, const double *abs_) {
    const double u = 0x1.0p-24;
    double worst = 0;
    for (size_t i = 0; i < (size_t)M * N; i++) {
        const double tol = 2.0 * K * u * abs_[i] + 1e-30;
        const double e = fabs((double)C[i] - ref[i]);
        if (!(e <= tol)) return INFINITY;
        if (e / tol > worst) worst = e / tol;
    }
    return worst;
}

typedef struct { int M, N, K; } shape;

static const int THREADS_ALL[] = {1, 2, 3, 4, 8, 9};
static int THREADS[6] = {1, 2, 3, 4, 8, 9};
static int NTHREADS = 6;   /* A2_TEST_MAXT=<t> drops thread counts above t (TSan run) */

static double g_worst_ratio = 0;

/* ---------------------------------------------------------------- dense */
static void test_dense(const shape *sh, int nsh) {
    group_begin();
    const tile_cfg cfgs[] = {{0, 0, 0}, {12, 7, 32}, {6, 1, 16}, {100, 33, 50}, {96, 256, 4096}};
    const int ncfg = (int)(sizeof cfgs / sizeof cfgs[0]);
    for (int s = 0; s < nsh; s++) {
        const int M = sh[s].M, N = sh[s].N, K = sh[s].K;
        float *A = mm_alloc(4ul * M * K), *B = mm_alloc(4ul * K * N), *C = mm_alloc(4ul * M * N),
              *C1 = mm_alloc(4ul * M * N);
        double *ref = mm_alloc(8ul * M * N), *ab = mm_alloc(8ul * M * N);
        gen_dense(A, M, K, s % 3 == 0 ? 1.0 : 0.3, GEN_UNIFORM, 100 + s);
        gen_full(B, (size_t)K * N, 200 + s);
        gemm_ref_double(M, N, K, A, B, ref, ab);
        for (int v = 0; v < 3; v++) {
            const int nc = v == 2 ? ncfg : 1;
            for (int c = 0; c < nc; c++) {
                for (int ti = 0; ti < NTHREADS; ti++) {
                    const int t = THREADS[ti];
                    memset(C, 0x7f, 4ul * M * N);        /* garbage: kernels must overwrite C */
                    if (v == 0) gemm_scalar(M, N, K, A, B, C, t);
                    else if (v == 1) gemm_simd(M, N, K, A, B, C, t);
                    else gemm_tiled(M, N, K, A, B, C, t, &cfgs[c]);
                    const double r = err_ratio(M, N, K, C, ref, ab);
                    if (r > g_worst_ratio && isfinite(r)) g_worst_ratio = r;
                    check(isfinite(r), "dense v=%d cfg=%d %dx%dx%d t=%d", v, c, M, N, K, t);
                    if (ti == 0) memcpy(C1, C, 4ul * M * N);
                    else check(!memcmp(C1, C, 4ul * M * N), "dense v=%d cfg=%d %dx%dx%d t=%d not bitwise "
                               "equal to 1 thread", v, c, M, N, K, t);
                }
            }
        }
        mm_free(A); mm_free(B); mm_free(C); mm_free(C1); mm_free(ref); mm_free(ab);
    }
    group_end("dense scalar/simd/tiled vs double reference (+bitwise)");
}

/* ---------------------------------------------------------------- sparse */
static void test_sparse(const shape *sh, int nsh) {
    group_begin();
    const double dens[] = {0.0, 0.001, 0.02, 0.3, 1.0};
    const int tiles[] = {0, 8, 16, 24, 32, 64, 1000};
    const int ntile = (int)(sizeof tiles / sizeof tiles[0]);
    long ncheck = 0;
    for (int s = 0; s < nsh; s++) {
        const int M = sh[s].M, N = sh[s].N, K = sh[s].K;
        float *A = mm_alloc(4ul * M * K), *B = mm_alloc(4ul * K * N), *Bcm = mm_alloc(4ul * K * N),
              *C = mm_alloc(4ul * M * N), *C1 = mm_alloc(4ul * M * N), *Cd = mm_alloc(4ul * M * N);
        double *ref = mm_alloc(8ul * M * N), *ab = mm_alloc(8ul * M * N);
        gen_full(B, (size_t)K * N, 300 + s);
        for (int k = 0; k < K; k++)
            for (int j = 0; j < N; j++) Bcm[(size_t)j * K + k] = B[(size_t)k * N + j];
        for (int d = 0; d < 5; d++) {
            const gen_kind g = (gen_kind)((s + d) % 3);
            gen_dense(A, M, K, dens[d], g, 400 + 7 * s + d);
            csr_t S;
            check(csr_from_dense(&S, A, M, K, 1 + s % 4) == 0, "conversion");
            const char *why;
            check(csr_validate(&S, &why) == 0, "validate %s", why);
            gemm_ref_double(M, N, K, A, B, ref, ab);
            gemm_tiled(M, N, K, A, B, Cd, 2, NULL);
            /* variants: 0 scalar row-major, 1..ntile simd with tile[], then colB scalar, colB simd */
            const int nvar = 1 + ntile + 2;
            for (int v = 0; v < nvar; v++) {
                int first = 1;
                for (int ti = 0; ti < NTHREADS; ti++) {
                    for (int sc = 0; sc < 3; sc++) {      /* static, dynamic 1, dynamic 7 */
                        const int t = THREADS[ti];
                        if (sc > 0 && t == 1) continue;
                        mm_set_schedule(sc > 0, sc == 1 ? 1 : 7);
                        memset(C, 0x7f, 4ul * M * N);
                        if (v == 0) spmm_csr_scalar(&S, B, N, C, t);
                        else if (v <= ntile) spmm_csr_simd(&S, B, N, C, t, tiles[v - 1]);
                        else if (v == ntile + 1) spmm_csr_colB_scalar(&S, Bcm, N, C, t);
                        else spmm_csr_colB_simd(&S, Bcm, N, C, t);
                        const double r = err_ratio(M, N, K, C, ref, ab);
                        if (r > g_worst_ratio && isfinite(r)) g_worst_ratio = r;
                        check(isfinite(r), "csr v=%d %dx%dx%d d=%g gen=%s t=%d sched=%d", v, M, N, K,
                              dens[d], gen_name(g), t, sc);
                        ncheck++;
                        if (first) { memcpy(C1, C, 4ul * M * N); first = 0; }
                        else check(!memcmp(C1, C, 4ul * M * N), "csr v=%d %dx%dx%d t=%d sched=%d not "
                                   "bitwise equal to 1 thread", v, M, N, K, t, sc);
                    }
                }
                /* dense and sparse agree on the same matrix (both within the bound of the
                 * reference, so within twice the bound of each other) */
                const double u = 0x1.0p-24;
                int agree = 1;
                for (size_t i = 0; i < (size_t)M * N && agree; i++)
                    agree = fabs((double)C[i] - Cd[i]) <= 4.0 * K * u * ab[i] + 1e-30;
                check(agree, "csr v=%d vs dense tiled %dx%dx%d d=%g", v, M, N, K, dens[d]);
            }
            csr_free(&S);
        }
        mm_free(A); mm_free(B); mm_free(Bcm); mm_free(C); mm_free(C1); mm_free(Cd);
        mm_free(ref); mm_free(ab);
    }
    (void)ncheck;
    group_end("CSR scalar/simd(tiles)/colB x threads x schedules (+bitwise, +vs dense)");
}

/* ---------------------------------------------------------------- CSR structure */
static void test_csr_struct(void) {
    group_begin();
    /* round trip + nnz count + validator on every generator, several shapes and densities */
    const double dens[] = {0.0, 0.0005, 0.01, 0.1, 0.5, 1.0};
    for (int s = 0; s < 12; s++) {
        const int M = rnd(1, 150), K = rnd(1, 150);
        for (int g = 0; g < 3; g++)
            for (int d = 0; d < 6; d++) {
                float *A = mm_alloc(4ul * M * K), *A2 = mm_alloc(4ul * M * K);
                gen_dense(A, M, K, dens[d], (gen_kind)g, 77 + s);
                int32_t cnt = 0;
                for (size_t i = 0; i < (size_t)M * K; i++) cnt += A[i] != 0.0f;
                for (int t = 1; t <= 9; t += 4) {
                    csr_t S;
                    csr_from_dense(&S, A, M, K, t);
                    const char *why;
                    check(csr_validate(&S, &why) == 0, "validate %s", why);
                    check(S.nnz == cnt, "nnz %d != %d", S.nnz, cnt);
                    csr_to_dense(&S, A2);
                    check(!memcmp(A, A2, 4ul * M * K), "round trip %dx%d gen=%d d=%g", M, K, g, dens[d]);
                    csr_free(&S);
                }
                mm_free(A); mm_free(A2);
            }
    }
    /* the validator must reject each kind of corruption */
    {
        const int M = 20, K = 30;
        float *A = mm_alloc(4ul * M * K);
        gen_dense(A, M, K, 0.3, GEN_UNIFORM, 5);
        csr_t S;
        csr_from_dense(&S, A, M, K, 1);
        const char *why;
        check(csr_validate(&S, &why) == 0, "valid matrix rejected: %s", why);
        int r = 3;
        while (S.row_ptr[r + 1] - S.row_ptr[r] < 2) r++;
        const int32_t p = S.row_ptr[r];
#define CORRUPT(stmt, undo, what)                                                   \
    do { stmt; check(csr_validate(&S, &why) != 0, "validator missed: %s", what); undo; } while (0)
        CORRUPT(S.row_ptr[0] = 1, S.row_ptr[0] = 0, "row_ptr[0] != 0");
        int32_t sv = S.row_ptr[r];
        CORRUPT(S.row_ptr[r] = S.row_ptr[r + 1] + 1, S.row_ptr[r] = sv, "non-monotone row_ptr");
        CORRUPT(S.nnz++, S.nnz--, "nnz != row_ptr[M]");
        int32_t c = S.col[p];
        CORRUPT(S.col[p] = K, S.col[p] = c, "column == K");
        CORRUPT(S.col[p] = -1, S.col[p] = c, "negative column");
        CORRUPT(S.col[p] = S.col[p + 1], S.col[p] = c, "duplicate column");
        int32_t c1 = S.col[p + 1];
        CORRUPT((S.col[p] = c1, S.col[p + 1] = c), (S.col[p] = c, S.col[p + 1] = c1), "unsorted columns");
        float v = S.val[p];
        CORRUPT(S.val[p] = NAN, S.val[p] = v, "NaN value");
#undef CORRUPT
        check(csr_validate(&S, &why) == 0, "restored matrix rejected: %s", why);
        csr_free(&S);
        mm_free(A);
    }
    group_end("CSR conversion round trip, nnz, validator (incl. 8 corruptions)");
}

/* ---------------------------------------------------------------- generators */
static void test_generators(void) {
    group_begin();
    const int M = 512, K = 512;
    float *A = mm_alloc(4ul * M * K), *A2 = mm_alloc(4ul * M * K);
    const double dens[] = {0.001, 0.01, 0.1, 0.3, 0.5};
    for (int g = 0; g < 3; g++)
        for (int d = 0; d < 5; d++) {
            gen_dense(A, M, K, dens[d], (gen_kind)g, 9);
            gen_dense(A2, M, K, dens[d], (gen_kind)g, 9);
            check(!memcmp(A, A2, 4ul * M * K), "gen %d not deterministic", g);
            long nnz = 0, maxrow = 0;
            for (int i = 0; i < M; i++) {
                long r = 0;
                for (int k = 0; k < K; k++) r += A[(size_t)i * K + k] != 0.0f;
                nnz += r;
                if (r > maxrow) maxrow = r;
            }
            const double want = dens[d] * M * K, got = (double)nnz;
            /* uniform: binomial, 5 sigma; power-law: stochastic rounding, 5 sigma of M Bernoullis;
             * banded: quantised to whole band widths (one width step = ~2M entries) */
            const double tol = g == 0 ? 5 * sqrt(want) + 1 : g == 1 ? 5 * sqrt((double)M) + 1 : 2.0 * M + 1;
            check(fabs(got - want) <= tol, "gen %s d=%g nnz %ld want %.0f", gen_name((gen_kind)g), dens[d],
                  nnz, want);
            if (g == 1 && dens[d] <= 0.1)
                check(maxrow >= fmin(K, 8.0 * (got / M)), "power-law max row %ld not skewed (mean %.1f)", maxrow,
                      got / M);   /* the longest row is capped at K */
            gen_dense(A2, M, K, dens[d], (gen_kind)g, 10);
            check(memcmp(A, A2, 4ul * M * K) != 0, "gen %d ignores the seed", g);
        }
    mm_free(A); mm_free(A2);
    group_end("generators: determinism, seed, density, power-law skew");
}

int main(void) {
    printf("A2 correctness suite\n");
    shape sh[64];
    int n = 0;
    const shape fixed[] = {{1, 1, 1},   {1, 37, 19},  {23, 1, 17},  {19, 29, 1},  {7, 9, 13},
                           {6, 16, 256}, {64, 64, 64}, {100, 33, 257}, {13, 200, 5}, {129, 65, 130},
                           {97, 101, 103}, {48, 80, 300}};
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) sh[n++] = fixed[i];
    /* A2_TEST_SHAPES=<n> trims the shape list (the sanitizer builds use a shorter run) */
    int want = 28;
    if (getenv("A2_TEST_SHAPES")) want = atoi(getenv("A2_TEST_SHAPES"));
    if (want > 64) want = 64;
    if (want < n) n = want > 0 ? want : 1;
    while (n < want) sh[n++] = (shape){rnd(1, 160), rnd(1, 160), rnd(1, 160)};
    if (getenv("A2_TEST_MAXT")) {
        const int mt = atoi(getenv("A2_TEST_MAXT"));
        NTHREADS = 0;
        for (int i = 0; i < 6; i++)
            if (THREADS_ALL[i] <= mt) THREADS[NTHREADS++] = THREADS_ALL[i];
    }
    printf("shapes: %d, thread counts:", n);
    for (int i = 0; i < NTHREADS; i++) printf(" %d", THREADS[i]);
    printf("\n");
    /* A2_TEST_ONLY=kernels skips the generator/structure groups (used for the slow TSan run) */
    const int only_kernels = getenv("A2_TEST_ONLY") && !strcmp(getenv("A2_TEST_ONLY"), "kernels");
    if (!only_kernels) {
        test_generators();
        test_csr_struct();
    }
    test_dense(sh, n);
    test_sparse(sh, n);
    printf("worst observed error / bound: %.3g\n", g_worst_ratio);
    printf("TOTAL: %d / %d checks passed%s\n", g_pass, g_pass + g_fail, g_fail ? "  -- FAILURES" : "");
    return g_fail ? 1 : 0;
}
