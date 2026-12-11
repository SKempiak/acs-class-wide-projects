/*
 * pmu.h — minimal perf_event_open wrapper for user-space (:u) counters of the calling thread.
 *
 * perf_event_paranoid = 2 on the test host, so only exclude_kernel=1 counters on our own
 * process are allowed. The counters follow only the thread that opened them (no inherit): in
 * multi-threaded runs they describe the OpenMP master thread (thread 0), which does an equal
 * share of the work. At most 4 events per group (the NMI watchdog holds one counter).
 */
#ifndef A2_PMU_H
#define A2_PMU_H
#include <stdint.h>

#define PMU_MAX 4
typedef struct {
    int fd[PMU_MAX];
    int n;          /* events opened (0 if unavailable) */
} pmu_t;

/* set: "none"    -> no counters (used when perf stat runs around the process)
 *      "cycles"  -> cycles:u
 *      "llc"     -> cycles:u, instructions:u, cache-references:u, cache-misses:u
 *                   (on Intel the latter two are LONGEST_LAT_CACHE.REFERENCE / .MISS)
 * returns the number of events opened (0 on failure; the caller reports NA). */
int  pmu_open(pmu_t *p, const char *set);
void pmu_start(pmu_t *p);
/* stops and reads; out[i] = count of event i (NA -> UINT64_MAX) */
void pmu_stop(pmu_t *p, uint64_t out[PMU_MAX]);
void pmu_close(pmu_t *p);
#endif
