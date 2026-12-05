/* SPDX-License-Identifier: GPL-3.0 */

#include "passport.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "types.h"

static lb_passport_t g_lb_passport = {0};

void lb_passport_reset(void)
{
    (void)memset(&g_lb_passport, 0, sizeof(g_lb_passport));
}

lb_passport_t *lb_passport_mutable(void)
{
    return &g_lb_passport;
}

const lb_passport_t *lb_passport_get(void)
{
    return &g_lb_passport;
}

void lb_passport_set_quality(lb_metric_quality_t *dst, lb_quality_status_t status,
                             const char *reason)
{
    if (dst == NULL) {
        return;
    }
    dst->status = status;
    if (reason != NULL && reason[0] != '\0') {
        (void)snprintf(dst->reason, sizeof(dst->reason), "%s", reason);
    } else {
        (void)snprintf(dst->reason, sizeof(dst->reason), "%s", lb_quality_status_name(status));
    }
}

const char *lb_quality_status_name(lb_quality_status_t status)
{
    switch (status) {
    case LB_QUALITY_UNSET:
        return "unset";
    case LB_QUALITY_OK:
        return "ok";
    case LB_QUALITY_NOT_DETECTED:
        return "not_detected";
    case LB_QUALITY_ARENA_TOO_SMALL:
        return "arena_too_small";
    case LB_QUALITY_BELOW_L3:
        return "below_l3";
    case LB_QUALITY_NOISY:
        return "noisy";
    case LB_QUALITY_NO_SIGNAL:
        return "no_signal";
    case LB_QUALITY_UNSUPPORTED:
        return "unsupported";
    case LB_QUALITY_SUSPECT:
        return "suspect";
    default:
        return "unknown";
    }
}
