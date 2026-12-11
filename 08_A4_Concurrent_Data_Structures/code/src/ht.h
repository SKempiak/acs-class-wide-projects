/*
 * ht.h — separately chained hash table with selectable synchronization.
 *
 * Keys are 64-bit integers, values a fixed 16-byte payload. The bucket count B is fixed at
 * creation (load factor = n/B, chosen ~1 by the caller) and never changes: no resizing, so
 * every key maps to one bucket for the table's lifetime and every operation needs exactly one
 * lock (see "Lock ordering" below).
 *
 * Strategies (same table code; selected at run time):
 *   HT_COARSE   one global pthread_mutex_t           (implemented as HT_STRIPED with S = 1)
 *   HT_STRIPED  S pthread_mutex_t stripes; bucket b is protected by stripe b mod S
 *   HT_RWLOCK   S pthread_rwlock_t stripes; find() takes the read side, insert/erase the write side
 *
 * Each stripe slot holds the lock followed by that stripe's element count. With pad = 64 or 128
 * the slots are padded/aligned to that many bytes (one slot per cache line or per adjacent-line
 * pair); with pad = 0 they are packed at their natural size (48 B for a mutex slot), so
 * neighbouring stripes share cache lines (the false-sharing experiment).
 *
 * Invariants (hold whenever no operation is in progress; checked by ht_check()):
 *   I1  every key is present at most once;
 *   I2  a node with key k is in exactly the chain of bucket(hash(k)) = hash(k)*B >> 64;
 *   I3  the count of stripe s equals the number of nodes in the buckets b with b mod S = s, and
 *       ht_size() equals the sum of all chain lengths.
 * Lock ordering: every operation acquires exactly one stripe lock (the stripe of its key's bucket)
 *   and releases it before returning; no thread ever holds two table locks, so there is no
 *   ordering cycle and no deadlock. ht_size() takes no lock.
 * Memory safety: chains are traversed only while holding the stripe lock (no lock-free reads);
 *   erase unlinks and frees a node while holding the write side of that same lock, so no other
 *   thread can hold a pointer to it: no use-after-free.
 * ht_size() semantics under concurrency: it sums the per-stripe counts with relaxed atomic loads,
 *   without locks. Each count is exact at the moment it is read, but the stripes are read at
 *   different instants, so the sum is not linearizable (it can count a key that moved between
 *   stripes twice or not at all). When the table is quiescent it is exact. With
 *   HT_SIZE_GLOBAL a single relaxed atomic counter is used instead (linearizable value, but one
 *   cache line written by every insert/erase: a coherence hot spot).
 *
 * Deliberate bugs for the race-detection demonstration (compile-time only):
 *   -DBUG_UNLOCKED_SIZE   ht_size() reads a plain size_t that every stripe increments under its own
 *                         lock: correct with one lock, a data race with S > 1 (lost updates).
 *   -DBUG_CHECK_THEN_ACT  insert() looks the key up under the lock, releases it, then re-acquires it
 *                         to link a new node: an atomicity violation (duplicate keys) that is not a
 *                         data race, so ThreadSanitizer cannot see it.
 */
#ifndef A4_HT_H
#define A4_HT_H

#include <stddef.h>
#include <stdint.h>

typedef enum { HT_COARSE = 0, HT_STRIPED = 1, HT_RWLOCK = 2 } ht_strategy;
typedef enum { HT_SIZE_STRIPE = 0, HT_SIZE_GLOBAL = 1 } ht_size_mode;
typedef enum { HT_ALLOC_POOL = 0, HT_ALLOC_MALLOC = 1 } ht_alloc_mode;

typedef struct { uint64_t a, b; } ht_value;   /* 16-byte payload */

typedef struct {
    ht_strategy   strategy;
    size_t        nbuckets;   /* B >= 1 (any value; multiply-shift reduction, no modulo) */
    size_t        nstripes;   /* S, a power of two <= B; forced to 1 for HT_COARSE */
    size_t        pad;        /* 0 (packed), 64 or 128: stripe-slot stride/alignment */
    ht_size_mode  size_mode;
    ht_alloc_mode alloc;
} ht_config;

typedef struct ht_table ht_table;

ht_table *ht_create(const ht_config *cfg);         /* NULL on bad config */
void      ht_destroy(ht_table *t);                  /* quiescent only */

int    ht_insert(ht_table *t, uint64_t k, ht_value v); /* 1 = inserted new key, 0 = updated */
int    ht_find(ht_table *t, uint64_t k, ht_value *out); /* 1 = found (copies value), 0 = absent */
int    ht_erase(ht_table *t, uint64_t k);           /* 1 = erased, 0 = absent */
size_t ht_size(ht_table *t);

/* Quiescent invariant check (I1-I3). Returns 0 if all hold, else writes a message to err. */
int ht_check(ht_table *t, char *err, size_t errlen);
/* Quiescent: number of nodes reachable from the buckets (ignores the counters). */
size_t ht_count_nodes(ht_table *t);
/* Quiescent: calls fn for every (key, value) pair. */
void ht_foreach(ht_table *t, void (*fn)(uint64_t k, ht_value v, void *arg), void *arg);

size_t      ht_stripe_stride(const ht_table *t);    /* bytes between stripe slots */
const char *ht_strategy_name(ht_strategy s);
int         ht_strategy_parse(const char *s, ht_strategy *out);
uint64_t    ht_hash(uint64_t k);
size_t      ht_bucket_of(const ht_table *t, uint64_t k);

/* Node allocator statistics (pool mode): chunks allocated by all threads so far. */
size_t ht_pool_chunks(void);

#endif /* A4_HT_H */
