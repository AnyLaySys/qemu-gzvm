<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

# qemu-gzvm

qemu-gzvm is a trimmed QEMU tree with a MediaTek GenieZone (GZ)
accelerator. It boots AArch64 guests on Android/AArch64 devices. GZ
runs the vCPUs and owns stage-2 translation and the GIC distributor;
QEMU provides the `virt` machine and the device model.

The accelerator is not part of upstream QEMU. This tree builds only
`aarch64-softmmu`, the `virt` machine and the Android front end.

## Build

Requirements:

- Android/AArch64 device with `/dev/gzvm` and the GZ kernel driver
- Android NDK r30-beta2 (or compatible), API 36
- `cmake`, `curl`, `git`, `make`, `meson`, `ninja`, `patchelf`, `perl`,
  `pkg-config`, `python3`, `tar`, and a host C compiler

Run `./build.sh` in this repository. Set `ANDROID_NDK_ROOT` if the NDK
is outside the default SDK. No ALS checkout is required. The script
checks the binaries and packages the runtime, disk tools and ARM64 JNI
libraries as `build/android-gzvm.tar.gz`.

To update [ALS](https://github.com/AnyLaySys/als), run
`./scripts/release.sh /path/to/android-gzvm.tar.gz` in ALS.

The script downloads and builds glib, pixman, libffi, pcre2, liburing,
libepoxy, libucontext and virglrenderer under `build/`. It also links
`libvkbase.a` from [virtio-kbase](https://github.com/Alhkxsj/virtio-kbase)
(looked up at `../virtio-kbase` or `VKBASE_SRC`, and cloned automatically
if absent) to provide the `virtio-gpu-kbase-pci` device.

### Building `gzvm.ko`

Kernel module patches for MediaTek MT6991 (6.6.89) live under
`scripts/gzvm-module/` (`idle-irq.patch`, `lifecycle.patch`, `perf.patch`)
together with `mt6991-6.6.89.config.gz`.

```sh
# Build QEMU and gzvm.ko together (output: build/out/gzvm.ko)
BUILD_GZVM_KO=1 ./build.sh

# Or build gzvm.ko directly against the kernel tree
cd scripts/gzvm-module
bash prepare.sh /path/to/android_kernel_oneplus_mt6991 /tmp/kobj mt6991-6.6.89.config.gz
bash build.sh   /path/to/android_kernel_oneplus_mt6991 /tmp/kobj /tmp/kout perf reference
```

## Display Devices

- `virtio-gpu-kbase-pci`: Mali kbase Native Context GPU device. Exposes
  a 64-bit BAR4 hostmem window (`hostmem=256M|512M|1024M`) and optional
  Heap 0 cap (`vram=<size>M`). Requires matching guest Mesa drivers from
  [mesa-virtio](https://github.com/Alhkxsj/mesa-virtio).
- `virtio-gpu-gl-pci`: VirGL fallback using `virglrenderer`.
- `ramfb`: Basic framebuffer.

## Run

The ALS app loads `libqemu-gzvm.so` and passes a QEMU command line to
`VMNative.run()`:

```sh
qemu-system-aarch64 -M virt -accel gzvm -cpu host \
    -m 4096 -smp 8 -bios /path/to/edk2-aarch64-gzvm.fd
```

The native side calls `qemu_init()` with those arguments unchanged.
`/dev/gzvm` must be available; `VMNative.grantRoot()` obtains the
required privileges.

## Limits

- GZ forwards stage-2 MMIO faults only below `0x10000000`. The machine
  keeps PCI ECAM at `0x0f000000` and 32-bit PCI MMIO at `0x0b000000`,
  with high ECAM, high MMIO and high redistributor windows disabled.
- GZ has no ITS, so there are no LPIs. MSI uses a GICv2m frame with a
  shared pool of up to 64 SPIs (26 with legacy SMMUv3).
- `VIRTIO_RING_F_EVENT_IDX` is not offered by default. The guest can
  read a stale index and stop kicking a queue; the hang appears at four
  or more vCPUs. Set `GZVM_EVENT_IDX=on` only when debugging this.
- UEFI boot needs `-bios`. Direct kernel boot also works.

See [docs/gzvm-limitations.md](docs/gzvm-limitations.md) for hardware
and hypervisor notes.

## License

qemu-gzvm is derived from QEMU. QEMU is GPLv2; parts carry other
compatible licenses. New GZVM and Android code is
Copyright (c) 2026 AnyLaySys and GPL-2.0-or-later unless a file says
otherwise.

See `LICENSE`, `COPYING`, `COPYING.LIB` and `NOTICE`. QEMU is a
trademark of Fabrice Bellard; this project is not upstream QEMU.
