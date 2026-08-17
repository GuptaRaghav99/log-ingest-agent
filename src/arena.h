/*
 * Bump-pointer arena allocator.
 *
 * Every distinct message shape the agent sees gets its key copied and kept
 * until the report is printed. That is millions of tiny, identically-lived
 * allocations, which is the exact workload general-purpose malloc is worst at:
 * per-allocation header overhead, free-list bookkeeping nobody will ever use,
 * and a lock (or at least an atomic) on every call.
 *
 * A bump allocator is a pointer increment. Nothing is freed individually; the
 * whole arena is released at once when the run ends, which is precisely the
 * lifetime these keys have.
 *
 * Each worker owns its own arena, so allocation stays thread-local and needs no
 * synchronisation at all.
 */

#ifndef ARENA_H
#define ARENA_H

#include <stdbool.h>
#include <stddef.h>

typedef struct arena_block arena_block;

typedef struct {
    arena_block *head;        /* most recent block; blocks form a free-list chain */
    size_t       block_size;  /* size of a standard block */
    size_t       total_bytes; /* bytes reserved across all blocks */
    size_t       used_bytes;  /* bytes handed out */
    size_t       block_count;
} arena;

/*
 * block_size is the standard block size; 0 selects a 1 MiB default.
 * Allocations larger than a block get their own oversized block rather than
 * failing, so a pathological input degrades instead of crashing.
 */
bool arena_init(arena *a, size_t block_size);

void arena_destroy(arena *a);

/* Returns NULL only on allocation failure. Result is aligned for any type. */
void *arena_alloc(arena *a, size_t bytes);

/* Copies `len` bytes and NUL-terminates. Returns NULL on allocation failure. */
char *arena_strndup(arena *a, const char *src, size_t len);

#endif /* ARENA_H */
