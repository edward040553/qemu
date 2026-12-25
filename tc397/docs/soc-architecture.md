# TC397 CPU / SoC / board ownership

The reusable `tc397b-soc` now owns all implemented TC397 on-chip devices and
their internal memory/interrupt wiring. Both the TFT board and the minimal
`tc397-testboard` instantiate that same device.

```mermaid
flowchart TD
    KIT[KIT_A2G_TC397_5V_TFT] --> SOC[tc397b-soc]
    MIN[tc397-testboard] --> SOC
    SOC --> CPU[6 TriCore CPUs and per-core address views]
    SOC --> MEM[DSPR / PSPR / LMU / Flash mappings]
    SOC --> IR[Interrupt router and CPU module registers]
    SOC --> PER[STM / ASCLIN / QSPI / I2C / PORT / GETH]
    KIT --> EXT[TFT / touch / SD / RTC / PMIC / LEDs]
    EXT -.buses and GPIO endpoints.-> PER
```

## Responsibilities

| Layer | Responsibilities | Main source |
|---|---|---|
| CPU | Instruction/state/exception behavior, interrupt entry, priority input, acknowledge output | `target/tricore/` |
| SoC | Six cores, per-core DSPR/PSPR views, shared memories, CPU module registers, chip devices, IRQ routing, reset/boot/power CPU state | `hw/tricore/tc39xb_soc.c` |
| TFT board | External devices, CS and GPIO wiring, LED pullups, UART/NIC backend selection, PHY board default, buttons and ELF loading | `hw/tricore/kit_tc397_tft.c` |
| Minimal test board | Instantiate the same SoC, attach UART, optionally load an ELF | `hw/tricore/tc397_testboard.c` |

The board obtains DeviceState/bus endpoints through the `tc39xb_soc_get_*()`
accessors. It no longer creates additional CPUs, maps chip registers, changes
CPU `env` fields, or selects interrupt service-provider numbers.

Boot remains an ELF-entry convenience rather than a modeled BootROM/BMHD flow.
The board loads the ELF and sets the entry through
`tc39xb_soc_set_boot_address()`. Its PMIC callbacks use
`tc39xb_soc_set_power()` / `tc39xb_soc_hold_reset()` and request board reset when
appropriate. CPU reset and secondary-core boot-halt handling live in the SoC.

## CPU / interrupt-controller interface

The CPU has no interrupt-router object pointer or `ir-index` property.

```text
Interrupt router isp[TOS] -- priority 0..255 --> CPU tricore.irq[0]
Interrupt router ack[TOS] <-- acknowledge pulse -- CPU irq-ack[0]
```

Zero priority means no request. The CPU applies architectural interrupt enable
and priority rules, saves context and enters the vector. Its acknowledge pulse
lets the router clear the selected source, capture LASR and arbitrate the next
request. Only the SoC knows the CPU-index to service-provider mapping:

| Logical CPU | CORE_ID | Service provider (TOS) |
|---|---:|---:|
| 0 | 0 | 0 |
| 1 | 1 | 2 |
| 2 | 2 | 3 |
| 3 | 3 | 4 |
| 4 | 4 | 5 |
| 5 | 6 | 6 |

TOS=1 is reserved for the DMA provider. The protocol uses normal QEMU named GPIO
connections; it is an internal model interface, not a claim about physical
priority-encoded pins on the chip package.

## QOM paths

On-chip device paths move beneath the SoC:

```text
/machine/soc/cpu0 .. cpu5
/machine/soc/stm0 .. stm5
/machine/soc/qspi0 .. qspi5
/machine/soc/i2c0 .. i2c1
/machine/soc/port13       (and other implemented PORT banks)
/machine/soc/geth
/machine/soc/irbus
```

On the TFT board, external devices retain their board-level paths:

```text
/machine/tft
/machine/touch
/machine/sd-spi
/machine/sd-card
/machine/rtc
/machine/power-supply
/machine/test-helper
```

The `reset-pressed` and `wake-pressed` QOM properties belong to `/machine`, not
`/machine/soc`. The emulator-only test exit helper at `0xBF000028` is also
board-owned; the minimal SoC test machine does not instantiate it.
Guest MMIO addresses, physical CORE_ID values and board names are unchanged.

## Adding another TC397 board

1. Create a `tc397b-soc` child.
2. Before realizing it, configure board-specific UART/NIC backends, external
   pullups and any supported endpoint properties.
3. Realize the SoC; connect external devices through its QSPI/I2C/GPIO endpoints.
4. Select the board's ELF loading/reset policy through the SoC APIs.

No CPU creation, local memory-view setup or chip interrupt mapping needs to be
copied. The currently combined GETH/PHY model remains combined; splitting a
separate PHY device is outside this ownership refactor. The SCU supplies six STMs and six QSPI modules with QEMU clocks.
At reset, the 100 MHz backup source gives STM 50 MHz and QSPI 100 MHz.
CCU updates commit shadow dividers and source selection. SYSPLL and PERPLL
use a 20 MHz crystal or nominal 20 MHz external input, with synchronous lock.
SRI and SPB rates are modeled without throttling vCPU instruction execution.
STM compares are rescheduled on frequency changes. QSPI samples the clock
at frame start. Analog settling and cycle-accurate CPU timing are out of scope.

`test-soc.py` instantiates both machines and checks their object ownership,
standalone memory/timer behavior, and priority/acknowledge arbitration/reset.
The remaining regression scripts exercise the existing firmware behavior.
