#!/usr/bin/env bash
set -euo pipefail
source_root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
build_dir=${QEMU_BUILD_DIR:-"$source_root/build"}
mkdir -p "$build_dir"
build_dir=$(cd "$build_dir" && pwd)
if [[ ! -f "$build_dir/build.ninja" ]]; then
    (cd "$build_dir" && "$source_root/configure" \
        --target-list=tricore-softmmu --disable-docs --disable-werror \
        --disable-tools --disable-user --disable-fdt --without-default-features \
        --enable-pixman --enable-vnc --enable-slirp --enable-hmp)
fi
if ! grep -q '^#define CONFIG_HMP' "$build_dir/config-host.h"; then
    "$build_dir/pyvenv/bin/meson" configure "$build_dir" -Dhmp=enabled
fi
ninja -C "$build_dir" -j "${JOBS:-4}" qemu-system-tricore
