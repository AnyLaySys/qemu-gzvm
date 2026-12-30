/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef GZVM_PLACEMENT_H
#define GZVM_PLACEMENT_H

/* Cover Windows loader and PCI enumeration on both phone profiles. */
static inline int gzvm_boot_pin_seconds(int cpus)
{
    return cpus == 4 || cpus == 8 ? 60 : 15;
}

/* Explicit eight-core phone profile. All times are monotonic milliseconds. */
enum GzvmPlacement { GZ_BOOT, GZ_ACTIVE, GZ_IDLE };

static inline enum GzvmPlacement gzvm_placement(int64_t elapsed, int64_t inactive)
{
    if (elapsed < 60000) {
        return GZ_BOOT;
    }
    return elapsed >= 170000 && inactive >= 15000 ? GZ_IDLE : GZ_ACTIVE;
}

/* Input can postpone packing but can only advance a transition when idle. */
static inline int64_t gzvm_next_check_ms(int64_t elapsed, int64_t inactive)
{
    int64_t warmup = 170000 - elapsed;
    int64_t quiet = 15000 - inactive;

    switch (gzvm_placement(elapsed, inactive)) {
    case GZ_BOOT:
        return 60000 - elapsed;
    case GZ_ACTIVE:
        return warmup > quiet ? warmup : quiet;
    default:
        return 100;
    }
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
