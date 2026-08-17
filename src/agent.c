#include "agent.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "parser.h"
#include "spsc_ring.h"

#define MAX_SHAPE_LEN 512
#define MAX_THREADS   64

static volatile sig_atomic_t g_stop = 0;

void agent_request_stop(void)
{
    g_stop = 1;
}

bool agent_stop_requested(void)
{
    return g_stop != 0;
}

size_t agent_default_threads(void)
{
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online < 1) {
        return 2;
    }
    /* Leave a core for the reader, which is the thread that can actually
     * saturate: workers are cheap, page-faulting through a large mapping is not. */
    size_t threads = (size_t)online - 1;
    if (threads < 1) {
        threads = 1;
    }
    return threads > MAX_THREADS ? MAX_THREADS : threads;
}

/* --------------------------------------------------------------------------
 * Worker
 * -------------------------------------------------------------------------- */

typedef struct {
    pthread_t  thread;
    spsc_ring  ring;
    arena      keys;
    hashmap    shapes;
    hashmap    services;
    histogram  latency;

    uint64_t   parsed;
    uint64_t   skipped;
    uint64_t   spins;      /* times the ring was empty */
    bool       failed;     /* set on allocation failure; reported, not ignored */

    uint64_t   start_ns;
} worker_t;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void record_line(worker_t *worker, line_t line)
{
    log_record_t record;
    if (!parser_parse_logfmt(line.data, line.len, &record)) {
        worker->skipped++;
        return;
    }

    char shape[MAX_SHAPE_LEN];
    size_t shape_len;
    if (record.message != NULL) {
        shape_len = parser_normalise(record.message, record.message_len,
                                     shape, sizeof(shape));
    } else {
        /* No msg field: fall back to the whole line so the record is still
         * counted rather than silently vanishing. */
        shape_len = parser_normalise(line.data, line.len, shape, sizeof(shape));
    }
    if (shape_len == 0) {
        worker->skipped++;
        return;
    }

    /* Interning is the one allocation on this path, and only for a shape this
     * worker has not seen before. */
    shape_stats *stats = hashmap_get(&worker->shapes, shape, shape_len);
    if (stats == NULL) {
        const char *interned = arena_strndup(&worker->keys, shape, shape_len);
        if (interned == NULL) {
            worker->failed = true;
            return;
        }
        stats = hashmap_upsert(&worker->shapes, interned, shape_len);
        if (stats == NULL) {
            worker->failed = true;
            return;
        }
    }

    const uint64_t elapsed_ms = (now_ns() - worker->start_ns) / 1000000ULL;
    stats->count++;
    stats->by_level[record.level]++;
    if (stats->first_seen_ms == 0) {
        stats->first_seen_ms = elapsed_ms;
    }
    stats->last_seen_ms = elapsed_ms;

    if (record.latency_ms >= 0) {
        stats->latency_sum += (uint64_t)record.latency_ms;
        stats->latency_count++;
        histogram_record(&worker->latency, (uint64_t)record.latency_ms);
    }

    if (record.service != NULL && record.service_len > 0) {
        shape_stats *svc = hashmap_get(&worker->services, record.service,
                                       record.service_len);
        if (svc == NULL) {
            const char *interned = arena_strndup(&worker->keys, record.service,
                                                 record.service_len);
            if (interned == NULL) {
                worker->failed = true;
                return;
            }
            svc = hashmap_upsert(&worker->services, interned, record.service_len);
            if (svc == NULL) {
                worker->failed = true;
                return;
            }
        }
        svc->count++;
        svc->by_level[record.level]++;
    }

    worker->parsed++;
}

static void *worker_main(void *argument)
{
    worker_t *worker = argument;
    line_t line;

    for (;;) {
        if (spsc_ring_pop(&worker->ring, &line)) {
            record_line(worker, line);
            continue;
        }

        /* Empty. If the producer is done and stayed done, we are finished.
         * The re-check after observing `closed` matters: the producer may have
         * pushed the last item between our pop and our read of the flag. */
        if (spsc_ring_is_closed(&worker->ring)) {
            if (!spsc_ring_pop(&worker->ring, &line)) {
                break;
            }
            record_line(worker, line);
            continue;
        }

        /* Yield rather than spin hot. The reader is I/O bound on page faults,
         * so a busy-wait here burns a core to save nothing. */
        worker->spins++;
        sched_yield();
    }
    return NULL;
}

/* --------------------------------------------------------------------------
 * Reader
 * -------------------------------------------------------------------------- */

typedef struct {
    const char *data;
    size_t      size;
    int         fd;
} mapped_file;

static bool map_file(const char *path, mapped_file *out)
{
    out->data = NULL;
    out->size = 0;
    out->fd   = open(path, O_RDONLY);
    if (out->fd < 0) {
        out->fd = -1;
        fprintf(stderr, "logagent: %s: %s\n", path, strerror(errno));
        return false;
    }

    struct stat info;
    if (fstat(out->fd, &info) != 0) {
        fprintf(stderr, "logagent: %s: %s\n", path, strerror(errno));
        close(out->fd);
        out->fd = -1;
        return false;
    }
    if (!S_ISREG(info.st_mode)) {
        fprintf(stderr, "logagent: %s: not a regular file\n", path);
        close(out->fd);
        out->fd = -1;
        return false;
    }
    if (info.st_size == 0) {
        out->data = NULL;
        out->size = 0;
        return true; /* empty file is not an error */
    }

    void *mapping = mmap(NULL, (size_t)info.st_size, PROT_READ, MAP_PRIVATE, out->fd, 0);
    if (mapping == MAP_FAILED) {
        fprintf(stderr, "logagent: %s: mmap: %s\n", path, strerror(errno));
        close(out->fd);
        out->fd = -1;
        return false;
    }

    /* We read start to end exactly once. Telling the kernel lets it read ahead
     * aggressively and drop pages behind us instead of growing the page cache
     * with data we will never touch again. Advisory only — guarded because it
     * is not in POSIX and a platform without it should still build. */
#ifdef MADV_SEQUENTIAL
    (void)madvise(mapping, (size_t)info.st_size, MADV_SEQUENTIAL);
#endif

    out->data = mapping;
    out->size = (size_t)info.st_size;
    return true;
}

static void unmap_file(mapped_file *file)
{
    if (file->data != NULL && file->size > 0) {
        munmap((void *)file->data, file->size);
    }
    if (file->fd >= 0) {
        close(file->fd);
    }
    file->data = NULL;
    file->size = 0;
    file->fd   = -1;
}

/*
 * Hands `line` to a worker, round-robin, retrying on backpressure.
 * Round-robin rather than hashing by content: shapes are wildly unevenly
 * distributed (one message can be 40% of the volume), and hash-sharding would
 * hand one worker almost all the traffic.
 */
static void dispatch(worker_t *workers, size_t worker_count, size_t *cursor,
                     line_t line, uint64_t *stalls)
{
    for (unsigned attempt = 0; ; attempt++) {
        for (size_t i = 0; i < worker_count; i++) {
            worker_t *worker = &workers[(*cursor + i) % worker_count];
            if (spsc_ring_push(&worker->ring, line)) {
                *cursor = (*cursor + i + 1) % worker_count;
                return;
            }
        }
        /* Every ring full: the workers are the bottleneck. Back off rather than
         * drop — losing lines silently is the worst possible failure mode for a
         * tool people use to explain outages. */
        (*stalls)++;
        if (attempt > 64) {
            struct timespec pause = {0, 200000}; /* 200 µs */
            nanosleep(&pause, NULL);
        } else {
            sched_yield();
        }
    }
}

static uint64_t read_file_into_workers(const mapped_file *file, worker_t *workers,
                                       size_t worker_count, size_t *cursor,
                                       uint64_t *stalls)
{
    uint64_t lines = 0;
    size_t start = 0;

    for (size_t i = 0; i < file->size; i++) {
        if (file->data[i] != '\n') {
            continue;
        }

        size_t end = i;
        /* Tolerate CRLF without copying the line to strip it. */
        if (end > start && file->data[end - 1] == '\r') {
            end--;
        }
        if (end > start) {
            dispatch(workers, worker_count, cursor,
                     (line_t){file->data + start, (uint32_t)(end - start)}, stalls);
            lines++;
        }
        start = i + 1;

        /* Check the stop flag per line rather than per byte. */
        if (g_stop) {
            return lines;
        }
    }

    /* A final line with no trailing newline is still a line. Dropping it is a
     * classic off-by-one that only shows up on truncated logs — which is
     * exactly when the last line matters most. */
    if (start < file->size) {
        size_t end = file->size;
        if (end > start && file->data[end - 1] == '\r') {
            end--;
        }
        if (end > start) {
            dispatch(workers, worker_count, cursor,
                     (line_t){file->data + start, (uint32_t)(end - start)}, stalls);
            lines++;
        }
    }
    return lines;
}

/* --------------------------------------------------------------------------
 * Orchestration
 * -------------------------------------------------------------------------- */

static void workers_destroy(worker_t *workers, size_t count, bool destroy_arenas)
{
    for (size_t i = 0; i < count; i++) {
        spsc_ring_destroy(&workers[i].ring);
        hashmap_destroy(&workers[i].shapes);
        hashmap_destroy(&workers[i].services);
        if (destroy_arenas) {
            arena_destroy(&workers[i].keys);
        }
    }
    free(workers);
}

int agent_run(const agent_config *config, char *const *files, size_t file_count,
              agent_result *out)
{
    const size_t worker_count = config->threads ? config->threads : agent_default_threads();
    const size_t ring_capacity = config->ring_capacity ? config->ring_capacity : 4096;

    memset(out, 0, sizeof(*out));

    worker_t *workers = calloc(worker_count, sizeof(worker_t));
    if (workers == NULL) {
        fprintf(stderr, "logagent: out of memory allocating workers\n");
        return 1;
    }

    const uint64_t start_ns = now_ns();
    size_t initialised = 0;
    for (; initialised < worker_count; initialised++) {
        worker_t *worker = &workers[initialised];
        worker->start_ns = start_ns;
        histogram_init(&worker->latency);
        if (!spsc_ring_init(&worker->ring, ring_capacity)
            || !arena_init(&worker->keys, 0)
            || !hashmap_init(&worker->shapes, 1024)
            || !hashmap_init(&worker->services, 64)) {
            fprintf(stderr, "logagent: out of memory initialising worker %zu\n",
                    initialised);
            workers_destroy(workers, initialised + 1, true);
            return 1;
        }
    }

    for (size_t i = 0; i < worker_count; i++) {
        if (pthread_create(&workers[i].thread, NULL, worker_main, &workers[i]) != 0) {
            fprintf(stderr, "logagent: failed to create worker %zu: %s\n",
                    i, strerror(errno));
            /* Close the rings already started so their workers exit, then join
             * them — leaving threads running over freed memory is far worse
             * than a slow failure path. */
            for (size_t j = 0; j < i; j++) {
                spsc_ring_close(&workers[j].ring);
            }
            for (size_t j = 0; j < i; j++) {
                pthread_join(workers[j].thread, NULL);
            }
            workers_destroy(workers, worker_count, true);
            return 1;
        }
    }

    /*
     * Mappings must outlive the workers.
     *
     * line_t holds borrowed pointers into the mapping — that is the whole point
     * of the zero-copy design — so unmapping a file as soon as the reader
     * finishes it tears the memory out from under workers that are still
     * draining their rings. It is a use-after-unmap that hides beautifully:
     * with one small file the reader usually finishes last and nothing appears
     * wrong, and it only turns into a SEGV under load or a different optimiser.
     * ASan found it immediately; a normal test run did not.
     *
     * Every file therefore stays mapped until after the joins. mmap costs
     * address space, not resident memory, so holding all of them is cheap.
     */
    mapped_file *maps = calloc(file_count, sizeof(mapped_file));
    if (maps == NULL) {
        fprintf(stderr, "logagent: out of memory tracking input files\n");
        for (size_t i = 0; i < worker_count; i++) {
            spsc_ring_close(&workers[i].ring);
        }
        for (size_t i = 0; i < worker_count; i++) {
            pthread_join(workers[i].thread, NULL);
        }
        workers_destroy(workers, worker_count, true);
        return 1;
    }

    for (size_t f = 0; f < file_count; f++) {
        maps[f].fd = -1;   /* calloc would leave 0, which is stdin */
    }

    size_t cursor = 0;
    for (size_t f = 0; f < file_count && !g_stop; f++) {
        if (!map_file(files[f], &maps[f])) {
            continue; /* reported; carry on with the remaining files */
        }
        out->lines_read += read_file_into_workers(&maps[f], workers, worker_count,
                                                  &cursor, &out->producer_stalls);
        out->bytes_read += maps[f].size;
    }

    for (size_t i = 0; i < worker_count; i++) {
        spsc_ring_close(&workers[i].ring);
    }
    for (size_t i = 0; i < worker_count; i++) {
        pthread_join(workers[i].thread, NULL);
    }

    /* Safe now: no worker holds a pointer into any mapping. */
    for (size_t f = 0; f < file_count; f++) {
        unmap_file(&maps[f]);
    }
    free(maps);

    out->elapsed_sec = (double)(now_ns() - start_ns) / 1e9;

    /* Reduce. Single-threaded and lock-free by construction: every worker has
     * finished before this line runs. */
    if (!hashmap_init(&out->shapes, 4096) || !hashmap_init(&out->services, 128)) {
        fprintf(stderr, "logagent: out of memory building the result\n");
        workers_destroy(workers, worker_count, true);
        return 1;
    }
    histogram_init(&out->latency);

    int status = 0;
    for (size_t i = 0; i < worker_count; i++) {
        if (workers[i].failed) {
            fprintf(stderr, "logagent: worker %zu ran out of memory; "
                            "counts below are incomplete\n", i);
            status = 1;
        }
        if (!hashmap_merge(&out->shapes, &workers[i].shapes)
            || !hashmap_merge(&out->services, &workers[i].services)) {
            fprintf(stderr, "logagent: out of memory merging worker %zu\n", i);
            status = 1;
            break;
        }
        histogram_merge(&out->latency, &workers[i].latency);
        out->lines_parsed  += workers[i].parsed;
        out->lines_skipped += workers[i].skipped;
    }

    /* Hand the arenas to the caller: the merged map's keys point into them. */
    out->arenas = malloc(worker_count * sizeof(arena));
    if (out->arenas == NULL) {
        fprintf(stderr, "logagent: out of memory retaining key arenas\n");
        workers_destroy(workers, worker_count, true);
        return 1;
    }
    for (size_t i = 0; i < worker_count; i++) {
        out->arenas[i] = workers[i].keys;
    }
    out->arena_count = worker_count;

    workers_destroy(workers, worker_count, false); /* arenas now owned by `out` */
    return status;
}

void agent_result_destroy(agent_result *result)
{
    hashmap_destroy(&result->shapes);
    hashmap_destroy(&result->services);
    for (size_t i = 0; i < result->arena_count; i++) {
        arena_destroy(&result->arenas[i]);
    }
    free(result->arenas);
    result->arenas = NULL;
    result->arena_count = 0;
}
