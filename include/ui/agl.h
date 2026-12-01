/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Android GL display backend (AGL) interface.
 *
 * Copyright (c) 2026 AnyLaySys
 */

#ifndef QEMU_UI_AGL_H
#define QEMU_UI_AGL_H

#ifdef __ANDROID__
#include <android/native_window.h>

void agl_set_window(ANativeWindow *window, uint32_t refresh_rate);
bool agl_map(float x, float y, int *px, int *py, int *width, int *height);
void agl_cleanup(void);
#endif

#endif
