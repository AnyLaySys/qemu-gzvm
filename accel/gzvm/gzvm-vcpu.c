/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GZVM accelerator: vCPU signal handling.
 *
 * Copyright (c) 2026 AnyLaySys
 */

#include "qemu/osdep.h"
#include <signal.h>
#include "qemu/atomic.h"
#include "qemu/main-loop.h"
#include "hw/core/cpu.h"
#include "system/gzvm.h"
#include "system/gzvm_int.h"
#include "gzvm-internal.h"

static void gzvm_ipi_signal(int sig)
{
    if (current_cpu) {
        qatomic_set(&GZVCPU(current_cpu)->run->immediate_exit, 1);
    }
}

void gzvm_cpu_kick_self(void)
{
    qatomic_set(&GZVCPU(current_cpu)->run->immediate_exit, 1);
}

void gzvm_init_cpu_signals(void)
{
    struct sigaction sigact;
    sigset_t set;

    /*
     * Do NOT set SA_RESTART on SIG_IPI: MTK gzvm.ko returns -ERESTARTSYS
     * after copying an MMIO exit to userspace if a signal is pending.
     * SA_RESTART causes the kernel to auto-restart GZVM_RUN before QEMU
     * fills run->mmio.data, feeding stale/zero bytes (e.g. bar=0) to the
     * guest. Also mask all async host/ART/Bionic signals on vCPU threads
     * so only SIG_IPI and synchronous fault signals can interrupt GZVM_RUN.
     */
    memset(&sigact, 0, sizeof(sigact));
    sigact.sa_handler = gzvm_ipi_signal;
    sigact.sa_flags = 0;
    sigaction(SIG_IPI, &sigact, NULL);

    sigfillset(&set);
    sigdelset(&set, SIG_IPI);
    sigdelset(&set, SIGBUS);
    sigdelset(&set, SIGSEGV);
    sigdelset(&set, SIGILL);
    sigdelset(&set, SIGFPE);
    sigdelset(&set, SIGABRT);
    sigdelset(&set, SIGTRAP);
    pthread_sigmask(SIG_SETMASK, &set, NULL);
}

void gzvm_eat_signals(CPUState *cpu)
{
    struct timespec ts = { 0, 0 };
    sigset_t waitset, chkset;
    siginfo_t siginfo;

    qatomic_set(&GZVCPU(cpu)->run->immediate_exit, 0);

    sigemptyset(&waitset);
    sigaddset(&waitset, SIG_IPI);
    do {
        if (sigtimedwait(&waitset, &siginfo, &ts) < 0 &&
            errno != EAGAIN && errno != EINTR)
            break;
    } while (sigpending(&chkset) == 0 && sigismember(&chkset, SIG_IPI));
}
