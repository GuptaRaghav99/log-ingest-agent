/*
 * Open-addressing hash map from message-shape string to a counter bundle.
 *
 * Chosen over a chained map for the reason that matters at this scale: the hot
 * operation is "look up a key that is already present" (the same few thousand
 * shapes repeat millions of times), and linear probing keeps that lookup inside
 * one or two cache lines. A chained map costs a pointer dereference to a
 * randomly-placed node on every probe — the cache misses dominate everything
 * else the program does.
 *
 * Linear probing rather than quadratic or double hashing, deliberately: with a
 * decent hash and a load factor capped at 0.7, clustering stays short, and
 * linear probing is the only scheme that reads sequential memory.
 *
 * Keys are borrowed, not owned. The caller (a worker) interns them in its own
 * arena, which must outlive the map.
 */

#ifndef HASHMAP_H
#define HASHMAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Per-shape counters. Kept as one struct so a shape's whole record lands in a
 * single cache line alongside its key pointer. */
typedef struct {
    uint64_t count;
    uint64_t by_level[6];   /* indexed by log_level_t */
    uint64_t first_seen_ms; /* relative to the start of the run */
    uint64_t last_seen_ms;
    uint64_t latency_sum;   /* for a mean without a second pass */
    uint64_t latency_count;
} shape_stats;

typedef struct {
    const char  *key;   /* NULL marks an empty slot */
    uint32_t     key_len;
    uint64_t     hash;  /* cached: makes resize rehash-free and probes cheap */
    shape_stats  stats;
} hashmap_entry;

typedef struct {
    hashmap_entry *entries;
    size_t         capacity; /* power of two */
    size_t         mask;
    size_t         size;
    size_t         probes;   /* cumulative slots examined, for the report */
    size_t         upserts;  /* cumulative upsert calls; probes/upserts is the
                              * number that says whether the hash is doing its
                              * job */
} hashmap;

bool hashmap_init(hashmap *map, size_t initial_capacity);
void hashmap_destroy(hashmap *map);

/*
 * Returns the entry for `key`, creating it if absent.
 * Returns NULL only if a growth allocation failed.
 * The returned pointer is invalidated by any subsequent insert that grows the
 * map — read or update it before calling again.
 */
shape_stats *hashmap_upsert(hashmap *map, const char *key, size_t key_len);

/* Returns NULL when absent. Never mutates the map. */
shape_stats *hashmap_get(const hashmap *map, const char *key, size_t key_len);

/*
 * Merges `src` into `dst`, summing counters. Used to fold each worker's
 * thread-local map into the final result — the reduce half of the design, and
 * the reason no lock is needed anywhere on the hot path.
 * Returns false if a growth allocation failed.
 */
bool hashmap_merge(hashmap *dst, const hashmap *src);

/* Iteration: returns false when finished. `*cursor` starts at 0. */
bool hashmap_next(const hashmap *map, size_t *cursor, const hashmap_entry **out);

double hashmap_load_factor(const hashmap *map);

/* FNV-1a. Exposed for the tests. */
uint64_t hashmap_hash(const char *key, size_t len);

#endif /* HASHMAP_H */
