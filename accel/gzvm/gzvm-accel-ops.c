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

bool gzvm_allowed;

bool gzvm_event_idx_allowed(void)
{
    static int allowed = -1;

    if (allowed < 0) {
        const char *env = getenv("GZVM_EVENT_IDX");

        allowed = env && (!strcmp(env, "on") || !strcmp(env, "1"));
        if (allowed) {
            gz_report("gzvm: offering VIRTIO_RING_F_EVENT_IDX; expect hangs "
                        "at -smp 4 and above");
        }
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

static void gzvm_accel_instance_finalize(Object *obj)
{
    GZVMState *s = GZVM_STATE(obj);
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

static void gzvm_setup_post(AccelState *accel)
{
    int r = gzvm_start_vm();
    if (r < 0) {
        gz_report("gzvm: VM start failed");
        exit(EXIT_FAILURE);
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
