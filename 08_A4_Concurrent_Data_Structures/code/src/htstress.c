/*
 * htstress — functional and randomized multi-threaded stress tests for ht.c.
 *
 *   seq       single thread, random insert/find/erase vs. a sequential reference (flat arrays);
 *             every return value and every found value must match.
 *   disjoint  T threads, thread t owns the keys k = t (mod T): each thread checks every result
 *             against its private sequential reference (deterministic), and the final table must
 *             equal the union of the references.
 *   overlap   T threads hammer a small shared key range (contended stripes). Each thread logs, per
 *             key, its successful inserts-of-a-new-key and successful erases. Because the table is
 *             linearizable per key, the global history of a key alternates insert, erase, insert...
 *             starting from absent, so for every key: net = sum(new inserts) - sum(erases) must be 0
 *             or 1 and must equal its final presence. Found values must carry their own key (no
 *             misrouted or torn values), and the final value of a key must have been written by
 *             some insert of that key. A reader thread calls ht_size() concurrently.
 *             These per-key checks are run at E quiescent checkpoints (--epochs; all workers park
 *             at a barrier), not only at the end: a transient duplicate key (the check-then-act
 *             bug) is later "repaired" by an erase that removes one copy, so a final-state-only
 *             check can miss it (we measured that it did; see AI_NOTES.md).
 *   insrace   T threads insert the same 16*R keys in the same order simultaneously (no erases),
 *             N rounds: every key must be reported "new" exactly once and be present once.
 * Every test ends with ht_check() (invariants I1-I3, ht.h) and ht_size() == number of nodes.
 * Prints one PASS/FAIL line per test; exit status = number of failures.
 */
#define _GNU_SOURCE
#include "benchutil.h"
#include "ht.h"

#include <getopt.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAGIC 0x5a5a5a5a00000000ULL
#define MAXT 64

static ht_config CFG;
static int nfail;

static void report(const char *test, int ok, const char *fmt, const char *detail) {
    printf("%s %-8s strategy=%-7s S=%-5zu pad=%-3zu alloc=%-6s %s%s\n", ok ? "PASS" : "FAIL", test,
           ht_strategy_name(CFG.strategy), CFG.strategy == HT_COARSE ? (size_t)1 : CFG.nstripes, CFG.pad,
           CFG.alloc == HT_ALLOC_POOL ? "pool" : "malloc", fmt, detail ? detail : "");
    if (!ok) nfail++;
    fflush(stdout);
}

/* ------------------------------------------------------------------ seq */
static void test_seq(uint64_t ops, uint64_t seed) {
    enum { R = 4096 };
    ht_config c = CFG; c.nbuckets = 1000;   /* not a power of two: exercises the range reduction */
    if (c.nstripes > 512) c.nstripes = 512;
    ht_table *t = ht_create(&c);
    static unsigned char present[R];
    static ht_value ref[R];
    memset(present, 0, sizeof present);
    uint64_t rng = seed;
    char msg[256] = "";
    int ok = 1;
    for (uint64_t i = 0; i < ops && ok; i++) {
        uint64_t r = splitmix64(&rng);
        uint64_t k = (r >> 20) % R;
        int op = (int)(r % 3);
        ht_value v = {k ^ MAGIC, i}, got;
        if (op == 0) {
            int e = !present[k], g = ht_insert(t, k, v);
            if (g != e) { snprintf(msg, sizeof msg, "insert(%llu) returned %d, want %d", (unsigned long long)k, g, e); ok = 0; }
            present[k] = 1; ref[k] = v;
        } else if (op == 1) {
            int g = ht_find(t, k, &got);
            if (g != present[k] || (g && (got.a != ref[k].a || got.b != ref[k].b))) {
                snprintf(msg, sizeof msg, "find(%llu) mismatch", (unsigned long long)k); ok = 0;
            }
        } else {
            int g = ht_erase(t, k);
            if (g != present[k]) { snprintf(msg, sizeof msg, "erase(%llu) returned %d", (unsigned long long)k, g); ok = 0; }
            present[k] = 0;
        }
        if (ok && (i % 4096) == 0) {
            size_t want = 0;
            for (int j = 0; j < R; j++) want += present[j];
            if (ht_size(t) != want) { snprintf(msg, sizeof msg, "size %zu want %zu", ht_size(t), want); ok = 0; }
        }
    }
    size_t want = 0;
    for (int j = 0; j < R && ok; j++) {
        want += present[j];
        ht_value got;
        int g = ht_find(t, (uint64_t)j, &got);
        if (g != present[j] || (g && got.b != ref[j].b)) { snprintf(msg, sizeof msg, "final key %d mismatch", j); ok = 0; }
    }
    if (ok && ht_check(t, msg, sizeof msg)) ok = 0;
    if (ok && ht_count_nodes(t) != want) { snprintf(msg, sizeof msg, "nodes %zu want %zu", ht_count_nodes(t), want); ok = 0; }
    char d[64]; snprintf(d, sizeof d, " ops=%llu final_size=%zu", (unsigned long long)ops, want);
    report("seq", ok, ok ? d : "", ok ? NULL : msg);
    ht_destroy(t);
}

/* ------------------------------------------------------------------ disjoint */
typedef struct {
    int id, T;
    ht_table *t;
    uint64_t ops, seed, R;
    unsigned char *present;   /* indexed by key / T */
    ht_value *ref;
    int ok;
    char msg[160];
} dctx;

static void *disjoint_thread(void *arg) {
    dctx *d = arg;
    uint64_t rng = d->seed, per = d->R / d->T;
    d->ok = 1;
    for (uint64_t i = 0; i < d->ops && d->ok; i++) {
        uint64_t r = splitmix64(&rng);
        uint64_t j = (r >> 20) % per, k = j * d->T + d->id;   /* key owned by this thread */
        ht_value v = {k ^ MAGIC, ((uint64_t)d->id << 40) | i}, got;
        switch (r % 3) {
        case 0: {
            int g = ht_insert(d->t, k, v);
            if (g != !d->present[j]) { snprintf(d->msg, sizeof d->msg, "T%d insert(%llu)=%d", d->id, (unsigned long long)k, g); d->ok = 0; }
            d->present[j] = 1; d->ref[j] = v; break; }
        case 1: {
            int g = ht_find(d->t, k, &got);
            if (g != d->present[j] || (g && got.b != d->ref[j].b)) { snprintf(d->msg, sizeof d->msg, "T%d find(%llu)", d->id, (unsigned long long)k); d->ok = 0; }
            break; }
        default: {
            int g = ht_erase(d->t, k);
            if (g != d->present[j]) { snprintf(d->msg, sizeof d->msg, "T%d erase(%llu)=%d", d->id, (unsigned long long)k, g); d->ok = 0; }
            d->present[j] = 0; }
        }
    }
    return NULL;
}

static void test_disjoint(int T, uint64_t ops, uint64_t seed) {
    uint64_t R = (uint64_t)T * 2048;
    ht_config c = CFG; c.nbuckets = R / 2;
    ht_table *t = ht_create(&c);
    dctx d[MAXT];
    pthread_t th[MAXT];
    for (int i = 0; i < T; i++) {
        d[i] = (dctx){.id = i, .T = T, .t = t, .ops = ops, .seed = seed + 7919 * (uint64_t)i, .R = R};
        d[i].present = calloc(R / T, 1);
        d[i].ref = calloc(R / T, sizeof(ht_value));
        pthread_create(&th[i], NULL, disjoint_thread, &d[i]);
    }
    for (int i = 0; i < T; i++) pthread_join(th[i], NULL);
    int ok = 1;
    char msg[256] = "";
    size_t want = 0;
    for (int i = 0; i < T; i++) if (!d[i].ok) { ok = 0; snprintf(msg, sizeof msg, "%s", d[i].msg); }
    for (int i = 0; i < T && ok; i++)
        for (uint64_t j = 0; j < R / T && ok; j++) {
            uint64_t k = j * T + i;
            ht_value got;
            int g = ht_find(t, k, &got);
            want += d[i].present[j];
            if (g != d[i].present[j] || (g && got.b != d[i].ref[j].b)) { ok = 0; snprintf(msg, sizeof msg, "final key %llu", (unsigned long long)k); }
        }
    if (ok && ht_check(t, msg, sizeof msg)) ok = 0;
    if (ok && ht_count_nodes(t) != want) { ok = 0; snprintf(msg, sizeof msg, "%zu nodes, want %zu", ht_count_nodes(t), want); }
    char det[96];
    snprintf(det, sizeof det, " T=%d ops/thread=%llu final_size=%zu", T, (unsigned long long)ops, want);
    report("disjoint", ok, ok ? det : "", ok ? NULL : msg);
    for (int i = 0; i < T; i++) { free(d[i].present); free(d[i].ref); }
    ht_destroy(t);
}

/* ------------------------------------------------------------------ overlap */
typedef struct {
    int id, T, epochs;
    ht_table *t;
    uint64_t ops, seed, R;
    uint32_t *ins_new, *erased;   /* per key */
    int ok;
    char msg[160];
} octx;
static atomic_int overlap_done;
static atomic_size_t size_reads;
static pthread_barrier_t ebar;
static octx *OC;                  /* all thread contexts, for the checkpoint */
static int ep_fail_epoch;         /* first epoch whose checkpoint failed (-1 = none) */
static char ep_msg[256];

typedef struct { uint64_t R; int T; uint64_t ops; unsigned char *seen; int bad; char *msg; } fectx;
static void final_visit(uint64_t k, ht_value v, void *arg) {
    fectx *f = arg;
    uint64_t tid = v.b >> 40, seq = v.b & ((1ULL << 40) - 1);
    if (k >= f->R || v.a != (k ^ MAGIC) || tid >= (uint64_t)f->T || seq == 0 || seq > f->ops) {
        if (!f->bad) snprintf(f->msg, 160, "value of key %llu not written by an insert of it", (unsigned long long)k);
        f->bad = 1; return;
    }
    if (f->seen[k] < 255) f->seen[k]++;
}

/* Quiescent checkpoint (all workers parked at the barrier): for every key, net successful
 * inserts-of-new minus erases must be 0 or 1 and equal the number of nodes holding the key; plus
 * I1-I3 and ht_size(). Returns 0 if consistent. */
static int checkpoint(ht_table *t, int T, uint64_t R, uint64_t ops, char *msg, size_t ml, size_t *present_out) {
    unsigned char *seen = calloc(R, 1);
    fectx f = {R, T, ops, seen, 0, msg};
    int ok = 1;
    ht_foreach(t, final_visit, &f);
    if (f.bad) ok = 0;
    size_t present = 0;
    for (uint64_t k = 0; k < R && ok; k++) {
        long net = 0;
        for (int i = 0; i < T; i++) { net += OC[i].ins_new[k]; net -= OC[i].erased[k]; }
        if (net != 0 && net != 1) { ok = 0; snprintf(msg, ml, "key %llu: net inserts-erases = %ld", (unsigned long long)k, net); }
        else if (seen[k] != net) { ok = 0; snprintf(msg, ml, "key %llu: net %ld but present %d times", (unsigned long long)k, net, seen[k]); }
        present += seen[k];
    }
    if (ok && ht_check(t, msg, ml)) ok = 0;
    if (ok && ht_size(t) != present) { ok = 0; snprintf(msg, ml, "ht_size()=%zu but %zu keys present", ht_size(t), present); }
    free(seen);
    if (present_out) *present_out = present;
    return ok ? 0 : -1;
}

static void *overlap_thread(void *arg) {
    octx *o = arg;
    uint64_t rng = o->seed, per = o->ops / o->epochs, i = 0;
    o->ok = 1;
    for (int e = 0; e < o->epochs; e++) {
        uint64_t end = (e == o->epochs - 1) ? o->ops : i + per;
        for (; i < end; i++) {
            uint64_t r = splitmix64(&rng);
            uint64_t k = (r >> 20) % o->R;
            ht_value v = {k ^ MAGIC, ((uint64_t)o->id << 40) | (i + 1)}, got;
            switch (r % 3) {
            case 0: if (ht_insert(o->t, k, v)) o->ins_new[k]++; break;
            case 1:
                if (ht_find(o->t, k, &got) && got.a != (k ^ MAGIC) && o->ok) {
                    o->ok = 0; snprintf(o->msg, sizeof o->msg, "find(%llu) returned a value of key %llu",
                                        (unsigned long long)k, (unsigned long long)(got.a ^ MAGIC));
                }
                break;
            default: if (ht_erase(o->t, k)) o->erased[k]++; break;
            }
        }
        /* epoch checkpoint: everyone parks, thread 0 checks the quiescent table */
        pthread_barrier_wait(&ebar);
        if (o->id == 0 && ep_fail_epoch < 0) {
            char m[256];
            if (checkpoint(o->t, o->T, o->R, o->ops, m, sizeof m, NULL)) {
                ep_fail_epoch = e; snprintf(ep_msg, sizeof ep_msg, "epoch %d/%d: %.200s", e + 1, o->epochs, m);
            }
        }
        pthread_barrier_wait(&ebar);
    }
    return NULL;
}
static void *size_reader(void *arg) {
    ht_table *t = arg;
    size_t sink = 0, n = 0;
    while (!atomic_load(&overlap_done)) { sink += ht_size(t); n++; }
    atomic_store(&size_reads, n);
    return (void *)(uintptr_t)(sink & 1);
}

static void test_overlap(int T, uint64_t R, uint64_t ops, uint64_t seed, int epochs) {
    ht_config c = CFG; c.nbuckets = R;
    if (c.nstripes > R) c.nstripes = R;
    ht_table *t = ht_create(&c);
    octx o[MAXT];
    pthread_t th[MAXT], rd;
    if (epochs < 1) epochs = 1;
    OC = o; ep_fail_epoch = -1; ep_msg[0] = 0;
    pthread_barrier_init(&ebar, NULL, (unsigned)T);
    atomic_store(&overlap_done, 0);
    pthread_create(&rd, NULL, size_reader, t);
    for (int i = 0; i < T; i++) {
        o[i] = (octx){.id = i, .T = T, .epochs = epochs, .t = t, .ops = ops, .seed = seed * 31 + (uint64_t)i, .R = R};
        o[i].ins_new = calloc(R, sizeof(uint32_t));
        o[i].erased = calloc(R, sizeof(uint32_t));
    }
    for (int i = 0; i < T; i++) pthread_create(&th[i], NULL, overlap_thread, &o[i]);
    for (int i = 0; i < T; i++) pthread_join(th[i], NULL);
    atomic_store(&overlap_done, 1);
    pthread_join(rd, NULL);
    pthread_barrier_destroy(&ebar);

    int ok = 1;
    char msg[256] = "";
    size_t present = 0, succ = 0;
    for (int i = 0; i < T; i++) if (!o[i].ok) { ok = 0; snprintf(msg, sizeof msg, "%s", o[i].msg); }
    if (ok && ep_fail_epoch >= 0) { ok = 0; snprintf(msg, sizeof msg, "%s", ep_msg); }
    if (ok && checkpoint(t, T, R, ops, msg, sizeof msg, &present)) ok = 0;   /* final state */
    for (int i = 0; i < T; i++) for (uint64_t k = 0; k < R; k++) succ += o[i].ins_new[k] + o[i].erased[k];
    char det[160];
    snprintf(det, sizeof det, " T=%d keys=%llu ops/thread=%llu epochs=%d successful_writes=%zu size_reads=%zu",
             T, (unsigned long long)R, (unsigned long long)ops, epochs, succ, atomic_load(&size_reads));
    report("overlap", ok, ok ? det : "", ok ? NULL : msg);
    for (int i = 0; i < T; i++) { free(o[i].ins_new); free(o[i].erased); }
    ht_destroy(t);
}

/* ------------------------------------------------------------------ insrace
 * All T threads insert the SAME keys 0..R-1 in the same order at the same time (no erases), for
 * several rounds. Exactly one insert of each key may report "new", and each key must be present
 * exactly once; with no erases a duplicate cannot be repaired before the check. Thread 0 checks and
 * empties the table between rounds. This is the targeted test for check-then-act insert bugs. */
typedef struct { int id; ht_table *t; uint64_t R; int rounds; uint32_t *newc; } ictx;
static pthread_barrier_t ibar;
static ictx *IC;
static int ins_T, ins_fail_round;
static char ins_msg[256];
static void *insrace_thread(void *arg) {
    ictx *c = arg;
    for (int r = 0; r < c->rounds; r++) {
        pthread_barrier_wait(&ibar);
        for (uint64_t k = 0; k < c->R; k++) {
            ht_value v = {k ^ MAGIC, ((uint64_t)c->id << 40) | 1};
            if (ht_insert(c->t, k, v)) c->newc[k]++;
        }
        pthread_barrier_wait(&ibar);
        if (c->id == 0) {
            if (ins_fail_round < 0) {
                char m[200] = "";
                for (uint64_t k = 0; k < c->R && !m[0]; k++) {
                    uint32_t tot = 0;
                    for (int i = 0; i < ins_T; i++) { tot += IC[i].newc[k]; IC[i].newc[k] = 0; }
                    if (tot != 1) snprintf(m, sizeof m, "key %llu reported new by %u inserts", (unsigned long long)k, tot);
                }
                if (!m[0] && ht_check(c->t, m, sizeof m) == 0 && ht_size(c->t) != c->R)
                    snprintf(m, sizeof m, "size %zu != %llu", ht_size(c->t), (unsigned long long)c->R);
                if (m[0]) { ins_fail_round = r; snprintf(ins_msg, sizeof ins_msg, "round %d/%d: %s", r + 1, c->rounds, m); }
            }
            for (uint64_t k = 0; k < c->R; k++) while (ht_erase(c->t, k)) { }   /* also removes duplicates */
            for (int i = 0; i < ins_T; i++) memset(IC[i].newc, 0, c->R * sizeof(uint32_t));
        }
        pthread_barrier_wait(&ibar);
    }
    return NULL;
}
static void test_insrace(int T, uint64_t R, int rounds) {
    ht_config c = CFG; c.nbuckets = R;
    if (c.nstripes > R) c.nstripes = R;
    ht_table *t = ht_create(&c);
    ictx ctx[MAXT];
    pthread_t th[MAXT];
    IC = ctx; ins_T = T; ins_fail_round = -1; ins_msg[0] = 0;
    pthread_barrier_init(&ibar, NULL, (unsigned)T);
    for (int i = 0; i < T; i++) ctx[i] = (ictx){i, t, R, rounds, calloc(R, sizeof(uint32_t))};
    for (int i = 0; i < T; i++) pthread_create(&th[i], NULL, insrace_thread, &ctx[i]);
    for (int i = 0; i < T; i++) pthread_join(th[i], NULL);
    pthread_barrier_destroy(&ibar);
    int ok = ins_fail_round < 0;
    char det[128];
    snprintf(det, sizeof det, " T=%d keys=%llu rounds=%d", T, (unsigned long long)R, rounds);
    report("insrace", ok, ok ? det : "", ok ? NULL : ins_msg);
    for (int i = 0; i < T; i++) free(ctx[i].newc);
    ht_destroy(t);
}

int main(int argc, char **argv) {
    CFG = (ht_config){.strategy = HT_STRIPED, .nbuckets = 1, .nstripes = 64, .pad = 64,
                      .size_mode = HT_SIZE_STRIPE, .alloc = HT_ALLOC_POOL};
    const char *test = "all";
    int T = 4;
    uint64_t ops = 200000, keys = 64, seed = 1;
    int epochs = 200, rounds = 50;
    static struct option lo[] = {{"strategy", 1, 0, 's'}, {"stripes", 1, 0, 'S'}, {"pad", 1, 0, 'p'},
                                 {"alloc", 1, 0, 'a'}, {"size-mode", 1, 0, 'm'}, {"threads", 1, 0, 't'},
                                 {"ops", 1, 0, 'o'}, {"keys", 1, 0, 'k'}, {"seed", 1, 0, 'x'},
                                 {"test", 1, 0, 'T'}, {"epochs", 1, 0, 'e'}, {"rounds", 1, 0, 'R'}, {0, 0, 0, 0}};
    int c;
    while ((c = getopt_long(argc, argv, "", lo, NULL)) != -1) {
        switch (c) {
        case 's': if (ht_strategy_parse(optarg, &CFG.strategy)) return 2; break;
        case 'S': CFG.nstripes = strtoull(optarg, 0, 10); break;
        case 'p': CFG.pad = strtoull(optarg, 0, 10); break;
        case 'a': CFG.alloc = !strcmp(optarg, "malloc") ? HT_ALLOC_MALLOC : HT_ALLOC_POOL; break;
        case 'm': CFG.size_mode = !strcmp(optarg, "global") ? HT_SIZE_GLOBAL : HT_SIZE_STRIPE; break;
        case 't': T = atoi(optarg); break;
        case 'o': ops = (uint64_t)strtod(optarg, 0); break;
        case 'k': keys = strtoull(optarg, 0, 10); break;
        case 'x': seed = strtoull(optarg, 0, 0); break;
        case 'T': test = optarg; break;
        case 'e': epochs = atoi(optarg); break;
        case 'R': rounds = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: htstress [--strategy S] [--stripes N] [--pad 0|64|128] [--alloc pool|malloc]\n"
                            "                [--size-mode stripe|global] [--threads T] [--ops N] [--keys R]\n"
                            "                [--seed X] [--epochs E] [--rounds N]\n"
                            "                [--test seq|disjoint|overlap|insrace|all]\n");
            return 2;
        }
    }
    if (T < 1 || T > MAXT) return 2;
    int all = !strcmp(test, "all");
    if (all || !strcmp(test, "seq"))      test_seq(ops, seed);
    if (all || !strcmp(test, "disjoint")) test_disjoint(T, ops, seed);
    if (all || !strcmp(test, "overlap"))  test_overlap(T, keys, ops, seed, epochs);
    if (all || !strcmp(test, "insrace"))  test_insrace(T, keys * 16, rounds);
    return nfail;
}
