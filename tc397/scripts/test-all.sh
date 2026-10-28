#!/usr/bin/env bash
# Functional regression of the TC397 board and reusable SoC.
set -euo pipefail
source_root=$(cd -- "$(dirname -- "$0")/../.." && pwd)
build_dir=${QEMU_BUILD_DIR:-"$source_root/build"}
if [[ ${SKIP_BUILD:-0} != 1 ]]; then
    bash "$source_root/tc397/scripts/build-qemu.sh"
fi
export QEMU_TEST_BINARY=${QEMU_TEST_BINARY:-"$build_dir/qemu-system-tricore"}
cd "$source_root/tc397"
mkdir -p build
for firmware in smoke tft-demo multicore ethernet peripherals; do
    if [[ ! -f "build/$firmware.elf" ]]; then
        echo "Missing build/$firmware.elf: run build-firmware.sh or build-firmware.ps1" >&2
        exit 1
    fi
done
python3 scripts/test-soc.py
python3 scripts/test-board.py --kernel build/smoke.elf
python3 scripts/test-firmware.py --qemu "$QEMU_TEST_BINARY"
for test in qspi-tft tft-demo multicore ethernet sd i2c-rtc power peripherals-firmware; do
    python3 "scripts/test-$test.py"
done
