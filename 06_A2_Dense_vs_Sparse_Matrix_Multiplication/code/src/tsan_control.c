/*
 * tsan_control.c — a trivially race-free OpenMP program used as a control for ThreadSanitizer.
 *
 * Each thread writes its own elements inside a parallel-for; the master thread reads them only
 * after the region's implicit barrier/join. Any TSan report here is a false positive caused by
 * the uninstrumented libgomp (its futex-based barrier is invisible to TSan), which tells us how
 * to read TSan reports on the real kernels (scripts/validate.sh).
 */
#include <stdio.h>
#include <stdlib.h>

int main(void) {
    enum { N = 4096 };
    float *a = malloc(sizeof(float) * N);
    double s = 0;
    for (int rep = 0; rep < 3; rep++) {
#pragma omp parallel for num_threads(2) schedule(static)
        for (int i = 0; i < N; i++) a[i] = (float)(i + rep);
        for (int i = 0; i < N; i++) s += a[i];      /* after the join: ordered, no race */
    }
    printf("control sum %.0f\n", s);
    free(a);
    return 0;
}
