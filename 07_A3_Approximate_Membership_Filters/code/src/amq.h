/*
 * amq.h — approximate membership query (AMQ) filters over 64-bit keys.
 *
 * Filters (all derive every index / bit / fingerprint from ONE seeded 64-bit hash
 * per key, amq_hash(), see "Hashing" below):
 *   AMQ_BBLOOM   blocked Bloom filter: one 64-byte (512-bit) cache-line block per key,
 *                k bits set inside it; insert + query; no delete.
 *   AMQ_BLOOM    classic (unblocked) Bloom filter, k bits anywhere in m bits via
 *                double hashing; the comparison point for the blocked variant.
 *   AMQ_XOR      3-wise XOR filter (Graf & Lemire 2020), static peeling build,
 *                capacity floor(1.23 n) + 32 slots, f = 8, 12 (bit-packed) or 16 bits.
 *   AMQ_CUCKOO   cuckoo filter, 4 slots per bucket, partial-key cuckoo hashing
 *                i2 = i1 XOR (hash(fp) & mask), power-of-two bucket count, f = 8, 12
 *                (bit-packed, 6-byte buckets) or 16 bits; bounded evictions with
 *                ROLLBACK on failure: a failed insert leaves the filter exactly as it
 *                was (no stored fingerprint is ever lost) and returns false.
 *
 * Common API (amq.c): amq_create() builds a filter from a key set (static build for
 * XOR, repeated insert for the others), amq_insert(), amq_query(), amq_delete(),
 * amq_bytes(), amq_bits_per_entry(), amq_stats(), amq_destroy().  The hot query
 * paths are also exposed as static inline functions so benchmark loops can call
 * them without an indirect call per key.
 *
 * Hashing.  h = fmix64(key XOR s), s = splitmix64(seed): the murmur3 64-bit
 * finalizer, a bijection with full avalanche.  Each filter splits h into disjoint
 * bit fields (cuckoo: bucket index from bits 32..63, fingerprint from bits 0..15;
 * blocked Bloom: block from bits 32..63, bit positions from a re-mix of h; XOR:
 * three 32-bit rotations of h, fingerprint from h ^ (h >> 32), as in the reference
 * implementation).  Disjoint fields of a well-mixed hash are what makes the
 * derived quantities (close to) independent; see the report, "Filter designs".
 */
#ifndef AMQ_H
#define AMQ_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------------------------------------------ hashing */
static inline uint64_t amq_fmix64(uint64_t k) {          /* murmur3 finalizer */
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}
static inline uint64_t amq_splitmix64(uint64_t x) {       /* splitmix64 output step */
    x += 0x9e3779b97f4a7c15ULL;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
    x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
    return x ^ (x >> 31);
}
/* seeded key hash used by every filter (seedmix = amq_splitmix64(seed)) */
static inline uint64_t amq_hash(uint64_t key, uint64_t seedmix) { return amq_fmix64(key ^ seedmix); }
/* Lemire's multiply-shift range reduction: [0,2^32) -> [0,n) */
static inline uint32_t amq_reduce32(uint32_t x, uint32_t n) { return (uint32_t)(((uint64_t)x * n) >> 32); }
static inline uint64_t amq_reduce64(uint64_t x, uint64_t n) { return (uint64_t)(((unsigned __int128)x * n) >> 64); }
static inline uint64_t amq_rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

/* Test-key generator: a bijective scrambler of a 64-bit index (Stafford "mix13",
 * the splitmix64 finalizer; different constants from amq_fmix64).  Positive keys
 * use indices in [0, 2^63), negative keys indices >= 2^63, so the two sets are
 * disjoint BY CONSTRUCTION (distinct pre-images of a bijection), with no hash set. */
static inline uint64_t amq_key(uint64_t index) {
    uint64_t z = index;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
#define AMQ_NEG_BASE (1ULL << 63)
static inline uint64_t amq_pos_key(uint64_t stream, uint64_t i) { return amq_key((stream << 40) + i); }
static inline uint64_t amq_neg_key(uint64_t stream, uint64_t i) { return amq_key(AMQ_NEG_BASE + (stream << 40) + i); }

/* unaligned little-endian loads/stores (x86: plain moves) */
static inline uint64_t amq_load64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }
static inline uint16_t amq_load16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }

/* ------------------------------------------------------------------ memory */
/* Filter arrays are mmap'ed, 2 MiB aligned, so transparent huge pages can be
 * requested or refused per region (madvise) and verified in /proc/self/smaps. */
enum { AMQ_THP_DEFAULT = 0, AMQ_THP_ON = 1, AMQ_THP_OFF = 2 };
void   amq_set_thp_policy(int policy);                 /* applies to later allocations */
void  *amq_alloc(size_t bytes);                        /* zeroed, aborts on failure */
void   amq_free(void *p, size_t bytes);
/* AnonHugePages of the mapping (VMA) containing p, in bytes; *vma_bytes = its size.
 * Returns SIZE_MAX if /proc/self/smaps cannot be read. */
size_t amq_thp_bytes(const void *p, size_t *vma_bytes);

/* ------------------------------------------------------------------ blocked Bloom */
typedef struct {
    uint64_t *bits;      /* nblocks * 8 words, 64-byte aligned */
    uint64_t  nblocks;
    uint32_t  k;
    uint64_t  seedmix;
    size_t    bytes;     /* allocated */
    uint64_t  inserted;
    uint32_t  flags;
} amq_bbloom;

enum {
    AMQ_BB_WEAK_REMIX = 1,    /* PITFALL demo only: the first version's bit-position derivation */
};
#define AMQ_BB_REMIX 0x2545f4914f6cdd1dULL
/* Bit positions are 9-bit chunks of a 64-bit word (7 per word).  Words 1, 2, ... for k > 7
 * are fresh mixes of the key hash h.  The first version re-mixed the EXHAUSTED word
 * (x >> 63 after 7 chunks, i.e. 0 or 1), so positions 8..k took one of only two patterns
 * for all keys; AMQ_BB_WEAK_REMIX reproduces it for the pitfall section. */
static inline uint64_t amq_bb_remix(const amq_bbloom *f, uint64_t h, uint64_t x_exhausted, uint32_t round) {
    if (f->flags & AMQ_BB_WEAK_REMIX) return amq_fmix64(x_exhausted + AMQ_BB_REMIX);
    return amq_fmix64((h ^ AMQ_BB_REMIX) + round * 0x9e3779b97f4a7c15ULL);
}
static inline bool amq_bbloom_query(const amq_bbloom *f, uint64_t key) {
    uint64_t h = amq_hash(key, f->seedmix);
    const uint64_t *blk = f->bits + 8 * amq_reduce32((uint32_t)(h >> 32), (uint32_t)f->nblocks);
    uint64_t x = amq_fmix64(h ^ AMQ_BB_REMIX);
    int left = 7;
    uint32_t round = 0;
    for (uint32_t i = 0; i < f->k; i++) {          /* early exit on the first zero bit */
        if (left == 0) { x = amq_bb_remix(f, h, x, ++round); left = 7; }
        unsigned pos = (unsigned)(x & 511); x >>= 9; left--;
        if (!((blk[pos >> 6] >> (pos & 63)) & 1)) return false;
    }
    return true;
}

/* ------------------------------------------------------------------ classic Bloom */
typedef struct {
    uint64_t *bits;
    uint64_t  m;         /* bits */
    uint32_t  k;
    uint64_t  seedmix;
    size_t    bytes;
    uint64_t  inserted;
} amq_bloom;

static inline bool amq_bloom_query(const amq_bloom *f, uint64_t key) {
    uint64_t h1 = amq_hash(key, f->seedmix);
    uint64_t h2 = amq_fmix64(h1 ^ AMQ_BB_REMIX) | 1;
    uint64_t g = h1;
    for (uint32_t i = 0; i < f->k; i++, g += h2) {
        uint64_t pos = amq_reduce64(g, f->m);
        if (!((f->bits[pos >> 6] >> (pos & 63)) & 1)) return false;
    }
    return true;
}

/* ------------------------------------------------------------------ XOR filter */
typedef struct {
    uint8_t  *fp;        /* capacity fingerprints: uint8 / packed 12-bit / uint16 */
    uint32_t  block_len; /* capacity / 3 */
    uint32_t  capacity;
    uint32_t  fbits;
    uint64_t  seedmix;
    size_t    bytes;
    uint64_t  n;
    uint32_t  tries;     /* build attempts (1 = no retry) */
    double    build_s;   /* wall time of the successful build including retries */
} amq_xor;

static inline uint64_t amq_xor_hash(uint64_t key, uint64_t seedmix) { return amq_hash(key, seedmix); }
static inline uint32_t amq_xor_h0(uint64_t h, uint32_t L) { return amq_reduce32((uint32_t)h, L); }
static inline uint32_t amq_xor_h1(uint64_t h, uint32_t L) { return amq_reduce32((uint32_t)amq_rotl64(h, 21), L) + L; }
static inline uint32_t amq_xor_h2(uint64_t h, uint32_t L) { return amq_reduce32((uint32_t)amq_rotl64(h, 42), L) + 2 * L; }
static inline uint32_t amq_xor_fpr(uint64_t h) { return (uint32_t)(h ^ (h >> 32)); } /* masked by caller */

static inline uint32_t amq_get12(const uint8_t *a, uint32_t i) {   /* slot i: bits [12i, 12i+12) */
    uint32_t v = amq_load16(a + ((3 * (uint64_t)i) >> 1));
    return (i & 1 ? v >> 4 : v) & 0xfff;
}
static inline bool amq_xor8_query(const amq_xor *f, uint64_t key) {
    uint64_t h = amq_xor_hash(key, f->seedmix);
    uint32_t L = f->block_len;
    const uint8_t *a = f->fp;
    return (uint8_t)amq_xor_fpr(h) == (uint8_t)(a[amq_xor_h0(h, L)] ^ a[amq_xor_h1(h, L)] ^ a[amq_xor_h2(h, L)]);
}
static inline bool amq_xor12_query(const amq_xor *f, uint64_t key) {
    uint64_t h = amq_xor_hash(key, f->seedmix);
    uint32_t L = f->block_len;
    const uint8_t *a = f->fp;
    return (amq_xor_fpr(h) & 0xfff) ==
           (amq_get12(a, amq_xor_h0(h, L)) ^ amq_get12(a, amq_xor_h1(h, L)) ^ amq_get12(a, amq_xor_h2(h, L)));
}
static inline bool amq_xor16_query(const amq_xor *f, uint64_t key) {
    uint64_t h = amq_xor_hash(key, f->seedmix);
    uint32_t L = f->block_len;
    const uint16_t *a = (const uint16_t *)(const void *)f->fp;
    return (uint16_t)amq_xor_fpr(h) == (uint16_t)(a[amq_xor_h0(h, L)] ^ a[amq_xor_h1(h, L)] ^ a[amq_xor_h2(h, L)]);
}

/* ------------------------------------------------------------------ cuckoo filter */
enum {
    AMQ_CF_LOSE_VICTIM = 1,   /* PITFALL demo only: on a failed insert drop the last evicted
                                 victim instead of rolling back (the classic lost-victim bug) */
    AMQ_CF_CORRELATED  = 2,   /* PITFALL demo only: bucket index and fingerprint taken from the
                                 SAME low hash bits (correlated -> inflated FPR) */
};
typedef struct {
    uint8_t  *table;      /* nbuckets * bpb bytes + 8 bytes padding for 8-byte loads */
    uint64_t  nbuckets;   /* power of two */
    uint64_t  mask;       /* nbuckets - 1 */
    uint32_t  fbits;      /* 8, 12, 16 */
    uint32_t  bpb;        /* bytes per bucket = 4*fbits/8 */
    uint64_t  fmask;      /* (1<<fbits)-1 */
    uint64_t  bmask;      /* (1<<(4*fbits))-1 : the 4 lanes */
    uint64_t  ones;       /* 1 in the low bit of each lane */
    uint64_t  highs;      /* 1 in the high bit of each lane */
    uint64_t  seedmix;
    uint32_t  max_kicks;
    uint32_t  flags;
    uint64_t  rng;
    size_t    bytes;
    uint64_t  count;            /* fingerprints stored */
    uint64_t  evictions;        /* total kicks of successful inserts */
    uint64_t  evictions_failed; /* kicks spent (and rolled back) in failed inserts */
    uint64_t  failures;         /* inserts that returned false */
    uint64_t  lost;             /* fingerprints dropped (only with AMQ_CF_LOSE_VICTIM) */
    uint32_t *kick_log;         /* rollback log: bucket index per kick */
    uint8_t  *kick_slot;
} amq_cuckoo;

static inline uint64_t amq_cf_bucket(const amq_cuckoo *f, uint64_t i) {
    return amq_load64(f->table + i * f->bpb) & f->bmask;
}
static inline bool amq_cf_has(const amq_cuckoo *f, uint64_t w, uint64_t fp) {
    uint64_t x = w ^ (fp * f->ones);                     /* lane == fp  <=>  lane of x == 0 */
    return ((x - f->ones) & ~x & f->highs) != 0;         /* exact "some lane is zero" test */
}
static inline uint64_t amq_cf_alt(const amq_cuckoo *f, uint64_t i, uint64_t fp) {
    return (i ^ amq_fmix64(fp)) & f->mask;
}
static inline void amq_cf_index_fp(const amq_cuckoo *f, uint64_t key, uint64_t *i1, uint64_t *fp) {
    uint64_t h = amq_hash(key, f->seedmix);
    uint64_t x;
    if (f->flags & AMQ_CF_CORRELATED) { *i1 = h & f->mask; x = h & f->fmask; }
    else                              { *i1 = (h >> 32) & f->mask; x = h & f->fmask; }
    *fp = x ? x : 1;                                     /* 0 marks an empty slot */
}
static inline bool amq_cuckoo_query(const amq_cuckoo *f, uint64_t key) {
    uint64_t i1, fp;
    amq_cf_index_fp(f, key, &i1, &fp);
    uint64_t i2 = amq_cf_alt(f, i1, fp);
    uint64_t w1 = amq_cf_bucket(f, i1), w2 = amq_cf_bucket(f, i2);   /* always 2 bucket loads */
    return amq_cf_has(f, w1, fp) | amq_cf_has(f, w2, fp);
}

/* ------------------------------------------------------------------ common API */
typedef enum { AMQ_BBLOOM, AMQ_BLOOM, AMQ_XOR, AMQ_CUCKOO } amq_kind;

typedef struct {
    amq_kind kind;
    uint32_t fbits;          /* XOR / cuckoo: 8, 12, 16 */
    double   target_fpr;     /* Bloom: size from target (if bits_per_key == 0) */
    double   bits_per_key;   /* Bloom: explicit bits/entry (0 = from target) */
    uint32_t k;              /* Bloom: hash count (0 = optimal for the size) */
    uint64_t capacity;       /* cuckoo: slots wanted (0 = from n and load); rounded to pow2 buckets */
    double   cuckoo_load;    /* cuckoo: target load when capacity == 0 (default 0.95) */
    uint32_t max_kicks;      /* cuckoo: default 500 */
    uint32_t cf_flags;       /* cuckoo: pitfall switches */
    uint32_t bb_flags;       /* blocked Bloom: pitfall switch */
    double   xor_factor;     /* XOR: slots = factor*n + 32 (default 1.23) */
    uint32_t xor_max_tries;  /* XOR: default 100 */
    uint64_t seed;
} amq_config;

typedef struct {
    amq_kind kind;
    union { amq_bbloom bb; amq_bloom bl; amq_xor x; amq_cuckoo cf; } u;
} amq;

typedef struct {
    uint64_t n_stored;        /* keys inserted / built */
    size_t   bytes;           /* allocated filter bytes (fingerprints / bits, incl. padding) */
    double   bits_per_entry;  /* bytes*8 / n_stored */
    double   load;            /* cuckoo: count / slots; XOR: n / capacity; Bloom: fraction of bits set (computed) */
    uint32_t k;               /* Bloom hash count */
    uint32_t fbits;
    uint64_t evictions, failures, lost;
    uint32_t build_tries;
    double   build_s;
    double   theory_fpr;      /* model FPR at this size/load */
} amq_stats_t;

/* returns NULL on failure (XOR: peeling failed max_tries times, e.g. duplicate keys;
 * cuckoo/Bloom with n > 0: never NULL, failed cuckoo inserts are counted in stats) */
amq   *amq_create(const amq_config *cfg, const uint64_t *keys, size_t n);
amq   *amq_create_empty(const amq_config *cfg, size_t n_expected);   /* Bloom / cuckoo only */
bool   amq_insert(amq *f, uint64_t key);     /* false: XOR (static) or cuckoo insert failed (filter unchanged) */
bool   amq_query(const amq *f, uint64_t key);
int    amq_delete(amq *f, uint64_t key);     /* 1 removed, 0 no matching fingerprint, -1 unsupported */
size_t amq_bytes(const amq *f);
double amq_bits_per_entry(const amq *f);
void   amq_stats(const amq *f, amq_stats_t *s);
void   amq_destroy(amq *f);
const char *amq_name(const amq *f, char *buf, size_t len);   /* e.g. "xor12", "bbloom", "cuckoo8" */

/* individual filters (used by amq.c and by tests) */
int  amq_bbloom_init(amq_bbloom *f, uint64_t n, double bits_per_key, uint32_t k, uint64_t seed, uint32_t flags);
void amq_bbloom_insert(amq_bbloom *f, uint64_t key);
int  amq_bloom_init(amq_bloom *f, uint64_t n, double bits_per_key, uint32_t k, uint64_t seed);
void amq_bloom_insert(amq_bloom *f, uint64_t key);
int  amq_xor_build(amq_xor *f, const uint64_t *keys, size_t n, uint32_t fbits, double factor,
                   uint32_t max_tries, uint64_t seed);
bool amq_xor_query(const amq_xor *f, uint64_t key);
int  amq_cuckoo_init(amq_cuckoo *f, uint64_t nbuckets, uint32_t fbits, uint32_t max_kicks,
                     uint32_t flags, uint64_t seed);
bool amq_cuckoo_insert(amq_cuckoo *f, uint64_t key);
bool amq_cuckoo_delete(amq_cuckoo *f, uint64_t key);
uint64_t amq_cuckoo_buckets_for(uint64_t n, double load);   /* smallest pow2 with n <= load*4*nb */

/* ------------------------------------------------------------------ sizing / theory */
double amq_theory_bloom(double bits_per_key, double k);                 /* (1-e^{-k/b})^k */
double amq_theory_bbloom(double bits_per_key, double k);                /* Poisson mix over 512-bit blocks */
uint32_t amq_bbloom_opt_k(double bits_per_key);                          /* argmin_k blocked FPR */
double amq_bbloom_bits_for(double target, uint32_t *k_out);              /* min bits/key reaching target */
double amq_bloom_bits_for(double target, uint32_t *k_out);               /* -ln p / ln^2 2 */

#endif /* AMQ_H */
