/* SPDX-License-Identifier: GPL-3.0 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "bench.h"

bool br_rsb_detect_threshold(const uint64_t *depths, const double *ns_per_call, size_t count,
                             size_t *base_index_out, size_t *threshold_index_out)
{
    double base_ns = 0.0;
    size_t base_index = 0u;
    size_t index = 0u;

    if (base_index_out != NULL) {
        *base_index_out = 0u;
    }
    if (threshold_index_out != NULL) {
        *threshold_index_out = 0u;
    }
    if (depths == NULL || ns_per_call == NULL || count < 2u) {
        return false;
    }

    /*
     * The shallow depths carry call-entry overhead that can dwarf the RSB miss
     * on some cores, so the baseline is the cheapest shallow depth rather than
     * a fixed depth == 4 reading.
     */
    base_ns = ns_per_call[0];
    for (index = 0u; index < count; index++) {
        if (depths[index] <= BR_RSB_SMALL_DEPTH && ns_per_call[index] < base_ns) {
            base_ns = ns_per_call[index];
            base_index = index;
        }
    }
    if (base_index_out != NULL) {
        *base_index_out = base_index;
    }
    if (!(base_ns > 0.0)) {
        return false;
    }

    for (index = 0u; index < count; index++) {
        /*
         * A real RSB overflow is persistent: the next depth must stay above the
         * sustain threshold. Only depths above the chosen baseline can overflow
         * the RSB; comparing a shallower depth against a deeper baseline would
         * report a false threshold.
         */
        if (index > base_index && (index + 1u) < count &&
            ns_per_call[index] >= (base_ns * (1.0 + (BR_RSB_JUMP_PCT / 100.0))) &&
            ns_per_call[index + 1u] >= (base_ns * (1.0 + (BR_RSB_SUSTAIN_PCT / 100.0)))) {
            if (threshold_index_out != NULL) {
                *threshold_index_out = index;
            }
            return true;
        }
    }
    return false;
}
