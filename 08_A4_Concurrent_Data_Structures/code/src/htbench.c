/*
 * htbench — throughput / latency / counter benchmark for the concurrent hash table (ht.c).
 *
 * One invocation = one configuration x one repetition; prints one CSV row (scripts/run.sh
 * interleaves configurations and repetitions). Key space K = 2n: the table is prefilled with a
 * random n of the 2n keys, so uniform finds hit ~50 %.
 *
 * Workloads
 *   lookup  100 % find                                   (steady state, fixed duration)
 *   mixed   70 % find, 15 % insert, 15 % erase           (size stays ~n; fixed duration)
 *   erase   50 % erase, 50 % insert ("erase-heavy")      (size stays ~n; fixed duration)
 *   insert  insert-only: build the table from empty, each thread inserting a disjoint slice of the
 *           n keys; repeated in rounds (slices erased again, untimed, between rounds) until the
 *           measured time reaches the duration. Fixed work per round.
 *
 * Timed phases are separated by a spin barrier; every thread warms up on the same workload first.
 * Per-op latency: every --lat-every'th op is bracketed by rdtscp (the overhead of an empty pair is
 * reported in the row). Counters: per-thread user-space perf group, summed (benchutil.h).
 */
#define _GNU_SOURCE
#include "benchutil.h"
#include "common.h"
#include "ht.h"

#include <getopt.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { W_LOOKUP, W_MIXED, W_ERASE, W_INSERT };
static const char *wname[] = {"lookup", "mixed", "erase", "insert"};

#define MAXT 64
#define ZBUF (1u << 20)     /* pre-generated Zipf keys per thread */

typedef struct {
    ht_strategy strat; size_t stripes, pad, n; int threads; int cpus[MAXT]; int workload;
    double zipf; ht_size_mode size_mode; ht_alloc_mode alloc; unsigned lat_every;
    double duration_ms, warmup_ms; uint64_t seed; int rep; int main_cpu; int perf; int check;
    size_t lat_cap;
} opts;

typedef struct {
    _Alignas(64) int id;
    ht_table *t;
    const opts *o;
    uint64_t K;
    uint64_t rng;
    uint64_t *zkeys;
    const uint64_t *slice; size_t slice_n;   /* insert workload */
    uint32_t *lat; size_t nlat;
    uint64_t ops, finds, hits;
    double t_start, t_end;                    /* steady: measured window; insert: last round */
    pc_group pc;
    int pin_ok;
    uint64_t sink;
} worker;

static spin_barrier bar;
static atomic_int warm_stop, stop_flag, quit_rounds, measure_round;
static opts O;

static inline int pick_op(int workload, unsigned p16) {
    /* 0 find, 1 insert, 2 erase */
    switch (workload) {
    case W_LOOKUP: return 0;
    case W_MIXED:  return p16 < 45875 ? 0 : (p16 < 55706 ? 1 : 2);   /* 70 / 15 / 15 % */
    case W_ERASE:  return p16 < 32768 ? 2 : 1;                        /* 50 / 50 % */
    }
    return 0;
}

static inline void do_op(worker *w, int op, uint64_t k, uint64_t tag) {
    ht_value v;
    switch (op) {
    case 0: w->finds++; if (ht_find(w->t, k, &v)) { w->hits++; w->sink += v.b; } break;
    case 1: v.a = k; v.b = tag; ht_insert(w->t, k, v); break;
    default: ht_erase(w->t, k); break;
    }
}

/* steady-state op loop: runs until *flag is set; counts ops (and samples latency) if measure */
static void steady_loop(worker *w, atomic_int *flag, int measure) {
    const opts *o = w->o;
    uint64_t K = w->K, rng = w->rng, ops = 0;
    unsigned lmask = o->lat_every ? o->lat_every - 1 : 0;
    size_t zi = 0;
    while (!atomic_load_explicit(flag, memory_order_relaxed)) {
        for (int i = 0; i < 64; i++, ops++) {
            uint64_t r = splitmix64(&rng);
            uint64_t k = w->zkeys ? w->zkeys[zi++ & (ZBUF - 1)] : (((r >> 32) * K) >> 32);
            int op = pick_op(o->workload, (unsigned)(r & 0xffff));
            if (measure && o->lat_every && (ops & lmask) == 0 && w->nlat < o->lat_cap) {
                uint64_t a = rdtscp_now();
                do_op(w, op, k, ops);
                uint64_t b = rdtscp_now();
                w->lat[w->nlat++] = (uint32_t)(b - a > UINT32_MAX ? UINT32_MAX : b - a);
            } else {
                do_op(w, op, k, ops);
            }
        }
    }
    w->rng = rng;
    if (measure) w->ops = ops;
}

static void insert_slice(worker *w, int measure) {
    const opts *o = w->o;
    unsigned lmask = o->lat_every ? o->lat_every - 1 : 0;
    for (size_t i = 0; i < w->slice_n; i++) {
        uint64_t k = w->slice[i];
        ht_value v = {k, i};
        if (measure && o->lat_every && (i & lmask) == 0 && w->nlat < o->lat_cap) {
            uint64_t a = rdtscp_now();
            ht_insert(w->t, k, v);
            uint64_t b = rdtscp_now();
            w->lat[w->nlat++] = (uint32_t)(b - a > UINT32_MAX ? UINT32_MAX : b - a);
        } else {
            ht_insert(w->t, k, v);
        }
    }
}

static void *worker_main(void *arg) {
    worker *w = arg;
    const opts *o = w->o;
    int sense = 0;
    w->pin_ok = acs_pin_cpu(w->o->cpus[w->id]) == 0;
    if (o->perf) pc_open(&w->pc);
    spin_barrier_wait(&bar, &sense);                       /* B1: all pinned */
    if (o->workload != W_INSERT) {
        steady_loop(w, &warm_stop, 0);                       /* warm-up */
        spin_barrier_wait(&bar, &sense);                   /* B2: start measuring */
        w->finds = w->hits = 0;
        w->t_start = acs_now_sec();
        pc_start(&w->pc);
        steady_loop(w, &stop_flag, 1);
        pc_stop(&w->pc);
        w->t_end = acs_now_sec();
        spin_barrier_wait(&bar, &sense);                   /* B3 */
    } else {
        int measured = 0;
        for (;;) {
            spin_barrier_wait(&bar, &sense);               /* A: round start */
            if (atomic_load(&quit_rounds)) break;
            int measure = atomic_load(&measure_round);      /* main decides: warm-up rounds first */
            if (measure) { if (measured++ == 0) pc_start(&w->pc); else pc_resume(&w->pc); }
            w->t_start = acs_now_sec();
            insert_slice(w, measure);
            w->t_end = acs_now_sec();
            if (measure) { pc_stop(&w->pc); w->ops += w->slice_n; }
            spin_barrier_wait(&bar, &sense);               /* B: round done */
            for (size_t i = 0; i < w->slice_n; i++) ht_erase(w->t, w->slice[i]);   /* untimed */
            spin_barrier_wait(&bar, &sense);               /* C: table empty again */
        }
    }
    if (o->perf) pc_close(&w->pc);
    return NULL;
}

static void sleep_ms(double ms) {
    struct timespec ts = {(time_t)(ms / 1000), (long)(fmod(ms, 1000.0) * 1e6)};
    while (nanosleep(&ts, &ts)) { }
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
static double pctl(const uint32_t *v, size_t n, double p) {
    if (!n) return NAN;
    double idx = p * (double)(n - 1);
    size_t lo = (size_t)idx;
    if (lo + 1 >= n) return v[n - 1];
    return v[lo] + (idx - lo) * (v[lo + 1] - v[lo]);
}

static void usage(void) {
    fprintf(stderr,
        "usage: htbench --strategy coarse|striped|rwlock --n N --threads T [--cpus LIST]\n"
        "               --workload lookup|mixed|erase|insert [--stripes S] [--pad 0|64|128]\n"
        "               [--zipf s] [--size-mode stripe|global] [--alloc pool|malloc]\n"
        "               [--duration-ms 300] [--warmup-ms 100] [--lat-every 64 (0=off, power of 2)]\n"
        "               [--seed X] [--rep R] [--main-cpu 9] [--no-perf] [--no-check] [--header]\n");
    exit(2);
}

static const char *HEADER =
    "strategy,stripes,pad,stride,n,buckets,threads,cpus,workload,zipf,size_mode,alloc,lat_every,rep,seed,"
    "elapsed_s,ops,mops,fairness,find_hit_rate,p50_ns,p95_ns,p99_ns,p999_ns,lat_samples,"
    "cycles,instructions,ref_cycles,hitm,llc_miss,rfo,pc_running_frac,ghz,ipc,cyc_per_op,instr_per_op,"
    "hitm_per_kop,llc_per_kop,rfo_per_kop,tsc_ghz,rdtscp_ovh_cyc,final_size,check_ok,pin_ok,pool_chunks,rounds";

int main(int argc, char **argv) {
    O = (opts){.strat = HT_STRIPED, .stripes = 1024, .pad = 64, .n = 100000, .threads = 1,
               .workload = W_MIXED, .size_mode = HT_SIZE_STRIPE, .alloc = HT_ALLOC_POOL,
               .lat_every = 64, .duration_ms = 300, .warmup_ms = 100, .seed = 20261210,
               .main_cpu = 9, .perf = 1, .check = 1, .lat_cap = 1u << 18};
    const char *cpulist = NULL;
    int header = 0;
    static struct option lo[] = {
        {"strategy", 1, 0, 's'}, {"stripes", 1, 0, 'S'}, {"pad", 1, 0, 'p'}, {"n", 1, 0, 'n'},
        {"threads", 1, 0, 't'}, {"cpus", 1, 0, 'c'}, {"workload", 1, 0, 'w'}, {"zipf", 1, 0, 'z'},
        {"size-mode", 1, 0, 'm'}, {"alloc", 1, 0, 'a'}, {"lat-every", 1, 0, 'l'},
        {"duration-ms", 1, 0, 'd'}, {"warmup-ms", 1, 0, 'W'}, {"seed", 1, 0, 'x'}, {"rep", 1, 0, 'r'},
        {"main-cpu", 1, 0, 'M'}, {"no-perf", 0, 0, 'P'}, {"no-check", 0, 0, 'C'},
        {"header", 0, 0, 'h'}, {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (c) {
        case 's': if (ht_strategy_parse(optarg, &O.strat)) usage(); break;
        case 'S': O.stripes = strtoull(optarg, 0, 10); break;
        case 'p': O.pad = strtoull(optarg, 0, 10); break;
        case 'n': O.n = (size_t)strtod(optarg, 0); break;
        case 't': O.threads = atoi(optarg); break;
        case 'c': cpulist = optarg; break;
        case 'w': {
            int f = -1;
            for (int i = 0; i < 4; i++) if (!strcmp(optarg, wname[i])) f = i;
            if (f < 0) usage();
            O.workload = f; break; }
        case 'z': O.zipf = atof(optarg); break;
        case 'm': O.size_mode = !strcmp(optarg, "global") ? HT_SIZE_GLOBAL : HT_SIZE_STRIPE; break;
        case 'a': O.alloc = !strcmp(optarg, "malloc") ? HT_ALLOC_MALLOC : HT_ALLOC_POOL; break;
        case 'l': O.lat_every = (unsigned)atoi(optarg); break;
        case 'd': O.duration_ms = atof(optarg); break;
        case 'W': O.warmup_ms = atof(optarg); break;
        case 'x': O.seed = strtoull(optarg, 0, 0); break;
        case 'r': O.rep = atoi(optarg); break;
        case 'M': O.main_cpu = atoi(optarg); break;
        case 'P': O.perf = 0; break;
        case 'C': O.check = 0; break;
        case 'h': header = 1; break;
        default: usage();
        }
    }
    if (header) { puts(HEADER); if (argc == 2) return 0; }
    if (O.threads < 1 || O.threads > MAXT || O.n < 2) usage();
    if (O.lat_every & (O.lat_every - 1)) usage();
    if (O.strat == HT_COARSE) O.stripes = 1;
    if (cpulist) {
        if (parse_cpulist(cpulist, O.cpus, MAXT) != O.threads) { fprintf(stderr, "cpus != threads\n"); return 2; }
    } else {
        for (int i = 0; i < O.threads; i++) O.cpus[i] = 1 + i;
    }
    if (O.main_cpu >= 0) acs_pin_cpu(O.main_cpu);

    double tsc_hz = tsc_hz_calibrate();
    double ovh = rdtscp_pair_overhead();

    ht_config cfg = {.strategy = O.strat, .nbuckets = O.n, .nstripes = O.stripes, .pad = O.pad,
                     .size_mode = O.size_mode, .alloc = O.alloc};
    ht_table *t = ht_create(&cfg);
    if (!t) { fprintf(stderr, "bad table config\n"); return 2; }

    /* key space K = 2n; random permutation, first n are the prefilled / inserted keys */
    uint64_t K = 2 * (uint64_t)O.n;
    uint64_t *perm = malloc(K * sizeof *perm);
    uint64_t rs = O.seed ^ 0x5eedULL;
    for (uint64_t i = 0; i < K; i++) perm[i] = i;
    for (uint64_t i = K - 1; i > 0; i--) {
        uint64_t j = splitmix64(&rs) % (i + 1);
        uint64_t x = perm[i]; perm[i] = perm[j]; perm[j] = x;
    }
    if (O.workload != W_INSERT)
        for (size_t i = 0; i < O.n; i++) ht_insert(t, perm[i], (ht_value){perm[i], 0});

    /* Zipf(s) over ranks 1..K, rank r -> key r-1 (the hash scatters it to a random bucket) */
    double *cdf = NULL;
    if (O.zipf > 0) {
        cdf = malloc(K * sizeof *cdf);
        double acc = 0;
        for (uint64_t r = 0; r < K; r++) { acc += pow((double)(r + 1), -O.zipf); cdf[r] = acc; }
        for (uint64_t r = 0; r < K; r++) cdf[r] /= acc;
    }

    worker *W = aligned_alloc(64, sizeof(worker) * O.threads);
    memset(W, 0, sizeof(worker) * O.threads);
    for (int i = 0; i < O.threads; i++) {
        worker *w = &W[i];
        w->id = i; w->t = t; w->o = &O; w->K = K;
        w->rng = O.seed * 0x9e3779b97f4a7c15ULL + (uint64_t)(i + 1) * 0xd1342543de82ef95ULL + (uint64_t)O.rep;
        w->lat = O.lat_every ? malloc(O.lat_cap * sizeof *w->lat) : NULL;
        if (O.workload == W_INSERT) {
            size_t a = O.n * (size_t)i / O.threads, b = O.n * (size_t)(i + 1) / O.threads;
            w->slice = perm + a; w->slice_n = b - a;
        }
        if (cdf) {
            w->zkeys = malloc(ZBUF * sizeof *w->zkeys);
            uint64_t zr = w->rng ^ 0xabcdefULL;
            for (size_t j = 0; j < ZBUF; j++) {
                double u = (double)(splitmix64(&zr) >> 11) * 0x1.0p-53;
                size_t lo = 0, hi = K - 1;
                while (lo < hi) { size_t mid = (lo + hi) / 2; if (cdf[mid] < u) lo = mid + 1; else hi = mid; }
                w->zkeys[j] = lo;
            }
        }
    }

    spin_barrier_init(&bar, O.threads + 1);
    pthread_t th[MAXT];
    for (int i = 0; i < O.threads; i++) pthread_create(&th[i], NULL, worker_main, &W[i]);
    int sense = 0, rounds = 0;
    double elapsed = 0;
    spin_barrier_wait(&bar, &sense);                       /* B1 */
    if (O.workload != W_INSERT) {
        sleep_ms(O.warmup_ms);
        atomic_store(&warm_stop, 1);
        spin_barrier_wait(&bar, &sense);                   /* B2 */
        sleep_ms(O.duration_ms);
        atomic_store(&stop_flag, 1);
        spin_barrier_wait(&bar, &sense);                   /* B3 */
        double s0 = 1e300, e1 = 0;
        for (int i = 0; i < O.threads; i++) {
            if (W[i].t_start < s0) s0 = W[i].t_start;
            if (W[i].t_end > e1) e1 = W[i].t_end;
        }
        elapsed = e1 - s0;
    } else {
        double warm_until = O.warmup_ms / 1000.0, t0 = acs_now_sec();
        int measuring = 0;                                   /* warm-up rounds until warmup_ms passed */
        for (;;) {
            spin_barrier_wait(&bar, &sense);               /* A */
            if (atomic_load(&quit_rounds)) break;
            spin_barrier_wait(&bar, &sense);               /* B */
            double s0 = 1e300, e1 = 0;
            for (int i = 0; i < O.threads; i++) {
                if (W[i].t_start < s0) s0 = W[i].t_start;
                if (W[i].t_end > e1) e1 = W[i].t_end;
            }
            if (measuring) { elapsed += e1 - s0; rounds++; }
            spin_barrier_wait(&bar, &sense);               /* C */
            if (!measuring && acs_now_sec() - t0 >= warm_until) { measuring = 1; atomic_store(&measure_round, 1); }
            if (rounds > 0 && elapsed * 1000.0 >= O.duration_ms) atomic_store(&quit_rounds, 1);
        }
    }
    for (int i = 0; i < O.threads; i++) pthread_join(th[i], NULL);

    /* ---- aggregate */
    uint64_t ops = 0, finds = 0, hits = 0, minops = UINT64_MAX, maxops = 0;
    uint64_t pcs[PC_N] = {0};
    int pc_ok = O.perf, pin_ok = 1;
    double run_frac = 1.0;
    size_t nlat = 0;
    for (int i = 0; i < O.threads; i++) {
        worker *w = &W[i];
        ops += w->ops; finds += w->finds; hits += w->hits;
        if (w->ops < minops) minops = w->ops;
        if (w->ops > maxops) maxops = w->ops;
        pin_ok &= w->pin_ok;
        if (!w->pc.ok) pc_ok = 0;
        else {
            for (int j = 0; j < PC_N; j++) pcs[j] += w->pc.val[j];
            double f = w->pc.enabled ? (double)w->pc.running / (double)w->pc.enabled : 0;
            if (f < run_frac) run_frac = f;
        }
        nlat += w->nlat;
    }
    uint32_t *all = malloc((nlat ? nlat : 1) * sizeof *all);
    size_t k = 0;
    for (int i = 0; i < O.threads; i++) { memcpy(all + k, W[i].lat, W[i].nlat * sizeof *all); k += W[i].nlat; }
    qsort(all, nlat, sizeof *all, cmp_u32);
    double cyc2ns = 1e9 / tsc_hz;

    char err[256] = "";
    int check_ok = -1;
    if (O.check) check_ok = ht_check(t, err, sizeof err) == 0;
    if (check_ok == 0) fprintf(stderr, "htbench: invariant check FAILED: %s\n", err);
    size_t final_size = ht_size(t);

    char cpus[512]; int off = 0;
    for (int i = 0; i < O.threads; i++)
        off += snprintf(cpus + off, sizeof cpus - off, "%s%d", i ? " " : "", O.cpus[i]);

    double mops = ops / elapsed / 1e6;
    printf("%s,%zu,%zu,%zu,%zu,%zu,%d,%s,%s,%g,%s,%s,%u,%d,%llu,", ht_strategy_name(O.strat), O.stripes,
           O.pad, ht_stripe_stride(t), O.n, O.n, O.threads, cpus, wname[O.workload], O.zipf,
           O.size_mode == HT_SIZE_GLOBAL ? "global" : "stripe", O.alloc == HT_ALLOC_POOL ? "pool" : "malloc",
           O.lat_every, O.rep, (unsigned long long)O.seed);
    printf("%.6f,%llu,%.4f,%.4f,", elapsed, (unsigned long long)ops, mops,
           maxops ? (double)minops / (double)maxops : 0.0);
    if (finds) printf("%.4f,", (double)hits / finds); else printf("NA,");
    if (nlat)
        printf("%.1f,%.1f,%.1f,%.1f,%zu,", pctl(all, nlat, .50) * cyc2ns, pctl(all, nlat, .95) * cyc2ns,
               pctl(all, nlat, .99) * cyc2ns, pctl(all, nlat, .999) * cyc2ns, nlat);
    else
        printf("NA,NA,NA,NA,0,");
    if (pc_ok) {
        double o = (double)ops;
        printf("%llu,%llu,%llu,%llu,%llu,%llu,%.4f,%.4f,%.4f,%.2f,%.2f,%.4f,%.4f,%.4f,",
               (unsigned long long)pcs[0], (unsigned long long)pcs[1], (unsigned long long)pcs[2],
               (unsigned long long)pcs[3], (unsigned long long)pcs[4], (unsigned long long)pcs[5], run_frac,
               pcs[2] ? tsc_hz / 1e9 * (double)pcs[0] / (double)pcs[2] : 0.0,
               pcs[0] ? (double)pcs[1] / (double)pcs[0] : 0.0, pcs[0] / o, pcs[1] / o,
               pcs[3] / o * 1000, pcs[4] / o * 1000, pcs[5] / o * 1000);
    } else {
        printf("NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,NA,");
    }
    printf("%.4f,%.1f,%zu,%d,%d,%zu,%d\n", tsc_hz / 1e9, ovh, final_size, check_ok, pin_ok, ht_pool_chunks(),
           rounds);

    ht_destroy(t);
    return check_ok == 0 ? 1 : 0;
}
