#!/usr/bin/env bash
# Exercise the production callbacks with a fake clock, sync_file and EGL window.
set -eu
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
cat >"$tmp/recovery.c" <<'C'
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <errno.h>
#include <time.h>
#include <linux/sync_file.h>
#define MIN(a, b) ((a) < (b) ? (a) : (b))
static int64_t fake_now, next;
static int status, polls, completed, removed;
struct vkbase_async_fence {
    int fence_fd, ctx_id;
    bool failed;
    int64_t deadline_ms;
    void *timer;
};
static int query(struct sync_file_info *info)
{
    if (!polls++) { errno = EINTR; return -1; }
    if (status == -2) { errno = EBADF; return -1; }
    info->status = status;
    return 0;
}
#define gz_report(...) ((void)0)
#define ioctl(fd, op, info) query(info)
#define qemu_clock_get_ms(clock) fake_now
#define timer_mod(timer, ms) (next = (ms))
#define qemu_set_fd_handler(fd, rd, wr, p) (++removed)
static void vkbase_async_fence_complete(struct vkbase_async_fence *af, bool respond)
{
    assert(respond && af->failed == (status <= 0));
    completed++;
}
static struct {
    bool pending_window, stopping;
    uint64_t window_serial;
    unsigned window_retries;
} agl;
static int waits, interrupt;
#define pthread_mutex_lock(m) ((void)0)
#define pthread_mutex_unlock(m) ((void)0)
#define clock_gettime(c, ts) (*(ts) = (struct timespec){.tv_nsec = 950000000})
static int wait_for_retry(const struct timespec *ts)
{
    long ms = ts->tv_sec * 1000 + ts->tv_nsec / 1000000 - 950;
    assert(ms == (50L << MIN(waits, 5)));
    if (interrupt == 1) { agl.window_serial++; return 0; }
    if (interrupt == 2) { agl.stopping = true; return 0; }
    waits++;
    return ETIMEDOUT;
}
#define pthread_cond_clockwait(c, m, clk, ts) wait_for_retry(ts)
C
sed -n '/^#define VKBASE_FENCE_POLL_MS/,/^static void vkbase_cancel_fences_for_ctx(/{ /^static void vkbase_cancel_fences_for_ctx(/!p; }' hw/display/virtio-gpu-kbase.c >>"$tmp/recovery.c"
sed -n '/^static void agl_retry_window(/,/^}/p' ui/agl.c >>"$tmp/recovery.c"
cat >>"$tmp/recovery.c" <<'C'
typedef int EGLSurface;
typedef struct { int w, h; } ANativeWindow;
#define ANativeWindow_getWidth(win) ((win)->w)
#define ANativeWindow_getHeight(win) ((win)->h)
static void agl_release_surface(EGLSurface *s, ANativeWindow **win)
{
    *s = 0;
    *win = NULL;
}
C
sed -n '/^static bool agl_window_ready(/,/^}/p' ui/agl.c >>"$tmp/recovery.c"
cat >>"$tmp/recovery.c" <<'C'
static void check_resize(int width, int height, bool ready)
{
    EGLSurface surface = 1;
    ANativeWindow native = {width, height}, *win = &native;
    uint64_t serial = 7;
    int w, h, before = waits;
    assert(agl_window_ready(&surface, &win, &serial, &w, &h) == ready);
    assert(w == width && h == height);
    assert(serial == (ready ? 7 : 0) && waits == before + !ready);
    assert(surface == ready && win == (ready ? &native : NULL));
}
int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) {
        agl.pending_window = true;
        agl.window_serial = 7;
        check_resize(0, 720, false);
        check_resize(1280, -1, false);
        check_resize(1280, 720, true);
        agl.window_retries = waits = 0;
        for (int i = 0; i < 40; i++) {
            uint64_t serial = 7;
            agl_retry_window(&serial);
            assert(!serial && waits == i + 1);
        }
        uint64_t serial = 7;
        interrupt = 1;
        agl_retry_window(&serial);
        assert(serial == 7 && agl.window_serial == 8);
        interrupt = 2;
        serial = 8;
        agl_retry_window(&serial);
        assert(serial == 8 && agl.stopping);
        return 0;
    }
    for (status = -2; status <= 1; status++) {
        for (int i = 0; i < 2; i++) {
            struct vkbase_async_fence af = {.deadline_ms = 15000};
            polls = completed = removed = 0;
            fake_now = 250;
            (i ? vkbase_fence_timeout_cb : vkbase_fence_ready_cb)(&af);
            assert(polls == 2);
            if (status == 0) {
                assert(!completed && !af.failed && next == 500);
                assert(removed == !i);
                fake_now = 14998;
                vkbase_fence_timeout_cb(&af);
                assert(!completed && next == 15000);
                fake_now = 15000;
                status = i;
                vkbase_fence_timeout_cb(&af);
                status = 0;
            }
            assert(completed == 1);
        }
    }
    return 0;
}
C
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Werror -fsanitize=undefined -fsanitize-undefined-trap-on-error "$tmp/recovery.c" -o "$tmp/recovery"
"$tmp/recovery" window
"$tmp/recovery"
echo 'AGL retry and kbase async fence tests passed'
