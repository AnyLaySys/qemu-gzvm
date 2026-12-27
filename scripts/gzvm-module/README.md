# 单独构建 GenieZone 驱动

针对 [MT6991 6.6.89 源码](https://github.com/Alhkxsj/android_kernel_oneplus_mt6991/tree/4c3b905f6f7cf13ce57a6d85c16458f7c660c666)。
在 Linux 运行，需要内核构建依赖、LLVM、Python 3、patch 和 kmod。脚本复制两个 GenieZone 源目录到新的输出目录，不修改内核源码，不安装模块。

## 编译检查

在此目录执行。将设备的 /proc/config.gz 保存到本机，按环境设置 LLVM（例如 LLVM=-19）。
每次构建使用新的输出目录。编译宿主与目标设备可以不同。

```sh
bash prepare.sh "$SRC" "$WORK/prepared" "$WORK/config.gz"
bash build.sh "$SRC" "$WORK/prepared" "$WORK/original" stock object
bash build.sh "$SRC" "$WORK/prepared" "$WORK/changed" irq object
bash build.sh "$SRC" "$WORK/prepared" "$WORK/perf" perf reference
```

stock 使用原始代码。irq 在副本上依次应用 idle-irq.patch 和 lifecycle.patch。
perf 在 irq 基础上继续应用 perf.patch：
- `gzvm_ioevent_write` 改用 SRCU 无锁遍历（`irq_srcu`），消除多核并发 VirtIO 门铃写对 VM 级 `ioevent_lock` 的争用。
- `gzvm_handle_guest_idle` 增加 KVM 风格自适应 halt-polling（通过 `/sys/kernel/gzvm/halt_poll_ns` 动态调节，默认 200000 ns，设为 0 关闭），命中时绕过 `hrtimer` + `schedule()` + IPI 唤醒路径，空闲时自动退回 0 零功耗。
- `handle_block_demand_page` 将 2 MiB 块缺页内的 `pin_user_pages` 与 `mem_lock` 插入批量化，把单次 512 轮锁争用降为 1 轮。
- `gzvm_vcpu_run` 保留 `need_userspace == true` 的退出结果不被并发 `signal_pending` 覆盖为 `-ERESTARTSYS`。
成功断言后才发出唤醒，SPI 和 IPI 保留全体唤醒，私有计时器只通知所属 vCPU。
原子交换用于合并唤醒提示，事件计数仍由 eventfd 维护。缺少客户机 EOI 通知时拒绝 RESAMPLE，不能据此推断已实现 EOI。
QEMU 当前的 MSI 和 VirtIO INTx 均不传 resamplefd。

reference 只供离线链接。它从源码的 Android STG 基准读取符号，保留命名空间并统一按 GPL 限制检查。
产物 gzvm.ko.reference 禁止加载。此模式没有真实内核的 Module.symvers 和 vmlinux，Kbuild 可能警告缺少符号表并跳过 BTF。
即使版本记录全部相同，也只能说明引用了相同的基准，不能证明编译所得结构布局、签名和运行时兼容。

## 对照目标内核

使用与设备内核配套的完整 Kbuild 输出，包含真实的 Module.symvers、生成头文件和配置。
启用模块 BTF 时还应提供对应 vmlinux。先核对编译器、配置差异和发布标识。
仅运行 modules_prepare 不会生成完整符号表。

```sh
export TARGET_RELEASE="$(cat "$WORK/device-uname-r")"
export STOCK_KO="$WORK/stock/gzvm.ko"
bash build.sh "$SRC" "$KERNEL_OUT" "$WORK/baseline" stock module
bash build.sh "$SRC" "$KERNEL_OUT" "$WORK/candidate" irq module
```

module 检查内核发布标识、模块名、vermagic、依赖及全部导入符号 CRC。版本检查不代替设备签名策略、内核 ABI 审核或开机恢复方案。不要在有虚拟机运行时替换模块。

## IOEVENTFD 和虚拟机回收

同地址同宽度的队列可以分别匹配不同数据。重复匹配和通配冲突仍返回 EEXIST。
VM 关闭时释放剩余的 IOEVENTFD 引用。创建 VM 后若无法分配文件描述符，立即销毁 VM。
内存槽要求覆盖完整 VMA。零长度注销返回 EOPNOTSUPP，映射随 VM 销毁，不能据此提前复用运行中的客户机地址。

用 Android NDK 编译回归测试，将生成的程序放入设备 ALS 测试目录，在虚拟机关机时执行。

```sh
"$CC" -I"$SRC/include/uapi" test-ioeventfd.c -o test-ioeventfd
```

程序创建并关闭 8 个 VM，检查不同数据、重复匹配、通配冲突、撤销及空槽返回值。
每轮故意保留一项注册到 VM 关闭。此测试不执行客户机指令，实际通知投递需配合客户机 I/O 验证。
