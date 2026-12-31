/*
 * early boot framebuffer in guest ram
 * configured using fw_cfg
 *
 * Copyright Red Hat, Inc. 2017
 *
 * Author:
 *     Gerd Hoffmann <kraxel@redhat.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/loader.h"
#include "hw/display/ramfb.h"
#include "hw/display/bochs-vbe.h" /* for limits */
#include "ui/console.h"
#include "system/physmem.h"
#include "system/reset.h"
#include "exec/cpu-common.h"

#ifdef GZVM_RAMFB_DIAGNOSTIC
#include "qemu/timer.h"
#include "qemu/cutils.h"
#endif

struct QEMU_PACKED RAMFBCfg {
    uint64_t addr;
    uint32_t fourcc;
    uint32_t flags;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
};

typedef struct RAMFBCfg RAMFBCfg;

struct RAMFBState {
    DisplaySurface *ds;
    uint32_t width, height;
    struct RAMFBCfg cfg;
#ifdef GZVM_RAMFB_DIAGNOSTIC
    QEMUTimer *capture;
    pixman_image_t *image;
#endif
};

#ifdef GZVM_RAMFB_DIAGNOSTIC
/* A single XRGB frame, only for an explicitly requested headless boot test. */
static void ramfb_capture(void *opaque)
{
    RAMFBState *s = opaque;
    pixman_image_t *img = s->image;
    int width = pixman_image_get_width(img);
    int height = pixman_image_get_height(img);
    int fd = open("ramfb.xrgb", O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);

    if (fd >= 0) {
        size_t bytes = (size_t)width * height * 4;
        uint8_t *data = (uint8_t *)pixman_image_get_data(img);
        fprintf(stderr, "ramfb capture %dx%d\n", width, height);
        while (bytes) {
            ssize_t n = write(fd, data, bytes);
            if (n <= 0) {
                break;
            }
            bytes -= n;
            data += n;
        }
        close(fd);
    }
    pixman_image_unref(img);
    s->image = NULL;
    timer_free(s->capture);
    s->capture = NULL;
}

#endif

static void ramfb_unmap_display_surface(pixman_image_t *image, void *unused)
{
    void *data = pixman_image_get_data(image);
    uint32_t size = pixman_image_get_stride(image) *
        pixman_image_get_height(image);
    physical_memory_unmap(data, size, 0, 0);
}

static DisplaySurface *ramfb_create_display_surface(int width, int height,
                                                    pixman_format_code_t format,
                                                    hwaddr stride, hwaddr addr)
{
    DisplaySurface *surface;
    hwaddr size, mapsize, linesize;
    void *data;

    if (width < 16 || width > VBE_DISPI_MAX_XRES ||
        height < 16 || height > VBE_DISPI_MAX_YRES ||
        format == 0 /* unknown format */)
        return NULL;

    linesize = width * PIXMAN_FORMAT_BPP(format) / 8;
    if (stride == 0) {
        stride = linesize;
    }

    mapsize = size = stride * (height - 1) + linesize;
    data = physical_memory_map(addr, &mapsize, false);
    if (size != mapsize) {
        physical_memory_unmap(data, mapsize, 0, 0);
        return NULL;
    }

    surface = qemu_create_displaysurface_from(width, height,
                                              format, stride, data);
    pixman_image_set_destroy_function(surface->image,
                                      ramfb_unmap_display_surface, NULL);

    return surface;
}

static void ramfb_fw_cfg_write(void *dev, off_t offset, size_t len)
{
    RAMFBState *s = dev;
    DisplaySurface *surface;
    uint32_t fourcc, format, width, height;
    hwaddr stride, addr;

    width  = be32_to_cpu(s->cfg.width);
    height = be32_to_cpu(s->cfg.height);
    stride = be32_to_cpu(s->cfg.stride);
    fourcc = be32_to_cpu(s->cfg.fourcc);
    addr   = be64_to_cpu(s->cfg.addr);
    format = qemu_drm_format_to_pixman(fourcc);

    surface = ramfb_create_display_surface(width, height,
                                           format, stride, addr);
    if (!surface) {
        return;
    }

    s->width = width;
    s->height = height;
    qemu_free_displaysurface(s->ds);
    s->ds = surface;
#ifdef GZVM_RAMFB_DIAGNOSTIC
    if (g_strcmp0(getenv("GZVM_CAPTURE_RAMFB"), "1") == 0 &&
        format == PIXMAN_x8r8g8b8 && stride == width * 4 &&
        width <= 3840 && height <= 2160) {
        const char *delay = getenv("GZVM_RAMFB_SECONDS");
        unsigned int seconds = 20;

        if (delay && (qemu_strtoui(delay, NULL, 10, &seconds) ||
                      seconds < 1 || seconds > 300)) {
            seconds = 20;
        }
        if (!s->capture) {
            s->capture = timer_new_ms(QEMU_CLOCK_REALTIME, ramfb_capture, s);
        }
        if (s->image) {
            pixman_image_unref(s->image);
        }
        s->image = pixman_image_ref(s->ds->image);
        timer_mod(s->capture, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + seconds * 1000);
    }
#endif
}

bool ramfb_active(const RAMFBState *s)
{
    return s && s->width && s->height;
}

/* Only a fresh firmware configuration can reacquire the console. */
void ramfb_disable(RAMFBState *s)
{
    s->width = s->height = 0;
    g_clear_pointer(&s->ds, qemu_free_displaysurface);
}

void ramfb_display_update(QemuConsole *con, RAMFBState *s)
{
    if (!s->width || !s->height) {
        return;
    }

    if (s->ds) {
        qemu_console_set_surface(con, s->ds);
        s->ds = NULL;
    }

    /* simple full screen update */
    qemu_console_update_full(con);
}

static int ramfb_post_load(void *opaque, int version_id)
{
    ramfb_fw_cfg_write(opaque, 0, 0);
    return 0;
}

const VMStateDescription ramfb_vmstate = {
    .name = "ramfb",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ramfb_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BUFFER_UNSAFE(cfg, RAMFBState, 0, sizeof(RAMFBCfg)),
        VMSTATE_END_OF_LIST()
    }
};

RAMFBState *ramfb_setup(bool romfile, Error **errp)
{
    FWCfgState *fw_cfg = fw_cfg_find();
    RAMFBState *s;

    if (!fw_cfg || !fw_cfg->dma_enabled) {
        error_setg(errp, "ramfb device requires fw_cfg with DMA");
        return NULL;
    }

    s = g_new0(RAMFBState, 1);

    if (romfile) {
        rom_add_vga("vgabios-ramfb.bin");
    }
    fw_cfg_add_file_callback(fw_cfg, "etc/ramfb",
                             NULL, ramfb_fw_cfg_write, s,
                             &s->cfg, sizeof(s->cfg), false);
    return s;
}
