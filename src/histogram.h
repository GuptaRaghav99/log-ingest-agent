/*
 * Fixed-memory latency histogram with logarithmic bucketing.
 *
 * Percentiles are the only latency statistic worth reporting — a mean hides
 * exactly the tail that wakes people up. But an exact p99 needs every sample
 * kept and sorted, which is unbounded memory on an unbounded stream.
 *
 * This is the HdrHistogram idea in miniature: bucket by magnitude, then
 * sub-divide each magnitude linearly. Every value is recorded with bounded
 * relative error (~1.5% here) in a fixed 4 KiB, no allocation after init, and
 * O(1) recording. Two histograms merge by adding their buckets, which is what
 * lets each worker keep its own and combine them at the end without a lock.
 *
 * The trade is honest and worth stating: p99 is accurate to a bucket width, not
 * to the microsecond. For deciding whether a service got slower, that is
 * plenty; for billing, it would not be.
 */

#ifndef HISTOGRAM_H
#define HISTOGRAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define HIST_MAGNITUDES    32  /* one per power of two, covers up to 2^32 ms */
#define HIST_SUBBUCKETS    16  /* linear subdivision within a magnitude */
#define HIST_BUCKET_COUNT  (HIST_MAGNITUDES * HIST_SUBBUCKETS)

typedef struct {
    uint64_t buckets[HIST_BUCKET_COUNT];
    uint64_t count;
    uint64_t sum;
    uint64_t min;
    uint64_t max;
} histogram;

void histogram_init(histogram *h);

/* O(1), no allocation. Negative values are ignored by the caller. */
void histogram_record(histogram *h, uint64_t value);

/* Adds every bucket of `src` into `dst`. */
void histogram_merge(histogram *dst, const histogram *src);

/*
 * quantile in [0.0, 1.0]. Returns the upper bound of the bucket containing the
 * requested quantile, which is the conservative choice: a reported p99 is never
 * lower than the true one.
 * Returns 0 for an empty histogram.
 */
uint64_t histogram_quantile(const histogram *h, double quantile);

double histogram_mean(const histogram *h);

#endif /* HISTOGRAM_H */
