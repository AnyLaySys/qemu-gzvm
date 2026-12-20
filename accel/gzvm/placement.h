/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GZVM_PLACEMENT_H
#define GZVM_PLACEMENT_H

/* Explicit eight-core phone profile. All times are monotonic milliseconds. */
enum GzvmPlacement { GZ_BOOT, GZ_ACTIVE, GZ_IDLE };

static inline enum GzvmPlacement gzvm_placement(int64_t elapsed, int64_t inactive)
{
    if (elapsed < 60000) {
        return GZ_BOOT;
    }
    return elapsed >= 170000 && inactive >= 15000 ? GZ_IDLE : GZ_ACTIVE;
}

static inline int gzvm_host_cpu(int id, enum GzvmPlacement mode)
{
    static const int boot[] = { 0, 1, 2, 3, 1, 2, 3, 0 };

    if (id < 0 || id >= 8) {
        return -1;
    }
    if (mode == GZ_BOOT) {
        return boot[id];
    }
    if (mode == GZ_IDLE) {
        return id ? 1 : 4;
    }
    return id;
}
#endif
