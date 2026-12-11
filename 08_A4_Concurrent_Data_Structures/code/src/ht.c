/*
 * ht.c — separately chained hash table; see ht.h for the design, invariants, lock ordering and
 * memory-safety argument.
 */
#define _GNU_SOURCE
#include "ht.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct node {
    uint64_t     key;
    ht_value     val;
    struct node *next;
} node;                                   /* 32 bytes: two nodes per cache line */

/* ------------------------------------------------------------------ node allocator
 * HT_ALLOC_POOL: per-thread free list refilled from 64 KiB chunks (2048 nodes). A node freed by
 * thread X goes onto X's free list (nodes migrate between threads; memory is never returned to the
 * OS before exit). No locking on the fast path; the chunk registry (for statistics) is atomic. */
#define POOL_CHUNK_NODES 2048
typedef struct pool { node *free; node *bump, *bump_end; } pool;
static _Thread_local pool tl_pool;
static atomic_size_t pool_chunks;

static node *pool_alloc(void) {
    pool *p = &tl_pool;
    node *n = p->free;
    if (n) { p->free = n->next; return n; }
    if (p->bump == p->bump_end) {
        node *c = aligned_alloc(64, POOL_CHUNK_NODES * sizeof(node));
        if (!c) { perror("aligned_alloc"); abort(); }
        atomic_fetch_add_explicit(&pool_chunks, 1, memory_order_relaxed);
        p->bump = c; p->bump_end = c + POOL_CHUNK_NODES;
    }
    return p->bump++;
}
static void pool_free(node *n) { n->next = tl_pool.free; tl_pool.free = n; }
size_t ht_pool_chunks(void) { return atomic_load(&pool_chunks); }

/* ------------------------------------------------------------------ table */
struct ht_table {
    ht_config cfg;
    node    **buckets;
    char     *slots;          /* S stripe slots, `stride` bytes apart */
    size_t    stride;
    size_t    count_off;      /* offset of the per-stripe count inside a slot */
    size_t    smask;          /* S - 1 */
    int       rw;             /* stripes are rwlocks */
    /* HT_SIZE_GLOBAL counter, alone on its own 64-byte line */
    _Alignas(64) atomic_size_t gsize;
    char      gpad[64 - sizeof(atomic_size_t)];
#ifdef BUG_UNLOCKED_SIZE
    size_t    racy_size;      /* BUG: plain counter shared by all stripes */
#endif
};

uint64_t ht_hash(uint64_t k) {    /* murmur3 fmix64: full avalanche, cheap */
    k ^= k >> 33; k *= 0xff51afd7ed558ccdULL;
    k ^= k >> 33; k *= 0xc4ceb9fe1a85ec53ULL;
    k ^= k >> 33;
    return k;
}
size_t ht_bucket_of(const ht_table *t, uint64_t k) {
    /* Lemire multiply-shift: maps the 64-bit hash uniformly onto [0, B) without a division,
     * so B need not be a power of two and the load factor can be exactly n/B = 1. */
    return (size_t)(((unsigned __int128)ht_hash(k) * t->cfg.nbuckets) >> 64);
}

static inline char *slot_of(ht_table *t, size_t b) { return t->slots + (b & t->smask) * t->stride; }
static inline pthread_mutex_t  *slot_mtx(char *s) { return (pthread_mutex_t *)s; }
static inline pthread_rwlock_t *slot_rw(char *s)  { return (pthread_rwlock_t *)s; }
static inline atomic_size_t *slot_count(ht_table *t, char *s) { return (atomic_size_t *)(s + t->count_off); }

static inline void lock_read(ht_table *t, char *s) {
    if (t->rw) pthread_rwlock_rdlock(slot_rw(s)); else pthread_mutex_lock(slot_mtx(s));
}
static inline void lock_write(ht_table *t, char *s) {
    if (t->rw) pthread_rwlock_wrlock(slot_rw(s)); else pthread_mutex_lock(slot_mtx(s));
}
static inline void unlock(ht_table *t, char *s) {
    if (t->rw) pthread_rwlock_unlock(slot_rw(s)); else pthread_mutex_unlock(slot_mtx(s));
}

/* Called with the stripe's write lock held: the count is only ever modified under that lock, so a
 * relaxed load + store is enough; it is atomic only so that the lock-free reader ht_size() is not a
 * data race. */
static inline void count_add(ht_table *t, char *s, long d) {
    atomic_size_t *c = slot_count(t, s);
    atomic_store_explicit(c, atomic_load_explicit(c, memory_order_relaxed) + (size_t)d,
                          memory_order_relaxed);
    if (t->cfg.size_mode == HT_SIZE_GLOBAL)
        atomic_fetch_add_explicit(&t->gsize, (size_t)d, memory_order_relaxed);
#ifdef BUG_UNLOCKED_SIZE
    t->racy_size += (size_t)d;   /* BUG: other stripes' lock holders update this concurrently */
#endif
}

const char *ht_strategy_name(ht_strategy s) {
    switch (s) {
    case HT_COARSE:  return "coarse";
    case HT_STRIPED: return "striped";
    case HT_RWLOCK:  return "rwlock";
    }
    return "?";
}
int ht_strategy_parse(const char *s, ht_strategy *out) {
    if (!strcmp(s, "coarse"))  { *out = HT_COARSE;  return 0; }
    if (!strcmp(s, "striped")) { *out = HT_STRIPED; return 0; }
    if (!strcmp(s, "rwlock"))  { *out = HT_RWLOCK;  return 0; }
    return -1;
}

ht_table *ht_create(const ht_config *cfg) {
    ht_config c = *cfg;
    if (c.nbuckets == 0) return NULL;
    if (c.strategy == HT_COARSE) c.nstripes = 1;
    if (c.nstripes == 0 || (c.nstripes & (c.nstripes - 1)) || c.nstripes > c.nbuckets) return NULL;
    if (c.pad != 0 && c.pad != 64 && c.pad != 128) return NULL;

    ht_table *t = aligned_alloc(64, sizeof *t);
    if (!t) return NULL;
    memset(t, 0, sizeof *t);
    t->cfg = c;
    t->rw = (c.strategy == HT_RWLOCK);
    size_t lsz = t->rw ? sizeof(pthread_rwlock_t) : sizeof(pthread_mutex_t);
    t->count_off = (lsz + 7) & ~(size_t)7;
    size_t natural = t->count_off + sizeof(atomic_size_t);   /* 48 B mutex slot, 64 B rwlock slot */
    t->stride = c.pad ? ((natural + c.pad - 1) / c.pad) * c.pad : natural;
    t->smask = c.nstripes - 1;

    size_t align = c.pad ? c.pad : 64;
    size_t sbytes = ((c.nstripes * t->stride + align - 1) / align) * align;
    t->slots = aligned_alloc(align, sbytes);
    size_t bbytes = ((c.nbuckets * sizeof(node *) + 63) / 64) * 64;
    t->buckets = aligned_alloc(64, bbytes);
    if (!t->slots || !t->buckets) { free(t->slots); free(t->buckets); free(t); return NULL; }
    memset(t->slots, 0, sbytes);
    memset(t->buckets, 0, bbytes);
    for (size_t s = 0; s < c.nstripes; s++) {
        char *p = t->slots + s * t->stride;
        if (t->rw) pthread_rwlock_init(slot_rw(p), NULL);
        else       pthread_mutex_init(slot_mtx(p), NULL);
        atomic_init(slot_count(t, p), 0);
    }
    atomic_init(&t->gsize, 0);
    return t;
}

static void node_free(ht_table *t, node *n) {
    if (t->cfg.alloc == HT_ALLOC_POOL) pool_free(n); else free(n);
}
static node *node_alloc(ht_table *t) {
    if (t->cfg.alloc == HT_ALLOC_POOL) return pool_alloc();
    node *n = malloc(sizeof *n);
    if (!n) { perror("malloc"); abort(); }
    return n;
}

void ht_destroy(ht_table *t) {
    if (!t) return;
    for (size_t b = 0; b < t->cfg.nbuckets; b++) {
        node *n = t->buckets[b];
        while (n) { node *nx = n->next; node_free(t, n); n = nx; }
    }
    for (size_t s = 0; s < t->cfg.nstripes; s++) {
        char *p = t->slots + s * t->stride;
        if (t->rw) pthread_rwlock_destroy(slot_rw(p)); else pthread_mutex_destroy(slot_mtx(p));
    }
    free(t->slots); free(t->buckets); free(t);
}

int ht_find(ht_table *t, uint64_t k, ht_value *out) {
    size_t b = ht_bucket_of(t, k);
    char *s = slot_of(t, b);
    int found = 0;
    lock_read(t, s);
    for (node *n = t->buckets[b]; n; n = n->next)
        if (n->key == k) { if (out) *out = n->val; found = 1; break; }
    unlock(t, s);
    return found;
}

int ht_insert(ht_table *t, uint64_t k, ht_value v) {
    size_t b = ht_bucket_of(t, k);
    char *s = slot_of(t, b);
#ifdef BUG_CHECK_THEN_ACT
    /* BUG: "look up, then insert" with the lock dropped in between. Each half is properly locked
     * (no data race), but another thread can insert k in the gap: duplicate keys (violates I1). */
    lock_read(t, s);
    node *hit = NULL;
    for (node *n = t->buckets[b]; n; n = n->next) if (n->key == k) { hit = n; break; }
    unlock(t, s);
    if (hit) {
        lock_write(t, s);
        for (node *n = t->buckets[b]; n; n = n->next) if (n->key == k) { n->val = v; break; }
        unlock(t, s);
        return 0;
    }
    node *nn = node_alloc(t);
    nn->key = k; nn->val = v;
    lock_write(t, s);
    nn->next = t->buckets[b]; t->buckets[b] = nn;
    count_add(t, s, +1);
    unlock(t, s);
    return 1;
#else
    lock_write(t, s);
    for (node *n = t->buckets[b]; n; n = n->next)
        if (n->key == k) { n->val = v; unlock(t, s); return 0; }
    /* Allocate inside the critical section: a speculative allocation before locking would have to be
     * freed again on the update path; the pool fast path is a few instructions. */
    node *nn = node_alloc(t);
    nn->key = k; nn->val = v; nn->next = t->buckets[b];
    t->buckets[b] = nn;
    count_add(t, s, +1);
    unlock(t, s);
    return 1;
#endif
}

int ht_erase(ht_table *t, uint64_t k) {
    size_t b = ht_bucket_of(t, k);
    char *s = slot_of(t, b);
    lock_write(t, s);
    for (node **pp = &t->buckets[b]; *pp; pp = &(*pp)->next) {
        node *n = *pp;
        if (n->key == k) {
            *pp = n->next;
            count_add(t, s, -1);
            unlock(t, s);
            node_free(t, n);   /* unlinked under the lock: no other thread can reach n any more */
            return 1;
        }
    }
    unlock(t, s);
    return 0;
}

size_t ht_size(ht_table *t) {
#ifdef BUG_UNLOCKED_SIZE
    return t->racy_size;
#else
    if (t->cfg.size_mode == HT_SIZE_GLOBAL)
        return atomic_load_explicit(&t->gsize, memory_order_relaxed);
    size_t sum = 0;
    for (size_t s = 0; s < t->cfg.nstripes; s++)
        sum += atomic_load_explicit(slot_count(t, t->slots + s * t->stride), memory_order_relaxed);
    return sum;
#endif
}

size_t ht_stripe_stride(const ht_table *t) { return t->stride; }

size_t ht_count_nodes(ht_table *t) {
    size_t c = 0;
    for (size_t b = 0; b < t->cfg.nbuckets; b++)
        for (node *n = t->buckets[b]; n; n = n->next) c++;
    return c;
}

void ht_foreach(ht_table *t, void (*fn)(uint64_t, ht_value, void *), void *arg) {
    for (size_t b = 0; b < t->cfg.nbuckets; b++)
        for (node *n = t->buckets[b]; n; n = n->next) fn(n->key, n->val, arg);
}

int ht_check(ht_table *t, char *err, size_t errlen) {
    size_t S = t->cfg.nstripes;
    size_t *per = calloc(S, sizeof *per);
    if (!per) { snprintf(err, errlen, "calloc failed"); return -1; }
    size_t total = 0;
    int rc = 0;
    for (size_t b = 0; b < t->cfg.nbuckets && !rc; b++) {
        for (node *n = t->buckets[b]; n; n = n->next) {
            if (ht_bucket_of(t, n->key) != b) {           /* I2 */
                snprintf(err, errlen, "I2: key %llu in bucket %zu, belongs in %zu",
                         (unsigned long long)n->key, b, ht_bucket_of(t, n->key));
                rc = -1; break;
            }
            for (node *m = n->next; m; m = m->next)      /* I1 (a key can only be in its own chain) */
                if (m->key == n->key) {
                    snprintf(err, errlen, "I1: duplicate key %llu in bucket %zu",
                             (unsigned long long)n->key, b);
                    rc = -1; break;
                }
            if (rc) break;
            per[b & t->smask]++; total++;
        }
    }
    for (size_t s = 0; s < S && !rc; s++) {               /* I3 per stripe */
        size_t c = atomic_load(slot_count(t, t->slots + s * t->stride));
        if (c != per[s]) {
            snprintf(err, errlen, "I3: stripe %zu count %zu but %zu nodes", s, c, per[s]);
            rc = -1;
        }
    }
    if (!rc && ht_size(t) != total) {                     /* I3 total */
        snprintf(err, errlen, "I3: ht_size()=%zu but %zu nodes", ht_size(t), total);
        rc = -1;
    }
    free(per);
    return rc;
}
