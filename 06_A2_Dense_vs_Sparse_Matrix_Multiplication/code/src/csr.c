/*
 * csr.c — allocation, dense<->CSR conversion, CSR validator, generators, schedule control,
 * and the double-precision reference GEMM.
 */
#include "mm.h"

#include <math.h>
#include <omp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- memory */
void *mm_alloc(size_t bytes) {
    void *p = NULL;
    if (bytes == 0) bytes = 64;
    bytes = (bytes + 63) & ~(size_t)63;
    if (posix_memalign(&p, 64, bytes) != 0 || !p) {
        fprintf(stderr, "mm_alloc: out of memory (%zu bytes)\n", bytes);
        abort();
    }
    return p;
}
void mm_free(void *p) { free(p); }

void mm_set_schedule(int dynamic, int chunk) {
    if (dynamic) omp_set_schedule(omp_sched_dynamic, chunk > 0 ? chunk : 1);
    else omp_set_schedule(omp_sched_static, 0);   /* 0: one contiguous block per thread */
}

/* ---------------------------------------------------------------- CSR */
void csr_free(csr_t *a) {
    mm_free(a->row_ptr);
    mm_free(a->col);
    mm_free(a->val);
    memset(a, 0, sizeof(*a));
}

int csr_from_dense(csr_t *out, const float *A, int M, int K, int threads) {
    memset(out, 0, sizeof(*out));
    out->M = M;
    out->K = K;
    int32_t *rp = mm_alloc(sizeof(int32_t) * ((size_t)M + 1));
    /* pass 1: count the nonzeros of each row (stored in rp[i+1]) */
#pragma omp parallel for num_threads(threads) schedule(static)
    for (int i = 0; i < M; i++) {
        const float *a = A + (size_t)i * K;
        int32_t n = 0;
        for (int k = 0; k < K; k++) n += a[k] != 0.0f;
        rp[i + 1] = n;
    }
    /* exclusive prefix sum (serial, O(M)) */
    rp[0] = 0;
    int64_t s = 0;
    for (int i = 0; i < M; i++) {
        s += rp[i + 1];
        if (s > INT32_MAX) { mm_free(rp); return -1; }
        rp[i + 1] = (int32_t)s;
    }
    out->nnz = (int32_t)s;
    out->row_ptr = rp;
    out->col = mm_alloc(sizeof(int32_t) * (size_t)s);
    out->val = mm_alloc(sizeof(float) * (size_t)s);
    int32_t *col = out->col;
    float *val = out->val;
    /* pass 2: fill (each thread writes only the [rp[i], rp[i+1]) ranges of its own rows) */
#pragma omp parallel for num_threads(threads) schedule(static)
    for (int i = 0; i < M; i++) {
        const float *a = A + (size_t)i * K;
        int32_t p = rp[i];
        for (int k = 0; k < K; k++)
            if (a[k] != 0.0f) { col[p] = k; val[p] = a[k]; p++; }
    }
    return 0;
}

void csr_to_dense(const csr_t *a, float *A) {
    memset(A, 0, sizeof(float) * (size_t)a->M * a->K);
    for (int i = 0; i < a->M; i++)
        for (int32_t p = a->row_ptr[i]; p < a->row_ptr[i + 1]; p++)
            A[(size_t)i * a->K + a->col[p]] = a->val[p];
}

int csr_validate(const csr_t *a, const char **msg) {
#define FAIL(code, m) do { if (msg) *msg = (m); return (code); } while (0)
    if (a->M < 0 || a->K < 0) FAIL(-1, "negative dimension");
    if (!a->row_ptr) FAIL(-2, "row_ptr is NULL");
    if (a->row_ptr[0] != 0) FAIL(-3, "row_ptr[0] != 0");
    for (int i = 0; i < a->M; i++)
        if (a->row_ptr[i + 1] < a->row_ptr[i]) FAIL(-4, "row_ptr not monotone");
    if (a->row_ptr[a->M] != a->nnz) FAIL(-5, "row_ptr[M] != nnz");
    if (a->nnz > 0 && (!a->col || !a->val)) FAIL(-6, "col/val is NULL");
    for (int i = 0; i < a->M; i++) {
        for (int32_t p = a->row_ptr[i]; p < a->row_ptr[i + 1]; p++) {
            if (a->col[p] < 0 || a->col[p] >= a->K) FAIL(-7, "column index out of range");
            if (p > a->row_ptr[i] && a->col[p] <= a->col[p - 1])
                FAIL(-8, "column indices not strictly increasing within a row");
            if (!isfinite(a->val[p])) FAIL(-9, "non-finite value");
        }
    }
    if (msg) *msg = "ok";
    return 0;
#undef FAIL
}

/* ---------------------------------------------------------------- RNG */
static inline uint64_t splitmix64(uint64_t *s) {
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static inline double u01(uint64_t *s) { return (double)(splitmix64(s) >> 11) * 0x1.0p-53; }
/* uniform in [-1, 1), never exactly 0: (2x+1)/2^24 - 1 with x in [0, 2^24) is never 0 */
static inline float nzval(uint64_t *s) {
    uint32_t x = (uint32_t)(splitmix64(s) >> 40);
    return (float)((2.0 * x + 1.0) * 0x1.0p-24 - 1.0);
}
static inline uint64_t row_seed(uint64_t seed, uint64_t salt, int i) {
    uint64_t s = seed ^ (salt * 0xD1B54A32D192ED03ull) ^ ((uint64_t)i * 0x9E3779B97F4A7C15ull);
    splitmix64(&s);
    return s;
}

void gen_full(float *B, size_t n, uint64_t seed) {
    uint64_t s = seed ^ 0xB0B0B0B0ull;
    for (size_t i = 0; i < n; i++) B[i] = nzval(&s);
}

int gen_parse(const char *s, gen_kind *out) {
    if (!strcmp(s, "uniform")) *out = GEN_UNIFORM;
    else if (!strcmp(s, "powerlaw")) *out = GEN_POWERLAW;
    else if (!strcmp(s, "banded")) *out = GEN_BANDED;
    else return -1;
    return 0;
}
const char *gen_name(gen_kind g) {
    switch (g) {
    case GEN_UNIFORM: return "uniform";
    case GEN_POWERLAW: return "powerlaw";
    case GEN_BANDED: return "banded";
    }
    return "?";
}

/* exactly `len` distinct sorted columns out of K (Knuth's selection sampling, Algorithm S) */
static void fill_row_select(float *a, int K, int len, uint64_t *s) {
    int need = len;
    for (int k = 0; k < K && need > 0; k++) {
        if (u01(s) * (double)(K - k) < (double)need) { a[k] = nzval(s); need--; }
    }
}

/* band half-width w gives sum_i |[c_i - w, c_i + w] ∩ [0, K)| nonzeros, c_i = i*K/M */
static int64_t band_count(int M, int K, int w) {
    int64_t n = 0;
    for (int i = 0; i < M; i++) {
        const int64_t c = (int64_t)i * K / M;
        int64_t lo = c - w, hi = c + w;
        if (lo < 0) lo = 0;
        if (hi > K - 1) hi = K - 1;
        n += hi - lo + 1;
    }
    return n;
}

void gen_dense(float *A, int M, int K, double density, gen_kind g, uint64_t seed) {
    memset(A, 0, sizeof(float) * (size_t)M * K);
    if (density <= 0.0 || M <= 0 || K <= 0) return;
    if (density > 1.0) density = 1.0;
    const double target = density * (double)M * (double)K;
    switch (g) {
    case GEN_UNIFORM:
        for (int i = 0; i < M; i++) {
            uint64_t s = row_seed(seed, 1, i);
            float *a = A + (size_t)i * K;
            if (density >= 1.0) { for (int k = 0; k < K; k++) a[k] = nzval(&s); continue; }
            for (int k = 0; k < K; k++)
                if (u01(&s) < density) a[k] = nzval(&s);
        }
        break;
    case GEN_POWERLAW: {
        /* water-filling: find the scale x with sum_i min(K, x/(i+1)) = target */
        double lo = 0.0, hi = target * 64.0 + (double)K * M;
        for (int it = 0; it < 200; it++) {
            const double x = 0.5 * (lo + hi);
            double sum = 0.0;
            for (int i = 0; i < M; i++) { const double l = x / (i + 1.0); sum += l < K ? l : K; }
            if (sum < target) lo = x; else hi = x;
        }
        const double x = hi;
        for (int i = 0; i < M; i++) {
            uint64_t s = row_seed(seed, 2, i);
            double l = x / (i + 1.0);
            if (l > K) l = K;
            int len = (int)floor(l);
            if (u01(&s) < l - len) len++;          /* stochastic rounding keeps the expected nnz */
            if (len > K) len = K;
            fill_row_select(A + (size_t)i * K, K, len, &s);
        }
        break;
    }
    case GEN_BANDED: {
        int best = 0;
        int64_t bestd = INT64_MAX;
        int lo = 0, hi = K;                         /* band_count is monotone in w */
        while (lo <= hi) {
            const int w = lo + (hi - lo) / 2;
            const int64_t n = band_count(M, K, w);
            const int64_t d = llabs(n - (int64_t)llround(target));
            if (d < bestd || (d == bestd && w < best)) { bestd = d; best = w; }
            if ((double)n < target) lo = w + 1; else hi = w - 1;
        }
        for (int i = 0; i < M; i++) {
            uint64_t s = row_seed(seed, 3, i);
            const int64_t c = (int64_t)i * K / M;
            int64_t a0 = c - best, a1 = c + best;
            if (a0 < 0) a0 = 0;
            if (a1 > K - 1) a1 = K - 1;
            for (int64_t k = a0; k <= a1; k++) A[(size_t)i * K + k] = nzval(&s);
        }
        break;
    }
    }
}

/* ---------------------------------------------------------------- reference */
void gemm_ref_double(int M, int N, int K, const float *A, const float *B, double *Cref,
                     double *Cabs) {
    for (int i = 0; i < M; i++) {
        double *c = Cref + (size_t)i * N, *ca = Cabs + (size_t)i * N;
        for (int j = 0; j < N; j++) { c[j] = 0.0; ca[j] = 0.0; }
        for (int k = 0; k < K; k++) {
            const double a = A[(size_t)i * K + k];
            if (a == 0.0) continue;                 /* exact: 0*b contributes nothing (b finite) */
            const float *b = B + (size_t)k * N;
            for (int j = 0; j < N; j++) {
                const double p = a * (double)b[j];  /* exact in double (24x24 < 53 bits) */
                c[j] += p;
                ca[j] += fabs(p);
            }
        }
    }
}
