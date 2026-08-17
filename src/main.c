/*
 * logagent — a streaming log aggregation agent.
 *
 * Reads log files, collapses each message to its normalised *shape*, and
 * reports the shapes by volume with a level breakdown and latency percentiles.
 *
 * The premise: a fleet emits millions of lines an hour and perhaps two thousand
 * distinct shapes. Shipping the lines costs bandwidth and storage; shipping the
 * shapes costs neither and answers the same questions. This is the edge half of
 * a triage pipeline — it runs next to the application and sends counts, not
 * text.
 */

#include <getopt.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent.h"
#include "parser.h"

#define DEFAULT_TOP_N 15

static void handle_signal(int signal_number)
{
    (void)signal_number;
    agent_request_stop();
}

static void install_signal_handlers(void)
{
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = handle_signal;
    sigemptyset(&action.sa_mask);
    /* No SA_RESTART: a slow read should be interruptible so Ctrl-C is prompt. */
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
}

static void usage(const char *program)
{
    fprintf(stderr,
        "usage: %s [options] FILE...\n"
        "\n"
        "  -t, --threads N   worker threads (default: online CPUs - 1)\n"
        "  -q, --queue N     per-worker ring capacity (default 4096)\n"
        "  -n, --top N       shapes to display (default %d)\n"
        "  -v, --verbose     include pipeline diagnostics\n"
        "  -h, --help        this message\n",
        program, DEFAULT_TOP_N);
}

/* --------------------------------------------------------------------------
 * Report
 * -------------------------------------------------------------------------- */

static int compare_by_count(const void *lhs, const void *rhs)
{
    const hashmap_entry *a = *(const hashmap_entry *const *)lhs;
    const hashmap_entry *b = *(const hashmap_entry *const *)rhs;

    if (a->stats.count != b->stats.count) {
        return a->stats.count < b->stats.count ? 1 : -1;
    }
    /* Tie-break on the key so identical counts sort deterministically —
     * otherwise the report shuffles between runs on the same input and
     * diffing two reports becomes useless. */
    const uint32_t shortest = a->key_len < b->key_len ? a->key_len : b->key_len;
    const int order = memcmp(a->key, b->key, shortest);
    if (order != 0) {
        return order;
    }
    return (a->key_len > b->key_len) - (a->key_len < b->key_len);
}

/* Collects the map's entries into a sorted array. Caller frees. */
static const hashmap_entry **sorted_entries(const hashmap *map, size_t *count_out)
{
    const hashmap_entry **entries = malloc(map->size * sizeof(*entries));
    if (entries == NULL) {
        *count_out = 0;
        return NULL;
    }

    size_t cursor = 0;
    size_t count = 0;
    const hashmap_entry *entry;
    while (hashmap_next(map, &cursor, &entry)) {
        entries[count++] = entry;
    }
    qsort(entries, count, sizeof(*entries), compare_by_count);
    *count_out = count;
    return entries;
}

static void print_bytes(double bytes)
{
    static const char *const units[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    size_t unit = 0;
    while (bytes >= 1024.0 && unit < 4) {
        bytes /= 1024.0;
        unit++;
    }
    printf("%.2f %s", bytes, units[unit]);
}

static void print_truncated(const char *text, uint32_t len, uint32_t width)
{
    if (len <= width) {
        printf("%-*.*s", (int)width, (int)len, text);
    } else {
        printf("%-.*s...", (int)(width - 3), text);
    }
}

static void print_report(const agent_result *result, const agent_config *config)
{
    printf("\n");
    printf("════════════════════════════════════════════════════════════════════════════════════\n");
    printf(" LOG INGEST REPORT\n");
    printf("════════════════════════════════════════════════════════════════════════════════════\n");

    printf(" input      : %" PRIu64 " lines, ", result->lines_read);
    print_bytes((double)result->bytes_read);
    printf("\n");
    printf(" parsed     : %" PRIu64 " (%.1f%%), skipped %" PRIu64 "\n",
           result->lines_parsed,
           result->lines_read ? 100.0 * (double)result->lines_parsed / (double)result->lines_read : 0.0,
           result->lines_skipped);
    printf(" elapsed    : %.3f s\n", result->elapsed_sec);

    if (result->elapsed_sec > 0.0) {
        printf(" throughput : %.0f lines/s, ",
               (double)result->lines_read / result->elapsed_sec);
        print_bytes((double)result->bytes_read / result->elapsed_sec);
        printf("/s\n");
    }
    printf(" distinct   : %zu message shapes, %zu services\n",
           result->shapes.size, result->services.size);

    /* --- shapes --- */
    size_t shape_count = 0;
    const hashmap_entry **shapes = sorted_entries(&result->shapes, &shape_count);
    if (shapes == NULL) {
        printf("\n (out of memory building the report)\n");
        return;
    }

    printf("\n");
    printf("────────────────────────────────────────────────────────────────────────────────────\n");
    printf(" TOP MESSAGE SHAPES\n");
    printf("────────────────────────────────────────────────────────────────────────────────────\n");
    printf(" %10s %6s  %-50s %s\n", "COUNT", "SHARE", "SHAPE", "LEVELS");

    const size_t limit = config->top_n < shape_count ? config->top_n : shape_count;
    for (size_t i = 0; i < limit; i++) {
        const hashmap_entry *entry = shapes[i];
        printf(" %10" PRIu64 " %5.1f%%  ",
               entry->stats.count,
               result->lines_parsed
                   ? 100.0 * (double)entry->stats.count / (double)result->lines_parsed
                   : 0.0);
        print_truncated(entry->key, entry->key_len, 50);
        printf(" ");

        /* Only print levels that actually occurred; a row of six zeroes tells
         * the reader nothing and costs the width that the shape needs. */
        for (size_t level = 0; level < LOG_LEVEL_COUNT; level++) {
            if (entry->stats.by_level[level] > 0) {
                printf("%s=%" PRIu64 " ", LOG_LEVEL_NAMES[level],
                       entry->stats.by_level[level]);
            }
        }
        if (entry->stats.latency_count > 0) {
            printf("| avg %.0fms",
                   (double)entry->stats.latency_sum / (double)entry->stats.latency_count);
        }
        printf("\n");
    }
    free(shapes);

    /* --- services --- */
    size_t service_count = 0;
    const hashmap_entry **services = sorted_entries(&result->services, &service_count);
    if (services != NULL && service_count > 0) {
        printf("\n");
        printf("────────────────────────────────────────────────────────────────────────────────────\n");
        printf(" BY SERVICE\n");
        printf("────────────────────────────────────────────────────────────────────────────────────\n");
        for (size_t i = 0; i < service_count && i < 12; i++) {
            const hashmap_entry *entry = services[i];
            printf(" %-28.*s %10" PRIu64 "   ",
                   (int)entry->key_len, entry->key, entry->stats.count);
            const uint64_t bad = entry->stats.by_level[LOG_ERROR]
                               + entry->stats.by_level[LOG_FATAL];
            printf("errors %6" PRIu64 " (%.1f%%)\n", bad,
                   entry->stats.count ? 100.0 * (double)bad / (double)entry->stats.count : 0.0);
        }
    }
    free(services);

    /* --- latency --- */
    if (result->latency.count > 0) {
        printf("\n");
        printf("────────────────────────────────────────────────────────────────────────────────────\n");
        printf(" LATENCY (%" PRIu64 " samples)\n", result->latency.count);
        printf("────────────────────────────────────────────────────────────────────────────────────\n");
        printf(" min %" PRIu64 "ms   mean %.1fms   p50 %" PRIu64 "ms   p90 %" PRIu64
               "ms   p99 %" PRIu64 "ms   max %" PRIu64 "ms\n",
               result->latency.min,
               histogram_mean(&result->latency),
               histogram_quantile(&result->latency, 0.50),
               histogram_quantile(&result->latency, 0.90),
               histogram_quantile(&result->latency, 0.99),
               result->latency.max);
    }

    if (config->verbose) {
        printf("\n");
        printf("────────────────────────────────────────────────────────────────────────────────────\n");
        printf(" PIPELINE\n");
        printf("────────────────────────────────────────────────────────────────────────────────────\n");
        printf(" workers          : %zu\n",
               config->threads ? config->threads : agent_default_threads());
        printf(" producer stalls  : %" PRIu64 " (every ring full; workers were the bottleneck)\n",
               result->producer_stalls);
        printf(" shape map        : %zu/%zu slots, load %.2f, %.2f probes/upsert\n",
               result->shapes.size, result->shapes.capacity,
               hashmap_load_factor(&result->shapes),
               result->shapes.upserts
                   ? (double)result->shapes.probes / (double)result->shapes.upserts
                   : 0.0);

        size_t arena_bytes = 0;
        for (size_t i = 0; i < result->arena_count; i++) {
            arena_bytes += result->arenas[i].used_bytes;
        }
        printf(" key arenas       : %zu arena(s), ", result->arena_count);
        print_bytes((double)arena_bytes);
        printf(" of interned keys\n");
    }

    if (agent_stop_requested()) {
        printf("\n interrupted: results cover the lines read before the signal\n");
    }
    printf("\n");
}

/* -------------------------------------------------------------------------- */

int main(int argc, char **argv)
{
    agent_config config = {
        .threads       = 0,
        .ring_capacity = 4096,
        .top_n         = DEFAULT_TOP_N,
        .verbose       = false,
    };

    static const struct option long_options[] = {
        {"threads", required_argument, NULL, 't'},
        {"queue",   required_argument, NULL, 'q'},
        {"top",     required_argument, NULL, 'n'},
        {"verbose", no_argument,       NULL, 'v'},
        {"help",    no_argument,       NULL, 'h'},
        {NULL, 0, NULL, 0},
    };

    int option;
    while ((option = getopt_long(argc, argv, "t:q:n:vh", long_options, NULL)) != -1) {
        switch (option) {
        case 't': config.threads       = strtoul(optarg, NULL, 10); break;
        case 'q': config.ring_capacity = strtoul(optarg, NULL, 10); break;
        case 'n': config.top_n         = strtoul(optarg, NULL, 10); break;
        case 'v': config.verbose       = true; break;
        case 'h': usage(argv[0]); return 0;
        default:  usage(argv[0]); return 2;
        }
    }

    if (optind >= argc) {
        fprintf(stderr, "%s: no input files\n", argv[0]);
        usage(argv[0]);
        return 2;
    }
    if (config.top_n == 0) {
        config.top_n = DEFAULT_TOP_N;
    }

    install_signal_handlers();

    agent_result result;
    const int status = agent_run(&config, &argv[optind], (size_t)(argc - optind), &result);
    if (status != 0 && result.arena_count == 0) {
        return 1; /* failed before producing anything worth printing */
    }

    print_report(&result, &config);
    agent_result_destroy(&result);
    return status;
}
