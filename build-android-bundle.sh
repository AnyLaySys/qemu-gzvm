#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail
cd "$(dirname "$0")"
export ANDROID_HOME="${ANDROID_HOME:-$HOME/Android/Sdk}"
mkdir -p build
stage=$(mktemp -d "$PWD/build/bundle.XXXXXX")
trap 'rm -rf -- "$stage"' EXIT
mkdir -p "$stage/app/src/main"
alsDir="$stage" ./build.sh
tar -czf "$stage/android-gzvm.tar.gz" -C build/out qemu-gzvm -C "$stage/app/src/main" jniLibs
mv "$stage/android-gzvm.tar.gz" build/android-gzvm.tar.gz
echo "$PWD/build/android-gzvm.tar.gz"
