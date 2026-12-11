/*
 * simd_kernels.c — AVX2 + FMA variants (compiled -O3 -march=native).
 *
 * Explicit intrinsics are used instead of relying on auto-vectorization so that the SIMD
 * variant is exactly the scalar loop with 8 lanes (same loop order, same traffic), the tail
 * handling is visible (masked loads/stores, no scalar epilogue), and the register blocking of
 * the micro-kernel / SpMM tile is guaranteed rather than left to the vectorizer's heuristics.
 */
#include "mm.h"

#include <immintrin.h>
#include <omp.h>
#include <string.h>

/* mask for the n (0..8) leading lanes */
static const int32_t mask_src[16] = {-1, -1, -1, -1, -1, -1, -1, -1, 0, 0, 0, 0, 0, 0, 0, 0};
static inline __m256i lane_mask(int n) { return _mm256_loadu_si256((const __m256i *)(mask_src + 8 - n)); }

static inline int imin(int a, int b) { return a < b ? a : b; }

/* ================================================================== naive SIMD i-k-j */
void gemm_simd(int M, int N, int K, const float *A, const float *B, float *C, int threads) {
    const int n8 = N & ~7, rem = N - n8;
    const __m256i tm = lane_mask(rem);
#pragma omp parallel for num_threads(threads) schedule(static)
    for (int i = 0; i < M; i++) {
        float *c = C + (size_t)i * N;
        memset(c, 0, sizeof(float) * (size_t)N);
        const float *a = A + (size_t)i * K;
        for (int k = 0; k < K; k++) {
            const __m256 av = _mm256_set1_ps(a[k]);
            const float *b = B + (size_t)k * N;
            int j = 0;
            for (; j < n8; j += 8)
                _mm256_storeu_ps(c + j, _mm256_fmadd_ps(av, _mm256_loadu_ps(b + j), _mm256_loadu_ps(c + j)));
            if (rem) {
                __m256 cv = _mm256_maskload_ps(c + j, tm);
                cv = _mm256_fmadd_ps(av, _mm256_maskload_ps(b + j, tm), cv);
                _mm256_maskstore_ps(c + j, tm, cv);
            }
        }
    }
}

/* ================================================================== tiled (packed) GEMM */
#define MR GEMM_MR
#define NR GEMM_NR

/* Pack the kb x nb block of B starting at (pc, jc) into NR-wide column panels:
 * panel q holds B[pc+p][jc+q*NR+j] at Bp[q*kb*NR + p*NR + j], zero-padded past nb. */
static void pack_B_panel(int q, int kb, int nb, const float *B, int N, int pc, int jc, float *Bp) {
    float *dst = Bp + (size_t)q * kb * NR;
    const int j0 = q * NR, w = imin(NR, nb - j0);
    const float *src = B + (size_t)pc * N + jc + j0;
    if (w == NR) {
        for (int p = 0; p < kb; p++) {
            _mm256_store_ps(dst + p * NR, _mm256_loadu_ps(src + (size_t)p * N));
            _mm256_store_ps(dst + p * NR + 8, _mm256_loadu_ps(src + (size_t)p * N + 8));
        }
    } else {
        for (int p = 0; p < kb; p++)
            for (int j = 0; j < NR; j++) dst[p * NR + j] = j < w ? src[(size_t)p * N + j] : 0.0f;
    }
}

/* Pack the mb x kb block of A starting at (ic, pc) into MR-tall row panels:
 * panel q holds A[ic+q*MR+r][pc+p] at Ap[q*MR*kb + p*MR + r], zero-padded past mb. */
static void pack_A(int mb, int kb, const float *A, int K, int ic, int pc, float *Ap) {
    for (int q = 0; q * MR < mb; q++) {
        float *dst = Ap + (size_t)q * MR * kb;
        const int r0 = q * MR, h = imin(MR, mb - r0);
        const float *src = A + (size_t)(ic + r0) * K + pc;
        for (int r = 0; r < MR; r++) {
            if (r < h) {
                const float *s = src + (size_t)r * K;
                for (int p = 0; p < kb; p++) dst[p * MR + r] = s[p];
            } else {
                for (int p = 0; p < kb; p++) dst[p * MR + r] = 0.0f;
            }
        }
    }
}

/* C[0:mr, 0:nr] += Ap(MR x kb) * Bp(kb x NR); 12 ymm accumulators. */
static inline void micro_6x16(int kb, const float *restrict Ap, const float *restrict Bp, float *C,
                              int ldc, int mr, int nr) {
    __m256 c00 = _mm256_setzero_ps(), c01 = _mm256_setzero_ps();
    __m256 c10 = _mm256_setzero_ps(), c11 = _mm256_setzero_ps();
    __m256 c20 = _mm256_setzero_ps(), c21 = _mm256_setzero_ps();
    __m256 c30 = _mm256_setzero_ps(), c31 = _mm256_setzero_ps();
    __m256 c40 = _mm256_setzero_ps(), c41 = _mm256_setzero_ps();
    __m256 c50 = _mm256_setzero_ps(), c51 = _mm256_setzero_ps();
#pragma GCC unroll 4
    for (int p = 0; p < kb; p++) {
        const __m256 b0 = _mm256_load_ps(Bp), b1 = _mm256_load_ps(Bp + 8);
        __m256 a;
        a = _mm256_broadcast_ss(Ap + 0); c00 = _mm256_fmadd_ps(a, b0, c00); c01 = _mm256_fmadd_ps(a, b1, c01);
        a = _mm256_broadcast_ss(Ap + 1); c10 = _mm256_fmadd_ps(a, b0, c10); c11 = _mm256_fmadd_ps(a, b1, c11);
        a = _mm256_broadcast_ss(Ap + 2); c20 = _mm256_fmadd_ps(a, b0, c20); c21 = _mm256_fmadd_ps(a, b1, c21);
        a = _mm256_broadcast_ss(Ap + 3); c30 = _mm256_fmadd_ps(a, b0, c30); c31 = _mm256_fmadd_ps(a, b1, c31);
        a = _mm256_broadcast_ss(Ap + 4); c40 = _mm256_fmadd_ps(a, b0, c40); c41 = _mm256_fmadd_ps(a, b1, c41);
        a = _mm256_broadcast_ss(Ap + 5); c50 = _mm256_fmadd_ps(a, b0, c50); c51 = _mm256_fmadd_ps(a, b1, c51);
        Ap += MR;
        Bp += NR;
    }
    if (mr == MR && nr == NR) {
#define UPD(r, x0, x1)                                                                       \
    do {                                                                                     \
        float *cr = C + (size_t)(r) * ldc;                                                   \
        _mm256_storeu_ps(cr, _mm256_add_ps(_mm256_loadu_ps(cr), x0));                        \
        _mm256_storeu_ps(cr + 8, _mm256_add_ps(_mm256_loadu_ps(cr + 8), x1));                \
    } while (0)
        UPD(0, c00, c01); UPD(1, c10, c11); UPD(2, c20, c21);
        UPD(3, c30, c31); UPD(4, c40, c41); UPD(5, c50, c51);
#undef UPD
    } else {
        float t[MR * NR] __attribute__((aligned(32)));
        _mm256_store_ps(t + 0 * NR, c00); _mm256_store_ps(t + 0 * NR + 8, c01);
        _mm256_store_ps(t + 1 * NR, c10); _mm256_store_ps(t + 1 * NR + 8, c11);
        _mm256_store_ps(t + 2 * NR, c20); _mm256_store_ps(t + 2 * NR + 8, c21);
        _mm256_store_ps(t + 3 * NR, c30); _mm256_store_ps(t + 3 * NR + 8, c31);
        _mm256_store_ps(t + 4 * NR, c40); _mm256_store_ps(t + 4 * NR + 8, c41);
        _mm256_store_ps(t + 5 * NR, c50); _mm256_store_ps(t + 5 * NR + 8, c51);
        for (int r = 0; r < mr; r++)
            for (int j = 0; j < nr; j++) C[(size_t)r * ldc + j] += t[r * NR + j];
    }
}

void gemm_tiled(int M, int N, int K, const float *A, const float *B, float *C, int threads,
                const tile_cfg *cfg) {
    int mc = cfg && cfg->mc > 0 ? cfg->mc : TILE_DEFAULT_MC;
    int kc = cfg && cfg->kc > 0 ? cfg->kc : TILE_DEFAULT_KC;
    int nc = cfg && cfg->nc > 0 ? cfg->nc : TILE_DEFAULT_NC;
    mc = (mc + MR - 1) / MR * MR;   /* whole micro-panels */
    nc = (nc + NR - 1) / NR * NR;
    if (kc > K && K > 0) kc = K;
    if (nc > (N + NR - 1) / NR * NR) nc = (N + NR - 1) / NR * NR;
    if (M <= 0 || N <= 0) return;
    if (K <= 0) { memset(C, 0, sizeof(float) * (size_t)M * N); return; }

    float *Bp = mm_alloc(sizeof(float) * (size_t)kc * nc);   /* shared packed B block */
#pragma omp parallel num_threads(threads)
    {
        const int t = omp_get_thread_num(), T = omp_get_num_threads();
        /* thread t owns the rows [r0, r1) of C: a contiguous block of whole MR-row groups */
        const int ngroups = (M + MR - 1) / MR;
        const int g0 = (int)((long)ngroups * t / T), g1 = (int)((long)ngroups * (t + 1) / T);
        const int r0 = g0 * MR, r1 = imin(M, g1 * MR);
        float *Ap = mm_alloc(sizeof(float) * (size_t)mc * kc);
        if (r1 > r0) memset(C + (size_t)r0 * N, 0, sizeof(float) * (size_t)(r1 - r0) * N);

        for (int jc = 0; jc < N; jc += nc) {
            const int nb = imin(nc, N - jc), npan = (nb + NR - 1) / NR;
            for (int pc = 0; pc < K; pc += kc) {
                const int kb = imin(kc, K - pc);
#pragma omp barrier
                /* every thread has finished with the previous Bp block */
#pragma omp for schedule(static)
                for (int q = 0; q < npan; q++) pack_B_panel(q, kb, nb, B, N, pc, jc, Bp);
                /* implicit barrier: Bp is complete before anyone reads it */
                for (int ic = r0; ic < r1; ic += mc) {
                    const int mb = imin(mc, r1 - ic);
                    pack_A(mb, kb, A, K, ic, pc, Ap);
                    for (int jr = 0; jr < nb; jr += NR)
                        for (int ir = 0; ir < mb; ir += MR)
                            micro_6x16(kb, Ap + (size_t)ir * kb, Bp + (size_t)jr * kb,
                                       C + (size_t)(ic + ir) * N + jc + jr, N, imin(MR, mb - ir),
                                       imin(NR, nb - jr));
                }
            }
        }
        mm_free(Ap);
    }
    mm_free(Bp);
}

/* ================================================================== CSR-SpMM, row-major B */
/* One C-row tile of NV vectors (8*NV columns) accumulated in registers over the row's
 * nonzeros, then stored once. GCC fully unrolls the q-loops (NV is a constant). */
#define DEFINE_ROW_TILE(NV)                                                                       \
    static inline void row_tile_##NV(const int32_t *restrict ci, const float *restrict v,      \
                                     int32_t p0, int32_t p1, const float *Bj, size_t N,        \
                                     float *c) {                                               \
        __m256 acc[NV];                                                                        \
        _Pragma("GCC unroll 8") for (int q = 0; q < NV; q++) acc[q] = _mm256_setzero_ps();     \
        for (int32_t p = p0; p < p1; p++) {                                                    \
            const __m256 a = _mm256_broadcast_ss(v + p);                                       \
            const float *b = Bj + (size_t)ci[p] * N;                                           \
            _Pragma("GCC unroll 8") for (int q = 0; q < NV; q++)                               \
                acc[q] = _mm256_fmadd_ps(a, _mm256_loadu_ps(b + 8 * q), acc[q]);               \
        }                                                                                      \
        _Pragma("GCC unroll 8") for (int q = 0; q < NV; q++) _mm256_storeu_ps(c + 8 * q, acc[q]); \
    }
DEFINE_ROW_TILE(1)
DEFINE_ROW_TILE(2)
DEFINE_ROW_TILE(4)
DEFINE_ROW_TILE(8)

static inline void row_tile_masked(const int32_t *restrict ci, const float *restrict v, int32_t p0,
                                   int32_t p1, const float *Bj, size_t N, float *c, __m256i m) {
    __m256 acc = _mm256_setzero_ps();
    for (int32_t p = p0; p < p1; p++)
        acc = _mm256_fmadd_ps(_mm256_broadcast_ss(v + p),
                              _mm256_maskload_ps(Bj + (size_t)ci[p] * N, m), acc);
    _mm256_maskstore_ps(c, m, acc);
}

/* full-row variant: C row lives in L1, each nonzero does load-FMA-store over all of N */
static inline void row_full(const int32_t *restrict ci, const float *restrict v, int32_t p0,
                            int32_t p1, const float *B, int N, float *c, __m256i tm) {
    const int n32 = N & ~31, n8 = N & ~7;
    memset(c, 0, sizeof(float) * (size_t)N);
    for (int32_t p = p0; p < p1; p++) {
        const __m256 a = _mm256_broadcast_ss(v + p);
        const float *b = B + (size_t)ci[p] * N;
        int j = 0;
        for (; j < n32; j += 32) {
            __m256 x0 = _mm256_fmadd_ps(a, _mm256_loadu_ps(b + j), _mm256_loadu_ps(c + j));
            __m256 x1 = _mm256_fmadd_ps(a, _mm256_loadu_ps(b + j + 8), _mm256_loadu_ps(c + j + 8));
            __m256 x2 = _mm256_fmadd_ps(a, _mm256_loadu_ps(b + j + 16), _mm256_loadu_ps(c + j + 16));
            __m256 x3 = _mm256_fmadd_ps(a, _mm256_loadu_ps(b + j + 24), _mm256_loadu_ps(c + j + 24));
            _mm256_storeu_ps(c + j, x0);
            _mm256_storeu_ps(c + j + 8, x1);
            _mm256_storeu_ps(c + j + 16, x2);
            _mm256_storeu_ps(c + j + 24, x3);
        }
        for (; j < n8; j += 8)
            _mm256_storeu_ps(c + j, _mm256_fmadd_ps(a, _mm256_loadu_ps(b + j), _mm256_loadu_ps(c + j)));
        if (j < N)
            _mm256_maskstore_ps(c + j, tm,
                                _mm256_fmadd_ps(a, _mm256_maskload_ps(b + j, tm), _mm256_maskload_ps(c + j, tm)));
    }
}

void spmm_csr_simd(const csr_t *A, const float *B, int N, float *C, int threads, int tile) {
    const int32_t *rp = A->row_ptr, *ci = A->col;
    const float *v = A->val;
    const __m256i tm = lane_mask(N & 7);
    int nv = tile <= 0 ? 0 : tile / 8;
    if (nv >= 8) nv = 8; else if (nv >= 4) nv = 4; else if (nv >= 2) nv = 2; else if (nv >= 1) nv = 1;
    const int tw = nv * 8;
#pragma omp parallel for num_threads(threads) schedule(runtime)
    for (int i = 0; i < A->M; i++) {
        float *c = C + (size_t)i * N;
        const int32_t p0 = rp[i], p1 = rp[i + 1];
        if (nv == 0) { row_full(ci, v, p0, p1, B, N, c, tm); continue; }
        int j = 0;
        switch (nv) {
        case 8: for (; j + tw <= N; j += tw) row_tile_8(ci, v, p0, p1, B + j, (size_t)N, c + j); break;
        case 4: for (; j + tw <= N; j += tw) row_tile_4(ci, v, p0, p1, B + j, (size_t)N, c + j); break;
        case 2: for (; j + tw <= N; j += tw) row_tile_2(ci, v, p0, p1, B + j, (size_t)N, c + j); break;
        default: break;
        }
        for (; j + 8 <= N; j += 8) row_tile_1(ci, v, p0, p1, B + j, (size_t)N, c + j);
        if (j < N) row_tile_masked(ci, v, p0, p1, B + j, (size_t)N, c + j, tm);
    }
}

/* ================================================================== CSR-SpMM, column-major B */
/* Inner-product form with AVX2 gathers over 8 nonzeros at a time: looks "vectorized and
 * write-once", but every (i, j) pair touches a fresh set of B cache lines. */
static inline float hsum256(__m256 x) {
    __m128 s = _mm_add_ps(_mm256_castps256_ps128(x), _mm256_extractf128_ps(x, 1));
    s = _mm_add_ps(s, _mm_movehl_ps(s, s));
    s = _mm_add_ss(s, _mm_movehdup_ps(s));
    return _mm_cvtss_f32(s);
}

void spmm_csr_colB_simd(const csr_t *A, const float *Bcm, int N, float *C, int threads) {
    const int32_t *rp = A->row_ptr, *ci = A->col;
    const float *v = A->val;
    const size_t K = (size_t)A->K;
#pragma omp parallel for num_threads(threads) schedule(runtime)
    for (int i = 0; i < A->M; i++) {
        float *c = C + (size_t)i * N;
        const int32_t p0 = rp[i], p1 = rp[i + 1];
        const int32_t n8 = p0 + ((p1 - p0) & ~7);
        const __m256i tm = lane_mask((p1 - p0) & 7);
        for (int j = 0; j < N; j++) {
            const float *bcol = Bcm + (size_t)j * K;
            __m256 acc = _mm256_setzero_ps();
            int32_t p = p0;
            for (; p < n8; p += 8) {
                const __m256i idx = _mm256_loadu_si256((const __m256i *)(ci + p));
                acc = _mm256_fmadd_ps(_mm256_loadu_ps(v + p), _mm256_i32gather_ps(bcol, idx, 4), acc);
            }
            if (p < p1) {
                const __m256i idx = _mm256_maskload_epi32(ci + p, tm);
                const __m256 g = _mm256_mask_i32gather_ps(_mm256_setzero_ps(), bcol, idx,
                                                          _mm256_castsi256_ps(tm), 4);
                acc = _mm256_fmadd_ps(_mm256_maskload_ps(v + p, tm), g, acc);
            }
            c[j] = hsum256(acc);
        }
    }
}
