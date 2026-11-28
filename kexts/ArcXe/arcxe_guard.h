/* SPDX-License-Identifier: MIT */
/*
 * The bring-up trace (/Library/ArcXe/trace.log) and the boot guard read from it. Plain C, no kernel headers, so
 * tests/host/test_core.c runs the same code.
 *
 * Every line the kext writes starts with a time stamp, "[  1234 ms] ". After it, a bring-up attempt writes
 * "== begin ..." before it touches the card, one indented line per step (each forced to disk before the step
 * runs), and "== end ..." when it returns. A boot on which the driver decided to stay off writes "== off ...".
 * After a freeze the file therefore ends inside an attempt, at the step that never came back.
 *
 * The guard: when the last attempt began and never ended, the driver stays off until the trace is removed (or
 * install.sh, which closes the open attempt, is run again). Boots on which it stayed off are not attempts.
 */
#ifndef ARCXE_GUARD_H
#define ARCXE_GUARD_H

#include <stddef.h>

#define ARCXE_STATE_DIR     "/Library/ArcXe"
#define ARCXE_TRACE_PATH    ARCXE_STATE_DIR "/trace.log"
#define ARCXE_CONFIG_PATH   ARCXE_STATE_DIR "/config"
#define ARCXE_TRACE_BEGIN   "== begin"
#define ARCXE_TRACE_END     "== end"
#define ARCXE_TRACE_OFF     "== off"
#define ARCXE_GUARD_LIMIT   1

/* Does the line, after an optional "[... ms] " time stamp, start with prefix? */
static inline int arcxe_line_starts(const char *line, size_t n, const char *prefix)
{
    size_t i, skip = 0;

    if (n && line[0] == '[') {
        while (skip < n && line[skip] != ']')
            skip++;
        skip = skip + 2 <= n ? skip + 2 : n;        /* past "] " */
    }
    for (i = 0; prefix[i]; i++)
        if (skip + i >= n || line[skip + i] != prefix[i])
            return 0;
    return 1;
}

/* How many attempts in a row, counting back from the end of the trace, began and never ended. */
static inline unsigned int arcxe_guard_unfinished(const char *text, size_t len)
{
    unsigned int unfinished = 0;
    int open = 0;
    size_t i = 0;

    while (i < len) {
        const size_t start = i;

        while (i < len && text[i] != '\n')
            i++;
        if (arcxe_line_starts(text + start, i - start, ARCXE_TRACE_BEGIN)) {
            if (open)
                unfinished++;           /* the attempt before this one never ended */
            open = 1;
        } else if (arcxe_line_starts(text + start, i - start, ARCXE_TRACE_END)) {
            open = 0;
            unfinished = 0;
        }
        if (i < len)
            i++;
    }
    return unfinished + (open ? 1 : 0);
}

/*
 * The config file is lines of "key=<decimal number>". Returns the value of the first line for key (which includes
 * the '=', as in "level="), or dflt when there is none or it is not a number. Values are capped at 1000000.
 */
static inline int arcxe_config_int(const char *text, size_t len, const char *key, int dflt)
{
    size_t i = 0, klen = 0;

    while (key[klen])
        klen++;
    while (i < len) {
        const size_t start = i;

        while (i < len && text[i] != '\n')
            i++;
        if (text[start] != '[' && arcxe_line_starts(text + start, i - start, key)) {
            size_t p = start + klen;
            int v = 0, digits = 0;

            while (p < i && text[p] >= '0' && text[p] <= '9') {
                if (v < 1000000)
                    v = v * 10 + (text[p] - '0');
                if (v > 1000000)
                    v = 1000000;
                digits++;
                p++;
            }
            if (digits && (p == i || text[p] == '\r' || text[p] == ' '))
                return v;
        }
        if (i < len)
            i++;
    }
    return dflt;
}

/* Remove every line whose name is key (which includes '='), in place. Returns the new length. */
static inline size_t arcxe_config_without(char *text, size_t len, const char *key)
{
    size_t read = 0, write = 0, klen = 0;

    if (!text || !key)
        return 0;
    while (key[klen])
        klen++;
    while (read < len) {
        const size_t start = read;
        size_t n;

        while (read < len && text[read] != '\n')
            read++;
        if (read < len)
            read++;
        n = read - start;
        if (arcxe_line_starts(text + start, n, key))
            continue;
        if (write != start)
            for (size_t i = 0; i < n; i++)
                text[write + i] = text[start + i];
        write += n;
    }
    return write;
}

/*
 * desktop=1 (0.16.0): the session for WindowServer (arcxe_boot.h) at every boot, where metal-at-boot=1 and its
 * two companions give it to one boot and are taken out of the config. A setting that stays needs a brake of its
 * own: a WindowServer that ends within ARCXE_DESKTOP_EARLY_MS of taking the device has ended on the driver
 * (CoreDisplay's and Core Animation's refusals are an abort at once), and although the WindowServer after it gets
 * nothing and composites in software, the same would happen at the next boot. The kext counts such ends in a file
 * of one line, "early-ends=<n>": an end that is early adds one, any other end puts it back to 0, and with
 * ARCXE_DESKTOP_GUARD_LIMIT in a row the session is not offered until the file is removed (install.sh does).
 */
#define ARCXE_DESKTOP_GUARD_PATH    ARCXE_STATE_DIR "/desktop-guard"
#define ARCXE_DESKTOP_EARLY_MS      20000u
#define ARCXE_DESKTOP_GUARD_LIMIT   2u

/* How many sessions in a row ended early, as the file says (nothing, or anything else than the line: 0). */
static inline unsigned int arcxe_desktop_early_ends(const char *text, size_t len)
{
    const int n = text ? arcxe_config_int(text, len, "early-ends=", 0) : 0;

    return n > 0 ? (unsigned int)n : 0;
}

/* The count after a session whose WindowServer left lived_ms after it had taken the device. */
static inline unsigned int arcxe_desktop_after_end(unsigned int early_ends, unsigned long long lived_ms)
{
    if (lived_ms >= ARCXE_DESKTOP_EARLY_MS)
        return 0;
    return early_ends < 1000000u ? early_ends + 1 : early_ends;
}

static inline int arcxe_desktop_guard_open(unsigned int early_ends)
{
    return early_ends < ARCXE_DESKTOP_GUARD_LIMIT;
}

/* The file's one line for a count, into buf (at least 32 bytes); returns its length. */
static inline size_t arcxe_desktop_guard_line(char *buf, unsigned int early_ends)
{
    static const char key[] = "early-ends=";
    char digits[12];
    size_t n = 0, d = 0, i;

    for (i = 0; key[i]; i++)
        buf[n++] = key[i];
    do {
        digits[d++] = (char)('0' + early_ends % 10);
        early_ends /= 10;
    } while (early_ends && d < sizeof(digits));
    while (d)
        buf[n++] = digits[--d];
    buf[n++] = '\n';
    buf[n] = 0;
    return n;
}

static inline int arcxe_config_level(const char *text, size_t len)
{
    return arcxe_config_int(text, len, "level=", -1);
}

#endif
