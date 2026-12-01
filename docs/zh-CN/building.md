<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](../building.md) | [简体中文](building.md)

# 构建

`build.sh` 把 QEMU 交叉编译到 Android/AArch64，并按 ALS 应用需要的目录结构打包。Android 目标请使用这个脚本；直接在主机上 `configure` 不会生成 `libqemu-gzvm.so`，也不会有运行时库布局。

## 依赖

- Linux 或 macOS 主机。脚本使用 NDK 的 `linux-x86_64` 或 `darwin-x86_64` 预编译工具链。
- Android NDK r30-beta2 或兼容版本。默认路径是 `$HOME/android-ndk-r30-beta2`，可以用 `ANDROID_NDK_ROOT` 指定其他位置。
- API level 36，目标 triple 为 `aarch64-linux-android`。
- 主机 C 编译器。脚本默认用 `cc`，可以用 `HOST_CC` 覆盖。
- `cmake`、`curl`、`git`、`make`、`meson`、`ninja`、`patchelf`、`perl`、`pkg-config`、`python3`、`tar`。
- 能访问网络，用于下载第三方源码和 `efi-virtio.rom`。
- 包含 `app/src/main` 的 ALS 代码树。

脚本使用的版本：glib 2.83.0、libffi 3.4.4、pcre2 10.44、pixman 0.46.4、liburing 2.8。

## 构建

在代码树根目录执行：

```sh
export ANDROID_NDK_ROOT=$HOME/android-ndk-r30-beta2
alsDir=/path/to/ALS ./build.sh
```

`alsDir` 没有默认值。未设置时脚本会以 `缺少 alsDir` 退出。

脚本依次做这些事：

1. 把第三方源码取到 `build/src/`。
2. 把第三方库编译到 `build/sysroot/`。
3. 编译 virglrenderer 时应用 `patch/virglrenderer_android.patch`。
4. 以 `aarch64-softmmu`、`-Dgzvm=enabled`、AAudio、OpenGL 和 virglrenderer 配置 QEMU。
5. 编译 `qemu-system-aarch64` 和 `libqemu-gzvm.so`。
6. 对两个二进制文件 strip，并用 `patchelf` 设置 rpath。
7. 把 JNI 库及其非系统依赖复制到 ALS 代码树。

## 产物

| 路径 | 内容 |
| --- | --- |
| `build/qemu/qemu-system-aarch64` | Meson 构建出的未 strip 模拟器。 |
| `build/qemu/libqemu-gzvm.so` | 未 strip 的 JNI 库。 |
| `build/out/qemu-gzvm/qemu-system-aarch64` | 已 strip、rpath 为 `$ORIGIN/lib` 的模拟器。 |
| `build/out/qemu-gzvm/libqemu-gzvm.so` | 已 strip、rpath 为 `$ORIGIN/lib` 的 JNI 库。 |
| `build/out/qemu-gzvm/lib/` | 从 sysroot 收集的非系统共享库。 |
| `build/out/qemu-gzvm/fw/efi-virtio.rom` | 打包时下载的固件。 |
| `$alsDir/app/src/main/jniLibs/arm64-v8a/` | 供 APK 使用的 JNI 库及依赖。 |

`build/sysroot/` 是交叉编译的安装前缀，可以重复使用。`build/qemu/` 每次构建都会删除并重新配置。

## 重新构建

如果 `build/sysroot/` 里已经有对应的库，脚本会跳过该第三方库；QEMU 每次都会重新配置和编译。

需要完整重来时：

```sh
rm -rf build
alsDir=/path/to/ALS ./build.sh
```

这也会删除已下载的源码，下次构建会重新下载。

## 常见错误

**`缺少 alsDir`**：按上面的命令设置 `alsDir`。

**`缺少 Android NDK`**：确认
`$ANDROID_NDK_ROOT/toolchains/llvm/prebuilt/<host>/bin/aarch64-linux-android36-clang`
存在。如果 NDK 不在默认路径，设置 `ANDROID_NDK_ROOT`。

**`缺少工具`**：脚本会打印缺少的命令名。安装对应的主机软件包。Debian 和 Ubuntu 上 `patchelf`、`meson`、`ninja` 是独立包。

**`virglrenderer Android 补丁 无法应用`**：删掉 `build/src/virglrenderer` 后重新构建。如果仍然失败，说明上游 virglrenderer 分支已经变化，需要更新 `patch/virglrenderer_android.patch`。

**`缺少依赖` 或 `缺少 JNI 依赖`**：打包阶段在 `build/sysroot/lib` 里找不到对应库。检查应该安装该库的第三方构建步骤。
