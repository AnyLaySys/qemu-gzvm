/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ARM virt machine: GZVM memory map and boot adjustments.
 *
 * Copyright (c) 2013 Linaro Limited
 * Copyright (c) 2026 AnyLaySys
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "system/device_tree.h"
#include "qemu/cutils.h"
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

/* The SSDT advertises one CPU-local counter window and separate control
 * slots for each CPU. Bank selection for counters must not rely on the
 * reported IPA of a migrating vCPU. All MMIO accesses hold the BQL. */
#define CPPC_BASE 0x090e0000
#define CPPC_STRIDE 0x1000

typedef struct GzCppcCpu {
    uint32_t control[5]; /* desired, min, max, limited (RAZ/WI), autonomous */
    uint64_t ref_khz;
    uint64_t paired_delivered;
    bool paired;
    uint64_t repeated;
    uint32_t high[2];
    bool latched[2];
    uint64_t reads[2];
    uint64_t next_log;
    uint64_t last_ns, delivered, remainder;
    uint64_t samples, migrations, missed;
    int host;
    unsigned khz;
    bool logged_control;
} GzCppcCpu;

typedef struct GzCppc {
    MemoryRegion iomem;
    unsigned count;
    GzCppcCpu cpu[16];
} GzCppc;

/* Close each virtual-time interval at the previous rate. Carry fractional
 * ticks across samples and split long intervals to avoid delta * kHz overflow.
 */
static void cppc_advance(GzCppcCpu *cpu, uint64_t ns)
{
    uint64_t delta, scaled;

    if (ns <= cpu->last_ns) {
        return;
    }
    delta = ns - cpu->last_ns;
    scaled = (delta % cpu->ref_khz) * cpu->khz + cpu->remainder;
    cpu->delivered += (delta / cpu->ref_khz) * cpu->khz +
                      scaled / cpu->ref_khz;
    cpu->remainder = scaled % cpu->ref_khz;
    cpu->last_ns = ns;
}

static void cppc_sample(void *opaque, int host, unsigned khz)
{
    GzCppcCpu *cpu = opaque;

    if (host != cpu->host || !khz || khz > cpu->ref_khz) {
        cpu->migrations += host >= 0 && host != cpu->host;
        cpu->missed++;
        return; /* Hold last valid slope, nominal until the first sample. */
    }
    cppc_advance(cpu, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    cpu->samples++;
    cpu->khz = khz;
}

static uint64_t cppc_read(void *opaque, hwaddr addr, unsigned size)
{
    GzCppc *dev = opaque;
    unsigned id = addr / CPPC_STRIDE;
    GzCppcCpu *cpu = &dev->cpu[id];
    unsigned off = addr % CPPC_STRIDE;
    unsigned reg = off / 4;
    uint64_t value;

    if (off >= 0x20 && off < 0x30) {
        unsigned n = (off - 0x20) / 8;
        uint64_t ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

        if ((off & 4) && cpu->latched[n]) {
            cpu->latched[n] = false;
            return cpu->high[n];
        }

        if (!(off & 4) && cpu->reads[n] && cpu->paired == !n) {
            cpu->repeated++;
        }

        /* FxPPM reads Reference then Delivered. Both VM exits must describe
         * one instant even when the host deschedules the reader in between.
         * A split access consumes the snapshot only on its low word. */
        if (n && cpu->paired && !(off & 4)) {
            value = cpu->paired_delivered;
            cpu->paired = false;
        } else {
            cppc_advance(cpu, ns);
            value = n ? cpu->delivered : cpu->last_ns;
            if (off & 4) {
                return value >> 32;
            }
            if (!n) {
                cpu->paired_delivered = cpu->delivered;
                cpu->paired = true;
            }
        }
        cpu->latched[n] = size == 4;
        cpu->high[n] = value >> 32;
        cpu->reads[n]++;
        if (ns >= cpu->next_log || cpu->reads[n] == 1) {
            gz_report("CPPC cpu=%u host=%d khz=%u ref=%" PRIu64
                      " del=%" PRIu64 " samples=%" PRIu64 " moves=%" PRIu64
                      " missed=%" PRIu64 " reads=%" PRIu64 "/%" PRIu64
                      " req=%u min=%u max=%u auto=%u"
                      " repeat=%" PRIu64,
                      id, cpu->host, cpu->khz, cpu->last_ns, cpu->delivered,
                      cpu->samples, cpu->migrations, cpu->missed,
                      cpu->reads[0], cpu->reads[1], cpu->control[0],
                      cpu->control[1], cpu->control[2], cpu->control[4],
                      cpu->repeated);
            cpu->next_log = ns + 5 * NANOSECONDS_PER_SECOND;
        }
        return size == 4 ? (uint32_t)value : value;
    }
    if (reg >= ARRAY_SIZE(cpu->control)) {
        return 0;
    }
    value = cpu->control[reg];
    if (size == 8 && reg + 1 < ARRAY_SIZE(cpu->control)) {
        value |= (uint64_t)cpu->control[reg + 1] << 32;
    }
    return value;
}

static void cppc_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    GzCppc *dev = opaque;
    unsigned id = addr / CPPC_STRIDE;
    GzCppcCpu *cpu = &dev->cpu[id];
    unsigned reg = (addr % CPPC_STRIDE) / 4;

    if (reg >= ARRAY_SIZE(cpu->control) || reg == 3) {
        return;
    }
    if (!cpu->logged_control) {
        gz_report("CPPC cpu=%u write off=%x value=%" PRIx64, id, reg * 4, value);
        cpu->logged_control = true;
    }
    cpu->control[reg] = value;
    if (size == 8 && reg + 1 < ARRAY_SIZE(cpu->control) && reg + 1 != 3) {
        cpu->control[reg + 1] = value >> 32;
    }
}

static const MemoryRegionOps cppc_ops = {
    .read = cppc_read,
    .write = cppc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 8 },
    .impl = { .min_access_size = 4, .max_access_size = 8 },
};

static bool cppc_policy_khz(const char *policy, const char *attr, unsigned *khz)
{
    g_autofree char *path = g_build_filename("/sys/devices/system/cpu/cpufreq",
                                             policy, attr, NULL);
    g_autofree char *text = NULL;

    return g_file_get_contents(path, &text, NULL, NULL) &&
           !qemu_strtoui(g_strstrip(text), NULL, 10, khz) && *khz >= 1000;
}

static void create_gzvm_cppc(VirtMachineState *vms)
{
    unsigned count = MACHINE(vms)->smp.cpus;
    uint32_t cells[16][3];
    g_autofree GzCppc *pending = g_new0(GzCppc, 1);
    GzCppc *dev = pending;

    if (!count || count > ARRAY_SIZE(cells)) {
        return;
    }
    dev->count = count;
    for (unsigned i = 0; i < count; i++) {
        g_autofree char *path = g_strdup_printf(
            "/sys/devices/system/cpu/cpu%u/cpufreq", i);
        g_autofree char *link = g_file_read_link(path, NULL);
        g_autofree char *policy = link ? g_path_get_basename(link) : NULL;
        GzCppcCpu *cpu = &dev->cpu[i];
        unsigned low, high, domain;

        if (!policy || !g_str_has_prefix(policy, "policy") ||
            qemu_strtoui(policy + 6, NULL, 10, &domain) ||
            !cppc_policy_khz(policy, "cpuinfo_min_freq", &low) ||
            !cppc_policy_khz(policy, "cpuinfo_max_freq", &high) || low > high) {
            gz_report("CPPC unavailable: invalid policy cpu=%u", i);
            return;
        }
        cells[i][0] = cpu_to_be32(low);
        cells[i][1] = cpu_to_be32(high);
        cells[i][2] = cpu_to_be32(domain);
        cpu->host = i;
        cpu->ref_khz = cpu->khz = high;
        cpu->control[0] = high;
        gz_report("CPPC cpu=%u domain=%u kHz=%u..%u", i, domain, low, high);
    }
    if (!gzvm_pin_cppc_cpus(count)) {
        return;
    }
    dev = g_steal_pointer(&pending);
    for (unsigned i = 0; i < count; i++) {
        gzvm_set_freq_callback(qemu_get_cpu(i), cppc_sample, &dev->cpu[i]);
    }
    qemu_fdt_setprop(MACHINE(vms)->fdt, "/", "gzvm,cppc-domains-khz",
                     cells, count * sizeof(cells[0]));
    memory_region_init_io(&dev->iomem, OBJECT(vms), &cppc_ops, dev,
                          "gzvm-cppc", count * CPPC_STRIDE);
    memory_region_add_subregion(get_system_memory(), CPPC_BASE, &dev->iomem);
    gz_report("CPPC base=%x cpus=%u source=cpufreq", CPPC_BASE, count);
}

void virt_gzvm_post_gic(VirtMachineState *vms)
{
    if (!gzvm_enabled()) {
        return;
    }

    create_gzvm_cppc(vms);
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
