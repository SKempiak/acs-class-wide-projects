/*
 * amq.c — blocked/classic Bloom, XOR and cuckoo filters behind one API (see amq.h).
 */
#define _GNU_SOURCE
#include "amq.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>

/* ================================================================== memory */
#define AMQ_HUGE (2u << 20)
static int g_thp_policy = AMQ_THP_DEFAULT;
void amq_set_thp_policy(int policy) { g_thp_policy = policy; }

static size_t round_up(size_t x, size_t a) { return (x + a - 1) / a * a; }

void *amq_alloc(size_t bytes) {
    size_t len = round_up(bytes ? bytes : 1, AMQ_HUGE);
    uint8_t *raw = mmap(NULL, len + AMQ_HUGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (raw == MAP_FAILED) { perror("amq_alloc: mmap"); abort(); }
    uint8_t *p = (uint8_t *)round_up((uintptr_t)raw, AMQ_HUGE);       /* 2 MiB aligned */
    if (p > raw) munmap(raw, (size_t)(p - raw));
    size_t tail = (size_t)((raw + len + AMQ_HUGE) - (p + len));
    if (tail) munmap(p + len, tail);
    if (g_thp_policy == AMQ_THP_ON) madvise(p, len, MADV_HUGEPAGE);
    else if (g_thp_policy == AMQ_THP_OFF) madvise(p, len, MADV_NOHUGEPAGE);
    memset(p, 0, len);                       /* fault every page in now, not inside a timed loop */
    return p;
}
void amq_free(void *p, size_t bytes) {
    if (p) munmap(p, round_up(bytes ? bytes : 1, AMQ_HUGE));
}

size_t amq_thp_bytes(const void *p, size_t *vma_bytes) {
    FILE *fp = fopen("/proc/self/smaps", "r");
    if (!fp) return SIZE_MAX;
    char line[512];
    int inside = 0;
    size_t thp = SIZE_MAX;
    uintptr_t a = (uintptr_t)p;
    while (fgets(line, sizeof line, fp)) {
        unsigned long lo, hi;
        if (sscanf(line, "%lx-%lx ", &lo, &hi) == 2) {
            /* a mapping header line ("lo-hi perms offset dev inode path") */
            if (inside) break;
            inside = (a >= lo && a < hi);
            if (inside && vma_bytes) *vma_bytes = (size_t)(hi - lo);
            continue;
        }
        unsigned long kb;
        if (inside && sscanf(line, "AnonHugePages: %lu kB", &kb) == 1) { thp = (size_t)kb * 1024; break; }
    }
    fclose(fp);
    return thp;
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
    return (double)ts.tv_sec + 1e-9 * (double)ts.tv_nsec;
}

/* ================================================================== theory / sizing */
double amq_theory_bloom(double b, double k) { return pow(1.0 - exp(-k / b), k); }

/* Blocked Bloom: a key's block holds j keys with j ~ Poisson(512/b); within the block it
 * is a classic Bloom filter with m = 512 bits and j keys:  F = sum_j P(j) (1-(1-1/512)^{kj})^k */
double amq_theory_bbloom(double b, double k) {
    double lam = 512.0 / b;
    int jmax = (int)(lam + 14.0 * sqrt(lam) + 40.0);
    double logp = -lam, sum = 0.0;                     /* log Poisson pmf at j = 0 */
    const double q = log1p(-1.0 / 512.0);
    for (int j = 0; j <= jmax; j++) {
        double inner = pow(-expm1(k * j * q), k);       /* (1-(1-1/512)^{kj})^k */
        sum += exp(logp) * inner;
        logp += log(lam) - log((double)j + 1.0);
    }
    return sum;
}
uint32_t amq_bbloom_opt_k(double b) {
    uint32_t best = 1;
    double bf = 2.0;
    long k0 = lround(b * M_LN2);            /* the optimum is within a few of the classic b ln 2 */
    uint32_t klo = (uint32_t)(k0 > 5 ? k0 - 4 : 1), khi = (uint32_t)(k0 + 4);
    for (uint32_t k = klo; k <= khi; k++) {
        double f = amq_theory_bbloom(b, k);
        if (f < bf) { bf = f; best = k; }
    }
    return best;
}
double amq_bbloom_bits_for(double target, uint32_t *k_out) {
    for (double b = 1.0; b < 64.0; b += 0.01) {
        uint32_t k = amq_bbloom_opt_k(b);
        if (amq_theory_bbloom(b, k) <= target) { if (k_out) *k_out = k; return b; }
    }
    if (k_out) *k_out = 16;
    return 64.0;
}
double amq_bloom_bits_for(double target, uint32_t *k_out) {
    double b = -log(target) / (M_LN2 * M_LN2);
    if (k_out) { long k = lround(b * M_LN2); *k_out = (uint32_t)(k < 1 ? 1 : k); }
    return b;
}

/* ================================================================== blocked Bloom */
int amq_bbloom_init(amq_bbloom *f, uint64_t n, double b, uint32_t k, uint64_t seed, uint32_t flags) {
    memset(f, 0, sizeof *f);
    f->flags = flags;
    if (n == 0) n = 1;
    f->nblocks = (uint64_t)ceil((double)n * b / 512.0);
    if (f->nblocks == 0) f->nblocks = 1;
    if (f->nblocks > UINT32_MAX) return -1;
    f->k = k ? k : amq_bbloom_opt_k(b);
    f->seedmix = amq_splitmix64(seed);
    f->bytes = (size_t)f->nblocks * 64;
    f->bits = amq_alloc(f->bytes);
    return 0;
}
void amq_bbloom_insert(amq_bbloom *f, uint64_t key) {
    uint64_t h = amq_hash(key, f->seedmix);
    uint64_t *blk = f->bits + 8 * amq_reduce32((uint32_t)(h >> 32), (uint32_t)f->nblocks);
    uint64_t x = amq_fmix64(h ^ AMQ_BB_REMIX);
    int left = 7;
    uint32_t round = 0;
    for (uint32_t i = 0; i < f->k; i++) {
        if (left == 0) { x = amq_bb_remix(f, h, x, ++round); left = 7; }
        unsigned pos = (unsigned)(x & 511); x >>= 9; left--;
        blk[pos >> 6] |= 1ULL << (pos & 63);
    }
    f->inserted++;
}

/* ================================================================== classic Bloom */
int amq_bloom_init(amq_bloom *f, uint64_t n, double b, uint32_t k, uint64_t seed) {
    memset(f, 0, sizeof *f);
    if (n == 0) n = 1;
    f->m = round_up((size_t)ceil((double)n * b), 64);
    if (k == 0) { long kk = lround((double)f->m / (double)n * M_LN2); k = (uint32_t)(kk < 1 ? 1 : kk); }
    f->k = k;
    f->seedmix = amq_splitmix64(seed);
    f->bytes = (size_t)(f->m / 8);
    f->bits = amq_alloc(f->bytes);
    return 0;
}
void amq_bloom_insert(amq_bloom *f, uint64_t key) {
    uint64_t h1 = amq_hash(key, f->seedmix);
    uint64_t h2 = amq_fmix64(h1 ^ AMQ_BB_REMIX) | 1;
    uint64_t g = h1;
    for (uint32_t i = 0; i < f->k; i++, g += h2) {
        uint64_t pos = amq_reduce64(g, f->m);
        f->bits[pos >> 6] |= 1ULL << (pos & 63);
    }
    f->inserted++;
}

/* ================================================================== XOR filter */
typedef struct { uint64_t mask; uint32_t count; } xor_set;

static inline void set12(uint8_t *a, uint32_t i, uint32_t v) {
    uint8_t *p = a + ((3 * (uint64_t)i) >> 1);
    uint16_t w = amq_load16(p);
    if (i & 1) w = (uint16_t)((w & 0x000f) | (v << 4));
    else       w = (uint16_t)((w & 0xf000) | v);
    memcpy(p, &w, 2);
}
static inline uint32_t xor_get(const amq_xor *f, uint32_t i) {
    switch (f->fbits) {
    case 8:  return f->fp[i];
    case 12: return amq_get12(f->fp, i);
    default: return ((const uint16_t *)(const void *)f->fp)[i];
    }
}
static inline void xor_set_fp(amq_xor *f, uint32_t i, uint32_t v) {
    switch (f->fbits) {
    case 8:  f->fp[i] = (uint8_t)v; break;
    case 12: set12(f->fp, i, v); break;
    default: ((uint16_t *)(void *)f->fp)[i] = (uint16_t)v; break;
    }
}

int amq_xor_build(amq_xor *f, const uint64_t *keys, size_t n, uint32_t fbits, double factor,
                  uint32_t max_tries, uint64_t seed) {
    memset(f, 0, sizeof *f);
    if (fbits != 8 && fbits != 12 && fbits != 16) return -1;
    if (factor <= 0) factor = 1.23;
    if (max_tries == 0) max_tries = 100;
    uint64_t cap = (uint64_t)(factor * (double)n) + 32;
    cap = cap / 3 * 3;
    if (cap > UINT32_MAX) return -1;
    f->capacity = (uint32_t)cap;
    f->block_len = f->capacity / 3;
    f->fbits = fbits;
    f->n = n;
    f->bytes = (size_t)round_up((size_t)f->capacity * fbits, 8) / 8 + 8;   /* +8: 2-byte reads past the end */
    f->fp = amq_alloc(f->bytes);

    xor_set *sets = calloc(f->capacity, sizeof *sets);
    uint32_t *queue = malloc((size_t)f->capacity * sizeof *queue);
    uint32_t *st_idx = malloc((n ? n : 1) * sizeof *st_idx);
    uint64_t *st_h = malloc((n ? n : 1) * sizeof *st_h);
    if (!sets || !queue || !st_idx || !st_h) { perror("amq_xor_build"); abort(); }
    const uint32_t L = f->block_len;
    uint32_t fmask = (1u << fbits) - 1;
    double t0 = now_s();
    int ok = 0;
    uint32_t tries = 0;
    while (tries < max_tries) {
        tries++;
        f->seedmix = amq_splitmix64(seed + 0x9e37ULL * tries);
        memset(sets, 0, (size_t)f->capacity * sizeof *sets);
        for (size_t i = 0; i < n; i++) {
            uint64_t h = amq_xor_hash(keys[i], f->seedmix);
            uint32_t p0 = amq_xor_h0(h, L), p1 = amq_xor_h1(h, L), p2 = amq_xor_h2(h, L);
            sets[p0].mask ^= h; sets[p0].count++;
            sets[p1].mask ^= h; sets[p1].count++;
            sets[p2].mask ^= h; sets[p2].count++;
        }
        size_t qt = 0, qh = 0, sp = 0;
        for (uint32_t i = 0; i < f->capacity; i++) if (sets[i].count == 1) queue[qt++] = i;
        while (qh < qt) {
            uint32_t i = queue[qh++];
            if (sets[i].count != 1) continue;
            uint64_t h = sets[i].mask;
            st_idx[sp] = i; st_h[sp] = h; sp++;
            uint32_t p[3] = { amq_xor_h0(h, L), amq_xor_h1(h, L), amq_xor_h2(h, L) };
            for (int j = 0; j < 3; j++) {
                sets[p[j]].mask ^= h; sets[p[j]].count--;
                if (sets[p[j]].count == 1) queue[qt++] = p[j];
            }
        }
        if (sp == n) { ok = 1; break; }
    }
    if (ok) {
        memset(f->fp, 0, f->bytes);
        for (size_t s = n; s-- > 0;) {                   /* assign in reverse peeling order */
            uint32_t i = st_idx[s];
            uint64_t h = st_h[s];
            xor_set_fp(f, i, 0);
            uint32_t v = (amq_xor_fpr(h) ^ xor_get(f, amq_xor_h0(h, L)) ^ xor_get(f, amq_xor_h1(h, L))
                          ^ xor_get(f, amq_xor_h2(h, L))) & fmask;
            xor_set_fp(f, i, v);
        }
    }
    f->build_s = now_s() - t0;
    f->tries = tries;
    free(sets); free(queue); free(st_idx); free(st_h);
    if (!ok) { amq_free(f->fp, f->bytes); f->fp = NULL; return -1; }
    return 0;
}
bool amq_xor_query(const amq_xor *f, uint64_t key) {
    switch (f->fbits) {
    case 8:  return amq_xor8_query(f, key);
    case 12: return amq_xor12_query(f, key);
    default: return amq_xor16_query(f, key);
    }
}

/* ================================================================== cuckoo filter */
uint64_t amq_cuckoo_buckets_for(uint64_t n, double load) {
    uint64_t nb = 1;
    while ((double)nb * 4.0 * load < (double)n) nb <<= 1;
    return nb;
}
int amq_cuckoo_init(amq_cuckoo *f, uint64_t nbuckets, uint32_t fbits, uint32_t max_kicks,
                    uint32_t flags, uint64_t seed) {
    memset(f, 0, sizeof *f);
    if (fbits != 8 && fbits != 12 && fbits != 16) return -1;
    if (nbuckets == 0 || (nbuckets & (nbuckets - 1)) || nbuckets > (1ULL << 32)) return -1;
    f->nbuckets = nbuckets;
    f->mask = nbuckets - 1;
    f->fbits = fbits;
    f->bpb = fbits / 2;                       /* 4 lanes * f bits / 8 */
    f->fmask = (1ULL << fbits) - 1;
    f->bmask = (fbits == 16) ? ~0ULL : ((1ULL << (4 * fbits)) - 1);
    f->ones = 0;
    for (int s = 0; s < 4; s++) f->ones |= 1ULL << (s * fbits);
    f->highs = f->ones << (fbits - 1);
    f->seedmix = amq_splitmix64(seed);
    f->max_kicks = max_kicks ? max_kicks : 500;
    f->flags = flags;
    f->rng = amq_splitmix64(seed ^ 0x5eed5eedULL) | 1;
    f->bytes = (size_t)nbuckets * f->bpb + 8;  /* +8: 8-byte loads of the last bucket */
    f->table = amq_alloc(f->bytes);
    f->kick_log = malloc(f->max_kicks * sizeof *f->kick_log);
    f->kick_slot = malloc(f->max_kicks);
    if (!f->kick_log || !f->kick_slot) { perror("amq_cuckoo_init"); abort(); }
    return 0;
}
static inline uint64_t cf_rand(amq_cuckoo *f) {          /* xorshift64* */
    f->rng ^= f->rng >> 12; f->rng ^= f->rng << 25; f->rng ^= f->rng >> 27;
    return f->rng * 0x2545f4914f6cdd1dULL;
}
static inline uint64_t cf_lane(const amq_cuckoo *f, uint64_t i, unsigned s) {
    return (amq_cf_bucket(f, i) >> (s * f->fbits)) & f->fmask;
}
static inline void cf_set_lane(amq_cuckoo *f, uint64_t i, unsigned s, uint64_t v) {
    uint64_t w = amq_cf_bucket(f, i);
    w = (w & ~(f->fmask << (s * f->fbits))) | (v << (s * f->fbits));
    memcpy(f->table + i * f->bpb, &w, f->bpb);           /* little-endian: low bpb bytes */
}
static inline bool cf_try_place(amq_cuckoo *f, uint64_t i, uint64_t fp) {
    uint64_t w = amq_cf_bucket(f, i);
    for (unsigned s = 0; s < 4; s++)
        if (((w >> (s * f->fbits)) & f->fmask) == 0) { cf_set_lane(f, i, s, fp); return true; }
    return false;
}
bool amq_cuckoo_insert(amq_cuckoo *f, uint64_t key) {
    uint64_t i1, fp;
    amq_cf_index_fp(f, key, &i1, &fp);
    uint64_t i2 = amq_cf_alt(f, i1, fp);
    if (cf_try_place(f, i1, fp) || cf_try_place(f, i2, fp)) { f->count++; return true; }
    uint64_t i = (cf_rand(f) & 1) ? i1 : i2;
    uint64_t cur = fp;
    for (uint32_t n = 0; n < f->max_kicks; n++) {
        unsigned s = (unsigned)(cf_rand(f) >> 62);          /* random victim slot 0..3 */
        uint64_t victim = cf_lane(f, i, s);
        cf_set_lane(f, i, s, cur);
        f->kick_log[n] = (uint32_t)i; f->kick_slot[n] = (uint8_t)s;
        cur = victim;
        i = amq_cf_alt(f, i, cur);
        if (cf_try_place(f, i, cur)) { f->count++; f->evictions += n + 1; return true; }
    }
    /* Failure after max_kicks: `cur` is a fingerprint that has nowhere to go. */
    f->failures++;
    f->evictions_failed += f->max_kicks;
    if (f->flags & AMQ_CF_LOSE_VICTIM) {   /* the classic bug: the NEW key is stored, an OLD one is lost */
        f->lost++;                          /* count unchanged: +1 new, -1 victim */
        return false;
    }
    for (uint32_t n = f->max_kicks; n-- > 0;) {   /* roll back: undo every swap in reverse */
        uint64_t i0 = f->kick_log[n];
        unsigned s = f->kick_slot[n];
        uint64_t back = cf_lane(f, i0, s);
        cf_set_lane(f, i0, s, cur);
        cur = back;
    }
    /* now cur == fp and the table is bit-identical to before the call */
    return false;
}
bool amq_cuckoo_delete(amq_cuckoo *f, uint64_t key) {
    uint64_t i1, fp;
    amq_cf_index_fp(f, key, &i1, &fp);
    uint64_t i2 = amq_cf_alt(f, i1, fp);
    uint64_t b[2] = { i1, i2 };
    for (int j = 0; j < 2; j++)
        for (unsigned s = 0; s < 4; s++)
            if (cf_lane(f, b[j], s) == fp) { cf_set_lane(f, b[j], s, 0); f->count--; return true; }
    return false;
}

/* ================================================================== common API */
static double bloom_bits(const amq_config *c, uint32_t *k, int blocked) {
    if (c->bits_per_key > 0) {
        if (k) *k = c->k ? c->k : (blocked ? amq_bbloom_opt_k(c->bits_per_key) : 0);
        return c->bits_per_key;
    }
    double t = c->target_fpr > 0 ? c->target_fpr : 0.01;
    uint32_t kk;
    double b = blocked ? amq_bbloom_bits_for(t, &kk) : amq_bloom_bits_for(t, &kk);
    if (k) *k = c->k ? c->k : kk;
    return b;
}

amq *amq_create_empty(const amq_config *c, size_t n) {
    amq *f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->kind = c->kind;
    uint32_t k;
    switch (c->kind) {
    case AMQ_BBLOOM: { double b = bloom_bits(c, &k, 1); amq_bbloom_init(&f->u.bb, n, b, k, c->seed, c->bb_flags); break; }
    case AMQ_BLOOM:  { double b = bloom_bits(c, &k, 0); amq_bloom_init(&f->u.bl, n, b, k, c->seed); break; }
    case AMQ_CUCKOO: {
        uint64_t nb = c->capacity ? amq_cuckoo_buckets_for(c->capacity, 1.0)
                                  : amq_cuckoo_buckets_for(n, c->cuckoo_load > 0 ? c->cuckoo_load : 0.95);
        if (amq_cuckoo_init(&f->u.cf, nb, c->fbits ? c->fbits : 12, c->max_kicks, c->cf_flags, c->seed)) {
            free(f); return NULL;
        }
        break;
    }
    default: free(f); return NULL;
    }
    return f;
}

amq *amq_create(const amq_config *c, const uint64_t *keys, size_t n) {
    if (c->kind == AMQ_XOR) {
        amq *f = calloc(1, sizeof *f);
        if (!f) return NULL;
        f->kind = AMQ_XOR;
        if (amq_xor_build(&f->u.x, keys, n, c->fbits ? c->fbits : 8, c->xor_factor, c->xor_max_tries, c->seed)) {
            free(f); return NULL;
        }
        return f;
    }
    amq *f = amq_create_empty(c, n);
    if (!f) return NULL;
    for (size_t i = 0; i < n; i++) amq_insert(f, keys[i]);
    return f;
}

bool amq_insert(amq *f, uint64_t key) {
    switch (f->kind) {
    case AMQ_BBLOOM: amq_bbloom_insert(&f->u.bb, key); return true;
    case AMQ_BLOOM:  amq_bloom_insert(&f->u.bl, key); return true;
    case AMQ_CUCKOO: return amq_cuckoo_insert(&f->u.cf, key);
    default:         return false;           /* XOR is static: rebuild instead */
    }
}
bool amq_query(const amq *f, uint64_t key) {
    switch (f->kind) {
    case AMQ_BBLOOM: return amq_bbloom_query(&f->u.bb, key);
    case AMQ_BLOOM:  return amq_bloom_query(&f->u.bl, key);
    case AMQ_XOR:    return amq_xor_query(&f->u.x, key);
    default:         return amq_cuckoo_query(&f->u.cf, key);
    }
}
int amq_delete(amq *f, uint64_t key) {
    if (f->kind != AMQ_CUCKOO) return -1;    /* Bloom: bits are shared; XOR: static */
    return amq_cuckoo_delete(&f->u.cf, key) ? 1 : 0;
}
size_t amq_bytes(const amq *f) {
    switch (f->kind) {
    case AMQ_BBLOOM: return f->u.bb.bytes;
    case AMQ_BLOOM:  return f->u.bl.bytes;
    case AMQ_XOR:    return f->u.x.bytes;
    default:         return f->u.cf.bytes;
    }
}
static uint64_t n_stored(const amq *f) {
    switch (f->kind) {
    case AMQ_BBLOOM: return f->u.bb.inserted;
    case AMQ_BLOOM:  return f->u.bl.inserted;
    case AMQ_XOR:    return f->u.x.n;
    default:         return f->u.cf.count;
    }
}
double amq_bits_per_entry(const amq *f) {
    uint64_t n = n_stored(f);
    return n ? 8.0 * (double)amq_bytes(f) / (double)n : 0.0;
}
static double popcount_fraction(const uint64_t *w, size_t words) {
    uint64_t c = 0;
    for (size_t i = 0; i < words; i++) c += (uint64_t)__builtin_popcountll(w[i]);
    return (double)c / (64.0 * (double)words);
}
void amq_stats(const amq *f, amq_stats_t *s) {
    memset(s, 0, sizeof *s);
    s->n_stored = n_stored(f);
    s->bytes = amq_bytes(f);
    s->bits_per_entry = amq_bits_per_entry(f);
    switch (f->kind) {
    case AMQ_BBLOOM:
        s->k = f->u.bb.k;
        s->load = popcount_fraction(f->u.bb.bits, f->u.bb.nblocks * 8);
        s->theory_fpr = s->n_stored ? amq_theory_bbloom(512.0 * (double)f->u.bb.nblocks / (double)s->n_stored, s->k) : 0;
        break;
    case AMQ_BLOOM:
        s->k = f->u.bl.k;
        s->load = popcount_fraction(f->u.bl.bits, f->u.bl.m / 64);
        s->theory_fpr = pow(1.0 - exp(-(double)s->k * (double)s->n_stored / (double)f->u.bl.m), s->k);
        break;
    case AMQ_XOR:
        s->fbits = f->u.x.fbits;
        s->load = (double)f->u.x.n / f->u.x.capacity;
        s->build_tries = f->u.x.tries;
        s->build_s = f->u.x.build_s;
        s->theory_fpr = ldexp(1.0, -(int)f->u.x.fbits);
        break;
    case AMQ_CUCKOO: {
        const amq_cuckoo *c = &f->u.cf;
        s->fbits = c->fbits;
        s->load = (double)c->count / (4.0 * (double)c->nbuckets);
        s->evictions = c->evictions; s->failures = c->failures; s->lost = c->lost;
        /* 8*load fingerprints compared per negative query, each matching w.p. 1/(2^f - 1) */
        s->theory_fpr = 1.0 - pow(1.0 - 1.0 / (ldexp(1.0, (int)c->fbits) - 1.0), 8.0 * s->load);
        break;
    }
    }
}
void amq_destroy(amq *f) {
    if (!f) return;
    switch (f->kind) {
    case AMQ_BBLOOM: amq_free(f->u.bb.bits, f->u.bb.bytes); break;
    case AMQ_BLOOM:  amq_free(f->u.bl.bits, f->u.bl.bytes); break;
    case AMQ_XOR:    amq_free(f->u.x.fp, f->u.x.bytes); break;
    case AMQ_CUCKOO:
        amq_free(f->u.cf.table, f->u.cf.bytes);
        free(f->u.cf.kick_log); free(f->u.cf.kick_slot);
        break;
    }
    free(f);
}
const char *amq_name(const amq *f, char *buf, size_t len) {
    switch (f->kind) {
    case AMQ_BBLOOM: snprintf(buf, len, "bbloom"); break;
    case AMQ_BLOOM:  snprintf(buf, len, "bloom"); break;
    case AMQ_XOR:    snprintf(buf, len, "xor%u", f->u.x.fbits); break;
    case AMQ_CUCKOO: snprintf(buf, len, "cuckoo%u", f->u.cf.fbits); break;
    }
    return buf;
}
