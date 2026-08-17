#include "histogram.h"

#include <string.h>

void histogram_init(histogram *h)
{
    memset(h, 0, sizeof(*h));
    h->min = UINT64_MAX;
}

/* Index of the highest set bit; 0 for 0. */
static unsigned magnitude_of(uint64_t value)
{
    unsigned magnitude = 0;
    while (value > 1) {
        value >>= 1;
        magnitude++;
    }
    return magnitude;
}

static size_t bucket_index(uint64_t value)
{
    /* Values below the first full magnitude get their own slots, so small
     * latencies (0..15 ms) are recorded exactly rather than lumped together. */
    if (value < HIST_SUBBUCKETS) {
        return (size_t)value;
    }

    const unsigned magnitude = magnitude_of(value);
    if (magnitude >= HIST_MAGNITUDES) {
        return HIST_BUCKET_COUNT - 1; /* saturate */
    }

    /* Position within this magnitude, scaled to HIST_SUBBUCKETS slots. */
    const uint64_t magnitude_base = (uint64_t)1 << magnitude;
    const uint64_t offset = value - magnitude_base;
    const uint64_t sub = (offset * HIST_SUBBUCKETS) / magnitude_base;

    const size_t index = (size_t)magnitude * HIST_SUBBUCKETS + (size_t)sub;
    return index < HIST_BUCKET_COUNT ? index : HIST_BUCKET_COUNT - 1;
}

/* Upper bound of the values that land in `index`. */
static uint64_t bucket_upper_bound(size_t index)
{
    if (index < HIST_SUBBUCKETS) {
        return index;
    }
    const unsigned magnitude = (unsigned)(index / HIST_SUBBUCKETS);
    const uint64_t sub       = index % HIST_SUBBUCKETS;
    const uint64_t magnitude_base = (uint64_t)1 << magnitude;
    const uint64_t width = magnitude_base / HIST_SUBBUCKETS;
    return magnitude_base + (sub + 1) * (width == 0 ? 1 : width) - 1;
}

void histogram_record(histogram *h, uint64_t value)
{
    h->buckets[bucket_index(value)]++;
    h->count++;
    h->sum += value;
    if (value < h->min) {
        h->min = value;
    }
    if (value > h->max) {
        h->max = value;
    }
}

void histogram_merge(histogram *dst, const histogram *src)
{
    if (src->count == 0) {
        return;
    }
    for (size_t i = 0; i < HIST_BUCKET_COUNT; i++) {
        dst->buckets[i] += src->buckets[i];
    }
    dst->count += src->count;
    dst->sum   += src->sum;
    if (src->min < dst->min) {
        dst->min = src->min;
    }
    if (src->max > dst->max) {
        dst->max = src->max;
    }
}

uint64_t histogram_quantile(const histogram *h, double quantile)
{
    if (h->count == 0) {
        return 0;
    }
    if (quantile <= 0.0) {
        return h->min == UINT64_MAX ? 0 : h->min;
    }
    if (quantile >= 1.0) {
        return h->max;
    }

    /* Rank of the sample we want, 1-based. */
    uint64_t target = (uint64_t)(quantile * (double)h->count + 0.5);
    if (target == 0) {
        target = 1;
    }

    uint64_t cumulative = 0;
    for (size_t i = 0; i < HIST_BUCKET_COUNT; i++) {
        cumulative += h->buckets[i];
        if (cumulative >= target) {
            const uint64_t bound = bucket_upper_bound(i);
            /* Never report above the true maximum: the bucket's upper bound can
             * exceed every value actually recorded in it. */
            return bound > h->max ? h->max : bound;
        }
    }
    return h->max;
}

double histogram_mean(const histogram *h)
{
    return h->count == 0 ? 0.0 : (double)h->sum / (double)h->count;
}
