<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](README.md) | [简体中文](README.zh-CN.md)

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
- ALS source tree with `app/src/main`
- `cmake`, `curl`, `git`, `make`, `meson`, `ninja`, `patchelf`, `perl`,
  `pkg-config`, `python3`, `tar`, and a host C compiler

For an ALS APK, run `./scripts/release.sh --gzvm` from the sibling
[ALS](https://github.com/AnyLaySys/als) checkout. It runs this repository's
`./build-android-bundle.sh` and packages the result in ALS. To build only
`build/android-gzvm.tar.gz`, run `./build-android-bundle.sh` here. It stages
JNI in a temporary directory and needs no ALS checkout.

To write JNI directly into an ALS checkout for development (no APK or
disk tool sync), run from the top of this tree:

```sh
export ANDROID_NDK_ROOT=$HOME/android-ndk-r30-beta2
alsDir=/path/to/ALS ./build.sh
```

`build.sh` writes:

- `build/out/qemu-gzvm/` — stripped emulator, JNI library, firmware and
  runtime libraries
- `$alsDir/app/src/main/jniLibs/arm64-v8a/` — JNI library and its
  non-system dependencies

The script downloads and builds glib, pixman, libffi, pcre2, liburing,
libepoxy, libucontext and virglrenderer under `build/`. See
[docs/building.md](docs/building.md) for the exact versions and common
failures.

## Run

The ALS app loads `libqemu-gzvm.so` and passes a QEMU command line to
`VMNative.run()`:

```sh
qemu-system-aarch64 -M virt -accel gzvm -cpu host \
    -m 4096 -smp 8 -bios /path/to/QEMU_EFI.fd
```

The native side calls `qemu_init()` with those arguments unchanged.
`/dev/gzvm` must be available; `VMNative.grantRoot()` is how the app
obtains the required privileges. See [docs/runtime.md](docs/runtime.md)
for the JNI methods and return values.

## Limits

- GZ forwards stage-2 MMIO faults only below `0x10000000`. The machine
  keeps PCI ECAM at `0x0f000000` and 32-bit PCI MMIO at `0x0b000000`,
  with the high ECAM, high MMIO and high redistributor windows disabled.
- GZ has no ITS, so there are no LPIs. MSI uses a GICv2m frame with a
  shared pool of up to 64 SPIs (26 with legacy SMMUv3).
- `VIRTIO_RING_F_EVENT_IDX` is not offered by default. The guest can
  read a stale index and stop kicking a queue; the hang appears at four
  or more vCPUs. Set `GZVM_EVENT_IDX=on` only when debugging this.
- UEFI boot needs `-bios`. Direct kernel boot also works.

## Docs

- [GZVM limitations and device observations (简体中文)](docs/gzvm-limitations.md)
- [Build](docs/building.md)
- [Runtime](docs/runtime.md)
- [Architecture](docs/architecture.md)
- [Licensing](docs/licensing.md)

## License

qemu-gzvm is derived from QEMU. QEMU is GPLv2; parts carry other
compatible licenses. New GZVM and Android code is
Copyright (c) 2026 AnyLaySys and GPL-2.0-or-later unless a file says
otherwise.

See `LICENSE`, `COPYING`, `COPYING.LIB` and `NOTICE`. QEMU is a
trademark of Fabrice Bellard; this project is not upstream QEMU.
