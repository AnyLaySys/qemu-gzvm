#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-only
set -euo pipefail
# build.sh SOURCE KBUILD_OUTPUT NEW_MODULE_DIR [stock|irq|perf] [object|reference|module]
src=$(realpath "${1:?kernel source}")
obj=$(realpath "${2:?prepared kernel output}")
out=$(realpath -m "${3:?new output directory}")
here=$(dirname "$(realpath "$0")")
mode=${4:-perf}
target=${5:-object}
grep -qx CONFIG_MTK_GZVM=m "$obj/.config"
test -s "$obj/include/generated/utsrelease.h"
mkdir "$out"
cp "$src"/{drivers/virt,arch/arm64}/geniezone/*.[ch] "$out/"
# Keep the object list in sync with the selected vendor tree.
sed -n '/^gzvm-y/,$p' "$src/drivers/virt/geniezone/Makefile" |
    sed 's|$(GZVM_DIR)/||g' > "$out/Kbuild"
sed -n '/^gzvm-y/,$p' "$src/arch/arm64/geniezone/Makefile" >> "$out/Kbuild"
case $mode in
    perf) patch --batch -F0 -d "$out" -p1 < "$here/idle-irq.patch"
          patch --batch -F0 -d "$out" -p1 < "$here/lifecycle.patch"
          patch --batch -F0 -d "$out" -p1 < "$here/perf.patch" ;;
    irq) patch --batch -F0 -d "$out" -p1 < "$here/idle-irq.patch"
         patch --batch -F0 -d "$out" -p1 < "$here/lifecycle.patch" ;;
    stock) ;;
    *) exit 2 ;;
esac
case $target in
    object) goal=gzvm.o ;;
    reference)
        test ! -e "$obj/Module.symvers" || exit 1
        python3 "$here/reference-kmi.py" "$src/android/abi_gki_aarch64.stg" > "$out/kmi.symvers"
        export KBUILD_EXTRA_SYMBOLS="$out/kmi.symvers"
        echo "Offline link only. Do not load this module." >&2
        goal=modules ;;
    module)
        test -s "$obj/Module.symvers" || { echo "Missing matching Module.symvers" >&2; exit 1; }
        test "$(cat "$obj/include/config/kernel.release")" = "${TARGET_RELEASE:?target uname -r}" || { echo "Kernel release mismatch" >&2; exit 1; }
        test -s "${STOCK_KO:?stock gzvm.ko}"
        unset KBUILD_EXTRA_SYMBOLS
        goal=modules ;;
    *) exit 2 ;;
esac
unset KBUILD_MODPOST_WARN KBUILD_MODPOST_NOFINAL
make -C "$src" O="$obj" ARCH=arm64 LLVM="${LLVM:-1}" M="$out" -j"${JOBS:-4}" "$goal"
if [[ $target == reference ]]; then
    mv "$out/gzvm.ko" "$out/gzvm.ko.reference"
fi
if [[ $target == module ]]; then
    python3 "$here/check-abi.py" "$STOCK_KO" "$out/gzvm.ko" "$TARGET_RELEASE" || {
        mv "$out/gzvm.ko" "$out/gzvm.ko.rejected"
        exit 1
    }
fi
