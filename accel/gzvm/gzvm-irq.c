/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GZVM accelerator: ioeventfd and irqfd support.
 *
 * Copyright IBM, Corp. 2008
 * Copyright Red Hat, Inc. 2008
 * Copyright (c) 2026 AnyLaySys
 */

#include "qemu/osdep.h"
#include <sys/ioctl.h>
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "hw/pci/msi.h"
#include "hw/pci/msix.h"
#include "system/memory.h"
#include "qemu/event_notifier.h"
#include "system/gzvm.h"
#include "system/gzvm_int.h"
#include "linux-headers/linux/gzvm.h"
#include "gzvm-internal.h"

#define GZVM_MAX_MSI_ROUTES        256
#define GZVM_MAX_ROUTE_NOTIFIERS   16
#define GZVM_GIC_INTERNAL          32

typedef struct GZVMMSIRoute {
    bool in_use;
    int spi; /* GZVM SPI index (intid - 32), or -1 if unprogrammed */
    int nr_notifiers;
    EventNotifier *notifiers[GZVM_MAX_ROUTE_NOTIFIERS];
    EventNotifier *resamples[GZVM_MAX_ROUTE_NOTIFIERS];
} GZVMMSIRoute;

static GZVMMSIRoute gzvm_msi_routes[GZVM_MAX_MSI_ROUTES];

static int gzvm_msi_msg_to_spi(MSIMessage msg)
{
    AccelState *accel = current_accel();
    GZVMState *s = accel ? GZVM_STATE(accel) : NULL;
    int spi;

    if (!s || !s->msi_vectors || !msg.address) {
        return -1;
    }
    spi = (int)(msg.data & 0x3ff) - GZVM_GIC_INTERNAL;
    if (spi < GZVM_MSI_SPI_BASE ||
        spi >= GZVM_MSI_SPI_BASE + (int)s->msi_vectors) {
        return -1;
    }
    return spi;
}

bool gzvm_msi_via_irqfd_enabled(void)
{
    static int enabled = -1;

    if (!gzvm_enabled()) {
        return false;
    }
    if (enabled < 0) {
        const char *val = getenv("GZVM_MSI_IRQFD");
        enabled = !(val && (!strcmp(val, "off") || !strcmp(val, "0")));
    }
    return enabled != 0;
}

int gzvm_irqchip_add_msi_route(int vector, PCIDevice *dev)
{
    MSIMessage msg = { 0 };

    if (dev) {
        if (msix_enabled(dev)) {
            msg = msix_get_message(dev, vector);
        } else if (msi_enabled(dev)) {
            msg = msi_get_message(dev, vector);
        }
    }

    for (int i = 0; i < GZVM_MAX_MSI_ROUTES; i++) {
        if (!gzvm_msi_routes[i].in_use) {
            memset(&gzvm_msi_routes[i], 0, sizeof(gzvm_msi_routes[i]));
            gzvm_msi_routes[i].in_use = true;
            gzvm_msi_routes[i].spi = gzvm_msi_msg_to_spi(msg);
            return i;
        }
    }
    return -ENOSPC;
}

int gzvm_irqchip_update_msi_route(int virq, MSIMessage msg, PCIDevice *dev)
{
    int new_spi;

    if (virq < 0 || virq >= GZVM_MAX_MSI_ROUTES ||
        !gzvm_msi_routes[virq].in_use) {
        return -EINVAL;
    }

    new_spi = gzvm_msi_msg_to_spi(msg);
    if (new_spi == gzvm_msi_routes[virq].spi) {
        return 0;
    }

    GZVMMSIRoute *rt = &gzvm_msi_routes[virq];
    if (rt->spi >= 0) {
        for (int i = 0; i < rt->nr_notifiers; i++) {
            gzvm_remove_irqfd(rt->notifiers[i], rt->spi);
        }
    }
    rt->spi = new_spi;
    if (new_spi >= 0) {
        for (int i = 0; i < rt->nr_notifiers; i++) {
            bool pending = event_notifier_test_and_clear(rt->notifiers[i]);
            int r = gzvm_add_irqfd(rt->notifiers[i], rt->resamples[i], new_spi);
            if (r < 0) {
                gz_report("gzvm: update MSI irqfd virq=%d spi=%d failed: %s",
                          virq, new_spi, strerror(errno));
                return r;
            }
            if (pending) {
                event_notifier_set(rt->notifiers[i]);
            }
        }
    }
    return 0;
}

void gzvm_irqchip_release_virq(int virq)
{
    if (virq < 0 || virq >= GZVM_MAX_MSI_ROUTES ||
        !gzvm_msi_routes[virq].in_use) {
        return;
    }
    GZVMMSIRoute *rt = &gzvm_msi_routes[virq];
    if (rt->spi >= 0) {
        for (int i = 0; i < rt->nr_notifiers; i++) {
            gzvm_remove_irqfd(rt->notifiers[i], rt->spi);
        }
    }
    memset(rt, 0, sizeof(*rt));
    rt->spi = -1;
}

int gzvm_irqchip_add_irqfd_notifier_gsi(EventNotifier *n, EventNotifier *rn,
                                        int virq)
{
    if (virq < 0 || virq >= GZVM_MAX_MSI_ROUTES ||
        !gzvm_msi_routes[virq].in_use) {
        return -EINVAL;
    }
    GZVMMSIRoute *rt = &gzvm_msi_routes[virq];
    for (int i = 0; i < rt->nr_notifiers; i++) {
        if (rt->notifiers[i] == n) {
            return 0;
        }
    }
    if (rt->nr_notifiers >= GZVM_MAX_ROUTE_NOTIFIERS) {
        return -ENOSPC;
    }
    if (rt->spi >= 0) {
        /* MTK gzvm_irqfd_assign() ignores vfs_poll() return value, so any
         * eventfd already signaled before assign would be lost forever. */
        bool pending = event_notifier_test_and_clear(n);
        int r = gzvm_add_irqfd(n, rn, rt->spi);
        if (r < 0) {
            gz_report("gzvm: add MSI irqfd virq=%d spi=%d failed: %s",
                      virq, rt->spi, strerror(errno));
            return r;
        }
        if (pending) {
            event_notifier_set(n);
        }
    }
    rt->notifiers[rt->nr_notifiers] = n;
    rt->resamples[rt->nr_notifiers] = rn;
    rt->nr_notifiers++;
    return 0;
}

int gzvm_irqchip_remove_irqfd_notifier_gsi(EventNotifier *n, int virq)
{
    if (virq < 0 || virq >= GZVM_MAX_MSI_ROUTES ||
        !gzvm_msi_routes[virq].in_use) {
        return -EINVAL;
    }
    GZVMMSIRoute *rt = &gzvm_msi_routes[virq];
    for (int i = 0; i < rt->nr_notifiers; i++) {
        if (rt->notifiers[i] == n) {
            int ret = (rt->spi >= 0) ? gzvm_remove_irqfd(n, rt->spi) : 0;
            rt->nr_notifiers--;
            rt->notifiers[i] = rt->notifiers[rt->nr_notifiers];
            rt->resamples[i] = rt->resamples[rt->nr_notifiers];
            return ret;
        }
    }
    return 0;
}

static int
gzvm_set_ioeventfd_mmio(int fd, hwaddr addr, uint32_t size, uint64_t data,
                         bool datamatch, bool assign)
{
    int ret;
    struct gzvm_ioeventfd io;

    memset(&io, 0, sizeof(io));
    io.fd = fd;
    io.datamatch = datamatch ? data : 0;
    io.len = size;
    io.addr = addr;
    io.flags = datamatch ? GZVM_IOEVENTFD_FLAG_DATAMATCH : 0;
    if (!assign) {
        io.flags |= GZVM_IOEVENTFD_FLAG_DEASSIGN;
    }

    ret = gzvm_vm_ioctl(GZVM_IOEVENTFD, &io);
    return ret;
}

static void
gzvm_mem_ioeventfd_add(MemoryListener *listener, MemoryRegionSection *section,
                        bool match_data, uint64_t data, EventNotifier *e)
{
    int fd = event_notifier_get_fd(e);
    int r;

    r = gzvm_set_ioeventfd_mmio(fd, section->offset_within_address_space,
                                 int128_get64(section->size), data,
                                 match_data, true);
    if (r < 0 && errno == EEXIST) {
        return;
    }
    if (r < 0) {
        gz_report("gzvm: ioeventfd_add failed addr=0x%" PRIx64 ": %s",
                     (uint64_t)section->offset_within_address_space,
                     strerror(errno));
    }
}

static void
gzvm_mem_ioeventfd_del(MemoryListener *listener, MemoryRegionSection *section,
                        bool match_data, uint64_t data, EventNotifier *e)
{
    int fd = event_notifier_get_fd(e);
    int r;

    r = gzvm_set_ioeventfd_mmio(fd, section->offset_within_address_space,
                                 int128_get64(section->size), data,
                                 match_data, false);
    if (r < 0 && errno != ENOENT) {
        gz_report("gzvm: ioeventfd_del failed addr=0x%" PRIx64 ": %s",
                     (uint64_t)section->offset_within_address_space,
                     strerror(errno));
    }
}

bool gzvm_intx_irqfd_allowed(void)
{
    static int allowed = -1;

    if (allowed < 0) {
        const char *val = getenv("GZVM_INTX_IRQFD");

        allowed = !(val && (!strcmp(val, "off") || !strcmp(val, "0")));
    }

    return allowed;
}

int gzvm_add_irqfd(EventNotifier *n, EventNotifier *rn, int gsi)
{
    struct gzvm_irqfd irqfd = {
        .fd = event_notifier_get_fd(n),
        .gsi = gsi,
        .flags = 0,
    };

    if (rn) {
        irqfd.flags |= GZVM_IRQFD_FLAG_RESAMPLE;
        irqfd.resamplefd = event_notifier_get_fd(rn);
    }

    return gzvm_vm_ioctl(GZVM_IRQFD, &irqfd);
}

int gzvm_remove_irqfd(EventNotifier *n, int gsi)
{
    struct gzvm_irqfd irqfd = {
        .fd = event_notifier_get_fd(n),
        .gsi = gsi,
        .flags = GZVM_IRQFD_FLAG_DEASSIGN,
    };

    return gzvm_vm_ioctl(GZVM_IRQFD, &irqfd);
}

void gzvm_cleanup_msi_irqfds(GZVMState *s)
{
    for (int i = 0; i < GZVM_MAX_MSI_ROUTES; i++) {
        GZVMMSIRoute *rt = &gzvm_msi_routes[i];
        if (rt->in_use) {
            if (s->vmfd >= 0 && rt->spi >= 0) {
                for (int j = 0; j < rt->nr_notifiers; j++) {
                    gzvm_remove_irqfd(rt->notifiers[j], rt->spi);
                }
            }
            memset(rt, 0, sizeof(*rt));
            rt->spi = -1;
        }
    }
    if (!s->msi_notifiers) {
        return;
    }

    for (uint32_t i = 0; i < s->msi_vectors; i++) {
        EventNotifier *n = &s->msi_notifiers[i];
        unsigned spi = GZVM_MSI_SPI_BASE + i;

        if (!event_notifier_initialized(n)) {
            continue;
        }
        if (s->vmfd >= 0 && gzvm_remove_irqfd(n, spi) < 0) {
            gz_report("gzvm: deassign MSI SPI %u failed: %s",
                      spi, strerror(errno));
        }
        event_notifier_cleanup(n);
    }
    g_clear_pointer(&s->msi_notifiers, g_free);
}

MemoryListener gzvm_ioeventfd_listener = {
    .name = "gzvm-ioeventfd",
    .eventfd_add = gzvm_mem_ioeventfd_add,
    .eventfd_del = gzvm_mem_ioeventfd_del,
    .priority = MEMORY_LISTENER_PRIORITY_ACCEL,
};

static int
gzvm_set_ioeventfd_pio(int fd, uint16_t addr, uint32_t size, uint64_t data,
                       bool datamatch, bool assign)
{
    struct gzvm_ioeventfd io;

    memset(&io, 0, sizeof(io));
    io.fd = fd;
    io.datamatch = datamatch ? data : 0;
    io.len = size;
    io.addr = addr;
    io.flags = GZVM_IOEVENTFD_FLAG_PIO;
    if (datamatch) io.flags |= GZVM_IOEVENTFD_FLAG_DATAMATCH;
    if (!assign) io.flags |= GZVM_IOEVENTFD_FLAG_DEASSIGN;

    return gzvm_vm_ioctl(GZVM_IOEVENTFD, &io);
}

static void
gzvm_io_ioeventfd_add(MemoryListener *listener, MemoryRegionSection *section,
                      bool match_data, uint64_t data, EventNotifier *e)
{
    int fd = event_notifier_get_fd(e);
    int r;

    r = gzvm_set_ioeventfd_pio(fd, section->offset_within_address_space,
                               int128_get64(section->size), data,
                               match_data, true);
    if (r < 0 && errno == EEXIST) return;
    if (r < 0) {
        gz_report("gzvm: pio ioeventfd_add failed addr=0x%" PRIx64 ": %s",
                     (uint64_t)section->offset_within_address_space,
                     strerror(errno));
    }
}

static void
gzvm_io_ioeventfd_del(MemoryListener *listener, MemoryRegionSection *section,
                      bool match_data, uint64_t data, EventNotifier *e)
{
    int fd = event_notifier_get_fd(e);
    int r;

    r = gzvm_set_ioeventfd_pio(fd, section->offset_within_address_space,
                               int128_get64(section->size), data,
                               match_data, false);
    if (r < 0 && errno != ENOENT) {
        gz_report("gzvm: pio ioeventfd_del failed addr=0x%" PRIx64 ": %s",
                     (uint64_t)section->offset_within_address_space,
                     strerror(errno));
    }
}

MemoryListener gzvm_io_listener = {
    .name = "gzvm-io",
    .eventfd_add = gzvm_io_ioeventfd_add,
    .eventfd_del = gzvm_io_ioeventfd_del,
    .priority = MEMORY_LISTENER_PRIORITY_DEV_BACKEND,
};
