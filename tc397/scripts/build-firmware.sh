#!/usr/bin/env bash
set -euo pipefail
project_root=$(cd -- "$(dirname -- "$0")/.." && pwd)
compiler=${TRICORE_CC:-tricore-elf-gcc}
mkdir -p "$project_root/build"
for firmware in smoke tft-demo multicore ethernet peripherals; do
    "$compiler" -mcpu=tc39xx -mtc162 -O2 -g -ffreestanding -fno-builtin \
        -nostdlib -Wl,--build-id=none -Wl,-e,_start \
        -T "$project_root/firmware/link.ld" \
        "$project_root/firmware/start.S" "$project_root/firmware/$firmware.c" \
        -o "$project_root/build/$firmware.elf"
done
