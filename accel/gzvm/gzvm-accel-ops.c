/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GZVM accelerator: AccelClass and AccelOpsClass implementation.
 *
 * Copyright IBM, Corp. 2008
 * Copyright Red Hat, Inc. 2008
 * Copyright (c) 2026 AnyLaySys
 */

#include "qemu/osdep.h"
#include "accel/accel-cpu-ops.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "hw/core/boards.h"
#include "hw/core/cpu.h"
#include "accel/accel-ops.h"
#include "system/cpus.h"
#include "system/gzvm.h"
#include "system/gzvm_int.h"
#include "gzvm-internal.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "ui/input.h"
#include "placement.h"
#include <sched.h>

bool gzvm_allowed;

bool gzvm_event_idx_allowed(void)
{
    static int allowed = -1;

    if (allowed < 0) {
        const char *env = getenv("GZVM_EVENT_IDX");

        allowed = env && (!strcmp(env, "on") || !strcmp(env, "1"));
        gz_report("gzvm: VIRTIO_RING_F_EVENT_IDX=%s", allowed ? "on" : "off");
    }

    return allowed != 0;
}

static int gzvm_init(AccelState *accel, MachineState *ms)
{
    GZVMState *s = GZVM_STATE(current_accel());

    gzvm_ioctl_set_state(s);

    gz_report("Opening /dev/gzvm");
    return gzvm_create_vm();
}

/* Main-loop timer, under the BQL. Do not touch the GZVM_RUN kick protocol. */
static void gzvm_update_placement(void *opaque)
{
    GZVMState *s = opaque;
    CPUState *cpu;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int64_t elapsed = now - s->placement_start_ms;
    int64_t inactive = now - qemu_input_last_event_ms();
    int mode = gzvm_placement(elapsed, inactive);
    int count = 0;
    pid_t tids[8] = { 0 };
    cpu_set_t saved[8];

    if (s->placement_mode != mode) {
        CPU_FOREACH(cpu) {
            if (!cpu->created || cpu->thread_id <= 0 ||
                cpu->cpu_index < 0 || cpu->cpu_index >= 8) {
                goto again;
            }
            if (tids[cpu->cpu_index]) {
                return;
            }
            tids[cpu->cpu_index] = cpu->thread_id;
            count++;
        }
        if (count != 8) {
            goto again;
        }
        for (int i = 0; i < 8; ++i) {
            if (sched_getaffinity(tids[i], sizeof(saved[i]), &saved[i])) {
                gz_report("gzvm: cannot read CPU affinity: %s", strerror(errno));
                return;
            }
        }
        for (count = 0; count < 8; ++count) {
            cpu_set_t mask;
            int core = gzvm_host_cpu(count, mode);

            CPU_ZERO(&mask);
            CPU_SET(core, &mask);
            if (sched_setaffinity(tids[count], sizeof(mask), &mask)) {
                gz_report("gzvm: CPU placement failed: %s", strerror(errno));
                while (count > 0) {
                    --count;
                    if (sched_setaffinity(tids[count], sizeof(mask), &saved[count])) {
                        gz_report("gzvm: affinity rollback failed: %s",
                                  strerror(errno));
                    }
                }
                return;
            }
        }
        s->placement_mode = mode;
        gz_report("gzvm: affinity mode=%d applied=8", mode);
    }
    timer_mod(s->placement_timer, now + gzvm_next_check_ms(elapsed, inactive));
    return;
again:
    timer_mod(s->placement_timer, now + 100);
}

static void gzvm_accel_instance_finalize(Object *obj)
{
    GZVMState *s = GZVM_STATE(obj);
    if (s->placement_timer) {
        timer_free(s->placement_timer);
    }
    gzvm_cleanup_msi_irqfds(s);
    if (s->fd >= 0) {
        close(s->fd);
    }
    if (s->vmfd >= 0) {
        close(s->vmfd);
    }
    g_free(s->slots);
    g_free(s->sorted_ids);
}

static void gzvm_accel_instance_init(Object *obj)
{
    GZVMState *s = GZVM_STATE(obj);
    s->fd = -1;
    s->vmfd = -1;
    s->slots = NULL;
    s->sorted_ids = NULL;
}

/*
 * Keep vCPUs on their initial cores through firmware and PCI enumeration.
 * On MT6991 Windows with four or eight vCPUs can still be in the loader at 15s.
 * Count only running VM time so a paused start cannot consume the window.
 */
typedef struct {
    int count;
    pid_t tids[64];
    cpu_set_t saved[64];
    int target[64];
    unsigned int attempts[64];
    int64_t deadline_ms;
    QEMUTimer *restore_timer;
} GZVMBootPinState;

static GZVMBootPinState gzvm_boot_pin;

static void gzvm_boot_pin_check(void *opaque)
{
    GZVMBootPinState *bp = opaque;
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    bool expired = now >= bp->deadline_ms;
    int restored = 0;

    for (int i = 0; i < bp->count; i++) {
        cpu_set_t current, pin;

        if (bp->target[i] < 0 ||
            sched_getaffinity(bp->tids[i], sizeof(current), &current)) {
            continue;
        }
        CPU_ZERO(&pin);
        CPU_SET(bp->target[i], &pin);
        if (CPU_EQUAL(&current, &pin)) {
            if (expired && !sched_setaffinity(bp->tids[i], sizeof(pin),
                                              &bp->saved[i])) {
                restored++;
            }
        } else if (!CPU_EQUAL(&current, &bp->saved[i])) {
            /* Respect a new cpuset or an explicit placement change. */
            bp->target[i] = -1;
        } else if (!expired && bp->attempts[i] < 4) {
            /* Android may widen the mask when a core is parked. */
            bp->attempts[i]++;
            if (!sched_setaffinity(bp->tids[i], sizeof(pin), &pin)) {
                gz_report("gzvm: reacquired boot affinity for vCPU %d", i);
            }
        }
    }
    if (!expired) {
        timer_mod(bp->restore_timer, MIN(now + 1000, bp->deadline_ms));
        return;
    }
    gz_report("gzvm: boot vCPU affinity restored (%d/%d)", restored, bp->count);
    bp->count = 0;
    if (bp->restore_timer) {
        timer_free(bp->restore_timer);
        bp->restore_timer = NULL;
    }
}

static void gzvm_boot_pin_apply(void *opaque)
{
    GZVMBootPinState *bp = opaque;
    MachineState *ms = MACHINE(qdev_get_machine());
    CPUState *cpu;
    long nproc = sysconf(_SC_NPROCESSORS_ONLN);
    int expected = ms ? (int)ms->smp.cpus : 0;
    int count = 0;

    if (nproc <= 0 || expected <= 0 || expected > 64) {
        return;
    }
    CPU_FOREACH(cpu) {
        if (!cpu->created || cpu->thread_id <= 0 ||
            cpu->cpu_index < 0 || cpu->cpu_index >= 64) {
            timer_mod(bp->restore_timer,
                      qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 20);
            return;
        }
        bp->tids[count] = cpu->thread_id;
        if (sched_getaffinity(cpu->thread_id, sizeof(bp->saved[count]),
                              &bp->saved[count]) != 0) {
            return;
        }
        count++;
    }
    if (count < expected) {
        timer_mod(bp->restore_timer,
                  qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 20);
        return;
    }

    int window_s = gzvm_boot_pin_seconds(count);
    int pinned = 0;
    for (int i = 0; i < count; i++) {
        cpu_set_t mask;
        CPU_ZERO(&mask);
        CPU_SET(i % nproc, &mask);
        bp->target[i] = -1;
        bp->attempts[i] = 0;
        if (CPU_ISSET(i % nproc, &bp->saved[i]) &&
            sched_setaffinity(bp->tids[i], sizeof(mask), &mask) == 0) {
            bp->target[i] = i % nproc;
            pinned++;
        }
    }
    bp->count = count;
    gz_report("gzvm: early-boot vCPU affinity pinned (%d/%d, %ds window)",
              pinned, count, window_s);
    timer_free(bp->restore_timer);
    bp->restore_timer = timer_new_ms(QEMU_CLOCK_VIRTUAL,
                                     gzvm_boot_pin_check, bp);
    int64_t now = qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL);
    bp->deadline_ms = now + window_s * 1000;
    timer_mod(bp->restore_timer, count == 4 || count == 8 ?
              now + 1000 : bp->deadline_ms);
}

/* Publish the per-core CPPC topology only after every vCPU is pinned. */
bool gzvm_pin_cppc_cpus(unsigned count)
{
    GZVMState *s = GZVM_STATE(current_accel());
    cpu_set_t saved[16], pin, current;
    pid_t tids[16] = { 0 };
    unsigned i;

    if (!count || count > ARRAY_SIZE(saved) ||
        g_strcmp0(getenv("GZVM_PHONE_PLACEMENT"), "1") == 0 ||
        g_strcmp0(getenv("GZVM_BOOT_PIN"), "0") == 0) {
        return false;
    }
    for (i = 0; i < count; i++) {
        CPUState *cpu = qemu_get_cpu(i);

        if (!cpu || !cpu->created || cpu->thread_id <= 0 ||
            sched_getaffinity(cpu->thread_id, sizeof(saved[i]), &saved[i]) ||
            !CPU_ISSET(i, &saved[i])) {
            goto rollback;
        }
        CPU_ZERO(&pin);
        CPU_SET(i, &pin);
        if (sched_setaffinity(cpu->thread_id, sizeof(pin), &pin)) {
            goto rollback;
        }
        tids[i] = cpu->thread_id;
        if (sched_getaffinity(tids[i], sizeof(current), &current) ||
            !CPU_EQUAL(&current, &pin)) {
            goto rollback;
        }
    }
    s->cppc_pinned = true;
    return true;

rollback:
    gz_report("gzvm: CPPC cannot pin cpu=%u", i);
    for (i = 0; i < count; i++) {
        if (tids[i] && sched_setaffinity(tids[i], sizeof(pin), &saved[i])) {
            gz_report("gzvm: CPPC rollback failed cpu=%u", i);
        }
    }
    return false;
}

static void gzvm_setup_post(AccelState *accel)
{
    MachineState *ms = MACHINE(qdev_get_machine());
    int r = gzvm_start_vm();
    if (r < 0) {
        gz_report("gzvm: VM start failed");
        exit(EXIT_FAILURE);
    } else if (GZVM_STATE(accel)->cppc_pinned) {
        /* Each sampling thread maintains its own affinity outside the BQL. */
        return;
    } else if (ms->smp.cpus == 8 && ms->smp.max_cpus == 8 &&
               g_strcmp0(getenv("GZVM_PHONE_PLACEMENT"), "1") == 0) {
        GZVMState *s = GZVM_STATE(accel);

        s->placement_start_ms = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        s->placement_mode = -1;
        s->placement_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                          gzvm_update_placement, s);
        gzvm_update_placement(s);
    } else if (g_strcmp0(getenv("GZVM_BOOT_PIN"), "0") != 0) {
        gzvm_boot_pin.count = 0;
        gzvm_boot_pin.restore_timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                                   gzvm_boot_pin_apply,
                                                   &gzvm_boot_pin);
        gzvm_boot_pin_apply(&gzvm_boot_pin);
    }
}

static void gzvm_accel_class_init(ObjectClass *oc, const void *data)
{
    AccelClass *ac = ACCEL_CLASS(oc);
    ac->name = "GZVM";
    ac->init_machine = gzvm_init;
    ac->allowed = &gzvm_allowed;
    ac->setup_post = gzvm_setup_post;
}

static const TypeInfo gzvm_accel_type = {
    .name = TYPE_GZVM_ACCEL,
    .parent = TYPE_ACCEL,
    .instance_init = gzvm_accel_instance_init,
    .instance_finalize = gzvm_accel_instance_finalize,
    .class_init = gzvm_accel_class_init,
    .instance_size = sizeof(GZVMState),
};

static void gzvm_type_init(void)
{
    type_register_static(&gzvm_accel_type);
}

type_init(gzvm_type_init);

static void gzvm_start_vcpu_thread(CPUState *cpu)
{
    char thread_name[VCPU_THREAD_NAME_SIZE];

    gz_report("Creating vCPU %d", cpu->cpu_index);
    if (gzvm_init_vcpu(cpu) < 0) {
        exit(EXIT_FAILURE);
    }

    snprintf(thread_name, VCPU_THREAD_NAME_SIZE, "CPU %d/GZVM",
             cpu->cpu_index);
    qemu_thread_create(cpu->thread, thread_name, gzvm_cpu_thread_fn,
                       cpu, QEMU_THREAD_JOINABLE);
}

static void gzvm_kick_vcpu_thread(CPUState *cpu)
{
    cpus_kick_thread(cpu);
}

static bool gzvm_vcpu_thread_is_idle(CPUState *cpu)
{
    return qatomic_read(&gzvm_vm_stopped);
}

static void gzvm_accel_ops_class_init(ObjectClass *oc, const void *data)
{
    AccelOpsClass *ops = ACCEL_OPS_CLASS(oc);
    ops->create_vcpu_thread = gzvm_start_vcpu_thread;
    ops->handle_interrupt = generic_handle_interrupt;
    ops->kick_vcpu_thread = gzvm_kick_vcpu_thread;
    ops->cpu_thread_is_idle = gzvm_vcpu_thread_is_idle;
    ops->synchronize_post_reset = gzvm_cpu_synchronize_post_reset;
    ops->synchronize_post_init = gzvm_cpu_synchronize_post_init;
}

static const TypeInfo gzvm_accel_ops_type = {
    .name = ACCEL_OPS_NAME("gzvm"),
    .parent = TYPE_ACCEL_OPS,
    .class_init = gzvm_accel_ops_class_init,
    .abstract = true,
};

static void gzvm_accel_ops_register_types(void)
{
    type_register_static(&gzvm_accel_ops_type);
}

type_init(gzvm_accel_ops_register_types);
