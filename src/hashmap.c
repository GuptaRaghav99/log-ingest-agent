#include "hashmap.h"

#include <stdlib.h>
#include <string.h>

#define MAX_LOAD_FACTOR 0.70

uint64_t hashmap_hash(const char *key, size_t len)
{
    /* FNV-1a, 64-bit. Fast, no table, and good enough avalanche for short
     * ASCII keys. A cryptographic hash would cost more than the probe it saves;
     * this map is not exposed to adversarial input. */
    uint64_t hash = 1469598103934665603ULL;
    for (size_t i = 0; i < len; i++) {
        hash ^= (unsigned char)key[i];
        hash *= 1099511628211ULL;
    }
    /* Final mix: FNV leaves weak entropy in the low bits, and the low bits are
     * exactly what the bitmask index uses. Without this, keys sharing a suffix
     * collide far more than they should. */
    hash ^= hash >> 32;
    return hash;
}

static size_t round_up_pow2(size_t value)
{
    if (value < 8) {
        return 8;
    }
    if ((value & (value - 1)) == 0) {
        return value;
    }
    size_t power = 8;
    while (power < value && power < (SIZE_MAX / 2)) {
        power <<= 1;
    }
    return power;
}

bool hashmap_init(hashmap *map, size_t initial_capacity)
{
    const size_t capacity = round_up_pow2(initial_capacity);
    map->entries = calloc(capacity, sizeof(hashmap_entry));
    if (map->entries == NULL) {
        return false;
    }
    map->capacity = capacity;
    map->mask     = capacity - 1;
    map->size     = 0;
    map->probes   = 0;
    map->upserts  = 0;
    return true;
}

void hashmap_destroy(hashmap *map)
{
    free(map->entries);
    map->entries  = NULL;
    map->capacity = 0;
    map->mask     = 0;
    map->size     = 0;
}

static bool key_equals(const hashmap_entry *entry, const char *key, size_t len,
                       uint64_t hash)
{
    /* Compare the cached hash first: it rejects almost every mismatch without
     * touching the key's memory at all, which is the point of caching it. */
    return entry->hash == hash
        && entry->key_len == len
        && memcmp(entry->key, key, len) == 0;
}

/* Inserts into a table known to have room and no duplicate. Used by resize. */
static void insert_fresh(hashmap_entry *entries, size_t mask, hashmap_entry entry)
{
    size_t index = (size_t)entry.hash & mask;
    while (entries[index].key != NULL) {
        index = (index + 1) & mask;
    }
    entries[index] = entry;
}

static bool grow(hashmap *map)
{
    const size_t new_capacity = map->capacity * 2;
    if (new_capacity < map->capacity) {
        return false; /* overflow */
    }

    hashmap_entry *entries = calloc(new_capacity, sizeof(hashmap_entry));
    if (entries == NULL) {
        return false;
    }

    const size_t new_mask = new_capacity - 1;
    for (size_t i = 0; i < map->capacity; i++) {
        if (map->entries[i].key != NULL) {
            /* No rehashing: the hash was cached at insert time. */
            insert_fresh(entries, new_mask, map->entries[i]);
        }
    }

    free(map->entries);
    map->entries  = entries;
    map->capacity = new_capacity;
    map->mask     = new_mask;
    return true;
}

shape_stats *hashmap_upsert(hashmap *map, const char *key, size_t key_len)
{
    if ((double)(map->size + 1) > (double)map->capacity * MAX_LOAD_FACTOR) {
        if (!grow(map)) {
            return NULL;
        }
    }

    const uint64_t hash = hashmap_hash(key, key_len);
    size_t index = (size_t)hash & map->mask;
    map->upserts++;

    for (;;) {
        map->probes++;
        hashmap_entry *entry = &map->entries[index];

        if (entry->key == NULL) {
            entry->key     = key;
            entry->key_len = (uint32_t)key_len;
            entry->hash    = hash;
            memset(&entry->stats, 0, sizeof(entry->stats));
            map->size++;
            return &entry->stats;
        }
        if (key_equals(entry, key, key_len, hash)) {
            return &entry->stats;
        }
        index = (index + 1) & map->mask;
    }
}

shape_stats *hashmap_get(const hashmap *map, const char *key, size_t key_len)
{
    const uint64_t hash = hashmap_hash(key, key_len);
    size_t index = (size_t)hash & map->mask;

    for (;;) {
        hashmap_entry *entry = &map->entries[index];
        if (entry->key == NULL) {
            return NULL;
        }
        if (key_equals(entry, key, key_len, hash)) {
            return &entry->stats;
        }
        index = (index + 1) & map->mask;
    }
}

bool hashmap_merge(hashmap *dst, const hashmap *src)
{
    for (size_t i = 0; i < src->capacity; i++) {
        const hashmap_entry *entry = &src->entries[i];
        if (entry->key == NULL) {
            continue;
        }

        shape_stats *target = hashmap_upsert(dst, entry->key, entry->key_len);
        if (target == NULL) {
            return false;
        }

        target->count += entry->stats.count;
        for (size_t level = 0; level < 6; level++) {
            target->by_level[level] += entry->stats.by_level[level];
        }
        target->latency_sum   += entry->stats.latency_sum;
        target->latency_count += entry->stats.latency_count;

        /* first/last are extremes, not sums. A merge that added them would
         * produce timestamps in the far future and nobody would notice until a
         * duration looked absurd. */
        if (target->first_seen_ms == 0
            || (entry->stats.first_seen_ms != 0
                && entry->stats.first_seen_ms < target->first_seen_ms)) {
            target->first_seen_ms = entry->stats.first_seen_ms;
        }
        if (entry->stats.last_seen_ms > target->last_seen_ms) {
            target->last_seen_ms = entry->stats.last_seen_ms;
        }
    }
    return true;
}

bool hashmap_next(const hashmap *map, size_t *cursor, const hashmap_entry **out)
{
    while (*cursor < map->capacity) {
        const hashmap_entry *entry = &map->entries[*cursor];
        (*cursor)++;
        if (entry->key != NULL) {
            *out = entry;
            return true;
        }
    }
    return false;
}

double hashmap_load_factor(const hashmap *map)
{
    return map->capacity == 0 ? 0.0 : (double)map->size / (double)map->capacity;
}
