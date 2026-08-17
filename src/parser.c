#include "parser.h"

#include <ctype.h>
#include <string.h>

const char *const LOG_LEVEL_NAMES[LOG_LEVEL_COUNT] = {
    "TRACE", "DEBUG", "INFO", "WARN", "ERROR", "FATAL"
};

static bool slice_equals_ci(const char *slice, size_t len, const char *literal)
{
    const size_t literal_len = strlen(literal);
    if (len != literal_len) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        if (tolower((unsigned char)slice[i]) != tolower((unsigned char)literal[i])) {
            return false;
        }
    }
    return true;
}

log_level_t parser_level_from(const char *token, size_t len)
{
    if (slice_equals_ci(token, len, "trace") || slice_equals_ci(token, len, "finest")) {
        return LOG_TRACE;
    }
    if (slice_equals_ci(token, len, "debug") || slice_equals_ci(token, len, "fine")) {
        return LOG_DEBUG;
    }
    if (slice_equals_ci(token, len, "warn") || slice_equals_ci(token, len, "warning")) {
        return LOG_WARN;
    }
    if (slice_equals_ci(token, len, "error") || slice_equals_ci(token, len, "err")
        || slice_equals_ci(token, len, "severe")) {
        return LOG_ERROR;
    }
    if (slice_equals_ci(token, len, "fatal") || slice_equals_ci(token, len, "crit")
        || slice_equals_ci(token, len, "critical")) {
        return LOG_FATAL;
    }
    /* Unknown levels become INFO rather than dropping the line: the message
     * body is usually the part worth counting. */
    return LOG_INFO;
}

static int64_t parse_int(const char *text, size_t len)
{
    int64_t value = 0;
    size_t i = 0;
    bool negative = false;

    if (i < len && (text[i] == '-' || text[i] == '+')) {
        negative = text[i] == '-';
        i++;
    }
    if (i >= len) {
        return -1;
    }
    for (; i < len; i++) {
        if (!isdigit((unsigned char)text[i])) {
            break;
        }
        /* Saturate rather than overflow on a hostile field. */
        if (value > (INT64_MAX - 9) / 10) {
            return INT64_MAX;
        }
        value = value * 10 + (text[i] - '0');
    }
    return negative ? -value : value;
}

bool parser_parse_logfmt(const char *line, size_t len, log_record_t *out)
{
    memset(out, 0, sizeof(*out));
    out->level      = LOG_INFO;
    out->latency_ms = -1;

    size_t i = 0;
    while (i < len) {
        while (i < len && isspace((unsigned char)line[i])) {
            i++;
        }
        if (i >= len) {
            break;
        }

        const size_t key_start = i;
        while (i < len && line[i] != '=' && !isspace((unsigned char)line[i])) {
            i++;
        }
        const char  *key     = line + key_start;
        const size_t key_len = i - key_start;

        if (i >= len || line[i] != '=') {
            continue; /* bare token, no value */
        }
        i++; /* consume '=' */

        const char *value;
        size_t value_len;

        if (i < len && line[i] == '"') {
            i++;
            const size_t value_start = i;
            while (i < len && line[i] != '"') {
                /* Skip an escaped character so \" does not end the value. */
                if (line[i] == '\\' && i + 1 < len) {
                    i++;
                }
                i++;
            }
            value     = line + value_start;
            value_len = i - value_start;
            if (i < len) {
                i++; /* closing quote */
            }
        } else {
            const size_t value_start = i;
            while (i < len && !isspace((unsigned char)line[i])) {
                i++;
            }
            value     = line + value_start;
            value_len = i - value_start;
        }

        if (slice_equals_ci(key, key_len, "level") || slice_equals_ci(key, key_len, "lvl")
            || slice_equals_ci(key, key_len, "severity")) {
            out->level     = parser_level_from(value, value_len);
            out->has_level = true;
        } else if (slice_equals_ci(key, key_len, "service")
                   || slice_equals_ci(key, key_len, "svc")
                   || slice_equals_ci(key, key_len, "app")) {
            out->service     = value;
            out->service_len = (uint32_t)value_len;
        } else if (slice_equals_ci(key, key_len, "msg")
                   || slice_equals_ci(key, key_len, "message")) {
            out->message     = value;
            out->message_len = (uint32_t)value_len;
        } else if (slice_equals_ci(key, key_len, "latency_ms")
                   || slice_equals_ci(key, key_len, "duration_ms")
                   || slice_equals_ci(key, key_len, "elapsed_ms")) {
            out->latency_ms = parse_int(value, value_len);
        }
    }

    return out->has_level || out->message != NULL;
}

/* ------------------------------------------------------------------------- */

static bool is_hex_digit(char c)
{
    return isdigit((unsigned char)c)
        || (c >= 'a' && c <= 'f')
        || (c >= 'A' && c <= 'F');
}

/* Length of a UUID at `p`, or 0. Checked before the generic hex rule so a UUID
 * becomes one placeholder rather than five. */
static size_t uuid_length(const char *p, size_t remaining)
{
    static const size_t GROUPS[] = {8, 4, 4, 4, 12};
    size_t offset = 0;

    for (size_t g = 0; g < 5; g++) {
        if (g > 0) {
            if (offset >= remaining || p[offset] != '-') {
                return 0;
            }
            offset++;
        }
        for (size_t k = 0; k < GROUPS[g]; k++) {
            if (offset >= remaining || !is_hex_digit(p[offset])) {
                return 0;
            }
            offset++;
        }
    }
    return offset;
}

/* Length of an IPv4 dotted quad at `p`, or 0. */
static size_t ipv4_length(const char *p, size_t remaining)
{
    size_t offset = 0;
    for (size_t octet = 0; octet < 4; octet++) {
        if (octet > 0) {
            if (offset >= remaining || p[offset] != '.') {
                return 0;
            }
            offset++;
        }
        size_t digits = 0;
        while (offset < remaining && isdigit((unsigned char)p[offset]) && digits < 3) {
            offset++;
            digits++;
        }
        if (digits == 0) {
            return 0;
        }
    }
    return offset;
}

size_t parser_normalise(const char *message, size_t len, char *out, size_t out_cap)
{
    if (out_cap == 0) {
        return 0;
    }

    size_t written = 0;
    size_t i = 0;
    bool last_was_placeholder = false;
    /* Whitespace is buffered rather than emitted immediately. That is what lets
     * a run of placeholders separated only by spaces collapse into one: the
     * separator is only committed once a real character follows it. */
    bool pending_space = false;

    /* Reserve one byte for the terminator throughout. */
    const size_t limit = out_cap - 1;

    while (i < len && written < limit) {
        const char c = message[i];

        if (isspace((unsigned char)c)) {
            /* Collapse whitespace runs; a wrapped log line must not produce a
             * different shape from an unwrapped one. */
            if (written > 0) {
                pending_space = true;
            }
            i++;
            continue;
        }

        size_t token_len = 0;

        /* Order matters: the most specific pattern first. Running the generic
         * number rule first would chew a UUID into six separate placeholders. */
        if ((token_len = uuid_length(message + i, len - i)) > 0) {
            /* matched */
        } else if ((token_len = ipv4_length(message + i, len - i)) > 0) {
            /* matched */
        } else if (isdigit((unsigned char)c)
                   || (c == '-' && i + 1 < len && isdigit((unsigned char)message[i + 1]))) {
            token_len = (c == '-') ? 1 : 0;
            while (i + token_len < len
                   && (isdigit((unsigned char)message[i + token_len])
                       || message[i + token_len] == '.')) {
                token_len++;
            }
            /* A trailing dot belongs to the sentence, not the number. */
            while (token_len > 1 && message[i + token_len - 1] == '.') {
                token_len--;
            }
        } else if (is_hex_digit(c)) {
            size_t hex_len = 0;
            while (i + hex_len < len && is_hex_digit(message[i + hex_len])) {
                hex_len++;
            }
            /* Only long runs: 8+ hex digits is an id, "cafe" is a word. */
            if (hex_len >= 8) {
                token_len = hex_len;
            }
        }

        if (token_len > 0) {
            if (last_was_placeholder) {
                /* "1 2 3" and "9 8" are both just "a list of numbers"; keeping
                 * the count would split one shape into as many shapes as the
                 * list has lengths. Drop the buffered separator too. */
                pending_space = false;
            } else {
                if (pending_space && written + 1 < limit) {
                    out[written++] = ' ';
                }
                pending_space = false;
                out[written++] = '#';
                last_was_placeholder = true;
            }
            i += token_len;
            continue;
        }

        if (pending_space && written + 1 < limit) {
            out[written++] = ' ';
        }
        pending_space = false;
        if (written >= limit) {
            break;
        }
        out[written++] = c;
        last_was_placeholder = false;
        i++;
    }

    /* Trim a trailing space so " foo " and "foo" share a shape. */
    while (written > 0 && out[written - 1] == ' ') {
        written--;
    }

    out[written] = '\0';
    return written;
}
