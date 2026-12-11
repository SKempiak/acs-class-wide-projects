/*
 * scalar_kernels.c — the "scalar" variants.
 *
 * This translation unit is compiled with
 *     -O3 -march=native -fno-tree-vectorize -fno-tree-slp-vectorize
 * (see the Makefile), so the loops below stay scalar while everything else (FMA contraction,
 * unrolling, scheduling) is the same as for the SIMD unit. `make check-scalar` disassembles the
 * object and fails if any packed-single instruction (…ps on xmm/ymm) appears.
 */
#include "mm.h"

#include <omp.h>
#include <string.h>

void gemm_scalar(int M, int N, int K, const float *A, const float *B, float *C, int threads) {
#pragma omp parallel for num_threads(threads) schedule(static)
    for (int i = 0; i < M; i++) {
        float *c = C + (size_t)i * N;
        for (int j = 0; j < N; j++) c[j] = 0.0f;
        const float *a = A + (size_t)i * K;
        for (int k = 0; k < K; k++) {
            const float aik = a[k];
            const float *b = B + (size_t)k * N;
            for (int j = 0; j < N; j++) c[j] += aik * b[j];
        }
    }
}

void spmm_csr_scalar(const csr_t *A, const float *B, int N, float *C, int threads) {
    const int32_t *rp = A->row_ptr, *ci = A->col;
    const float *v = A->val;
#pragma omp parallel for num_threads(threads) schedule(runtime)
    for (int i = 0; i < A->M; i++) {
        float *c = C + (size_t)i * N;
        for (int j = 0; j < N; j++) c[j] = 0.0f;
        for (int32_t p = rp[i]; p < rp[i + 1]; p++) {
            const float a = v[p];
            const float *b = B + (size_t)ci[p] * N;
            for (int j = 0; j < N; j++) c[j] += a * b[j];
        }
    }
}

void spmm_csr_colB_scalar(const csr_t *A, const float *Bcm, int N, float *C, int threads) {
    const int32_t *rp = A->row_ptr, *ci = A->col;
    const float *v = A->val;
    const size_t K = (size_t)A->K;
#pragma omp parallel for num_threads(threads) schedule(runtime)
    for (int i = 0; i < A->M; i++) {
        float *c = C + (size_t)i * N;
        for (int j = 0; j < N; j++) {
            const float *bcol = Bcm + (size_t)j * K;
            float acc = 0.0f;
            for (int32_t p = rp[i]; p < rp[i + 1]; p++) acc += v[p] * bcol[ci[p]];
            c[j] = acc;
        }
    }
}
