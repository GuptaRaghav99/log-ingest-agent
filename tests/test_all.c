/*
 * Unit tests. No framework: a handful of macros is genuinely enough for C, and
 * a dependency-free test binary is one that still builds in five years.
 *
 * Run under the sanitizers too — `make test-asan` and `make test-tsan`. The
 * threaded ring test in particular is meaningless without ThreadSanitizer: a
 * data race in a lock-free structure passes a normal test run every time,
 * right up until it does not.
 */

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/arena.h"
#include "../src/hashmap.h"
#include "../src/histogram.h"
#include "../src/parser.h"
#include "../src/spsc_ring.h"

static int tests_run = 0;
static int tests_failed = 0;
static const char *current_test = "";

#define CHECK(condition)                                                       \
    do {                                                                       \
        if (!(condition)) {                                                    \
            printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #condition);      \
            tests_failed++;                                                    \
            return;                                                            \
        }                                                                      \
    } while (0)

#define CHECK_EQ_U64(actual, expected)                                         \
    do {                                                                       \
        unsigned long long a_ = (unsigned long long)(actual);                  \
        unsigned long long e_ = (unsigned long long)(expected);                \
        if (a_ != e_) {                                                        \
            printf("  FAIL %s:%d  %s == %llu, expected %llu\n",                \
                   __FILE__, __LINE__, #actual, a_, e_);                       \
            tests_failed++;                                                    \
            return;                                                            \
        }                                                                      \
    } while (0)

#define CHECK_STR_EQ(actual, expected)                                         \
    do {                                                                       \
        if (strcmp((actual), (expected)) != 0) {                               \
            printf("  FAIL %s:%d  got \"%s\", expected \"%s\"\n",              \
                   __FILE__, __LINE__, (actual), (expected));                  \
            tests_failed++;                                                    \
            return;                                                            \
        }                                                                      \
    } while (0)

#define RUN(test)                                                              \
    do {                                                                       \
        current_test = #test;                                                  \
        tests_run++;                                                           \
        int before = tests_failed;                                             \
        test();                                                                \
        printf("  %s %s\n", tests_failed == before ? "ok  " : "FAIL", #test);  \
    } while (0)

/* ==========================================================================
 * spsc_ring
 * ========================================================================== */

static line_t make_line(size_t n)
{
    /* The pointer value is the payload under test, not a real string. */
    return (line_t){(const char *)(uintptr_t)(n + 1), (uint32_t)n};
}

static void test_ring_push_pop_fifo(void)
{
    spsc_ring ring;
    CHECK(spsc_ring_init(&ring, 8));

    for (size_t i = 0; i < 8; i++) {
        CHECK(spsc_ring_push(&ring, make_line(i)));
    }
    /* Full: capacity is honoured exactly, with no wasted sentinel slot. */
    CHECK(!spsc_ring_push(&ring, make_line(99)));
    CHECK_EQ_U64(spsc_ring_size(&ring), 8);

    for (size_t i = 0; i < 8; i++) {
        line_t out;
        CHECK(spsc_ring_pop(&ring, &out));
        CHECK_EQ_U64(out.len, i);
    }
    line_t out;
    CHECK(!spsc_ring_pop(&ring, &out));

    spsc_ring_destroy(&ring);
}

static void test_ring_capacity_rounds_to_power_of_two(void)
{
    spsc_ring ring;
    CHECK(spsc_ring_init(&ring, 100));
    CHECK_EQ_U64(ring.capacity, 128);
    CHECK_EQ_U64(ring.mask, 127);
    spsc_ring_destroy(&ring);

    CHECK(spsc_ring_init(&ring, 1));
    CHECK_EQ_U64(ring.capacity, 2);
    spsc_ring_destroy(&ring);
}

static void test_ring_wraps_around(void)
{
    /* Push and pop far more items than the capacity, so the free-running
     * counters wrap the index many times over. */
    spsc_ring ring;
    CHECK(spsc_ring_init(&ring, 4));

    for (size_t i = 0; i < 1000; i++) {
        CHECK(spsc_ring_push(&ring, make_line(i)));
        line_t out;
        CHECK(spsc_ring_pop(&ring, &out));
        CHECK_EQ_U64(out.len, i);
    }
    spsc_ring_destroy(&ring);
}

#define THREADED_ITEMS 200000

typedef struct {
    spsc_ring *ring;
    size_t     received;
    bool       ordered;
} consumer_args;

static void *consumer_main(void *argument)
{
    consumer_args *args = argument;
    args->ordered = true;

    while (args->received < THREADED_ITEMS) {
        line_t out;
        if (spsc_ring_pop(args->ring, &out)) {
            if (out.len != (uint32_t)args->received) {
                args->ordered = false;
            }
            args->received++;
        } else if (spsc_ring_is_closed(args->ring)) {
            if (!spsc_ring_pop(args->ring, &out)) {
                break;
            }
            if (out.len != (uint32_t)args->received) {
                args->ordered = false;
            }
            args->received++;
        }
    }
    return NULL;
}

static void test_ring_is_correct_across_threads(void)
{
    /* A deliberately small ring so the producer hits "full" constantly and the
     * two threads genuinely interleave. Run this under `make test-tsan`. */
    spsc_ring ring;
    CHECK(spsc_ring_init(&ring, 64));

    consumer_args args = {&ring, 0, false};
    pthread_t consumer;
    CHECK(pthread_create(&consumer, NULL, consumer_main, &args) == 0);

    for (size_t i = 0; i < THREADED_ITEMS; i++) {
        while (!spsc_ring_push(&ring, make_line(i))) {
            /* spin: the consumer will drain */
        }
    }
    spsc_ring_close(&ring);
    pthread_join(consumer, NULL);

    CHECK_EQ_U64(args.received, THREADED_ITEMS);
    CHECK(args.ordered);
    spsc_ring_destroy(&ring);
}

/* ==========================================================================
 * arena
 * ========================================================================== */

static void test_arena_allocates_and_aligns(void)
{
    arena a;
    CHECK(arena_init(&a, 4096));

    for (size_t i = 0; i < 100; i++) {
        void *pointer = arena_alloc(&a, 1 + (i % 17));
        CHECK(pointer != NULL);
        /* Every allocation must be suitably aligned regardless of the odd
         * sizes requested before it. */
        CHECK(((uintptr_t)pointer % sizeof(void *)) == 0);
    }
    CHECK(a.used_bytes > 0);
    arena_destroy(&a);
}

static void test_arena_grows_with_new_blocks(void)
{
    arena a;
    CHECK(arena_init(&a, 256));
    CHECK_EQ_U64(a.block_count, 1);

    for (size_t i = 0; i < 40; i++) {
        CHECK(arena_alloc(&a, 64) != NULL);
    }
    CHECK(a.block_count > 1);
    arena_destroy(&a);
}

static void test_arena_handles_oversized_allocation(void)
{
    /* Bigger than a block: must get its own block rather than fail. */
    arena a;
    CHECK(arena_init(&a, 128));
    char *big = arena_alloc(&a, 100000);
    CHECK(big != NULL);
    memset(big, 'x', 100000); /* ASan catches an under-sized block here */
    arena_destroy(&a);
}

static void test_arena_strndup_copies_and_terminates(void)
{
    arena a;
    CHECK(arena_init(&a, 4096));

    const char *source = "hello world";
    char *copy = arena_strndup(&a, source, 5);
    CHECK(copy != NULL);
    CHECK_STR_EQ(copy, "hello");
    CHECK(copy != source);

    char *empty = arena_strndup(&a, "", 0);
    CHECK(empty != NULL);
    CHECK_STR_EQ(empty, "");

    arena_destroy(&a);
}

/* ==========================================================================
 * hashmap
 * ========================================================================== */

static void test_hashmap_upsert_and_get(void)
{
    hashmap map;
    CHECK(hashmap_init(&map, 8));

    shape_stats *a = hashmap_upsert(&map, "alpha", 5);
    CHECK(a != NULL);
    a->count = 7;

    /* Upsert of an existing key returns the same record, not a fresh one. */
    shape_stats *again = hashmap_upsert(&map, "alpha", 5);
    CHECK(again == a);
    CHECK_EQ_U64(again->count, 7);
    CHECK_EQ_U64(map.size, 1);

    CHECK(hashmap_get(&map, "beta", 4) == NULL);
    hashmap_destroy(&map);
}

static void test_hashmap_grows_and_keeps_everything(void)
{
    /* Starts at capacity 8; 500 keys forces several resizes. The point is that
     * nothing is lost when the table is rebuilt. */
    hashmap map;
    CHECK(hashmap_init(&map, 8));

    char keys[500][16];
    for (size_t i = 0; i < 500; i++) {
        snprintf(keys[i], sizeof(keys[i]), "key-%zu", i);
        shape_stats *stats = hashmap_upsert(&map, keys[i], strlen(keys[i]));
        CHECK(stats != NULL);
        stats->count = i;
    }
    CHECK_EQ_U64(map.size, 500);
    CHECK(hashmap_load_factor(&map) <= 0.70);

    for (size_t i = 0; i < 500; i++) {
        shape_stats *stats = hashmap_get(&map, keys[i], strlen(keys[i]));
        CHECK(stats != NULL);
        CHECK_EQ_U64(stats->count, i);
    }
    hashmap_destroy(&map);
}

static void test_hashmap_distinguishes_prefix_keys(void)
{
    /* Keys are (pointer, length): "ab" must not match "abc" just because the
     * first two bytes agree. */
    hashmap map;
    CHECK(hashmap_init(&map, 8));

    hashmap_upsert(&map, "abc", 2)->count = 1;  /* "ab" */
    hashmap_upsert(&map, "abc", 3)->count = 2;  /* "abc" */

    CHECK_EQ_U64(map.size, 2);
    CHECK_EQ_U64(hashmap_get(&map, "ab", 2)->count, 1);
    CHECK_EQ_U64(hashmap_get(&map, "abc", 3)->count, 2);
    hashmap_destroy(&map);
}

static void test_hashmap_merge_sums_and_takes_extremes(void)
{
    hashmap left, right;
    CHECK(hashmap_init(&left, 8));
    CHECK(hashmap_init(&right, 8));

    shape_stats *a = hashmap_upsert(&left, "shared", 6);
    a->count = 10;
    a->by_level[LOG_ERROR] = 4;
    a->first_seen_ms = 500;
    a->last_seen_ms  = 900;

    shape_stats *b = hashmap_upsert(&right, "shared", 6);
    b->count = 5;
    b->by_level[LOG_ERROR] = 3;
    b->first_seen_ms = 100;   /* earlier */
    b->last_seen_ms  = 700;   /* not later */

    hashmap_upsert(&right, "only-right", 10)->count = 2;

    CHECK(hashmap_merge(&left, &right));
    CHECK_EQ_U64(left.size, 2);

    shape_stats *merged = hashmap_get(&left, "shared", 6);
    CHECK_EQ_U64(merged->count, 15);
    CHECK_EQ_U64(merged->by_level[LOG_ERROR], 7);
    /* Extremes, not sums: adding these would produce nonsense timestamps. */
    CHECK_EQ_U64(merged->first_seen_ms, 100);
    CHECK_EQ_U64(merged->last_seen_ms, 900);

    CHECK_EQ_U64(hashmap_get(&left, "only-right", 10)->count, 2);

    hashmap_destroy(&left);
    hashmap_destroy(&right);
}

static void test_hash_spreads_similar_keys(void)
{
    /* Keys sharing a long prefix are the realistic case (log messages differ at
     * the end). If the low bits — the ones the bitmask index uses — do not
     * vary, every one of these lands in the same bucket. */
    uint64_t seen[64];
    size_t collisions = 0;

    for (size_t i = 0; i < 64; i++) {
        char key[64];
        snprintf(key, sizeof(key), "connection pool exhausted on shard %zu", i);
        seen[i] = hashmap_hash(key, strlen(key)) & 63;
    }
    for (size_t i = 0; i < 64; i++) {
        for (size_t j = i + 1; j < 64; j++) {
            if (seen[i] == seen[j]) {
                collisions++;
            }
        }
    }
    /* ~64 balls in 64 bins collides plenty by birthday; this only catches a
     * hash that is outright broken. */
    CHECK(collisions < 40);
}

/* ==========================================================================
 * parser
 * ========================================================================== */

static void test_parser_reads_logfmt_fields(void)
{
    const char *line =
        "ts=2026-08-18T10:00:00Z level=warn service=payments-api "
        "msg=\"Connection is not available\" latency_ms=4200";

    log_record_t record;
    CHECK(parser_parse_logfmt(line, strlen(line), &record));
    CHECK(record.level == LOG_WARN);
    CHECK_EQ_U64(record.service_len, 12);
    CHECK(memcmp(record.service, "payments-api", 12) == 0);
    CHECK(memcmp(record.message, "Connection is not available", 27) == 0);
    CHECK_EQ_U64(record.latency_ms, 4200);
}

static void test_parser_handles_quotes_and_escapes(void)
{
    const char *line = "level=error msg=\"said \\\"boom\\\" twice\" n=2";
    log_record_t record;
    CHECK(parser_parse_logfmt(line, strlen(line), &record));
    CHECK(record.level == LOG_ERROR);
    /* The escaped quote must not terminate the value. */
    CHECK_EQ_U64(record.message_len, strlen("said \\\"boom\\\" twice"));
}

static void test_parser_rejects_non_log_lines(void)
{
    log_record_t record;
    const char *junk = "this is not a log line";
    CHECK(!parser_parse_logfmt(junk, strlen(junk), &record));
}

static void test_parser_level_aliases(void)
{
    CHECK(parser_level_from("WARNING", 7) == LOG_WARN);
    CHECK(parser_level_from("err", 3) == LOG_ERROR);
    CHECK(parser_level_from("Critical", 8) == LOG_FATAL);
    /* Unknown levels default to INFO rather than dropping the line. */
    CHECK(parser_level_from("bananas", 7) == LOG_INFO);
}

static void normalise_to(const char *input, char *out, size_t cap)
{
    parser_normalise(input, strlen(input), out, cap);
}

static void test_normalise_collapses_variable_tokens(void)
{
    char out[256];

    normalise_to("timeout calling user 8842 after 1500ms", out, sizeof(out));
    CHECK_STR_EQ(out, "timeout calling user # after #ms");

    normalise_to("connection refused from 10.0.3.14 port 5432", out, sizeof(out));
    CHECK_STR_EQ(out, "connection refused from # port #");

    normalise_to("session 550e8400-e29b-41d4-a716-446655440000 expired",
                 out, sizeof(out));
    CHECK_STR_EQ(out, "session # expired");
}

static void test_normalise_produces_one_shape_for_many_messages(void)
{
    /* The entire point of the agent: these must collapse to one key. */
    char a[256], b[256], c[256];
    normalise_to("timeout calling user 8842 from 10.0.3.14", a, sizeof(a));
    normalise_to("timeout calling user 91 from 10.0.9.7", b, sizeof(b));
    normalise_to("timeout calling user 7 from 192.168.0.1", c, sizeof(c));

    CHECK_STR_EQ(a, b);
    CHECK_STR_EQ(b, c);
}

static void test_normalise_keeps_genuinely_different_messages_apart(void)
{
    char a[256], b[256];
    normalise_to("timeout calling ledger", a, sizeof(a));
    normalise_to("timeout calling billing", b, sizeof(b));
    CHECK(strcmp(a, b) != 0);
}

static void test_normalise_collapses_adjacent_placeholders(void)
{
    /* Without collapsing, "user 10 of 20" and "user 5 of 7" would differ by
     * placeholder count on inputs with runs of numbers. */
    char a[256], b[256];
    normalise_to("retry 1 2 3 4 5 done", a, sizeof(a));
    normalise_to("retry 9 8 done", b, sizeof(b));
    CHECK_STR_EQ(a, b);
}

static void test_normalise_collapses_whitespace(void)
{
    char a[256], b[256];
    normalise_to("pool    exhausted", a, sizeof(a));
    normalise_to("pool exhausted", b, sizeof(b));
    CHECK_STR_EQ(a, b);
    CHECK_STR_EQ(a, "pool exhausted");
}

static void test_normalise_truncates_without_overflowing(void)
{
    /* ASan turns any off-by-one here into a hard failure. */
    char big[4096];
    memset(big, 'a', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';

    char out[32];
    const size_t written = parser_normalise(big, strlen(big), out, sizeof(out));
    CHECK(written < sizeof(out));
    CHECK_EQ_U64(strlen(out), written);
}

static void test_normalise_short_hex_is_a_word(void)
{
    /* "cafe" and "deadbeef" are both hex; only the long one is an id. */
    char out[128];
    normalise_to("cafe order deadbeefcafe1234 placed", out, sizeof(out));
    CHECK_STR_EQ(out, "cafe order # placed");
}

/* ==========================================================================
 * histogram
 * ========================================================================== */

static void test_histogram_percentiles_are_close(void)
{
    histogram h;
    histogram_init(&h);

    /* Uniform 1..1000: p50 ≈ 500, p99 ≈ 990, within one bucket width. */
    for (uint64_t i = 1; i <= 1000; i++) {
        histogram_record(&h, i);
    }
    CHECK_EQ_U64(h.count, 1000);
    CHECK_EQ_U64(h.min, 1);
    CHECK_EQ_U64(h.max, 1000);

    const uint64_t p50 = histogram_quantile(&h, 0.50);
    const uint64_t p99 = histogram_quantile(&h, 0.99);

    CHECK(p50 >= 450 && p50 <= 560);
    CHECK(p99 >= 960 && p99 <= 1000);
    /* Never above the true maximum, whatever the bucket bound says. */
    CHECK(p99 <= h.max);
}

static void test_histogram_small_values_are_exact(void)
{
    histogram h;
    histogram_init(&h);
    for (uint64_t i = 0; i < 16; i++) {
        histogram_record(&h, i);
    }
    /* Below the first full magnitude every value gets its own bucket. */
    CHECK_EQ_U64(histogram_quantile(&h, 1.0), 15);
    CHECK_EQ_U64(h.min, 0);
}

static void test_histogram_tail_is_not_hidden_by_the_mean(void)
{
    histogram h;
    histogram_init(&h);
    for (size_t i = 0; i < 9900; i++) {
        histogram_record(&h, 10);
    }
    for (size_t i = 0; i < 100; i++) {
        histogram_record(&h, 30000);
    }

    /* The mean says ~310ms and hides the outage; p99 does not. */
    CHECK(histogram_mean(&h) < 500.0);
    CHECK(histogram_quantile(&h, 0.50) <= 12);
    CHECK(histogram_quantile(&h, 0.999) >= 20000);
}

static void test_histogram_merge_adds_buckets(void)
{
    histogram a, b;
    histogram_init(&a);
    histogram_init(&b);

    for (uint64_t i = 0; i < 100; i++) {
        histogram_record(&a, 5);
        histogram_record(&b, 5000);
    }
    histogram_merge(&a, &b);

    CHECK_EQ_U64(a.count, 200);
    CHECK_EQ_U64(a.min, 5);
    CHECK_EQ_U64(a.max, 5000);
    CHECK(histogram_quantile(&a, 0.25) <= 6);
    CHECK(histogram_quantile(&a, 0.75) >= 4000);
}

static void test_histogram_empty_is_safe(void)
{
    histogram h;
    histogram_init(&h);
    CHECK_EQ_U64(histogram_quantile(&h, 0.99), 0);
    CHECK(histogram_mean(&h) == 0.0);
}

/* ========================================================================== */

int main(void)
{
    printf("spsc_ring\n");
    RUN(test_ring_push_pop_fifo);
    RUN(test_ring_capacity_rounds_to_power_of_two);
    RUN(test_ring_wraps_around);
    RUN(test_ring_is_correct_across_threads);

    printf("arena\n");
    RUN(test_arena_allocates_and_aligns);
    RUN(test_arena_grows_with_new_blocks);
    RUN(test_arena_handles_oversized_allocation);
    RUN(test_arena_strndup_copies_and_terminates);

    printf("hashmap\n");
    RUN(test_hashmap_upsert_and_get);
    RUN(test_hashmap_grows_and_keeps_everything);
    RUN(test_hashmap_distinguishes_prefix_keys);
    RUN(test_hashmap_merge_sums_and_takes_extremes);
    RUN(test_hash_spreads_similar_keys);

    printf("parser\n");
    RUN(test_parser_reads_logfmt_fields);
    RUN(test_parser_handles_quotes_and_escapes);
    RUN(test_parser_rejects_non_log_lines);
    RUN(test_parser_level_aliases);
    RUN(test_normalise_collapses_variable_tokens);
    RUN(test_normalise_produces_one_shape_for_many_messages);
    RUN(test_normalise_keeps_genuinely_different_messages_apart);
    RUN(test_normalise_collapses_adjacent_placeholders);
    RUN(test_normalise_collapses_whitespace);
    RUN(test_normalise_truncates_without_overflowing);
    RUN(test_normalise_short_hex_is_a_word);

    printf("histogram\n");
    RUN(test_histogram_percentiles_are_close);
    RUN(test_histogram_small_values_are_exact);
    RUN(test_histogram_tail_is_not_hidden_by_the_mean);
    RUN(test_histogram_merge_adds_buckets);
    RUN(test_histogram_empty_is_safe);

    printf("\n%d tests, %d failed\n", tests_run, tests_failed);
    (void)current_test;
    return tests_failed == 0 ? 0 : 1;
}
