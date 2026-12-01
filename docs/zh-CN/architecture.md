<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](../architecture.md) | [简体中文](architecture.md)

# 架构

qemu-gzvm 为 MediaTek GenieZone 实现了一个 QEMU 加速器。GZ 负责客户机 vCPU、stage-2 地址转换、GICv3 distributor 和中断注入；QEMU 保留机器模型、设备模型，以及客户机通过 MMIO 访问的 redistributor。

内核接口在 `linux-headers/linux/gzvm.h`。QEMU 打开 `/dev/gzvm`，用 ioctl 创建 VM 和 vCPU、注册客户机内存，然后通过 `GZVM_RUN` 进入客户机。这里没有 KVM 兼容层。

## 启动流程

1. `system/jni.c` 切换到应用的工作目录，启动 logcat 管道，调用 `qemu_init()`。
2. QEMU 选择 `gzvm` 加速器。`gzvm_create_vm()` 打开 `/dev/gzvm`，创建 VM，注册 memory、ioeventfd 和 PIO listener，并创建 vGIC distributor 和 redistributor。
3. `virt_gzvm_init()` 在加载固件前调整 `virt` 的内存布局。`virt_gzvm_post_gic()` 检查 GIC 基地址，`virt_gzvm_post_dtb()` 保存 DTB 地址并把副本加入 fw_cfg 的 `etc/fdt`。
4. `gzvm_start_vm()` 为每个 MSI 向量绑定一个 irqfd，把 eventfd 注册到 GIC，然后用 `GZVM_SET_DTB_CONFIG` 下发 DTB 地址。
5. 每个 vCPU 线程运行 `gzvm_cpu_exec()`：释放 BQL，调用 `GZVM_RUN`，重新获取 BQL，清除 `exit_request`，处理退出原因。

vCPU 没有运行时用 `qemu_wait_io_event()` 等待。这里必须使用会阻塞的版本：`qemu_wait_io_event_common()` 会在机器初始化阶段占着 BQL 空转，而此时还到不了能释放 BQL 的 `GZVM_RUN`。

## vCPU 退出

`accel/gzvm/gzvm.c` 处理需要 QEMU 介入的退出原因：

- `GZVM_EXIT_MMIO` 交给 `gzvm_handle_mmio_exit()`。QEMU 先通过 `address_space_memory` 访问；失败时再直接访问匹配的客户机内存 slot。超过 8 字节的访问会记录日志，并按 RAZ/WI 处理。
- `GZVM_EXIT_SYSTEM_EVENT` 包括关机、重启、崩溃、唤醒、挂起和 S2 idle。重启会以状态 82 请求 QEMU 关机。
- `GZVM_EXIT_IDLE`、`GZVM_EXIT_IRQ`、`GZVM_EXIT_GZ`、`GZVM_EXIT_IPI`、`GZVM_EXIT_HYPERCALL` 返回 vCPU 循环。
- `GZVM_EXIT_FAIL_ENTRY`、`GZVM_EXIT_INTERNAL_ERROR`、`GZVM_EXIT_EXCEPTION` 会带诊断信息停止 VM。
- `GZVM_EXIT_SHUTDOWN` 停止 VM 并请求关闭客户机。

每次 `GZVM_RUN` 返回后都会清除 `exit_request`。不清除的话，vCPU 收到的第一次 kick 会一直保留，之后每次都带着 `immediate_exit` 进入 hypervisor，无法继续执行。

## 内存

客户机内存用 `gzvm_slot` 记录：

- 初始 32 个 slot，最多 `GZVM_MAX_MEM_SLOTS`（512）个。
- 活动 slot 按客户机物理地址排序，查找时对排序后的 slot id 做二分。
- memory listener 的更新先入队，在 commit 时统一加 `slots_lock` 应用，避免重叠区域改到一半。
- 机器 RAM 范围之外的内存不注册。只读 ROM/ROMD 区域用 `GZVM_USER_MEM_REGION_PROTECT_FW` 注册，内核会把该 flag 原样交给 hypervisor 作为区域用途。

QEMU 用 `mmap()` 映射客户机 RAM，但 GZ 不会预先分配每一页。第一次访问没有后备的页时，宿主进程会收到 `SIGBUS`。`accel/gzvm/gzvm-signal.c` 判断地址是否属于活动 slot，并在该地址映射一个零页，之后驱动的 `pin_user_pages()` 才能 pin 住它。没有这层处理，`pin_user_pages()` 会返回 `-EFAULT`。

## 中断

GICv3 distributor 由 GZ 管理。QEMU 里的 distributor MMIO 是空实现：读返回 0，写忽略。redistributor 使用 QEMU 正常的 GICv3 代码，因为客户机通过 MMIO 访问它的 CPU interface。

中断有三条投递路径：

- SPI、PPI 和 CPU IRQ/FIQ 走 `GZVM_IRQ_LINE`。GIC 后端只在电平已经为低时抑制 deassert。GZ 把注入理解成“把该 INTID 置为 pending”，所以一直保持高电平的线需要重新提交。
- virtio-pci MSI-X 每个向量一个 irqfd。VM 启动时 QEMU 统计已分配的向量，为 `GZVM_MSI_SPI_BASE + n` 绑定 eventfd。GIC 后端直接 signal eventfd，不再调用 `GZVM_IRQ_LINE`。MSI frame 是 GICv2m frame，客户机的一次 MSI 写会变成最多 48 个 SPI 之一，INTID 80..127。
- virtio-pci INTx 也可以走 irqfd，默认开启。设置 `GZVM_INTX_IRQFD=off` 会改用 `pci_set_irq()`。这条回退路径只适合做对照，不适合作为可靠方案：GZ 消费的是 pending 位而不是保持电平，PCI INTx 的去重又可能吞掉设备在拉高线之后的新一次 assert。

GZ 没有 ITS。`enum gzvm_device_type` 里只有 vGIC distributor 和 redistributor，没有注入 LPI 的原语，因此模拟 ITS 不可行。GICv2m frame 是替代方案；客户机的 `irq-gic-v3.c` 在非 LPI 路径上会直接初始化它，不需要额外驱动。

## 机器地址布局

GZVM 启用时，`virt_gzvm_init()` 会调整 `virt` 的内存布局：

| 窗口 | 地址 | 说明 |
| --- | --- | --- |
| PCI ECAM | `0x0f000000` | 关闭 high ECAM。 |
| PCI MMIO（32 位） | `0x0b000000`，16 MiB | 位于 `0x10000000` 以下。 |
| PCI MMIO（64 位） | 关闭 | 固件会把 64 位 BAR 放进 32 位窗口。 |
| GIC distributor | `0x08000000` | GZ 驱动固定使用。 |
| GIC redistributor | `0x080a0000` | GZ 驱动固定使用。 |

关闭 high PCI 和 high redistributor 窗口，是因为 GZ 不转发 `0x10000000` 以上的 stage-2 MMIO fault。需要第二个 redistributor 窗口的配置会在机器初始化时被拒绝。

`virt_gzvm_set_bootinfo()` 在加载固件时把启动入口指向固件基地址，并把 DTB 放在客户机 RAM 起始处。机器使用 HVC 上的 PSCI，只允许 `host` CPU 模型。`target/arm/gzvm.c` 读取宿主 ID 寄存器，推导客户机特性，用 `GZVM_CHECK_EXTENSION` 覆盖 IPA 大小，并屏蔽 SVE、SME 和 PMU，因为 GZ 接口没有暴露这些能力。

## Android 前端

`system/jni.c` 只在 Android 下编译，链接进 `libqemu-gzvm.so`。它提供：

- `VMNative` 和 `AGL` 的原生方法；
- 把 stdout/stderr 转到 logcat 的管道；
- 由 QEMU bottom half 消费的输入队列，避免 UI 线程的指针和按键事件跑到 vCPU 或主循环线程；
- 把 QEMU 的 `exit()` 路径 longjmp 回 `run()` 的包装，随后执行 GZVM 清理。

`ui/agl.c` 注册名为 `agl` 的显示后端。它创建 EGL ES 上下文，渲染到离屏 framebuffer，再呈现到 `AGL.setSurface()` 传入的 `ANativeWindow`。渲染线程和 QEMU 主循环分开，帧通过 serial 传递，surface 切换不会和呈现竞争。

`audio/aaudioaudio.c` 实现 AAudio 播放和录音。应用可以把一个可选的音频 fd 传给 `run()`，QEMU 启动前会通过 `aaudio_set_input_fd()` 安装它。

## 限制

- 没有 ITS/LPI，MSI 走 GICv2m frame。
- GZVM 加速器不支持迁移。
- 没有 highmem PCI 和 high redistributor 窗口。
- 默认关闭 `VIRTIO_RING_F_EVENT_IDX`。相关内存序问题见 `gzvm_event_idx_allowed()` 的注释。
- `build.sh` 只构建 `aarch64-softmmu` 和 `virt` 机器。
