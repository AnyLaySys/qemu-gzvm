#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
src=$(realpath "${1:?source tree}")
obj=$(realpath -m "${2:?new output directory}")
config=$(realpath "${3:?target config.gz}")
mkdir "$obj"
gzip -dc "$config" > "$obj/.config"
cp "$obj/.config" "$obj/input.config"
args=(-C "$src" O="$obj" ARCH=arm64 LLVM="${LLVM:-1}" -j"${JOBS:-4}")
make "${args[@]}" olddefconfig
make "${args[@]}" modules_prepare
diff -u "$obj/input.config" "$obj/.config" > "$obj/config.diff" || test "$?" = 1
cat "$obj/include/config/kernel.release"
echo "Review $obj/config.diff. modules_prepare does not produce Module.symvers."
