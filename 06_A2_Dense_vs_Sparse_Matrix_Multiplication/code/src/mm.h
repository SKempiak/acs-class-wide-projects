/*
 * mm.h — dense GEMM and CSR-SpMM kernels, CSR utilities and generators (Project A2).
 *
 * Conventions
 *   - float32 everywhere (see report: halves the bytes per element and doubles the SIMD lanes,
 *     which is what both the dense and the sparse kernels are limited by; the double-precision
 *     reference in ref.c is used only for validation).
 *   - Dense matrices are row-major and contiguous: A is M x K (lda = K), B is K x N (ldb = N),
 *     C is M x N (ldc = N). The only exception is the column-major B of the *_colB kernels
 *     (B[k + j*K]), which exists to measure the layout effect.
 *   - Every kernel computes C = A * B (it overwrites C; C need not be zeroed by the caller).
 *   - Threading: every kernel runs an OpenMP parallel region with `threads` threads; each thread
 *     writes a disjoint set of rows of C, so no two threads ever write the same element
 *     (race-free by construction; see the report's Implementation section).
 *     CSR kernels use schedule(runtime): call mm_set_schedule() first.
 *   - All buffers come from mm_alloc() (64-byte aligned).
 */
#ifndef A2_MM_H
#define A2_MM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------------------------------------------------- memory */
void *mm_alloc(size_t bytes);   /* 64-byte aligned, aborts on failure */
void  mm_free(void *p);

/* ---------------------------------------------------------------- CSR */
typedef struct {
    int      M, K;       /* rows, columns */
    int32_t  nnz;
    int32_t *row_ptr;    /* M+1 entries */
    int32_t *col;        /* nnz entries, sorted ascending within each row */
    float   *val;        /* nnz entries */
} csr_t;

void csr_free(csr_t *a);
/* Dense (row-major M x K) -> CSR, two passes (count, then fill), parallel over rows with
 * `threads` threads. Exact: the CSR holds every element != 0.0f. Returns 0 on success. */
int  csr_from_dense(csr_t *out, const float *A, int M, int K, int threads);
/* CSR -> dense (row-major), used by the tests for the round-trip check. */
void csr_to_dense(const csr_t *a, float *A);
/* Structural validator: row_ptr[0]==0, monotone, row_ptr[M]==nnz, 0<=col<K, strictly
 * increasing columns within a row, all values finite. Returns 0 if valid, otherwise a
 * negative code and (if msg != NULL) a short reason. */
int  csr_validate(const csr_t *a, const char **msg);

/* ---------------------------------------------------------------- generators */
/* All generators fill a dense row-major M x K matrix (zeros + nonzeros uniform in [-1,1),
 * never exactly 0) deterministically from `seed`.
 *   GEN_UNIFORM  : each element nonzero independently with probability `density`
 *   GEN_POWERLAW : row lengths follow a Zipf law (row r ~ 1/(r+1)^alpha, alpha = 1), scaled
 *                  to the requested density and capped at K; rows are in decreasing-length
 *                  order (a degree-sorted matrix); columns uniform without replacement
 *   GEN_BANDED   : a dense diagonal band of the half-width that gives the requested density
 *                  (rectangular matrices follow the scaled diagonal j ~ i*K/M) */
typedef enum { GEN_UNIFORM = 0, GEN_POWERLAW = 1, GEN_BANDED = 2 } gen_kind;
int  gen_parse(const char *s, gen_kind *out);
const char *gen_name(gen_kind g);
void gen_dense(float *A, int M, int K, double density, gen_kind g, uint64_t seed);
/* Dense matrix with all elements uniform in [-1,1) (the B operand). */
void gen_full(float *B, size_t n, uint64_t seed);

/* ---------------------------------------------------------------- dense GEMM */
typedef struct { int mc, kc, nc; } tile_cfg;      /* cache blocking for gemm_tiled */
#define TILE_DEFAULT_MC 96
#define TILE_DEFAULT_KC 256
#define TILE_DEFAULT_NC 4096
#define GEMM_MR 6
#define GEMM_NR 16

/* naive i-k-j, compiled without auto-vectorization (scalar_kernels.c) */
void gemm_scalar(int M, int N, int K, const float *A, const float *B, float *C, int threads);
/* same i-k-j loop with AVX2 FMA intrinsics across N (simd_kernels.c) */
void gemm_simd(int M, int N, int K, const float *A, const float *B, float *C, int threads);
/* packed, cache-blocked GEMM with a 6x16 AVX2 FMA register micro-kernel (simd_kernels.c) */
void gemm_tiled(int M, int N, int K, const float *A, const float *B, float *C, int threads,
                const tile_cfg *cfg);

/* ---------------------------------------------------------------- CSR-SpMM */
/* schedule for the row loop of every CSR kernel: dynamic != 0 -> schedule(dynamic, chunk),
 * otherwise schedule(static) (contiguous blocks of rows, chunk ignored) */
void mm_set_schedule(int dynamic, int chunk);

/* C[i,:] = sum_p val[p] * B[col[p],:]   (row-major B, K x N) */
void spmm_csr_scalar(const csr_t *A, const float *B, int N, float *C, int threads);
/* AVX2 FMA across N. tile = width (in columns, multiple of 8, <= 64) of the C-row tile kept in
 * registers while the row's nonzeros are streamed; tile <= 0 means "full": no register tile,
 * each nonzero updates the whole C row in L1 (load-FMA-store). */
void spmm_csr_simd(const csr_t *A, const float *B, int N, float *C, int threads, int tile);
/* column-major B (B[k + j*K]): the inner-product formulation C[i,j] = sum_p val[p]*B[col[p], j]
 * — the "AI-plausible" layout pitfall. scalar, and AVX2 with _mm256_i32gather_ps over nonzeros */
void spmm_csr_colB_scalar(const csr_t *A, const float *Bcm, int N, float *C, int threads);
void spmm_csr_colB_simd(const csr_t *A, const float *Bcm, int N, float *C, int threads);

/* ---------------------------------------------------------------- reference (ref.c) */
/* double-accumulated triple loop: Cref[i,j] = sum_k A[i,k]*B[k,j] and
 * Cabs[i,j] = sum_k |A[i,k]*B[k,j]| (for the rounding-error bound). Single-threaded. */
void gemm_ref_double(int M, int N, int K, const float *A, const float *B, double *Cref,
                     double *Cabs);

#ifdef __cplusplus
}
#endif
#endif /* A2_MM_H */
