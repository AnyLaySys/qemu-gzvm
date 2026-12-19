/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GZVM accelerator: public interface.
 *
 * Copyright (c) 2026 AnyLaySys
 */

#ifndef QEMU_GZVM_H
#define QEMU_GZVM_H

#include "qemu/accel.h"
#include "qemu/event_notifier.h"
#include "qemu/typedefs.h"
#include "qom/object.h"

#define TYPE_GZVM_ACCEL ACCEL_CLASS_NAME("gzvm")
typedef struct GZVMState GZVMState;
DECLARE_INSTANCE_CHECKER(GZVMState, GZVM_STATE,
                         TYPE_GZVM_ACCEL)

extern bool gzvm_allowed;

#ifdef CONFIG_GZVM_AVAILABLE
#define gzvm_enabled() (gzvm_allowed)
#else
#define gzvm_enabled() false
#endif
#define GZVM_MSI_SPI_BASE 48
#define GZVM_VM_RESTART_STATUS 82

bool gzvm_event_idx_allowed(void);

bool gzvm_intx_irqfd_allowed(void);

int gzvm_add_irqfd(EventNotifier *n, EventNotifier *rn, int gsi);
int gzvm_remove_irqfd(EventNotifier *n, int gsi);
void gzvm_gic_register_irq_notifiers(EventNotifier *notifiers,
                                     int count, int base_spi);

int gzvm_arm_set_dtb(uint64_t dtb_start, uint64_t dtb_size);
void gzvm_set_gic_bases(uint64_t dist_base, uint64_t redist_base,
                        uint64_t redist_size);
void gzvm_set_ram_base(uint64_t base);
void gzvm_embedded_cleanup(void);

#endif
