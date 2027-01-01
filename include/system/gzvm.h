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

bool gzvm_msi_via_irqfd_enabled(void);
int gzvm_irqchip_add_msi_route(int vector, struct PCIDevice *dev);
int gzvm_irqchip_update_msi_route(int virq, struct MSIMessage msg,
                                  struct PCIDevice *dev);
void gzvm_irqchip_release_virq(int virq);
int gzvm_irqchip_add_irqfd_notifier_gsi(EventNotifier *n, EventNotifier *rn,
                                        int virq);
int gzvm_irqchip_remove_irqfd_notifier_gsi(EventNotifier *n, int virq);

int gzvm_arm_set_dtb(uint64_t dtb_start, uint64_t dtb_size);
void gzvm_set_gic_bases(uint64_t dist_base, uint64_t redist_base,
                        uint64_t redist_size);
void gzvm_set_ram_base(uint64_t base);
bool gzvm_pin_cppc_cpus(unsigned count);
/* Register under the BQL. Samples are delivered under the BQL too. */
typedef void GzvmFreqCallback(void *opaque, int host_cpu, unsigned khz);
void gzvm_set_freq_callback(CPUState *cpu, GzvmFreqCallback *cb, void *opaque);
void gzvm_embedded_cleanup(void);

#endif
