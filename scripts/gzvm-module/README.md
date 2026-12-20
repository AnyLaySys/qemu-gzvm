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
bash build.sh "$SRC" "$WORK/prepared" "$WORK/offline" irq reference
```

stock 使用原始代码。irq 在副本上应用 idle-irq.patch。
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
