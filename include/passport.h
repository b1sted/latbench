/* SPDX-License-Identifier: GPL-3.0 */
#ifndef LB_PASSPORT_H
#define LB_PASSPORT_H

#include "types.h"

/*
 * Process-wide passport collector. Probes publish their headline results while
 * the "auto" profile runs, and the renderer reads them back once at the end.
 * The collector is reset before every auto run.
 */
void lb_passport_reset(void);

/* Mutable passport used by probes. Never returns NULL. */
lb_passport_t *lb_passport_mutable(void);

/* Read-only view used by the renderer and tests. Never returns NULL. */
const lb_passport_t *lb_passport_get(void);

/*
 * Set one metric's validity flag. A NULL or empty reason falls back to the
 * canonical status name, so reason is never an empty string.
 */
void lb_passport_set_quality(lb_metric_quality_t *dst, lb_quality_status_t status,
                             const char *reason);

/* Stable lowercase name for a quality status ("ok", "below_l3", ...). */
const char *lb_quality_status_name(lb_quality_status_t status);

#endif /* LB_PASSPORT_H */
