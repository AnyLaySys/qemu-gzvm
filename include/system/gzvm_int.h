/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GZVM accelerator: internal state.
 *
 * Copyright (c) 2026 AnyLaySys
 */

#ifndef GZVM_INT_H
#define GZVM_INT_H

#include "qemu/accel.h"
#include "qemu/typedefs.h"
#include "qemu/thread.h"
#include "qemu/queue.h"
#include "accel/accel-ops.h"
#include "system/gzvm_report.h"
#include "system/gzvm.h"
#include "system/memory.h"
#include "linux-headers/linux/gzvm.h"

typedef struct GZVMMemoryUpdate {
    MemoryRegionSection section;
    QSIMPLEQ_ENTRY(GZVMMemoryUpdate) next;
} GZVMMemoryUpdate;

typedef struct gzvm_slot {
    uint64_t start;
    uint64_t size;
    uint8_t *mem;
    uint32_t id;
    uint32_t flags;
} gzvm_slot;

/* Hardware /dev/gzvm enforces 10 memslots (slots 0..9). */
#define GZVM_MAX_MEM_SLOTS    10

struct GZVMState {
    AccelState parent_obj;
    QEMUTimer *placement_timer;
    int64_t placement_start_ms;
    int placement_mode;
    bool cppc_pinned;
    QemuMutex slots_lock;
    gzvm_slot *slots;
    gint *sorted_ids;
    uint32_t nr_active_slots;
    uint32_t nr_slots_allocated;
    int fd;
    int vmfd;
    uint64_t dtb_start;
    uint64_t dtb_size;
    uint64_t gic_dist_base;
    uint64_t gic_redist_base;
    uint64_t gic_redist_size;
    uint64_t ram_base;
    uint32_t msi_vectors;
    EventNotifier *msi_notifiers;
    QSIMPLEQ_HEAD(, GZVMMemoryUpdate) transaction_add;
    QSIMPLEQ_HEAD(, GZVMMemoryUpdate) transaction_del;
};

struct GZVCPUState {
    int fd;
    struct gzvm_vcpu_run *run;
    GzvmFreqCallback *freq_cb;
    void *freq_opaque;
    int64_t next_sample;
    int64_t next_pin_check;
    int freq_fd[16]; /* fd + 1, zero when unopened */
};

#define GZVCPU(cpu) ((struct GZVCPUState *)(cpu)->accel)

extern bool gzvm_vm_stopped;

int gzvm_create_vm(void);
int gzvm_start_vm(void);
int gzvm_vm_ioctl(int type, void *arg);
int gzvm_vcpu_ioctl(CPUState *cpu, int type, void *arg);
void *gzvm_cpu_thread_fn(void *arg);
int gzvm_arch_put_registers(CPUState *cs, int level);
int gzvm_arch_get_registers(CPUState *cs, int level);
void gzvm_cpu_synchronize_post_reset(CPUState *cpu);
void gzvm_cpu_synchronize_post_init(CPUState *cpu);
gzvm_slot *gzvm_find_slot_by_addr(uint64_t addr);

#endif
