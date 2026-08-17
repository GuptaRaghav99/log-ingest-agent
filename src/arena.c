#include "arena.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define DEFAULT_BLOCK_SIZE (1u << 20) /* 1 MiB */
#define ALIGNMENT          (sizeof(void *) * 2)

struct arena_block {
    arena_block *next;
    size_t       capacity;
    size_t       used;
    /* Flexible array member: the block header and its storage are one
     * allocation, which halves the malloc count and keeps them adjacent. */
    unsigned char data[];
};

static size_t align_up(size_t value)
{
    return (value + (ALIGNMENT - 1)) & ~(ALIGNMENT - 1);
}

static arena_block *block_new(size_t capacity)
{
    arena_block *block = malloc(sizeof(arena_block) + capacity);
    if (block == NULL) {
        return NULL;
    }
    block->next     = NULL;
    block->capacity = capacity;
    block->used     = 0;
    return block;
}

bool arena_init(arena *a, size_t block_size)
{
    a->block_size  = block_size ? block_size : DEFAULT_BLOCK_SIZE;
    a->head        = block_new(a->block_size);
    a->total_bytes = a->head ? a->block_size : 0;
    a->used_bytes  = 0;
    a->block_count = a->head ? 1 : 0;
    return a->head != NULL;
}

void arena_destroy(arena *a)
{
    arena_block *block = a->head;
    while (block != NULL) {
        arena_block *next = block->next;
        free(block);
        block = next;
    }
    a->head        = NULL;
    a->total_bytes = 0;
    a->used_bytes  = 0;
    a->block_count = 0;
}

void *arena_alloc(arena *a, size_t bytes)
{
    if (a->head == NULL || bytes == 0) {
        return NULL;
    }

    const size_t needed = align_up(bytes);

    /* Guard against the alignment round-up overflowing on a hostile size. */
    if (needed < bytes) {
        return NULL;
    }

    if (a->head->used + needed <= a->head->capacity) {
        void *pointer = a->head->data + a->head->used;
        a->head->used += needed;
        a->used_bytes += needed;
        return pointer;
    }

    /* Does not fit. An allocation bigger than a standard block gets a block
     * sized to it; the remaining space in the current block is abandoned, which
     * is the price of never walking a free list. */
    const size_t capacity = needed > a->block_size ? needed : a->block_size;
    arena_block *block = block_new(capacity);
    if (block == NULL) {
        return NULL;
    }

    block->next  = a->head;
    block->used  = needed;
    a->head      = block;
    a->total_bytes += capacity;
    a->used_bytes  += needed;
    a->block_count += 1;
    return block->data;
}

char *arena_strndup(arena *a, const char *src, size_t len)
{
    char *copy = arena_alloc(a, len + 1);
    if (copy == NULL) {
        return NULL;
    }
    if (len > 0) {
        memcpy(copy, src, len);
    }
    copy[len] = '\0';
    return copy;
}
