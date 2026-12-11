/*
 * amqtest.c — correctness tests for the AMQ filters (run by `make test`).
 *
 *   amqtest [--quick]      --quick: smaller sizes (used for the ASan/UBSan build)
 *
 * Every check prints one PASS/FAIL line; the summary prints the pass count and the
 * exit status is non-zero if anything failed.
 */
#define _GNU_SOURCE
#include "amq.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_pass, g_fail;
static void check(int ok, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
#include <stdarg.h>
static void check(int ok, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("%s  ", ok ? "PASS" : "FAIL");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    if (ok) g_pass++; else g_fail++;
}

static uint64_t *pos_keys(uint64_t stream, size_t n) {
    uint64_t *k = malloc(n * sizeof *k);
    for (size_t i = 0; i < n; i++) k[i] = amq_pos_key(stream, i);
    return k;
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
/* Acceptance band for a measured FPR: model +-10 % (model error) +- 4 binomial sigma.
 * (A first version used +-35 % + 5 sigma; it let the blocked-Bloom remix bug through,
 * 0.00126 measured vs 0.00100 model, see AI_NOTES.md.) */
static int fpr_ok(double meas, double theory, uint64_t trials) {
    double sigma = sqrt(theory * (1 - theory) / (double)trials);
    return meas <= theory * 1.10 + 4 * sigma + 1e-6 && meas >= theory * 0.90 - 4 * sigma - 1e-6;
}

static const char *cfg_name(const amq_config *c, char *b, size_t l) {
    switch (c->kind) {
    case AMQ_BBLOOM: snprintf(b, l, "bbloom(target %.3g)", c->target_fpr); break;
    case AMQ_BLOOM:  snprintf(b, l, "bloom(target %.3g)", c->target_fpr); break;
    case AMQ_XOR:    snprintf(b, l, "xor%u", c->fbits); break;
    case AMQ_CUCKOO: snprintf(b, l, "cuckoo%u(load<=%.2f)", c->fbits, c->cuckoo_load); break;
    }
    return b;
}

/* no false negatives + FPR close to the model, for one config and size */
static void test_filter(const amq_config *c, size_t n, size_t nneg) {
    char nm[64];
    cfg_name(c, nm, sizeof nm);
    uint64_t *keys = pos_keys(3, n);
    amq *f = amq_create(c, keys, n);
    if (!f) { check(0, "%s n=%zu: build", nm, n); free(keys); return; }
    amq_stats_t s;
    amq_stats(f, &s);
    size_t fn = 0;
    for (size_t i = 0; i < n; i++) fn += !amq_query(f, keys[i]);
    check(fn == 0 && s.failures == 0, "%s n=%zu: no false negatives (%zu FN, %lu failed inserts)", nm, n, fn,
          (unsigned long)s.failures);
    if (n >= 100000) {
        size_t fp = 0;
        for (size_t i = 0; i < nneg; i++) fp += amq_query(f, amq_neg_key(3, i));
        double m = (double)fp / (double)nneg;
        check(fpr_ok(m, s.theory_fpr, nneg), "%s n=%zu: FPR %.5f vs model %.5f (%.2f bits/entry, load %.3f)", nm,
              n, m, s.theory_fpr, s.bits_per_entry, s.load);
    }
    amq_destroy(f);
    free(keys);
}

/* the pitfall variants must be caught by the FPR check (validates the detector itself) */
static void test_pitfall_detectors(size_t n, size_t nneg) {
    uint64_t *keys = pos_keys(3, n);
    amq_config cw = { .kind = AMQ_BBLOOM, .target_fpr = 0.001, .bb_flags = AMQ_BB_WEAK_REMIX, .seed = 1 };
    amq_config cc = { .kind = AMQ_CUCKOO, .fbits = 8, .cuckoo_load = 0.9, .cf_flags = AMQ_CF_CORRELATED, .seed = 1 };
    amq_config *cs[2] = { &cw, &cc };
    const char *nm[2] = { "bbloom 0.1% WEAK_REMIX", "cuckoo8 CORRELATED" };
    for (int c = 0; c < 2; c++) {
        amq *f = amq_create_empty(cs[c], n);
        unsigned char *ok = malloc(n);
        for (size_t i = 0; i < n; i++) ok[i] = amq_insert(f, keys[i]);   /* correlated cuckoo also fails inserts */
        amq_stats_t s;
        amq_stats(f, &s);
        size_t fn = 0, fp = 0;
        for (size_t i = 0; i < n; i++) fn += ok[i] && !amq_query(f, keys[i]);
        free(ok);
        for (size_t i = 0; i < nneg; i++) fp += amq_query(f, amq_neg_key(3, i));
        double m = (double)fp / (double)nneg;
        check(fn == 0 && !fpr_ok(m, s.theory_fpr, nneg),
              "%s (bug demo): no FN among stored keys, FPR %.5f outside the model band (model %.5f, %lu failed inserts)",
              nm[c], m, s.theory_fpr, (unsigned long)s.failures);
        amq_destroy(f);
    }
    free(keys);
}

static void test_cuckoo_delete(uint32_t fbits, size_t n, size_t nneg) {
    amq_config c = { .kind = AMQ_CUCKOO, .fbits = fbits, .cuckoo_load = 0.95, .seed = 11 };
    uint64_t *keys = pos_keys(5, n);
    amq *f = amq_create(&c, keys, n);
    amq_stats_t s;
    amq_stats(f, &s);
    check(s.failures == 0 && f->u.cf.count == n, "cuckoo%u delete: all %zu inserted (load %.3f)", fbits, n, s.load);
    size_t notfound = 0;
    for (size_t i = 0; i < n; i += 2) notfound += (amq_delete(f, keys[i]) != 1);
    check(notfound == 0 && f->u.cf.count == n - (n + 1) / 2, "cuckoo%u delete: every other key deleted (%zu not found)",
          fbits, notfound);
    size_t fn = 0, still = 0;
    for (size_t i = 1; i < n; i += 2) fn += !amq_query(f, keys[i]);
    for (size_t i = 0; i < n; i += 2) still += amq_query(f, keys[i]);
    check(fn == 0, "cuckoo%u delete: remaining half all present (%zu FN)", fbits, fn);
    /* deleted keys now behave like negatives: positive rate ~ FPR at the new load */
    amq_stats(f, &s);
    double rate = (double)still / (double)((n + 1) / 2);
    check(fpr_ok(rate, s.theory_fpr, (n + 1) / 2), "cuckoo%u delete: deleted keys' positive rate %.5f ~ FPR %.5f", fbits,
          rate, s.theory_fpr);
    /* deleting a never-inserted key: returns 0 unless its fingerprint collides (rate ~ FPR); a collision
       removes ANOTHER key's fingerprint, which is the documented hazard of cuckoo delete */
    size_t removed = 0;
    for (size_t i = 0; i < nneg; i++) {
        uint64_t k = amq_neg_key(5, i);
        if (amq_query(f, k)) continue;            /* only keys with no matching fingerprint */
        removed += (amq_delete(f, k) == 1);
    }
    check(removed == 0, "cuckoo%u delete: non-member without matching fingerprint -> returns 0 (%zu removed)", fbits,
          removed);
    /* re-insert the deleted half: all present again */
    size_t fail = 0;
    for (size_t i = 0; i < n; i += 2) fail += !amq_insert(f, keys[i]);
    fn = 0;
    for (size_t i = 0; i < n; i++) fn += !amq_query(f, keys[i]);
    check(fail == 0 && fn == 0, "cuckoo%u delete: re-insert after delete (%zu failed, %zu FN)", fbits, fail, fn);
    /* duplicates: the same key can be stored up to 2*4 = 8 times (multiset), then insert fails */
    amq_config c2 = { .kind = AMQ_CUCKOO, .fbits = fbits, .capacity = 1024, .seed = 1 };
    amq *g = amq_create_empty(&c2, 0);
    int ok = 0;
    for (int i = 0; i < 12; i++) ok += amq_insert(g, 42);
    int del = 0;
    while (amq_delete(g, 42) == 1) del++;
    check(ok == 8 && del == 8 && !amq_query(g, 42), "cuckoo%u duplicates: 8 copies stored, 8 deleted (%d, %d)", fbits,
          ok, del);
    amq_destroy(g);
    amq_destroy(f);
    free(keys);
}

/* fill beyond capacity: failed inserts must not lose anything and must leave the table unchanged */
static void test_cuckoo_overfill(uint32_t fbits, uint64_t nbuckets) {
    amq_config c = { .kind = AMQ_CUCKOO, .fbits = fbits, .capacity = nbuckets * 4, .seed = 21 };
    amq *f = amq_create_empty(&c, 0);
    size_t n = nbuckets * 4;
    uint64_t *keys = pos_keys(7, n);
    unsigned char *ok = calloc(n, 1);
    uint8_t *snap = malloc(f->u.cf.bytes);
    size_t fails = 0, changed = 0, first_fail = 0;
    for (size_t i = 0; i < n; i++) {
        memcpy(snap, f->u.cf.table, f->u.cf.bytes);
        ok[i] = amq_insert(f, keys[i]);
        if (!ok[i]) {
            if (!fails) first_fail = i;
            fails++;
            changed += memcmp(snap, f->u.cf.table, f->u.cf.bytes) != 0;
        }
    }
    size_t fn = 0;
    for (size_t i = 0; i < n; i++) fn += ok[i] && !amq_query(f, keys[i]);
    check(fails > 0 && changed == 0, "cuckoo%u overfill: %zu failed inserts (first at load %.3f), table unchanged by all of them",
          fbits, fails, (double)first_fail / (double)n);
    check(fn == 0, "cuckoo%u overfill: no false negatives among %zu stored keys", fbits, n - fails);
    amq_destroy(f);
    /* the buggy variant must be caught by the same check (validates the detector) */
    c.cf_flags = AMQ_CF_LOSE_VICTIM;
    f = amq_create_empty(&c, 0);
    for (size_t i = 0; i < n; i++) ok[i] = amq_insert(f, keys[i]);
    fn = 0;
    for (size_t i = 0; i < n; i++) fn += ok[i] && !amq_query(f, keys[i]);
    check(fn > 0 && fn <= f->u.cf.lost, "cuckoo%u LOSE_VICTIM (bug demo): detector sees %zu false negatives (%lu victims dropped)",
          fbits, fn, (unsigned long)f->u.cf.lost);
    amq_destroy(f);
    free(snap); free(ok); free(keys);
}

static void test_xor_failure(void) {
    size_t n = 10000;
    uint64_t *keys = pos_keys(9, n);
    keys[n - 1] = keys[0];                                  /* one duplicate key */
    amq_config c = { .kind = AMQ_XOR, .fbits = 8, .xor_max_tries = 5, .seed = 1 };
    amq *f = amq_create(&c, keys, n);
    check(f == NULL, "xor: duplicate key -> build fails after max_tries (%s)", f ? "built!" : "NULL");
    amq_destroy(f);
    keys[n - 1] = amq_pos_key(9, n - 1);
    c.xor_factor = 1.0;                                     /* below the 1.222 peeling threshold */
    f = amq_create(&c, keys, n);
    check(f == NULL, "xor: 1.0 n slots -> build fails (peeling threshold)");
    amq_destroy(f);
    c.xor_factor = 0; c.xor_max_tries = 0;
    f = amq_create(&c, keys, n);
    check(f && f->u.x.tries >= 1, "xor: retries recorded (%u tries)", f ? f->u.x.tries : 0);
    check(f && !amq_insert(f, 123) && amq_delete(f, keys[0]) == -1, "xor: insert/delete refused (static filter)");
    amq_destroy(f);
    uint64_t one = 77;
    f = amq_create(&c, &one, 1);
    check(f && amq_query(f, 77), "xor: n = 1 builds and finds its key");
    amq_destroy(f);
    f = amq_create(&c, NULL, 0);
    check(f != NULL, "xor: n = 0 builds");
    amq_destroy(f);
    /* small n: many retries are expected near the 32-slot additive term; just must build */
    size_t bad = 0;
    for (size_t m = 2; m < 300; m += 7) {
        amq *g = amq_create(&c, keys, m);
        if (!g) { bad++; continue; }
        for (size_t i = 0; i < m; i++) bad += !amq_query(g, keys[i]);
        amq_destroy(g);
    }
    check(bad == 0, "xor: n = 2..300 build and no FN (%zu problems)", bad);
    free(keys);
}

static void test_packing_swar(void) {
    /* 12-bit packing round trip against a reference array */
    uint32_t cap = 100003;
    uint8_t *a = calloc((size_t)cap * 3 / 2 + 16, 1);
    uint16_t *ref = calloc(cap, sizeof *ref);
    uint64_t r = 1;
    for (int it = 0; it < 300000; it++) {
        r = amq_splitmix64(r);
        uint32_t i = (uint32_t)(r % cap), v = (uint32_t)(r >> 40) & 0xfff;
        uint8_t *p = a + ((3 * (uint64_t)i) >> 1);
        uint16_t w; memcpy(&w, p, 2);
        w = (i & 1) ? (uint16_t)((w & 0xf) | (v << 4)) : (uint16_t)((w & 0xf000) | v);
        memcpy(p, &w, 2);
        ref[i] = (uint16_t)v;
    }
    size_t bad = 0;
    for (uint32_t i = 0; i < cap; i++) bad += amq_get12(a, i) != ref[i];
    check(bad == 0, "12-bit packing: get/set round trip over %u slots (%zu mismatches)", cap, bad);
    free(a); free(ref);
    /* SWAR lane match vs naive compare, all widths */
    uint32_t widths[3] = { 8, 12, 16 };
    for (int w = 0; w < 3; w++) {
        amq_cuckoo f;
        amq_cuckoo_init(&f, 1, widths[w], 1, 0, 1);
        size_t mism = 0;
        for (int it = 0; it < 200000; it++) {
            r = amq_splitmix64(r);
            uint64_t word = r & f.bmask;
            uint64_t fp = (amq_splitmix64(r) & f.fmask);
            if (it % 3 == 0) fp = (word >> (((unsigned)it & 3) * widths[w])) & f.fmask;
            int naive = 0;
            for (unsigned s = 0; s < 4; s++) naive |= ((word >> (s * widths[w])) & f.fmask) == fp;
            mism += naive != amq_cf_has(&f, word, fp);
        }
        check(mism == 0, "SWAR lane match == naive compare (f=%u, %zu mismatches)", widths[w], mism);
        amq_free(f.table, f.bytes); free(f.kick_log); free(f.kick_slot);
    }
}

static void test_theory_and_keys(size_t n) {
    /* blocked Bloom is never better than classic at equal bits/entry and k */
    int ok = 1;
    for (double b = 4; b <= 24; b += 2) {
        uint32_t k = amq_bbloom_opt_k(b);
        ok &= amq_theory_bbloom(b, k) >= amq_theory_bloom(b, k) * 0.999;
    }
    check(ok, "model: blocked-Bloom FPR >= classic Bloom FPR for b = 4..24");
    uint32_t k1;
    double b1 = amq_bloom_bits_for(0.01, &k1);
    check(fabs(b1 - 9.585) < 0.01 && k1 == 7, "model: classic Bloom 1%% -> %.3f bits, k=%u (expect 9.585, 7)", b1, k1);
    /* positive / negative streams are disjoint (sorted merge) */
    uint64_t *p = malloc(n * sizeof *p), *q = malloc(n * sizeof *q);
    for (size_t i = 0; i < n; i++) { p[i] = amq_pos_key(1, i); q[i] = amq_neg_key(1, i); }
    qsort(p, n, sizeof *p, cmp_u64);
    qsort(q, n, sizeof *q, cmp_u64);
    size_t dup = 0, overlap = 0;
    for (size_t i = 1; i < n; i++) dup += p[i] == p[i - 1];
    for (size_t i = 0, j = 0; i < n && j < n;) {
        if (p[i] == q[j]) { overlap++; i++; j++; } else if (p[i] < q[j]) i++; else j++;
    }
    check(dup == 0 && overlap == 0, "keys: %zu positives distinct, disjoint from %zu negatives", n, n);
    free(p); free(q);
}

static void test_thp(void) {
    amq_set_thp_policy(AMQ_THP_ON);
    size_t sz = 64u << 20;
    void *a = amq_alloc(sz);
    size_t vma = 0, thp = amq_thp_bytes(a, &vma);
    amq_set_thp_policy(AMQ_THP_OFF);
    void *b = amq_alloc(sz);
    size_t vmb = 0, thpb = amq_thp_bytes(b, &vmb);
    amq_set_thp_policy(AMQ_THP_DEFAULT);
    printf("INFO  THP: MADV_HUGEPAGE region %zu/%zu bytes huge, MADV_NOHUGEPAGE region %zu/%zu bytes huge\n", thp, vma,
           thpb, vmb);
    check(thp != SIZE_MAX && thpb == 0, "THP: smaps readable and MADV_NOHUGEPAGE region has no huge pages");
    amq_free(a, sz); amq_free(b, sz);
}

int main(int argc, char **argv) {
    int quick = argc > 1 && !strcmp(argv[1], "--quick");
    size_t big = quick ? 100000 : 1000000, nneg = quick ? 200000 : 2000000;
    size_t sizes[3] = { 1000, 30000, big };

    test_theory_and_keys(quick ? 200000 : 2000000);
    test_packing_swar();

    amq_config cfgs[] = {
        { .kind = AMQ_BBLOOM, .target_fpr = 0.05, .seed = 1 },
        { .kind = AMQ_BBLOOM, .target_fpr = 0.01, .seed = 1 },
        { .kind = AMQ_BBLOOM, .target_fpr = 0.001, .seed = 1 },
        { .kind = AMQ_BLOOM, .target_fpr = 0.01, .seed = 1 },
        { .kind = AMQ_XOR, .fbits = 8, .seed = 1 },
        { .kind = AMQ_XOR, .fbits = 12, .seed = 1 },
        { .kind = AMQ_XOR, .fbits = 16, .seed = 1 },
        { .kind = AMQ_CUCKOO, .fbits = 8, .cuckoo_load = 0.9, .seed = 1 },
        { .kind = AMQ_CUCKOO, .fbits = 12, .cuckoo_load = 0.9, .seed = 1 },
        { .kind = AMQ_CUCKOO, .fbits = 16, .cuckoo_load = 0.9, .seed = 1 },
    };
    for (size_t c = 0; c < sizeof cfgs / sizeof cfgs[0]; c++)
        for (int s = 0; s < 3; s++) test_filter(&cfgs[c], sizes[s], nneg);

    test_pitfall_detectors(big, nneg);
    for (uint32_t f = 8; f <= 16; f += 4) {
        test_cuckoo_delete(f, quick ? 50000 : 500000, nneg / 4);
        test_cuckoo_overfill(f, quick ? 1024 : 16384);
    }
    test_xor_failure();
    test_thp();

    printf("\namqtest%s: %d passed, %d failed\n", quick ? " --quick" : "", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
