/* SPDX-License-Identifier: LGPL-2.1-or-later */
/*
 * Android arm64: a live block coroutine can move across AioContexts.
 * A bionic sigjmp_buf is not a transferable execution context. Use the
 * bundled freestanding libucontext for both creation and resumption.
 */
#include <libucontext/libucontext.h>
#include "qemu/error-report.h"

typedef struct {
    Coroutine base;
    void *stack;
    size_t stack_size;
    libucontext_ucontext_t uc;
    CoroutineAction action;
} AndroidCoroutine;

/* Match libucontext's aarch64 assembly and the build.sh cross header. */
QEMU_BUILD_BUG_ON(offsetof(libucontext_ucontext_t, uc_mcontext.sp) != 432);

static __thread AndroidCoroutine android_leader;
static __thread Coroutine *android_current;

Coroutine *qemu_coroutine_self(void)
{
    return android_current ? android_current : &android_leader.base;
}

bool qemu_in_coroutine(void)
{
    return android_current && android_current->caller;
}

static void android_coroutine_entry(void)
{
    Coroutine *co = qemu_coroutine_self();

    for (;;) {
        co->entry(co->entry_arg);
        qemu_coroutine_switch(co, co->caller, COROUTINE_TERMINATE);
    }
}

Coroutine *qemu_coroutine_new(void)
{
    AndroidCoroutine *co = g_new0(AndroidCoroutine, 1);

    co->stack_size = COROUTINE_STACK_SIZE;
    co->stack = qemu_alloc_stack(&co->stack_size);
    if (libucontext_getcontext(&co->uc) != 0) {
        error_report("libucontext_getcontext: %s", strerror(errno));
        abort();
    }
    co->uc.uc_stack.ss_sp = co->stack;
    co->uc.uc_stack.ss_size = co->stack_size;
    co->uc.uc_link = NULL;
    libucontext_makecontext(&co->uc, android_coroutine_entry, 0);
    return &co->base;
}

void qemu_coroutine_delete(Coroutine *base)
{
    AndroidCoroutine *co = DO_UPCAST(AndroidCoroutine, base, base);
    qemu_free_stack(co->stack, co->stack_size);
    g_free(co);
}

CoroutineAction __attribute__((noinline))
qemu_coroutine_switch(Coroutine *from, Coroutine *to, CoroutineAction action)
{
    AndroidCoroutine *src = DO_UPCAST(AndroidCoroutine, base, from);
    AndroidCoroutine *dst = DO_UPCAST(AndroidCoroutine, base, to);

    android_current = to;
    dst->action = action;
    /* Android reserves x18 for the current pthread's shadow call stack. */
    asm volatile("mov %0, x18" : "=r"(dst->uc.uc_mcontext.regs[18]));
    if (libucontext_swapcontext(&src->uc, &dst->uc) != 0) {
        error_report("libucontext_swapcontext: %s", strerror(errno));
        abort();
    }
    return src->action;
}
