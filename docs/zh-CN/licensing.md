<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](../licensing.md) | [简体中文](licensing.md)

# 许可证

qemu-gzvm 派生自 QEMU。QEMU 使用 GPLv2，部分文件使用其他兼容许可证。新增的 GZVM 和 Android 代码版权归 AnyLaySys，采用 GPL-2.0-or-later，文件头另有说明的除外。

## 许可证文件

- `LICENSE`：QEMU 的许可证声明，包含商标说明。
- `COPYING`：GNU GPL version 2。
- `COPYING.LIB`：GNU LGPL version 2.1。
- `NOTICE`：这个 fork 的来源和版权说明。

QEMU 是 Fabrice Bellard 的商标。这个项目不是上游 QEMU。

## 文件头

新源文件使用这种格式：

```c
/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * GZVM accelerator: guest memory slots and memory listener.
 *
 * Copyright (c) 2026 AnyLaySys
 */
```

SPDX 行是机器可读的许可证标识。只要格式允许，就放在第一行。Shell 和 Meson 文件用 `#`，链接脚本用 `/* */`。

版权年份写文件创建的年份，不要每次修改都更新。`GPL-2.0-only` 和 `GPL-2.0-or-later` 是不同许可证，文件里原来用哪个就保留哪个。

## QEMU 派生文件

从 QEMU 继承的文件保留原来的版权和许可证头。不要用项目头替换它们，也不要在移动代码时删掉。

这个代码树被裁剪时，很多文件的注释头被删掉了。这些头已经按 QEMU v10.1.0 的源码恢复。如果 QEMU 原文件也没有许可证头，就按 `LICENSE` 的默认规则处理：GPL version 2 or later。

GZVM 加速器的结构和 QEMU 的 KVM 加速器对应，GICv3 后端对应 `hw/intc/arm_gicv3_kvm.c`。主要对应关系：

| qemu-gzvm | QEMU |
| --- | --- |
| `accel/gzvm/` | `accel/kvm/` |
| `target/arm/gzvm.c` | `target/arm/kvm.c` |
| `hw/intc/arm_gicv3_gzvm.c` | `hw/intc/arm_gicv3_kvm.c` |
| `hw/arm/virt-gzvm.c` | `hw/arm/virt.c` |

这些文件不是直接拷贝。凡是从 QEMU 派生的代码，文件头里都保留 QEMU 版权。qemu-gzvm 新增的修改版权归 AnyLaySys。

## 内核头文件

`linux-headers/linux/gzvm.h` 是 GZVM 内核 UAPI 头文件的副本：

```c
/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
```

`Linux-syscall-note` 例外允许用户态程序使用该头文件，而不继承内核的 GPL 义务。从内核更新这个文件时保留该标识。

## 第三方库

`build.sh` 会下载 glib、pixman、libffi、pcre2、liburing、libepoxy、libucontext 和 virglrenderer。这些库不在代码树里，各自的源码目录带有自己的许可证。分发的 APK 会包含它们的共享库，发布前请检查 `build/src/` 下对应项目的许可证文件。

`patch/virglrenderer_android.patch` 修改 virglrenderer，按被修改代码的同一许可证分发。

## 新增代码

新增代码使用 GPL-2.0-or-later。加上 SPDX 行和 AnyLaySys 版权行。如果从其他项目拷贝代码，保留原项目的版权和许可证，并确认与 GPLv2 兼容。

`COPYING`、`NOTICE` 和文件头是最终的许可证依据。
