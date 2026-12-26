#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Validate the actual build, including the copy destined for ALS.
set -euo pipefail
export LC_ALL=C
src=$1 build=$2 out=$3 jni=$4 readelf=$5
devices="$build/aarch64-softmmu-config-devices.mak"
manifest="$out/gzvm-devices.mak"
cp "$devices" "$manifest"
while read -r setting; do
    grep -Fxq "$setting" "$manifest" || { echo "Missing $setting" >&2; exit 1; }
done < <(grep '^CONFIG_.*=y$' "$src/configs/devices/aarch64-softmmu/gzvm.mak")
grep -Eq '^#define CONFIG_ZSTD( 1)?$' "$build/config-host.h"
for file in "$out"/{qemu-img,qemu-io,qemu-system-aarch64,libqemu-gzvm.so} "$jni/libqemu-gzvm.so"; do
    "$readelf" -h "$file" | grep AArch64
    for fmt in raw qcow2 qcow vdi vhdx vmdk vpc parallels qed cloop bochs dmg vvfat; do
        grep -aqF "$fmt" "$file" || { echo "$file lacks $fmt" >&2; exit 1; }
    done
done
# virtio-gpu-kbase must be linked into the binary (no --enable-modules); both
# GPU paths (Mali native context + VirGL fallback) must ship together.
for file in "$out"/{qemu-system-aarch64,libqemu-gzvm.so} "$jni/libqemu-gzvm.so"; do
    grep -aqF "virtio-gpu-kbase-pci" "$file" || { echo "$file lacks virtio-gpu-kbase-pci" >&2; exit 1; }
done
for file in "$out"/{qemu-system-aarch64,libqemu-gzvm.so} "$jni/libqemu-gzvm.so"; do
    for feature in GZVM_PHONE_PLACEMENT ramfb virtio-{blk,scsi,net,rng,balloon,serial,gpu-gl,keyboard,tablet,mouse,sound}-pci \
                   qemu-xhci usb-kbd usb-tablet usb-storage nvme ich9-ahci; do
        grep -aqF "$feature" "$file" || { echo "$file lacks $feature" >&2; exit 1; }
    done
done
