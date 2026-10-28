# TC397 official-base validation — 2026-10-28

## Result

All ten TC397 functional scripts passed, producing 28 PASS summaries.
All 21 unchanged upstream TriCore instruction/CSA tests also passed on the
existing `tricore_testboard`.

## Environment

- Official source baseline: `d29412cca54899ba87d5ea5d61e8bad7643b15f0`.
- QEMU: 11.1.50, `tricore-softmmu`, native x86-64 TCG backend.
- Build/test host: Ubuntu under WSL on Windows; GCC 13.3.0, Python 3.12.3.
- Firmware compiler: TriCore GCC 11.3.1 20221230, `-mcpu=tc39xx -mtc162`.
- Enabled build features include Pixman, VNC, libslirp and HMP.
- Tested QEMU executable SHA256:
  `15474ed85362b85800defd2d370822b131fe21655f3f1d3188283187c618083f`.

## Functional checks

| Test script | Result | Checked behavior |
|---|---|---|
| `test-board.py` | PASS | RAM aliases, GPIO input/output/LED, STM time/IRQ, reset, ELF entry |
| `test-firmware.py` | PASS | CPU0 RAM/GPIO/STM/UART, QSPI loopback, invalid ELF rejection |
| `test-qspi-tft.py` | PASS | Six QSPI banks, FIFO/IRQ, TFT protocol/pixels, touch and QMP pointer input |
| `test-tft-demo.py` | PASS | Actual CPU draws 320x240 bars; screenshot and real VNC pixels match |
| `test-multicore.py` | PASS | Six TCG CPUs, per-core DSPR/PSPR, LMU, SRC arbitration, IRQ/RFE, reset/repeat |
| `test-ethernet.py` | PASS | PHY/MDIO, four-channel DMA, rings, fragmentation, faults, socket TX/RX, NAT ARP |
| `test-sd.py` | PASS | Empty socket, SPI initialization/block I/O, persistence, eject/card detect |
| `test-i2c-rtc.py` | PASS | FIFO/repeated start/errors, date/alarm/backup, SRAM/EEPROM persistence, wake |
| `test-power.py` | PASS | SPI parity/protection, standby/wake/reset, watchdog windows, challenge response, failsafe |
| `test-peripherals-firmware.py` | PASS | Actual CPU configures PMIC, reads RTC SRAM and a 512-byte SD block |

See [functional test output](regression-2026-10-28.txt) and
[upstream CPU test output](upstream-tcg-2026-10-28.txt).

## Commands

From the repository root, after compiling the firmware:

```bash
export QEMU_BUILD_DIR="$HOME/qemu-tc397-mainline-build"
bash tc397/scripts/build-qemu.sh
SKIP_BUILD=1 bash tc397/scripts/test-all.sh
QEMU_TEST_BINARY="$QEMU_BUILD_DIR/qemu-system-tricore" \
  python3 tc397/scripts/test-upstream-tcg.py
```

For the last command, first build the upstream test ELFs with
`tc397/scripts/build-upstream-tests.ps1`; see `tc397/README.md`.

## Limits

These results establish the listed functional subsets, not complete TC397
hardware support. No complete BootROM/BMHD, Flash/ECC, general DMA, CAN/LIN,
analog, safety/security or timing-accuracy validation was performed.
Nested IRQ/context exhaustion/NMI and migration were not comprehensively tested.
This stage did not rebuild or validate a native Windows executable.
