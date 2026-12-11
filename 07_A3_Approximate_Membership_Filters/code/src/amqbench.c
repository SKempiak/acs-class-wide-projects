/*
 * amqbench.c — benchmark driver for the AMQ filters (all timed data in the report).
 *
 *   amqbench <mode> [options] [--header]      one CSV row per measurement on stdout
 *
 * Modes
 *   fpr       build each filter, measure bits/entry, false negatives (must be 0) and the
 *             false-positive rate on --neg keys of the disjoint negative stream
 *   lookup    throughput (timed batch of --queries random lookups) + per-lookup latency
 *             (rdtscp around --lat-samples individual lookups) + perf counters, for each
 *             filter x negative share x repetition (interleaved)
 *   threads   read-only lookup throughput with T threads pinned to --cpus
 *   cuckoo    cuckoo insert in load steps up to --max-load, then delete in steps;
 *             evictions, failures, FPR per step
 *   build     build / insert throughput vs n (XOR build includes retries)
 *   overfill  lost-victim pitfall: fill cuckoo to 100 % of slots with correct and buggy insert
 *   timer     latency of the same lookups timed with rdtscp vs clock_gettime (timer pitfall)
 *
 * Filter specs (--filters, comma separated):
 *   bbloom:<target> | bbloom@<bits/key> | bloom:<target> | bloom@<bits/key>
 *   xor8 | xor12 | xor16 | cuckoo8 | cuckoo12 | cuckoo16 [~<load>]
 *   suffix /weak (blocked Bloom remix bug), /corr (cuckoo correlated bits)
 *   cuckooF~A: bucket count = smallest power of two with n <= A*4*nb, and the filter is then
 *   filled to exactly floor(A*4*nb) keys (so the load is A); plain cuckooF holds exactly n keys.
 */
#define _GNU_SOURCE
#include "amq.h"
#include "common.h"

#include <errno.h>
#include <linux/perf_event.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

/* ================================================================== options */
typedef struct {
    const char *mode;
    char filters[1024];
    char nlist[256];
    char shares[64];
    char threads[64];
    char cpus[256];
    int cpu;
    int reps;
    uint64_t seed;
    uint64_t queries;
    uint64_t neg;
    uint64_t lat_samples;
    int header;
    int thp;
    const char *events;
    double max_load, step;
    uint64_t nbuckets;
    int warm;
} opts_t;

static void die(const char *m) { fprintf(stderr, "amqbench: %s\n", m); exit(2); }

/* ================================================================== filter specs */
typedef struct {
    char label[48];       /* e.g. "bbloom:0.01", "xor12", "cuckoo8~0.94" */
    char name[24];        /* family name for the CSV: bbloom, bloom, xor8, cuckoo12, ... */
    amq_config cfg;
    double fill_load;     /* cuckoo ~A, else 0 */
} spec_t;

static int parse_specs(const char *list, spec_t *out, int max) {
    char buf[1024];
    snprintf(buf, sizeof buf, "%s", list);
    int n = 0;
    for (char *tok = strtok(buf, ","); tok && n < max; tok = strtok(NULL, ",")) {
        spec_t *s = &out[n];
        memset(s, 0, sizeof *s);
        snprintf(s->label, sizeof s->label, "%s", tok);
        char t[64];
        snprintf(t, sizeof t, "%s", tok);
        char *slash = strchr(t, '/');
        if (slash) {
            *slash = 0;
            if (!strcmp(slash + 1, "weak")) s->cfg.bb_flags = AMQ_BB_WEAK_REMIX;
            else if (!strcmp(slash + 1, "corr")) s->cfg.cf_flags = AMQ_CF_CORRELATED;
            else die("unknown spec suffix");
        }
        if (!strncmp(t, "bbloom", 6) || !strncmp(t, "bloom", 5)) {
            int blocked = t[0] == 'b' && t[1] == 'b';
            s->cfg.kind = blocked ? AMQ_BBLOOM : AMQ_BLOOM;
            char *p = t + (blocked ? 6 : 5);
            if (*p == ':') s->cfg.target_fpr = atof(p + 1);
            else if (*p == '@') s->cfg.bits_per_key = atof(p + 1);
            else s->cfg.target_fpr = 0.01;
            snprintf(s->name, sizeof s->name, "%s", blocked ? "bbloom" : "bloom");
        } else if (!strncmp(t, "xor", 3)) {
            s->cfg.kind = AMQ_XOR;
            s->cfg.fbits = (uint32_t)atoi(t + 3);
            snprintf(s->name, sizeof s->name, "xor%u", s->cfg.fbits);
        } else if (!strncmp(t, "cuckoo", 6)) {
            s->cfg.kind = AMQ_CUCKOO;
            s->cfg.fbits = (uint32_t)atoi(t + 6);
            char *tl = strchr(t, '~');
            s->fill_load = tl ? atof(tl + 1) : 0;
            s->cfg.cuckoo_load = tl ? s->fill_load : 0.95;
            snprintf(s->name, sizeof s->name, "cuckoo%u", s->cfg.fbits);
        } else die("unknown filter spec");
        if (slash) { size_t l = strlen(s->name); snprintf(s->name + l, sizeof s->name - l, "%s", s->cfg.bb_flags ? "_weak" : "_corr"); }
        n++;
    }
    return n;
}
static int parse_list_u64(const char *list, uint64_t *out, int max) {
    char buf[256];
    snprintf(buf, sizeof buf, "%s", list);
    int n = 0;
    for (char *t = strtok(buf, ","); t && n < max; t = strtok(NULL, ",")) out[n++] = strtoull(t, NULL, 10);
    return n;
}

/* key set for (n, stream); cuckoo ~A specs may need more keys than n: caller asks for enough */
static uint64_t *make_keys(uint64_t stream, uint64_t n) {
    uint64_t *k = malloc((n ? n : 1) * sizeof *k);
    if (!k) die("out of memory");
    for (uint64_t i = 0; i < n; i++) k[i] = amq_pos_key(stream, i);
    return k;
}

/* builds the filter for spec s over keys[0..n) (or more for cuckoo~A); *n_used = keys stored */
static amq *build_spec(const spec_t *s, const uint64_t *keys, uint64_t n, uint64_t seed, uint64_t *n_used,
                       double *build_s, unsigned char *okflags) {
    amq_config c = s->cfg;
    c.seed = seed;
    uint64_t use = n;
    if (c.kind == AMQ_CUCKOO && s->fill_load > 0) {
        uint64_t nb = amq_cuckoo_buckets_for(n, s->fill_load);
        use = (uint64_t)floor(s->fill_load * 4.0 * (double)nb);
    }
    double t0 = acs_now_sec();
    amq *f;
    if (c.kind == AMQ_XOR) {
        f = amq_create(&c, keys, use);
        if (f && build_s) *build_s = f->u.x.build_s;
    } else {
        f = amq_create_empty(&c, c.kind == AMQ_CUCKOO && s->fill_load > 0 ? use : n);
        if (!f) return NULL;
        t0 = acs_now_sec();
        if (okflags) for (uint64_t i = 0; i < use; i++) okflags[i] = amq_insert(f, keys[i]);
        else         for (uint64_t i = 0; i < use; i++) amq_insert(f, keys[i]);
        if (build_s) *build_s = acs_now_sec() - t0;
    }
    if (n_used) *n_used = use;
    return f;
}

/* ================================================================== timing helpers */
static inline uint64_t tsc_begin(void) { _mm_lfence(); uint64_t t = __rdtsc(); _mm_lfence(); return t; }
static inline uint64_t tsc_end(void) { unsigned a; uint64_t t = __rdtscp(&a); _mm_lfence(); return t; }

static double g_tsc_ghz;
static void calibrate_tsc(void) {
    double t0 = acs_now_sec();
    uint64_t c0 = __rdtsc();
    while (acs_now_sec() - t0 < 0.2) {}
    uint64_t c1 = __rdtsc();
    double t1 = acs_now_sec();
    g_tsc_ghz = (double)(c1 - c0) / (t1 - t0) / 1e9;
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
static double pct_sorted(const uint64_t *v, size_t n, double p) {
    if (!n) return NAN;
    double idx = p * (double)(n - 1);
    size_t lo = (size_t)idx;
    if (lo + 1 >= n) return (double)v[n - 1];
    return (double)v[lo] + (idx - (double)lo) * ((double)v[lo + 1] - (double)v[lo]);
}

/* ================================================================== perf counters (user space, own thread) */
typedef struct { int fd[4]; int n; uint64_t id[4]; } pgroup;
static long perf_open(struct perf_event_attr *a, int group) {
    return syscall(SYS_perf_event_open, a, 0, -1, group, 0);
}
/* events "mem": cycles, instructions, LLC-load-misses, dTLB-load-misses
 *        "branch": cycles, instructions, branch-misses, L1-dcache-load-misses */
static int pg_open(pgroup *g, const char *set) {
    struct { uint32_t type; uint64_t config; } ev[4] = {
        { PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES },
        { PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS },
        { PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_LL | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16) },
        { PERF_TYPE_HW_CACHE, PERF_COUNT_HW_CACHE_DTLB | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16) },
    };
    if (set && !strcmp(set, "branch")) {
        ev[2].type = PERF_TYPE_HARDWARE; ev[2].config = PERF_COUNT_HW_BRANCH_MISSES;
        ev[3].type = PERF_TYPE_HW_CACHE;
        ev[3].config = PERF_COUNT_HW_CACHE_L1D | (PERF_COUNT_HW_CACHE_OP_READ << 8) | (PERF_COUNT_HW_CACHE_RESULT_MISS << 16);
    }
    memset(g, 0, sizeof *g);
    for (int i = 0; i < 4; i++) {
        struct perf_event_attr a;
        memset(&a, 0, sizeof a);
        a.size = sizeof a;
        a.type = ev[i].type;
        a.config = ev[i].config;
        a.disabled = i == 0;
        a.exclude_kernel = 1;
        a.exclude_hv = 1;
        a.read_format = PERF_FORMAT_GROUP | PERF_FORMAT_ID | PERF_FORMAT_TOTAL_TIME_ENABLED | PERF_FORMAT_TOTAL_TIME_RUNNING;
        long fd = perf_open(&a, i == 0 ? -1 : g->fd[0]);
        if (fd < 0) { for (int j = 0; j < i; j++) close(g->fd[j]); g->n = 0; return -1; }
        g->fd[i] = (int)fd;
        ioctl(g->fd[i], PERF_EVENT_IOC_ID, &g->id[i]);
    }
    g->n = 4;
    return 0;
}
static void pg_start(pgroup *g) {
    if (!g->n) return;
    ioctl(g->fd[0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
    ioctl(g->fd[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
}
/* out[4] = counts (NAN if unavailable or multiplexed) */
static void pg_stop(pgroup *g, double out[4]) {
    for (int i = 0; i < 4; i++) out[i] = NAN;
    if (!g->n) return;
    ioctl(g->fd[0], PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
    uint64_t buf[3 + 2 * 4];
    if (read(g->fd[0], buf, sizeof buf) <= 0) return;
    uint64_t nr = buf[0], en = buf[1], run = buf[2];
    if (run == 0 || run < en) return;               /* group was multiplexed: report nothing */
    for (uint64_t i = 0; i < nr && i < 4; i++)
        for (int j = 0; j < 4; j++)
            if (buf[3 + 2 * i + 1] == g->id[j]) out[j] = (double)buf[3 + 2 * i];
}

/* ================================================================== batch query kernels */
/* One tight loop per filter type so the query inlines (no indirect call per key). */
static uint64_t run_batch(const amq *f, const uint64_t *q, uint64_t n) {
    uint64_t hits = 0;
    switch (f->kind) {
    case AMQ_BBLOOM: { const amq_bbloom *b = &f->u.bb; for (uint64_t i = 0; i < n; i++) hits += amq_bbloom_query(b, q[i]); break; }
    case AMQ_BLOOM:  { const amq_bloom *b = &f->u.bl;  for (uint64_t i = 0; i < n; i++) hits += amq_bloom_query(b, q[i]); break; }
    case AMQ_XOR: {
        const amq_xor *x = &f->u.x;
        if (x->fbits == 8)       for (uint64_t i = 0; i < n; i++) hits += amq_xor8_query(x, q[i]);
        else if (x->fbits == 12) for (uint64_t i = 0; i < n; i++) hits += amq_xor12_query(x, q[i]);
        else                     for (uint64_t i = 0; i < n; i++) hits += amq_xor16_query(x, q[i]);
        break;
    }
    case AMQ_CUCKOO: { const amq_cuckoo *c = &f->u.cf; for (uint64_t i = 0; i < n; i++) hits += amq_cuckoo_query(c, q[i]); break; }
    }
    return hits;
}
static inline bool query_one(const amq *f, uint64_t k) {
    switch (f->kind) {
    case AMQ_BBLOOM: return amq_bbloom_query(&f->u.bb, k);
    case AMQ_BLOOM:  return amq_bloom_query(&f->u.bl, k);
    case AMQ_XOR:    return f->u.x.fbits == 8 ? amq_xor8_query(&f->u.x, k)
                          : f->u.x.fbits == 12 ? amq_xor12_query(&f->u.x, k) : amq_xor16_query(&f->u.x, k);
    default:         return amq_cuckoo_query(&f->u.cf, k);
    }
}

/* per-lookup latency in TSC cycles (timer overhead NOT subtracted), sorted */
static uint64_t g_sink;
static void lat_samples(const amq *f, const uint64_t *q, uint64_t n, uint64_t *cyc) {
    uint64_t hits = 0;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t t0 = tsc_begin();
        bool r = query_one(f, q[i]);
        hits += r;
        __asm__ volatile("" : "+r"(hits));          /* result materialised before the stop stamp */
        uint64_t t1 = tsc_end();
        cyc[i] = t1 - t0;
    }
    g_sink += hits;
    qsort(cyc, n, sizeof *cyc, cmp_u64);
}
static double timer_overhead_cycles(uint64_t n, uint64_t *tmp) {
    for (uint64_t i = 0; i < n; i++) {
        uint64_t t0 = tsc_begin();
        __asm__ volatile("" ::: "memory");
        uint64_t t1 = tsc_end();
        tmp[i] = t1 - t0;
    }
    qsort(tmp, n, sizeof *tmp, cmp_u64);
    return pct_sorted(tmp, n, 0.5);
}

/* query mix: Q keys, a fraction `share` of them negatives, the rest drawn uniformly from the
 * positive keys, in random order (Fisher-Yates) */
static uint64_t *make_queries(const uint64_t *keys, uint64_t n, uint64_t Q, double share, uint64_t stream, uint64_t seed) {
    uint64_t *q = malloc(Q * sizeof *q);
    if (!q) die("out of memory");
    uint64_t nneg = (uint64_t)llround(share * (double)Q);
    uint64_t r = amq_splitmix64(seed ^ 0xabcdefULL);
    for (uint64_t i = 0; i < Q; i++) {
        r = amq_splitmix64(r);
        q[i] = i < nneg ? amq_neg_key(stream, i) : keys[amq_reduce64(r, n)];
    }
    for (uint64_t i = Q - 1; i > 0; i--) {
        r = amq_splitmix64(r);
        uint64_t j = amq_reduce64(r, i + 1);
        uint64_t t = q[i]; q[i] = q[j]; q[j] = t;
    }
    return q;
}

static double thp_fraction(const amq *f) {
    const void *p = f->kind == AMQ_BBLOOM ? (const void *)f->u.bb.bits : f->kind == AMQ_BLOOM ? (const void *)f->u.bl.bits
                  : f->kind == AMQ_XOR ? (const void *)f->u.x.fp : (const void *)f->u.cf.table;
    size_t vma = 0, thp = amq_thp_bytes(p, &vma);
    if (thp == SIZE_MAX || vma == 0) return NAN;
    return (double)thp / (double)vma;
}

/* ================================================================== mode: fpr */
static void mode_fpr(const opts_t *o) {
    spec_t sp[64];
    int ns = parse_specs(o->filters, sp, 64);
    uint64_t nl[16];
    int nn = parse_list_u64(o->nlist, nl, 16);
    if (o->header)
        printf("filter,spec,n_nominal,n,rep,seed,bytes,bits_per_entry,k,fbits,load,negatives,false_pos,fpr,theory_fpr,"
               "false_neg,build_s,build_tries,failed_inserts\n");
    for (int ni = 0; ni < nn; ni++) {
        uint64_t n = nl[ni];
        for (int rep = 0; rep < o->reps; rep++) {
            uint64_t stream = o->seed + (uint64_t)rep;          /* fresh keys and hash seed per rep */
            uint64_t maxn = n;
            for (int s = 0; s < ns; s++)
                if (sp[s].fill_load > 0) {
                    uint64_t nb = amq_cuckoo_buckets_for(n, sp[s].fill_load);
                    uint64_t u = (uint64_t)floor(sp[s].fill_load * 4.0 * (double)nb);
                    if (u > maxn) maxn = u;
                }
            uint64_t *keys = make_keys(stream, maxn);
            for (int s = 0; s < ns; s++) {
                uint64_t used = 0;
                double bs = 0;
                unsigned char *okf = malloc(maxn);
                memset(okf, 1, maxn);
                amq *f = build_spec(&sp[s], keys, n, stream * 7919 + 17, &used, &bs, okf);
                if (!f) { printf("%s,%s,%lu,%lu,%d,%lu,NA,NA,NA,NA,NA,0,0,NA,NA,NA,NA,NA,NA\n", sp[s].name, sp[s].label,
                                 (unsigned long)n, (unsigned long)n, rep, (unsigned long)stream); free(okf); continue; }
                amq_stats_t st;
                amq_stats(f, &st);
                uint64_t fn = 0;
                for (uint64_t i = 0; i < used; i++) fn += okf[i] && !query_one(f, keys[i]);   /* stored keys only */
                free(okf);
                uint64_t fp = 0;
                for (uint64_t i = 0; i < o->neg; i++) fp += query_one(f, amq_neg_key(stream, i));
                printf("%s,%s,%lu,%lu,%d,%lu,%zu,%.4f,%u,%u,%.5f,%lu,%lu,%.7g,%.7g,%lu,%.4f,%u,%lu\n", sp[s].name,
                       sp[s].label, (unsigned long)n, (unsigned long)st.n_stored, rep, (unsigned long)stream, st.bytes, st.bits_per_entry,
                       st.k, st.fbits, st.load, (unsigned long)o->neg, (unsigned long)fp,
                       (double)fp / (double)o->neg, st.theory_fpr, (unsigned long)fn, bs, st.build_tries,
                       (unsigned long)st.failures);
                fflush(stdout);
                amq_destroy(f);
            }
            free(keys);
        }
    }
}

/* ================================================================== mode: lookup */
static void mode_lookup(const opts_t *o) {
    spec_t sp[32];
    int ns = parse_specs(o->filters, sp, 32);
    uint64_t nl[16], shl[8];
    int nn = parse_list_u64(o->nlist, nl, 16);
    int nsh = parse_list_u64(o->shares, shl, 8);
    pgroup pg;
    int have_pg = pg_open(&pg, o->events) == 0;
    if (!have_pg) fprintf(stderr, "amqbench: perf_event_open failed (%s); counters reported as NA\n", strerror(errno));
    if (o->header)
        printf("n,filter,spec,neg_share,rep,thp,thp_frac,bytes,bits_per_entry,queries,seconds,mops,ns_per_lookup,hits,"
               "expected_hits_min,cycles,instructions,ev2,ev3,events,eff_ghz,lat_samples,tsc_ghz,timer_ovh_cyc,"
               "lat_p50_ns,lat_p90_ns,lat_p95_ns,lat_p99_ns,lat_p999_ns,lat_mean_ns\n");
    uint64_t *cyc = malloc(o->lat_samples * sizeof *cyc);
    for (int ni = 0; ni < nn; ni++) {
        uint64_t n = nl[ni];
        uint64_t stream = o->seed;
        uint64_t *keys = make_keys(stream, n);
        amq *f[32];
        uint64_t used[32];
        for (int s = 0; s < ns; s++) {
            if (sp[s].fill_load > 0) die("lookup: cuckoo~A not supported here");
            f[s] = build_spec(&sp[s], keys, n, stream * 7919 + 17, &used[s], NULL, NULL);
            if (!f[s]) die("build failed");
            if (f[s]->kind == AMQ_CUCKOO && f[s]->u.cf.failures) die("cuckoo insert failed during lookup build");
        }
        uint64_t *qs[8];
        for (int h = 0; h < nsh; h++) qs[h] = make_queries(keys, n, o->queries, (double)shl[h] / 100.0, stream, o->seed + (uint64_t)h);
        /* warm-up: one untimed pass of every filter over every query mix */
        for (int s = 0; s < ns; s++) for (int h = 0; h < nsh; h++) g_sink += run_batch(f[s], qs[h], o->queries);
        for (int rep = 0; rep < o->reps; rep++) {
            for (int h = 0; h < nsh; h++) {
                for (int s0 = 0; s0 < ns; s0++) {
                    int s = (s0 + rep) % ns;                    /* rotate the order per rep */
                    amq_stats_t st;
                    amq_stats(f[s], &st);
                    double ev[4];
                    pg_start(&pg);
                    double t0 = acs_now_sec();
                    uint64_t hits = run_batch(f[s], qs[h], o->queries);
                    double t1 = acs_now_sec();
                    pg_stop(&pg, ev);
                    double sec = t1 - t0;
                    uint64_t nlat = o->lat_samples;
                    if (nlat > o->queries) nlat = o->queries;
                    double ovh = timer_overhead_cycles(nlat < 100000 ? nlat : 100000, cyc);
                    /* the FIRST nlat queries: their lines were touched ~queries lookups ago, so at
                       40 M keys they are no longer cached (the last ones would still be partly in L3) */
                    lat_samples(f[s], qs[h], nlat, cyc);
                    double mean = 0;
                    for (uint64_t i = 0; i < nlat; i++) mean += (double)cyc[i];
                    mean = mean / (double)nlat;
                    double c2ns = 1.0 / g_tsc_ghz;
                    uint64_t exp_min = o->queries - (uint64_t)llround((double)shl[h] / 100.0 * (double)o->queries);
                    printf("%lu,%s,%s,%lu,%d,%d,%.3f,%zu,%.4f,%lu,%.6f,%.4f,%.4f,%lu,%lu,%.0f,%.0f,%.0f,%.0f,%s,%.4f,%lu,%.4f,%.1f,"
                           "%.2f,%.2f,%.2f,%.2f,%.2f,%.2f\n",
                           (unsigned long)n, sp[s].name, sp[s].label, (unsigned long)shl[h], rep, o->thp,
                           thp_fraction(f[s]), st.bytes, st.bits_per_entry, (unsigned long)o->queries, sec,
                           (double)o->queries / sec / 1e6, sec * 1e9 / (double)o->queries, (unsigned long)hits,
                           (unsigned long)exp_min, ev[0], ev[1], ev[2], ev[3], o->events ? o->events : "mem",
                           ev[0] / sec / 1e9, (unsigned long)nlat, g_tsc_ghz, ovh,
                           (pct_sorted(cyc, nlat, 0.50) - ovh) * c2ns, (pct_sorted(cyc, nlat, 0.90) - ovh) * c2ns,
                           (pct_sorted(cyc, nlat, 0.95) - ovh) * c2ns, (pct_sorted(cyc, nlat, 0.99) - ovh) * c2ns,
                           (pct_sorted(cyc, nlat, 0.999) - ovh) * c2ns, (mean - ovh) * c2ns);
                    fflush(stdout);
                    if (hits < exp_min) fprintf(stderr, "amqbench: FALSE NEGATIVES in %s (hits %lu < %lu)\n", sp[s].label,
                                                (unsigned long)hits, (unsigned long)exp_min);
                }
            }
        }
        for (int h = 0; h < nsh; h++) free(qs[h]);
        for (int s = 0; s < ns; s++) amq_destroy(f[s]);
        free(keys);
    }
    free(cyc);
}

/* ================================================================== mode: timer (pitfall) */
static void mode_timer(const opts_t *o) {
    spec_t sp[16];
    int ns = parse_specs(o->filters, sp, 16);
    uint64_t nl[8];
    int nn = parse_list_u64(o->nlist, nl, 8);
    if (o->header)
        printf("n,filter,rep,timer,samples,overhead_ns,raw_p50_ns,raw_p99_ns,corr_p50_ns,corr_p99_ns,batch_ns_per_lookup\n");
    uint64_t S = o->lat_samples;
    uint64_t *v = malloc(S * sizeof *v);
    for (int ni = 0; ni < nn; ni++) {
        uint64_t n = nl[ni];
        uint64_t *keys = make_keys(o->seed, n);
        uint64_t *q = make_queries(keys, n, S, 0.5, o->seed, o->seed);
        for (int rep = 0; rep < o->reps; rep++)
            for (int s = 0; s < ns; s++) {
                amq *f = build_spec(&sp[s], keys, n, o->seed * 7919 + 17, NULL, NULL, NULL);
                g_sink += run_batch(f, q, S);
                double t0 = acs_now_sec();
                g_sink += run_batch(f, q, S);
                double batch = (acs_now_sec() - t0) * 1e9 / (double)S;
                /* rdtscp */
                double ovh = timer_overhead_cycles(S, v) / g_tsc_ghz;
                lat_samples(f, q, S, v);
                double p50 = pct_sorted(v, S, 0.5) / g_tsc_ghz, p99 = pct_sorted(v, S, 0.99) / g_tsc_ghz;
                printf("%lu,%s,%d,rdtscp,%lu,%.2f,%.2f,%.2f,%.2f,%.2f,%.3f\n", (unsigned long)n, sp[s].name, rep,
                       (unsigned long)S, ovh, p50, p99, p50 - ovh, p99 - ovh, batch);
                /* clock_gettime(CLOCK_MONOTONIC) around each lookup */
                struct timespec a, b;
                for (uint64_t i = 0; i < S; i++) {
                    clock_gettime(CLOCK_MONOTONIC, &a);
                    __asm__ volatile("" ::: "memory");
                    clock_gettime(CLOCK_MONOTONIC, &b);
                    v[i] = (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec));
                }
                qsort(v, S, sizeof *v, cmp_u64);
                double covh = pct_sorted(v, S, 0.5);
                uint64_t hits = 0;
                for (uint64_t i = 0; i < S; i++) {
                    clock_gettime(CLOCK_MONOTONIC, &a);
                    hits += query_one(f, q[i]);
                    __asm__ volatile("" : "+r"(hits));
                    clock_gettime(CLOCK_MONOTONIC, &b);
                    v[i] = (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000LL + (b.tv_nsec - a.tv_nsec));
                }
                g_sink += hits;
                qsort(v, S, sizeof *v, cmp_u64);
                p50 = pct_sorted(v, S, 0.5); p99 = pct_sorted(v, S, 0.99);
                printf("%lu,%s,%d,clock_gettime,%lu,%.2f,%.2f,%.2f,%.2f,%.2f,%.3f\n", (unsigned long)n, sp[s].name, rep,
                       (unsigned long)S, covh, p50, p99, p50 - covh, p99 - covh, batch);
                fflush(stdout);
                amq_destroy(f);
            }
        free(q); free(keys);
    }
    free(v);
}

/* ================================================================== mode: threads */
typedef struct {
    const amq *f;
    const uint64_t *q;
    uint64_t nq;
    int cpu;
    pthread_barrier_t *bar;
    double sec;
    uint64_t hits;
    int pinned;
} thr_arg;
static void *thr_main(void *p) {
    thr_arg *a = p;
    a->pinned = acs_pin_cpu(a->cpu) == 0;
    g_sink += run_batch(a->f, a->q, a->nq / 4);        /* per-thread warm-up (TLB, caches) */
    pthread_barrier_wait(a->bar);
    double t0 = acs_now_sec();
    a->hits = run_batch(a->f, a->q, a->nq);
    a->sec = acs_now_sec() - t0;
    return NULL;
}
static void mode_threads(const opts_t *o) {
    spec_t sp[16];
    int ns = parse_specs(o->filters, sp, 16);
    uint64_t nl[8], tl[16], cl[64];
    int nn = parse_list_u64(o->nlist, nl, 8);
    int nt = parse_list_u64(o->threads, tl, 16);
    int nc = parse_list_u64(o->cpus, cl, 64);
    double share = (double)strtoul(o->shares, NULL, 10) / 100.0;
    if (o->header) printf("n,filter,threads,rep,cpus,per_thread_queries,max_sec,agg_mops,per_thread_mops,all_pinned\n");
    for (int ni = 0; ni < nn; ni++) {
        uint64_t n = nl[ni];
        uint64_t *keys = make_keys(o->seed, n);
        uint64_t Q = o->queries;
        uint64_t maxT = 0;
        for (int t = 0; t < nt; t++) if (tl[t] > maxT) maxT = tl[t];
        if ((int)maxT > nc) die("threads: more threads than --cpus");
        /* each thread gets its own query slice (same mix, different keys) */
        uint64_t *q = make_queries(keys, n, Q * maxT, share, o->seed, o->seed);
        amq *f[16];
        for (int s = 0; s < ns; s++) f[s] = build_spec(&sp[s], keys, n, o->seed * 7919 + 17, NULL, NULL, NULL);
        for (int rep = 0; rep < o->reps; rep++)
            for (int t = 0; t < nt; t++)
                for (int s0 = 0; s0 < ns; s0++) {
                    int s = (s0 + rep) % ns;
                    int T = (int)tl[t];
                    pthread_t th[64];
                    thr_arg a[64];
                    pthread_barrier_t bar;
                    pthread_barrier_init(&bar, NULL, (unsigned)T);
                    char cpus[256] = "";
                    for (int i = 0; i < T; i++) {
                        a[i] = (thr_arg){ .f = f[s], .q = q + (uint64_t)i * Q, .nq = Q, .cpu = (int)cl[i], .bar = &bar };
                        size_t l = strlen(cpus);
                        snprintf(cpus + l, sizeof cpus - l, "%s%d", i ? " " : "", (int)cl[i]);
                        pthread_create(&th[i], NULL, thr_main, &a[i]);
                    }
                    double mx = 0;
                    int pinned = 1;
                    for (int i = 0; i < T; i++) {
                        pthread_join(th[i], NULL);
                        if (a[i].sec > mx) mx = a[i].sec;
                        pinned &= a[i].pinned;
                        g_sink += a[i].hits;
                    }
                    pthread_barrier_destroy(&bar);
                    double agg = (double)T * (double)Q / mx / 1e6;
                    printf("%lu,%s,%d,%d,%s,%lu,%.6f,%.3f,%.3f,%d\n", (unsigned long)n, sp[s].name, T, rep, cpus,
                           (unsigned long)Q, mx, agg, agg / T, pinned);
                    fflush(stdout);
                }
        for (int s = 0; s < ns; s++) amq_destroy(f[s]);
        free(q); free(keys);
    }
}

/* ================================================================== mode: cuckoo (load factor) */
static void mode_cuckoo(const opts_t *o) {
    uint64_t fl[4];
    int nf = parse_list_u64(o->filters[0] ? o->filters : "8,12,16", fl, 4);
    uint64_t nb = o->nbuckets;
    uint64_t slots = 4 * nb;
    uint64_t step = (uint64_t)llround(o->step * (double)slots);
    uint64_t nsteps = (uint64_t)llround(o->max_load / o->step);
    if (o->header)
        printf("phase,fbits,nbuckets,rep,step,load_before,load_after,ops,ok,failed,seconds,ns_per_op,"
               "evictions,evictions_per_insert,failed_kicks,neg_probes,false_pos,fpr,theory_fpr,first_fail_load\n");
    uint64_t *keys = NULL;
    for (int rep = 0; rep < o->reps; rep++)
        for (int fi = 0; fi < nf; fi++) {
            uint32_t fb = (uint32_t)fl[(fi + rep) % nf];
            uint64_t stream = o->seed + (uint64_t)rep;
            free(keys);
            keys = make_keys(stream, step * nsteps);
            amq_cuckoo cf;
            amq_cuckoo_init(&cf, nb, fb, 500, 0, stream * 31 + fb);
            unsigned char *ok = calloc(step * nsteps, 1);
            double first_fail = NAN;             /* load at the first failed insert */
            /* fill phase */
            for (uint64_t s = 0; s < nsteps; s++) {
                double lb = (double)cf.count / (double)slots;
                uint64_t ev0 = cf.evictions, fk0 = cf.evictions_failed, fail0 = cf.failures;
                double t0 = acs_now_sec();
                for (uint64_t i = s * step; i < (s + 1) * step; i++) {
                    ok[i] = amq_cuckoo_insert(&cf, keys[i]);
                    if (!ok[i] && isnan(first_fail)) first_fail = (double)cf.count / (double)slots;
                }
                double sec = acs_now_sec() - t0;
                uint64_t failed = cf.failures - fail0, okc = step - failed;
                uint64_t fp = 0, nneg = o->neg;
                for (uint64_t i = 0; i < nneg; i++) fp += amq_cuckoo_query(&cf, amq_neg_key(stream, s * nneg + i));
                double load = (double)cf.count / (double)slots;
                double th = 1.0 - pow(1.0 - 1.0 / (ldexp(1.0, (int)fb) - 1.0), 8.0 * load);
                printf("insert,%u,%lu,%d,%lu,%.5f,%.5f,%lu,%lu,%lu,%.6f,%.3f,%lu,%.4f,%lu,%lu,%lu,%.7g,%.7g,NA\n", fb,
                       (unsigned long)nb, rep, (unsigned long)s, lb, load, (unsigned long)step, (unsigned long)okc,
                       (unsigned long)failed, sec, sec * 1e9 / (double)step, (unsigned long)(cf.evictions - ev0),
                       okc ? (double)(cf.evictions - ev0) / (double)okc : NAN, (unsigned long)(cf.evictions_failed - fk0),
                       (unsigned long)nneg, (unsigned long)fp, (double)fp / (double)nneg, th);
                fflush(stdout);
            }
            /* every stored key must still be present */
            uint64_t fn = 0, stored = 0;
            for (uint64_t i = 0; i < step * nsteps; i++) if (ok[i]) { stored++; fn += !amq_cuckoo_query(&cf, keys[i]); }
            if (fn) fprintf(stderr, "amqbench: cuckoo%u: %lu FALSE NEGATIVES\n", fb, (unsigned long)fn);
            /* delete phase: delete stored keys in random order, in the same step size */
            uint64_t *del = malloc(stored * sizeof *del);
            uint64_t m = 0;
            for (uint64_t i = 0; i < step * nsteps; i++) if (ok[i]) del[m++] = keys[i];
            uint64_t r = amq_splitmix64(stream ^ 0xde1e7eULL);
            for (uint64_t i = m - 1; i > 0; i--) { r = amq_splitmix64(r); uint64_t j = amq_reduce64(r, i + 1); uint64_t t = del[i]; del[i] = del[j]; del[j] = t; }
            for (uint64_t s = 0, pos = 0; pos < m; s++) {
                uint64_t cnt = m - pos < step ? m - pos : step;
                double lb = (double)cf.count / (double)slots;
                uint64_t notfound = 0;
                double t0 = acs_now_sec();
                for (uint64_t i = pos; i < pos + cnt; i++) notfound += !amq_cuckoo_delete(&cf, del[i]);
                double sec = acs_now_sec() - t0;
                pos += cnt;
                printf("delete,%u,%lu,%d,%lu,%.5f,%.5f,%lu,%lu,%lu,%.6f,%.3f,0,0,0,0,0,NA,NA,NA\n", fb, (unsigned long)nb, rep,
                       (unsigned long)s, lb, (double)cf.count / (double)slots, (unsigned long)cnt,
                       (unsigned long)(cnt - notfound), (unsigned long)notfound, sec, sec * 1e9 / (double)cnt);
                fflush(stdout);
            }
            /* summary: load_after = final fill load, ok = stored keys, failed = failed inserts, evictions =
               total kicks of successful inserts, false_pos = FALSE NEGATIVES after the fill (must be 0),
               neg_probes = fingerprints left after deleting everything (must be 0) */
            printf("summary,%u,%lu,%d,0,0,%.5f,%lu,%lu,%lu,0,0,%lu,%.4f,%lu,%lu,%lu,NA,NA,%.5f\n", fb, (unsigned long)nb, rep,
                   (double)stored / (double)slots, (unsigned long)(step * nsteps), (unsigned long)stored,
                   (unsigned long)cf.failures, (unsigned long)cf.evictions, (double)cf.evictions / (double)stored,
                   (unsigned long)cf.evictions_failed, (unsigned long)cf.count, (unsigned long)fn, first_fail);
            free(del); free(ok);
            amq_free(cf.table, cf.bytes); free(cf.kick_log); free(cf.kick_slot);
        }
    free(keys);
}

/* ================================================================== mode: build */
static void mode_build(const opts_t *o) {
    spec_t sp[32];
    int ns = parse_specs(o->filters, sp, 32);
    uint64_t nl[16];
    int nn = parse_list_u64(o->nlist, nl, 16);
    if (o->header) printf("filter,spec,n,rep,build_s,mkeys_per_s,ns_per_key,tries,bytes,bits_per_entry,failed\n");
    for (int rep = 0; rep < o->reps; rep++)
        for (int ni = 0; ni < nn; ni++) {
            uint64_t n = nl[ni];
            uint64_t stream = o->seed + (uint64_t)rep;
            uint64_t *keys = make_keys(stream, n);
            for (int s0 = 0; s0 < ns; s0++) {
                int s = (s0 + rep) % ns;
                double bs = 0;
                amq *f = build_spec(&sp[s], keys, n, stream * 7919 + 17, NULL, &bs, NULL);
                if (!f) { printf("%s,%s,%lu,%d,NA,NA,NA,NA,NA,NA,1\n", sp[s].name, sp[s].label, (unsigned long)n, rep); continue; }
                amq_stats_t st;
                amq_stats(f, &st);
                printf("%s,%s,%lu,%d,%.6f,%.3f,%.3f,%u,%zu,%.4f,%lu\n", sp[s].name, sp[s].label, (unsigned long)n, rep, bs,
                       (double)n / bs / 1e6, bs * 1e9 / (double)n, st.build_tries, st.bytes, st.bits_per_entry,
                       (unsigned long)st.failures);
                fflush(stdout);
                amq_destroy(f);
            }
            free(keys);
        }
}

/* ================================================================== mode: overfill (lost victim) */
static void mode_overfill(const opts_t *o) {
    uint64_t fl[4];
    int nf = parse_list_u64(o->filters[0] ? o->filters : "8,12,16", fl, 4);
    uint64_t nb = o->nbuckets, slots = 4 * nb;
    if (o->header)
        printf("variant,fbits,nbuckets,rep,attempted,reported_ok,reported_failed,first_fail_load,final_load,"
               "lost_victims,false_neg_reported_ok,false_neg_any_reported_ok_pct\n");
    for (int rep = 0; rep < o->reps; rep++)
        for (int fi = 0; fi < nf; fi++)
            for (int v = 0; v < 2; v++) {
                uint32_t fb = (uint32_t)fl[fi];
                uint64_t stream = o->seed + (uint64_t)rep;
                uint64_t *keys = make_keys(stream, slots);
                amq_cuckoo cf;
                amq_cuckoo_init(&cf, nb, fb, 500, v ? AMQ_CF_LOSE_VICTIM : 0, stream * 31 + fb);
                unsigned char *ok = calloc(slots, 1);
                uint64_t nok = 0, first = 0;
                for (uint64_t i = 0; i < slots; i++) {
                    ok[i] = amq_cuckoo_insert(&cf, keys[i]);
                    nok += ok[i];
                    if (!ok[i] && !first) first = i + 1;
                }
                uint64_t fn = 0;
                for (uint64_t i = 0; i < slots; i++) fn += ok[i] && !amq_cuckoo_query(&cf, keys[i]);
                printf("%s,%u,%lu,%d,%lu,%lu,%lu,%.5f,%.5f,%lu,%lu,%.4f\n", v ? "lose_victim" : "rollback", fb,
                       (unsigned long)nb, rep, (unsigned long)slots, (unsigned long)nok, (unsigned long)(slots - nok),
                       first ? (double)(first - 1) / (double)slots : NAN, (double)cf.count / (double)slots,
                       (unsigned long)cf.lost, (unsigned long)fn, 100.0 * (double)fn / (double)nok);
                fflush(stdout);
                free(ok); free(keys);
                amq_free(cf.table, cf.bytes); free(cf.kick_log); free(cf.kick_slot);
            }
}

/* ================================================================== main */
static void usage(void) {
    fprintf(stderr,
            "usage: amqbench <fpr|lookup|threads|cuckoo|build|overfill|timer> [--n 1000000,...] [--filters spec,...]\n"
            "       [--reps R] [--seed S] [--cpu C] [--queries Q] [--neg N] [--shares 0,50,90] [--lat-samples S]\n"
            "       [--threads 1,2,4,8] [--cpus 1,2,...] [--thp default|on|off] [--events mem|branch]\n"
            "       [--nbuckets NB] [--max-load L] [--step S] [--header]\n");
    exit(2);
}
int main(int argc, char **argv) {
    if (argc < 2) usage();
    opts_t o = { .mode = argv[1], .cpu = -1, .reps = 5, .seed = 1, .queries = 4000000, .neg = 10000000,
                 .lat_samples = 200000, .max_load = 1.0, .step = 0.05, .nbuckets = 1u << 21 };
    snprintf(o.nlist, sizeof o.nlist, "1000000");
    snprintf(o.shares, sizeof o.shares, "0,50,90");
    snprintf(o.threads, sizeof o.threads, "1,2,4,8");
    snprintf(o.cpus, sizeof o.cpus, "1,2,3,4,5,6,7,8");
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        const char *v = i + 1 < argc ? argv[i + 1] : NULL;
#define ARG(name) (!strcmp(a, name) && v && (++i, 1))
        if (!strcmp(a, "--header")) o.header = 1;
        else if (ARG("--n")) snprintf(o.nlist, sizeof o.nlist, "%s", v);
        else if (ARG("--filters")) snprintf(o.filters, sizeof o.filters, "%s", v);
        else if (ARG("--reps")) o.reps = atoi(v);
        else if (ARG("--seed")) o.seed = strtoull(v, NULL, 10);
        else if (ARG("--cpu")) o.cpu = atoi(v);
        else if (ARG("--queries")) o.queries = strtoull(v, NULL, 10);
        else if (ARG("--neg")) o.neg = strtoull(v, NULL, 10);
        else if (ARG("--shares")) snprintf(o.shares, sizeof o.shares, "%s", v);
        else if (ARG("--lat-samples")) o.lat_samples = strtoull(v, NULL, 10);
        else if (ARG("--threads")) snprintf(o.threads, sizeof o.threads, "%s", v);
        else if (ARG("--cpus")) snprintf(o.cpus, sizeof o.cpus, "%s", v);
        else if (ARG("--events")) o.events = v;
        else if (ARG("--nbuckets")) o.nbuckets = strtoull(v, NULL, 10);
        else if (ARG("--max-load")) o.max_load = atof(v);
        else if (ARG("--step")) o.step = atof(v);
        else if (ARG("--thp")) o.thp = !strcmp(v, "on") ? AMQ_THP_ON : !strcmp(v, "off") ? AMQ_THP_OFF : AMQ_THP_DEFAULT;
        else usage();
#undef ARG
    }
    if (o.cpu >= 0 && acs_pin_cpu(o.cpu) != 0) fprintf(stderr, "amqbench: could not pin to CPU %d\n", o.cpu);
    amq_set_thp_policy(o.thp);
    calibrate_tsc();
    if (!strcmp(o.mode, "fpr")) mode_fpr(&o);
    else if (!strcmp(o.mode, "lookup")) mode_lookup(&o);
    else if (!strcmp(o.mode, "threads")) mode_threads(&o);
    else if (!strcmp(o.mode, "cuckoo")) mode_cuckoo(&o);
    else if (!strcmp(o.mode, "build")) mode_build(&o);
    else if (!strcmp(o.mode, "overfill")) mode_overfill(&o);
    else if (!strcmp(o.mode, "timer")) mode_timer(&o);
    else usage();
    acs_consume_i64((int64_t)g_sink);
    return 0;
}
