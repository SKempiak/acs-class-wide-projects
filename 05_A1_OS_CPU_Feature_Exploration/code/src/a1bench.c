/*
 * a1bench — SMT co-scheduling and page-size (THP/TLB) microbenchmark for Project A1.
 *
 * A *primary* thread runs one kernel pinned to --cpu; an optional *co-runner* runs another
 * kernel pinned to the SMT sibling (place=sib), to a different physical core (place=other),
 * or both threads run unpinned (place=unpinned, the pitfall). Both threads pass a start
 * barrier, warm up together, and measure over one common window; each keeps running until
 * every thread has closed its window, so the co-runner overlaps the whole measured window
 * (checked from timestamps: column `overlap`). Affinity is verified with sched_getcpu() at the
 * start and end of every window. One perf_event_open group of four user-space events per
 * thread gives cycles (-> effective GHz), IPC and cache/TLB events per op.
 *
 * Memory kernels share one buffer per page policy: one node per 64 B line, linked in a random
 * single-cycle (Sattolo) order. All page policies of the primary use the SAME permutation, so
 * page size is the only difference between them. Page size is verified from /proc/self/smaps
 * (AnonHugePages of the buffer's VMA) and written to every row.
 *
 *   a1bench --kernels chase,gather --bytes 1g --pages 4k,2m \
 *           --co none,chase,fma_indep --place sib,other --reps 5 --ev tlb --header
 *
 * Co-runner specs: none | <kernel>[@<bytes>][:<pages>]  (pages default to the primary's pages,
 * bytes to --co-bytes, which defaults to --bytes; every memory co-runner spec gets its own
 * buffer with its own permutation).
 * --ev takes a list of event sets (e.g. tlb,stlb): every configuration is measured once per set
 * per repetition; counter columns are the union of all events (nan when not in the row's set).
 * Configurations are interleaved: rep r runs every configuration once, in reversed order on
 * odd reps, so slow drift (turbo, temperature) spreads over all configurations.
 * --gpe-sync 0 (default, free-running) | 1: 1 starts every window right after an ACPI GPE burst (a1_gpe_sync in
 * a1.h); column `gpe` = events inside the window (0 = undisturbed).
 */
#include "a1.h"

#define MAXL 16

typedef struct { int kernel; int pages; /* -1 = same as primary */ size_t bytes; } co_spec;

static int split_list(char *s, char **out, int max) {
    int n = 0;
    for (char *tok = strtok(s, ","); tok && n < max; tok = strtok(NULL, ",")) out[n++] = tok;
    return n;
}

static void usage(void) {
    fprintf(stderr,
            "usage: a1bench [--kernels k1,k2] [--bytes N] [--pages 4k,2m] [--co none,chase@1g:4k,fma_indep]\n"
            "               [--co-bytes N] [--place sib,other,unpinned] [--cpu 2] [--sib C] [--other C]\n"
            "               [--reps 5] [--ms 250] [--warm-ms 50] [--ev cache,tlb,stlb,mem|none]\n"
            "               [--seed S] [--tag name] [--gpe-sync 1|0] [--header]\n");
    exit(2);
}

typedef struct { int used; a1_buf b; double touch_s; long thp_kib, rss_kib; } bufslot;

static void touch_and_build(bufslot *s, size_t bytes, int pages, const uint32_t *order) {
    s->b = a1_alloc(bytes, pages);
    double t0 = acs_now_sec();
    for (size_t o = 0; o < s->b.len; o += 4096) s->b.ptr[o] = 0;   /* first touch, sequential */
    s->touch_s = acs_now_sec() - t0;
    if (order) a1_build_chain(&s->b, bytes, order);
    a1_vma_thp_kib(s->b.ptr, &s->thp_kib, &s->rss_kib);
    s->used = 1;
}

/* Counter values of one thread mapped onto the union of all events (nan = not counted). */
static void print_events(const a1_thread *t, int evset, double per) {
    for (int e = 0; e < A1_NEV; e++) {
        double v = NAN;
        if (evset >= 0)
            for (int i = 0; i < A1_GRP; i++)
                if (!strcmp(a1_evsets[evset].ev[i], a1_events[e].name)) v = t->ctr[i] / per;
        printf(",%.6g", v);
    }
}
static double ev_value(const a1_thread *t, int evset, const char *name) {
    if (evset < 0) return NAN;
    for (int i = 0; i < A1_GRP; i++) if (!strcmp(a1_evsets[evset].ev[i], name)) return t->ctr[i];
    return NAN;
}

int main(int argc, char **argv) {
    char kernels_s[256] = "chase", pages_s[64] = "2m", co_s[512] = "none", place_s[64] = "sib,other";
    char ev_s[64] = "cache", tag[64] = "run";
    size_t bytes = 1 << 20, co_bytes = 0;
    int cpu = 2, sib = -2, other = -2, reps = 5, header = 0;
    double ms = 250, warm_ms = 50;
    uint64_t seed = 20261210;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        const char *v = (i + 1 < argc) ? argv[i + 1] : NULL;
#define OPT(name) (!strcmp(a, name) && v && (i++, 1))
        if (OPT("--kernels")) snprintf(kernels_s, sizeof kernels_s, "%s", v);
        else if (OPT("--bytes")) bytes = a1_parse_size(v);
        else if (OPT("--pages")) snprintf(pages_s, sizeof pages_s, "%s", v);
        else if (OPT("--co")) snprintf(co_s, sizeof co_s, "%s", v);
        else if (OPT("--co-bytes")) co_bytes = a1_parse_size(v);
        else if (OPT("--place")) snprintf(place_s, sizeof place_s, "%s", v);
        else if (OPT("--cpu")) cpu = atoi(v);
        else if (OPT("--sib")) sib = atoi(v);
        else if (OPT("--other")) other = atoi(v);
        else if (OPT("--reps")) reps = atoi(v);
        else if (OPT("--ms")) ms = atof(v);
        else if (OPT("--warm-ms")) warm_ms = atof(v);
        else if (OPT("--ev")) snprintf(ev_s, sizeof ev_s, "%s", v);
        else if (OPT("--seed")) seed = strtoull(v, NULL, 10);
        else if (OPT("--tag")) snprintf(tag, sizeof tag, "%s", v);
        else if (OPT("--gpe-sync")) a1_gpe_do_sync = atoi(v);
        else if (!strcmp(a, "--header")) header = 1;
        else usage();
#undef OPT
    }
    if (!co_bytes) co_bytes = bytes;
    if (sib == -2) sib = a1_sibling_of(cpu);
    if (other == -2) other = cpu + 1;

    char *kl[MAXL], *pl[MAXL], *cl[MAXL], *ql[MAXL], *el[MAXL];
    int nk = split_list(kernels_s, kl, MAXL), np = split_list(pages_s, pl, MAXL);
    int nc = split_list(co_s, cl, MAXL), nq = split_list(place_s, ql, MAXL);
    int ne = split_list(ev_s, el, MAXL);
    int kernels[MAXL], pages[MAXL], evsets[MAXL];
    co_spec co[MAXL];
    int need_mem = 0;
    for (int i = 0; i < nk; i++) { kernels[i] = a1_parse_kernel(kl[i]); need_mem |= a1_kernel_uses_mem(kernels[i]); }
    for (int i = 0; i < np; i++) pages[i] = a1_parse_pages(pl[i]);
    for (int i = 0; i < ne; i++) evsets[i] = strcmp(el[i], "none") ? a1_parse_evset(el[i]) : -1;
    for (int i = 0; i < nc; i++) {
        char *colon = strchr(cl[i], ':');
        co[i].pages = -1;
        if (colon) { *colon = 0; co[i].pages = a1_parse_pages(colon + 1); }
        char *at = strchr(cl[i], '@');
        co[i].bytes = co_bytes;
        if (at) { *at = 0; co[i].bytes = a1_parse_size(at + 1); }
        co[i].kernel = a1_parse_kernel(cl[i]);
    }
    for (int i = 0; i < nq; i++)
        if (strcmp(ql[i], "sib") && strcmp(ql[i], "other") && strcmp(ql[i], "unpinned")) usage();

    cpu_set_t orig_mask;
    CPU_ZERO(&orig_mask);
    sched_getaffinity(0, sizeof orig_mask, &orig_mask);
    /* Build on the primary CPU (never on the shared development CPUs). */
    if (acs_pin_cpu(cpu) != 0) fprintf(stderr, "warning: could not pin builder to CPU %d\n", cpu);

    /* Primary buffers: one per page policy, same permutation, so page size is the only difference. */
    static bufslot pbuf[4], cbuf[MAXL][4];
    if (need_mem) {
        size_t n = bytes / A1_LINE;
        uint32_t *order = malloc(n * sizeof *order);
        if (!order) a1_die("order alloc");
        a1_sattolo(order, n, seed);
        for (int i = 0; i < np; i++)
            if (!pbuf[pages[i]].used) touch_and_build(&pbuf[pages[i]], bytes, pages[i], order);
        free(order);
    }
    /* Co-runner buffers: one per (spec, page policy), each with its own permutation. */
    for (int i = 0; i < nc; i++) {
        if (!a1_kernel_uses_mem(co[i].kernel)) continue;
        size_t n = co[i].bytes / A1_LINE;
        uint32_t *order = malloc(n * sizeof *order);
        if (!order) a1_die("order alloc");
        a1_sattolo(order, n, seed + 7919 + (uint64_t)i);
        for (int j = 0; j < np; j++) {
            int p = co[i].pages >= 0 ? co[i].pages : pages[j];
            if (!cbuf[i][p].used) touch_and_build(&cbuf[i][p], co[i].bytes, p, order);
        }
        free(order);
    }

    const double tsc_ghz = a1_tsc_ghz();
    /* Configuration list. */
    typedef struct { int k, p, c, e; const char *place; } cfg;
    static cfg cfgs[4096];
    int ncfg = 0;
    for (int ki = 0; ki < nk; ki++)
        for (int pi = 0; pi < (a1_kernel_uses_mem(kernels[ki]) ? np : 1); pi++)
            for (int ci = 0; ci < nc; ci++)
                for (int ei = 0; ei < ne; ei++) {
                    if (co[ci].kernel == K_NONE) { cfgs[ncfg++] = (cfg){ki, pi, ci, ei, "alone"}; continue; }
                    for (int qi = 0; qi < nq && ncfg < 4096; qi++) cfgs[ncfg++] = (cfg){ki, pi, ci, ei, ql[qi]};
                }

    if (header) {
        printf("tag,rep,kernel,bytes,pages,co_kernel,co_bytes,co_pages,place,cpu,co_cpu,"
               "cpu_start,cpu_end,co_cpu_start,co_cpu_end,same_core,pin_ok,secs,ops,ns_per_op,mops,ghz,ipc");
        for (int e = 0; e < A1_NEV; e++) printf(",%s_per_op", a1_events[e].name);
        printf(",cover,co_ns_per_op,co_mops,co_ghz");
        for (int e = 0; e < A1_NEV; e++) printf(",co_%s_per_op", a1_events[e].name);
        printf(",run_frac,core_ghz,co_run_frac,co_core_ghz,tsc_ghz");
        printf(",overlap,co_overlap,ctxsw,co_ctxsw,thp_kib,buf_kib,co_thp_kib,co_buf_kib,touch_s,evset,gpe\n");
    }

    for (int r = 0; r < reps; r++) {
        for (int ii = 0; ii < ncfg; ii++) {
            const cfg *g = &cfgs[(r & 1) ? ncfg - 1 - ii : ii];
            int k = kernels[g->k], p = a1_kernel_uses_mem(k) ? pages[g->p] : -1;
            int evset = evsets[g->e];
            const co_spec *cs = &co[g->c];
            int ck = cs->kernel;
            int cp = a1_kernel_uses_mem(ck) ? (cs->pages >= 0 ? cs->pages : (p >= 0 ? p : pages[0])) : -1;
            const bufslot *cb = cp >= 0 ? &cbuf[g->c][cp] : NULL;
            int pinned = strcmp(g->place, "unpinned") != 0;
            int ccpu = !strcmp(g->place, "sib") ? sib : !strcmp(g->place, "other") ? other : -1;
            a1_thread th[2];
            memset(th, 0, sizeof th);
            th[0].kernel = k; th[0].cpu = pinned ? cpu : -1; th[0].evset = evset;
            th[0].seed = seed + (uint64_t)r;
            if (p >= 0) { th[0].base = pbuf[p].b.ptr; th[0].bytes = bytes; }
            int nth = 1;
            if (ck != K_NONE) {
                th[1].kernel = ck; th[1].cpu = ccpu; th[1].evset = evset; th[1].seed = seed + 1000 + (uint64_t)r;
                if (cb) { th[1].base = cb->b.ptr; th[1].bytes = cs->bytes; }
                nth = 2;
            }
            /* Pitfall mode: restore the process mask the run script gave us (taskset) before the
             * threads are created, so they inherit it and the scheduler places them. */
            if (!pinned) sched_setaffinity(0, sizeof orig_mask, &orig_mask);
            long gpe = a1_measure(th, nth, warm_ms / 1e3, ms / 1e3);
            if (!pinned) acs_pin_cpu(cpu);
            const a1_thread *P = &th[0], *C = &th[1];
            double secs = P->t1 - P->t0;
            int same_core = nth == 2 ? (a1_core_of(P->cpu_start) == a1_core_of(C->cpu_start)) : -1;
            int pin_ok = P->pin_ok && (!pinned || (P->cpu_start == cpu && P->cpu_end == cpu));
            if (nth == 2) pin_ok = pin_ok && C->pin_ok && (!pinned || (C->cpu_start == ccpu && C->cpu_end == ccpu));
            double cyc = ev_value(P, evset, "cycles"), ins = ev_value(P, evset, "instr");
            printf("%s,%d,%s,%zu,%s,%s,%zu,%s,%s,%d,%d,%d,%d,%d,%d,%d,%d,%.6f,%llu,%.5f,%.3f,%.4f,%.4f",
                   tag, r, a1_kernel_names[k], p >= 0 ? bytes : 0, p >= 0 ? a1_page_names[p] : "na",
                   a1_kernel_names[ck], cp >= 0 ? cs->bytes : 0, cp >= 0 ? a1_page_names[cp] : "na", g->place,
                   pinned ? cpu : -1, ccpu, P->cpu_start, P->cpu_end, nth == 2 ? C->cpu_start : -1,
                   nth == 2 ? C->cpu_end : -1, same_core, pin_ok, secs, (unsigned long long)P->ops,
                   secs * 1e9 / (double)P->ops, (double)P->ops / secs / 1e6, cyc / secs / 1e9, ins / cyc);
            print_events(P, evset, (double)P->ops);
            printf(",%.4f", P->cover);
            if (nth == 2) {
                double cs2 = C->t1 - C->t0;
                printf(",%.5f,%.3f,%.4f", cs2 * 1e9 / (double)C->ops, (double)C->ops / cs2 / 1e6,
                       ev_value(C, evset, "cycles") / cs2 / 1e9);
                print_events(C, evset, (double)C->ops);
            } else {
                printf(",nan,nan,nan");
                for (int e = 0; e < A1_NEV; e++) printf(",nan");
            }
            /* run_frac: share of the window the thread ran user code (ref-cycles at TSC rate);
             * core_ghz: cycles per ref-cycle x TSC rate = actual clock while running. */
            printf(",%.4f,%.4f", P->ref / (secs * tsc_ghz * 1e9), ev_value(P, evset, "cycles") / P->ref * tsc_ghz);
            if (nth == 2) {
                double cs2 = C->t1 - C->t0;
                printf(",%.4f,%.4f", C->ref / (cs2 * tsc_ghz * 1e9), ev_value(C, evset, "cycles") / C->ref * tsc_ghz);
            } else printf(",nan,nan");
            printf(",%.4f", tsc_ghz);
            if (nth == 2) printf(",%.4f,%.4f", a1_overlap(P, C), a1_overlap(C, P));
            else printf(",nan,nan");
            printf(",%ld,%ld,%ld,%ld,%ld,%ld,%.4f,%s,%ld\n", P->nvcsw + P->nivcsw,
                   nth == 2 ? C->nvcsw + C->nivcsw : -1,
                   p >= 0 ? pbuf[p].thp_kib : -1, p >= 0 ? (long)(pbuf[p].b.len / 1024) : -1,
                   cb ? cb->thp_kib : -1, cb ? (long)(cb->b.len / 1024) : -1,
                   p >= 0 ? pbuf[p].touch_s : NAN, evset >= 0 ? a1_evsets[evset].name : "none", gpe);
            fflush(stdout);
        }
    }
    for (int i = 0; i < 4; i++) {
        if (pbuf[i].used) a1_free(&pbuf[i].b);
        for (int c = 0; c < MAXL; c++) if (cbuf[c][i].used) a1_free(&cbuf[c][i].b);
    }
    return 0;
}
