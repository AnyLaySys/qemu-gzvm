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
#include "qemu/option.h"
#include "qemu/config-file.h"
#include "system/gzvm.h"
#include "system/gzvm_report.h"

static int virt_gzvm_check_kbase_gpu(void *opaque, QemuOpts *opts, Error **errp)
{
    bool *has_kbase = opaque;
    const char *driver = qemu_opt_get(opts, "driver");

    if (driver && strncmp(driver, "virtio-gpu-kbase", 16) == 0) {
        *has_kbase = true;
    }
    return 0;
}

void virt_gzvm_init(VirtMachineState *vms)
{
    bool has_kbase = false;
    QemuOptsList *dev_opts;

    if (!gzvm_enabled()) {
        return;
    }

    gzvm_set_ram_base(vms->memmap[VIRT_MEM].base);

    vms->highmem_ecam = false;
    vms->memmap[VIRT_PCIE_ECAM].base = 0x0F000000ULL;

    /* The GZVM ECAM window occupies the default SBSA watchdog frames. */
    vms->memmap[VIRT_GWDT_REFRESH].base = 0x090D0000ULL;
    vms->memmap[VIRT_GWDT_CONTROL].base = 0x090D1000ULL;

    dev_opts = qemu_find_opts_err("device", NULL);
    if (dev_opts) {
        qemu_opts_foreach(dev_opts, virt_gzvm_check_kbase_gpu,
                          &has_kbase, NULL);
    }

    const char *legacy_mmio32 = getenv("GZVM_LEGACY_MMIO32");
    bool use_legacy_mmio32 = !has_kbase && legacy_mmio32 &&
                             (!strcmp(legacy_mmio32, "1") ||
                              !strcmp(legacy_mmio32, "on"));

    if (use_legacy_mmio32) {
        /* Legacy opt-in 16 MiB PCIe MMIO32 window (0x0B000000 + 16 MiB). */
        vms->memmap[VIRT_PCIE_MMIO].base = 0x0B000000ULL;
        vms->memmap[VIRT_PCIE_MMIO].size = 16 * MiB;
        vms->highmem_mmio = false;
        gz_report("gzvm: PCIe MMIO window 0x%" PRIx64 " size 0x%" PRIx64
                  " (legacy32=1)",
                  vms->memmap[VIRT_PCIE_MMIO].base,
                  vms->memmap[VIRT_PCIE_MMIO].size);
    } else {
        /*
         * Verified against MT6991 gz.img (payload 0x03af40-0x03af94): EL2
         * registers 0x00000000..0x3FFD0000 as a contiguous MMIO forwarding
         * window with no conflicts in 0x10000000..0x3E000000 (736 MiB).
         * Unify default MMIO32 across kbase, VirGL, ramfb, and Windows guests.
         */
        vms->memmap[VIRT_PCIE_MMIO].base = 0x10000000ULL;
        vms->memmap[VIRT_PCIE_MMIO].size = 0x2E000000ULL;
        if (has_kbase) {
            const char *mmio64_env = getenv("GZVM_MMIO64_BASE");
            if (!mmio64_env || strcmp(mmio64_env, "0") != 0) {
                MachineState *ms = MACHINE(vms);
                hwaddr ram_top = vms->memmap[VIRT_MEM].base + ms->ram_size;
                hwaddr high_base = mmio64_env
                    ? strtoull(mmio64_env, NULL, 0)
                    : MAX(0x400000000ULL, ROUND_UP(ram_top, 4 * GiB));
                hwaddr high_size = 4 * GiB;
                vms->memmap[VIRT_HIGH_PCIE_MMIO].base = high_base;
                vms->memmap[VIRT_HIGH_PCIE_MMIO].size = high_size;
                vms->highmem_mmio = true;
                if (vms->highest_gpa < high_base + high_size - 1) {
                    vms->highest_gpa = high_base + high_size - 1;
                }
                gz_report("gzvm: PCIe MMIO32 0x%" PRIx64 "+0x%" PRIx64
                          " MMIO64 0x%" PRIx64 "+0x%" PRIx64 " (kbase=1)",
                          vms->memmap[VIRT_PCIE_MMIO].base,
                          vms->memmap[VIRT_PCIE_MMIO].size,
                          high_base, high_size);
            } else {
                vms->highmem_mmio = false;
                gz_report("gzvm: PCIe MMIO32 0x%" PRIx64 "+0x%" PRIx64
                          " (kbase=1)",
                          vms->memmap[VIRT_PCIE_MMIO].base,
                          vms->memmap[VIRT_PCIE_MMIO].size);
            }
        } else {
            vms->highmem_mmio = false;
            gz_report("gzvm: PCIe MMIO32 0x%" PRIx64 "+0x%" PRIx64
                      " (kbase=0)",
                      vms->memmap[VIRT_PCIE_MMIO].base,
                      vms->memmap[VIRT_PCIE_MMIO].size);
        }
    }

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
