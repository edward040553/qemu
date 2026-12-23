#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
set -euo pipefail

root=$(cd "$(dirname "$0")/.." && pwd)
build=$(cd "${QEMU_BUILD_DIR:-$root/build}" && pwd)
export QTEST_QEMU_BINARY="$build/qemu-system-tricore"
tests=(
    tests/unit/test-can-chardev
    tests/qtest/tricore-can-transport
    tests/qtest/tricore-can-transport-api
    tests/qtest/tricore-ici-multicore
    tests/qtest/tricore-dma-acceptance
    tests/qtest/tricore-register-semantics
    tests/qtest/tricore-mmio-fuzz
    tests/qtest/tricore-tc4z-test
)
ninja -C "$build" -j "${JOBS:-4}" qemu-system-tricore "${tests[@]}"
results=$(mktemp -d "$build/tc4x-results.XXXXXXXX")
echo "TC4x results in $results"
for test in "${tests[@]}"; do
    "$build/$test" 2>&1 | tee "$results/${test##*/}.log"
done
python3 "$root/scripts/tc4z-cpu-smoke.py" \
    --qemu "$QTEST_QEMU_BINARY" --output "$results/cpu"
python3 "$root/scripts/tc4x-reset-realtime-smoke.py" \
    --qemu "$QTEST_QEMU_BINARY" --output "$results/reset"
