# AURIX TC4x on the TC397 branch

This local experimental port uses the TC4x models from `qemu_tricore`
revision `2f63db1` with the QEMU 11.1.50 APIs on `tc397-board`. The checkout
is self-contained. It includes AI-assisted changes for local use only.
See [QEMU code provenance](../docs/devel/code-provenance.rst).

| Machine | Model |
| --- | --- |
| `tc4z` | TC4Z application board |
| `tc49` | TC49x application board |
| `tc4dx` | Compatibility name for `tc4z` |
| `KIT_A3G_TC4D7_LITE` | TC4D7 Lite kit |

All four use the `tc4x` CPU and create six cores. The board selects the
boot core and firmware releases secondary cores. Leave the CPU count at
its default. Device coverage varies by machine. Unimplemented registers
and simplified timing limit the model's use for hardware validation.

## Build on Linux or WSL

Use the [TC397 build dependencies](../tc397/README.md#build). Run the
following from the QEMU repository root. Use a separate build directory
when the existing TC397 build was configured without tests.

```bash
src=$PWD
export QEMU_BUILD_DIR="$HOME/qemu-tc4x-build"
mkdir -p "$QEMU_BUILD_DIR"
(cd "$QEMU_BUILD_DIR" && "$src/configure" \
    --target-list=tricore-softmmu --without-default-features \
    --disable-docs --disable-tools --disable-user --disable-fdt \
    --enable-pixman --enable-vnc --enable-slirp --enable-hmp --enable-tests)
ninja -C "$QEMU_BUILD_DIR" qemu-system-tricore
qemu="$QEMU_BUILD_DIR/qemu-system-tricore"
"$qemu" -machine help
```

## Boot firmware

The loader accepts TriCore ELF and Intel HEX images. Raw binaries load at
`0x80000000`. Use `-S` to start paused. Replace the example file names with
the corresponding images for the selected machine.

```bash
"$qemu" -M tc4z -kernel merged.hex -display none -serial stdio -nic none
"$qemu" -M tc49,cp=cp.hex -kernel rtos.elf -display none -serial stdio -nic none
```

With separate images the CP image loads first. The reset PC uses
`cp-entry` if specified, otherwise the CP entry point. Without a CP image
use `boot-entry` to override the kernel entry. The virtual clock resumes
at vCPU execution after a running reset. For reproducible instruction
timing use `-accel tcg,thread=single -icount shift=3,sleep=off`. Wall-clock
watchdog tests are sensitive to host scheduling under load.

## TCG performance

The port uses the TCG changes from `qemu_tricore` revision `2f63db1`.
Shared changes include inline register preferences during translation,
a fast path for indirect branches and two jump-cache entries per hash.
The larger cache reserves about 2 MiB per vCPU on 64-bit hosts, up from
64 KiB. Other TCG targets share this cost. The TriCore frontend supplies
the interrupt check, flash pretranslation and MMIO boundary hints.
TC1.8 can keep the jump cache across PSW attribute changes. MPU mapping
changes still invalidate the cache.

Run the binary directly for the default behavior. To try the reference
timer, device, BQL and startup settings on Linux, run the following.

```bash
python3 scripts/tc4x-tcg.py --profile native --show-profile
python3 scripts/tc4x-tcg.py --profile native --qemu "$qemu" -- \
    -M tc4z -accel tcg,thread=multi -kernel merged.hex -display none
```

The launcher sets defaults in the child process. Existing environment
variables take priority. Many switches use presence as the enable flag,
so unset them to restore the binary defaults. Both profiles slow virtual
time during the first 10 ms of guest time. The optional `wsl-debug` profile
also requests a 5 s delay for selected secondary cores. Use a direct
launch for timing comparisons without those adjustments. The launcher
omits the reference fork's separate socket receive policy.

For fixed single-threaded icount, `TC4X_QMP_CLOCK_HANDOFF=1` allows the
experimental QMP sequence `stop`, `x-tcg-switch-to-realtime`, `cont`.
This is a one-way change to host-paced time and keeps the current
threading model. Replay and aligned icount are unsupported.

### Reproduce the branch microbenchmark

Build commit `d46e3f8566` separately with the same compiler options.
On an idle Linux or WSL host, run the following with HMP enabled.

```bash
python3 scripts/tc4x-tcg-bench.py --baseline /path/to/old/qemu-system-tricore \
    --qemu "$qemu" --rounds 7 --seconds 0.6
```

The script clears inherited `TC4X_*` options, alternates the two binaries
and measures the median guest loop count per second after warmup. Each
iteration increments a counter, stores it in RAM and takes two indirect
jumps. The conflict case deliberately maps both destinations to one
cache slot. Its speedup is specific to that pattern. Whole-firmware
startup, interrupt latency and CAN timing need separate measurements.

## Regression tests

Run `bash tc4x/test.sh` from the repository root with `QEMU_BUILD_DIR` set.
The tests generate their own fixtures. Historical migration tests report
SKIP when no matching old QEMU executable is supplied. The CPU and reset
checks retain their reports in the printed results directory.

To check multi-threaded reset timing and CAN/SFR diagnostics separately,
run these after the main suite on an otherwise idle host. Both commands
create a fresh output directory.

```bash
reports=$(mktemp -d "$QEMU_BUILD_DIR/tc4x-extra.XXXXXXXX")
python3 scripts/tc4x-reset-realtime-smoke.py --accel multi \
    --qemu "$qemu" --output "$reports/multi"
python3 scripts/tc4x-dbg-smoke.py --qemu "$qemu" \
    --qtest "$QEMU_BUILD_DIR/tests/qtest/tricore-tc4z-test" \
    --output "$reports/diagnostics"
```

For [TC397 regression](../tc397/README.md), build its five ELF fixtures
and run `bash tc397/scripts/test-all.sh` with the same build directory.
Customer images, DDS peers and long-duration CAN tests are outside the
local regression suite.
