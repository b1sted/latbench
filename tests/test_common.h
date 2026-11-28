/* SPDX-License-Identifier: GPL-3.0 */
#ifndef TESTS_TEST_COMMON_H
#define TESTS_TEST_COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

/* Record one assertion result and emit a failure line when condition is false. */
static inline void test_check_to(FILE *err_stream, int *checks, int *failures, bool condition,
                                 const char *name)
{
    (*checks)++;
    if (!condition) {
        (void)fprintf(err_stream, "FAIL: %s\n", name);
        (*failures)++;
    }
}

/* Redirect stdout into path so tests can inspect rendered CLI output. */
static inline bool test_capture_start(const char *path)
{
    return freopen(path, "w", stdout) != NULL;
}

/* Read captured stdout contents back into out[0 .. capacity - 1]. */
static inline size_t test_capture_read(const char *path, char *out, size_t capacity,
                                       bool flush_stdout)
{
    FILE *stream = NULL;
    size_t bytes = 0u;

    if (out == NULL || capacity == 0u) {
        return 0u;
    }
    out[0] = '\0';
    if (flush_stdout) {
        (void)fflush(stdout);
    }

    stream = fopen(path, "r");
    if (stream == NULL) {
        return 0u;
    }
    bytes = fread(out, 1u, capacity - 1u, stream);
    out[bytes] = '\0';
    (void)fclose(stream);
    return bytes;
}

/* Verify that every non-empty CSV line in text has exactly columns fields. */
static inline bool test_csv_has_columns(const char *text, size_t columns)
{
    const char *line = text;

    if (text == NULL || columns == 0u) {
        return false;
    }

    while (*line != '\0') {
        const char *end = strchr(line, '\n');
        const size_t length = (end != NULL) ? (size_t)(end - line) : strlen(line);
        size_t commas = 0u;
        size_t i = 0u;

        for (i = 0u; i < length; i++) {
            if (line[i] == ',') {
                commas++;
            }
        }
        if (length > 0u && commas != (columns - 1u)) {
            return false;
        }
        if (end == NULL) {
            break;
        }
        line = end + 1;
    }
    return true;
}

#endif /* TESTS_TEST_COMMON_H */
