#define _GNU_SOURCE
#include "pmu.h"

#include <linux/perf_event.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>

static int open_one(uint64_t config, int group) {
    struct perf_event_attr a;
    memset(&a, 0, sizeof(a));
    a.size = sizeof(a);
    a.type = PERF_TYPE_HARDWARE;
    a.config = config;
    a.disabled = group < 0;     /* leader starts disabled; members follow the leader */
    a.exclude_kernel = 1;
    a.exclude_hv = 1;
    a.read_format = PERF_FORMAT_GROUP;
    return (int)syscall(SYS_perf_event_open, &a, 0, -1, group, 0);
}

int pmu_open(pmu_t *p, const char *set) {
    memset(p, 0, sizeof(*p));
    for (int i = 0; i < PMU_MAX; i++) p->fd[i] = -1;
    uint64_t ev[PMU_MAX];
    int n = 0;
    if (set && !strcmp(set, "none")) return 0;   /* leave all counters to an external perf stat */
    ev[n++] = PERF_COUNT_HW_CPU_CYCLES;
    if (set && !strcmp(set, "llc")) {
        ev[n++] = PERF_COUNT_HW_INSTRUCTIONS;
        ev[n++] = PERF_COUNT_HW_CACHE_REFERENCES;
        ev[n++] = PERF_COUNT_HW_CACHE_MISSES;
    }
    for (int i = 0; i < n; i++) {
        p->fd[i] = open_one(ev[i], i == 0 ? -1 : p->fd[0]);
        if (p->fd[i] < 0) { pmu_close(p); return 0; }
    }
    p->n = n;
    return n;
}

void pmu_start(pmu_t *p) {
    if (p->n <= 0) return;
    ioctl(p->fd[0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
    ioctl(p->fd[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
}

void pmu_stop(pmu_t *p, uint64_t out[PMU_MAX]) {
    for (int i = 0; i < PMU_MAX; i++) out[i] = UINT64_MAX;
    if (p->n <= 0) return;
    ioctl(p->fd[0], PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
    uint64_t buf[1 + PMU_MAX];
    if (read(p->fd[0], buf, sizeof(uint64_t) * (1 + (size_t)p->n)) > 0)
        for (int i = 0; i < p->n && i < (int)buf[0]; i++) out[i] = buf[1 + i];
}

void pmu_close(pmu_t *p) {
    for (int i = 0; i < PMU_MAX; i++)
        if (p->fd[i] >= 0) { close(p->fd[i]); p->fd[i] = -1; }
    p->n = 0;
}
