#define _GNU_SOURCE
#include "benchutil.h"
#include "common.h"

#include <linux/perf_event.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

const char *const pc_names[PC_N] = {"cycles", "instructions", "ref_cycles", "hitm", "llc_miss", "rfo"};

static int pe_open(uint32_t type, uint64_t config, int group_fd) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof a);
    a.size = sizeof a;
    a.type = type;
    a.config = config;
    a.disabled = (group_fd == -1);
    a.exclude_kernel = 1;
    a.exclude_hv = 1;
    a.read_format = PERF_FORMAT_GROUP | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
    return (int)syscall(SYS_perf_event_open, &a, 0, -1, group_fd, 0);
}

static void pc_open_ev(pc_group *g, int clears) {
    static const struct { uint32_t type; uint64_t cfg; } ev[PC_N] = {
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES},
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS},
        {PERF_TYPE_HARDWARE, PERF_COUNT_HW_REF_CPU_CYCLES},
        {PERF_TYPE_RAW, 0x04d2},   /* mem_load_l3_hit_retired.xsnp_hitm */
        {PERF_TYPE_RAW, 0x412e},   /* longest_lat_cache.miss */
        {PERF_TYPE_RAW, 0x04b0},   /* offcore_requests.demand_rfo */
    };
    memset(g, 0, sizeof *g);
    for (int i = 0; i < PC_N; i++) g->fd[i] = -1;
    for (int i = 0; i < PC_N; i++) {
        uint64_t cfg = (clears && i == PC_LLCMISS) ? 0x02c3 : ev[i].cfg;   /* machine_clears.memory_ordering */
        g->fd[i] = pe_open(ev[i].type, cfg, i ? g->fd[0] : -1);
        if (g->fd[i] < 0) { pc_close(g); return; }
    }
    g->ok = 1;
}
void pc_open(pc_group *g) { pc_open_ev(g, 0); }
void pc_open_clears(pc_group *g) { pc_open_ev(g, 1); }

void pc_start(pc_group *g) {
    if (!g->ok) return;
    ioctl(g->fd[0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
    ioctl(g->fd[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
}

void pc_resume(pc_group *g) {
    if (!g->ok) return;
    ioctl(g->fd[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
}

void pc_stop(pc_group *g) {
    if (!g->ok) return;
    ioctl(g->fd[0], PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
    uint64_t buf[3 + PC_N];
    if (read(g->fd[0], buf, sizeof buf) != (ssize_t)sizeof buf || buf[0] != PC_N) { g->ok = 0; return; }
    g->enabled = buf[1];
    g->running = buf[2];
    for (int i = 0; i < PC_N; i++) g->val[i] = buf[3 + i];
}

void pc_close(pc_group *g) {
    for (int i = PC_N - 1; i >= 0; i--)
        if (g->fd[i] >= 0) { close(g->fd[i]); g->fd[i] = -1; }
    /* g->ok and the values stay valid after close (read by the aggregating thread) */
}

void spin_barrier_init(spin_barrier *b, int n) {
    atomic_init(&b->count, 0);
    atomic_init(&b->sense, 0);
    b->n = n;
}

void spin_barrier_wait(spin_barrier *b, int *local_sense) {
    int s = !*local_sense;
    *local_sense = s;
    if (atomic_fetch_add_explicit(&b->count, 1, memory_order_acq_rel) == b->n - 1) {
        atomic_store_explicit(&b->count, 0, memory_order_relaxed);
        atomic_store_explicit(&b->sense, s, memory_order_release);
    } else {
        while (atomic_load_explicit(&b->sense, memory_order_acquire) != s)
            __builtin_ia32_pause();
    }
}

double tsc_hz_calibrate(void) {
    double t0 = acs_now_sec();
    uint64_t c0 = rdtscp_now();
    while (acs_now_sec() - t0 < 0.05) { }
    uint64_t c1 = rdtscp_now();
    double t1 = acs_now_sec();
    return (double)(c1 - c0) / (t1 - t0);
}

static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
double rdtscp_pair_overhead(void) {
    enum { N = 4001 };
    static uint64_t d[N];
    for (int i = 0; i < N; i++) {
        uint64_t a = rdtscp_now();
        uint64_t b = rdtscp_now();
        d[i] = b - a;
    }
    qsort(d, N, sizeof d[0], cmp_u64);
    return (double)d[N / 2];
}

int parse_cpulist(const char *s, int *out, int max) {
    int n = 0;
    const char *p = s;
    while (*p) {
        char *end;
        long a = strtol(p, &end, 10);
        if (end == p) return -1;
        long b = a;
        p = end;
        if (*p == '-') { p++; b = strtol(p, &end, 10); if (end == p) return -1; p = end; }
        for (long c = a; c <= b; c++) { if (n >= max) return -1; out[n++] = (int)c; }
        if (*p == ',') p++;
        else if (*p) return -1;
    }
    return n;
}
