<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](README.md) | [简体中文](README.zh-CN.md)

# qemu-gzvm

qemu-gzvm 是在裁剪过的 QEMU 代码树上加入 MediaTek GenieZone（GZ）加速器的项目，用于在 Android/AArch64 设备上启动 AArch64 客户机。GZ 负责 vCPU、stage-2 地址转换和 GIC distributor，QEMU 提供 `virt` 机器和设备模型。

这个加速器不在上游 QEMU 中。当前代码树只构建 `aarch64-softmmu`、`virt` 机器和 Android 前端。

## 构建

需要：

- 支持 GZ 的 Android/AArch64 设备，内核提供 `/dev/gzvm`
- Android NDK r30-beta2（或兼容版本），API 36
- 包含 `app/src/main` 的 ALS 代码树
- 主机上安装 `cmake`、`curl`、`git`、`make`、`meson`、`ninja`、`patchelf`、`perl`、`pkg-config`、`python3`、`tar` 和 C 编译器

在代码树根目录执行：

```sh
export ANDROID_NDK_ROOT=$HOME/android-ndk-r30-beta2
alsDir=/path/to/ALS ./build.sh
```

`build.sh` 会生成：

- `build/out/qemu-gzvm/`：去掉符号的模拟器、JNI 库、固件和运行时库
- `$alsDir/app/src/main/jniLibs/arm64-v8a/`：JNI 库及其非系统依赖

脚本会在 `build/` 下下载并编译 glib、pixman、libffi、pcre2、liburing、libepoxy、libucontext 和 virglrenderer。具体版本和常见错误见 [docs/zh-CN/building.md](docs/zh-CN/building.md)。

## 运行

ALS 应用加载 `libqemu-gzvm.so`，把 QEMU 命令行传给 `VMNative.run()`：

```sh
qemu-system-aarch64 -M virt -accel gzvm -cpu host \
    -m 4096 -smp 8 -bios /path/to/QEMU_EFI.fd
```

原生层把这些参数原样传给 `qemu_init()`。设备上必须有 `/dev/gzvm`，应用通过 `VMNative.grantRoot()` 取得所需权限。JNI 方法和返回值见 [docs/zh-CN/runtime.md](docs/zh-CN/runtime.md)。

## 限制

- GZ 只转发 `0x10000000` 以下的 stage-2 MMIO fault。机器把 PCI ECAM 放在 `0x0f000000`，32 位 PCI MMIO 放在 `0x0b000000`，并关闭 high ECAM、high MMIO 和 high redistributor 窗口。
- GZ 没有 ITS，因此没有 LPI。MSI 通过 GICv2m frame 投递，最多 48 个 SPI。
- 默认不提供 `VIRTIO_RING_F_EVENT_IDX`。客户机可能读到过期的 index，从而停止 kick 队列；四核及以上更容易出现卡死。只在排查该问题时设置 `GZVM_EVENT_IDX=on`。
- UEFI 启动需要 `-bios`，也支持直接启动内核。

## 文档

- [构建](docs/zh-CN/building.md)
- [运行时接口](docs/zh-CN/runtime.md)
- [架构](docs/zh-CN/architecture.md)
- [许可证](docs/zh-CN/licensing.md)

## 许可证

qemu-gzvm 派生自 QEMU。QEMU 使用 GPLv2，部分文件使用其他兼容许可证。新增的 GZVM 和 Android 代码版权归 AnyLaySys，采用 GPL-2.0-or-later，文件头另有说明的除外。

许可证文本见 `LICENSE`、`COPYING`、`COPYING.LIB` 和 `NOTICE`。QEMU 是 Fabrice Bellard 的商标；这个项目不是上游 QEMU。
