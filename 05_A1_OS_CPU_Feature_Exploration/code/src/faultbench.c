/*
 * faultbench — the cost side of transparent huge pages (Project A1).
 *
 * dense:  mmap + madvise(policy) a region, then write one byte per 4 KiB page in address order,
 *         timing EVERY touch with rdtscp. Reports total first-touch time, time per MiB, minor
 *         faults (getrusage), per-touch latency percentiles (a 2 MiB fault zeroes 512x more
 *         memory in one go, so its tail is the cost THP moves into a single access), the huge
 *         pages actually granted (AnonHugePages of the VMA) and the munmap time.
 * sparse: write one byte every --stride bytes and report the resident set: with 2 MiB pages a
 *         single byte makes 2 MiB resident (memory bloat).
 *
 *   faultbench --bytes 64m,1g --pages 4k,2m,default --stride 2m --reps 5 --cpu 2 --header
 *
 * Every (size, policy, mode) combination is run once per repetition, interleaved.
 */
#include "a1.h"

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static long minflt(void) { struct rusage r; getrusage(RUSAGE_SELF, &r); return r.ru_minflt; }

int main(int argc, char **argv) {
    char bytes_s[256] = "64m", pages_s[64] = "4k,2m", modes_s[64] = "dense,sparse";
    size_t stride = A1_HUGE;
    int reps = 5, cpu = 2, header = 0;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
#define OPT(name) (!strcmp(a, name) && v && (i++, 1))
        if (OPT("--bytes")) snprintf(bytes_s, sizeof bytes_s, "%s", v);
        else if (OPT("--pages")) snprintf(pages_s, sizeof pages_s, "%s", v);
        else if (OPT("--modes")) snprintf(modes_s, sizeof modes_s, "%s", v);
        else if (OPT("--stride")) stride = a1_parse_size(v);
        else if (OPT("--reps")) reps = atoi(v);
        else if (OPT("--cpu")) cpu = atoi(v);
        else if (!strcmp(a, "--header")) header = 1;
        else { fprintf(stderr, "usage: faultbench [--bytes l] [--pages l] [--modes dense,sparse] [--stride N] [--reps R] [--cpu C] [--header]\n"); return 2; }
#undef OPT
    }
    if (acs_pin_cpu(cpu) != 0) fprintf(stderr, "warning: could not pin to CPU %d\n", cpu);
    size_t sizes[16]; int pages[8], modes[2], ns = 0, np = 0, nm = 0;
    for (char *t = strtok(bytes_s, ","); t && ns < 16; t = strtok(NULL, ",")) sizes[ns++] = a1_parse_size(t);
    for (char *t = strtok(pages_s, ","); t && np < 8; t = strtok(NULL, ",")) pages[np++] = a1_parse_pages(t);
    for (char *t = strtok(modes_s, ","); t && nm < 2; t = strtok(NULL, ",")) modes[nm++] = !strcmp(t, "sparse");
    double ghz = a1_tsc_ghz();

    if (header)
        printf("rep,mode,bytes,pages,stride,touches,touch_s,ms_per_gib,minflt,faults_per_mib,"
               "lat_p50_us,lat_p99_us,lat_p999_us,lat_max_us,thp_kib,rss_kib,bloat,munmap_ms,cpu\n");
    int ncfg = ns * np * nm;
    for (int r = 0; r < reps; r++)
        for (int ii = 0; ii < ncfg; ii++) {
            int i = (r & 1) ? ncfg - 1 - ii : ii;
            size_t bytes = sizes[i / (np * nm)];
            int p = pages[(i / nm) % np], sparse = modes[i % nm];
            size_t step = sparse ? stride : 4096;
            a1_buf b = a1_alloc(bytes, p);
            size_t n = b.len / step;
            uint64_t *lat = sparse ? NULL : malloc(n * sizeof *lat);
            long f0 = minflt();
            double t0 = acs_now_sec();
            if (sparse) {
                for (size_t k = 0; k < n; k++) b.ptr[k * step] = 1;
            } else {
                for (size_t k = 0; k < n; k++) {
                    uint64_t c0 = a1_tsc();
                    b.ptr[k * step] = 1;
                    lat[k] = a1_tsc() - c0;
                }
            }
            double secs = acs_now_sec() - t0;
            long faults = minflt() - f0;
            long thp, rss;
            a1_vma_thp_kib(b.ptr, &thp, &rss);
            double p50 = NAN, p99 = NAN, p999 = NAN, mx = NAN;
            if (!sparse) {
                qsort(lat, n, sizeof *lat, cmp_u64);
                p50 = lat[n / 2] / ghz / 1e3; p99 = lat[(size_t)(n * 0.99)] / ghz / 1e3;
                p999 = lat[(size_t)(n * 0.999)] / ghz / 1e3; mx = lat[n - 1] / ghz / 1e3;
            }
            /* Bloat: resident bytes per byte the program actually needed (one 4 KiB page per touch). */
            double bloat = (double)rss / ((double)n * 4.0);
            double u0 = acs_now_sec();
            a1_free(&b);
            double um = (acs_now_sec() - u0) * 1e3;
            printf("%d,%s,%zu,%s,%zu,%zu,%.6f,%.3f,%ld,%.3f,%.4f,%.4f,%.4f,%.4f,%ld,%ld,%.3f,%.4f,%d\n",
                   r, sparse ? "sparse" : "dense", bytes, a1_page_names[p], step, n, secs,
                   secs * 1e3 / ((double)b.len / (1 << 30)), faults, faults / ((double)b.len / (1 << 20)),
                   p50, p99, p999, mx, thp, rss, bloat, um, sched_getcpu());
            fflush(stdout);
            free(lat);
        }
    return 0;
}
