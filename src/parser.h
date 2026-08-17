/*
 * Line parsing and message-shape normalisation.
 *
 * The agent's real job is cardinality reduction. A production fleet emits
 * millions of lines an hour and perhaps two thousand distinct *shapes*; shipping
 * the lines costs bandwidth and storage, shipping the shapes costs neither and
 * answers the same questions. Everything here exists to turn
 *
 *     "timeout calling user 8842 from 10.0.3.14 after 1500ms"
 *
 * into the stable key
 *
 *     "timeout calling user # from # after #ms"
 *
 * so the two million variants of that message collapse to one counter.
 *
 * All parsing is done in place over the mmap'd buffer with no allocation and no
 * strtok/sscanf. Only the normalised shape is ever copied.
 */

#ifndef PARSER_H
#define PARSER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    LOG_TRACE = 0,
    LOG_DEBUG = 1,
    LOG_INFO  = 2,
    LOG_WARN  = 3,
    LOG_ERROR = 4,
    LOG_FATAL = 5
} log_level_t;

#define LOG_LEVEL_COUNT 6

extern const char *const LOG_LEVEL_NAMES[LOG_LEVEL_COUNT];

typedef struct {
    log_level_t level;

    /* Borrowed slices into the input buffer. Not NUL-terminated. */
    const char *service;
    uint32_t    service_len;
    const char *message;
    uint32_t    message_len;

    /* Parsed from a `latency_ms=` / `duration_ms=` field; -1 when absent. */
    int64_t     latency_ms;

    bool        has_level;
} log_record_t;

/*
 * Parses one logfmt line: `ts=... level=warn service=api msg="..." k=v`.
 * Returns false when the line carries neither a level nor a message, which is
 * the agent's definition of "not a log line".
 */
bool parser_parse_logfmt(const char *line, size_t len, log_record_t *out);

/*
 * Writes the normalised shape of `message` into `out`.
 *
 * Replaces: decimal and hex numbers, IPv4 addresses, UUIDs, quoted strings, and
 * long hex blobs with '#'. Collapses runs of whitespace. Consecutive
 * placeholders collapse into one, so "user 10 of 20" and "user 5 of 7" produce
 * the same shape as "user # of #" rather than differing by placeholder count.
 *
 * Returns the number of bytes written (always < out_cap; the result is
 * NUL-terminated). Truncates rather than overflowing.
 */
size_t parser_normalise(const char *message, size_t len, char *out, size_t out_cap);

/* Case-insensitive level lookup; defaults to LOG_INFO on an unknown token. */
log_level_t parser_level_from(const char *token, size_t len);

#endif /* PARSER_H */
