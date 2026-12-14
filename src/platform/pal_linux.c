/* SPDX-License-Identifier: GPL-3.0 */

/*
 * _GNU_SOURCE exposes CPU_ZERO/CPU_SET and sched_setaffinity on glibc;
 * _POSIX_C_SOURCE keeps clock_gettime and sysconf visible as well. Both are
 * scoped to this platform translation unit only.
 */
/* NOLINTBEGIN(bugprone-reserved-identifier, readability-identifier-naming) */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#define _POSIX_C_SOURCE 200809L
/* NOLINTEND(bugprone-reserved-identifier, readability-identifier-naming) */

#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "pal/compiler.h"
#include "pal/pal.h"
#include "pal/pal_numa.h"
#include "pal/pal_os.h"
#include "pal_internal.h"

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

/*
 * Bionic and older kernel headers may omit the transparent-hugepage advice
 * constants even though the running kernel can still reject them at runtime.
 */
#ifndef MADV_HUGEPAGE
#define MADV_HUGEPAGE 14
#endif
#ifndef MADV_NOHUGEPAGE
#define MADV_NOHUGEPAGE 15
#endif
#ifndef MADV_PAGEOUT
#define MADV_PAGEOUT 21
#endif
#ifndef MPOL_DEFAULT
#define MPOL_DEFAULT 0
#endif
#ifndef MPOL_BIND
#define MPOL_BIND 2
#endif
#ifndef MPOL_MF_STRICT
#define MPOL_MF_STRICT 1u
#endif
#ifndef MPOL_MF_MOVE
#define MPOL_MF_MOVE 2u
#endif

static bool pal_linux_apply_thp(void *base, size_t size, uint32_t flags)
{
    const size_t thp_align = (size_t)2u * 1024u * 1024u;
    const bool want_thp = ((flags & PAL_MEM_THP) != 0u) && ((flags & PAL_MEM_NO_THP) == 0u);
    int rc = 0;
    lb_thp_mode_t mode = LB_THP_UNSUPPORTED;

    if ((flags & PAL_MEM_NO_THP) != 0u) {
        (void)madvise(base, size, MADV_NOHUGEPAGE);
        return false;
    }
    if (!want_thp) {
        return false;
    }

    /*
     * Best-effort: old kernels and some Android configurations reject the
     * advice with EINVAL/ENOSYS. The mapping stays usable either way.
     */
    rc = madvise(base, size, MADV_HUGEPAGE);
    if (size < thp_align) {
        return false;
    }
    if (((uintptr_t)base & ((uintptr_t)thp_align - 1u)) != 0u) {
        return false;
    }

    mode = pal_thp_mode();
    if (mode == LB_THP_ALWAYS) {
        return true;
    }
    return mode == LB_THP_MADVISE && rc == 0;
}

uint64_t pal_now_ns(void)
{
    struct timespec ts = {0, 0};

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0u;
    }
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

uint64_t pal_total_ram_bytes(void)
{
    const long pages = sysconf(_SC_PHYS_PAGES);
    const long page = sysconf(_SC_PAGESIZE);
    uint64_t count = 0u;
    uint64_t bytes_per_page = 0u;

    if (pages <= 0 || page <= 0) {
        return 0u;
    }

    count = (uint64_t)pages;
    bytes_per_page = (uint64_t)page;
    if (count > (UINT64_MAX / bytes_per_page)) {
        return UINT64_MAX;
    }
    return count * bytes_per_page;
}

uint32_t pal_cpu_count(void)
{
    const long count = sysconf(_SC_NPROCESSORS_ONLN);

    if (count <= 0) {
        return 1u;
    }
    if ((uint64_t)count > (uint64_t)UINT32_MAX) {
        return UINT32_MAX;
    }
    return (uint32_t)count;
}

lb_status_t pal_cpu_list(int32_t *cpus, size_t capacity, size_t *out_count)
{
    cpu_set_t set = {0};
    size_t count = 0u;

    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (cpus == NULL || capacity == 0u || out_count == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        int32_t cpu = 0;

        for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
            if (CPU_ISSET((unsigned int)cpu, &set)) {
                if (count < capacity) {
                    cpus[count] = cpu;
                }
                count++;
            }
        }
        if (count > 0u) {
            *out_count = (count < capacity) ? count : capacity;
            return LB_STATUS_OK;
        }
    }

    /*
     * A denied or empty affinity mask (some sandboxes) still has to report a
     * usable CPU set, so fall back to a dense range of online CPU IDs.
     */
    count = (size_t)pal_cpu_count();
    if (count > capacity) {
        count = capacity;
    }
    {
        size_t i = 0u;

        for (i = 0u; i < count; i++) {
            cpus[i] = (int32_t)i;
        }
    }
    *out_count = count;
    return LB_STATUS_OK;
}

lb_status_t pal_pin_cpu(int32_t cpu_id)
{
    cpu_set_t set = {0};

    if (cpu_id < 0) {
        return LB_STATUS_INVALID_ARG;
    }
    if ((uint32_t)cpu_id >= (uint32_t)CPU_SETSIZE) {
        return LB_STATUS_INVALID_ARG;
    }

    /*
     * Do not compare against pal_cpu_count(): _SC_NPROCESSORS_ONLN reports the
     * size of the online cpuset, which can be smaller than the highest valid
     * CPU ID when cores are offline or the cpuset is sparse. sched_setaffinity()
     * is the authority on whether this CPU exists and is allowed.
     */
    CPU_ZERO(&set);
    CPU_SET((unsigned int)cpu_id, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
#if defined(__ANDROID__)
        /* Bionic surfaces cpuset and SELinux denials through several errno values. */
        return LB_STATUS_UNSUPPORTED;
#else
        if (errno == EPERM || errno == EINVAL || errno == ENOSYS) {
            return LB_STATUS_UNSUPPORTED;
        }
        return LB_STATUS_ERROR;
#endif
    }
    return LB_STATUS_OK;
}

lb_status_t pal_set_qos(bool high_perf)
{
    (void)high_perf;
    return LB_STATUS_UNSUPPORTED;
}

bool pal_pin_supported(void)
{
    return true;
}

bool pal_ilp_scaling_expected(void)
{
#if defined(__arm__) && !defined(__aarch64__)
    /* Cortex-A7 and other in-order ARMv7 cores expose one integer pipeline. */
    return false;
#else
    return true;
#endif
}

/*
 * Avoid <string.h> strstr() here: recent glibc headers expand it via C11
 * _Generic for const-preservation, which triggers -Wc11-extensions in
 * clang-tidy under strict -std=c99.
 */
static bool pal_linux_contains(const char *haystack, const char *needle)
{
    size_t i = 0u;

    if (haystack == NULL || needle == NULL || needle[0] == '\0') {
        return false;
    }

    for (i = 0u; haystack[i] != '\0'; i++) {
        size_t j = 0u;

        while (needle[j] != '\0' && haystack[i + j] == needle[j]) {
            j++;
        }
        if (needle[j] == '\0') {
            return true;
        }
    }
    return false;
}

lb_thp_mode_t pal_thp_mode(void)
{
    FILE *file = fopen("/sys/kernel/mm/transparent_hugepage/enabled", "r");
    char line[256];
    lb_thp_mode_t mode = LB_THP_UNSUPPORTED;

    if (file == NULL) {
        return LB_THP_UNSUPPORTED;
    }
    if (fgets(line, (int)sizeof(line), file)) {
        if (pal_linux_contains(line, "[always]")) {
            mode = LB_THP_ALWAYS;
        } else if (pal_linux_contains(line, "[madvise]")) {
            mode = LB_THP_MADVISE;
        } else if (pal_linux_contains(line, "[never]")) {
            mode = LB_THP_NEVER;
        }
    }
    (void)fclose(file);
    return mode;
}

pal_mem_t *pal_mem_alloc(size_t size, uint32_t flags)
{
    pal_mem_t *mem = NULL;
    void *base = NULL;
    size_t mapped_size = 0u;
    const size_t page = pal_page_size();
    const size_t thp_align = (size_t)2u * 1024u * 1024u;
    const bool want_thp = ((flags & PAL_MEM_THP) != 0u) && ((flags & PAL_MEM_NO_THP) == 0u);

    if (size == 0u) {
        return NULL;
    }
    if (page == 0u || size > (SIZE_MAX - (page - 1u))) {
        return NULL;
    }
    mapped_size = ((size + page - 1u) / page) * page;

    /*
     * Transparent huge pages only apply to aligned ranges. Over-map by one
     * huge-page-sized window, trim the unaligned prefix and suffix, and keep
     * the interior mapping so base is 2 MiB aligned.
     */
    if (want_thp && mapped_size >= thp_align && mapped_size <= (SIZE_MAX - thp_align)) {
        const size_t over_size = mapped_size + thp_align;
        void *raw =
            mmap(NULL, over_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

        if (raw != MAP_FAILED) {
            const uintptr_t align_mask = (uintptr_t)(thp_align - 1u);
            const uintptr_t aligned_addr = ((uintptr_t)raw + align_mask) & ~align_mask;
            const size_t prefix = (size_t)(aligned_addr - (uintptr_t)raw);
            const size_t suffix = over_size - prefix - mapped_size;

            if (prefix > 0u) {
                (void)munmap(raw, prefix);
            }
            if (suffix > 0u) {
                (void)munmap((void *)(aligned_addr + (uintptr_t)mapped_size), suffix);
            }
            base = (void *)aligned_addr;
        }
    }

    if (base == NULL) {
        base = mmap(NULL, mapped_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (base == MAP_FAILED) {
            mapped_size = 0u;
            base = malloc(size);
            if (base == NULL) {
                goto cleanup;
            }
        }
    }

    mem = malloc(sizeof(*mem));
    if (mem == NULL) {
        goto cleanup;
    }

    mem->base = base;
    mem->mapped_size = mapped_size;
    mem->size = size;
    mem->thp_active = false;

    if (mapped_size > 0u) {
        mem->thp_active = pal_linux_apply_thp(base, mapped_size, flags);
    }

    return mem;

cleanup:
    if (mapped_size > 0u) {
        (void)munmap(base, mapped_size);
    } else {
        free(base);
    }
    return NULL;
}

/* --------------------------------------------------------- swap-in probe */

static bool pal_linux_is_space(char ch)
{
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f';
}

/*
 * Extract the Size and Used columns from one /proc/swaps row. The first two
 * columns are the filename and type, so only fields 3 and 4 are numeric.
 */
static bool pal_linux_swap_fields(const char *line, uint64_t *size_kib, uint64_t *used_kib)
{
    const char *cursor = line;
    uint32_t field = 0u;
    bool have_size = false;
    bool have_used = false;

    while (*cursor != '\0') {
        char *end = NULL;
        unsigned long long value = 0u;

        while (*cursor != '\0' && pal_linux_is_space(*cursor)) {
            cursor++;
        }
        if (*cursor == '\0') {
            break;
        }

        field++;
        value = strtoull(cursor, &end, 10);
        if (end == cursor) {
            while (*cursor != '\0' && !pal_linux_is_space(*cursor)) {
                cursor++;
            }
            continue;
        }
        if (field == 3u) {
            *size_kib = (uint64_t)value;
            have_size = true;
        } else if (field == 4u) {
            *used_kib = (uint64_t)value;
            have_used = true;
        }
        cursor = end;
    }
    return have_size && have_used;
}

static lb_status_t pal_linux_swap_free_kib(uint64_t *out_free_kib)
{
    FILE *file = fopen("/proc/swaps", "r");
    char line[512];
    uint64_t free_kib = 0u;
    bool saw_entry = false;

    if (file == NULL) {
        return LB_STATUS_UNSUPPORTED;
    }
    if (fgets(line, (int)sizeof(line), file) == NULL) {
        (void)fclose(file);
        return LB_STATUS_UNSUPPORTED;
    }

    while (fgets(line, (int)sizeof(line), file) != NULL) {
        uint64_t size_kib = 0u;
        uint64_t used_kib = 0u;

        if (!pal_linux_swap_fields(line, &size_kib, &used_kib)) {
            continue;
        }
        saw_entry = true;
        if (size_kib > used_kib) {
            const uint64_t delta = size_kib - used_kib;

            if (free_kib > (UINT64_MAX - delta)) {
                free_kib = UINT64_MAX;
            } else {
                free_kib += delta;
            }
        }
    }
    (void)fclose(file);

    if (!saw_entry || free_kib == 0u) {
        return LB_STATUS_UNSUPPORTED;
    }
    *out_free_kib = free_kib;
    return LB_STATUS_OK;
}

static uint64_t pal_linux_xorshift64(uint64_t *state)
{
    uint64_t value = *state;

    value ^= value >> 12u;
    value ^= value << 25u;
    value ^= value >> 27u;
    *state = value;
    return value * UINT64_C(2685821657736338717);
}

static void pal_linux_swap_seed(uint64_t *state, const void *base)
{
    *state = pal_now_ns() ^ (uint64_t)(uintptr_t)base ^ UINT64_C(0x9e3779b97f4a7c15);
    if (*state == 0u) {
        *state = UINT64_C(0x9e3779b97f4a7c15);
    }
}

static void pal_linux_swap_fill(void *base, size_t actual_pages, size_t page_size, uint64_t *state)
{
    uint64_t *words = base;
    const size_t words_per_page = page_size / sizeof(*words);
    const size_t word_count = actual_pages * words_per_page;
    const size_t tail_bytes = page_size % sizeof(uint64_t);
    size_t i = 0u;

    /*
     * Zero pages are not paged out and zram compresses repeated words, so every
     * word and every trailing byte gets a nonzero pseudo-random value.
     */
    for (i = 0u; i < word_count; i++) {
        uint64_t value = pal_linux_xorshift64(state);

        if (value == 0u) {
            value = UINT64_C(0x9e3779b97f4a7c15);
        }
        words[i] = value;
    }

    if (tail_bytes > 0u) {
        unsigned char *bytes = base;
        const size_t tail_offset = words_per_page * sizeof(uint64_t);
        size_t page = 0u;

        for (page = 0u; page < actual_pages; page++) {
            size_t tail = 0u;

            for (tail = 0u; tail < tail_bytes; tail++) {
                const uint64_t value = pal_linux_xorshift64(state);

                bytes[page * page_size + tail_offset + tail] = (unsigned char)(value | 1u);
            }
        }
    }
}

static lb_status_t pal_linux_swap_page_budget(uint64_t swap_free_kib, size_t page_size,
                                              size_t max_pages, size_t *actual_pages,
                                              size_t *base_size)
{
    const uint64_t auto_budget = pal_safe_max_mem_bytes(0u);
    uint64_t limit_pages = 0u;

    if (page_size < 1024u) {
        return LB_STATUS_UNSUPPORTED;
    }

    /* Never use more than 25% of free swap or the automatic memory budget. */
    if (swap_free_kib > (UINT64_MAX / 1024u)) {
        limit_pages = UINT64_MAX / (uint64_t)page_size;
    } else {
        const uint64_t swap_bytes = (swap_free_kib / 4u) * 1024u;

        limit_pages = swap_bytes / (uint64_t)page_size;
    }
    if (limit_pages > (auto_budget / (uint64_t)page_size)) {
        limit_pages = auto_budget / (uint64_t)page_size;
    }
    if ((uint64_t)max_pages < limit_pages) {
        limit_pages = (uint64_t)max_pages;
    }
    if (limit_pages == 0u) {
        return LB_STATUS_UNSUPPORTED;
    }
    if (limit_pages > (uint64_t)(SIZE_MAX / page_size)) {
        return LB_STATUS_UNSUPPORTED;
    }
    *actual_pages = (size_t)limit_pages;
    *base_size = *actual_pages * page_size;
    return LB_STATUS_OK;
}

static void pal_linux_swap_measure_faults(const void *base, const size_t *order,
                                          size_t actual_pages, size_t page_size,
                                          uint64_t *samples_ns, uint64_t *elapsed_ns)
{
    const volatile unsigned char *view = base;
    uint64_t acc = 0u;
    uint64_t total_start = 0u;
    uint64_t total_end = 0u;
    size_t i = 0u;

    total_start = pal_now_ns();
    for (i = 0u; i < actual_pages; i++) {
        const size_t idx = order[i];
        const size_t offset = idx * page_size + ((idx * 64u) % page_size);
        uint64_t start = pal_now_ns();
        uint64_t end = 0u;

        acc += (uint64_t)view[offset];
        end = pal_now_ns();
        samples_ns[i] = (end >= start) ? (end - start) : 0u;
        PAL_KEEP_INT(acc);
    }
    total_end = pal_now_ns();
    *elapsed_ns = (total_end >= total_start) ? (total_end - total_start) : 0u;
}

lb_status_t pal_os_swap_probe(size_t max_pages, uint64_t *samples_ns, size_t capacity,
                              size_t *out_count, pal_os_swap_result_t *out)
{
    const size_t page_size = pal_page_size();
    void *base = MAP_FAILED;
    size_t *order = NULL;
    struct rusage ru_before = {0};
    struct rusage ru_after = {0};
    uint64_t swap_free_kib = 0u;
    uint64_t state = 0u;
    uint64_t elapsed_ns = 0u;
    size_t actual_pages = 0u;
    size_t base_size = 0u;
    size_t i = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    if (out_count != NULL) {
        *out_count = 0u;
    }
    if (out != NULL) {
        out->elapsed_ns = 0u;
        out->pages = 0u;
        out->major_faults = 0u;
        out->minor_faults = 0u;
        out->swap_free_kib = 0u;
    }
    if (max_pages == 0u || samples_ns == NULL || out_count == NULL || out == NULL ||
        capacity < max_pages) {
        return LB_STATUS_INVALID_ARG;
    }

    status = pal_linux_swap_free_kib(&swap_free_kib);
    if (status != LB_STATUS_OK) {
        return status;
    }
    status =
        pal_linux_swap_page_budget(swap_free_kib, page_size, max_pages, &actual_pages, &base_size);
    if (status != LB_STATUS_OK) {
        return status;
    }

    base = mmap(NULL, base_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (base == MAP_FAILED) {
        goto cleanup;
    }
    order = malloc(actual_pages * sizeof(*order));
    if (order == NULL) {
        goto cleanup;
    }

    /* Build an identity order, then shuffle it with a single-cycle Sattolo pass. */
    for (i = 0u; i < actual_pages; i++) {
        order[i] = i;
    }
    pal_linux_swap_seed(&state, base);
    for (i = actual_pages; i > 1u; i--) {
        const size_t target = (size_t)(pal_linux_xorshift64(&state) % (uint64_t)i);
        const size_t saved = order[i - 1u];

        order[i - 1u] = order[target];
        order[target] = saved;
    }

    pal_linux_swap_fill(base, actual_pages, page_size, &state);

    if (madvise(base, base_size, MADV_PAGEOUT) != 0) {
        if (errno == EINVAL || errno == ENOSYS || errno == EPERM) {
            status = LB_STATUS_UNSUPPORTED;
        } else {
            status = LB_STATUS_ERROR;
        }
        goto cleanup;
    }
    if (getrusage(RUSAGE_SELF, &ru_before) != 0) {
        goto cleanup;
    }

    pal_linux_swap_measure_faults(base, order, actual_pages, page_size, samples_ns, &elapsed_ns);

    if (getrusage(RUSAGE_SELF, &ru_after) != 0) {
        goto cleanup;
    }

    out->elapsed_ns = elapsed_ns;
    out->pages = (uint64_t)actual_pages;
    out->major_faults = (ru_after.ru_majflt >= ru_before.ru_majflt)
                            ? (uint64_t)(ru_after.ru_majflt - ru_before.ru_majflt)
                            : 0u;
    out->minor_faults = (ru_after.ru_minflt >= ru_before.ru_minflt)
                            ? (uint64_t)(ru_after.ru_minflt - ru_before.ru_minflt)
                            : 0u;
    out->swap_free_kib = swap_free_kib;
    *out_count = actual_pages;
    status = LB_STATUS_OK;

cleanup:
    free(order);
    if (base != MAP_FAILED) {
        (void)munmap(base, base_size);
    }
    return status;
}

/* -------------------------------------------------------------- NUMA probes */

#define PAL_NUMA_SCAN_CPUS 1024u
#define PAL_NUMA_MASK_MAX_NODES 128u

static void
pal_linux_mark_id_range(bool *present, size_t limit,
                        /* NOLINTNEXTLINE(google-runtime-int): bounds come from strtoul. */
                        unsigned long start,
                        /* NOLINTNEXTLINE(google-runtime-int): bounds come from strtoul. */
                        unsigned long finish)
{
    /* NOLINTNEXTLINE(google-runtime-int): bounds come from strtoul. */
    for (unsigned long id = start; id <= finish; id++) {
        if (id < (unsigned long)limit) {
            present[(size_t)id] = true;
        }
        if (id == ULONG_MAX) {
            break;
        }
    }
}

static bool pal_linux_parse_id_list(const char *path, bool *present, size_t limit)
{
    FILE *file = fopen(path, "r");
    char buf[512] = {0};

    if (file == NULL) {
        return false;
    }
    while (fgets(buf, (int)sizeof(buf), file) != NULL) {
        const char *cursor = buf;

        while (*cursor != '\0') {
            char *end = NULL;
            /* NOLINTNEXTLINE(google-runtime-int): strtoul requires unsigned long. */
            unsigned long start = 0ul;
            /* NOLINTNEXTLINE(google-runtime-int): strtoul requires unsigned long. */
            unsigned long finish = 0ul;

            while (*cursor != '\0' && (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' ||
                                       *cursor == '\r' || *cursor == ',')) {
                cursor++;
            }
            if (*cursor == '\0') {
                break;
            }
            errno = 0;
            start = strtoul(cursor, &end, 10);
            if (end == cursor || errno == ERANGE) {
                break;
            }
            finish = start;
            cursor = end;
            if (*cursor == '-') {
                cursor++;
                errno = 0;
                finish = strtoul(cursor, &end, 10);
                if (end == cursor || errno == ERANGE) {
                    break;
                }
                cursor = end;
            }
            if (finish < start) {
                continue;
            }
            pal_linux_mark_id_range(present, limit, start, finish);
        }
    }
    (void)fclose(file);
    return true;
}

#if !defined(__ANDROID__) &&                                                                       \
    (defined(__NR_mbind) || defined(__NR_set_mempolicy) || defined(__NR_getcpu))
static lb_status_t pal_linux_numa_errno(int err)
{
    if (err == ENOSYS || err == EPERM || err == EACCES || err == EINVAL) {
        return LB_STATUS_UNSUPPORTED;
    }
    return LB_STATUS_ERROR;
}
#endif

#if !defined(__ANDROID__) && (defined(__NR_mbind) || defined(__NR_set_mempolicy))
static bool pal_linux_numa_mask(int32_t node_id,
                                /* NOLINTNEXTLINE(google-runtime-int): Linux kernel ABI. */
                                unsigned long *mask, size_t words,
                                /* NOLINTNEXTLINE(google-runtime-int): Linux kernel ABI. */
                                unsigned long *maxnode)
{
    const size_t bits_per_word = sizeof(mask[0]) * (size_t)CHAR_BIT;
    const size_t word_index = (size_t)node_id / bits_per_word;
    const size_t bit_index = (size_t)node_id % bits_per_word;

    if (node_id < 0 || word_index >= words) {
        return false;
    }
    {
        size_t i = 0u;

        for (i = 0u; i < words; i++) {
            mask[i] = 0ul;
        }
    }
    mask[word_index] = 1ul << bit_index;
    /* NOLINTNEXTLINE(google-runtime-int): Linux kernel ABI. */
    *maxnode = (unsigned long)(words * bits_per_word);
    return true;
}
#endif

static void pal_linux_populate_node_cpus(pal_numa_node_t *node, size_t node_idx,
                                         const int32_t *allowed, size_t allowed_count)
{
    bool cpu_present[PAL_NUMA_SCAN_CPUS] = {false};
    char path[128] = {0};
    size_t i = 0u;

    node->node_id = (int32_t)node_idx;
    node->rep_cpu = -1;
    node->cpu_count = 0u;

    (void)snprintf(path, sizeof(path), "/sys/devices/system/node/node%zu/cpulist", node_idx);
    if (!pal_linux_parse_id_list(path, cpu_present, (size_t)PAL_NUMA_SCAN_CPUS)) {
        return;
    }
    for (i = 0u; i < allowed_count; i++) {
        const int32_t cpu = allowed[i];

        if (cpu >= 0 && (size_t)cpu < (size_t)PAL_NUMA_SCAN_CPUS && cpu_present[(size_t)cpu]) {
            if (node->cpu_count < (size_t)PAL_NUMA_MAX_CPUS_PER_NODE) {
                node->cpus[node->cpu_count] = cpu;
                node->cpu_count++;
            }
        }
    }
}

lb_status_t pal_numa_topology(pal_numa_topo_t *out)
{
    bool node_present[PAL_NUMA_MAX_NODES] = {false};
    int32_t allowed[PAL_NUMA_SCAN_CPUS] = {0};
    size_t allowed_count = 0u;
    size_t node_idx = 0u;

    if (out == NULL) {
        return LB_STATUS_INVALID_ARG;
    }
    *out = (pal_numa_topo_t){0};

    if (pal_cpu_list(allowed, (size_t)PAL_NUMA_SCAN_CPUS, &allowed_count) != LB_STATUS_OK ||
        allowed_count == 0u) {
        return LB_STATUS_ERROR;
    }

    if (!pal_linux_parse_id_list("/sys/devices/system/node/online", node_present,
                                 (size_t)PAL_NUMA_MAX_NODES)) {
        size_t copy = allowed_count;
        size_t i = 0u;

        if (copy > (size_t)PAL_NUMA_MAX_CPUS_PER_NODE) {
            copy = (size_t)PAL_NUMA_MAX_CPUS_PER_NODE;
        }
        out->nodes[0].node_id = 0;
        out->nodes[0].rep_cpu = allowed[0];
        out->nodes[0].cpu_count = copy;
        for (i = 0u; i < copy; i++) {
            out->nodes[0].cpus[i] = allowed[i];
        }
        out->node_count = 1u;
        out->active_nodes = 1u;
        return LB_STATUS_OK;
    }

    for (node_idx = 0u; node_idx < (size_t)PAL_NUMA_MAX_NODES; node_idx++) {
        pal_numa_node_t *node = NULL;

        if (!node_present[node_idx]) {
            continue;
        }
        node = &out->nodes[out->node_count];
        pal_linux_populate_node_cpus(node, node_idx, allowed, allowed_count);
        if (node->cpu_count > 0u) {
            node->rep_cpu = node->cpus[0];
            out->active_nodes++;
        }
        out->node_count++;
    }

    if (out->node_count == 0u) {
        return LB_STATUS_UNSUPPORTED;
    }
    return LB_STATUS_OK;
}

lb_status_t pal_numa_alloc_on_node(size_t size, int32_t node_id, uint32_t flags, pal_mem_t **out)
{
    if (out != NULL) {
        *out = NULL;
    }
    if (out == NULL || size == 0u || node_id < 0) {
        return LB_STATUS_INVALID_ARG;
    }
    if ((uint32_t)node_id >= (uint32_t)PAL_NUMA_MASK_MAX_NODES) {
        return LB_STATUS_UNSUPPORTED;
    }

#if defined(__NR_mbind) && !defined(__ANDROID__)
    {
        pal_mem_t *mem = NULL;
        /* NOLINTNEXTLINE(google-runtime-int): Linux kernel ABI. */
        unsigned long mask[PAL_NUMA_MASK_MAX_NODES / (sizeof(unsigned long) * CHAR_BIT) + 1u];
        /* NOLINTNEXTLINE(google-runtime-int): Linux kernel ABI. */
        unsigned long maxnode = 0ul;
        /* NOLINTNEXTLINE(google-runtime-int): syscall returns long. */
        long rc = 0l;

        if (!pal_linux_numa_mask(node_id, mask, sizeof(mask) / sizeof(mask[0]), &maxnode)) {
            return LB_STATUS_UNSUPPORTED;
        }
        mem = pal_mem_alloc(size, flags);
        if (mem == NULL) {
            return LB_STATUS_NOMEM;
        }
        if (mem->mapped_size == 0u) {
            pal_mem_free(mem);
            return LB_STATUS_UNSUPPORTED;
        }
        rc = syscall(__NR_mbind, mem->base, mem->mapped_size, MPOL_BIND, mask, maxnode,
                     MPOL_MF_STRICT | MPOL_MF_MOVE);
        if (rc != 0l && errno == EINVAL) {
            rc = syscall(__NR_mbind, mem->base, mem->mapped_size, MPOL_BIND, mask, maxnode, 0u);
        }
        if (rc != 0l) {
            const int err = errno;

            pal_mem_free(mem);
            return pal_linux_numa_errno(err);
        }
        *out = mem;
        return LB_STATUS_OK;
    }
#else
    (void)flags;
    return LB_STATUS_UNSUPPORTED;
#endif
}

lb_status_t pal_numa_set_membind(int32_t node_id)
{
    if (node_id < 0) {
        return LB_STATUS_INVALID_ARG;
    }
    if ((uint32_t)node_id >= (uint32_t)PAL_NUMA_MASK_MAX_NODES) {
        return LB_STATUS_UNSUPPORTED;
    }

#if defined(__NR_set_mempolicy) && !defined(__ANDROID__)
    {
        /* NOLINTNEXTLINE(google-runtime-int): Linux kernel ABI. */
        unsigned long mask[PAL_NUMA_MASK_MAX_NODES / (sizeof(unsigned long) * CHAR_BIT) + 1u];
        /* NOLINTNEXTLINE(google-runtime-int): Linux kernel ABI. */
        unsigned long maxnode = 0ul;

        if (!pal_linux_numa_mask(node_id, mask, sizeof(mask) / sizeof(mask[0]), &maxnode)) {
            return LB_STATUS_UNSUPPORTED;
        }
        if (syscall(__NR_set_mempolicy, MPOL_BIND, mask, maxnode) != 0l) {
            return pal_linux_numa_errno(errno);
        }
        return LB_STATUS_OK;
    }
#else
    return LB_STATUS_UNSUPPORTED;
#endif
}

lb_status_t pal_numa_reset_membind(void)
{
#if defined(__NR_set_mempolicy) && !defined(__ANDROID__)
    if (syscall(__NR_set_mempolicy, MPOL_DEFAULT, NULL, 0u) != 0l) {
        return pal_linux_numa_errno(errno);
    }
    return LB_STATUS_OK;
#else
    return LB_STATUS_UNSUPPORTED;
#endif
}

lb_status_t pal_numa_current_node(int32_t *node_out)
{
    if (node_out != NULL) {
        *node_out = -1;
    }
    if (node_out == NULL) {
        return LB_STATUS_INVALID_ARG;
    }

#if defined(__NR_getcpu) && !defined(__ANDROID__)
    {
        unsigned int cpu = 0u;
        unsigned int node = 0u;

        if (syscall(__NR_getcpu, &cpu, &node, NULL) != 0l) {
            return pal_linux_numa_errno(errno);
        }
        *node_out = (int32_t)node;
        return LB_STATUS_OK;
    }
#else
    return LB_STATUS_UNSUPPORTED;
#endif
}

/* --------------------------------------------------------------- IPC probes */

#define PAL_LINUX_FUTEX_WAIT_PRIVATE 128
#define PAL_LINUX_FUTEX_WAKE_PRIVATE 129
#define PAL_LINUX_IPC_PAD_BYTES 128u
#define PAL_LINUX_EVENTFD_MAX_BYTES 65536u

static int pal_linux_futex_wait(uint32_t *addr, uint32_t expected, uint32_t *stop)
{
#if defined(__NR_futex)
    for (;;) {
        const uint32_t cur = pal_atomic_load_u32_acquire(addr);
        long rc = 0l;

        if (cur != expected) {
            return 0;
        }
        if (pal_atomic_load_u32_acquire(stop) != 0u) {
            return 0;
        }
        rc = syscall(__NR_futex, addr, PAL_LINUX_FUTEX_WAIT_PRIVATE, cur, NULL, NULL, 0u);
        if (rc == 0l) {
            continue;
        }
        if (errno == EINTR || errno == EAGAIN) {
            continue;
        }
        if (errno == ENOSYS || errno == EPERM) {
            return -2;
        }
        return -1;
    }
#else
    (void)addr;
    (void)expected;
    (void)stop;
    return -2;
#endif
}

static void pal_linux_futex_wake(uint32_t *addr)
{
#if defined(__NR_futex)
    (void)syscall(__NR_futex, addr, PAL_LINUX_FUTEX_WAKE_PRIVATE, 1u, NULL, NULL, 0u);
#else
    (void)addr;
#endif
}

typedef struct pal_linux_futex_ctx_t {
    uint32_t seq[2];
    uint32_t ready;
    uint32_t stop;
    uint32_t error;
} pal_linux_futex_ctx_t;

static void pal_linux_futex_worker(void *arg)
{
    pal_linux_futex_ctx_t *ctx = arg;
    uint32_t seen_ab = 0u;
    uint32_t seen_ba = 0u;

    if (ctx == NULL) {
        return;
    }
    pal_atomic_store_u32_release(&ctx->ready, 1u);
    for (;;) {
        const int rc = pal_linux_futex_wait(&ctx->seq[0], seen_ab, &ctx->stop);

        /* cppcheck-suppress knownConditionTrueFalse */
        if (rc == -2) {
            ctx->error = 2u;
            break;
        }
        /* cppcheck-suppress knownConditionTrueFalse */
        if (rc < 0) {
            ctx->error = 1u;
            break;
        }
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        seen_ab = pal_atomic_load_u32_acquire(&ctx->seq[0]);
        seen_ba++;
        pal_atomic_store_u32_release(&ctx->seq[1], seen_ba);
        pal_linux_futex_wake(&ctx->seq[1]);
    }

    if (ctx->error != 0u) {
        pal_atomic_store_u32_release(&ctx->stop, 1u);
        pal_atomic_store_u32_release(&ctx->seq[1], pal_atomic_load_u32_acquire(&ctx->seq[1]) + 1u);
        pal_linux_futex_wake(&ctx->seq[1]);
    }
}

lb_status_t pal_platform_ipc_futex_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                             uint64_t *handoffs)
{
#if defined(__NR_futex)
    pal_linux_futex_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint32_t probe = 0u;
    uint32_t seen_ab = 0u;
    uint32_t seen_ba = 0u;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint32_t completed = 0u;
    uint32_t i = 0u;
    lb_status_t status = LB_STATUS_ERROR;

    /*
     * A wait against a value that is already different returns EAGAIN without
     * sleeping, so this safely detects ENOSYS/EPERM before any thread starts.
     */
    if (syscall(__NR_futex, &probe, PAL_LINUX_FUTEX_WAIT_PRIVATE, 1u, NULL, NULL, 0u) != 0l) {
        if (errno == ENOSYS || errno == EPERM) {
            return LB_STATUS_UNSUPPORTED;
        }
        if (errno != EAGAIN && errno != EINTR) {
            return LB_STATUS_ERROR;
        }
    }

    thread = pal_thread_spawn(pal_linux_futex_worker, &ctx, -1, false);
    if (thread == NULL) {
        goto cleanup;
    }
    while (pal_atomic_load_u32_acquire(&ctx.ready) == 0u) {
        /* Wait for the worker to enter its futex wait loop. */
    }

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        int rc = 0;

        seen_ab++;
        pal_atomic_store_u32_release(&ctx.seq[0], seen_ab);
        pal_linux_futex_wake(&ctx.seq[0]);

        rc = pal_linux_futex_wait(&ctx.seq[1], seen_ba, &ctx.stop);
        if (rc != 0) {
            if (rc == -2) {
                ctx.error = 2u;
            } else {
                ctx.error = 1u;
            }
            break;
        }
        if (pal_atomic_load_u32_acquire(&ctx.stop) != 0u) {
            break;
        }
        seen_ba = pal_atomic_load_u32_acquire(&ctx.seq[1]);
        completed++;
    }
    end = pal_now_ns();

    pal_atomic_store_u32_release(&ctx.stop, 1u);
    pal_atomic_store_u32_release(&ctx.seq[0], pal_atomic_load_u32_acquire(&ctx.seq[0]) + 1u);
    pal_atomic_store_u32_release(&ctx.seq[1], pal_atomic_load_u32_acquire(&ctx.seq[1]) + 1u);
    pal_linux_futex_wake(&ctx.seq[0]);
    pal_linux_futex_wake(&ctx.seq[1]);

    if (pal_thread_join(thread) == LB_STATUS_OK) {
        thread = NULL;
    } else {
        goto cleanup;
    }
    if (ctx.error == 2u) {
        status = LB_STATUS_UNSUPPORTED;
        goto cleanup;
    }
    if (ctx.error != 0u || completed == 0u) {
        goto cleanup;
    }

    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    *handoffs = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (thread != NULL) {
        pal_atomic_store_u32_release(&ctx.stop, 1u);
        pal_atomic_store_u32_release(&ctx.seq[0], pal_atomic_load_u32_acquire(&ctx.seq[0]) + 1u);
        pal_atomic_store_u32_release(&ctx.seq[1], pal_atomic_load_u32_acquire(&ctx.seq[1]) + 1u);
        pal_linux_futex_wake(&ctx.seq[0]);
        pal_linux_futex_wake(&ctx.seq[1]);
        (void)pal_thread_join(thread);
    }
    return status;
#else
    (void)round_trips;
    (void)elapsed_ns;
    (void)handoffs;
    return LB_STATUS_UNSUPPORTED;
#endif
}

typedef struct pal_linux_eventfd_shm_t {
    uint32_t seq_ab;
    /* cppcheck-suppress unusedStructMember */
    uint8_t pad_ab[PAL_LINUX_IPC_PAD_BYTES - sizeof(uint32_t)];
    uint32_t seq_ba;
    /* cppcheck-suppress unusedStructMember */
    uint8_t pad_ba[PAL_LINUX_IPC_PAD_BYTES - sizeof(uint32_t)];
    uint8_t data_ab[PAL_LINUX_EVENTFD_MAX_BYTES];
    uint8_t data_ba[PAL_LINUX_EVENTFD_MAX_BYTES];
} pal_linux_eventfd_shm_t;

typedef struct pal_linux_eventfd_ctx_t {
    pal_linux_eventfd_shm_t *shm;
    int request_fd;
    int response_fd;
    size_t bytes;
    uint32_t ready;
    uint32_t stop;
    uint32_t error;
} pal_linux_eventfd_ctx_t;

static bool pal_linux_eventfd_read(int fd, uint64_t *value)
{
    ssize_t count = 0;

    do {
        count = read(fd, value, sizeof(*value));
    } while (count < 0 && errno == EINTR);
    return count == (ssize_t)sizeof(*value);
}

static bool pal_linux_eventfd_write(int fd, uint64_t value)
{
    ssize_t count = 0;

    do {
        count = write(fd, &value, sizeof(value));
    } while (count < 0 && errno == EINTR);
    return count == (ssize_t)sizeof(value);
}

static void pal_linux_eventfd_worker(void *arg)
{
    pal_linux_eventfd_ctx_t *ctx = arg;
    uint64_t value = 0u;

    if (ctx == NULL) {
        return;
    }
    pal_atomic_store_u32_release(&ctx->ready, 1u);
    for (;;) {
        uint32_t seq = 0u;

        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        if (!pal_linux_eventfd_read(ctx->request_fd, &value)) {
            ctx->error = 1u;
            break;
        }
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        (void)pal_atomic_load_u32_acquire(&ctx->shm->seq_ab);
        pal_ipc_touch_buffer(ctx->shm->data_ab, ctx->bytes);
        memcpy(ctx->shm->data_ba, ctx->shm->data_ab, ctx->bytes);
        pal_ipc_touch_buffer(ctx->shm->data_ba, ctx->bytes);
        seq = pal_atomic_load_u32_acquire(&ctx->shm->seq_ba);
        pal_atomic_store_u32_release(&ctx->shm->seq_ba, seq + 1u);
        if (!pal_linux_eventfd_write(ctx->response_fd, 1u)) {
            ctx->error = 1u;
            break;
        }
    }

    if (ctx->error != 0u) {
        pal_atomic_store_u32_release(&ctx->stop, 1u);
        (void)pal_linux_eventfd_write(ctx->response_fd, 1u);
    }
}

#if defined(__NR_eventfd2)
static lb_status_t pal_linux_eventfd_pair_open(int *request_fd, int *response_fd)
{
    int fds[2] = {-1, -1};
    size_t i = 0u;

    for (i = 0u; i < 2u; i++) {
        const long fd = syscall(__NR_eventfd2, 0u, 0u);

        if (fd < 0l) {
            const int err = errno;

            if (fds[0] >= 0) {
                (void)close(fds[0]);
            }
            if (err == ENOSYS || err == EPERM) {
                return LB_STATUS_UNSUPPORTED;
            }
            return LB_STATUS_ERROR;
        }
        fds[i] = (int)fd;
    }
    *request_fd = fds[0];
    *response_fd = fds[1];
    return LB_STATUS_OK;
}

static void pal_linux_eventfd_pair_close(int *request_fd, int *response_fd)
{
    if (*response_fd >= 0) {
        (void)close(*response_fd);
        *response_fd = -1;
    }
    if (*request_fd >= 0) {
        (void)close(*request_fd);
        *request_fd = -1;
    }
}

static uint32_t pal_linux_eventfd_round_trips(pal_linux_eventfd_ctx_t *ctx, const uint8_t *main_buf,
                                              uint32_t round_trips, uint64_t *elapsed_ns)
{
    pal_linux_eventfd_shm_t *shm = ctx->shm;
    uint64_t start = 0u;
    uint64_t end = 0u;
    uint64_t value = 0u;
    uint32_t completed = 0u;
    uint32_t i = 0u;
    uint32_t seq_ab = 0u;

    start = pal_now_ns();
    for (i = 0u; i < round_trips; i++) {
        memcpy(shm->data_ab, main_buf, ctx->bytes);
        pal_ipc_touch_buffer(shm->data_ab, ctx->bytes);
        seq_ab++;
        pal_atomic_store_u32_release(&shm->seq_ab, seq_ab);
        if (!pal_linux_eventfd_write(ctx->request_fd, 1u)) {
            break;
        }
        if (!pal_linux_eventfd_read(ctx->response_fd, &value)) {
            break;
        }
        if (pal_atomic_load_u32_acquire(&ctx->stop) != 0u) {
            break;
        }
        (void)pal_atomic_load_u32_acquire(&shm->seq_ba);
        pal_ipc_touch_buffer(shm->data_ba, ctx->bytes);
        completed++;
    }
    end = pal_now_ns();
    *elapsed_ns = (end >= start) ? (end - start) : 0u;
    return completed;
}
#endif

lb_status_t pal_platform_ipc_eventfd_msg(uint32_t round_trips, size_t bytes, uint64_t *elapsed_ns,
                                         uint64_t *messages)
{
#if defined(__NR_eventfd2)
    const size_t mapping_size = sizeof(pal_linux_eventfd_shm_t);
    const size_t page = pal_page_size();
    pal_linux_eventfd_shm_t *shm = MAP_FAILED;
    pal_linux_eventfd_ctx_t ctx = {0};
    pal_thread_t *thread = NULL;
    uint8_t *main_buf = NULL;
    uint64_t elapsed = 0u;
    uint32_t completed = 0u;
    size_t prefault = 0u;
    int request_fd = -1;
    int response_fd = -1;
    lb_status_t status = LB_STATUS_ERROR;

    if (bytes == 0u || bytes > (size_t)PAL_LINUX_EVENTFD_MAX_BYTES) {
        return LB_STATUS_INVALID_ARG;
    }

    shm = mmap(NULL, mapping_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shm == MAP_FAILED) {
        goto cleanup;
    }
    if (page > 0u) {
        for (prefault = 0u; prefault < mapping_size; prefault += page) {
            ((volatile uint8_t *)shm)[prefault] = 0u;
        }
    }

    status = pal_linux_eventfd_pair_open(&request_fd, &response_fd);
    if (status != LB_STATUS_OK) {
        goto cleanup;
    }

    main_buf = malloc(bytes);
    if (main_buf == NULL) {
        status = LB_STATUS_NOMEM;
        goto cleanup;
    }
    memset(main_buf, 0x3c, bytes);

    ctx.shm = shm;
    ctx.request_fd = request_fd;
    ctx.response_fd = response_fd;
    ctx.bytes = bytes;

    thread = pal_thread_spawn(pal_linux_eventfd_worker, &ctx, -1, false);
    if (thread == NULL) {
        status = LB_STATUS_ERROR;
        goto cleanup;
    }
    while (pal_atomic_load_u32_acquire(&ctx.ready) == 0u) {
        /* Wait for the worker to enter its eventfd loop. */
    }

    completed = pal_linux_eventfd_round_trips(&ctx, main_buf, round_trips, &elapsed);

    pal_atomic_store_u32_release(&ctx.stop, 1u);
    (void)pal_linux_eventfd_write(request_fd, 1u);
    (void)pal_linux_eventfd_write(response_fd, 1u);

    if (pal_thread_join(thread) == LB_STATUS_OK) {
        thread = NULL;
    } else {
        goto cleanup;
    }
    if (ctx.error != 0u || completed == 0u) {
        goto cleanup;
    }

    *elapsed_ns = elapsed;
    *messages = (uint64_t)completed * 2u;
    status = LB_STATUS_OK;

cleanup:
    if (thread != NULL) {
        pal_atomic_store_u32_release(&ctx.stop, 1u);
        if (request_fd >= 0) {
            (void)pal_linux_eventfd_write(request_fd, 1u);
        }
        if (response_fd >= 0) {
            (void)pal_linux_eventfd_write(response_fd, 1u);
        }
        (void)pal_thread_join(thread);
    }
    pal_linux_eventfd_pair_close(&request_fd, &response_fd);
    free(main_buf);
    if (shm != MAP_FAILED) {
        (void)munmap(shm, mapping_size);
    }
    return status;
#else
    (void)round_trips;
    (void)bytes;
    (void)elapsed_ns;
    (void)messages;
    return LB_STATUS_UNSUPPORTED;
#endif
}

lb_status_t pal_platform_ipc_unfair_uncontended(uint32_t iterations, uint64_t *elapsed_ns,
                                                uint64_t *ops)
{
    (void)iterations;
    if (elapsed_ns != NULL) {
        *elapsed_ns = 0u;
    }
    if (ops != NULL) {
        *ops = 0u;
    }
    return LB_STATUS_UNSUPPORTED;
}

lb_status_t pal_platform_ipc_dispatch_contended(uint32_t round_trips, uint64_t *elapsed_ns,
                                                uint64_t *handoffs)
{
    (void)round_trips;
    if (elapsed_ns != NULL) {
        *elapsed_ns = 0u;
    }
    if (handoffs != NULL) {
        *handoffs = 0u;
    }
    return LB_STATUS_UNSUPPORTED;
}

static bool pal_linux_read_line(const char *path, char *out, size_t capacity)
{
    FILE *file = NULL;
    size_t len = 0u;

    if (out == NULL || capacity == 0u) {
        return false;
    }
    out[0] = '\0';
    file = fopen(path, "r");
    if (file == NULL) {
        return false;
    }
    if (fgets(out, (int)capacity, file) == NULL) {
        (void)fclose(file);
        return false;
    }
    (void)fclose(file);
    len = strlen(out);
    while (len > 0u && (out[len - 1u] == '\n' || out[len - 1u] == '\r')) {
        out[--len] = '\0';
    }
    return len > 0u;
}

static uint64_t pal_linux_parse_cache_size(const char *text)
{
    char *end = NULL;
    unsigned long long value = 0ull;
    uint64_t mult = 1u;

    if (text == NULL || text[0] < '0' || text[0] > '9') {
        return 0u;
    }
    errno = 0;
    value = strtoull(text, &end, 10);
    if (errno == ERANGE || end == text) {
        return 0u;
    }
    if (*end == 'K' || *end == 'k') {
        mult = UINT64_C(1024);
    } else if (*end == 'M' || *end == 'm') {
        mult = UINT64_C(1024) * UINT64_C(1024);
    } else if (*end == 'G' || *end == 'g') {
        mult = UINT64_C(1024) * UINT64_C(1024) * UINT64_C(1024);
    } else if (*end != '\0') {
        return 0u;
    }
    if ((uint64_t)value > (UINT64_MAX / mult)) {
        return 0u;
    }
    return (uint64_t)value * mult;
}

static uint64_t pal_linux_cache_hint(int32_t cpu_id, unsigned int target_level, bool instruction)
{
    const int32_t target_cpu = (cpu_id >= 0) ? cpu_id : 0;
    uint64_t best = 0u;
    size_t idx = 0u;

    for (idx = 0u; idx < 16u; idx++) {
        char path[160] = {0};
        char buf[64] = {0};
        char *end = NULL;
        unsigned long long level = 0ull;

        (void)snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%zu/level",
                       (int)target_cpu, idx);
        if (!pal_linux_read_line(path, buf, sizeof(buf))) {
            if (idx == 0u && target_cpu != 0) {
                return pal_linux_cache_hint(0, target_level, instruction);
            }
            break;
        }
        level = strtoull(buf, &end, 10);
        if (end == buf || level != (unsigned long long)target_level) {
            continue;
        }

        (void)snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%zu/type",
                       (int)target_cpu, idx);
        if (!pal_linux_read_line(path, buf, sizeof(buf))) {
            continue;
        }
        if (instruction) {
            if (strcmp(buf, "Instruction") != 0) {
                continue;
            }
        } else if (strcmp(buf, "Instruction") == 0) {
            continue;
        }

        (void)snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/cache/index%zu/size",
                       (int)target_cpu, idx);
        if (pal_linux_read_line(path, buf, sizeof(buf))) {
            const uint64_t bytes = pal_linux_parse_cache_size(buf);

            if (bytes > best) {
                best = bytes;
            }
        }
    }
    return best;
}

/*
 * The hypervisor CPU flag is the cheapest reliable signal on Linux. DMI strings
 * catch guests whose kernel hides the flag, and /sys/hypervisor/type covers Xen
 * dom0-style environments where /proc/cpuinfo may not advertise it either.
 */
bool pal_is_virtualized(void)
{
    static const char *const DMI_PATHS[] = {
        "/sys/class/dmi/id/product_name",    "/sys/class/dmi/id/sys_vendor",
        "/sys/class/dmi/id/board_vendor",    "/sys/class/dmi/id/bios_vendor",
        "/sys/class/dmi/id/product_version",
    };
    static const char *const DMI_MARKERS[] = {
        "QEMU",
        "KVM",
        "VirtualBox",
        "VMware",
        "Xen",
        "Hyper-V",
        "Parallels",
        "Bochs",
        "OpenStack",
        "Amazon EC2",
        "Google Compute Engine",
    };
    FILE *file = NULL;
    char line[512];
    size_t i = 0u;

    file = fopen("/proc/cpuinfo", "r");
    if (file != NULL) {
        while (fgets(line, (int)sizeof(line), file) != NULL) {
            if (pal_linux_contains(line, "hypervisor")) {
                (void)fclose(file);
                return true;
            }
        }
        (void)fclose(file);
    }

    if (pal_linux_read_line("/sys/hypervisor/type", line, sizeof(line))) {
        return true;
    }

    for (i = 0u; i < (sizeof(DMI_PATHS) / sizeof(DMI_PATHS[0])); i++) {
        size_t marker = 0u;

        if (!pal_linux_read_line(DMI_PATHS[i], line, sizeof(line))) {
            continue;
        }
        for (marker = 0u; marker < (sizeof(DMI_MARKERS) / sizeof(DMI_MARKERS[0])); marker++) {
            if (pal_linux_contains(line, DMI_MARKERS[marker])) {
                return true;
            }
        }
    }
    return false;
}

uint64_t pal_l1i_cache_bytes_hint(int32_t cpu_id)
{
    return pal_linux_cache_hint(cpu_id, 1u, true);
}

uint64_t pal_l2_cache_bytes_hint(int32_t cpu_id)
{
    return pal_linux_cache_hint(cpu_id, 2u, false);
}

uint64_t pal_l3_cache_bytes_hint(int32_t cpu_id)
{
    return pal_linux_cache_hint(cpu_id, 3u, false);
}
