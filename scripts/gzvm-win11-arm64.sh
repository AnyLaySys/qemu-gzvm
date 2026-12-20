#!/bin/sh
# Tested on MT6991 with the GZVM Win26100 firmware and a raw disk export.
set -eu
if [ "$#" -ne 3 ]; then
    echo "usage: $0 firmware.fd disk.raw firmware-directory" >&2
    exit 2
fi
case "$2" in
    *,*) echo "Disk path must not contain a comma" >&2; exit 2 ;;
esac
# Keep the Linux default intact. Only this Windows profile uses PCI INTx
# through pci_set_irq(). Other GZVM irqfds remain enabled.
export GZVM_INTX_IRQFD=off GZVM_PHONE_PLACEMENT=1
exec "${QEMU:-qemu-system-aarch64}" -L "$3" \
    -M virt,accel=gzvm,gic-version=3 -cpu host -smp 8 -m 4096 \
    -nodefaults -display none -serial stdio -device ramfb -bios "$1" \
    -drive "if=none,file=$2,format=raw,id=w" \
    -device virtio-blk-pci,drive=w,disable-legacy=on,num-queues=1 \
    -monitor none -no-reboot
