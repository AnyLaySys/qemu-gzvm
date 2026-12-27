/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Demand-paging fallback for GZVM guest memory.
 *
 * Copyright (c) 2026 AnyLaySys
 *
 * QEMU maps guest RAM with mmap() but the kernel does not back every page with
 * physical memory upfront.  When the GZ hypervisor accesses an unmapped page
 * it cannot satisfy the fault itself and the host process receives SIGBUS.
 *
 * The handler below catches that SIGBUS, checks whether the faulting address
 * falls inside a registered gzvm memory slot, and if so mmap()s a fresh
 * zero page at that address.  The kernel driver's demand-paging path
 * (gzvm_handle_page_fault() -> pin_user_pages()) can then pin the page and
 * map it into the guest's physical address space.
 *
 * Without this layer the kernel driver's pin_user_pages() would fail with
 * -EFAULT because the host VMA has no backing page yet.
 */
#include "qemu/osdep.h"
#include <sys/mman.h>
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "system/gzvm.h"
#include "system/gzvm_int.h"
#include "gzvm-internal.h"

static uintptr_t gzvm_signal_page_size;

#define GZVM_SIGNAL_MAX_REGIONS 64
typedef struct {
    uintptr_t start;
    uintptr_t end;
} GZVMSignalHvaRange;

typedef struct {
    int nr;
    GZVMSignalHvaRange ranges[GZVM_SIGNAL_MAX_REGIONS];
} GZVMSignalTable;

/* Double-buffered region table published atomically so concurrent SIGBUS
 * handlers never observe a partially-cleared table (nr == 0 race). */
static GZVMSignalTable gzvm_signal_tables[2];
static int gzvm_signal_active_table;
static __thread uintptr_t gzvm_last_eexist_page;

void gzvm_signal_update_regions(GZVMState *s)
{
    int cur = qatomic_load_acquire(&gzvm_signal_active_table);
    int next = cur ^ 1;
    GZVMSignalTable *tbl = &gzvm_signal_tables[next];
    int nr = 0;

    for (int i = 0; i < (int)s->nr_active_slots &&
                nr < GZVM_SIGNAL_MAX_REGIONS; i++) {
        gzvm_slot *slot = &s->slots[s->sorted_ids[i]];
        if (slot->mem) {
            tbl->ranges[nr].start = (uintptr_t)slot->mem;
            tbl->ranges[nr].end = (uintptr_t)slot->mem + slot->size;
            nr++;
        }
    }
    tbl->nr = nr;
    qatomic_store_release(&gzvm_signal_active_table, next);
}

static void gzvm_signal_diagnostic(int sig, siginfo_t *si, void *ctx)
{
    ucontext_t *uc = ctx;
    char buf[256];
    int len;

    len = snprintf(buf, sizeof(buf),
                   "Signal: %d (%s)\n"
                   "Faulting address: %p\n"
                   "si_code: %d\n",
                   sig, sig == SIGSEGV ? "SIGSEGV" :
                   sig == SIGBUS ? "SIGBUS" : "?", si->si_addr,
                   si->si_code);
    if (len > 0) {
        ssize_t ignored = write(STDERR_FILENO, buf, len);
        (void)ignored;
    }
    if (uc) {
        len = snprintf(buf, sizeof(buf), "PC: 0x%llx\nLR: 0x%llx\n",
                       (unsigned long long)uc->uc_mcontext.pc,
                       (unsigned long long)uc->uc_mcontext.regs[30]);
        if (len > 0) {
            ssize_t ignored = write(STDERR_FILENO, buf, len);
            (void)ignored;
        }
    }
}

static void gzvm_sigsegv_handler(int sig, siginfo_t *si, void *ctx)
{
    if (sig == SIGBUS && si->si_addr) {
        uintptr_t page_mask = ~(gzvm_signal_page_size - 1);
        uintptr_t page_addr = (uintptr_t)si->si_addr & page_mask;
        int map_flags = MAP_PRIVATE | MAP_ANONYMOUS;
        void *ret;
        bool in_gzvm = false;

        int active = qatomic_load_acquire(&gzvm_signal_active_table);
        const GZVMSignalTable *tbl = &gzvm_signal_tables[active];
        for (int i = 0; i < tbl->nr; i++) {
            if ((uintptr_t)si->si_addr >= tbl->ranges[i].start &&
                (uintptr_t)si->si_addr < tbl->ranges[i].end) {
                in_gzvm = true;
                break;
            }
        }

        if (in_gzvm) {

#ifdef MAP_FIXED_NOREPLACE
            map_flags |= MAP_FIXED_NOREPLACE;
#else
            map_flags |= MAP_FIXED;
#endif
            ret = mmap((void *)page_addr, gzvm_signal_page_size,
                       PROT_READ | PROT_WRITE, map_flags, -1, 0);
            if (ret != MAP_FAILED) {
                gzvm_last_eexist_page = 0;
                return;
            }
#ifdef MAP_FIXED_NOREPLACE

            if (errno == EEXIST) {
                /* Break out if the same backed VMA (e.g. memfd) faults twice
                 * in a row instead of looping forever in SIGBUS. */
                if (gzvm_last_eexist_page != page_addr) {
                    gzvm_last_eexist_page = page_addr;
                    return;
                }
            }
#endif
        }
    }

    gzvm_signal_diagnostic(sig, si, ctx);
    {
        struct sigaction dfl = { .sa_handler = SIG_DFL };
        sigaction(sig, &dfl, NULL);
    }
    raise(sig);
}

void gzvm_install_sigsegv_handler(void)
{
    sigset_t set;

    gzvm_signal_page_size = qemu_real_host_page_size();

#ifndef MAP_FIXED_NOREPLACE
    gz_report("gzvm: MAP_FIXED_NOREPLACE not available (kernel < 4.17), "
                "falling back to MAP_FIXED");
#endif

    sigemptyset(&set);
    sigaddset(&set, SIGBUS);
    sigaddset(&set, SIGSEGV);
    pthread_sigmask(SIG_BLOCK, &set, NULL);
}

void gzvm_init_vcpu_sigsegv(void)
{
    struct sigaction sa;
    sigset_t set;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = gzvm_sigsegv_handler;
    sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigfillset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);

    sigemptyset(&set);
    sigaddset(&set, SIGBUS);
    sigaddset(&set, SIGSEGV);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
}
