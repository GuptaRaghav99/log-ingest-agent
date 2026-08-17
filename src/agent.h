/*
 * The ingest pipeline.
 *
 *      ┌────────────┐   line_t slices (zero copy, into the mmap)
 *      │   reader   │──┬──► ring[0] ──► worker 0 ──► arena / hashmap / histogram
 *      │ (mmap +    │  ├──► ring[1] ──► worker 1 ──► arena / hashmap / histogram
 *      │  split)    │  └──► ring[N] ──► worker N ──► arena / hashmap / histogram
 *      └────────────┘                                        │
 *                                                            ▼
 *                                                    merge (once, at the end)
 *
 * Three decisions shape this:
 *
 * 1. **One ring per worker.** Every queue then has exactly one producer and one
 *    consumer, which is what makes the lock-free ring possible at all.
 *
 * 2. **Thread-local aggregation, merged once.** Workers share nothing on the
 *    hot path — no atomics, no false sharing, no lock. The merge is O(distinct
 *    shapes), which is thousands, not millions.
 *
 * 3. **Zero copy until normalisation.** The reader hands out pointers into the
 *    mapping; the only bytes ever copied are the normalised shape keys, and
 *    those are new bytes that have to be materialised anyway.
 */

#ifndef AGENT_H
#define AGENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"
#include "hashmap.h"
#include "histogram.h"

typedef struct {
    size_t threads;        /* worker count; 0 selects the online CPU count */
    size_t ring_capacity;  /* per-worker queue depth, rounded to a power of two */
    size_t top_n;          /* rows in the report */
    bool   verbose;
} agent_config;

typedef struct {
    uint64_t lines_read;
    uint64_t lines_parsed;
    uint64_t lines_skipped;
    uint64_t bytes_read;
    uint64_t producer_stalls;  /* times the reader found every ring full */
    double   elapsed_sec;

    hashmap  shapes;    /* normalised message shape -> counters */
    hashmap  services;  /* service name -> counters */
    histogram latency;

    /* Worker arenas, kept alive because the merged map's keys point into them.
     * Freed by agent_result_destroy. */
    arena   *arenas;
    size_t   arena_count;
} agent_result;

/*
 * Runs the pipeline over `files`. Returns 0 on success, non-zero on a fatal
 * error (unreadable file, allocation failure, thread creation failure).
 * On success the caller owns `out` and must call agent_result_destroy.
 */
int agent_run(const agent_config *config, char *const *files, size_t file_count,
              agent_result *out);

void agent_result_destroy(agent_result *result);

/* Set from the SIGINT/SIGTERM handler; the reader stops at the next line. */
void agent_request_stop(void);
bool agent_stop_requested(void);

/* Default worker count: online CPUs, clamped to something sane. */
size_t agent_default_threads(void);

#endif /* AGENT_H */
