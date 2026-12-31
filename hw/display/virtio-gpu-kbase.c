/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * VirtIO-GPU backend for Mali kbase Native Context (virtio-kbase).
 *
 * Pure C, zero virglrenderer dependency:
 *  - Maps a single fixed memfd Arena once into hostmem (1 gzvm memslot).
 *  - Advertises VIRTIO_GPU_CAPSET_DRM with VIRTGPU_DRM_CONTEXT_KBASE.
 *  - Dispatches Guest vdrm ccmd streams directly to libvirtio_kbase (/dev/mali0).
 *  - Signals VirtIO-GPU fences asynchronously from Host KCPU sync_file fds.
 *  - Presents Host-only dma_heap scanouts zero-copy via dpy_gl_scanout_dmabuf.
 *  - Delegates standard 2D framebuffer commands to virtio_gpu_simple_process_cmd.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/iov.h"
#include "qemu/main-loop.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "hw/core/qdev-properties.h"
#include "hw/virtio/virtio.h"
#include "hw/virtio/virtio-gpu.h"
#include "hw/virtio/virtio-gpu-bswap.h"
#include "ui/agl.h"
#include "ui/console.h"
#include "ui/dmabuf.h"
#include "standard-headers/drm/drm_fourcc.h"
#include "system/gzvm_report.h"

#include <linux/sync_file.h>
#include <sys/ioctl.h>
#include <virtio_kbase.h>

#ifndef VIRTIO_GPU_CAPSET_DRM
#define VIRTIO_GPU_CAPSET_DRM 6
#endif

/* Wire-identical to Mesa's struct virgl_renderer_capset_drm */
struct vkbase_capset_drm_wire {
    uint32_t wire_format_version;
    uint32_t version_major;
    uint32_t version_minor;
    uint32_t version_patchlevel;
    uint32_t context_type;
    uint32_t pad;
    struct vkbase_capset kbase;
};

struct vkbase_res_entry {
    uint32_t res_id;
    uint32_t ctx_id;
    uint32_t blob_mem;
    uint64_t blob_id;
    uint64_t size;
    uint64_t mapped_offset;
    bool is_mapped;
    /* Guest-RAM backing for VIRTIO_GPU_BLOB_MEM_GUEST (dumb/fb0/swrast) */
    struct iovec *iov;
    unsigned int iov_cnt;
    uint64_t *addrs;
    struct virtio_gpu_framebuffer guest_fb;
    bool has_guest_fb;
    struct virtio_gpu_framebuffer arena_fb;
    bool has_arena_fb;
    /*
     * Cached scanout dma-buf (owned). Guest page flips re-issue
     * SET_SCANOUT_BLOB every frame across a small swapchain; caching the
     * QemuDmaBuf (and thus AGL's EGLImage texture) per resource turns a
     * flip into a pointer swap instead of dup+eglCreateImage+glDelete.
     */
    QemuDmaBuf *dmabuf;
    uint32_t dmabuf_key[8];
    /* Host dma_heap backing fd for VKBASE_BLOB_ID_DMA_HEAP resources (owned) */
    int host_dmabuf_fd;
    bool is_dma_heap;
    uint32_t owner_ctx_id;
    bool has_scanout_modifier;
    uint64_t scanout_modifier;
};

struct vkbase_async_fence {
    VirtIOGPU *g;
    VirtIOGPUKbase *k;
    struct virtio_gpu_ctrl_command *cmd;
    uint32_t ctx_id;
    bool cancelled;
    bool failed;
    int fence_fd;
    int64_t deadline_ms;
    QEMUTimer *timer;
    QLIST_ENTRY(vkbase_async_fence) next;
};

static void vkbase_async_fence_complete(struct vkbase_async_fence *af,
                                        bool respond)
{
    VirtIOGPU *g = af->g;
    VirtIOGPUKbase *k = af->k;
    bool ctx_bad = false;

    QLIST_REMOVE(af, next);
    if (af->timer) {
        timer_free(af->timer);
        af->timer = NULL;
    }
    if (af->fence_fd >= 0) {
        qemu_set_fd_handler(af->fence_fd, NULL, NULL, NULL);
        close(af->fence_fd);
        af->fence_fd = -1;
    }
    if (k && k->ctxs) {
        struct vkbase_context *ctx =
            g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(af->ctx_id));
        if (ctx) {
            if (af->failed) {
                vkbase_ctx_fail(ctx, "KCPU fence failed or timed out");
            }
            ctx_bad = vkbase_ctx_failed(ctx);
            vkbase_ctx_refresh_shmem(ctx);
        }
    }
    if (af->cmd) {
        /* cmd was placed on g->fenceq by virtio_gpu_process_cmdq() */
        QTAILQ_REMOVE(&g->fenceq, af->cmd, next);
        g->inflight--;
        if (respond) {
            virtio_gpu_ctrl_response_nodata(g, af->cmd,
                (af->cancelled || af->failed || ctx_bad || vkbase_device_failed(k->vkdev)) ?
                    VIRTIO_GPU_RESP_ERR_UNSPEC :
                                  VIRTIO_GPU_RESP_OK_NODATA);
        } else {
            virtqueue_detach_element(af->cmd->vq, &af->cmd->elem, 0);
        }
        g_free(af->cmd);
    }
    g_free(af);
}

/* A sync_file notification can be missed while the main loop is stalled.
 * Recheck the original submission without resubmitting or extending its deadline. */
#define VKBASE_FENCE_POLL_MS 250

static void vkbase_check_fence(void *opaque, bool from_timer)
{
    struct vkbase_async_fence *af = opaque;
    struct sync_file_info info = { 0 };
    int ret;

    /* An errored sync_file is readable too. Never signal success on failure. */
    do {
        ret = ioctl(af->fence_fd, SYNC_IOC_FILE_INFO, &info);
    } while (ret < 0 && errno == EINTR);
    if (!ret && !info.status) {
        int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);

        if (now < af->deadline_ms) {
            if (!from_timer) {
                /* Avoid a level-triggered wake loop on a premature fd event. */
                qemu_set_fd_handler(af->fence_fd, NULL, NULL, NULL);
            }
            timer_mod(af->timer, MIN(now + VKBASE_FENCE_POLL_MS,
                                     af->deadline_ms));
            return;
        }
        af->failed = true;
        gz_report("virtio-kbase: async fence timeout on ctx %u", af->ctx_id);
    } else if (ret < 0 || info.status < 0) {
        af->failed = true;
        gz_report("virtio-kbase: ctx %u fence failed: status=%d errno=%d",
                  af->ctx_id, info.status, ret < 0 ? errno : 0);
    }
    vkbase_async_fence_complete(af, true);
}

static void vkbase_fence_ready_cb(void *opaque)
{
    vkbase_check_fence(opaque, false);
}

static void vkbase_fence_timeout_cb(void *opaque)
{
    /* Timer and fd can both be ready after a main loop stall. */
    vkbase_check_fence(opaque, true);
}

static void vkbase_cancel_fences_for_ctx(VirtIOGPUKbase *k, uint32_t ctx_id,
                                         bool all, bool respond)
{
    struct vkbase_async_fence *af, *tmp;
    QLIST_FOREACH_SAFE(af, &k->async_fences, next, tmp) {
        if (all || af->ctx_id == ctx_id) {
            af->cancelled = true;
            vkbase_async_fence_complete(af, respond);
        }
    }
}

static void vkbase_res_release_dmabuf(VirtIOGPUKbase *k,
                                      struct vkbase_res_entry *entry);
static void vkbase_res_cleanup(VirtIOGPUKbase *k,
                               struct vkbase_res_entry *entry);

static void vkbase_cmd_get_capset_info(VirtIOGPU *g,
                                       struct virtio_gpu_ctrl_command *cmd)
{
    struct virtio_gpu_get_capset_info info;
    struct virtio_gpu_resp_capset_info resp = { 0 };

    VIRTIO_GPU_FILL_CMD(info);

    if (info.capset_index != 0) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }

    resp.hdr.type = VIRTIO_GPU_RESP_OK_CAPSET_INFO;
    resp.capset_id = VIRTIO_GPU_CAPSET_DRM;
    resp.capset_max_version = 0;
    resp.capset_max_size = sizeof(struct vkbase_capset_drm_wire);
    virtio_gpu_ctrl_response(g, cmd, &resp.hdr, sizeof(resp));
}

static void vkbase_cmd_get_capset(VirtIOGPU *g,
                                  struct virtio_gpu_ctrl_command *cmd)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    struct virtio_gpu_get_capset gc;
    struct {
        struct virtio_gpu_ctrl_hdr hdr;
        struct vkbase_capset_drm_wire wire;
    } resp;

    VIRTIO_GPU_FILL_CMD(gc);

    if (gc.capset_id != VIRTIO_GPU_CAPSET_DRM) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }

    memset(&resp, 0, sizeof(resp));
    resp.hdr.type = VIRTIO_GPU_RESP_OK_CAPSET;
    resp.wire.wire_format_version = 1;
    resp.wire.context_type = VIRTGPU_DRM_CONTEXT_KBASE;
    vkbase_device_get_capset(k->vkdev, &resp.wire.kbase);
    resp.wire.version_major = resp.wire.kbase.uapi_major;
    resp.wire.version_minor = resp.wire.kbase.uapi_minor;

    virtio_gpu_ctrl_response(g, cmd, &resp.hdr, sizeof(resp));
}

static void vkbase_cmd_ctx_create(VirtIOGPU *g,
                                  struct virtio_gpu_ctrl_command *cmd)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    struct virtio_gpu_ctx_create cc;
    char name[65];

    VIRTIO_GPU_FILL_CMD(cc);

    uint32_t ctx_id = cc.hdr.ctx_id;
    if (g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(ctx_id))) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID;
        return;
    }

    size_t nlen = MIN(cc.nlen, sizeof(cc.debug_name));
    memcpy(name, cc.debug_name, nlen);
    name[nlen] = '\0';

    struct vkbase_context *ctx = vkbase_ctx_create(k->vkdev, ctx_id, name);
    if (!ctx) {
        gz_report("virtio-kbase: failed to create ctx %u (%s)", ctx_id, name);
        cmd->error = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }

    g_hash_table_insert(k->ctxs, GUINT_TO_POINTER(ctx_id), ctx);
}

static void vkbase_cmd_ctx_destroy(VirtIOGPU *g,
                                   struct virtio_gpu_ctrl_command *cmd)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    struct virtio_gpu_ctx_destroy cd;

    VIRTIO_GPU_FILL_CMD(cd);

    uint32_t ctx_id = cd.hdr.ctx_id;
    /* Complete any pending async fences before destroying the context */
    vkbase_cancel_fences_for_ctx(k, ctx_id, false, true);

    /* BUG-002: release any cached scanout dmabufs tied to this ctx while
     * keeping res_map entries alive until Guest sends RESOURCE_UNREF
     * (Linux virtio-gpu issues RESOURCE_UNREF after CTX_DESTROY). */
    if (k->res_map) {
        GHashTableIter it;
        gpointer key, val;
        g_hash_table_iter_init(&it, k->res_map);
        while (g_hash_table_iter_next(&it, &key, &val)) {
            struct vkbase_res_entry *e = val;
            if (e->ctx_id == ctx_id) {
                /* Keep host_dmabuf_fd alive if another context still holds
                 * this shared resource; only drop legacy ctx-owned scanouts. */
                if (!e->is_dma_heap) {
                    vkbase_res_release_dmabuf(k, e);
                }
                e->ctx_id = 0;
            }
            if (e->owner_ctx_id == ctx_id) {
                e->owner_ctx_id = 0;
            }
        }
    }

    g_hash_table_remove(k->ctxs, GUINT_TO_POINTER(ctx_id));
}

static void vkbase_cmd_create_blob(VirtIOGPU *g,
                                   struct virtio_gpu_ctrl_command *cmd)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    struct virtio_gpu_resource_create_blob cblob;

    VIRTIO_GPU_FILL_CMD(cblob);

    if (cblob.resource_id == 0 ||
        g_hash_table_lookup(k->res_map, GUINT_TO_POINTER(cblob.resource_id))) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        return;
    }

    struct vkbase_res_entry *entry = g_new0(struct vkbase_res_entry, 1);
    entry->res_id = cblob.resource_id;
    entry->ctx_id = cblob.hdr.ctx_id;
    entry->blob_mem = cblob.blob_mem;
    entry->blob_id = cblob.blob_id;
    entry->size = cblob.size;
    entry->host_dmabuf_fd = -1;

    if (cblob.blob_id & VKBASE_BLOB_ID_DMA_HEAP) {
        struct vkbase_context *ctx =
            g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(cblob.hdr.ctx_id));
        uint32_t host_bo_id = (uint32_t)(cblob.blob_id & 0xffffffffu);
        int dmabuf_fd = ctx ? vkbase_ctx_export_bo_dmabuf(ctx, host_bo_id) : -ENOENT;
        if (dmabuf_fd < 0) {
            gz_report("virtio-kbase: create_blob dma_heap export failed ctx=%u bo=%u rc=%d",
                      cblob.hdr.ctx_id, host_bo_id, dmabuf_fd);
            g_free(entry);
            cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            return;
        }
        entry->host_dmabuf_fd = dmabuf_fd;
        entry->is_dma_heap = true;
        entry->owner_ctx_id = cblob.hdr.ctx_id;
        int bret = vkbase_ctx_bind_dmabuf_res(ctx, entry->res_id, dmabuf_fd,
                                              entry->size, host_bo_id);
        if (bret < 0) {
            close(dmabuf_fd);
            g_free(entry);
            cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
            return;
        }
    }

    if (cblob.nr_entries > 0) {
        if (virtio_gpu_create_mapping_iov(g, cblob.nr_entries, sizeof(cblob),
                                          cmd, &entry->addrs, &entry->iov,
                                          &entry->iov_cnt) < 0) {
            if (entry->is_dma_heap && entry->owner_ctx_id) {
                struct vkbase_context *ctx =
                    g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(entry->owner_ctx_id));
                if (ctx) {
                    vkbase_ctx_unbind_dmabuf_res(ctx, entry->res_id);
                }
            }
            if (entry->host_dmabuf_fd >= 0) {
                close(entry->host_dmabuf_fd);
            }
            g_free(entry);
            cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
            return;
        }
    }

    g_hash_table_insert(k->res_map, GUINT_TO_POINTER(entry->res_id), entry);
}

static void vkbase_cmd_map_blob(VirtIOGPU *g,
                                struct virtio_gpu_ctrl_command *cmd)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    struct virtio_gpu_resource_map_blob mblob;
    struct virtio_gpu_resp_map_info resp = { 0 };
    struct vkbase_arena_info arena;

    VIRTIO_GPU_FILL_CMD(mblob);

    struct vkbase_res_entry *entry =
        g_hash_table_lookup(k->res_map, GUINT_TO_POINTER(mblob.resource_id));
    if (!entry) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        return;
    }

    vkbase_device_get_arena(k->vkdev, &arena);
    if (mblob.offset > arena.size || entry->size > arena.size - mblob.offset) {
        cmd->error = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
        return;
    }

    if (entry->is_mapped && entry->mapped_offset != mblob.offset) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }

    struct vkbase_context *ctx =
        g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(entry->ctx_id));
    if (ctx && !entry->is_mapped) {
        int ret;
        if (entry->blob_id == 0) {
            ret = vkbase_ctx_set_shmem(ctx, (uint8_t *)arena.host_ptr + mblob.offset,
                                       entry->size);
        } else {
            ret = vkbase_ctx_bind_arena_res(ctx, entry->res_id,
                                            mblob.offset, entry->size);
        }
        if (ret < 0) {
            cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
            return;
        }
    }
    entry->mapped_offset = mblob.offset;
    entry->is_mapped = true;

    /* Single memfd Arena is already mapped once into gzvm: zero MR churn! */
    resp.hdr.type = VIRTIO_GPU_RESP_OK_MAP_INFO;
    if (entry->blob_id != 0 && (entry->blob_id & VKBASE_BLOB_ID_CACHE_WC)) {
        resp.map_info = VIRTIO_GPU_MAP_CACHE_WC;
    } else {
        resp.map_info = VIRTIO_GPU_MAP_CACHE_CACHED;
    }
    virtio_gpu_ctrl_response(g, cmd, &resp.hdr, sizeof(resp));
}

static void vkbase_forget_mapping(VirtIOGPUKbase *k, struct vkbase_res_entry *entry)
{
    if (!entry->is_mapped || !k->ctxs) {
        return;
    }
    if (entry->has_arena_fb) {
        virtio_gpu_disable_scanout_for_resource(VIRTIO_GPU(k), entry->res_id);
        entry->has_arena_fb = false;
    }
    if (entry->blob_id == 0) {
        struct vkbase_arena_info arena;
        struct vkbase_context *ctx =
            g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(entry->ctx_id));
        vkbase_device_get_arena(k->vkdev, &arena);
        vkbase_ctx_clear_shmem(ctx, (uint8_t *)arena.host_ptr + entry->mapped_offset);
    } else {
        GHashTableIter it;
        gpointer val;
        g_hash_table_iter_init(&it, k->ctxs);
        while (g_hash_table_iter_next(&it, NULL, &val)) {
            vkbase_ctx_unbind_arena_res(val, entry->res_id);
        }
    }
    entry->is_mapped = false;
}

static void vkbase_cmd_unmap_blob(VirtIOGPU *g,
                                  struct virtio_gpu_ctrl_command *cmd)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    struct virtio_gpu_resource_unmap_blob ublob;

    VIRTIO_GPU_FILL_CMD(ublob);

    struct vkbase_res_entry *entry =
        g_hash_table_lookup(k->res_map, GUINT_TO_POINTER(ublob.resource_id));
    if (entry) {
        vkbase_forget_mapping(k, entry);
    }
}

static void vkbase_cmd_submit_3d(VirtIOGPU *g,
                                 struct virtio_gpu_ctrl_command *cmd,
                                 bool *async_pending)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    struct virtio_gpu_cmd_submit cs;

    VIRTIO_GPU_FILL_CMD(cs);

    if (vkbase_device_failed(k->vkdev)) {
        cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
        return;
    }

    struct vkbase_context *ctx =
        g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(cs.hdr.ctx_id));
    if (!ctx) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_CONTEXT_ID;
        return;
    }
    if (vkbase_ctx_failed(ctx)) {
        cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
        return;
    }

    if (cs.size == 0 || cs.size > VIRTIO_GPU_MAX_CMD_SUBMIT_SIZE) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }

    uint8_t stack_buf[4096];
    void *buf = (cs.size <= sizeof(stack_buf)) ? stack_buf : g_malloc(cs.size);
    size_t s = iov_to_buf(cmd->elem.out_sg, cmd->elem.out_num,
                          sizeof(cs), buf, cs.size);
    if (s != cs.size) {
        if (buf != stack_buf) {
            g_free(buf);
        }
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }

    int fence_fd = -1;
    int64_t start = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
    int ret = vkbase_ctx_submit_ccmd(ctx, buf, cs.size, &fence_fd);
    int64_t elapsed = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) - start;

    if (elapsed >= 1000) {
        gz_report("virtio-kbase: slow submit ctx=%u fence=%" PRIu64
                  " took %" PRId64 " ms ret=%d async=%d",
                  cs.hdr.ctx_id, (uint64_t)cs.hdr.fence_id, elapsed, ret,
                  fence_fd >= 0);
    }
    if (buf != stack_buf) {
        g_free(buf);
    }

    if (ret < 0) {
        if (fence_fd >= 0) {
            close(fence_fd);
        }
        cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
        return;
    }

    if (fence_fd >= 0) {
        if (!(cmd->cmd_hdr.flags & VIRTIO_GPU_FLAG_FENCE)) {
            vkbase_ctx_fail(ctx, "missing virtio fence flag");
            cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            close(fence_fd);
            return;
        }
        /* Keep cmd->finished = false so virtio_gpu_process_cmdq() places cmd
         * onto g->fenceq instead of freeing it immediately! */
        struct vkbase_async_fence *af = g_new0(struct vkbase_async_fence, 1);
        af->g = g;
        af->k = k;
        af->cmd = cmd;
        af->ctx_id = cs.hdr.ctx_id;
        af->fence_fd = fence_fd;
        af->timer = timer_new_ms(QEMU_CLOCK_REALTIME,
                                 vkbase_fence_timeout_cb, af);
        int64_t now = qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        af->deadline_ms = now + 15000;
        timer_mod(af->timer, now + VKBASE_FENCE_POLL_MS);
        QLIST_INSERT_HEAD(&k->async_fences, af, next);
        *async_pending = true;
        qemu_set_fd_handler(fence_fd, vkbase_fence_ready_cb, NULL, af);
    }
}

static void vkbase_res_release_dmabuf(VirtIOGPUKbase *k,
                                      struct vkbase_res_entry *entry)
{
    VirtIOGPUBase *b = VIRTIO_GPU_BASE(k);

    if (!entry->dmabuf) {
        return;
    }
    for (int i = 0; i < b->conf.max_outputs; i++) {
        if (k->scanout_dmabuf[i] == entry->dmabuf) {
            if (b->scanout[i].con && qemu_console_has_gl(b->scanout[i].con)) {
                qemu_console_gl_scanout_disable(b->scanout[i].con);
            }
            k->scanout_dmabuf[i] = NULL;
            b->scanout[i].resource_id = 0;
        }
    }
    if (b->scanout[0].con && qemu_console_has_gl(b->scanout[0].con)) {
        qemu_console_gl_release_dmabuf(b->scanout[0].con, entry->dmabuf);
    }
    qemu_dmabuf_free(entry->dmabuf);
    entry->dmabuf = NULL;
}

static void vkbase_res_cleanup(VirtIOGPUKbase *k,
                               struct vkbase_res_entry *entry)
{
    vkbase_forget_mapping(k, entry);
    vkbase_res_release_dmabuf(k, entry);
    if (entry->is_dma_heap && k->ctxs) {
        GHashTableIter it;
        gpointer val;
        g_hash_table_iter_init(&it, k->ctxs);
        while (g_hash_table_iter_next(&it, NULL, &val)) {
            vkbase_ctx_unbind_dmabuf_res(val, entry->res_id);
        }
    }
    if (entry->host_dmabuf_fd >= 0) {
        close(entry->host_dmabuf_fd);
        entry->host_dmabuf_fd = -1;
    }
    entry->is_dma_heap = false;
    if (entry->iov) {
        virtio_gpu_cleanup_mapping_iov(VIRTIO_GPU(k),
                                       entry->iov, entry->iov_cnt);
        entry->iov = NULL;
        entry->iov_cnt = 0;
    }
    g_clear_pointer(&entry->addrs, g_free);
    entry->has_guest_fb = false;
}

static uint32_t vkbase_virtio_fmt_to_drm_fourcc(uint32_t fmt)
{
    switch (fmt) {
    case VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM:
        return DRM_FORMAT_ARGB8888;
    case VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM:
        return DRM_FORMAT_XRGB8888;
    case VIRTIO_GPU_FORMAT_R8G8B8A8_UNORM:
        return DRM_FORMAT_ABGR8888;
    case VIRTIO_GPU_FORMAT_R8G8B8X8_UNORM:
        return DRM_FORMAT_XBGR8888;
    case VIRTIO_GPU_FORMAT_A8R8G8B8_UNORM:
        return DRM_FORMAT_BGRA8888;
    case VIRTIO_GPU_FORMAT_X8R8G8B8_UNORM:
        return DRM_FORMAT_BGRX8888;
    default:
        return DRM_FORMAT_XRGB8888;
    }
}

static void vkbase_attach_scanout_fence(VirtIOGPUKbase *k,
                                        struct vkbase_res_entry *entry)
{
    if (!k || !k->ctxs || !entry) {
        return;
    }
    struct vkbase_context *ctx = entry->owner_ctx_id
        ? g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(entry->owner_ctx_id))
        : NULL;
    if (ctx && !vkbase_ctx_failed(ctx)) {
        int fence_fd = -1;
        if (vkbase_ctx_get_sync_fence(ctx, &fence_fd) == 0 && fence_fd >= 0) {
            agl_set_pending_fence(fence_fd);
        }
    }
}

static bool vkbase_sync_arena_for_display(VirtIOGPUKbase *k,
                                          uint64_t fb_off,
                                          uint64_t fb_bytes)
{
    struct vkbase_arena_info arena;
    vkbase_device_get_arena(k->vkdev, &arena);
    if (!fb_bytes || fb_off > arena.size || fb_bytes > arena.size - fb_off ||
        vkbase_device_failed(k->vkdev)) {
        return false;
    }

    /* KMS and the rendering client can use different contexts; skip failed ones. */
    if (k->ctxs) {
        GHashTableIter it;
        gpointer val;
        struct timespec ts;
        if (clock_gettime(CLOCK_MONOTONIC, &ts) < 0) {
            return false;
        }
        uint64_t deadline = (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec + 16000000;
        g_hash_table_iter_init(&it, k->ctxs);
        while (g_hash_table_iter_next(&it, NULL, &val)) {
            if (vkbase_ctx_failed(val)) {
                continue;
            }
            if (vkbase_ctx_drain_until(val, deadline) < 0) {
                return false;
            }
        }
    }
    if (vkbase_device_failed(k->vkdev)) {
        return false;
    }
    vkbase_arena_invalidate_cpu(k->vkdev, fb_off, fb_bytes);
    return true;
}

static void vkbase_copy_guest_blob_rect(struct vkbase_res_entry *entry,
                                        DisplaySurface *ds,
                                        uint32_t x, uint32_t y,
                                        uint32_t w, uint32_t h)
{
    if (!entry->iov || !entry->has_guest_fb || !ds) {
        return;
    }
    uint32_t sw = surface_width(ds);
    uint32_t sh = surface_height(ds);
    if (x >= sw || y >= sh) {
        return;
    }
    if (w > sw - x) {
        w = sw - x;
    }
    if (h > sh - y) {
        h = sh - y;
    }
    if (!w || !h) {
        return;
    }

    uint32_t bpp = PIXMAN_FORMAT_BPP(entry->guest_fb.format) / 8;
    if (!bpp) {
        bpp = 4;
    }
    uint8_t *dst = surface_data(ds);
    uint32_t dst_stride = surface_stride(ds);
    uint32_t src_stride = entry->guest_fb.stride;
    size_t row_bytes = (size_t)w * bpp;

    for (uint32_t row = 0; row < h; row++) {
        uint64_t row_off = (uint64_t)(y + row) * src_stride + (uint64_t)x * bpp;
        if (entry->guest_fb.offset > entry->size ||
            row_off > entry->size - entry->guest_fb.offset ||
            row_bytes > entry->size - entry->guest_fb.offset - row_off) {
            break;
        }
        size_t src_off = (size_t)(entry->guest_fb.offset + row_off);
        uint8_t *dst_row = dst + (size_t)(y + row) * dst_stride +
                           (size_t)x * bpp;
        iov_to_buf(entry->iov, entry->iov_cnt, src_off, dst_row, row_bytes);
    }
}

static void vkbase_set_dmabuf_scanout(VirtIOGPUKbase *k,
                                      struct virtio_gpu_scanout *scanout,
                                      const struct virtio_gpu_set_scanout_blob *ss,
                                      QemuDmaBuf *dmabuf)
{
    /* The console owns ds and may free it during resize. Force the next
     * software scanout to install a fresh surface, even at the same size. */
    scanout->ds = NULL;
    if (!k->scanout_dmabuf[ss->scanout_id] ||
        scanout->width != ss->r.width || scanout->height != ss->r.height) {
        qemu_console_resize(scanout->con, ss->r.width, ss->r.height);
    }
    k->scanout_dmabuf[ss->scanout_id] = dmabuf;
    scanout->resource_id = ss->resource_id;
    scanout->width = ss->r.width;
    scanout->height = ss->r.height;
}

static void vkbase_cmd_set_scanout_blob(VirtIOGPU *g,
                                        struct virtio_gpu_ctrl_command *cmd)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    VirtIOGPUBase *b = VIRTIO_GPU_BASE(g);
    struct virtio_gpu_set_scanout_blob ss;
    static uint32_t last_mode = 0;

    VIRTIO_GPU_FILL_CMD(ss);

    if (ss.scanout_id >= b->conf.max_outputs) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_SCANOUT_ID;
        return;
    }

    struct virtio_gpu_scanout *scanout = &b->scanout[ss.scanout_id];
    if (ss.resource_id == 0) {
        /* dma-bufs stay cached in their res entry until RESOURCE_UNREF */
        k->scanout_dmabuf[ss.scanout_id] = NULL;
        virtio_gpu_disable_scanout(g, ss.scanout_id);
        return;
    }

    struct vkbase_res_entry *entry =
        g_hash_table_lookup(k->res_map, GUINT_TO_POINTER(ss.resource_id));
    if (!entry) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
        return;
    }

    /*
     * Path 1a: Zero-copy Host dma_heap resource (VKBASE_BLOB_ID_DMA_HEAP).
     * Zero Arena usage, zero CPU cache flush, zero glTexSubImage2D upload;
     * GPU-to-GPU sync via EGL_ANDROID_native_fence_sync on agl-present thread.
     */
    if (entry->is_dma_heap && entry->host_dmabuf_fd >= 0) {
        uint32_t offset = ss.offsets[0];
        uint32_t stride = ss.strides[0] ? ss.strides[0] : (ss.width * 4);
        uint32_t fourcc = vkbase_virtio_fmt_to_drm_fourcc(ss.format);
        uint64_t modifier = entry->has_scanout_modifier
            ? entry->scanout_modifier
            : DRM_FORMAT_MOD_LINEAR;

        /* Honor explicit compressed modifiers (e.g. AFBC) bound by Guest via
         * VKBASE_CCMD_SCANOUT_BIND for this dma_heap resource, and cache on
         * entry so it survives owner_ctx_id exit. */
        struct vkbase_context *owner_ctx = entry->owner_ctx_id
            ? g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(entry->owner_ctx_id))
            : (entry->ctx_id ? g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(entry->ctx_id)) : NULL);
        struct vkbase_scanout_info sc_meta;
        if (owner_ctx &&
            vkbase_ctx_get_scanout(owner_ctx, ss.resource_id, &sc_meta) == 0 &&
            sc_meta.modifier != DRM_FORMAT_MOD_INVALID) {
            modifier = sc_meta.modifier;
            entry->has_scanout_modifier = true;
            entry->scanout_modifier = modifier;
        }

        uint32_t key[8] = { ss.r.x, ss.r.y, ss.r.width, ss.r.height,
                            offset, stride,
                            (uint32_t)(modifier & 0xffffffffu),
                            (uint32_t)(modifier >> 32) };

        if (!ss.r.width || !ss.r.height || !ss.width || !ss.height ||
            (uint64_t)ss.r.x + ss.r.width > ss.width ||
            (uint64_t)ss.r.y + ss.r.height > ss.height) {
            cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            return;
        }

        if (!entry->dmabuf || memcmp(entry->dmabuf_key, key, sizeof(key))) {
            vkbase_res_release_dmabuf(k, entry);
            int dup_fd = dup(entry->host_dmabuf_fd);
            if (dup_fd < 0) {
                cmd->error = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
                return;
            }
            entry->dmabuf = qemu_dmabuf_new(ss.r.width, ss.r.height,
                                            &offset, &stride,
                                            ss.r.x, ss.r.y,
                                            ss.width, ss.height,
                                            fourcc, modifier,
                                            &dup_fd, 1, false, false);
            memcpy(entry->dmabuf_key, key, sizeof(key));
        }

        vkbase_set_dmabuf_scanout(k, scanout, &ss, entry->dmabuf);
        if (last_mode != 4) {
            gz_report("virtio-kbase: scanout_blob mode=dma_heap_zerocopy %ux%u fmt=0x%x fourcc=0x%x stride=%u mod=0x%" PRIx64,
                      ss.r.width, ss.r.height, ss.format, fourcc, stride, modifier);
            last_mode = 4;
        }
        if (qemu_console_has_gl(scanout->con)) {
            vkbase_attach_scanout_fence(k, entry);
            qemu_console_gl_scanout_dmabuf(scanout->con, entry->dmabuf);
        }
        return;
    }

    struct vkbase_context *ctx =
        g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(entry->ctx_id));
    struct vkbase_scanout_info sc;
    if (ctx && vkbase_ctx_get_scanout(ctx, ss.resource_id, &sc) == 0) {
        uint32_t offset = ss.offsets[0];
        uint32_t stride = ss.strides[0] ? ss.strides[0] : sc.stride;
        uint32_t key[8] = { ss.r.x, ss.r.y, ss.r.width, ss.r.height,
                            offset, stride,
                            (uint32_t)(sc.modifier & 0xffffffffu),
                            (uint32_t)(sc.modifier >> 32) };

        if (!ss.r.width || !ss.r.height ||
            (uint64_t)ss.r.x + ss.r.width > sc.width ||
            (uint64_t)ss.r.y + ss.r.height > sc.height) {
            cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
            return;
        }

        if (!entry->dmabuf || memcmp(entry->dmabuf_key, key, sizeof(key))) {
            vkbase_res_release_dmabuf(k, entry);
            int dup_fd = dup(sc.dmabuf_fd);
            if (dup_fd < 0) {
                cmd->error = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
                return;
            }
            /*
             * Vulkan/GBM buffers are stored top row first, like the 2D guest
             * framebuffer; QEMU's convention for that is y0_top = false
             * (matches virtio-gpu-udmabuf.c). true rendered upside down.
             */
            entry->dmabuf = qemu_dmabuf_new(ss.r.width, ss.r.height,
                                            &offset, &stride,
                                            ss.r.x, ss.r.y,
                                            sc.width, sc.height,
                                            sc.fourcc, sc.modifier,
                                            &dup_fd, 1, false, false);
            memcpy(entry->dmabuf_key, key, sizeof(key));
        }

        vkbase_set_dmabuf_scanout(k, scanout, &ss, entry->dmabuf);
        if (last_mode != 1) {
            gz_report("virtio-kbase: scanout_blob mode=dma_heap %ux%u fmt=0x%x",
                      ss.r.width, ss.r.height, sc.fourcc);
            last_mode = 1;
        }
        if (qemu_console_has_gl(scanout->con)) {
            qemu_console_gl_scanout_dmabuf(scanout->con, entry->dmabuf);
        }
        return;
    }

    struct virtio_gpu_framebuffer fb;
    if (!virtio_gpu_scanout_blob_to_fb(&fb, &ss, entry->size)) {
        cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
        return;
    }

    if (k->scanout_dmabuf[ss.scanout_id]) {
        k->scanout_dmabuf[ss.scanout_id] = NULL;
        if (qemu_console_has_gl(scanout->con)) {
            qemu_console_gl_scanout_disable(scanout->con);
        }
    }

    /*
     * Path 2: Host-Visible Arena blob scanouts (e.g., Guest Wayland/KMS
     * direct-scanout of an exported PanVK Arena dma-buf): drain GPU writes
     * and invalidate Host CPU cache before AGL reads pixels.
     */
    if (entry->is_mapped) {
        struct vkbase_arena_info arena;
        vkbase_device_get_arena(k->vkdev, &arena);
        uint64_t fb_off = entry->mapped_offset + fb.offset;
        uint64_t fb_bytes = (uint64_t)fb.stride * ss.r.height;
        if (!vkbase_sync_arena_for_display(k, fb_off, fb_bytes)) {
            cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
            return;
        }
        uint8_t *data = (uint8_t *)arena.host_ptr + fb_off;

        entry->arena_fb = fb;
        entry->has_arena_fb = true;

        bool switched = false;
        if (!scanout->ds ||
            surface_data(scanout->ds) != data ||
            surface_width(scanout->ds) != ss.r.width ||
            surface_height(scanout->ds) != ss.r.height ||
            surface_stride(scanout->ds) != fb.stride ||
            surface_format(scanout->ds) != fb.format) {
            DisplaySurface *ds = qemu_create_displaysurface_from(
                ss.r.width, ss.r.height, fb.format, fb.stride, data);
            scanout->ds = ds;
            qemu_console_set_surface(scanout->con, ds);
            switched = true;
        }
        scanout->resource_id = ss.resource_id;
        scanout->width = ss.r.width;
        scanout->height = ss.r.height;
        if (last_mode != 2) {
            gz_report("virtio-kbase: scanout_blob mode=arena %ux%u fmt=0x%x",
                      ss.r.width, ss.r.height, fb.format);
            last_mode = 2;
        }
        /* qemu_console_set_surface already schedules a full AGL frame; avoid
         * firing a redundant update_full that marks it stale and drops it. */
        if (!switched) {
            qemu_console_update_full(scanout->con);
        }
        return;
    }

    /*
     * Path 3: Guest-RAM blob scanouts (VIRTIO_GPU_BLOB_MEM_GUEST, e.g. dumb
     * buffers / fb0 / kms_swrast / softpipe) without requiring host udmabuf.
     */
    if (entry->iov && entry->iov_cnt > 0) {
        entry->guest_fb = fb;
        entry->has_guest_fb = true;
        if (!scanout->ds ||
            surface_width(scanout->ds) != ss.r.width ||
            surface_height(scanout->ds) != ss.r.height ||
            surface_format(scanout->ds) != fb.format) {
            pixman_image_t *img = pixman_image_create_bits(
                fb.format, ss.r.width, ss.r.height, NULL, fb.stride);
            if (!img) {
                cmd->error = VIRTIO_GPU_RESP_ERR_OUT_OF_MEMORY;
                return;
            }
            DisplaySurface *ds = qemu_create_displaysurface_pixman(img);
            pixman_image_unref(img);
            scanout->ds = ds;
            qemu_console_set_surface(scanout->con, ds);
        }
        scanout->resource_id = ss.resource_id;
        scanout->width = ss.r.width;
        scanout->height = ss.r.height;
        vkbase_copy_guest_blob_rect(entry, scanout->ds,
                                    0, 0, ss.r.width, ss.r.height);
        if (last_mode != 3) {
            gz_report("virtio-kbase: scanout_blob mode=guest_ram %ux%u fmt=0x%x",
                      ss.r.width, ss.r.height, fb.format);
            last_mode = 3;
        }
        qemu_console_update_full(scanout->con);
        return;
    }

    gz_report("virtio-kbase: scanout_blob rejected res=%u mem=%u mapped=%d iov=%u",
              ss.resource_id, entry->blob_mem, entry->is_mapped, entry->iov_cnt);
    cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_RESOURCE_ID;
}

static void vkbase_process_cmd(VirtIOGPU *g,
                               struct virtio_gpu_ctrl_command *cmd)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);
    VirtIOGPUBase *b = VIRTIO_GPU_BASE(g);
    bool async_pending = false;

    VIRTIO_GPU_FILL_CMD(cmd->cmd_hdr);
    virtio_gpu_ctrl_hdr_bswap(&cmd->cmd_hdr);

    switch (cmd->cmd_hdr.type) {
    case VIRTIO_GPU_CMD_GET_CAPSET_INFO:
        vkbase_cmd_get_capset_info(g, cmd);
        break;
    case VIRTIO_GPU_CMD_GET_CAPSET:
        vkbase_cmd_get_capset(g, cmd);
        break;
    case VIRTIO_GPU_CMD_CTX_CREATE:
        vkbase_cmd_ctx_create(g, cmd);
        break;
    case VIRTIO_GPU_CMD_CTX_DESTROY:
        vkbase_cmd_ctx_destroy(g, cmd);
        break;
    case VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE: {
        struct virtio_gpu_ctx_resource att;
        VIRTIO_GPU_FILL_CMD(att);
        struct vkbase_context *ctx =
            g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(att.hdr.ctx_id));
        struct vkbase_res_entry *entry =
            g_hash_table_lookup(k->res_map, GUINT_TO_POINTER(att.resource_id));
        if (ctx && entry) {
            if (entry->is_dma_heap && entry->host_dmabuf_fd >= 0) {
                uint32_t owner_bo = (att.hdr.ctx_id == entry->owner_ctx_id)
                    ? (uint32_t)(entry->blob_id & 0xffffffffu)
                    : 0;
                if (vkbase_ctx_bind_dmabuf_res(ctx, entry->res_id,
                                               entry->host_dmabuf_fd,
                                               entry->size, owner_bo) < 0) {
                    cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
                }
            } else if (entry->is_mapped && entry->blob_id != 0) {
                if (vkbase_ctx_bind_arena_res(ctx, entry->res_id,
                                              entry->mapped_offset, entry->size) < 0) {
                    cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
                }
            }
        }
        break;
    }
    case VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE: {
        struct virtio_gpu_ctx_resource det;
        VIRTIO_GPU_FILL_CMD(det);
        struct vkbase_context *ctx =
            g_hash_table_lookup(k->ctxs, GUINT_TO_POINTER(det.hdr.ctx_id));
        if (ctx) {
            vkbase_ctx_unbind_arena_res(ctx, det.resource_id);
            vkbase_ctx_unbind_dmabuf_res(ctx, det.resource_id);
        }
        break;
    }
    case VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB:
        vkbase_cmd_create_blob(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB:
        vkbase_cmd_map_blob(g, cmd);
        break;
    case VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB:
        vkbase_cmd_unmap_blob(g, cmd);
        break;
    case VIRTIO_GPU_CMD_SUBMIT_3D:
        vkbase_cmd_submit_3d(g, cmd, &async_pending);
        break;
    case VIRTIO_GPU_CMD_SET_SCANOUT: {
        struct virtio_gpu_set_scanout ss;
        VIRTIO_GPU_FILL_CMD(ss);
        virtio_gpu_bswap_32(&ss, sizeof(ss));
        virtio_gpu_simple_process_cmd(g, cmd);
        if (!cmd->error && ss.scanout_id < b->conf.max_outputs) {
            /* A later unref of the old blob must not disable the 2D output. */
            k->scanout_dmabuf[ss.scanout_id] = NULL;
            if (b->scanout[0].resource_id && ramfb_active(b->boot_fb)) {
                ramfb_disable(b->boot_fb);
            }
        }
        return;
    }
    case VIRTIO_GPU_CMD_SET_SCANOUT_BLOB:
        vkbase_cmd_set_scanout_blob(g, cmd);
        if (!cmd->error && b->scanout[0].resource_id && ramfb_active(b->boot_fb)) {
            ramfb_disable(b->boot_fb);
        }
        break;
    case VIRTIO_GPU_CMD_RESOURCE_UNREF: {
        struct virtio_gpu_resource_unref unref;
        VIRTIO_GPU_FILL_CMD(unref);
        struct vkbase_res_entry *e =
            g_hash_table_lookup(k->res_map, GUINT_TO_POINTER(unref.resource_id));
        if (e) {
            vkbase_res_cleanup(k, e);
            g_hash_table_remove(k->res_map, GUINT_TO_POINTER(unref.resource_id));
            break;
        }
        virtio_gpu_simple_process_cmd(g, cmd);
        return;
    }
    case VIRTIO_GPU_CMD_RESOURCE_FLUSH: {
        struct virtio_gpu_resource_flush rf;
        VIRTIO_GPU_FILL_CMD(rf);
        struct vkbase_res_entry *e =
            g_hash_table_lookup(k->res_map, GUINT_TO_POINTER(rf.resource_id));
        if (e) {
            for (int i = 0; i < b->conf.max_outputs; i++) {
                if (b->scanout[i].resource_id == rf.resource_id) {
                    if (k->scanout_dmabuf[i]) {
                        if (qemu_console_has_gl(b->scanout[i].con)) {
                            vkbase_attach_scanout_fence(k, e);
                            qemu_console_gl_update(b->scanout[i].con,
                                                   rf.r.x, rf.r.y,
                                                   rf.r.width, rf.r.height);
                        }
                    } else {
                        if (e->is_mapped && e->has_arena_fb) {
                            if (rf.r.y >= b->scanout[i].height ||
                                rf.r.height > b->scanout[i].height - rf.r.y ||
                                rf.r.x >= b->scanout[i].width ||
                                rf.r.width > b->scanout[i].width - rf.r.x) {
                                cmd->error = VIRTIO_GPU_RESP_ERR_INVALID_PARAMETER;
                                break;
                            }
                            uint64_t row_off = e->mapped_offset +
                                e->arena_fb.offset +
                                (uint64_t)rf.r.y * e->arena_fb.stride;
                            uint64_t row_bytes =
                                (uint64_t)rf.r.height * e->arena_fb.stride;
                            if (!vkbase_sync_arena_for_display(k, row_off, row_bytes)) {
                                cmd->error = VIRTIO_GPU_RESP_ERR_UNSPEC;
                                break;
                            }
                        } else if (e->iov && e->has_guest_fb && b->scanout[i].ds) {
                            vkbase_copy_guest_blob_rect(e, b->scanout[i].ds,
                                                        rf.r.x, rf.r.y,
                                                        rf.r.width, rf.r.height);
                        }
                        qemu_console_update(b->scanout[i].con,
                                            rf.r.x, rf.r.y,
                                            rf.r.width, rf.r.height);
                    }
                }
            }
            break;
        }
        virtio_gpu_simple_process_cmd(g, cmd);
        return;
    }
    default:
        /* Standard 2D commands (GET_DISPLAY_INFO, CREATE_2D, TRANSFER_2D, etc.) */
        virtio_gpu_simple_process_cmd(g, cmd);
        return;
    }

    if (!cmd->finished && !async_pending) {
        virtio_gpu_ctrl_response_nodata(g, cmd, cmd->error ? cmd->error :
                                        VIRTIO_GPU_RESP_OK_NODATA);
    }
}

static void vkbase_ctx_free_cb(gpointer data)
{
    vkbase_ctx_destroy((struct vkbase_context *)data);
}

static void virtio_gpu_kbase_realize(DeviceState *qdev, Error **errp)
{
    VirtIOGPUBase *b = VIRTIO_GPU_BASE(qdev);
    VirtIOGPU *g = VIRTIO_GPU(b);
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(g);

    uint64_t arena_size = b->conf.hostmem ? b->conf.hostmem
                                          : (256ULL * 1024 * 1024);
    struct vkbase_config cfg = {
        .mali_dev_path = k->mali_dev ? k->mali_dev : "/dev/mali0",
        .dma_heap_path = "/dev/dma_heap/system",
        .arena_size = arena_size,
        .vram_size = k->vram_size,
        .try_io_coherent = k->io_coherent,
    };

    if (!k->io_coherent) {
        error_setg(errp, "virtio-kbase requires coherent USER_BUFFER GPU mappings");
        return;
    }
    k->vkdev = vkbase_device_create(&cfg);
    if (!k->vkdev) {
        error_setg(errp, "virtio-kbase: failed to initialize Mali kbase device (%s)",
                   cfg.mali_dev_path);
        return;
    }

    QLIST_INIT(&k->async_fences);
    k->ctxs = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                    NULL, vkbase_ctx_free_cb);
    k->res_map = g_hash_table_new_full(g_direct_hash, g_direct_equal,
                                       NULL, g_free);

    /* Advertise VIRGL + CONTEXT_INIT + BLOB_RESOURCES + 1 DRM capset */
    b->conf.flags |= (1u << VIRTIO_GPU_FLAG_VIRGL_ENABLED) |
                     (1u << VIRTIO_GPU_FLAG_CONTEXT_INIT_ENABLED) |
                     (1u << VIRTIO_GPU_FLAG_BLOB_ENABLED);
    b->conf.hostmem = arena_size;
    b->virtio_config.num_capsets = 1;

    /* Map the single fixed memfd Arena ONCE into hostmem (1 gzvm memslot) */
    struct vkbase_arena_info arena;
    vkbase_device_get_arena(k->vkdev, &arena);
    memory_region_init_ram_ptr(&k->arena_mr, OBJECT(k),
                               "virtio-kbase-arena",
                               arena.size, arena.host_ptr);
    memory_region_add_subregion(&b->hostmem, 0, &k->arena_mr);

    if (k->ramfb) {
        b->boot_fb = ramfb_setup(false, errp);
        if (!b->boot_fb) {
            return;
        }
    }
    virtio_gpu_device_realize(qdev, errp);
}

static void virtio_gpu_kbase_unrealize(DeviceState *qdev)
{
    VirtIOGPUBase *b = VIRTIO_GPU_BASE(qdev);
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(qdev);

    vkbase_cancel_fences_for_ctx(k, 0, true, false);

    if (k->res_map) {
        GHashTableIter it;
        gpointer val;

        g_hash_table_iter_init(&it, k->res_map);
        while (g_hash_table_iter_next(&it, NULL, &val)) {
            vkbase_res_cleanup(k, val);
        }
    }
    for (int i = 0; i < b->conf.max_outputs; i++) {
        k->scanout_dmabuf[i] = NULL;
    }

    if (k->ctxs) {
        g_hash_table_destroy(k->ctxs);
        k->ctxs = NULL;
    }
    if (k->res_map) {
        g_hash_table_destroy(k->res_map);
        k->res_map = NULL;
    }
    if (k->vkdev) {
        vkbase_device_destroy(k->vkdev);
        k->vkdev = NULL;
    }
}

static const Property virtio_gpu_kbase_properties[] = {
    DEFINE_PROP_BOOL("ramfb", VirtIOGPUKbase, ramfb, false),
    DEFINE_PROP_STRING("mali_dev", VirtIOGPUKbase, mali_dev),
    /* Default true: MTK Dimensity 9400 Mali-G925 ACE-Lite snoops CPU caches
     * for USER_BUFFER Arena imports (BASE_MEM_COHERENT_SYSTEM). Timeline L2
     * visibility is handled explicitly by post_clean_timeline_l2 in PanVK. */
    DEFINE_PROP_BOOL("io_coherent", VirtIOGPUKbase, io_coherent, true),
    /* 0 = auto/unlimited Host GPU-only VRAM (Heap 0); >0 = explicit VRAM cap. */
    DEFINE_PROP_SIZE("vram", VirtIOGPUKbase, vram_size, 0),
};

static void vkbase_gl_flushed(VirtIOGPUBase *b)
{
    VirtIOGPU *g = VIRTIO_GPU(b);
    /* Do NOT call virtio_gpu_process_fenceq(g) here: g->fenceq entries are
     * owned by vkbase_async_fence and retired individually by KCPU sync_file. */
    virtio_gpu_process_cmdq(g);
}

static void (*vkbase_parent_reset)(VirtIODevice *vdev);

static void virtio_gpu_kbase_reset(VirtIODevice *vdev)
{
    VirtIOGPUKbase *k = VIRTIO_GPU_KBASE(vdev);
    VirtIOGPUBase *b = VIRTIO_GPU_BASE(vdev);

    /* Cancel all pending async KCPU fences BEFORE parent virtio_gpu_reset()
     * frees g->fenceq entries (prevents UAF/double-free on VM reboot/reset). */
    vkbase_cancel_fences_for_ctx(k, 0, true, false);

    if (k->res_map) {
        GHashTableIter it;
        gpointer val;
        g_hash_table_iter_init(&it, k->res_map);
        while (g_hash_table_iter_next(&it, NULL, &val)) {
            vkbase_res_cleanup(k, val);
        }
        g_hash_table_remove_all(k->res_map);
    }
    if (k->ctxs) {
        g_hash_table_remove_all(k->ctxs);
    }
    for (int i = 0; i < b->conf.max_outputs; i++) {
        k->scanout_dmabuf[i] = NULL;
    }
    k->fence_failed = false;

    if (vkbase_parent_reset) {
        vkbase_parent_reset(vdev);
    }
}

static void virtio_gpu_kbase_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    VirtioDeviceClass *vdc = VIRTIO_DEVICE_CLASS(klass);
    VirtIOGPUBaseClass *vbc = VIRTIO_GPU_BASE_CLASS(klass);
    VirtIOGPUClass *vgc = VIRTIO_GPU_CLASS(klass);

    vbc->gl_flushed = vkbase_gl_flushed;
    vgc->process_cmd = vkbase_process_cmd;
    vdc->realize = virtio_gpu_kbase_realize;
    vdc->unrealize = virtio_gpu_kbase_unrealize;
    vkbase_parent_reset = vdc->reset;
    vdc->reset = virtio_gpu_kbase_reset;
    device_class_set_props(dc, virtio_gpu_kbase_properties);
}

static const TypeInfo virtio_gpu_kbase_info[] = {
    {
        .name = TYPE_VIRTIO_GPU_KBASE,
        .parent = TYPE_VIRTIO_GPU,
        .instance_size = sizeof(VirtIOGPUKbase),
        .class_init = virtio_gpu_kbase_class_init,
    },
};

DEFINE_TYPES(virtio_gpu_kbase_info)

module_obj(TYPE_VIRTIO_GPU_KBASE);
module_kconfig(VIRTIO_GPU);
module_dep("hw-display-virtio-gpu");
