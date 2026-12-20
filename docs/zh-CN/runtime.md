<!-- SPDX-License-Identifier: GPL-2.0-or-later -->
<!-- Copyright (c) 2026 AnyLaySys -->

[English](../runtime.md) | [简体中文](runtime.md)

# 运行时接口

ALS 应用加载 `libqemu-gzvm.so`。`JNI_OnLoad` 在 `sui.k.als.qemu.vm.VMNative` 和 `sui.k.als.qemu.vm.AGL` 上注册原生方法。

## VMNative

| 方法 | 说明 |
| --- | --- |
| `int grantRoot()` | 申请 GZ 驱动需要的权限。成功返回 `0`，失败返回 errno。 |
| `int run(String workDir, String[] args, int audioFd)` | 运行 QEMU，直到客户机关机或调用 `stop()`。 |
| `void pointer(float x, float y, int buttons)` | 发送指针位置和按钮状态。 |
| `void scroll(float x, float y)` | 发送滚轮事件。`y` 为负表示向上。 |
| `void key(int scanCode, boolean down)` | 发送 Linux 键码。 |
| `void stop()` | 请求关闭客户机。 |

### run()

`run()` 会阻塞调用线程，应放在工作线程里执行，不要放在 Android UI 线程。

- `workDir` 是本次调用的进程工作目录。`args` 里的相对路径相对于它解析。
- `args` 原样传给 `qemu_init()`。第 0 个元素是程序名，和 QEMU 命令行一致。
- `audioFd` 传给 AAudio 输入路径。没有音频描述符时传 `-1`。
- VM 正在运行时再次调用会返回 `-EBUSY`。
- `workDir` 或 `args` 为 `null` 时返回 `-EINVAL`。

一个典型的命令行：

```text
qemu-system-aarch64 -M virt -accel gzvm -cpu host -m 4096 -smp 8
    -bios /path/to/QEMU_EFI.fd
```

原生层不会增加或改写参数。它先启动 logcat 管道，调用 `qemu_init()` 和 `qemu_main_loop()`，返回后清空输入队列、停止 AGL，并恢复原来的工作目录。下一次 `run()` 会启动新的 QEMU 实例，不会在原实例上重置状态。

`run()` 返回 `qemu_main_loop()` 的状态。客户机重启返回 82（`GZVM_VM_RESTART_STATUS`），正常关机返回 QEMU 的关机状态。

### grantRoot()

`grantRoot()` 的返回值：

- `0`：请求后进程已有权限；
- `ENODEV`：`/dev/gzvm` 不可用；
- 内核 errno：请求被拒绝；
- `EPERM`：请求后进程仍没有权限。

调用 `run()` 前先检查返回值。

## 输入

指针坐标使用传给 `AGL.setSurface()` 的 surface 坐标系。QEMU 会把它裁剪到当前 viewport。

按钮位：

| 按钮 | 值 |
| --- | --- |
| 左键 | 1 |
| 右键 | 2 |
| 中键 | 4 |
| 侧键 | 8 |
| 扩展键 | 16 |

`key()` 接收的是 Linux 键码，不是扫描码，尽管 Java 参数名叫 `scanCode`。QEMU 会用 `qemu_input_linux_to_qcode()` 转换后再发给客户机。

## AGL

| 方法 | 说明 |
| --- | --- |
| `void setSurface(Surface surface, float refreshRate)` | 绑定或解绑显示 surface。 |

`refreshRate` 单位是 Hz，内部会转成 mHz。传 0 或无效值时关闭刷新率提示。传 `null` 解绑当前 surface。AGL 会自己持有 `ANativeWindow` 引用，调用方在返回后可以释放 surface。

显示后端注册名为 `agl`。如果应用没有自己选择显示方式，传 `-display agl`。

## 日志

`run()` 运行期间，QEMU 的 stdout 和 stderr 会以 `QEMU-GZVM` 为 tag 写入 logcat。`gz_report()` 的输出带 ANSI 颜色码，过滤时看 tag 和正文，不要依赖颜色前缀。

## 环境变量

| 变量 | 作用 |
| --- | --- |
| `GZVM_EVENT_IDX=on` | 向客户机提供 `VIRTIO_RING_F_EVENT_IDX`。默认关闭。 |
| `GZVM_INTX_IRQFD=off` | virtio-pci INTx 改走 `GZVM_IRQ_LINE`，不用 irqfd。仅用于排查；可靠路径是 irqfd。 |

这两个变量在每个进程中只读取一次。

### Windows 11 ARM64 真机启动

在 MT6991 上，使用带 Win26100 兼容支持的 QEMU 固件、8 核和 4096 MiB，
通过 `QEMU=./qemu-system-aarch64 sh scripts/gzvm-win11-arm64.sh qre.fd virtual.raw fw`
运行无界面测试。第二个参数必须是独占使用的 raw 盘或 raw 导出，禁止直接传入 qcow2。
脚本没有配置交互输入，建议使用独立的临时写入层。诊断版可在新的工作目录设置
`GZVM_CAPTURE_RAMFB=1 GZVM_RAMFB_SECONDS=125`，已有 ramfb.xrgb 不会被覆盖。

在测试的 Windows 26100 镜像上，现代单队列 virtio-blk-pci 使用默认 INTx irqfd
时停在内核交接附近，改用 GZVM_INTX_IRQFD=off 后观察到桌面。
这是该配置的兼容措施，尚未定位中断丢失的具体环节。其他客户机仍使用原默认值。
