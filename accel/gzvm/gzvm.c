/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GZVM accelerator: VM lifecycle and vCPU run loop.
 *
 * Copyright IBM, Corp. 2008
 * Copyright Red Hat, Inc. 2008
 * Copyright (c) 2026 AnyLaySys
 */

#include "qemu/osdep.h"
#include <sched.h>
#include <sys/ioctl.h>
#include "qemu/error-report.h"
#include "qemu/atomic.h"
#include "qemu/cutils.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "system/cpus.h"
#include "system/gzvm.h"
#include "system/gzvm_int.h"
#include "linux-headers/linux/gzvm.h"
#include "exec/cpu-common.h"
#include "system/memory.h"
#include "system/address-spaces.h"
#include "qemu/main-loop.h"
#include "system/runstate.h"
#include "qemu/guest-random.h"
#include "gzvm-internal.h"
#include "trace/trace-accel_gzvm.h"

void gzvm_embedded_cleanup(void)
{
    GZVMState *s;
    CPUState *cpu;
    bool unlock;

    if (!gzvm_allowed || !current_accel())
        return;
    s = GZVM_STATE(current_accel());
    qatomic_set(&gzvm_vm_stopped, true);
    unlock = !bql_locked();
    if (unlock) bql_lock();
    CPU_FOREACH(cpu) {
        if (cpu->created)
            cpu_remove_sync(cpu);
    }
    if (s->slots)
        gzvm_cleanup_mem_state();
    gzvm_cleanup_msi_irqfds(s);
    if (s->vmfd >= 0) {
        close(s->vmfd);
        s->vmfd = -1;
    }
    if (s->fd >= 0) {
        close(s->fd);
        s->fd = -1;
    }
    if (unlock) bql_unlock();
}

int gzvm_init_vcpu(CPUState *cpu)
{
    struct GZVCPUState *vcpu = g_new0(struct GZVCPUState, 1);
    int ret;

    ret = gzvm_vm_ioctl(GZVM_CREATE_VCPU, (void *)(uintptr_t)cpu->cpu_index);
    if (ret < 0) {
        g_free(vcpu);
        gz_report("gzvm: GZVM_CREATE_VCPU failed: %s (errno=%d)",
                     strerror(errno), errno);
        return ret;
    }

    vcpu->fd = ret;
    vcpu->run = g_new0(struct gzvm_vcpu_run, 1);
    qatomic_set(&cpu->accel, (AccelCPUState *)vcpu);
    return 0;
}

void gzvm_set_freq_callback(CPUState *cpu, GzvmFreqCallback *cb, void *opaque)
{
    GZVCPU(cpu)->freq_opaque = opaque;
    GZVCPU(cpu)->freq_cb = cb;
}

/* Only the owning vCPU thread touches the cache, outside the BQL. */
static unsigned gzvm_read_khz(struct GZVCPUState *vcpu, int host)
{
    char path[96], buf[32];
    const char *end;
    unsigned khz;
    ssize_t len;
    int fd;

    if (host < 0) {
        return 0;
    }
    fd = host < ARRAY_SIZE(vcpu->freq_fd) ? vcpu->freq_fd[host] - 1 : -1;
    if (fd < 0) {
        snprintf(path, sizeof(path),
                 "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", host);
        fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) {
            return 0;
        }
    }
    len = pread(fd, buf, sizeof(buf) - 1, 0);
    if (len <= 0 || host >= ARRAY_SIZE(vcpu->freq_fd)) {
        close(fd);
        fd = -1;
    }
    if (host < ARRAY_SIZE(vcpu->freq_fd)) {
        vcpu->freq_fd[host] = fd + 1;
    }
    if (len <= 0 || sched_getcpu() != host) {
        return 0;
    }
    buf[len] = 0;
    if (qemu_strtoui(buf, &end, 10, &khz) || (*end && *end != '\n') ||
        khz > 10000000) {
        return 0;
    }
    return khz;
}

/* MTK can temporarily park an online core, widening a pinned task's mask.
 * Do not fight the scheduler while parked. Only consult sysfs on drift. */
static bool gzvm_core_paused(unsigned id)
{
    char buf[64];
    unsigned long mask;
    int fd = open("/sys/devices/system/cpu/sched_ctl/sched_core_pause_info",
                  O_RDONLY | O_CLOEXEC);
    ssize_t n;

    if (fd < 0) {
        return false;
    }
    n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) {
        return false;
    }
    buf[n] = 0;
    return sscanf(buf, "cpu_pause_mask=%lx", &mask) == 1 &&
           (mask & (1UL << id));
}

static int gzvm_sample_cpu(unsigned id, struct GZVCPUState *vcpu, int64_t now)
{
    cpu_set_t current, pin;
    int host = sched_getcpu();

    if (now < vcpu->next_pin_check) {
        return host;
    }
    CPU_ZERO(&pin);
    CPU_SET(id, &pin);
    if (sched_getaffinity(0, sizeof(current), &current) ||
        CPU_EQUAL(&pin, &current) || !CPU_ISSET(id, &current)) {
        return host;
    }
    if (gzvm_core_paused(id)) {
        return host;
    }
    if (sched_setaffinity(0, sizeof(pin), &pin) ||
        sched_getaffinity(0, sizeof(current), &current) ||
        !CPU_EQUAL(&pin, &current)) {
        vcpu->next_pin_check = now + 250 * SCALE_MS;
        return sched_getcpu();
    }
    gz_report("gzvm: CPPC repin cpu=%u verified", id);
    return sched_getcpu();
}

static int gzvm_cpu_exec(CPUState *cpu)
{
    struct GZVCPUState *vcpu = GZVCPU(cpu);
    struct gzvm_vcpu_run *run = vcpu->run;
    GzvmFreqCallback *sample = vcpu->freq_cb;
    void *opaque = vcpu->freq_opaque;
    int host = -1;
    unsigned khz = 0;
    int ret;

    if (qatomic_read(&gzvm_vm_stopped)) {
        qatomic_set(&cpu->halted, 1);
        return EXCP_INTERRUPT;
    }

    /*
     * The MT6991 driver copies run back before testing signal_pending().
     * Preserve the last reply so an interrupted entry cannot replay a
     * completed MMIO read (notably a read-to-clear ISR).
     */
    uint32_t previous_exit = run->exit_reason;
    typeof(run->mmio) previous_mmio = run->mmio;
    run->immediate_exit = 0;
    bql_unlock();
    if (qatomic_load_acquire(&cpu->exit_request)) {
        gzvm_cpu_kick_self();
    }
    if (!cpu->cpu_index) {
        gz_report_once("vCPU 0 entering GZVM_RUN");
    }
    ret = gzvm_vcpu_ioctl(cpu, GZVM_RUN, run);
    int run_errno = ret < 0 ? errno : 0;

    /* Sample the thread returning from RUN, never the MMIO requester. */
    if (sample) {
        int64_t now = get_clock();

        if (now >= vcpu->next_sample) {
            host = gzvm_sample_cpu(cpu->cpu_index, vcpu, now);
            if (host == cpu->cpu_index) {
                khz = gzvm_read_khz(vcpu, host);
            }
            vcpu->next_sample = now +
                (khz || host != cpu->cpu_index ? 10 : 100) * SCALE_MS;
        } else {
            sample = NULL;
        }
    }

    if (!cpu->cpu_index) {
        gz_report_once("vCPU 0 GZVM_RUN returned %d errno=%d immediate_exit=%u",
                       ret, run_errno, run->immediate_exit);
    }
    bql_lock();

    if (sample) {
        sample(opaque, host, khz);
    }
    qatomic_set(&cpu->exit_request, 0);

    if (ret < 0) {
        if (run_errno == EINTR || run_errno == EAGAIN) {
            gzvm_eat_signals(cpu);
            if (run_errno == EINTR && run->exit_reason == GZVM_EXIT_MMIO &&
                run->mmio.size &&
                run->mmio.size <= sizeof(run->mmio.data) &&
                (previous_exit != GZVM_EXIT_MMIO ||
                 previous_mmio.phys_addr != run->mmio.phys_addr ||
                 previous_mmio.size != run->mmio.size ||
                 previous_mmio.reg_nr != run->mmio.reg_nr ||
                 previous_mmio.is_write != run->mmio.is_write ||
                 memcmp(previous_mmio.data, run->mmio.data, run->mmio.size))) {
                uint8_t stale = run->mmio.data[0];
                int result = gzvm_handle_mmio_exit(cpu, run);

                trace_gzvm_interrupted_read(cpu->cpu_index, previous_mmio.phys_addr,
                                            run->mmio.phys_addr, run->mmio.size,
                                            stale, run->mmio.data[0]);
                if (result < 0) {
                    return result;
                }
            }
            return EXCP_INTERRUPT;
        }
        gz_report("gzvm: GZVM_RUN failed: %s (errno=%d)",
                  strerror(run_errno), run_errno);
        return -1;
    }

    if (!cpu->cpu_index) {
        gz_report_once("vCPU 0 first exit reason %u", run->exit_reason);
    }

    trace_gzvm_vcpu_exit(cpu->cpu_index, run->exit_reason);
    switch (run->exit_reason) {
    case GZVM_EXIT_MMIO: {
        gz_report_once("First MMIO GPA=0x%" PRIx64 " write=%u",
                       (uint64_t)run->mmio.phys_addr, run->mmio.is_write);
        uint8_t before = run->mmio.data[0];
        int result = gzvm_handle_mmio_exit(cpu, run);

        if (!run->mmio.is_write && run->mmio.size == 1) {
            trace_gzvm_byte_read(cpu->cpu_index, run->mmio.phys_addr,
                                 run->mmio.reg_nr, before, run->mmio.data[0]);
        }
        return result;
    }
    case GZVM_EXIT_SYSTEM_EVENT:
        return gzvm_handle_system_event(cpu, run);
    case GZVM_EXIT_FAIL_ENTRY:
        return gzvm_handle_fail_entry(cpu, run);
    case GZVM_EXIT_INTERNAL_ERROR:
        return gzvm_handle_internal_error(cpu, run);
    case GZVM_EXIT_IDLE:
        return EXCP_INTERRUPT;
    case GZVM_EXIT_IRQ:
        return EXCP_INTERRUPT;
    case GZVM_EXIT_HYPERCALL:
        gz_report("gzvm: VCPU%u unhandled hypercall fn=0x%" PRIx64,
                    cpu->cpu_index, (uint64_t)run->hypercall.args[0]);
        return EXCP_INTERRUPT;
    case GZVM_EXIT_GZ:
        return EXCP_INTERRUPT;
    case GZVM_EXIT_IPI:
        return EXCP_INTERRUPT;
    case GZVM_EXIT_DEBUG:
        return EXCP_DEBUG;
    case GZVM_EXIT_SHUTDOWN:
        qatomic_set(&gzvm_vm_stopped, true);
        qatomic_set(&cpu->halted, 1);
        if (cpu->cpu_index == 0) {
            qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
            return EXCP_INTERRUPT;
        }
        return EXCP_INTERRUPT;
    case GZVM_EXIT_EXCEPTION:
        gz_report("gzvm: VCPU%u exception: type=%u error_code=0x%x "
                     "fault_gpa=0x%" PRIx64,
                     cpu->cpu_index, run->exception.exception,
                     run->exception.error_code,
                     (uint64_t)run->exception.fault_gpa);
        return -1;
    case 0:
        gz_report_once("gzvm: VCPU%u exit_reason=0 (vCPU may not have run)",
                         cpu->cpu_index);
        return 0;
    default:
        return gzvm_handle_unknown_exit(cpu, run);
    }
}

static void do_gzvm_cpu_synchronize_post_reset(CPUState *cpu,
                                               run_on_cpu_data arg)
{
    int ret = gzvm_arch_put_registers(cpu, 0);
    if (ret) {
        gz_report("gzvm: VCPU%u put_registers failed with %d",
                    cpu->cpu_index, ret);
    }
}

void gzvm_cpu_synchronize_post_reset(CPUState *cpu)
{
    run_on_cpu(cpu, do_gzvm_cpu_synchronize_post_reset, RUN_ON_CPU_NULL);
}

static void do_gzvm_cpu_synchronize_post_init(CPUState *cpu,
                                              run_on_cpu_data arg)
{
    int ret = gzvm_arch_put_registers(cpu, 1);
    if (ret) {
        gz_report("gzvm: VCPU%u put_registers(post_init) failed with %d",
                    cpu->cpu_index, ret);
    }
}

void gzvm_cpu_synchronize_post_init(CPUState *cpu)
{
    run_on_cpu(cpu, do_gzvm_cpu_synchronize_post_init, RUN_ON_CPU_NULL);
}

static void gzvm_cpu_thread_init(CPUState *cpu)
{
    rcu_register_thread();

    bql_lock();
    qemu_thread_get_self(cpu->thread);
    cpu->thread_id = qemu_get_thread_id();
    current_cpu = cpu;

    gzvm_init_cpu_signals();
    gzvm_init_vcpu_sigsegv();

    cpu_thread_signal_created(cpu);
    qemu_guest_random_seed_thread_part2(cpu->random_seed);
}

static void gzvm_cpu_thread_cleanup(CPUState *cpu)
{
    struct GZVCPUState *vcpu = GZVCPU(cpu);

    for (unsigned i = 0; i < ARRAY_SIZE(vcpu->freq_fd); i++) {
        if (vcpu->freq_fd[i]) {
            close(vcpu->freq_fd[i] - 1);
        }
    }
    close(vcpu->fd);
    qatomic_set(&cpu->accel, NULL);
    g_free(vcpu->run);
    g_free(vcpu);
    cpu_thread_signal_destroyed(cpu);
    bql_unlock();
    rcu_unregister_thread();
}

void *gzvm_cpu_thread_fn(void *arg)
{
    CPUState *cpu = arg;
    int ret;

    gzvm_cpu_thread_init(cpu);
    if (!cpu->cpu_index) {
        gz_report("vCPU 0 ready");
    }

    do {
        if (cpu_can_run(cpu)) {
            ret = gzvm_cpu_exec(cpu);
            if (ret == EXCP_DEBUG) {
                cpu_handle_guest_debug(cpu);
            } else if (ret < 0) {
                gz_report("gzvm: VCPU%u run error ret=%d", cpu->cpu_index, ret);
                vm_stop(RUN_STATE_INTERNAL_ERROR);
            }
        }

        qemu_process_cpu_events(cpu);
    } while (!cpu->unplug || cpu_can_run(cpu));

    gzvm_cpu_thread_cleanup(cpu);
    return NULL;
}
