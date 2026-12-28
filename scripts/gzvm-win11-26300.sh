#!/bin/bash
# MT6991 Windows 26300.9457. One MSI-X vector per function avoids
# viostor splitting config and queue interrupts across processors.
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
base="$root/win11-img/tiny-win11-arm64.qcow2"
disk=$base
mode=(-snapshot)
if [[ $# == 2 && $1 == --persistent-copy ]]; then
    disk=$(realpath "$2")
    [[ -f $disk && ! $disk -ef $base && $disk != *,* ]] || exit 2
    mode=()
elif [[ $# != 0 ]]; then
    echo "Usage: $0 [--persistent-copy writable-copy.qcow2]" >&2
    exit 2
fi
# Private network by default. Supply a QEMU netdev with id=n0 for an uplink.
exec "$root/qemu-gzvm/build/qemu-system-aarch64" -M virt -accel gzvm -cpu host -smp 8 -m 4096M \
    -bios "$root/edk2-aarch64-gzvm/Build/ArmVirtGzvm-AArch64/RELEASE_GCC5/FV/edk2-aarch64-gzvm.fd" \
    -L "$root/qemu-gzvm/pc-bios" "${mode[@]}" \
    -drive "file=$disk,format=qcow2,if=none,id=dr0,cache=writeback,aio=threads,discard=off" \
    -device virtio-blk-pci,drive=dr0,num-queues=1,disable-legacy=on,disable-modern=off,bootindex=1,vectors=1 \
    -netdev "${NETDEV:-hubport,id=n0,hubid=0}" \
    -device virtio-keyboard-pci,vectors=1 -device virtio-tablet-pci,vectors=1 \
    -device virtio-net-pci,netdev=n0,vectors=1 -device ramfb -display none -serial stdio \
    -qmp "unix:${QMP_SOCKET:-/tmp/gzvm-win-$$.sock},server=on,wait=off"
