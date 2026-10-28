# TC397 TFT board on official QEMU

This is an experimental branch based on official QEMU commit
`d29412cca54899ba87d5ea5d61e8bad7643b15f0` (11.1.50).
It adds the `KIT_A2G_TC397_5V_TFT` partial digital board model.
No third-party QEMU repository is required to build or run this checkout.

The existing official TriCore decoder, arithmetic/floating-point helpers and
synchronous exception implementation are retained. The board uses the existing
`tc37x` CPU model (TriCore 1.6.2), with CPU identity, interrupt inputs, context
entry and WAIT support added for TC397. No TC4xx CPU, TC499 board, or third-party
semihosting implementation is included.

This branch is for personal experiments. It contains AI-assisted changes and
is not intended for submission to QEMU upstream; see
[QEMU code provenance policy](../docs/devel/code-provenance.rst).

## Build

Linux/WSL host dependencies: GCC, Ninja, pkg-config, Python 3/venv,
GLib development files, Pixman development files, and libslirp development files.
QEMU's configure step may download its ordinary Python/subproject dependencies.

From the QEMU repository root:

```bash
bash tc397/scripts/build-qemu.sh
```

`QEMU_BUILD_DIR` selects an out-of-tree build directory; `JOBS` controls the
parallel build count. On WSL, a build directory in the Linux filesystem is
recommended, for example:

```bash
export QEMU_BUILD_DIR="$HOME/qemu-tc397-mainline-build"
bash tc397/scripts/build-qemu.sh
```

Build the five test ELF files with a TriCore GCC supporting `-mcpu=tc39xx
-mtc162`:

```bash
TRICORE_CC=/path/to/tricore-elf-gcc bash tc397/scripts/build-firmware.sh
```

Alternatively, on Windows:

```powershell
.\tc397\scripts\build-firmware.ps1 -Compiler 'C:\path\to\tricore-elf-gcc.exe'
```

## Run

The board is explicitly selected. Existing upstream machines and the upstream
default-machine behavior are preserved.

```bash
build/qemu-system-tricore -M KIT_A2G_TC397_5V_TFT \
  -kernel tc397/build/smoke.elf -display none -monitor none -serial stdio
```

For the TFT demo with a localhost VNC display:

```bash
build/qemu-system-tricore -M KIT_A2G_TC397_5V_TFT \
  -kernel tc397/build/tft-demo.elf -display none -vnc 127.0.0.1:0 \
  -monitor none -serial stdio
```

Use the selected build directory in place of `build/` when building out of tree.
The demo draws a static 320x240 color-bar image through the emulated QSPI/CPLD/TFT
path and prints `TFT DEMO READY`; it then waits for interrupts.

## Regression tests

After building the firmware:

```bash
bash tc397/scripts/test-all.sh
```

The same `QEMU_BUILD_DIR` must be used for building and testing. Set `SKIP_BUILD=1`
to test an existing build, or `QEMU_TEST_BINARY` to select a different executable.
Tests use real QEMU processes, QMP/qtest and real TriCore ELF execution.

The build script enables HMP because the tests inspect registers and network
state through QMP's `human-monitor-command`.

| Script | Coverage |
|---|---|
| `test-soc.py` | Standalone reusable SoC, object ownership, priority/acknowledge interface |
| `test-board.py` | RAM aliases, GPIO, STM, IRQ routing, reset, ELF entry |
| `test-firmware.py` | CPU0 RAM/GPIO/STM/UART, QSPI loopback, invalid ELF |
| `test-qspi-tft.py` | QSPI FIFO/CS/timing, TFT pixels, touch input |
| `test-tft-demo.py` | Actual CPU drawing, pixel comparison, VNC framebuffer |
| `test-multicore.py` | Six CPUs, local memories, IRQ/RFE, shared LMU, reset |
| `test-ethernet.py` | GETH registers/DMA, MDIO, socket peer, user networking |
| `test-sd.py` | SPI SD initialization, block I/O, persistence, card removal |
| `test-i2c-rtc.py` | I2C transactions, RTC/date/alarm/SRAM/EEPROM |
| `test-power.py` | PMIC SPI, watchdog, reset/wake and power interactions |
| `test-peripherals-firmware.py` | Actual CPU execution over PMIC/I2C/RTC/SD |

Generated ELF files, SD images, logs and screenshots remain under ignored
`tc397/build/`; test sources and scripts are versioned.

To additionally run all 21 existing upstream TriCore instruction/CSA tests,
build their ELF files on Windows with
`tc397/scripts/build-upstream-tests.ps1 -Compiler <compiler-path>`, then run:

```bash
QEMU_TEST_BINARY="$QEMU_BUILD_DIR/qemu-system-tricore" \
  python3 tc397/scripts/test-upstream-tcg.py
```

These use the unchanged upstream `tricore_testboard` and test sources.
See [the validation report](docs/validation-2026-10-28.md) for the tested scope
and [porting notes](docs/porting-notes.md) for implementation decisions.

## Boundaries

This is functional simulation, not cycle-accurate or electrical simulation.
Flash is represented by writable memory; BootROM/BMHD boot, flash commands/ECC,
complete pin multiplexing, CAN/LIN, general DMA, GTM, ADC and full safety/security
modules are not implemented. ELF loading starts at the ELF entry.
CPU interrupt coverage currently checks normal per-core entry/return; nested
interrupts, context depletion and NMI behavior are not comprehensively tested.
Several devices implement subsets of their hardware protocols; passing these
tests does not imply complete peripheral, ISA or RTOS compatibility.

`0xBF000028` is an emulator-only firmware test exit register, not a TC397 register.
The QSPI input clock is currently fixed at 100 MHz. Some serial devices block
migration until their complete protocol state can be saved safely.
All implemented on-chip devices and the six CPU/memory/interrupt connections
belong to the reusable `tc397b-soc`. The TFT board connects external devices,
while `tc397-testboard` exercises the same chip without those devices.
See [CPU/SoC/board ownership](docs/soc-architecture.md) for the interfaces,
QOM path changes and instructions for adding another board.
The [ownership-refactor validation](docs/soc-refactor-validation-2026-10-28.md)
records the board and upstream CPU regressions.

## Source history

Selected TC39x/ASCLIN/STM/SCU/IR support originates from the GPL/LGPL-licensed
`linumiz/qemu-tricore` baseline `9e888198363d89048baf3776b7784f2680703609`.
Board/device models, fixes and test sources were ported from the previous
TC397 project at `eb8bd2d`. Existing file copyright/license notices are preserved.
This is source reuse, not a dependency on building or fetching that fork.
The migration deliberately does not replace the official `target/tricore/`
directory with the third-party implementation.

Hardware reference: [Infineon Application Kit TC3X7 manual](https://www.infineon.com/assets/row/public/documents/10/44/infineon-applicationkitmanual-tc3x7-usermanual-en.pdf).
