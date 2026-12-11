/*
 * benchutil.h — small pieces shared by htbench and fsbench:
 *   - per-thread user-space perf counters (perf_event_open, perf_event_paranoid = 2 => ":u" only)
 *   - a sense-reversing spin barrier (no futex wake-up latency between timed phases)
 *   - rdtscp timing, TSC calibration and CPU-list parsing.
 */
#ifndef A4_BENCHUTIL_H
#define A4_BENCHUTIL_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

/* ---------------------------------------------------------------- perf counters
 * One group per thread, opened on the calling thread (pid 0, any CPU), user space only:
 *   0 cycles:u  1 instructions:u  2 ref-cycles:u (TSC rate while unhalted -> effective GHz)
 *   3 mem_load_l3_hit_retired.xsnp_hitm:u  (raw 0x04d2: loads served by a HITM snoop of another core)
 *   4 longest_lat_cache.miss:u             (raw 0x412e: demand requests that missed the L3)
 *   5 offcore_requests.demand_rfo:u        (raw 0x04b0: RFOs, including locked ops, sent off-core)
 * cycles/instructions/ref-cycles use the fixed counters, so the group needs 3 of the 4
 * general-purpose counters per logical CPU (the NMI watchdog does not take one of those). */
enum { PC_CYCLES, PC_INSTR, PC_REF, PC_HITM, PC_LLCMISS, PC_RFO, PC_N };
extern const char *const pc_names[PC_N];

typedef struct {
    int fd[PC_N];
    int ok;                  /* 1 if the whole group opened */
    uint64_t val[PC_N];
    uint64_t enabled, running;
} pc_group;

void pc_open(pc_group *g);   /* sets g->ok = 0 (and leaves fds closed) on any failure */
/* fsbench variant: slot PC_LLCMISS counts machine_clears.memory_ordering:u (raw 0x02c3) instead */
void pc_open_clears(pc_group *g);
void pc_start(pc_group *g);  /* reset + enable */
void pc_resume(pc_group *g); /* enable without reset (accumulate over several windows) */
void pc_stop(pc_group *g);   /* disable + read into val/enabled/running */
void pc_close(pc_group *g);

/* ---------------------------------------------------------------- spin barrier */
typedef struct {
    _Alignas(64) atomic_int count;
    _Alignas(64) atomic_int sense;
    int n;
} spin_barrier;
void spin_barrier_init(spin_barrier *b, int n);
/* local_sense: per-thread variable, initialised to 0 */
void spin_barrier_wait(spin_barrier *b, int *local_sense);

/* ---------------------------------------------------------------- timing */
static inline uint64_t rdtscp_now(void) {
    unsigned aux;
    return __builtin_ia32_rdtscp(&aux);
}
double tsc_hz_calibrate(void);          /* TSC ticks per second against CLOCK_MONOTONIC_RAW */
double rdtscp_pair_overhead(void);      /* median cycles of an empty rdtscp..rdtscp pair */

/* "1-8,11-18" or "1,2,3" -> array; returns count (<= max) or -1 */
int parse_cpulist(const char *s, int *out, int max);

static inline uint64_t splitmix64(uint64_t *s) {
    uint64_t z = (*s += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

#endif
