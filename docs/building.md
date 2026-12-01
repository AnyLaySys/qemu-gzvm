<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](building.md) | [简体中文](zh-CN/building.md)

# Build

`build.sh` cross-compiles QEMU for Android/AArch64 and packages it for
the ALS application. Use this script for the Android target. A plain
`configure` build does not produce `libqemu-gzvm.so` or the runtime
layout.

## Requirements

- Linux or macOS host. The script uses the `linux-x86_64` or
  `darwin-x86_64` NDK prebuilt.
- Android NDK r30-beta2 or a compatible NDK. The default path is
  `$HOME/android-ndk-r30-beta2`; set `ANDROID_NDK_ROOT` to override it.
- API level 36 and target triple `aarch64-linux-android`.
- A host C compiler. The script uses `cc`; set `HOST_CC` to override it.
- `cmake`, `curl`, `git`, `make`, `meson`, `ninja`, `patchelf`, `perl`,
  `pkg-config`, `python3` and `tar`.
- Network access for the third-party sources and `efi-virtio.rom`.
- An ALS tree with `app/src/main`.

The script uses glib 2.83.0, libffi 3.4.4, pcre2 10.44, pixman 0.46.4
and liburing 2.8.

## Build

From the top of this tree:

```sh
export ANDROID_NDK_ROOT=$HOME/android-ndk-r30-beta2
alsDir=/path/to/ALS ./build.sh
```

`alsDir` has no default. The script exits with `缺少 alsDir` if it is
not set.

The script:

1. Fetches third-party sources into `build/src/`.
2. Builds them into `build/sysroot/`.
3. Applies `patch/virglrenderer_android.patch` while building
   virglrenderer.
4. Configures QEMU for `aarch64-softmmu` with `-Dgzvm=enabled`, AAudio,
   OpenGL and virglrenderer.
5. Builds `qemu-system-aarch64` and `libqemu-gzvm.so`.
6. Strips both binaries and sets their rpaths with `patchelf`.
7. Copies the JNI library and its non-system dependencies into the ALS
   tree.

## Outputs

| Path | Contents |
| --- | --- |
| `build/qemu/qemu-system-aarch64` | Unstripped emulator from the Meson build. |
| `build/qemu/libqemu-gzvm.so` | Unstripped JNI library. |
| `build/out/qemu-gzvm/qemu-system-aarch64` | Stripped emulator with `$ORIGIN/lib` rpath. |
| `build/out/qemu-gzvm/libqemu-gzvm.so` | Stripped JNI library with `$ORIGIN/lib` rpath. |
| `build/out/qemu-gzvm/lib/` | Non-system shared libraries from the sysroot. |
| `build/out/qemu-gzvm/fw/efi-virtio.rom` | Firmware ROM fetched during packaging. |
| `$alsDir/app/src/main/jniLibs/arm64-v8a/` | JNI library and dependencies for the APK. |

`build/sysroot/` is the cross-compilation prefix and can be reused.
`build/qemu/` is deleted and reconfigured on every run.

## Rebuild

Third-party libraries are skipped when their files already exist in
`build/sysroot/`. QEMU is always reconfigured and rebuilt.

To force a full rebuild:

```sh
rm -rf build
alsDir=/path/to/ALS ./build.sh
```

This also removes the downloaded sources, so the next build fetches them
again.

## Errors

**`缺少 alsDir`** — set `alsDir` as shown above.

**`缺少 Android NDK`** — check that
`$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/<host>/bin/aarch64-linux-android36-clang`
exists. Set `ANDROID_NDK_ROOT` if you use a different NDK path.

**`缺少工具`** — the script prints the missing command. Install the host
package. On Debian and Ubuntu, `patchelf`, `meson` and `ninja` are
separate packages.

**`virglrenderer Android 补丁 无法应用`** — remove
`build/src/virglrenderer` and run the build again. If the patch still
fails, the upstream virglrenderer branch has changed and
`patch/virglrenderer_android.patch` needs a rebase.

**`缺少依赖` or `缺少 JNI 依赖`** — the packaging step could not find a
library in `build/sysroot/lib`. Check the third-party build that should
have installed it.
