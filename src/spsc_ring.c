#include "spsc_ring.h"

#include <stdlib.h>

static size_t round_up_pow2(size_t value)
{
    if (value < 2) {
        return 2;
    }
    /* Already a power of two? */
    if ((value & (value - 1)) == 0) {
        return value;
    }
    size_t power = 2;
    while (power < value && power < (SIZE_MAX / 2)) {
        power <<= 1;
    }
    return power;
}

bool spsc_ring_init(spsc_ring *ring, size_t capacity)
{
    capacity = round_up_pow2(capacity);

    ring->slots = calloc(capacity, sizeof(line_t));
    if (ring->slots == NULL) {
        return false;
    }

    ring->capacity = capacity;
    ring->mask     = capacity - 1;
    atomic_init(&ring->head, 0);
    atomic_init(&ring->tail, 0);
    atomic_init(&ring->closed, false);
    return true;
}

void spsc_ring_destroy(spsc_ring *ring)
{
    free(ring->slots);
    ring->slots = NULL;
    ring->capacity = 0;
    ring->mask = 0;
}

bool spsc_ring_push(spsc_ring *ring, line_t item)
{
    /* Relaxed: only this thread writes tail. */
    const size_t tail = atomic_load_explicit(&ring->tail, memory_order_relaxed);

    /* Acquire: pairs with the consumer's release store to head, and guarantees
     * we observe the slot being free before we overwrite it. */
    const size_t head = atomic_load_explicit(&ring->head, memory_order_acquire);

    if (tail - head >= ring->capacity) {
        return false; /* full */
    }

    ring->slots[tail & ring->mask] = item;

    /* Release: everything written above (the slot) is visible to any thread
     * that acquire-loads this new tail value. This store must come last. */
    atomic_store_explicit(&ring->tail, tail + 1, memory_order_release);
    return true;
}

bool spsc_ring_pop(spsc_ring *ring, line_t *out)
{
    const size_t head = atomic_load_explicit(&ring->head, memory_order_relaxed);
    const size_t tail = atomic_load_explicit(&ring->tail, memory_order_acquire);

    if (head == tail) {
        return false; /* empty */
    }

    *out = ring->slots[head & ring->mask];

    /* Release: publishes that the slot is free. Must come after the read. */
    atomic_store_explicit(&ring->head, head + 1, memory_order_release);
    return true;
}

void spsc_ring_close(spsc_ring *ring)
{
    /* Release so a consumer that sees `closed` also sees every prior push. */
    atomic_store_explicit(&ring->closed, true, memory_order_release);
}

bool spsc_ring_is_closed(const spsc_ring *ring)
{
    return atomic_load_explicit(&ring->closed, memory_order_acquire);
}

size_t spsc_ring_size(const spsc_ring *ring)
{
    const size_t tail = atomic_load_explicit(&ring->tail, memory_order_acquire);
    const size_t head = atomic_load_explicit(&ring->head, memory_order_acquire);
    return tail - head;
}
