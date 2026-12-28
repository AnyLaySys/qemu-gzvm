<!-- SPDX-License-Identifier: GPL-2.0-or-later -->

# qemu-gzvm 当前限制

以 `f1791fed7` 的 Android/AArch64、`virt` 和 `-accel gzvm` 为基准。第一表列出主线代码的行为和注释中的警告。第二表仅记录 MT6991 测试机上的观察，其他 GZ 版本需要单独核实。

## 主线实现

| 项目 | 当前限制与影响 | 代码依据 |
| --- | --- | --- |
| PCI 地址空间 | EL2 `gz.img` 实际注册的 MMIO 转发窗口为 `0x00000000`–`0x3FFD0000` 与 `0x40000000`–`0x7FC00000`（`>= 0x7FC00000` 仅支持 `GZVM_SET_USER_MEMORY_REGION` 映射的 RAM / hostmem BAR）。ECAM 从 `0x0F000000` 开始；默认 `VIRT_PCIE_MMIO` 已统一放宽至 `0x10000000` + `0x2E000000`（736 MiB，避开 `0x3FFD0000` 空洞），可通过 `GZVM_LEGACY_MMIO32=1` 回退至 `0x0B000000` + 16 MiB。高位 ECAM 和高位 Redistributor 窗口仍关闭；`virtio-gpu-kbase` 启用 64 位 `MMIO64` 专供单槽 Arena BAR。 | [README](../README.md#limits)、[virt_gzvm_init](../hw/arm/virt-gzvm.c) |
| GIC 地址 | 后端按 Distributor `0x08000000`、Redistributor `0x080a0000` 检查。地址不一致时会告警，不能假定修改设备树就能重定位。 | [gzvm_set_gic_bases](../target/arm/gzvm.c) |
| MSI / MSI-X | 当前使用 GICv2m，没有 ITS/LPI。SPI 索引从 48 开始，对应 INTID 80。按 PCI 需求分配，普通布局上限为 112 − 48 = 64，legacy SMMUv3 布局为 74 − 48 = 26。多个设备共享这段空间。 | [gzvm_set_msi_vectors](../hw/arm/virt.c)、[编号约定](../include/hw/arm/gzvm-msi.h)、[边界测试](../tests/gzvm-msi.c) |
| MSI 注入 | 按向量注册 IRQFD，注册数可能少于向量数。未注册的向量走普通中断注入。`GZVM_MSI_IRQFD=off` 关闭这条加速路径，仍保留 MSI。 | [注册](../accel/gzvm/gzvm-vm-start.c)、[gzvm_v2m_write](../hw/arm/virt.c) |
| VirtIO PCI INTx | 代码注释指出 GZ 投递时消耗 pending 位。引脚保持高电平时，新完成事件可能需要再次注入。主线保留 PCI 共享线记账，避开屏蔽状态和首次上升沿。此处 IRQFD 未传 resamplefd，不能把重新注入当作已收到客户机 EOI。`GZVM_INTX_IRQFD=off` 单独控制此路径。 | [virtio_pci_intx_update](../hw/virtio/virtio-pci.c)、[gzvm_add_irqfd](../accel/gzvm/gzvm-irq.c) |
| VirtIO 队列 | 默认不提供 `VIRTIO_RING_F_EVENT_IDX`。原版内核 `gzvm.ko` 存在三处并发竞态：① `gzvm_irqchip_inject_irq` 先 `gzvm_vcpu_wakeup_all()` 再 `gzvm_arch_inject_irq()`，4+ vCPU 下空闲核可能在中断写入 vGIC 前醒来并重入 WFI 丢失单次 `EVENT_IDX` 通知；② `idle_events.virtio_irq` 非原子读改写/清零丢失并发唤醒；③ `gzvm_irqfd_assign` 忽略 `vfs_poll` 初始 `EPOLLIN` 且 `gzvm_ioeventfd` 碰撞检查误拦同地址不同 `datamatch` 注册。内核侧修复见 [idle-irq.patch](../scripts/gzvm-module/idle-irq.patch) 与 [lifecycle.patch](../scripts/gzvm-module/lifecycle.patch)；未加载修复版 `gzvm.ko` 时保持默认关闭，`GZVM_EVENT_IDX=on` 供加载修复模块后验证。 | [gzvm_event_idx_allowed](../accel/gzvm/gzvm-accel-ops.c)、[idle-irq.patch](../scripts/gzvm-module/idle-irq.patch)、[lifecycle.patch](../scripts/gzvm-module/lifecycle.patch) |
| 寄存器回读 | 软件读取只返回 QEMU 保存的 PSTATE、PC、X0。用这些值不能确定运行中的次核停在哪条指令，也不能据此还原实时页表基址。 | [gzvm_get_one_reg_sw](../target/arm/gzvm.c) |
| 退出事件 | 运行循环对收到的 HYPERCALL 记录未处理调用，对 GZ、IPI、IDLE 返回 `EXCP_INTERRUPT`。退出计数本身不能证明次核已执行入口或完成中断应答。 | [vCPU 退出分派](../accel/gzvm/gzvm.c) |
| 按需分页 | 源码注释说明，尚无物理页支撑的映射可能触发 SIGBUS。补页路径依赖已登记的内存槽，不能把任意 SIGBUS 都视作正常缺页。 | [信号处理说明](../accel/gzvm/gzvm-signal.c) |
| UEFI | 固件通过 `-bios` 加载，大小必须为正且不超过 flash 窗口。与已挂接的 pflash 后端混用会终止启动。直接加载内核是另一条启动路径。 | [固件加载检查](../hw/arm/virt.c) |
| 重启 | 收到 SYSTEM_RESET 后请求退出，返回重启状态码 82。启动器需要识别该状态并重新启动实例。仅凭这条日志无法判断客户机为什么复位。 | [系统事件](../accel/gzvm/gzvm-mmio.c)、[状态码](../include/system/gzvm.h) |
| 实验性调度 | 手机放置策略默认关闭，针对特定八核布局。它按 QEMU UI 输入判断空闲，直通输入不可见，后台任务可能被误判。 | [适用条件](../accel/gzvm/placement.md) |

## 真机兼容性记录

以下为 8 vCPU、4096 MiB 测试结果。独立测试中显式调用转接代码的成功次数不能计作操作系统启动成功次数。

| 项目 | 观察 | 结论范围 |
| --- | --- | --- |
| PSCI CPU_ON | 原生 HVC 携带非零 context_id 的 21 次测试均返回 −2。显式转接后 21 次均成功。Windows ARM64 26100.4349 的 5 次启动中有 3 次捕获到停止码 `0xA0`，参数为 `0xBEEF, 0x8003, 0xC4000003, -2`。 | 这 3 次可定位到 CPU_ON 失败。另 2 次未捕获同一现场。尚未实现对任意客户机透明的转接。 |
| SGI 广播 | IRM 广播的 21 个预期接收目标均未应答。改为逐目标发送后 21 个均观察到 IAR 和 EOI。 | 定向投递可用。该差异可独立复现，不能据此把上述 CPU_ON 失败归因于广播。 |
| Parking Protocol | 实验配置下记录到 `0x5C / 0x203`，HAL 在次核跳转前失败，约 10 秒后 CPU0 请求复位。 | 该次延迟发生在崩溃之后，不能作为 CPU1 初始化超时或页表异常的证据。 |
| Ubuntu 对照 | 主线测试连续 3 次到达登录提示，识别 8 个 vCPU，期间未见网卡 TX 超时。 | 仅覆盖启动阶段，桌面、持续网络负载和长期空闲尚未由这组测试验证。 |
