/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Android GL display backend (AGL).
 *
 * Copyright (c) 2026 AnyLaySys
 */

#include "qemu/osdep.h"

#ifdef __ANDROID__

#include <android/data_space.h>
#include <android/native_window.h>
#include <dlfcn.h>
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <poll.h>
#include <unistd.h>
#include "qemu/error-report.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "system/gzvm_report.h"
#include "system/system.h"
#include "ui/agl.h"
#include "ui/console.h"
#include "ui/egl-helpers.h"
#include "ui/shader.h"
#include "ui/dmabuf.h"
#include "standard-headers/drm/drm_fourcc.h"

static EGLSurface qemu_egl_rn_surface = EGL_NO_SURFACE;

typedef struct AGLState {
    DisplayChangeListener dcl;
    DisplayGLCtx dgc;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pthread_cond_t idle;
    pthread_t thread;
    bool thread_started;
    bool presenting;
    uint64_t applied_window;
    unsigned window_retries;
    bool stopping;
    bool rendering;
    ANativeWindow *pending_window;
    uint64_t window_serial;
    uint64_t frame_serial;
    uint32_t refresh_rate;
    uint32_t applied_refresh_rate;
    uint64_t observed_serial;
    int64_t last_change_ms;
    int output_width;
    int output_height;
    int applied_output_width;
    int applied_output_height;
    pixman_image_t *image;
    uint64_t image_serial;
    int dirty_x;
    int dirty_y;
    int dirty_w;
    int dirty_h;
    bool scanout;
    GLuint scanout_texture;
    bool scanout_y0_top;
    int scanout_backing_height;
    int scanout_x;
    int scanout_y;
    int scanout_width;
    int scanout_height;
    GLsync fence;
    int pending_native_fence_fd;
    int native_fence_fd;
    QEMUCursor *cursor;
    uint64_t cursor_serial;
    int cursor_x;
    int cursor_y;
    bool cursor_on;
    int viewport_x;
    int viewport_y;
    int viewport_width;
    int viewport_height;
    int source_width;
    int source_height;
    EGLContext render_context;
    EGLSurface render_surface;
} AGLState;

typedef struct AGLFrame {
    uint64_t serial;
    bool scanout;
    GLuint texture;
    bool y0_top;
    int backing_height;
    int x;
    int y;
    int width;
    int height;
    pixman_image_t *image;
    uint64_t image_serial;
    int dirty_x;
    int dirty_y;
    int dirty_w;
    int dirty_h;
    GLsync fence;
    int native_fence_fd;
    QEMUCursor *cursor;
    uint64_t cursor_serial;
    int cursor_x;
    int cursor_y;
    bool cursor_on;
} AGLFrame;

typedef struct AGLGLContext {
    EGLContext context;
    EGLSurface surface;
} AGLGLContext;

static AGLState agl = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
    .idle = PTHREAD_COND_INITIALIZER,
    .render_context = EGL_NO_CONTEXT,
    .render_surface = EGL_NO_SURFACE,
    .pending_native_fence_fd = -1,
    .native_fence_fd = -1,
};

static EGLSurface agl_create_pbuffer_surface(void)
{
    static const EGLint attrs[] = {
        EGL_WIDTH, 1,
        EGL_HEIGHT, 1,
        EGL_NONE,
    };

    return eglCreatePbufferSurface(qemu_egl_display, qemu_egl_config, attrs);
}

static void agl_signal_locked(GLsync fence)
{
    if (fence) {
        if (agl.fence && eglGetCurrentContext() != EGL_NO_CONTEXT) {
            glDeleteSync(agl.fence);
        }
        agl.fence = fence;
    }
    if (agl.pending_native_fence_fd >= 0) {
        if (agl.native_fence_fd >= 0) {
            close(agl.native_fence_fd);
        }
        agl.native_fence_fd = agl.pending_native_fence_fd;
        agl.pending_native_fence_fd = -1;
    }
    agl.frame_serial++;
    pthread_cond_signal(&agl.cond);
}

static GLsync agl_create_fence(void)
{
    GLsync fence = NULL;

    if (eglGetCurrentContext() != EGL_NO_CONTEXT) {
        fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
        glFlush();
    }
    return fence;
}

static void agl_dirty_locked(int x, int y, int w, int h)
{
    int x2;
    int y2;

    if (w <= 0 || h <= 0) {
        return;
    }
    if (!agl.dirty_w || !agl.dirty_h) {
        agl.dirty_x = x;
        agl.dirty_y = y;
        agl.dirty_w = w;
        agl.dirty_h = h;
        return;
    }
    x2 = MAX(agl.dirty_x + agl.dirty_w, x + w);
    y2 = MAX(agl.dirty_y + agl.dirty_h, y + h);
    agl.dirty_x = MIN(agl.dirty_x, x);
    agl.dirty_y = MIN(agl.dirty_y, y);
    agl.dirty_w = x2 - agl.dirty_x;
    agl.dirty_h = y2 - agl.dirty_y;
}

static void agl_release_surface(EGLSurface *surface, ANativeWindow **window)
{
    if (*surface != EGL_NO_SURFACE && eglGetCurrentSurface(EGL_DRAW) == *surface) {
        glFinish();
    }
    eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                   EGL_NO_CONTEXT);
    if (*surface != EGL_NO_SURFACE) {
        eglDestroySurface(qemu_egl_display, *surface);
        *surface = EGL_NO_SURFACE;
    }
    if (*window) {
        ANativeWindow_release(*window);
        *window = NULL;
    }
}

/*
 * Surface ownership can overlap briefly when replacing the Android client.
 * Retry the same window even when the guest is idle. A detach or shutdown
 * must interrupt the backoff, and no frame may be held while waiting.
 */
static void agl_retry_window(uint64_t *serial)
{
    struct timespec deadline;
    int ret = 0;

    pthread_mutex_lock(&agl.lock);
    if (agl.pending_window && agl.window_serial == *serial &&
        !agl.stopping) {
        /* Cap the delay, not the number of attempts. A valid Surface can
         * outlive a slow producer disconnect without another attach event. */
        unsigned delay_ms = 50U << agl.window_retries;

        if (agl.window_retries < 5) {
            agl.window_retries++;
        }

        clock_gettime(CLOCK_MONOTONIC, &deadline);
        deadline.tv_nsec += (long)delay_ms * 1000000L;
        deadline.tv_sec += deadline.tv_nsec / 1000000000L;
        deadline.tv_nsec %= 1000000000L;
        while (!agl.stopping && agl.window_serial == *serial && !ret) {
            ret = pthread_cond_clockwait(&agl.cond, &agl.lock,
                                         CLOCK_MONOTONIC, &deadline);
        }
        if (ret == ETIMEDOUT && !agl.stopping && agl.window_serial == *serial) {
            *serial = 0; /* Force a fresh acquire on the next iteration. */
        }
    }
    pthread_mutex_unlock(&agl.lock);
}

static void agl_apply_window(EGLSurface *surface, ANativeWindow **window,
                             uint64_t *serial)
{
    ANativeWindow *next = NULL;
    uint64_t next_serial;

    pthread_mutex_lock(&agl.lock);
    next_serial = agl.window_serial;
    if (next_serial != *serial && agl.pending_window) {
        next = agl.pending_window;
        ANativeWindow_acquire(next);
    }
    pthread_mutex_unlock(&agl.lock);

    if (next_serial == *serial) {
        return;
    }

    agl_release_surface(surface, window);
    /* Acknowledge only after EGL and the old ANativeWindow are released. */
    pthread_mutex_lock(&agl.lock);
    agl.applied_window = next_serial;
    pthread_cond_broadcast(&agl.idle);
    pthread_mutex_unlock(&agl.lock);
    *serial = next_serial;
    *window = next;
    if (!next) {
        return;
    }

    {
        typedef int32_t (*set_dataspace_fn)(ANativeWindow *, int32_t);
        static set_dataspace_fn set_dataspace;
        static bool probed_dataspace;
        if (!probed_dataspace) {
            probed_dataspace = true;
            void *nw = dlopen("libnativewindow.so", RTLD_LAZY);
            if (nw) {
                set_dataspace = (set_dataspace_fn)dlsym(
                    nw, "ANativeWindow_setBuffersDataSpace");
            }
        }
        if (set_dataspace) {
            set_dataspace(next, ADATASPACE_SRGB);
        }
    }
    *surface = eglCreateWindowSurface(qemu_egl_display, qemu_egl_config,
                                      next, NULL);
    if (*surface == EGL_NO_SURFACE ||
        !eglMakeCurrent(qemu_egl_display, *surface, *surface,
                        agl.render_context)) {
        error_report("AGL: EGL window setup failed: %s",
                     qemu_egl_get_error_string());
        agl_release_surface(surface, window);
        agl_retry_window(serial);
        return;
    }
    /* Pace swaps to avoid replacing frames still queued for BLAST. */
    eglSwapInterval(qemu_egl_display, 1);
}

/* A newly attached Surface can still be negotiating its size. Check
 * before taking damage and fences from the pending frame: an idle
 * desktop may never send another update to wake the presenter up. */
static bool agl_window_ready(EGLSurface *surface, ANativeWindow **window,
                             uint64_t *serial, int *width, int *height)
{
    *width = ANativeWindow_getWidth(*window);
    *height = ANativeWindow_getHeight(*window);
    if (*width > 0 && *height > 0) {
        return true;
    }
    agl_release_surface(surface, window);
    agl_retry_window(serial);
    return false;
}

static bool agl_take_frame(AGLFrame *frame)
{
    pthread_mutex_lock(&agl.lock);
    if (!agl.frame_serial) {
        pthread_mutex_unlock(&agl.lock);
        return false;
    }
    frame->serial = agl.frame_serial;
    frame->scanout = agl.scanout;
    frame->texture = agl.scanout_texture;
    frame->y0_top = agl.scanout_y0_top;
    frame->backing_height = agl.scanout_backing_height;
    frame->x = agl.scanout_x;
    frame->y = agl.scanout_y;
    frame->width = agl.scanout_width;
    frame->height = agl.scanout_height;
    frame->image = agl.image ? pixman_image_ref(agl.image) : NULL;
    frame->image_serial = agl.image_serial;
    frame->dirty_x = agl.dirty_x;
    frame->dirty_y = agl.dirty_y;
    frame->dirty_w = agl.dirty_w;
    frame->dirty_h = agl.dirty_h;
    agl.dirty_w = 0;
    agl.dirty_h = 0;
    frame->fence = agl.fence;
    agl.fence = NULL;
    frame->native_fence_fd = agl.native_fence_fd;
    agl.native_fence_fd = -1;
    frame->cursor = agl.cursor ? cursor_ref(agl.cursor) : NULL;
    frame->cursor_serial = agl.cursor_serial;
    frame->cursor_x = agl.cursor_x;
    frame->cursor_y = agl.cursor_y;
    frame->cursor_on = agl.cursor_on;
    agl.rendering = true;
    pthread_mutex_unlock(&agl.lock);
    return true;
}

static bool agl_image_format(pixman_format_code_t format, GLenum *gl_format,
                             GLenum *gl_type, GLint *internal,
                             bool *swap_rb, bool *opaque)
{
    switch (format) {
    case PIXMAN_BE_b8g8r8x8:
        *opaque = true;
        *swap_rb = true;
        *gl_format = GL_RGBA;
        *gl_type = GL_UNSIGNED_BYTE;
        *internal = GL_RGBA;
        return true;
    case PIXMAN_BE_b8g8r8a8:
        *opaque = false;
        *swap_rb = true;
        *gl_format = GL_RGBA;
        *gl_type = GL_UNSIGNED_BYTE;
        *internal = GL_RGBA;
        return true;
    case PIXMAN_BE_x8r8g8b8:
        *opaque = true;
        *swap_rb = false;
        *gl_format = GL_RGBA;
        *gl_type = GL_UNSIGNED_BYTE;
        *internal = GL_RGBA;
        return true;
    case PIXMAN_BE_a8r8g8b8:
        *opaque = false;
        *swap_rb = false;
        *gl_format = GL_RGBA;
        *gl_type = GL_UNSIGNED_BYTE;
        *internal = GL_RGBA;
        return true;
    case PIXMAN_r5g6b5:
        *opaque = true;
        *swap_rb = false;
        *gl_format = GL_RGB;
        *gl_type = GL_UNSIGNED_SHORT_5_6_5;
        *internal = GL_RGB;
        return true;
    default:
        return false;
    }
}

static bool agl_upload_image(const AGLFrame *frame, GLuint texture,
                             uint64_t *image_serial,
                             int *tex_width, int *tex_height,
                             GLint *tex_internal)
{
    GLenum format;
    GLenum type;
    GLint internal;
    int width;
    int height;
    int stride;
    int bpp;
    int x;
    int y;
    int w;
    int h;
    uint8_t *data;
    bool swap_rb;
    bool opaque;

    if (!frame->image ||
        !agl_image_format(pixman_image_get_format(frame->image),
                          &format, &type, &internal, &swap_rb, &opaque)) {
        return false;
    }

    width = pixman_image_get_width(frame->image);
    height = pixman_image_get_height(frame->image);
    stride = pixman_image_get_stride(frame->image);
    bpp = PIXMAN_FORMAT_BPP(pixman_image_get_format(frame->image)) / 8;
    data = (uint8_t *)pixman_image_get_data(frame->image);

    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, bpp == 2 ? 2 : 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / bpp);
    if (*image_serial != frame->image_serial) {
        if (*tex_width != width || *tex_height != height ||
            *tex_internal != internal) {
            glTexImage2D(GL_TEXTURE_2D, 0, internal, width, height, 0,
                         format, type, data);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            *tex_width = width;
            *tex_height = height;
            *tex_internal = internal;
        } else {
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height,
                            format, type, data);
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R,
                        swap_rb ? GL_BLUE : GL_RED);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_GREEN);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B,
                        swap_rb ? GL_RED : GL_BLUE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A,
                        opaque ? GL_ONE : GL_ALPHA);
        *image_serial = frame->image_serial;
    } else if (frame->dirty_w > 0 && frame->dirty_h > 0) {
        x = MAX(0, frame->dirty_x);
        y = MAX(0, frame->dirty_y);
        w = MIN(frame->dirty_w, width - x);
        h = MIN(frame->dirty_h, height - y);
        if (w > 0 && h > 0) {
            glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, w, h,
                            format, type, data + y * stride + x * bpp);
        }
    }
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    return true;
}

static bool agl_gfx_check_format(DisplayChangeListener *dcl,
                                 pixman_format_code_t format)
{
    GLenum gl_format;
    GLenum gl_type;
    GLint internal;
    bool swap_rb;
    bool opaque;

    return agl_image_format(format, &gl_format, &gl_type, &internal,
                            &swap_rb, &opaque);
}

static void agl_viewport(int window_width, int window_height,
                         int source_width, int source_height,
                         int *x, int *y, int *width, int *height)
{
    int64_t scaled_width;
    int64_t scaled_height;

    scaled_width = (int64_t)window_height * source_width / source_height;
    if (scaled_width <= window_width) {
        *width = scaled_width;
        *height = window_height;
    } else {
        scaled_height = (int64_t)window_width * source_height / source_width;
        *width = window_width;
        *height = scaled_height;
    }
    *x = (window_width - *width) / 2;
    *y = (window_height - *height) / 2;
}

static void agl_upload_cursor(QEMUCursor *cursor, GLuint texture,
                              egl_fb *cursor_fb)
{
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, cursor->width, cursor->height,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, cursor->data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_G, GL_GREEN);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_A, GL_ALPHA);
    cursor_fb->texture = texture;
    cursor_fb->width = cursor->width;
    cursor_fb->height = cursor->height;
}

static void *agl_render_thread(void *opaque)
{
    EGLSurface surface = EGL_NO_SURFACE;
    ANativeWindow *window = NULL;
    uint64_t window_serial = 0;
    uint64_t rendered_serial = 0;
    uint64_t uploaded_image_serial = 0;
    uint64_t uploaded_cursor_serial = 0;
    GLuint source_fbo = 0;
    GLuint image_texture = 0;
    GLuint cursor_texture = 0;
    int image_tex_width = 0;
    int image_tex_height = 0;
    GLint image_tex_internal = 0;
    egl_fb win_fb = EGL_FB_INIT;
    egl_fb cursor_fb = EGL_FB_INIT;
    QemuGLShader *gls = NULL;
    bool gl_ready = false;

    pthread_setname_np(pthread_self(), "agl-present");
    pthread_mutex_lock(&agl.lock);
    agl.presenting = true;
    pthread_mutex_unlock(&agl.lock);

    for (;;) {
        AGLFrame frame = { 0 };
        int window_width;
        int window_height;
        int viewport_x;
        int viewport_y;
        int viewport_width;
        int viewport_height;
        int source_width;
        int source_height;
        int src_x1;
        int src_y1;
        int src_x2;
        int src_y2;
        GLuint source_texture;
        bool stale;
        bool retry_window = false;

        pthread_mutex_lock(&agl.lock);
        while (!agl.stopping && rendered_serial == agl.frame_serial &&
               window_serial == agl.window_serial) {
            pthread_cond_wait(&agl.cond, &agl.lock);
        }
        if (agl.stopping) {
            pthread_mutex_unlock(&agl.lock);
            break;
        }
        pthread_mutex_unlock(&agl.lock);

        agl_apply_window(&surface, &window, &window_serial);
        if (surface == EGL_NO_SURFACE || !window) {
            GLsync fence;
            int nfd;

            pthread_mutex_lock(&agl.lock);
            if (window_serial != agl.window_serial) {
                /* Preserve the pending frame and fences for the new window. */
                pthread_mutex_unlock(&agl.lock);
                continue;
            }
            rendered_serial = agl.frame_serial;
            fence = agl.fence;
            agl.fence = NULL;
            nfd = agl.native_fence_fd;
            agl.native_fence_fd = -1;
            pthread_mutex_unlock(&agl.lock);
            if (nfd >= 0) {
                close(nfd);
            }
            if (fence &&
                eglMakeCurrent(qemu_egl_display, agl.render_surface,
                               agl.render_surface, agl.render_context)) {
                glDeleteSync(fence);
            }
            continue;
        }

        if (!agl_window_ready(&surface, &window, &window_serial,
                              &window_width, &window_height)) {
            continue;
        }

        if (!agl_take_frame(&frame)) {
            continue;
        }
        rendered_serial = frame.serial;
        if (!eglMakeCurrent(qemu_egl_display, surface, surface,
                            agl.render_context)) {
            error_report("AGL: EGL make current failed: %s",
                         qemu_egl_get_error_string());
            retry_window = true;
            goto frame_done;
        }
        if (!gl_ready) {
            glGenFramebuffers(1, &source_fbo);
            glGenTextures(1, &image_texture);
            glGenTextures(1, &cursor_texture);
            gls = qemu_gl_init_shader();
            gl_ready = true;
        }
        if (frame.native_fence_fd >= 0) {
            bool gpu_waited = false;
#ifdef EGL_ANDROID_native_fence_sync
            if (epoxy_has_egl_extension(qemu_egl_display,
                                        "EGL_ANDROID_native_fence_sync") &&
                epoxy_has_egl_extension(qemu_egl_display,
                                        "EGL_KHR_wait_sync")) {
                EGLint fattrs[] = {
                    EGL_SYNC_NATIVE_FENCE_FD_ANDROID, frame.native_fence_fd,
                    EGL_NONE,
                };
                EGLSyncKHR nsync = eglCreateSyncKHR(
                    qemu_egl_display, EGL_SYNC_NATIVE_FENCE_ANDROID, fattrs);
                if (nsync != EGL_NO_SYNC_KHR) {
                    /* EGL now owns the fd. GPU waits directly without stalling CPU. */
                    frame.native_fence_fd = -1;
                    eglWaitSyncKHR(qemu_egl_display, nsync, 0);
                    eglDestroySyncKHR(qemu_egl_display, nsync);
                    gpu_waited = true;
                }
            }
#endif
            if (!gpu_waited && frame.native_fence_fd >= 0) {
                struct pollfd pfd = {
                    .fd = frame.native_fence_fd,
                    .events = POLLIN,
                };
                poll(&pfd, 1, 16);
                close(frame.native_fence_fd);
                frame.native_fence_fd = -1;
            }
        }
        if (frame.fence) {
            glWaitSync(frame.fence, 0, GL_TIMEOUT_IGNORED);
            glDeleteSync(frame.fence);
            frame.fence = NULL;
        }

        source_texture = frame.texture;
        source_width = frame.width;
        source_height = frame.height;
        src_x1 = frame.x;
        src_x2 = frame.x + frame.width;
        if (frame.y0_top) {
            src_y1 = frame.y;
            src_y2 = frame.y + frame.height;
        } else {
            src_y1 = frame.backing_height - frame.y;
            src_y2 = frame.backing_height - frame.y - frame.height;
        }

        if (!frame.scanout) {
            if (!agl_upload_image(&frame, image_texture,
                                  &uploaded_image_serial,
                                  &image_tex_width, &image_tex_height,
                                  &image_tex_internal)) {
                goto frame_done;
            }
            source_texture = image_texture;
            source_width = pixman_image_get_width(frame.image);
            source_height = pixman_image_get_height(frame.image);
            src_x1 = 0;
            src_x2 = source_width;
            src_y1 = source_height;
            src_y2 = 0;
        } else if (!source_texture || !glIsTexture(source_texture)) {
            goto frame_done;
        }
        if (source_width <= 0 || source_height <= 0) {
            goto frame_done;
        }

        agl_viewport(window_width, window_height, source_width, source_height,
                     &viewport_x, &viewport_y,
                     &viewport_width, &viewport_height);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_BLEND);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glViewport(0, 0, window_width, window_height);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        /* Keep output alpha locked at 1.0 even if EGL fell back to RGBA_8888,
         * preventing XRGB8888 undefined alpha bytes or cursor alpha from
         * triggering translucent SurfaceFlinger blending ("milky haze"). */
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_FALSE);
        if (frame.scanout) {
            static GLuint cached_tex = 0;
            static bool cached_use_blit = false;
            bool use_blit;
            if (source_texture == cached_tex && cached_tex != 0) {
                use_blit = cached_use_blit;
                if (use_blit) {
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, source_fbo);
                    glFramebufferTexture2D(GL_READ_FRAMEBUFFER,
                                           GL_COLOR_ATTACHMENT0,
                                           GL_TEXTURE_2D, source_texture, 0);
                }
            } else {
                GLint swizzle_r = GL_RED;
                glBindTexture(GL_TEXTURE_2D, source_texture);
                glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, &swizzle_r);
                use_blit = (swizzle_r == GL_RED);
                if (use_blit) {
                    glBindFramebuffer(GL_READ_FRAMEBUFFER, source_fbo);
                    glFramebufferTexture2D(GL_READ_FRAMEBUFFER,
                                           GL_COLOR_ATTACHMENT0,
                                           GL_TEXTURE_2D, source_texture, 0);
                    use_blit = (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) ==
                                GL_FRAMEBUFFER_COMPLETE);
                }
                cached_tex = source_texture;
                cached_use_blit = use_blit;
            }
            if (use_blit) {
                glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
                glBlitFramebuffer(src_x1, src_y1, src_x2, src_y2,
                                  viewport_x, viewport_y,
                                  viewport_x + viewport_width,
                                  viewport_y + viewport_height,
                                  GL_COLOR_BUFFER_BIT, GL_LINEAR);
            } else {
                /* Fallback for swizzled AFBC textures (glBlitFramebuffer
                 * ignores GL_TEXTURE_SWIZZLE_*) or drivers that reject
                 * dma-buf EGLImage textures as FBO read attachments. */
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glViewport(viewport_x, viewport_y,
                           viewport_width, viewport_height);
                glBindTexture(GL_TEXTURE_2D, source_texture);
                qemu_gl_run_texture_blit(gls, frame.y0_top);
            }
        } else {
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glViewport(viewport_x, viewport_y,
                       viewport_width, viewport_height);
            glBindTexture(GL_TEXTURE_2D, source_texture);
            qemu_gl_run_texture_blit(gls, false);
        }

        egl_fb_setup_default(&win_fb, window_width, window_height, 0, 0);
        if (frame.cursor && frame.cursor_on) {
            double scale_x = (double)viewport_width / source_width;
            double scale_y = (double)viewport_height / source_height;
            int cursor_x;
            int cursor_y;

            if (uploaded_cursor_serial != frame.cursor_serial) {
                agl_upload_cursor(frame.cursor, cursor_texture, &cursor_fb);
                uploaded_cursor_serial = frame.cursor_serial;
            }
            cursor_x = viewport_x +
                (frame.cursor_x - frame.cursor->hot_x) * scale_x;
            cursor_y = window_height - viewport_y - viewport_height +
                (frame.cursor_y - frame.cursor->hot_y) * scale_y;
            egl_texture_blend(gls, &win_fb, &cursor_fb, false,
                              cursor_x, cursor_y, scale_x, scale_y);
        }
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        pthread_mutex_lock(&agl.lock);
        /* Only discard swap if the Android Surface/window itself changed;
         * discarding on frame_serial mismatch drops completed frames whenever
         * touch/cursor events arrive mid-upload, causing flicker and stutter. */
        stale = window_serial != agl.window_serial;
        pthread_mutex_unlock(&agl.lock);
        if (stale) {
            goto frame_done;
        }
        if (!eglSwapBuffers(qemu_egl_display, surface)) {
            error_report("AGL: EGL swap failed: %s",
                         qemu_egl_get_error_string());
            retry_window = true;
            goto frame_done;
        }

        pthread_mutex_lock(&agl.lock);
        agl.window_retries = 0;
        agl.viewport_x = viewport_x;
        agl.viewport_y = window_height - viewport_y - viewport_height;
        agl.viewport_width = viewport_width;
        agl.viewport_height = viewport_height;
        agl.source_width = source_width;
        agl.source_height = source_height;
        pthread_mutex_unlock(&agl.lock);

frame_done:
        if (frame.native_fence_fd >= 0) {
            close(frame.native_fence_fd);
            frame.native_fence_fd = -1;
        }
        if (frame.fence) {
            if (eglGetCurrentContext() != EGL_NO_CONTEXT ||
                eglMakeCurrent(qemu_egl_display, agl.render_surface,
                               agl.render_surface, agl.render_context)) {
                glDeleteSync(frame.fence);
            }
        }
        if (frame.image) {
            pixman_image_unref(frame.image);
        }
        cursor_unref(frame.cursor);
        pthread_mutex_lock(&agl.lock);
        agl.rendering = false;
        pthread_cond_broadcast(&agl.idle);
        pthread_mutex_unlock(&agl.lock);
        if (retry_window) {
            agl_release_surface(&surface, &window);
            agl_retry_window(&window_serial);
        }
    }

    if (eglMakeCurrent(qemu_egl_display, agl.render_surface,
                       agl.render_surface, agl.render_context)) {
        GLsync fence;

        pthread_mutex_lock(&agl.lock);
        fence = agl.fence;
        agl.fence = NULL;
        pthread_mutex_unlock(&agl.lock);
        if (fence) {
            glDeleteSync(fence);
        }
        if (gl_ready) {
            qemu_gl_fini_shader(gls);
            glDeleteFramebuffers(1, &source_fbo);
            glDeleteTextures(1, &image_texture);
            glDeleteTextures(1, &cursor_texture);
        }
    }
    agl_release_surface(&surface, &window);
    pthread_mutex_lock(&agl.lock);
    agl.presenting = false;
    pthread_cond_broadcast(&agl.idle);
    pthread_mutex_unlock(&agl.lock);
    return NULL;
}

static bool agl_gl_is_compatible(DisplayGLCtx *dgc,
                                 DisplayChangeListener *dcl)
{
    return dcl->ops && !strcmp(dcl->ops->dpy_name, "agl");
}

static QEMUGLContext agl_gl_create_context(DisplayGLCtx *dgc,
                                           QEMUGLParams *params)
{
    EGLint attrs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_CONTEXT_MINOR_VERSION_KHR, MIN(params->minor_ver, 2),
        EGL_NONE,
    };
    EGLint fallback[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE,
    };
    AGLGLContext *context = g_new0(AGLGLContext, 1);

    context->context = eglCreateContext(qemu_egl_display, qemu_egl_config,
                                        qemu_egl_rn_ctx, attrs);
    if (context->context == EGL_NO_CONTEXT) {
        context->context = eglCreateContext(qemu_egl_display, qemu_egl_config,
                                            qemu_egl_rn_ctx, fallback);
    }
    if (context->context == EGL_NO_CONTEXT) {
        error_report("AGL: EGL shared context creation failed: %s",
                     qemu_egl_get_error_string());
        g_free(context);
        return NULL;
    }
    context->surface = agl_create_pbuffer_surface();
    if (context->surface == EGL_NO_SURFACE) {
        error_report("AGL: EGL shared pbuffer creation failed: %s",
                     qemu_egl_get_error_string());
        eglDestroyContext(qemu_egl_display, context->context);
        g_free(context);
        return NULL;
    }
    return context;
}

static void agl_gl_destroy_context(DisplayGLCtx *dgc, QEMUGLContext opaque)
{
    AGLGLContext *context = opaque;

    if (context) {
        eglDestroySurface(qemu_egl_display, context->surface);
        eglDestroyContext(qemu_egl_display, context->context);
        g_free(context);
    }
}

static int agl_gl_make_context_current(DisplayGLCtx *dgc,
                                       QEMUGLContext opaque)
{
    AGLGLContext *context = opaque;

    if (!context) {
        return eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE,
                              EGL_NO_SURFACE, EGL_NO_CONTEXT) ? 0 : -1;
    }
    return eglMakeCurrent(qemu_egl_display, context->surface,
                          context->surface, context->context) ? 0 : -1;
}

static void agl_gfx_update(DisplayChangeListener *dcl,
                           int x, int y, int w, int h)
{
    pthread_mutex_lock(&agl.lock);
    agl.scanout = false;
    agl_dirty_locked(x, y, w, h);
    agl_signal_locked(NULL);
    pthread_mutex_unlock(&agl.lock);
}

static void agl_gfx_switch(DisplayChangeListener *dcl,
                           DisplaySurface *surface)
{
    pixman_image_t *image = surface ? pixman_image_ref(surface->image) : NULL;
    pixman_image_t *old;

    pthread_mutex_lock(&agl.lock);
    old = agl.image;
    agl.image = image;
    agl.image_serial++;
    agl.scanout = false;
    if (image) {
        agl_dirty_locked(0, 0, pixman_image_get_width(image),
                         pixman_image_get_height(image));
    }
    agl_signal_locked(NULL);
    pthread_mutex_unlock(&agl.lock);
    if (old) {
        pixman_image_unref(old);
    }
}

static void agl_gl_scanout_disable(DisplayChangeListener *dcl)
{
    pthread_mutex_lock(&agl.lock);
    agl.scanout = false;
    agl.scanout_texture = 0;
    agl_signal_locked(NULL);
    while (agl.rendering) {
        pthread_cond_wait(&agl.idle, &agl.lock);
    }
    pthread_mutex_unlock(&agl.lock);
}

static void agl_gl_scanout_texture(DisplayChangeListener *dcl,
                                   uint32_t backing_id,
                                   bool backing_y0_top,
                                   uint32_t backing_width,
                                   uint32_t backing_height,
                                   uint32_t x, uint32_t y,
                                   uint32_t w, uint32_t h,
                                   void *d3d_tex2d)
{
    GLsync fence = agl_create_fence();

    pthread_mutex_lock(&agl.lock);
    if (agl.stopping) {
        pthread_mutex_unlock(&agl.lock);
        if (fence) {
            glDeleteSync(fence);
        }
        return;
    }
    agl.scanout = true;
    agl.scanout_texture = backing_id;
    agl.scanout_y0_top = backing_y0_top;
    agl.scanout_backing_height = backing_height;
    agl.scanout_x = x;
    agl.scanout_y = y;
    agl.scanout_width = w;
    agl.scanout_height = h;
    agl_signal_locked(fence);
    pthread_mutex_unlock(&agl.lock);
}

static void agl_gl_scanout_dmabuf(DisplayChangeListener *dcl,
                                  QemuDmaBuf *dmabuf)
{
    uint32_t tex = qemu_dmabuf_get_texture(dmabuf);

    if (!tex) {
        int nfds = 0, noffsets = 0, nstrides = 0;
        const int *fds = qemu_dmabuf_get_fds(dmabuf, &nfds);
        const uint32_t *offsets = qemu_dmabuf_get_offsets(dmabuf, &noffsets);
        const uint32_t *strides = qemu_dmabuf_get_strides(dmabuf, &nstrides);

        /* Note: Android Mali libEGL supports EGL_LINUX_DMA_BUF_EXT natively
         * even when it omits "EGL_EXT_image_dma_buf_import" from eglQueryString;
         * attempt eglCreateImageKHR directly and check the returned image. */
        if (nfds < 1 || fds[0] < 0 || noffsets < 1 || nstrides < 1) {
            gz_report("AGL: invalid dma-buf scanout metadata (nfds=%d)", nfds);
            agl_set_pending_fence(-1);
            return;
        }

        uint64_t modifier = qemu_dmabuf_get_modifier(dmabuf);
        uint32_t fourcc = qemu_dmabuf_get_fourcc(dmabuf);
        bool has_mod = (modifier != DRM_FORMAT_MOD_INVALID &&
                        modifier != DRM_FORMAT_MOD_LINEAR);
        bool swap_rb = false;
        EGLint attrs[20];
        int n = 0;

        attrs[n++] = EGL_WIDTH;
        attrs[n++] = (EGLint)qemu_dmabuf_get_backing_width(dmabuf);
        attrs[n++] = EGL_HEIGHT;
        attrs[n++] = (EGLint)qemu_dmabuf_get_backing_height(dmabuf);
        int fourcc_idx = n + 1;
        attrs[n++] = EGL_LINUX_DRM_FOURCC_EXT;
        attrs[n++] = (EGLint)fourcc;
        attrs[n++] = EGL_DMA_BUF_PLANE0_FD_EXT;
        attrs[n++] = fds[0];
        attrs[n++] = EGL_DMA_BUF_PLANE0_OFFSET_EXT;
        attrs[n++] = (EGLint)offsets[0];
        attrs[n++] = EGL_DMA_BUF_PLANE0_PITCH_EXT;
        attrs[n++] = (EGLint)strides[0];
        /* Android libEGL.so omits EGL_EXT_image_dma_buf_import_modifiers from
         * eglQueryString even though Mali libGLES_mali.so natively supports
         * AFBC modifiers; pass modifier attributes directly whenever non-linear. */
        if (has_mod) {
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT;
            attrs[n++] = (EGLint)(modifier & 0xffffffff);
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT;
            attrs[n++] = (EGLint)(modifier >> 32);
        }
        attrs[n++] = EGL_NONE;

        /* glGenTextures needs a current context on the main thread */
        if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
            eglMakeCurrent(qemu_egl_display, qemu_egl_rn_surface,
                           qemu_egl_rn_surface, qemu_egl_rn_ctx);
        }
        EGLImageKHR img = eglCreateImageKHR(qemu_egl_display, EGL_NO_CONTEXT,
                                            EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
        /* Mali libGLES_mali.so supports AFBC on ABGR8888/XBGR8888 but rejects
         * ARGB8888/XRGB8888 with EGL_BAD_MATCH; retry with R/B swapped fourcc
         * and restore channel order via GL texture swizzle (AFBC YTR is R/B symmetric). */
        if (img == EGL_NO_IMAGE_KHR && has_mod &&
            (fourcc == DRM_FORMAT_XRGB8888 || fourcc == DRM_FORMAT_ARGB8888)) {
            attrs[fourcc_idx] = (fourcc == DRM_FORMAT_XRGB8888)
                ? (EGLint)DRM_FORMAT_XBGR8888
                : (EGLint)DRM_FORMAT_ABGR8888;
            img = eglCreateImageKHR(qemu_egl_display, EGL_NO_CONTEXT,
                                    EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
            if (img != EGL_NO_IMAGE_KHR) {
                swap_rb = true;
            }
        }
        if (img == EGL_NO_IMAGE_KHR) {
            gz_report("AGL: eglCreateImageKHR(dma-buf) failed: %s (w=%u h=%u fourcc=0x%x stride=%u mod=0x%" PRIx64 ")",
                      qemu_egl_get_error_string(),
                      qemu_dmabuf_get_backing_width(dmabuf),
                      qemu_dmabuf_get_backing_height(dmabuf),
                      fourcc, strides[0], modifier);
            agl_set_pending_fence(-1);
            return;
        }

        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        if (swap_rb) {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_R, GL_BLUE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_SWIZZLE_B, GL_RED);
        }
        glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, (GLeglImageOES)img);
        eglDestroyImageKHR(qemu_egl_display, img);
        qemu_dmabuf_set_texture(dmabuf, tex);
        gz_report("AGL: imported dma-buf zero-copy tex=%u %ux%u fourcc=0x%x stride=%u mod=0x%" PRIx64 "%s",
                  tex, qemu_dmabuf_get_backing_width(dmabuf),
                  qemu_dmabuf_get_backing_height(dmabuf),
                  fourcc, strides[0], modifier, swap_rb ? " (rb-swizzle)" : "");
    }

    agl_gl_scanout_texture(dcl, tex,
                           qemu_dmabuf_get_y0_top(dmabuf),
                           qemu_dmabuf_get_backing_width(dmabuf),
                           qemu_dmabuf_get_backing_height(dmabuf),
                           qemu_dmabuf_get_x(dmabuf),
                           qemu_dmabuf_get_y(dmabuf),
                           qemu_dmabuf_get_width(dmabuf),
                           qemu_dmabuf_get_height(dmabuf),
                           NULL);
}

static void agl_gl_release_dmabuf(DisplayChangeListener *dcl,
                                  QemuDmaBuf *dmabuf)
{
    uint32_t tex = qemu_dmabuf_get_texture(dmabuf);

    if (tex) {
        /*
         * The presenter thread samples this texture asynchronously; make
         * sure it is neither selected nor mid-frame before deleting it.
         */
        pthread_mutex_lock(&agl.lock);
        if (agl.scanout_texture == tex) {
            agl.scanout = false;
            agl.scanout_texture = 0;
        }
        while (agl.rendering && !agl.stopping) {
            pthread_cond_wait(&agl.idle, &agl.lock);
        }
        pthread_mutex_unlock(&agl.lock);
        if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
            eglMakeCurrent(qemu_egl_display, qemu_egl_rn_surface,
                           qemu_egl_rn_surface, qemu_egl_rn_ctx);
        }
        glDeleteTextures(1, &tex);
        qemu_dmabuf_set_texture(dmabuf, 0);
    }
}

static void agl_gl_update(DisplayChangeListener *dcl,
                          uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
    GLsync fence = agl_create_fence();

    pthread_mutex_lock(&agl.lock);
    agl_signal_locked(fence);
    pthread_mutex_unlock(&agl.lock);
}

static void agl_mouse_set(DisplayChangeListener *dcl, int x, int y, bool on)
{
    pthread_mutex_lock(&agl.lock);
    agl.cursor_x = x;
    agl.cursor_y = y;
    agl.cursor_on = on;
    agl_signal_locked(NULL);
    pthread_mutex_unlock(&agl.lock);
}

static void agl_cursor_define(DisplayChangeListener *dcl, QEMUCursor *cursor)
{
    QEMUCursor *old;

    pthread_mutex_lock(&agl.lock);
    old = agl.cursor;
    agl.cursor = cursor ? cursor_ref(cursor) : NULL;
    agl.cursor_serial++;
    agl_signal_locked(NULL);
    pthread_mutex_unlock(&agl.lock);
    cursor_unref(old);
}

static void agl_refresh(DisplayChangeListener *dcl)
{
    uint32_t refresh_rate;
    int output_width;
    int output_height;
    bool refresh_changed;
    bool output_changed;
    uint64_t serial;
    bool attached;
    int64_t now = g_get_monotonic_time() / 1000;

    qemu_console_hw_update(dcl->con);
    pthread_mutex_lock(&agl.lock);
    serial = agl.frame_serial;
    attached = agl.pending_window != NULL;
    refresh_rate = agl.refresh_rate;
    output_width = agl.output_width;
    output_height = agl.output_height;
    pthread_mutex_unlock(&agl.lock);
    output_changed = output_width > 0 && output_height > 0 &&
        (output_width != agl.applied_output_width ||
         output_height != agl.applied_output_height);
    refresh_changed = refresh_rate &&
        refresh_rate != agl.applied_refresh_rate;
    if (serial != agl.observed_serial || refresh_changed || output_changed) {
        agl.observed_serial = serial;
        agl.last_change_ms = now;
    }
    if (refresh_rate) {
        uint64_t interval = MAX(1ULL, 1000000ULL / refresh_rate);

        /*
         * Push devices wake the presenter directly on every new frame.
         * Back off only the housekeeping timer, never the guest mode.
         */
        if (qemu_console_pushes_frames(dcl->con) &&
            (!attached || now - agl.last_change_ms >= 1000)) {
            interval = MAX(interval, 100);
        }
        if (interval != dcl->update_interval) {
            qemu_console_listener_set_refresh(dcl, interval);
        }
    }
    if (refresh_changed) {
        agl.applied_refresh_rate = refresh_rate;
    }
    if ((refresh_changed || output_changed) &&
        qemu_console_ui_info_supported(dcl->con)) {
        QemuUIInfo info = *qemu_console_get_ui_info(dcl->con);

        if (refresh_rate) {
            info.refresh_rate = refresh_rate;
        }
        if (output_width > 0 && output_height > 0) {
            info.width = output_width;
            info.height = output_height;
        }
        qemu_console_set_ui_info(dcl->con, &info, false);
        agl.applied_output_width = output_width;
        agl.applied_output_height = output_height;
    }
}

static const DisplayChangeListenerOps agl_dcl_ops = {
    .dpy_name = "agl",
    .dpy_refresh = agl_refresh,
    .dpy_gfx_update = agl_gfx_update,
    .dpy_gfx_switch = agl_gfx_switch,
    .dpy_gfx_check_format = agl_gfx_check_format,
    .dpy_mouse_set = agl_mouse_set,
    .dpy_cursor_define = agl_cursor_define,
    .dpy_gl_scanout_disable = agl_gl_scanout_disable,
    .dpy_gl_scanout_texture = agl_gl_scanout_texture,
    .dpy_gl_scanout_dmabuf = agl_gl_scanout_dmabuf,
    .dpy_gl_release_dmabuf = agl_gl_release_dmabuf,
    .dpy_gl_update = agl_gl_update,
};

static const DisplayGLCtxOps agl_gl_ops = {
    .dpy_gl_ctx_is_compatible_dcl = agl_gl_is_compatible,
    .dpy_gl_ctx_create = agl_gl_create_context,
    .dpy_gl_ctx_destroy = agl_gl_destroy_context,
    .dpy_gl_ctx_make_current = agl_gl_make_context_current,
};

static void agl_display_early_init(DisplayOptions *options)
{
    assert(options->type == DISPLAY_TYPE_AGL);
    options->has_gl = true;
    options->gl = DISPLAY_GL_MODE_ES;
    display_opengl = 1;
}

static bool agl_egl_init(Error **errp)
{
    /* Prefer opaque RGBX_8888 (WINDOW_FORMAT_RGBX_8888 = 2) so Android
     * SurfaceFlinger marks the VM SurfaceView isOpaque=true (zero alpha
     * blending over underlying activities/overlays). */
    static const EGLint config_attrs_rgbx8888[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 0,
        EGL_NONE,
    };
    static const EGLint config_attrs_8888[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 8,
        EGL_GREEN_SIZE, 8,
        EGL_BLUE_SIZE, 8,
        EGL_ALPHA_SIZE, 8,
        EGL_NONE,
    };
    static const EGLint config_attrs_fallback[] = {
        EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
        EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
        EGL_RED_SIZE, 5,
        EGL_GREEN_SIZE, 5,
        EGL_BLUE_SIZE, 5,
        EGL_ALPHA_SIZE, 0,
        EGL_NONE,
    };
    static const EGLint context_attrs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE,
    };
    static const EGLint surface_attrs[] = {
        EGL_WIDTH, 1,
        EGL_HEIGHT, 1,
        EGL_NONE,
    };
    EGLint major;
    EGLint minor;
    EGLint count = 0;

    qemu_egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (qemu_egl_display == EGL_NO_DISPLAY ||
        !eglInitialize(qemu_egl_display, &major, &minor) ||
        !eglBindAPI(EGL_OPENGL_ES_API)) {
        error_setg(errp, "egl: initialization failed: %s",
                   qemu_egl_get_error_string());
        return false;
    }
    /* EGL spec ignores EGL_NATIVE_VISUAL_ID inside eglChooseConfig, so inspect
     * all R8G8B8A0 configs and pick WINDOW_FORMAT_RGBX_8888 (32-bit opaque). */
    bool picked_rgbx = false;
    EGLConfig cfgs[32];
    if (eglChooseConfig(qemu_egl_display, config_attrs_rgbx8888,
                        cfgs, ARRAY_SIZE(cfgs), &count) && count > 0) {
        for (EGLint i = 0; i < count; i++) {
            EGLint vis = 0, a = -1;
            eglGetConfigAttrib(qemu_egl_display, cfgs[i], EGL_NATIVE_VISUAL_ID, &vis);
            eglGetConfigAttrib(qemu_egl_display, cfgs[i], EGL_ALPHA_SIZE, &a);
            if (vis == WINDOW_FORMAT_RGBX_8888 && a == 0) {
                qemu_egl_config = cfgs[i];
                picked_rgbx = true;
                break;
            }
        }
    }
    if (!picked_rgbx) {
        if (!eglChooseConfig(qemu_egl_display, config_attrs_8888,
                             &qemu_egl_config, 1, &count) || count != 1) {
            if (!eglChooseConfig(qemu_egl_display, config_attrs_fallback,
                                 &qemu_egl_config, 1, &count) || count != 1) {
                error_setg(errp, "egl: config selection failed: %s",
                           qemu_egl_get_error_string());
                return false;
            }
        }
    }
    {
        EGLint alpha = -1, vis = -1;
        eglGetConfigAttrib(qemu_egl_display, qemu_egl_config, EGL_ALPHA_SIZE, &alpha);
        eglGetConfigAttrib(qemu_egl_display, qemu_egl_config, EGL_NATIVE_VISUAL_ID, &vis);
        gz_report("AGL: EGL %d.%d config alpha=%d visual=%d (sRGB dataspace)",
                  major, minor, alpha, vis);
    }
    qemu_egl_rn_ctx = eglCreateContext(qemu_egl_display, qemu_egl_config,
                                       EGL_NO_CONTEXT, context_attrs);
    if (qemu_egl_rn_ctx == EGL_NO_CONTEXT) {
        error_setg(errp, "egl: context creation failed: %s",
                   qemu_egl_get_error_string());
        return false;
    }
    qemu_egl_rn_surface = eglCreatePbufferSurface(qemu_egl_display,
                                                  qemu_egl_config,
                                                  surface_attrs);
    if (qemu_egl_rn_surface == EGL_NO_SURFACE ||
        !eglMakeCurrent(qemu_egl_display, qemu_egl_rn_surface,
                        qemu_egl_rn_surface, qemu_egl_rn_ctx)) {
        error_setg(errp, "egl: pbuffer setup failed: %s",
                   qemu_egl_get_error_string());
        return false;
    }
    qemu_egl_mode = DISPLAY_GL_MODE_ES;
    return true;
}

static void agl_display_init(DisplayState *ds, DisplayOptions *options)
{
    EGLint attrs[] = {
        EGL_CONTEXT_CLIENT_VERSION, 3,
        EGL_NONE,
    };
    Error *err = NULL;
    QemuConsole *console = NULL;
    int i;

    assert(options->type == DISPLAY_TYPE_AGL);
    if (!agl_egl_init(&err)) {
        error_report_err(err);
        exit(1);
    }
    agl.render_context = eglCreateContext(qemu_egl_display, qemu_egl_config,
                                          qemu_egl_rn_ctx, attrs);
    if (agl.render_context == EGL_NO_CONTEXT) {
        error_report("AGL: EGL context creation failed: %s",
                     qemu_egl_get_error_string());
        exit(1);
    }
    agl.render_surface = agl_create_pbuffer_surface();
    if (agl.render_surface == EGL_NO_SURFACE) {
        error_report("AGL: EGL pbuffer creation failed: %s",
                     qemu_egl_get_error_string());
        exit(1);
    }

    for (i = 0; ; i++) {
        QemuConsole *candidate = qemu_console_lookup_by_index(i);

        if (!candidate) {
            break;
        }
        if (qemu_console_is_graphic(candidate)) {
            console = candidate;
            break;
        }
    }
    if (!console) {
        return;
    }

    agl.dgc.ops = &agl_gl_ops;
    qemu_console_set_display_gl_ctx(console, &agl.dgc);
    qemu_console_register_listener(console, &agl.dcl, &agl_dcl_ops);
    if (pthread_create(&agl.thread, NULL, agl_render_thread, NULL)) {
        error_report("AGL: renderer thread creation failed");
        exit(1);
    }
    agl.thread_started = true;
}

static QemuDisplay agl_display = {
    .type = DISPLAY_TYPE_AGL,
    .early_init = agl_display_early_init,
    .init = agl_display_init,
};

static void agl_register(void)
{
    qemu_display_register(&agl_display);
}

type_init(agl_register);

void agl_set_pending_fence(int fd)
{
    /* -1 cancels a failed import before another scanout can consume it. */
    pthread_mutex_lock(&agl.lock);
    if (agl.pending_native_fence_fd >= 0) {
        close(agl.pending_native_fence_fd);
    }
    agl.pending_native_fence_fd = fd;
    pthread_mutex_unlock(&agl.lock);
}

void agl_set_window(ANativeWindow *window, uint32_t refresh_rate)
{
    ANativeWindow *old;
    int width = window ? ANativeWindow_getWidth(window) : 0;
    int height = window ? ANativeWindow_getHeight(window) : 0;

    if (window) {
        ANativeWindow_acquire(window);
    }
    pthread_mutex_lock(&agl.lock);
    old = agl.pending_window;
    agl.pending_window = window;
    agl.window_retries = 0;
    agl.refresh_rate = refresh_rate;
    agl.output_width = width;
    agl.output_height = height;
    uint64_t requested = ++agl.window_serial;
    agl.frame_serial++;
    pthread_cond_signal(&agl.cond);
    /* SurfaceHolder.surfaceDestroyed must not return while still drawing. */
    while (!window && agl.presenting && agl.applied_window < requested) {
        pthread_cond_wait(&agl.idle, &agl.lock);
    }
    pthread_mutex_unlock(&agl.lock);
    if (old) {
        ANativeWindow_release(old);
    }
    qemu_notify_event();
}

bool agl_map(float x, float y, int *px, int *py, int *width, int *height)
{
    pthread_mutex_lock(&agl.lock);
    *width = agl.source_width;
    *height = agl.source_height;
    if (agl.stopping || agl.viewport_width < 1 || agl.viewport_height < 1 ||
        *width < 1 || *height < 1) {
        pthread_mutex_unlock(&agl.lock);
        return false;
    }
    *px = CLAMP(((int64_t)(int)x - agl.viewport_x) * *width /
                agl.viewport_width, 0, *width);
    *py = CLAMP(((int64_t)(int)y - agl.viewport_y) * *height /
                agl.viewport_height, 0, *height);
    pthread_mutex_unlock(&agl.lock);
    return true;
}

void agl_cleanup(void)
{
    ANativeWindow *window;
    pixman_image_t *image;
    QEMUCursor *cursor;

    pthread_mutex_lock(&agl.lock);
    agl.stopping = true;
    pthread_cond_signal(&agl.cond);
    pthread_mutex_unlock(&agl.lock);
    if (agl.thread_started) {
        pthread_join(agl.thread, NULL);
        agl.thread_started = false;
    }
    pthread_mutex_lock(&agl.lock);
    if (agl.pending_native_fence_fd >= 0) {
        close(agl.pending_native_fence_fd);
        agl.pending_native_fence_fd = -1;
    }
    if (agl.native_fence_fd >= 0) {
        close(agl.native_fence_fd);
        agl.native_fence_fd = -1;
    }
    window = agl.pending_window;
    agl.pending_window = NULL;
    image = agl.image;
    agl.image = NULL;
    cursor = agl.cursor;
    agl.cursor = NULL;
    pthread_mutex_unlock(&agl.lock);
    if (window) {
        ANativeWindow_release(window);
    }
    if (image) {
        pixman_image_unref(image);
    }
    cursor_unref(cursor);
    if (qemu_egl_display != EGL_NO_DISPLAY) {
        eglMakeCurrent(qemu_egl_display, EGL_NO_SURFACE, EGL_NO_SURFACE,
                       EGL_NO_CONTEXT);
        if (agl.render_surface != EGL_NO_SURFACE) {
            eglDestroySurface(qemu_egl_display, agl.render_surface);
            agl.render_surface = EGL_NO_SURFACE;
        }
        if (agl.render_context != EGL_NO_CONTEXT) {
            eglDestroyContext(qemu_egl_display, agl.render_context);
            agl.render_context = EGL_NO_CONTEXT;
        }
        if (qemu_egl_rn_surface != EGL_NO_SURFACE) {
            eglDestroySurface(qemu_egl_display, qemu_egl_rn_surface);
            qemu_egl_rn_surface = EGL_NO_SURFACE;
        }
        if (qemu_egl_rn_ctx != EGL_NO_CONTEXT) {
            eglDestroyContext(qemu_egl_display, qemu_egl_rn_ctx);
            qemu_egl_rn_ctx = EGL_NO_CONTEXT;
        }
    }
}

#endif
