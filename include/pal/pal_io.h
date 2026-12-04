/* SPDX-License-Identifier: GPL-3.0 */
#ifndef PAL_PAL_IO_H
#define PAL_PAL_IO_H

/*
 * Filesystem I/O probes. This header is strict ISO C99 and exposes only flat
 * result structures; every OS-specific call stays in src/platform/.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "types.h"

#define PAL_IO_PATH_MAX 512u
#define PAL_IO_FS_NAME_MAX 64u

/*
 * Directory chosen for the I/O probes. free_bytes is derived from f_bavail
 * (space available to an unprivileged user), and file_bytes is the safe probe
 * file size: min(16 MiB, 10% free), clamped to at least 256 KiB.
 */
typedef struct pal_io_dir_info_t {
    char path[PAL_IO_PATH_MAX];
    char fs_name[PAL_IO_FS_NAME_MAX];
    uint64_t free_bytes;
    uint64_t file_bytes;
    bool is_tmpfs;
    bool can_create;
    bool explicit_dir;
} pal_io_dir_info_t;

/* Result of the direct and cached random-read passes. */
typedef struct pal_io_read_result_t {
    uint64_t file_bytes;
    size_t direct_count;
    size_t cached_count;
    bool direct_supported;
} pal_io_read_result_t;

/*
 * Result of the fsync probe. datasync_count is the number of fdatasync()
 * (Linux) or fcntl(F_FULLFSYNC) (macOS) samples.
 */
typedef struct pal_io_fsync_result_t {
    uint64_t file_bytes;
    size_t fsync_count;
    size_t datasync_count;
    size_t pwrite_count;
    bool datasync_supported;
} pal_io_fsync_result_t;

/*
 * Resolve and validate the probe directory. dir_opt == NULL selects TMPDIR when
 * it is non-empty, otherwise "/tmp". A missing, read-only, or too-small default
 * path returns LB_STATUS_UNSUPPORTED; the same failure for an explicitly
 * supplied directory returns LB_STATUS_IO.
 */
lb_status_t pal_io_probe_dir(const char *dir_opt, pal_io_dir_info_t *out);

/*
 * Create one unique file under the probe directory, fill it with nonzero
 * pseudo-random bytes, run a direct 4 KiB random-read pass first, then a warmed
 * cached 4 KiB random-read pass on the same file. direct_samples_ns and
 * cached_samples_ns must each have room for samples entries. direct_count is
 * zero when O_DIRECT/F_NOCACHE is unavailable.
 */
lb_status_t pal_io_read_probe(const char *dir_opt, uint32_t samples, uint64_t *direct_samples_ns,
                              uint64_t *cached_samples_ns, size_t capacity,
                              pal_io_read_result_t *out);

/*
 * Preallocate and synchronize a file, then time fsync() and fdatasync()
 * (Linux) or fsync() and fcntl(F_FULLFSYNC) (macOS) after rewriting 4 KiB of
 * changing nonzero data per iteration. The pwrite that precedes each sync is
 * timed separately. The probe always tries to collect at least min_samples
 * samples (clamped to 8) and stops at batch_ms or a hard 1.5 s wall-clock
 * limit. fsync_samples_ns and datasync_samples_ns must each hold at least
 * capacity entries; capacity must be at least the effective minimum.
 * pwrite_samples_ns has its own pwrite_capacity because each iteration records
 * up to two writes (one before fsync and one before fdatasync).
 */
lb_status_t pal_io_fsync_probe(const char *dir_opt, uint32_t batch_ms, uint32_t min_samples,
                               uint64_t *fsync_samples_ns, uint64_t *datasync_samples_ns,
                               uint64_t *pwrite_samples_ns, size_t pwrite_capacity, size_t capacity,
                               pal_io_fsync_result_t *out);

#endif /* PAL_PAL_IO_H */
