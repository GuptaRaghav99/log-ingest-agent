/*
 * Lock-free single-producer / single-consumer ring buffer.
 *
 * The whole design of this agent falls out of the SPSC constraint. One reader
 * thread owns the file and hands work out; each worker owns exactly one ring.
 * That means every queue in the system has precisely one producer and one
 * consumer, which is the only case where a ring buffer can be made lock-free
 * with nothing but two atomic counters and a pair of memory barriers.
 *
 * The alternative — one shared MPMC queue behind a mutex — puts every worker on
 * the same cache line and the same lock, and at a few million lines a second
 * that lock is the program.
 *
 * Memory ordering, which is the part that is easy to get subtly wrong:
 *
 *   producer: writes slot, then RELEASE-stores tail
 *   consumer: ACQUIRE-loads tail, then reads slot
 *
 * The release/acquire pair on `tail` is what publishes the slot write. The same
 * pairing on `head` publishes the slot becoming free. Both sides load their own
 * counter relaxed, because nobody else writes it.
 *
 * Counters are free-running and never wrapped; indices are taken modulo the
 * capacity. Unsigned overflow is defined behaviour in C and the difference
 * `tail - head` stays correct across it, which is why "is it full or empty?"
 * needs no spare slot and no extra flag.
 */

#ifndef SPSC_RING_H
#define SPSC_RING_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A borrowed slice of the mmap'd input. No ownership, no copy. */
typedef struct {
    const char *data;
    uint32_t    len;
} line_t;

typedef struct {
    /* Producer-owned. Padded onto its own cache line so the producer's stores
     * to `tail` do not invalidate the consumer's cache line holding `head`.
     * Without this padding the two threads ping-pong one line between cores and
     * throughput drops by roughly half. */
    _Alignas(64) _Atomic size_t tail;

    /* Consumer-owned. */
    _Alignas(64) _Atomic size_t head;

    /* Read-only after construction. */
    _Alignas(64) size_t   capacity;   /* power of two */
    size_t                mask;       /* capacity - 1 */
    line_t               *slots;

    /* Set by the producer when no further items will arrive. */
    _Atomic bool closed;
} spsc_ring;

/*
 * capacity is rounded up to a power of two (minimum 2) so the modulo is a
 * bitmask rather than a division.
 * Returns false only on allocation failure.
 */
bool spsc_ring_init(spsc_ring *ring, size_t capacity);

void spsc_ring_destroy(spsc_ring *ring);

/* Producer side. Returns false when the ring is full; never blocks. */
bool spsc_ring_push(spsc_ring *ring, line_t item);

/* Consumer side. Returns false when the ring is empty; never blocks. */
bool spsc_ring_pop(spsc_ring *ring, line_t *out);

/* Producer signals end of stream. The consumer keeps draining until empty. */
void spsc_ring_close(spsc_ring *ring);

bool spsc_ring_is_closed(const spsc_ring *ring);

/* Approximate; exact only when observed by the thread that owns both ends. */
size_t spsc_ring_size(const spsc_ring *ring);

#endif /* SPSC_RING_H */
