/* SPDX-License-Identifier: GPL-3.0 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "auto.h"
#include "passport.h"
#include "types.h"
#include "../test_common.h"

/* Capture files live in the working directory so the test binary is portable. */
#define TEST_CAPTURE_CSV "test_auto_capture.csv"
#define TEST_CAPTURE_TTY "test_auto_capture.out"
#define TEST_CAPTURE_JSON "test_auto_capture.json"
#define TEST_CAPTURE_SIZE 16384u
#define TEST_CSV_COLUMNS 5u
#define TEST_CSV_HEADER "module,subtest,metric,value,unit\n"
#define TEST_PASSPORT_PREFIX "auto,passport,"
#define TEST_PASSPORT_PREFIX_LEN 14u
#define TEST_MEASUREMENT_PREFIX "auto,measurement,"
#define TEST_MEASUREMENT_PREFIX_LEN 17u
#define TEST_QUALITY_PREFIX "auto,quality,"
#define TEST_QUALITY_PREFIX_LEN 13u
#define TEST_UNCERTAINTY_PREFIX "auto,uncertainty,"
#define TEST_UNCERTAINTY_PREFIX_LEN 17u

static bool csv_rows_are_passport(const char *text)
{
    const char *line = NULL;

    if (text == NULL) {
        return false;
    }
    line = strchr(text, '\n');
    if (line == NULL) {
        return false;
    }
    line++;

    while (*line != '\0') {
        if (strncmp(line, TEST_PASSPORT_PREFIX, TEST_PASSPORT_PREFIX_LEN) != 0 &&
            strncmp(line, TEST_MEASUREMENT_PREFIX, TEST_MEASUREMENT_PREFIX_LEN) != 0 &&
            strncmp(line, TEST_QUALITY_PREFIX, TEST_QUALITY_PREFIX_LEN) != 0 &&
            strncmp(line, TEST_UNCERTAINTY_PREFIX, TEST_UNCERTAINTY_PREFIX_LEN) != 0) {
            return false;
        }
        line = strchr(line, '\n');
        if (line == NULL) {
            break;
        }
        line++;
    }
    return true;
}

static bool csv_has_single_header(const char *text)
{
    const char *first = NULL;
    const char *second = NULL;

    if (text == NULL) {
        return false;
    }
    first = strstr(text, TEST_CSV_HEADER);
    if (first == NULL) {
        return false;
    }
    second = strstr(first + strlen(TEST_CSV_HEADER), TEST_CSV_HEADER);
    return second == NULL;
}

static int test_auto_csv(void)
{
    lb_cfg_t cfg = {0};
    lb_status_t status = LB_STATUS_ERROR;
    const lb_passport_t *passport = NULL;
    char output[TEST_CAPTURE_SIZE] = {0};
    int failures = 0;
    bool captured = false;

    cfg.cpu_id = -1;
    cfg.batch_ms = 1u;
    cfg.max_mem_mb = 4u;
    cfg.no_thp = true;
    cfg.csv = true;
    cfg.quiet = true;
    cfg.suppress_drift_warn = true;
    cfg.os_ctx_mode = LB_OS_CTX_BOTH;

    captured = test_capture_start(TEST_CAPTURE_CSV);
    status = lb_auto_run(&cfg);
    if (!captured) {
        fprintf(stderr, "FAIL: cannot capture auto CSV stdout\n");
        failures++;
    } else {
        (void)test_capture_read(TEST_CAPTURE_CSV, output, sizeof(output), true);
    }

    if (status != LB_STATUS_OK) {
        fprintf(stderr, "FAIL: lb_auto_run returned status %d\n", (int)status);
        failures++;
    }

    passport = lb_passport_get();
    if (passport->arch == NULL) {
        fprintf(stderr, "FAIL: auto did not publish the architecture\n");
        failures++;
    }
    if (passport->page_size == 0u) {
        fprintf(stderr, "FAIL: auto did not publish the page size\n");
        failures++;
    }
    if (passport->cpu_count == 0u) {
        fprintf(stderr, "FAIL: auto did not publish the CPU count\n");
        failures++;
    }
    if (!(passport->ram_ns > 0.0)) {
        fprintf(stderr, "FAIL: auto did not publish the RAM latency\n");
        failures++;
    }
    if (!(passport->freq_ghz > 0.0)) {
        fprintf(stderr, "FAIL: auto did not publish the effective clock frequency\n");
        failures++;
    }
    if (!(passport->l1_load_ns > 0.0)) {
        fprintf(stderr, "FAIL: auto did not publish L1 load-to-use latency\n");
        failures++;
    }
    if (passport->quality.ram.status == LB_QUALITY_OK) {
        fprintf(stderr, "FAIL: 4 MiB arena marked a valid RAM latency\n");
        failures++;
    }
    if (passport->quality.ram.reason[0] == '\0') {
        fprintf(stderr, "FAIL: RAM quality reason is empty\n");
        failures++;
    }

    if (captured) {
        if (strstr(output, TEST_CSV_HEADER) != output) {
            fprintf(stderr, "FAIL: auto CSV does not start with the passport header\n");
            failures++;
        }
        if (!csv_has_single_header(output)) {
            fprintf(stderr, "FAIL: auto CSV emits more than one header\n");
            failures++;
        }
        if (!test_csv_has_columns(output, TEST_CSV_COLUMNS)) {
            fprintf(stderr, "FAIL: auto CSV has a row without five columns\n");
            failures++;
        }
        if (!csv_rows_are_passport(output)) {
            fprintf(stderr, "FAIL: auto CSV contains a non-passport data row\n");
            failures++;
        }
        if (strstr(output, "mem,assoc") != NULL) {
            fprintf(stderr, "FAIL: auto CSV leaked the mem assoc schema\n");
            failures++;
        }
        if (strstr(output, "test,x,") != NULL) {
            fprintf(stderr, "FAIL: auto CSV leaked the series plot schema\n");
            failures++;
        }
        if (strstr(output, "cpu_a,cpu_b") != NULL) {
            fprintf(stderr, "FAIL: auto CSV leaked the topology matrix schema\n");
            failures++;
        }
        if (strstr(output, TEST_PASSPORT_PREFIX) == NULL) {
            fprintf(stderr, "FAIL: auto CSV contains no passport records\n");
            failures++;
        }
        if (strstr(output, "auto,passport,freq_ghz,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no effective frequency row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,l1_load_ns,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no l1_load_ns row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,rob_entries,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no rob_entries row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,l1i,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no l1i capacity row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,l1i_ns,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no l1i nanosecond row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,l1d_ns,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no l1d nanosecond row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,l2_ns,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no l2 nanosecond row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,l3_ns,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no l3 nanosecond row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,ram_ns,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no ram nanosecond row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,sched_preemptions,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no sched_preemptions row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,sched_p999,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no sched_p999 row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,sched_max,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no sched_max row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,numa_nodes,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no numa_nodes row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,numa_local_ns,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no numa_local_ns row\n");
            failures++;
        }
        if (strstr(output, "auto,passport,numa_remote_ns,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no numa_remote_ns row\n");
            failures++;
        }
        if (strstr(output, "auto,measurement,max_mem_mb,4,mib") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no max_mem_mb measurement row\n");
            failures++;
        }
        if (strstr(output, "auto,quality,ram,") == NULL) {
            fprintf(stderr, "FAIL: auto CSV has no RAM quality row\n");
            failures++;
        }
    }

    (void)remove(TEST_CAPTURE_CSV);
    return failures;
}

static int test_auto_tty(void)
{
    lb_cfg_t cfg = {0};
    lb_status_t status = LB_STATUS_ERROR;
    char output[TEST_CAPTURE_SIZE] = {0};
    int failures = 0;
    bool captured = false;

    cfg.cpu_id = -1;
    cfg.batch_ms = 1u;
    cfg.max_mem_mb = 4u;
    cfg.no_thp = true;
    cfg.csv = false;
    cfg.quiet = false;
    cfg.no_color = true;
    cfg.suppress_drift_warn = true;
    cfg.os_ctx_mode = LB_OS_CTX_BOTH;

    captured = test_capture_start(TEST_CAPTURE_TTY);
    status = lb_auto_run(&cfg);
    if (!captured) {
        fprintf(stderr, "FAIL: cannot capture auto TTY stdout\n");
        failures++;
    } else {
        (void)test_capture_read(TEST_CAPTURE_TTY, output, sizeof(output), true);
    }

    if (status != LB_STATUS_OK) {
        fprintf(stderr, "FAIL: lb_auto_run(TTY) returned status %d\n", (int)status);
        failures++;
    }
    if (captured) {
        if (strstr(output, "Passport:") == NULL) {
            fprintf(stderr, "FAIL: auto TTY output lacks Passport heading\n");
            failures++;
        }
        if (strstr(output, "Logical CPUs") == NULL || strstr(output, "Clock est.") == NULL ||
            strstr(output, "L1i est.") == NULL || strstr(output, "RAM lat") == NULL) {
            fprintf(stderr, "FAIL: auto TTY output lacks expected Passport fields\n");
            failures++;
        }
        if (strstr(output, "Sched jitter") == NULL) {
            fprintf(stderr, "FAIL: auto TTY output lacks Sched jitter field\n");
            failures++;
        }
        if (strstr(output, "NUMA local/remote") == NULL) {
            fprintf(stderr, "FAIL: auto TTY output lacks NUMA local/remote field\n");
            failures++;
        }
        if (strstr(output, "auto: sys info") != NULL) {
            fprintf(stderr, "FAIL: auto TTY leaked progress lines onto stdout\n");
            failures++;
        }
        if (strstr(output, "\x1b") != NULL) {
            fprintf(stderr, "FAIL: auto TTY emitted ANSI escapes with no_color\n");
            failures++;
        }
    }

    (void)remove(TEST_CAPTURE_TTY);
    return failures;
}

static int test_auto_json(void)
{
    lb_cfg_t cfg = {0};
    lb_status_t status = LB_STATUS_ERROR;
    char output[TEST_CAPTURE_SIZE] = {0};
    size_t len = 0u;
    int failures = 0;
    bool captured = false;

    cfg.cpu_id = -1;
    cfg.batch_ms = 1u;
    cfg.max_mem_mb = 4u;
    cfg.no_thp = true;
    cfg.json = true;
    cfg.quiet = true;
    cfg.suppress_drift_warn = true;
    cfg.os_ctx_mode = LB_OS_CTX_BOTH;

    captured = test_capture_start(TEST_CAPTURE_JSON);
    status = lb_auto_run(&cfg);
    if (!captured) {
        fprintf(stderr, "FAIL: cannot capture auto JSON stdout\n");
        failures++;
    } else {
        len = test_capture_read(TEST_CAPTURE_JSON, output, sizeof(output), true);
    }

    if (status != LB_STATUS_OK) {
        fprintf(stderr, "FAIL: lb_auto_run(JSON) returned status %d\n", (int)status);
        failures++;
    }
    if (captured) {
        if (len < 2u || output[0] != '{' || output[len - 1u] != '\n' || output[len - 2u] != '}') {
            fprintf(stderr, "FAIL: auto JSON is not a single JSON object\n");
            failures++;
        }
        if (strstr(output, "\"mode\":\"auto\"") == NULL ||
            strstr(output, "\"passport\":{") == NULL) {
            fprintf(stderr, "FAIL: auto JSON lacks top-level passport envelope\n");
            failures++;
        }
        if (strstr(output, "\"measurement\":{") == NULL ||
            strstr(output, "\"quality\":{") == NULL) {
            fprintf(stderr, "FAIL: auto JSON lacks measurement or quality envelope\n");
            failures++;
        }
        if (strstr(output, "\"cpu_os\":{") == NULL || strstr(output, "\"cache_tlb\":{") == NULL ||
            strstr(output, "\"core_branch\":{") == NULL ||
            strstr(output, "\"dram_topo\":{") == NULL || strstr(output, "\"os\":{") == NULL) {
            fprintf(stderr, "FAIL: auto JSON lacks expected passport sections\n");
            failures++;
        }
        if (strstr(output, "\"freq_ghz\":") == NULL || strstr(output, "\"l1i_bytes\":") == NULL ||
            strstr(output, "\"l1_load_ns\":") == NULL ||
            strstr(output, "\"rob_entries\":") == NULL ||
            strstr(output, "\"sched_max_us\":") == NULL ||
            strstr(output, "\"numa_nodes\":") == NULL) {
            fprintf(stderr, "FAIL: auto JSON lacks expected v0.3.1 metrics\n");
            failures++;
        }
        if (strstr(output, "auto: sys info") != NULL || strstr(output, "module,subtest,") != NULL ||
            strstr(output, "test,x,") != NULL || strstr(output, "Passport:") != NULL) {
            fprintf(stderr, "FAIL: auto JSON leaked prose or CSV onto stdout\n");
            failures++;
        }
    }

    (void)remove(TEST_CAPTURE_JSON);
    return failures;
}

static int test_auto_emit_dir(void)
{
    lb_cfg_t cfg = {0};
    lb_status_t status = LB_STATUS_ERROR;
    char txt[TEST_CAPTURE_SIZE] = {0};
    char csv[TEST_CAPTURE_SIZE] = {0};
    char json[TEST_CAPTURE_SIZE] = {0};
    const char *dir = ".";
    int failures = 0;

    cfg.cpu_id = -1;
    cfg.batch_ms = 1u;
    cfg.max_mem_mb = 4u;
    cfg.no_thp = true;
    cfg.quiet = true;
    cfg.suppress_drift_warn = true;
    cfg.os_ctx_mode = LB_OS_CTX_BOTH;
    cfg.auto_out_dir = dir;
    cfg.auto_emit_mask = LB_EMIT_TEXT | LB_EMIT_CSV | LB_EMIT_JSON;

    status = lb_auto_run(&cfg);
    if (status != LB_STATUS_OK) {
        fprintf(stderr, "FAIL: lb_auto_run(--out-dir) returned status %d\n", (int)status);
        failures++;
    }

    (void)test_capture_read("auto.txt", txt, sizeof(txt), false);
    (void)test_capture_read("auto.csv", csv, sizeof(csv), false);
    (void)test_capture_read("auto.json", json, sizeof(json), false);

    if (strstr(txt, "Passport:") == NULL || strstr(txt, "\x1b") != NULL) {
        fprintf(stderr, "FAIL: auto.txt missing Passport or contains ANSI escapes\n");
        failures++;
    }
    if (strstr(csv, TEST_CSV_HEADER) != csv || !csv_rows_are_passport(csv)) {
        fprintf(stderr, "FAIL: auto.csv invalid in --out-dir mode\n");
        failures++;
    }
    if (json[0] != '{' || strstr(json, "\"measurement\":{") == NULL ||
        strstr(json, "\"quality\":{") == NULL) {
        fprintf(stderr, "FAIL: auto.json invalid in --out-dir mode\n");
        failures++;
    }
    if (strstr(json, lb_passport_get()->measurement.run_id) == NULL ||
        strstr(csv, lb_passport_get()->measurement.run_id) == NULL) {
        fprintf(stderr, "FAIL: auto.csv and auto.json do not share run_id\n");
        failures++;
    }

    (void)remove("auto.txt");
    (void)remove("auto.csv");
    (void)remove("auto.json");
    return failures;
}

static int test_auto_repeat(void)
{
    static char json[TEST_CAPTURE_SIZE * 2u];
    static char csv[TEST_CAPTURE_SIZE * 2u];
    static char raw[TEST_CAPTURE_SIZE * 2u];
    lb_cfg_t cfg = {0};
    lb_status_t status = LB_STATUS_ERROR;
    int failures = 0;

    json[0] = '\0';
    csv[0] = '\0';
    raw[0] = '\0';

    cfg.cpu_id = -1;
    cfg.batch_ms = 1u;
    cfg.max_mem_mb = 4u;
    cfg.no_thp = true;
    cfg.quiet = true;
    cfg.suppress_drift_warn = true;
    cfg.os_ctx_mode = LB_OS_CTX_BOTH;
    cfg.repeat = 2u;
    cfg.auto_out_dir = ".";
    cfg.auto_emit_mask = LB_EMIT_CSV | LB_EMIT_JSON;
    cfg.raw_samples = "test_auto_raw.csv";

    status = lb_auto_run(&cfg);
    if (status != LB_STATUS_OK) {
        fprintf(stderr, "FAIL: lb_auto_run(--repeat 2) returned status %d\n", (int)status);
        failures++;
    }

    (void)test_capture_read("auto.csv", csv, sizeof(csv), false);
    (void)test_capture_read("auto.json", json, sizeof(json), false);
    (void)test_capture_read("test_auto_raw.csv", raw, sizeof(raw), false);

    if (lb_passport_get()->measurement.repeats != 2u) {
        fprintf(stderr, "FAIL: repeats was not published as 2\n");
        failures++;
    }
    if (strstr(json, "\"repeats\":2") == NULL || strstr(json, "\"uncertainty\":{") == NULL) {
        fprintf(stderr, "FAIL: auto JSON missing repeats=2 or uncertainty\n");
        failures++;
    }
    if (!test_csv_has_columns(csv, TEST_CSV_COLUMNS) ||
        strstr(csv, "auto,uncertainty,freq_ghz_p50,") == NULL) {
        fprintf(stderr, "FAIL: auto CSV missing 5-column uncertainty rows\n");
        failures++;
    }
    if (strstr(raw, "run,metric,value,unit,valid\n") != raw || strstr(raw, "2,freq_ghz,") == NULL) {
        fprintf(stderr, "FAIL: raw-samples CSV missing expected repeat rows\n");
        failures++;
    }

    (void)remove("auto.csv");
    (void)remove("auto.json");
    (void)remove("test_auto_raw.csv");
    return failures;
}

int main(void)
{
    const int failures = test_auto_csv() + test_auto_tty() + test_auto_json() +
                         test_auto_emit_dir() + test_auto_repeat();
    fprintf(stderr, "test_auto: %s\n", (failures == 0) ? "ok" : "FAILED");
    return (failures == 0) ? 0 : 1;
}
