/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ARM virt machine: GZVM hooks.
 *
 * Copyright (c) 2026 AnyLaySys
 */

#ifndef VIRT_GZVM_H
#define VIRT_GZVM_H

#include "hw/arm/virt.h"

void virt_gzvm_init(VirtMachineState *vms);
void virt_gzvm_post_gic(VirtMachineState *vms);
void virt_gzvm_post_dtb(VirtMachineState *vms, hwaddr dtb_start, int dtb_size,
                        AddressSpace *as);
void virt_gzvm_set_bootinfo(VirtMachineState *vms, bool firmware_loaded);

#endif
