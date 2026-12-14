/* SPDX-License-Identifier: GPL-3.0 */

#include "tty.h"

#include <float.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pal/pal.h"
#include "types.h"

#define TTY_KEY_WIDTH 20
#define TTY_ANSI_RESET "\x1b[0m"
#define TTY_ANSI_BOLD "\x1b[1m"
#define TTY_ANSI_WARN "\x1b[1;33m"
#define TTY_ANSI_ERROR "\x1b[1;31m"

#define TTY_KIB UINT64_C(1024)
#define TTY_MIB (TTY_KIB * UINT64_C(1024))
#define TTY_GIB (TTY_MIB * UINT64_C(1024))
#define TTY_NS_PER_US UINT64_C(1000)
#define TTY_NS_PER_MS (TTY_NS_PER_US * UINT64_C(1000))
#define TTY_NS_PER_S (TTY_NS_PER_MS * UINT64_C(1000))

/* Keep plots inside the width of a classic 80-column terminal. */
#define TTY_PLOT_WIDTH 76u
#define TTY_PLOT_BAR_WIDTH 20u
#define TTY_PLOT_FIELD_WIDTH 9
#define TTY_PLOT_FLAT_RATIO 1.5
#define TTY_DRIFT_WARN_DROP_PCT 10.0

/* Latency heatmap: seven-character cells keep common topologies readable. */
#define TTY_MATRIX_MAX_SIZE 256u
#define TTY_MATRIX_CELL_WIDTH 7
#define TTY_MATRIX_ROW_WIDTH 3
#define TTY_MATRIX_SEPARATOR "-------"
#define TTY_MATRIX_FAST_NS UINT64_C(30)
#define TTY_MATRIX_SLOW_NS UINT64_C(80)
#define TTY_ANSI_MATRIX_FAST "\x1b[32m"
#define TTY_ANSI_MATRIX_MID "\x1b[33m"
#define TTY_ANSI_MATRIX_SLOW "\x1b[31m"

static bool g_tty_section_started = false;
static bool g_tty_no_color = false;
static bool g_tty_csv_series_header = false;
static bool g_tty_csv_matrix_header = false;
static FILE *g_tty_err_stream = NULL;
static FILE *g_tty_out_stream = NULL;

static FILE *tty_err_stream(void)
{
    return (g_tty_err_stream != NULL) ? g_tty_err_stream : stderr;
}

static FILE *tty_out_stream(void)
{
    return (g_tty_out_stream != NULL) ? g_tty_out_stream : stdout;
}

static FILE *tty_info_stream(const lb_cfg_t *cfg)
{
    if (cfg != NULL && (cfg->csv || cfg->json || cfg->auto_mode || cfg->quiet)) {
        return stderr;
    }
    return tty_out_stream();
}

/*
 * Auto mode hides the per-probe detail so the final Passport card stays the
 * only thing on stdout. In CSV mode the passport records are written through
 * tty_csv_row(), so suppressing the human-readable tables here keeps stderr
 * limited to progress and diagnostics. Quiet mode suppresses informational
 * output entirely.
 */
static bool tty_info_suppressed(const lb_cfg_t *cfg)
{
    if (cfg == NULL) {
        return false;
    }
    if (cfg->quiet) {
        return true;
    }
    return cfg->auto_mode;
}

/*
 * Auto mode owns the final machine-readable result, so probe plots and matrices
 * are always suppressed there, including in CSV mode. Otherwise an auto --csv
 * run would mix the per-probe CSV schemas with the passport records.
 */
static bool tty_plot_suppressed(const lb_cfg_t *cfg)
{
    if (cfg == NULL) {
        return false;
    }
    if (cfg->quiet) {
        return true;
    }
    return cfg->auto_mode;
}

static bool tty_color_enabled(const lb_cfg_t *cfg, const FILE *stream)
{
    if (stream == NULL) {
        return false;
    }
    if (g_tty_out_stream != NULL && stream == g_tty_out_stream) {
        return false;
    }
    if (cfg != NULL && (cfg->csv || cfg->json || cfg->no_color)) {
        return false;
    }
    if (g_tty_no_color) {
        return false;
    }
    if (getenv("NO_COLOR") != NULL) {
        return false;
    }
    return pal_is_tty(stream == stderr);
}

void tty_set_out_stream(FILE *stream)
{
    g_tty_out_stream = stream;
    g_tty_section_started = false;
}

void tty_set_err_stream(FILE *stream)
{
    g_tty_err_stream = stream;
}

void tty_set_no_color(bool no_color)
{
    g_tty_no_color = no_color;
}

void tty_reset_csv_headers(void)
{
    g_tty_csv_series_header = false;
    g_tty_csv_matrix_header = false;
}

void tty_header(const lb_cfg_t *cfg, const char *fmt, ...)
{
    va_list args;
    FILE *stream = NULL;

    if (fmt == NULL || tty_info_suppressed(cfg)) {
        return;
    }

    stream = tty_info_stream(cfg);
    va_start(args, fmt);
    (void)vfprintf(stream, fmt, args);
    (void)fputc('\n', stream);
    va_end(args);
}

void tty_blank(const lb_cfg_t *cfg)
{
    FILE *stream = NULL;

    if (cfg == NULL || cfg->auto_mode || cfg->csv || cfg->json || cfg->quiet) {
        return;
    }

    stream = tty_info_stream(cfg);
    (void)fputc('\n', stream);
}

void tty_section(const lb_cfg_t *cfg, const char *title)
{
    FILE *stream = NULL;
    bool color = false;

    if (title == NULL || tty_info_suppressed(cfg)) {
        return;
    }

    stream = tty_info_stream(cfg);
    color = tty_color_enabled(cfg, stream);

    if (g_tty_section_started) {
        (void)fputc('\n', stream);
    }
    g_tty_section_started = true;

    if (color) {
        (void)fprintf(stream, "%s%s:%s\n", TTY_ANSI_BOLD, title, TTY_ANSI_RESET);
    } else {
        (void)fprintf(stream, "%s:\n", title);
    }
}

void tty_kv(const lb_cfg_t *cfg, const char *key, const char *fmt, ...)
{
    va_list args;
    FILE *stream = NULL;

    if (key == NULL || fmt == NULL || tty_info_suppressed(cfg)) {
        return;
    }

    stream = tty_info_stream(cfg);
    (void)fprintf(stream, "  %-*s ", TTY_KEY_WIDTH, key);

    va_start(args, fmt);
    (void)vfprintf(stream, fmt, args);
    (void)fputc('\n', stream);
    va_end(args);
}

void tty_csv_row(const lb_cfg_t *cfg, const char *fmt, ...)
{
    va_list args;
    FILE *stream = NULL;

    /*
     * Auto mode publishes its own single-schema passport table through a render
     * copy with auto_mode cleared. Suppressing every probe row here keeps the
     * auto --csv stream free of the per-probe headers and column layouts.
     */
    if (cfg == NULL || !cfg->csv || cfg->auto_mode || fmt == NULL) {
        return;
    }

    stream = tty_out_stream();
    va_start(args, fmt);
    (void)vfprintf(stream, fmt, args);
    (void)fputc('\n', stream);
    va_end(args);
}

void tty_json_printf(const lb_cfg_t *cfg, const char *fmt, ...)
{
    va_list args;
    FILE *stream = NULL;

    if (cfg == NULL || !cfg->json || cfg->auto_mode || fmt == NULL) {
        return;
    }

    stream = tty_out_stream();
    va_start(args, fmt);
    (void)vfprintf(stream, fmt, args);
    va_end(args);
}

static void tty_json_print_str(FILE *stream, const char *text)
{
    const unsigned char *cursor = (const unsigned char *)text;

    (void)fputc('"', stream);
    if (cursor != NULL) {
        while (*cursor != '\0') {
            const unsigned char ch = *cursor;

            if (ch == '"' || ch == '\\') {
                (void)fputc('\\', stream);
                (void)fputc((int)ch, stream);
            } else if (ch == '\b') {
                (void)fputs("\\b", stream);
            } else if (ch == '\f') {
                (void)fputs("\\f", stream);
            } else if (ch == '\n') {
                (void)fputs("\\n", stream);
            } else if (ch == '\r') {
                (void)fputs("\\r", stream);
            } else if (ch == '\t') {
                (void)fputs("\\t", stream);
            } else if (ch < 0x20u) {
                (void)fprintf(stream, "\\u%04x", (unsigned int)ch);
            } else {
                (void)fputc((int)ch, stream);
            }
            cursor++;
        }
    }
    (void)fputc('"', stream);
}

void tty_json_string(const lb_cfg_t *cfg, const char *text)
{
    if (cfg == NULL || !cfg->json || cfg->auto_mode) {
        return;
    }
    tty_json_print_str(tty_out_stream(), text);
}

double tty_json_finite(double value)
{
    if (value >= -DBL_MAX && value <= DBL_MAX) {
        return value;
    }
    return 0.0;
}

void tty_progress(const lb_cfg_t *cfg, const char *fmt, ...)
{
    va_list args;
    FILE *stream = NULL;

    if (fmt == NULL || (cfg != NULL && cfg->quiet)) {
        return;
    }

    stream = tty_info_stream(cfg);
    va_start(args, fmt);
    (void)vfprintf(stream, fmt, args);
    (void)fputc('\n', stream);
    va_end(args);
}

static void tty_status_prefix(const char *color, const char *prefix)
{
    FILE *stream = tty_err_stream();
    bool use_color = false;

    if (prefix == NULL) {
        return;
    }

    use_color =
        (stream == stderr) && !g_tty_no_color && getenv("NO_COLOR") == NULL && pal_is_tty(true);
    if (use_color) {
        (void)fputs(color, stream);
    }
    (void)fputs(prefix, stream);
    if (use_color) {
        (void)fputs(TTY_ANSI_RESET, stream);
    }
}

void tty_warn(const char *fmt, ...)
{
    va_list args;
    FILE *stream = tty_err_stream();

    if (fmt == NULL) {
        return;
    }

    tty_status_prefix(TTY_ANSI_WARN, "[WARN] ");
    va_start(args, fmt);
    (void)vfprintf(stream, fmt, args);
    (void)fputc('\n', stream);
    va_end(args);
}

void tty_err(const char *fmt, ...)
{
    va_list args;
    FILE *stream = tty_err_stream();

    if (fmt == NULL) {
        return;
    }

    tty_status_prefix(TTY_ANSI_ERROR, "[ERROR] ");
    va_start(args, fmt);
    (void)vfprintf(stream, fmt, args);
    (void)fputc('\n', stream);
    va_end(args);
}

void tty_warn_drift(const lb_cfg_t *cfg, double drift_pct)
{
    /*
     * A positive drift means the core sped up (Turbo ramp), which is not a
     * measurement defect; the actual percentage is still shown in the DVFS
     * drift line. Only a real frequency drop (throttling) is worth a warning.
     */
    if (cfg != NULL && cfg->suppress_drift_warn) {
        return;
    }
    if (drift_pct < -TTY_DRIFT_WARN_DROP_PCT) {
        tty_warn("frequency drift %+.1f%% (drop limit -%.0f%%)", drift_pct,
                 TTY_DRIFT_WARN_DROP_PCT);
    }
}

static void tty_format_scaled(uint64_t bytes, uint64_t unit, const char *suffix, char *out,
                              size_t capacity)
{
    if (bytes % unit == 0u) {
        (void)snprintf(out, capacity, "%" PRIu64 " %s", bytes / unit, suffix);
    } else {
        (void)snprintf(out, capacity, "%.1f %s", (double)bytes / (double)unit, suffix);
    }
}

const char *tty_format_bytes(uint64_t bytes, char *out, size_t capacity)
{
    if (out == NULL || capacity == 0u) {
        return "";
    }

    if (bytes >= TTY_GIB) {
        tty_format_scaled(bytes, TTY_GIB, "GiB", out, capacity);
    } else if (bytes >= TTY_MIB) {
        tty_format_scaled(bytes, TTY_MIB, "MiB", out, capacity);
    } else if (bytes >= TTY_KIB) {
        tty_format_scaled(bytes, TTY_KIB, "KiB", out, capacity);
    } else {
        (void)snprintf(out, capacity, "%" PRIu64 " B", bytes);
    }
    return out;
}

const char *tty_format_ns(uint64_t ns, char *out, size_t capacity)
{
    if (out == NULL || capacity == 0u) {
        return "";
    }

    if (ns >= TTY_NS_PER_S) {
        (void)snprintf(out, capacity, "%.2f s", (double)ns / (double)TTY_NS_PER_S);
    } else if (ns >= TTY_NS_PER_MS) {
        (void)snprintf(out, capacity, "%.2f ms", (double)ns / (double)TTY_NS_PER_MS);
    } else if (ns >= TTY_NS_PER_US) {
        (void)snprintf(out, capacity, "%.2f us", (double)ns / (double)TTY_NS_PER_US);
    } else {
        (void)snprintf(out, capacity, "%" PRIu64 " ns", ns);
    }
    return out;
}

/*
 * Small log2 approximation for bar placement. A linear interpolation of the
 * mantissa is accurate enough for a twenty-cell display and keeps the renderer
 * free of a libm dependency.
 */
static double tty_log2_approx(double value)
{
    int exponent = 0;
    double mantissa = value;

    if (!(mantissa > 0.0)) {
        return 0.0;
    }
    while (mantissa >= 2.0) {
        mantissa *= 0.5;
        exponent++;
    }
    while (mantissa < 1.0) {
        mantissa *= 2.0;
        exponent--;
    }
    return (double)exponent + (mantissa - 1.0);
}

static size_t tty_bar_length(double value, double min_value, double max_value, size_t width)
{
    double low = 0.0;
    double high = 0.0;
    double position = 0.0;
    size_t filled = 0u;

    if (width == 0u) {
        return 0u;
    }
    if (!(max_value > min_value)) {
        return width / 2u;
    }

    low = tty_log2_approx(min_value);
    high = tty_log2_approx(max_value);
    if (!(high > low)) {
        return width / 2u;
    }

    position = (tty_log2_approx(value) - low) / (high - low);
    if (!(position > 0.0)) {
        position = 0.0;
    }
    if (position > 1.0) {
        position = 1.0;
    }

    if (width == 1u) {
        return 1u;
    }

    /* Keep the smallest value visible as a one-cell baseline. */
    filled = 1u + (size_t)((position * (double)(width - 1u)) + 0.5);
    if (filled > width) {
        filled = width;
    }
    return filled;
}

static size_t tty_bar_length_linear(double value, double max_value, size_t width)
{
    double position = 0.0;
    size_t filled = 0u;

    if (width == 0u) {
        return 0u;
    }
    if (!(max_value > 0.0)) {
        return 0u;
    }

    position = value / max_value;
    if (!(position > 0.0)) {
        position = 0.0;
    }
    if (position > 1.0) {
        position = 1.0;
    }

    filled = (size_t)((position * (double)width) + 0.5);
    if (filled > width) {
        filled = width;
    }
    return filled;
}

static const char *tty_format_bar(double value, double min_value, double max_value, bool linear,
                                  char *out, size_t capacity)
{
    size_t filled = 0u;
    size_t i = 0u;

    if (out == NULL || capacity == 0u) {
        return "";
    }

    if (linear) {
        filled = tty_bar_length_linear(value, max_value, TTY_PLOT_BAR_WIDTH);
    } else {
        filled = tty_bar_length(value, min_value, max_value, TTY_PLOT_BAR_WIDTH);
    }
    if (filled >= capacity) {
        filled = capacity - 1u;
    }
    for (i = 0u; i < filled; i++) {
        out[i] = '#';
    }
    out[filled] = '\0';
    return out;
}

static const char *tty_threshold_name(const char *const *level_names, size_t level_name_count,
                                      size_t index, char *fallback, size_t capacity)
{
    if (level_names != NULL && index < level_name_count && level_names[index] != NULL) {
        return level_names[index];
    }

    (void)snprintf(fallback, capacity, "step %zu", index + 1u);
    return fallback;
}

static size_t tty_pages_for_bytes(size_t bytes, size_t page_size)
{
    if (page_size == 0u) {
        return 0u;
    }
    return (bytes + (page_size / 2u)) / page_size;
}

static int tty_format_threshold_item(const stats_steps_t *steps, size_t index,
                                     const char *const *level_names, size_t level_name_count,
                                     size_t page_size, const char *prefix, char *out,
                                     size_t capacity)
{
    char size[LB_NAME_MAX] = {0};
    char fallback[LB_NAME_MAX] = {0};
    const char *name =
        tty_threshold_name(level_names, level_name_count, index, fallback, sizeof(fallback));
    int written = 0;

    (void)tty_format_bytes((uint64_t)steps->items[index].x, size, sizeof(size));
    if (page_size > 0u) {
        written = snprintf(out, capacity, "%s~%s (~%zu pages, %s)", prefix, size,
                           tty_pages_for_bytes(steps->items[index].x, page_size), name);
    } else {
        written = snprintf(out, capacity, "%s~%s (%s)", prefix, size, name);
    }
    return written;
}

static void tty_print_thresholds(const lb_cfg_t *cfg, const stats_steps_t *steps,
                                 const char *const *level_names, size_t level_name_count,
                                 size_t page_size)
{
    char list[LB_CSV_MAX] = {0};
    size_t used = 0u;
    size_t i = 0u;
    bool fits = true;

    if (steps == NULL || steps->count == 0u) {
        tty_header(cfg, "  Estimated thresholds: none detected");
        return;
    }

    for (i = 0u; i < steps->count && i < STATS_MAX_STEPS; i++) {
        const int written =
            tty_format_threshold_item(steps, i, level_names, level_name_count, page_size,
                                      (i == 0u) ? "" : ", ", list + used, sizeof(list) - used);

        if (written < 0 || (size_t)written >= (sizeof(list) - used)) {
            fits = false;
            break;
        }
        used += (size_t)written;
    }

    if (fits && ((strlen("Estimated thresholds: ") + used) <= TTY_PLOT_WIDTH)) {
        tty_header(cfg, "  Estimated thresholds: %s", list);
        return;
    }

    tty_header(cfg, "  Estimated thresholds:");
    for (i = 0u; i < steps->count && i < STATS_MAX_STEPS; i++) {
        char item[LB_LINE_MAX] = {0};

        (void)tty_format_threshold_item(steps, i, level_names, level_name_count, page_size, "  ",
                                        item, sizeof(item));
        tty_header(cfg, "%s", item);
    }
}

static void tty_csv_field(const char *text, char *out, size_t capacity)
{
    size_t i = 0u;

    if (out == NULL || capacity == 0u) {
        return;
    }
    if (text == NULL) {
        out[0] = '\0';
        return;
    }

    while (text[i] != '\0' && (i + 1u) < capacity) {
        const char c = text[i];

        if (c == ',' || c == '\n' || c == '\r') {
            out[i] = '_';
        } else {
            out[i] = c;
        }
        i++;
    }
    out[i] = '\0';
}

/*
 * Pick one fixed decimal precision for the whole latency table. Using a single
 * format per render keeps the decimal points vertically aligned, unlike the old
 * %.4g output that changed width from row to row.
 */
static int tty_latency_precision(double max_value)
{
    if (max_value < 10.0) {
        return 3;
    }
    if (max_value < 100.0) {
        return 2;
    }
    if (max_value < 1000.0) {
        return 1;
    }
    return 0;
}

static void tty_plot_series_json(const char *label, const stats_point_summary_t *summaries,
                                 size_t count, const stats_steps_t *steps,
                                 const char *const *level_names, size_t level_name_count)
{
    FILE *json_stream = tty_out_stream();

    (void)fputs("{\"test\":", json_stream);
    tty_json_print_str(json_stream, label);
    (void)fputs(",\"points\":[", json_stream);
    for (size_t i = 0u; i < count; i++) {
        (void)fprintf(json_stream,
                      "%s{\"x\":%zu,\"p10_ns\":%.3f,\"min_ns\":%.3f,\"p50_ns\":%.3f,"
                      "\"p90_ns\":%.3f,\"p99_ns\":%.3f,\"samples\":%zu}",
                      (i == 0u) ? "" : ",", summaries[i].x, tty_json_finite(summaries[i].p10_ns),
                      tty_json_finite(summaries[i].min_ns), tty_json_finite(summaries[i].p50_ns),
                      tty_json_finite(summaries[i].p90_ns), tty_json_finite(summaries[i].p99_ns),
                      summaries[i].sample_count);
    }
    (void)fputs("],\"steps\":[", json_stream);
    if (steps != NULL) {
        for (size_t i = 0u; i < steps->count && i < STATS_MAX_STEPS; i++) {
            char fallback[LB_NAME_MAX] = {0};
            const char *name =
                tty_threshold_name(level_names, level_name_count, i, fallback, sizeof(fallback));

            (void)fprintf(json_stream, "%s{\"label\":", (i == 0u) ? "" : ",");
            tty_json_print_str(json_stream, name);
            (void)fprintf(json_stream,
                          ",\"x\":%zu,\"x_lower\":%zu,\"x_upper\":%zu,"
                          "\"lower_ns\":%.3f,\"upper_ns\":%.3f,\"ratio\":%.3f}",
                          steps->items[i].x, steps->items[i].x_lower, steps->items[i].x_upper,
                          tty_json_finite(steps->items[i].lower_ns),
                          tty_json_finite(steps->items[i].upper_ns),
                          tty_json_finite(steps->items[i].ratio));
        }
    }
    (void)fputs("]}\n", json_stream);
}

static void tty_plot_series_csv(const lb_cfg_t *cfg, const char *label_field,
                                const stats_point_summary_t *summaries, size_t count)
{
    if (!g_tty_csv_series_header) {
        tty_csv_row(cfg, "test,x,p10_ns,min_ns,p50_ns,p90_ns,p99_ns,samples");
        g_tty_csv_series_header = true;
    }
    for (size_t i = 0u; i < count; i++) {
        tty_csv_row(cfg, "%s,%zu,%.2f,%.2f,%.2f,%.2f,%.2f,%zu", label_field, summaries[i].x,
                    summaries[i].p10_ns, summaries[i].min_ns, summaries[i].p50_ns,
                    summaries[i].p90_ns, summaries[i].p99_ns, summaries[i].sample_count);
    }
}

static void tty_plot_series_table(const lb_cfg_t *cfg, const stats_point_summary_t *summaries,
                                  size_t count, size_t page_size)
{
    char header[LB_LINE_MAX] = {0};
    double min_value = 0.0;
    double max_value = 0.0;
    bool have_value = false;
    bool flat_scale = false;
    int precision = 0;

    for (size_t i = 0u; i < count; i++) {
        const double value = summaries[i].p10_ns;

        if (!(value > 0.0)) {
            continue;
        }
        if (!have_value || value < min_value) {
            min_value = value;
        }
        if (!have_value || value > max_value) {
            max_value = value;
        }
        have_value = true;
    }
    if (have_value && (min_value > 0.0)) {
        flat_scale = (max_value / min_value) < TTY_PLOT_FLAT_RATIO;
    }
    precision = tty_latency_precision(have_value ? max_value : 0.0);

    if (page_size > 0u) {
        (void)snprintf(header, sizeof(header), "  %*s %*s %*s %*s %*s  %s", TTY_PLOT_FIELD_WIDTH,
                       "Size", TTY_PLOT_FIELD_WIDTH, "p10 ns", TTY_PLOT_FIELD_WIDTH, "p50 ns",
                       TTY_PLOT_FIELD_WIDTH, "p90 ns", TTY_PLOT_FIELD_WIDTH, "Pages",
                       "Latency (log)");
    } else {
        (void)snprintf(header, sizeof(header), "  %*s %*s %*s %*s  %s", TTY_PLOT_FIELD_WIDTH,
                       "Size", TTY_PLOT_FIELD_WIDTH, "p10 ns", TTY_PLOT_FIELD_WIDTH, "p50 ns",
                       TTY_PLOT_FIELD_WIDTH, "p90 ns", "Latency (log)");
    }
    tty_header(cfg, "%s", header);

    for (size_t i = 0u; i < count; i++) {
        char size[32] = {0};
        char p10[32] = {0};
        char p50[32] = {0};
        char p90[32] = {0};
        char pages[32] = {0};
        char bar[TTY_PLOT_BAR_WIDTH + 1u] = {0};
        char line[LB_LINE_MAX] = {0};

        (void)tty_format_bytes((uint64_t)summaries[i].x, size, sizeof(size));
        (void)snprintf(p10, sizeof(p10), "%.*f", precision, summaries[i].p10_ns);
        (void)snprintf(p50, sizeof(p50), "%.*f", precision, summaries[i].p50_ns);
        (void)snprintf(p90, sizeof(p90), "%.*f", precision, summaries[i].p90_ns);
        (void)snprintf(pages, sizeof(pages), "%zu", tty_pages_for_bytes(summaries[i].x, page_size));
        if (have_value) {
            (void)tty_format_bar(summaries[i].p10_ns, min_value, max_value, flat_scale, bar,
                                 sizeof(bar));
        }

        if (page_size > 0u) {
            (void)snprintf(line, sizeof(line), "  %*s %*s %*s %*s %*s  %s", TTY_PLOT_FIELD_WIDTH,
                           size, TTY_PLOT_FIELD_WIDTH, p10, TTY_PLOT_FIELD_WIDTH, p50,
                           TTY_PLOT_FIELD_WIDTH, p90, TTY_PLOT_FIELD_WIDTH, pages, bar);
        } else {
            (void)snprintf(line, sizeof(line), "  %*s %*s %*s %*s  %s", TTY_PLOT_FIELD_WIDTH, size,
                           TTY_PLOT_FIELD_WIDTH, p10, TTY_PLOT_FIELD_WIDTH, p50,
                           TTY_PLOT_FIELD_WIDTH, p90, bar);
        }
        tty_header(cfg, "%s", line);
    }
}

lb_status_t tty_plot_series_ex(const lb_cfg_t *cfg, const stats_series_t *series,
                               const stats_steps_t *steps, const char *const *level_names,
                               size_t level_name_count, size_t page_size, bool print_section)
{
    const char *label = NULL;
    stats_point_summary_t *summaries = NULL;
    char label_field[LB_NAME_MAX] = {0};
    size_t count = 0u;
    lb_status_t status = LB_STATUS_OK;

    if (series == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    if (tty_plot_suppressed(cfg)) {
        return LB_STATUS_OK;
    }

    label = stats_series_label(series);
    if (label == NULL || label[0] == '\0') {
        label = "series";
    }
    tty_csv_field(label, label_field, sizeof(label_field));

    count = stats_series_count(series);
    if (count > 0u) {
        if (count > SIZE_MAX / sizeof(*summaries)) {
            return LB_STATUS_NOMEM;
        }
        summaries = malloc(count * sizeof(*summaries));
        if (summaries == NULL) {
            return LB_STATUS_NOMEM;
        }

        for (size_t i = 0u; i < count; i++) {
            status = stats_series_summary(series, i, &summaries[i]);
            if (status != LB_STATUS_OK) {
                goto cleanup;
            }
        }
    }

    if (print_section) {
        tty_section(cfg, label);
    }

    if (cfg != NULL && cfg->json) {
        tty_plot_series_json(label, summaries, count, steps, level_names, level_name_count);
        goto cleanup;
    }

    if (cfg != NULL && cfg->csv) {
        tty_plot_series_csv(cfg, label_field, summaries, count);
    } else if (count == 0u) {
        tty_header(cfg, "  (no points)");
    } else {
        tty_plot_series_table(cfg, summaries, count, page_size);
    }

    if (steps != NULL) {
        tty_blank(cfg);
        tty_print_thresholds(cfg, steps, level_names, level_name_count, page_size);
    }
    status = LB_STATUS_OK;

cleanup:
    free(summaries);
    return status;
}

lb_status_t tty_plot_series(const lb_cfg_t *cfg, const stats_series_t *series,
                            const stats_steps_t *steps, const char *const *level_names,
                            size_t level_name_count, size_t page_size)
{
    return tty_plot_series_ex(cfg, series, steps, level_names, level_name_count, page_size, true);
}

static uint64_t tty_matrix_min_value(const uint64_t *latency_ns, size_t count,
                                     bool include_diagonal)
{
    uint64_t min_ns = 0u;
    size_t i;
    size_t j;

    for (i = 0u; i < count; i++) {
        for (j = 0u; j < count; j++) {
            const uint64_t value = latency_ns[i * count + j];

            if ((!include_diagonal && i == j) || value == 0u) {
                continue;
            }
            if (min_ns == 0u || value < min_ns) {
                min_ns = value;
            }
        }
    }
    return min_ns;
}

/*
 * Keep the fixed 30 ns / 80 ns heatmap boundaries on fast machines, but scale
 * them with the fastest real cross-CPU latency on slower SoCs. Without the
 * floor an entire riscv64 or embedded matrix would render as the "slow" colour.
 */
static void tty_matrix_thresholds(const uint64_t *latency_ns, size_t count, uint64_t *fast_out,
                                  uint64_t *slow_out, bool include_diagonal)
{
    uint64_t fast_ns = TTY_MATRIX_FAST_NS;
    uint64_t slow_ns = TTY_MATRIX_SLOW_NS;
    const uint64_t min_ns = tty_matrix_min_value(latency_ns, count, include_diagonal);

    if (min_ns > 0u) {
        const uint64_t scaled_fast =
            (min_ns <= (UINT64_MAX - (min_ns / 2u))) ? (min_ns + (min_ns / 2u)) : UINT64_MAX;
        const uint64_t scaled_slow =
            (min_ns <= (UINT64_MAX / UINT64_C(3))) ? (min_ns * UINT64_C(3)) : UINT64_MAX;

        if (scaled_fast > fast_ns) {
            fast_ns = scaled_fast;
        }
        if (scaled_slow > slow_ns) {
            slow_ns = scaled_slow;
        }
        if (slow_ns <= fast_ns) {
            slow_ns =
                (fast_ns <= (UINT64_MAX - UINT64_C(20))) ? (fast_ns + UINT64_C(20)) : UINT64_MAX;
        }
    }

    *fast_out = fast_ns;
    *slow_out = slow_ns;
}

static const char *tty_matrix_cell_color(uint64_t ns, uint64_t fast_ns, uint64_t slow_ns)
{
    if (ns <= fast_ns) {
        return TTY_ANSI_MATRIX_FAST;
    }
    if (ns <= slow_ns) {
        return TTY_ANSI_MATRIX_MID;
    }
    return TTY_ANSI_MATRIX_SLOW;
}

/*
 * Matrix cells are narrow, and a single scheduler outlier can produce an
 * eight-digit nanosecond value that used to collide with the next column.
 * Keep every rendered value short enough for the cell width and switch to us
 * or ms once the number would no longer fit.
 */
static void tty_matrix_format_latency(uint64_t ns, char *out, size_t capacity)
{
    if (out == NULL || capacity == 0u) {
        return;
    }

    if (ns < UINT64_C(100000)) {
        (void)snprintf(out, capacity, "%" PRIu64, ns);
    } else if (ns < TTY_NS_PER_MS) {
        (void)snprintf(out, capacity, "%" PRIu64 "us", (ns + UINT64_C(500)) / TTY_NS_PER_US);
    } else if (ns < (TTY_NS_PER_MS * UINT64_C(100))) {
        (void)snprintf(out, capacity, "%.1fms", (double)ns / (double)TTY_NS_PER_MS);
    } else if (ns < TTY_NS_PER_S) {
        (void)snprintf(out, capacity, "%" PRIu64 "ms", ns / TTY_NS_PER_MS);
    } else {
        (void)snprintf(out, capacity, ">999ms");
    }
}

static int32_t tty_matrix_id(const int32_t *cpu_ids, size_t index)
{
    return (cpu_ids != NULL) ? cpu_ids[index] : (int32_t)index;
}

static void tty_print_matrix_json(const char *title, const int32_t *cpu_ids,
                                  const uint64_t *latency_ns, size_t count, bool show_diagonal)
{
    FILE *json_stream = tty_out_stream();
    bool first = true;

    (void)fputs("{\"title\":", json_stream);
    tty_json_print_str(json_stream, title);
    (void)fputs(",\"ids\":[", json_stream);
    for (size_t i = 0u; i < count; i++) {
        (void)fprintf(json_stream, "%s%" PRId32, (i == 0u) ? "" : ",", tty_matrix_id(cpu_ids, i));
    }
    (void)fputs("],\"cells\":[", json_stream);
    for (size_t i = 0u; i < count; i++) {
        for (size_t j = 0u; j < count; j++) {
            if (show_diagonal || i != j) {
                (void)fprintf(json_stream, "%s{\"a\":%" PRId32 ",\"b\":%" PRId32 ",",
                              first ? "" : ",", tty_matrix_id(cpu_ids, i),
                              tty_matrix_id(cpu_ids, j));
                (void)fprintf(json_stream, "\"latency_ns\":%" PRIu64 "}",
                              latency_ns[i * count + j]);
                first = false;
            }
        }
    }
    (void)fputs("]}\n", json_stream);
}

static void tty_print_matrix_csv(const lb_cfg_t *cfg, const int32_t *cpu_ids,
                                 const uint64_t *latency_ns, size_t count, bool show_diagonal)
{
    if (!g_tty_csv_matrix_header) {
        tty_csv_row(cfg, "cpu_a,cpu_b,latency_ns");
        g_tty_csv_matrix_header = true;
    }
    for (size_t i = 0u; i < count; i++) {
        for (size_t j = 0u; j < count; j++) {
            if (show_diagonal || i != j) {
                tty_csv_row(cfg, "%" PRId32 ",%" PRId32 ",%" PRIu64, tty_matrix_id(cpu_ids, i),
                            tty_matrix_id(cpu_ids, j), latency_ns[i * count + j]);
            }
        }
    }
}

static void tty_print_matrix_table(const lb_cfg_t *cfg, const int32_t *cpu_ids,
                                   const uint64_t *latency_ns, size_t count, bool show_diagonal,
                                   uint64_t fast_ns, uint64_t slow_ns)
{
    FILE *stream = tty_info_stream(cfg);
    const bool color = tty_color_enabled(cfg, stream);

    (void)fprintf(stream, "    |");
    for (size_t j = 0u; j < count; j++) {
        (void)fprintf(stream, "%*" PRId32 " ", TTY_MATRIX_CELL_WIDTH, tty_matrix_id(cpu_ids, j));
    }
    (void)fputc('\n', stream);

    (void)fputs("----+", stream);
    for (size_t j = 0u; j < count; j++) {
        (void)fputs(TTY_MATRIX_SEPARATOR " ", stream);
    }
    (void)fputc('\n', stream);

    for (size_t i = 0u; i < count; i++) {
        (void)fprintf(stream, "%*" PRId32 " |", TTY_MATRIX_ROW_WIDTH, tty_matrix_id(cpu_ids, i));
        for (size_t j = 0u; j < count; j++) {
            char cell[32] = {0};
            const char *cell_color = NULL;

            if (!show_diagonal && i == j) {
                (void)snprintf(cell, sizeof(cell), "-");
            } else {
                tty_matrix_format_latency(latency_ns[i * count + j], cell, sizeof(cell));
                if (color) {
                    cell_color = tty_matrix_cell_color(latency_ns[i * count + j], fast_ns, slow_ns);
                }
            }

            if (cell_color != NULL) {
                (void)fputs(cell_color, stream);
            }
            (void)fprintf(stream, "%*s ", TTY_MATRIX_CELL_WIDTH, cell);
            if (cell_color != NULL) {
                (void)fputs(TTY_ANSI_RESET, stream);
            }
        }
        (void)fputc('\n', stream);
    }

    if (color) {
        (void)fprintf(stream,
                      "  legend: <= %" PRIu64 " ns fast, <= %" PRIu64 " ns mid, > %" PRIu64
                      " ns slow\n",
                      fast_ns, slow_ns, slow_ns);
    }
}

static lb_status_t tty_print_matrix_impl(const lb_cfg_t *cfg, const char *title,
                                         const int32_t *cpu_ids, const uint64_t *latency_ns,
                                         size_t count, bool show_diagonal)
{
    const char *matrix_title = (title != NULL) ? title : "CPU latency matrix";
    uint64_t fast_ns = TTY_MATRIX_FAST_NS;
    uint64_t slow_ns = TTY_MATRIX_SLOW_NS;

    if (latency_ns == NULL || count == 0u || count > (size_t)TTY_MATRIX_MAX_SIZE) {
        return LB_STATUS_INVALID_ARG;
    }
    if (cpu_ids != NULL) {
        for (size_t i = 0u; i < count; i++) {
            if (cpu_ids[i] < 0) {
                return LB_STATUS_INVALID_ARG;
            }
        }
    }
    if (tty_plot_suppressed(cfg)) {
        return LB_STATUS_OK;
    }

    tty_matrix_thresholds(latency_ns, count, &fast_ns, &slow_ns, show_diagonal);
    tty_section(cfg, matrix_title);

    if (cfg != NULL && cfg->json) {
        tty_print_matrix_json(matrix_title, cpu_ids, latency_ns, count, show_diagonal);
    } else if (cfg != NULL && cfg->csv) {
        tty_print_matrix_csv(cfg, cpu_ids, latency_ns, count, show_diagonal);
    } else {
        tty_print_matrix_table(cfg, cpu_ids, latency_ns, count, show_diagonal, fast_ns, slow_ns);
    }
    return LB_STATUS_OK;
}

lb_status_t tty_print_matrix_cpus(const lb_cfg_t *cfg, const char *title, const int32_t *cpu_ids,
                                  const uint64_t *latency_ns, size_t count)
{
    return tty_print_matrix_impl(cfg, title, cpu_ids, latency_ns, count, false);
}

lb_status_t tty_print_matrix_full(const lb_cfg_t *cfg, const char *title, const int32_t *ids,
                                  const uint64_t *latency_ns, size_t count)
{
    return tty_print_matrix_impl(cfg, title, ids, latency_ns, count, true);
}

lb_status_t tty_print_matrix(const lb_cfg_t *cfg, const char *title, const uint64_t *latency_ns,
                             size_t count)
{
    return tty_print_matrix_cpus(cfg, title, NULL, latency_ns, count);
}
