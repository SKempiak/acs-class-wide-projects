/*
 * stolenprobe — where does the "missing" wall time go? (Project A1 methodology diagnostic)
 *
 * Two threads spin (dependent integer adds, no memory) pinned to two DIFFERENT physical cores
 * (--cpu, --cpu2) over common windows of --ms milliseconds. Per window and thread it records:
 *   run_frac  = ref-cycles:u / (wall x TSC rate): share of wall time spent running user code
 *   core_ghz  = cycles:u / ref-cycles:u x TSC rate: the actual clock while running
 *   utime/stime (getrusage RUSAGE_THREAD) as a share of wall time: what the OS charged
 *   irqs      = interrupts delivered to that CPU during the window (/proc/interrupts)
 *   gpe       = ACPI GPE events during the window
 * If run_frac < 1 while utime/wall ~ 1 and irqs are few, the time was taken from user code without
 * the kernel noticing (firmware / SMM); if stime or irqs account for it, it is kernel work.
 * Windows alternate between GPE-burst-synchronised starts and free-running starts.
 */
#include "a1.h"

static long cpu_irqs(int cpu) {
    FILE *f = fopen("/proc/interrupts", "r");
    if (!f) return -1;
    char line[4096];
    long total = 0;
    int ncpu = 0;
    if (fgets(line, sizeof line, f))
        for (char *p = line; *p; p++) if (p[0] == 'C' && p[1] == 'P' && p[2] == 'U') ncpu++;
    while (fgets(line, sizeof line, f)) {
        char *p = strchr(line, ':');
        if (!p) continue;
        p++;
        for (int c = 0; c < ncpu; c++) {
            char *e;
            long v = strtol(p, &e, 10);
            if (e == p) break;
            if (c == cpu) total += v;
            p = e;
        }
    }
    fclose(f);
    return total;
}

typedef struct {
    int cpu; double t_start, t_end; atomic_int *ready;
    double run_frac, core_ghz, ufrac, sfrac, wall; long irq0, irq1; double tsc;
} pth;

static void *worker(void *vp) {
    pth *t = vp;
    acs_pin_cpu(t->cpu);
    a1_ctr c;
    a1_ctr_open(&c, a1_parse_evset("cache"));   /* group gives cycles; ref-cycles separate */
    a1_state st;
    a1_state_init(&st, K_SPIN, NULL, 0, 1);
    atomic_fetch_add(t->ready, 1);
    while (atomic_load(t->ready) < 2) { }
    while (acs_now_sec() < t->t_start) { }
    struct rusage r0, r1;
    t->irq0 = cpu_irqs(t->cpu);
    getrusage(RUSAGE_THREAD, &r0);
    a1_ctr_start(&c);
    double t0 = acs_now_sec(), now = t0;
    while (now < t->t_end) { a1_run_chunk(&st, 100000); now = acs_now_sec(); }
    double v[A1_GRP], cov, ref;
    a1_ctr_stop(&c, v, &cov, &ref);
    getrusage(RUSAGE_THREAD, &r1);
    t->irq1 = cpu_irqs(t->cpu);
    double w = now - t0;
    t->wall = w;
    t->run_frac = ref / (w * t->tsc * 1e9);
    t->core_ghz = v[0] / ref * t->tsc;
    t->ufrac = ((r1.ru_utime.tv_sec - r0.ru_utime.tv_sec) + 1e-6 * (r1.ru_utime.tv_usec - r0.ru_utime.tv_usec)) / w;
    t->sfrac = ((r1.ru_stime.tv_sec - r0.ru_stime.tv_sec) + 1e-6 * (r1.ru_stime.tv_usec - r0.ru_stime.tv_usec)) / w;
    a1_state_result(&st);
    a1_ctr_close(&c);
    return NULL;
}

int main(int argc, char **argv) {
    int cpu = 2, cpu2 = 3, n = 40, header = 0;
    double ms = 200;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *v = i + 1 < argc ? argv[i + 1] : NULL;
        if (!strcmp(a, "--cpu") && v) cpu = atoi(argv[++i]);
        else if (!strcmp(a, "--cpu2") && v) cpu2 = atoi(argv[++i]);
        else if (!strcmp(a, "--windows") && v) n = atoi(argv[++i]);
        else if (!strcmp(a, "--ms") && v) ms = atof(argv[++i]);
        else if (!strcmp(a, "--header")) header = 1;
        else { fprintf(stderr, "usage: stolenprobe [--cpu 2] [--cpu2 3] [--windows 40] [--ms 200] [--header]\n"); return 2; }
    }
    double tsc = a1_tsc_ghz();
    if (header)
        printf("window,sync,gpe,cpu,run_frac,core_ghz,utime_frac,stime_frac,irqs,cpu2,run_frac2,core_ghz2,utime_frac2,stime_frac2,irqs2,tsc_ghz\n");
    for (int w = 0; w < n; w++) {
        int sync = (w & 1) == 0;
        a1_gpe_enabled = sync;
        a1_gpe_sync();
        a1_gpe_enabled = 1;
        long g0 = a1_gpe_count();
        atomic_int ready;
        atomic_init(&ready, 0);
        double now = acs_now_sec();
        pth t[2] = {{.cpu = cpu, .ready = &ready, .tsc = tsc}, {.cpu = cpu2, .ready = &ready, .tsc = tsc}};
        for (int i = 0; i < 2; i++) { t[i].t_start = now + 0.02; t[i].t_end = now + 0.02 + ms / 1e3; }
        pthread_t tid[2];
        for (int i = 0; i < 2; i++) pthread_create(&tid[i], NULL, worker, &t[i]);
        for (int i = 0; i < 2; i++) pthread_join(tid[i], NULL);
        long g1 = a1_gpe_count();
        printf("%d,%d,%ld,%d,%.4f,%.4f,%.4f,%.4f,%ld,%d,%.4f,%.4f,%.4f,%.4f,%ld,%.4f\n", w, sync, g1 - g0,
               cpu, t[0].run_frac, t[0].core_ghz, t[0].ufrac, t[0].sfrac, t[0].irq1 - t[0].irq0,
               cpu2, t[1].run_frac, t[1].core_ghz, t[1].ufrac, t[1].sfrac, t[1].irq1 - t[1].irq0, tsc);
        fflush(stdout);
        if (!sync) a1_sleep_ms(137);   /* free-running windows: arbitrary phase relative to the bursts */
    }
    return 0;
}
