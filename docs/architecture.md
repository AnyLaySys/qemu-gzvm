<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](architecture.md) | [简体中文](zh-CN/architecture.md)

# Architecture

qemu-gzvm implements a QEMU accelerator for MediaTek GenieZone. GZ
runs the guest vCPUs and owns stage-2 translation, the GICv3 distributor
and interrupt injection. QEMU keeps the machine model, the device model
and the redistributor MMIO that the guest accesses.

The kernel interface is `linux-headers/linux/gzvm.h`. QEMU opens
`/dev/gzvm`, creates a VM and vCPUs with ioctls, registers guest memory
and enters the guest with `GZVM_RUN`. There is no KVM compatibility
layer.

## Boot

1. `system/jni.c` changes to the app's working directory, starts the
   logcat pipe and calls `qemu_init()`.
2. QEMU selects the `gzvm` accelerator. `gzvm_create_vm()` opens
   `/dev/gzvm`, creates the VM, registers the memory, ioeventfd and PIO
   listeners, and creates the vGIC distributor and redistributor.
3. `virt_gzvm_init()` adjusts the `virt` memory map before firmware
   loads. `virt_gzvm_post_gic()` checks the GIC base addresses.
   `virt_gzvm_post_dtb()` stores the DTB address and adds a copy to
   fw_cfg as `etc/fdt`.
4. `gzvm_start_vm()` binds one irqfd per MSI vector, registers the
   eventfds with the GIC, and sends the DTB address with
   `GZVM_SET_DTB_CONFIG`.
5. Each vCPU thread runs `gzvm_cpu_exec()`: drop the BQL, call
   `GZVM_RUN`, take the BQL, clear `exit_request`, and handle the exit.

The vCPU loop waits with `qemu_wait_io_event()`. The blocking wait is
required: `qemu_wait_io_event_common()` would spin with the BQL held
during machine init, before `GZVM_RUN` can release it.

## vCPU exits

`accel/gzvm/gzvm.c` handles the exits QEMU must service:

- `GZVM_EXIT_MMIO` goes to `gzvm_handle_mmio_exit()`. QEMU accesses
  `address_space_memory`; if that fails, it retries against the matching
  guest memory slot. Accesses larger than 8 bytes are logged and treated
  as RAZ/WI.
- `GZVM_EXIT_SYSTEM_EVENT` covers shutdown, reset, crash, wakeup,
  suspend and S2 idle. Reset requests a QEMU shutdown with status 82.
- `GZVM_EXIT_IDLE`, `GZVM_EXIT_IRQ`, `GZVM_EXIT_GZ`, `GZVM_EXIT_IPI`
  and `GZVM_EXIT_HYPERCALL` return to the vCPU loop.
- `GZVM_EXIT_FAIL_ENTRY`, `GZVM_EXIT_INTERNAL_ERROR` and
  `GZVM_EXIT_EXCEPTION` stop the VM with a diagnostic.
- `GZVM_EXIT_SHUTDOWN` stops the VM and requests a guest shutdown.

`exit_request` is cleared after every `GZVM_RUN`. Without this, the first
kick a vCPU receives stays set and the vCPU keeps re-entering the
hypervisor with `immediate_exit`, making no forward progress.

## Memory

Guest memory is tracked in `gzvm_slot` entries:

- 32 slots initially, up to `GZVM_MAX_MEM_SLOTS` (512).
- Active slots are sorted by guest physical address. Lookups use a
  binary search over sorted slot ids.
- Memory listener updates are queued and applied at commit under
  `slots_lock`. This avoids applying overlapping region changes one at a
  time.
- RAM outside the machine RAM range is ignored. Read-only ROM/ROMD
  regions are registered as `GZVM_USER_MEM_REGION_PROTECT_FW`; the
  kernel passes that flag to the hypervisor as the region purpose.

QEMU maps guest RAM with `mmap()`, but GZ does not populate every page up
front. The first access to an unbacked page raises `SIGBUS` in the host.
`accel/gzvm/gzvm-signal.c` checks whether the address belongs to an
active slot and maps a zero page there, so the driver's
`pin_user_pages()` path can pin it. Without this, that path fails with
`-EFAULT`.

## Interrupts

GZ owns the GICv3 distributor. QEMU's distributor MMIO is a stub: reads
return zero and writes are ignored. The redistributor is the normal QEMU
GICv3 implementation, because the guest traps its CPU interface through
MMIO.

There are three delivery paths:

- SPIs, PPIs and CPU IRQ/FIQ use `GZVM_IRQ_LINE`. The GIC backend only
  suppresses a deassert when the line is already low. GZ treats an
  injection as "make this INTID pending", so a line that stays high must
  be re-presented.
- virtio-pci MSI-X vectors use one irqfd each. At VM start QEMU counts
  allocated vectors and binds eventfds for `GZVM_MSI_SPI_BASE + n`. The
  GIC backend signals the eventfd instead of calling `GZVM_IRQ_LINE`.
  The MSI frame is a GICv2m frame; a guest MSI write becomes one of up to
  48 SPIs, INTID 80..127.
- virtio-pci INTx can use an irqfd. This is the default. Set
  `GZVM_INTX_IRQFD=off` to use `pci_set_irq()` instead. That fallback is
  a comparison baseline, not a reliable replacement: GZ consumes a
  pending bit instead of holding a level, and PCI INTx de-duplication can
  swallow a fresh assertion.

GZ has no ITS. `enum gzvm_device_type` only contains the vGIC distributor
and redistributor, so there is no LPI injection primitive and an emulated
ITS cannot work. The GICv2m frame is the workaround; the guest's
`irq-gic-v3.c` initialises it on the non-LPI path without a special
driver.

## Machine map

`virt_gzvm_init()` changes the `virt` memory map when GZVM is active:

| Window | Address | Note |
| --- | --- | --- |
| PCI ECAM | `0x0f000000` | High ECAM disabled. |
| PCI MMIO (32-bit) | `0x0b000000`, 16 MiB | Below `0x10000000`. |
| PCI MMIO (64-bit) | disabled | Firmware places 64-bit BARs in the 32-bit window. |
| GIC distributor | `0x08000000` | Fixed by the GZ driver. |
| GIC redistributor | `0x080a0000` | Fixed by the GZ driver. |

The high PCI and redistributor windows are disabled because GZ does not
forward stage-2 MMIO faults above `0x10000000`. The machine also rejects
configurations that would need a second redistributor window.

`virt_gzvm_set_bootinfo()` points the boot entry at the firmware base
when firmware is loaded, and places the DTB at the start of guest RAM.
The machine uses PSCI over HVC and allows only the `host` CPU model.
`target/arm/gzvm.c` reads the host ID registers, derives the guest
feature set, overrides the IPA size from `GZVM_CHECK_EXTENSION`, and
masks SVE, SME and PMU because the GZ interface does not expose them.

## Android front end

`system/jni.c` is built only for Android and linked into
`libqemu-gzvm.so`. It provides:

- the `VMNative` and `AGL` native methods;
- a stdout/stderr pipe to logcat;
- an input queue drained from a QEMU bottom half, so UI-thread pointer
  and key events do not run in the vCPU or main loop thread;
- an `exit()` wrapper that longjmps back to `run()` and then runs the
  GZVM cleanup path.

`ui/agl.c` registers the `agl` display. It creates an EGL ES context,
renders to an off-screen framebuffer, and presents to the
`ANativeWindow` from `AGL.setSurface()`. The render thread is separate
from the QEMU main loop; frames are passed by serial number so a surface
change does not race with presentation.

`audio/aaudioaudio.c` implements AAudio playback and capture. The app
passes an optional audio file descriptor to `run()`; it is installed with
`aaudio_set_input_fd()` before QEMU starts.

## Limits

- No ITS or LPI. MSI uses the GICv2m frame.
- No migration support in the GZVM accelerator.
- No highmem PCI or high redistributor windows.
- `VIRTIO_RING_F_EVENT_IDX` is off by default. See the comment on
  `gzvm_event_idx_allowed()` for the memory-ordering investigation.
- Only `aarch64-softmmu` and the `virt` machine are built by `build.sh`.
