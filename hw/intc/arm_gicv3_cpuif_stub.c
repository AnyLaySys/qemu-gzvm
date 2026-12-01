/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GICv3 CPU interface stubs for GZVM.
 *
 * Copyright (c) 2016 Linaro Limited
 * Copyright (c) 2026 AnyLaySys
 */

#include "qemu/osdep.h"
#include "hw/intc/arm_gicv3_common.h"
#include "gicv3_internal.h"

void gicv3_init_cpuif(GICv3State *s)
{
}

void gicv3_cpuif_update(GICv3CPUState *cs)
{
}

void gicv3_cpuif_virt_irq_fiq_update(GICv3CPUState *cs)
{
}
