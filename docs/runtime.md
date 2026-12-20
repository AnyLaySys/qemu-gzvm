<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](runtime.md) | [简体中文](zh-CN/runtime.md)

# Runtime interface

The ALS app loads `libqemu-gzvm.so`. `JNI_OnLoad` registers native
methods on `sui.k.als.qemu.vm.VMNative` and `sui.k.als.qemu.vm.AGL`.

## VMNative

| Method | Description |
| --- | --- |
| `int grantRoot()` | Requests the privileges needed by the GZ driver. Returns `0`, or an errno value. |
| `int run(String workDir, String[] args, int audioFd)` | Runs QEMU until the guest shuts down or `stop()` is called. |
| `void pointer(float x, float y, int buttons)` | Sends a pointer position and button mask. |
| `void scroll(float x, float y)` | Sends a wheel event. Negative `y` scrolls up. |
| `void key(int scanCode, boolean down)` | Sends a Linux key code. |
| `void stop()` | Requests a guest shutdown. |

### run()

`run()` blocks the calling thread. Call it from a worker thread, not the
Android UI thread.

- `workDir` becomes the process working directory for the call. Relative
  paths in `args` resolve against it.
- `args` is passed to `qemu_init()` unchanged. Element 0 is the program
  name, as on the QEMU command line.
- `audioFd` is passed to the AAudio input path. Use `-1` when there is no
  audio descriptor.
- A second call while a VM is running returns `-EBUSY`.
- A `null` `workDir` or `args` returns `-EINVAL`.

A typical command line:

```text
qemu-system-aarch64 -M virt -accel gzvm -cpu host -m 4096 -smp 8
    -bios /path/to/QEMU_EFI.fd
```

The native layer does not add or rewrite options. It starts a logcat
pipe, calls `qemu_init()` and `qemu_main_loop()`, then clears pending
input, stops AGL and restores the previous working directory. The next
`run()` starts a new QEMU instance; state is not reset in place.

`run()` returns the status from `qemu_main_loop()`. A guest reset is
reported as 82 (`GZVM_VM_RESTART_STATUS`). A normal poweroff returns the
usual QEMU shutdown status.

### grantRoot()

`grantRoot()` returns:

- `0` when the process is privileged after the request;
- `ENODEV` when `/dev/gzvm` is not available;
- the kernel errno when the request is refused;
- `EPERM` when the process is still unprivileged.

Check the return value before calling `run()`.

## Input

Pointer coordinates use the surface coordinate space passed to
`AGL.setSurface()`. QEMU clamps them to the current viewport.

Button bits:

| Button | Value |
| --- | --- |
| Left | 1 |
| Right | 2 |
| Middle | 4 |
| Side | 8 |
| Extra | 16 |

`key()` takes a Linux input key code, not a scancode, despite the Java
parameter name. QEMU translates it with `qemu_input_linux_to_qcode()`.

## AGL

| Method | Description |
| --- | --- |
| `void setSurface(Surface surface, float refreshRate)` | Attaches or detaches the display surface. |

`refreshRate` is in Hz and is converted to millihertz. Zero or an
invalid value disables the refresh hint. `null` detaches the surface.
AGL takes its own `ANativeWindow` reference, so the caller can release
the surface after the call.

The backend is registered as `agl`. Pass `-display agl` if the app does
not select a display itself.

## Logging

While `run()` is active, QEMU's stdout and stderr go to logcat with the
tag `QEMU-GZVM`. `gz_report()` messages include ANSI colour codes; filter
on the tag and message text, not on the colour prefix.

## Environment

| Variable | Effect |
| --- | --- |
| `GZVM_EVENT_IDX=on` | Offer `VIRTIO_RING_F_EVENT_IDX` to the guest. Off by default. |
| `GZVM_INTX_IRQFD=off` | Use `GZVM_IRQ_LINE` for virtio-pci INTx instead of an irqfd. Diagnostic fallback; the irqfd path is the reliable one. |

Both variables are read once per process.

### Windows 11 ARM64 on MT6991

Run `QEMU=./qemu-system-aarch64 sh scripts/gzvm-win11-arm64.sh qre.fd virtual.raw fw`
with Win26100-compatible QEMU firmware and an exclusive disposable raw disk or
raw export. Never pass a qcow2 file directly. This headless 8-vCPU, 4-GiB test
profile has no input devices. In a diagnostic build, export GZVM_CAPTURE_RAMFB=1
and GZVM_RAMFB_SECONDS=125 in a directory without an existing ramfb.xrgb.

On the tested 26100 guest, modern single-queue virtio-blk-pci stalled around
kernel handoff with default INTx irqfd. GZVM_INTX_IRQFD=off reached the desktop.
The underlying interrupt failure is still unconfirmed. The workaround is scoped
to this launcher and leaves defaults for other guests intact.
