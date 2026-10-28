# TC397 official-base port: implementation notes

## Baseline and scope

The branch starts at official QEMU commit
`d29412cca54899ba87d5ea5d61e8bad7643b15f0`, as forked by
`edward040553/qemu`. The earlier TC397 implementation was based on
`linumiz/qemu-tricore`. Selected models and test sources are reused with their
existing license notices. The new checkout has no build dependency on either
of the earlier repositories.

This implementation covers the tested TC397 digital subsets. TC499 remains
outside scope. It is an AI-assisted personal experiment, not an upstream
submission.

## CPU changes are kept separate from device reuse

The official TriCore 1.6.2 decoder and floating-point helpers already provide
the instruction basis needed by the test firmware. Replacing `target/tricore/`
with the fork would also import unrelated 1.8 instructions, floating-point
changes and semihosting. Instead, this port retains the official sources and
adds:

- Per-core identity and external interrupt wiring.
- Reset clearing architectural state while retaining ISA features.
- Normal interrupt entry using the upstream upper-context save routine and
  existing PCXI/ICR accessors; existing RFE restores the saved context.
- TC1.6.1+ WAIT decoding, PC advance and CPU halt/resume behavior.

The 21 existing upstream TriCore assembly/C tests pass on the original test
board. The TC397 six-core firmware separately checks IRQ/SVLCX/RSLCX/RFE and
repeats execution after a system reset. This is not exhaustive ISA or exception
validation. A subsequent [ownership refactor](soc-architecture.md) moved the
additional CPUs and implemented on-chip devices into the SoC and replaced the
CPU/IR object coupling with priority and acknowledge GPIO connections.

## Upstream integration differences

1. The fork's SoC code included its TriBoard header for common declarations.
   Upstream's TriBoard header brings in TC27x's `MemmapEntry`, conflicting with
   the imported common definition. Removing the unused TriBoard include keeps
   the existing upstream TC27x code intact.
2. TCG helpers use upstream's `HELPER(...)` prefix machinery. WAIT and exception
   helper calls must follow that convention.
3. The current display API uses `qemu_graphic_console_create()` and
   `qemu_console_update()`. Its synchronous `gfx_update` callback returns a
   boolean. The TFT model was adapted accordingly.
4. The current input callback receives a flat `QemuInputEvent`, rather than a
   QAPI `InputEvent` containing allocated payload pointers. The touch model now
   reads its `abs` and `btn` union members directly. The regression sends actual
   QMP pointer events and checks sampled coordinates.
5. `serial_hd()` is declared by `system/system.h`. The old ASCLIN synthetic
   block-send registers are removed instead of retaining a non-hardware guest
   interface. Ordinary UART register operation remains tested.
6. With default features disabled, HMP must be explicitly enabled for register
   and network inspection in the tests. The build script now handles it.

## Network defaults and the stale PHY assertion

The port does not modify generic `system/vl.c`, `MachineClass`, upstream default
board selection, or the user-network subnet. The TC397 board is explicitly
selected with `-M`. Its PHY address defaults to 1; command-line overrides and
`-nic none` are tested. Socket and NAT tests use explicit network options.

The inherited Ethernet test expected address-zero MDIO reads to fail. A later
fix in the previous project had enabled RTL8211F PHYCR1 address-zero broadcast
behavior, making that assertion stale. The regression now verifies:

- Address 1 returns the expected PHY ID.
- Address 0 responds while PHYCR1.PHYAD_0 is enabled.
- Disabling PHYAD_0 makes address 0 return `0xffff` while address 1 still works.
- An unrelated PHY address returns `0xffff`.

The implementation was not changed to satisfy the obsolete assertion.

## Reproducibility

All five project firmware sources, build scripts and the functional test scripts
are versioned under `tc397/`. Generated binaries/images/logs are ignored.
The test runner fails on a missing firmware or failed script. Upstream CPU tests
are an additional explicit command, with a separate result log.
