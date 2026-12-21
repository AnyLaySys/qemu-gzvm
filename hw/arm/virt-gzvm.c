/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ARM virt machine: GZVM memory map and boot adjustments.
 *
 * Copyright (c) 2013 Linaro Limited
 * Copyright (c) 2026 AnyLaySys
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "hw/arm/virt.h"
#include "hw/arm/virt-gzvm.h"
#include "hw/core/loader.h"
#include "hw/nvram/fw_cfg.h"
#include "qemu/error-report.h"
#include "system/gzvm.h"
#include "system/gzvm_report.h"

void virt_gzvm_init(VirtMachineState *vms)
{
    if (!gzvm_enabled()) {
        return;
    }

    gzvm_set_ram_base(vms->memmap[VIRT_MEM].base);

    vms->highmem_ecam = false;
    vms->memmap[VIRT_PCIE_ECAM].base = 0x0F000000ULL;

    /* The GZVM ECAM window occupies the default SBSA watchdog frames. */
    vms->memmap[VIRT_GWDT_REFRESH].base = 0x090D0000ULL;
    vms->memmap[VIRT_GWDT_CONTROL].base = 0x090D1000ULL;

    vms->memmap[VIRT_PCIE_MMIO].base = 0x0B000000ULL;
    vms->memmap[VIRT_PCIE_MMIO].size = 16 * MiB;

    vms->highmem_mmio = false;

    vms->highmem_redists = false;
}

void virt_gzvm_post_gic(VirtMachineState *vms)
{
    if (!gzvm_enabled()) {
        return;
    }

    gzvm_set_gic_bases(vms->memmap[VIRT_GIC_DIST].base,
                       vms->memmap[VIRT_GIC_REDIST].base,
                       vms->memmap[VIRT_GIC_REDIST].size);
}

void virt_gzvm_post_dtb(VirtMachineState *vms, hwaddr dtb_start, int dtb_size,
                        AddressSpace *as)
{
    void *dtb_data;
    void *dtb_copy;

    if (!gzvm_enabled()) {
        return;
    }

    gzvm_arm_set_dtb(dtb_start, dtb_size);
    dtb_data = rom_ptr_for_as(as, dtb_start, dtb_size);
    if (dtb_data) {
        dtb_copy = g_memdup2(dtb_data, dtb_size);
        if (!dtb_copy) {
            gz_report("GZVM: failed to allocate memory for DTB copy");
            return;
        }
        fw_cfg_add_file(vms->fw_cfg, "etc/fdt", dtb_copy, dtb_size);
    } else {
        gz_report("GZVM: cannot find DTB in ROM -- fw_cfg 'etc/fdt' not added");
    }
}

void virt_gzvm_set_bootinfo(VirtMachineState *vms, bool firmware_loaded)
{
    if (!gzvm_enabled() || !firmware_loaded) {
        return;
    }

    vms->bootinfo.entry = vms->memmap[VIRT_FLASH].base;
    vms->bootinfo.dtb_start = vms->memmap[VIRT_MEM].base;
}
