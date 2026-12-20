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
export GZVM_PHONE_PLACEMENT=1
case "$2" in
    *.qcow2) format=qcow2 ;;
    *.raw|*.img) format=raw ;;
    *) echo "Expected .qcow2, .img or .raw" >&2; exit 2 ;;
esac
exec "${QEMU:-qemu-system-aarch64}" -L "$3" \
    -M virt,accel=gzvm,gic-version=3 -cpu host -smp 8 -m 4096 \
    -nodefaults -display none -serial stdio -device ramfb,use-legacy-x86-rom=off -bios "$1" \
    -drive "if=none,file=$2,format=$format,id=w" \
    -device virtio-blk-pci,drive=w,disable-legacy=on,num-queues=1 \
    -monitor none -no-reboot
