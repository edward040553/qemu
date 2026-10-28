# TC397 ownership-refactor validation — 2026-10-28

## Change

The implementation puts the six CPUs, per-core
memory views, CPU module registers and implemented STM/ASCLIN/QSPI/I2C/PORT/GETH
devices in `tc397b-soc`. The TFT machine connects external components and selects
the board's backend/pullup/boot policy. A new minimal `tc397-testboard` uses the
same SoC without TFT-board peripherals.

CPU/IR object coupling is replaced by a priority-valued input and acknowledge
output. Architectural CORE_ID/TOS mapping, guest MMIO addresses and the main
machine name remain unchanged. Debugger/QMP object paths have changed as
documented in [the architecture guide](soc-architecture.md).

The emulator-only exit helper was moved out of the chip and into the TFT board.
It now registers its MMIO region with SysBus rather than relying on manual
mapping from the SoC. No new hardware peripheral coverage is claimed.

## Environment and executable

Ubuntu/WSL, GCC 13.3.0, QEMU 11.1.50, x86-64 TCG; HMP, Pixman, VNC and libslirp
enabled. Native Windows was not rebuilt in this step.

Tested executable SHA256:
`79042fa3146bc0609ab32cf9547852c7bffe29b055c2099f0a250c268fb843be`.

## Results

| Group | Result |
|---|---|
| SoC reuse/ownership | PASS: both minimal and TFT machines use the same six-core SoC; board-only devices/pullups remain outside it |
| CPU/controller interface | PASS: priority passes to ICR.PIPN, acknowledge clears the winner, LASR captures it, next request is selected, reset clears routing state |
| Full board regression | PASS: all 11 scripts, 30 PASS summaries |
| Existing upstream TriCore tests | PASS: all 21 instruction/CSA tests |

The board regression includes ELF/reset behavior, GPIO, six-core local memory
isolation, IRQ/RFE and repeat after reset, actual TFT firmware drawing and VNC
pixels, GETH DMA/PHY/socket/NAT traffic, SD persistence, I2C/RTC and PMIC
power/reset/wake/watchdog behavior. Moving the power/boot interfaces into the
SoC did not regress the existing reset-button/standby/failsafe tests.

## Evidence and reproduction

The checked-in [test output](soc-refactor-results-2026-10-28.txt) contains the
board suite and upstream CPU test results.

```bash
export QEMU_BUILD_DIR="$HOME/qemu-tc397-mainline-build"
bash tc397/scripts/build-qemu.sh
SKIP_BUILD=1 bash tc397/scripts/test-all.sh
QEMU_TEST_BINARY="$QEMU_BUILD_DIR/qemu-system-tricore" \
  python3 tc397/scripts/test-upstream-tcg.py
```
