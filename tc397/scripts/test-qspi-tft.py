#!/usr/bin/env python3
"""QSPI register/protocol tests and TFT pixel checks through the real QEMU."""
import argparse
import pathlib
import runpy

Board = runpy.run_path(str(pathlib.Path(__file__).with_name("test-board.py")))["Board"]
parser = argparse.ArgumentParser()
parser.add_argument("--qemu", default="../build/qemu-system-tricore")
parser.add_argument("--output", default="build/tft-test.ppm")
args = parser.parse_args()
b = Board(str(pathlib.Path(args.qemu).resolve()))


def setup(index, loopback=False):
    base = 0xf0001c00 + index * 0x100
    b.write(base, 0)
    # Fast test clock: TQ=0, Q=0, A=0/B=0/C=0; no parity.
    for channel in range(8):
        b.write(base + 0x20 + channel * 4, 0)
    b.write(base + 0x10, (1 << 29) | (1 << 24) | ((1 << 14) if loopback else 0))
    return base


def transfer(base, value, bits=16, cs=0, last=True, msb=True):
    bacon = (cs << 28) | ((bits - 1) << 23) | (int(msb) << 21) | int(last)
    b.write(base + 0x60, bacon)
    b.write(base + 0x64, value)
    b.query("clock_step 1000000")
    assert b.read(base + 0x40) & (7 << 19), "No received QSPI frame"
    return b.read(base + 0x90)


def single(command, value=0):
    transfer(q0, (command << 22) | (value << 6), 32, cs=8)


def burst(command, data, flush=True):
    transfer(q0, 0x100 | command, 10, cs=8, last=False)
    for value in data:
        transfer(q0, value, 16, cs=8, last=False)
    if flush:
        transfer(q0, 0, 16, cs=8)
    else:
        # A transfer on a different selected pin must not flush pending TFT data.
        b.write(q0 + 0x48, 0)
        b.write(q0 + 0x10, (1 << 29) | (1 << 30))
        b.write(q0 + 0x10, (1 << 29) | (1 << 24))
        b.write(q0 + 0x48, 1 << 24)


def read_register(command):
    transfer(q0, 0x8000 | (command << 6), 16, cs=8, last=False)
    return transfer(q0, 0, 26, cs=8) & 0xffff


def screenshot():
    output = pathlib.Path(args.output).resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    b.command("screendump", {"filename": str(output)})
    with output.open("rb") as stream:
        assert stream.readline().strip() == b"P6"
        dimensions = stream.readline()
        while dimensions.startswith(b"#"):
            dimensions = stream.readline()
        width, height = map(int, dimensions.split())
        assert stream.readline().strip() == b"255"
        data = stream.read()
    assert len(data) == width * height * 3
    return width, height, data


try:
    for index in range(6):
        base = 0xf0001c00 + index * 0x100
        assert b.read(base) == 3
        assert b.read(base + 0x10) == 0x000f30ff
        assert b.read(base + 0x14) == 0x00050000
        assert b.read(base + 0x20) == 0x1450
        base = setup(index, loopback=True)
        for width in (2, 8, 16, 26, 32):
            for msb in (False, True):
                pattern = 0x96a5f0c3 & ((1 << width) - 1)
                assert transfer(base, pattern, width, msb=msb) == pattern
    # Queue an 8-bit frame while gated, then run it at PERPLL2 / 2.
    base = setup(1, loopback=True)
    b.write(0xf0036018, 0x40013a00)
    b.write(0xf003601c, 1)
    b.write(0xf0036028, 0x13e00)
    b.write(0xf003602c, 0x101)
    b.write(0xf0036034, 0)
    b.write(0xf0036030, 0x57230113)
    b.write(base + 0x60, (7 << 23) | (1 << 21) | 1)
    b.write(base + 0x64, 0xab)
    b.query("clock_step 10000")
    assert not b.read(base + 0x40) & (7 << 19)
    b.write(0xf0036034, 0x22000000)
    b.write(0xf0036030, 0x57230113)
    b.query("clock_step 109")
    assert not b.read(base + 0x40) & (7 << 19)
    b.query("clock_step 1")
    assert b.read(base + 0x90) == 0xab
    b.command("system_reset")
    b.wait_event("RESET")
    # Disabled FIFO capacity includes both BACON and DATA entries.
    base = 0xf0001d00
    b.write(base + 0x10, 0)
    for value in range(4):
        b.write(base + 0x64, value)
    assert (b.read(base + 0x40) >> 16) & 7 == 4
    b.write(base + 0x64, 999)
    assert b.read(base + 0x40) & 8
    b.write(base + 0x54, 8)
    assert b.read(base + 0x40) & 8 == 0
    b.command("system_reset")
    b.wait_event("RESET")
    base = setup(1, loopback=True)
    src = 0xf0038104
    b.write(src, 0x400 | 10)
    b.write(src + 4, 0x400 | 11)
    b.write(src + 8, 0x400 | 12)
    b.write(base + 0x14, 0x50000 | (1 << 9) | (1 << 10) | 0x1ff)
    for value in range(5):
        b.write(base + 0x60, (15 << 23) | (1 << 21) | 1)
        b.write(base + 0x64, value)
        b.query("clock_step 1000000")
    assert (b.read(base + 0x40) >> 19) & 7 == 4
    assert b.read(base + 0x40) & 32
    for offset in (0, 4, 8):
        assert b.read(src + offset) & (1 << 24)
    assert b.read(base + 0x94) == 0
    assert (b.read(base + 0x40) >> 19) & 7 == 4  # Debug peek preserves FIFO.
    assert [b.read(base + 0x90) for _ in range(4)] == [0, 1, 2, 3]
    assert b.read(base + 0x90) == 0xffffffff
    assert b.read(base + 0x40) & 64
    b.write(base + 0xf0, 1)
    b.write(base + 0xf4, 1)
    assert b.read(base + 0xf4) & 2
    assert b.read(base + 0x40) & 0x1fff == 0
    b.write(base + 0xec, 1)
    assert b.read(base + 0xf4) & 2 == 0
    base = setup(1, loopback=True)
    b.write(base + 0x10, 0x21204000)  # Stop on RX full.
    for value in range(4):
        b.write(base + 0x60, (15 << 23) | (1 << 21) | 1)
        b.write(base + 0x64, value)
        b.query("clock_step 1000000")
    b.write(base + 0x60, (15 << 23) | (1 << 21) | 1)
    b.write(base + 0x64, 4)
    b.query("clock_step 1000000")
    status = b.read(base + 0x40)
    assert (status >> 16) & 7 == 1
    assert status & 32 == 0
    assert b.read(base + 0x90) == 0
    b.query("clock_step 1000000")
    assert [b.read(base + 0x90) for _ in range(4)] == [1, 2, 3, 4]
    # Reset must cancel an in-flight timer instead of delivering stale data later.
    b.write(base + 0x60, (31 << 23) | (1 << 21) | 1)
    b.write(base + 0x64, 0x12345678)
    assert b.read(base + 0x40) >> 28 == 4
    b.write(base + 0xf0, 1)
    b.write(base + 0xf4, 1)
    b.query("clock_step 1000000")
    assert (b.read(base + 0x40) >> 19) & 7 == 0
    print("PASS: all six QSPI banks, ordering/widths, FIFO bounds, sticky flags and IRQ")

    q0 = setup(0)
    b.write(q0 + 0x48, 1 << 24)  # SLSO8 active low, enabled.
    b.write(0xf003af00, 1)
    b.write(0xf003af10, 0x80)  # P15.0 backlight output.
    single(0x11)
    single(0x29)
    single(0x3a, 0x55)
    single(0x36, 0x20)
    assert read_register(0x0b) == 0x20
    assert read_register(0x0c) == 5
    burst(0x2a, [0, 0, 0, 2])
    burst(0x2b, [0, 0, 0, 0])
    burst(0x2c, [0xf800, 0x07e0, 0x001f])
    width, height, pixels = screenshot()
    assert (width, height) == (320, 240)
    assert pixels[:9] == bytes([255, 0, 0, 0, 255, 0, 0, 0, 255])
    single(0x28)
    assert not any(screenshot()[2])
    single(0x29)
    assert screenshot()[2][:9] == pixels[:9]
    b.write(0xf003af00, 0)
    assert not any(screenshot()[2])
    b.write(0xf003af00, 1)
    # One unflushed word must not overwrite the first GRAM pixel.
    burst(0x2c, [0xffff], flush=False)
    assert screenshot()[2][:3] == bytes([255, 0, 0])
    single(0x01)  # SW reset retains GRAM and MADCTL; sleep/display become off.
    assert read_register(0x0b) == 0x20
    assert not any(screenshot()[2])
    single(0x11)
    single(0x29)
    assert screenshot()[2][:9] == pixels[:9]
    print("PASS: TFT CPLD single/burst/read protocol, RGB pixels, backlight and SW reset")

    b.write(q0 + 0x48, (1 << 24) | (1 << 25))  # TFT CS8 and touch CS9.
    b.query("set_irq_in /machine/touch x 0 1234")
    b.query("set_irq_in /machine/touch y 0 2345")
    b.query("set_irq_in /machine/touch pen 0 1")
    assert b.read(0xf003b424) & (1 << 9) == 0
    transfer(q0, 0xd0, 8, cs=9, last=False)
    assert b.read(0xf003b424) & (1 << 9)  # PENIRQ disabled during conversion.
    assert transfer(q0, 0, 16, cs=9) == 1234 << 3
    assert b.read(0xf003b424) & (1 << 9) == 0
    transfer(q0, 0x90, 8, cs=9, last=False)
    assert transfer(q0, 0, 16, cs=9) == 2345 << 3
    transfer(q0, 0xd8, 8, cs=9, last=False)  # 8-bit result, 12 result clocks.
    assert transfer(q0, 0, 12, cs=9) == (1234 >> 4) << 3
    transfer(q0, 0xd3, 8, cs=9, last=False)  # Full power, PENIRQ disabled.
    transfer(q0, 0, 16, cs=9)
    assert b.read(0xf003b424) & (1 << 9)
    transfer(q0, 0xd0, 8, cs=9, last=False)
    transfer(q0, 0, 16, cs=9)
    b.query("set_irq_in /machine/touch pen 0 0")
    assert b.read(0xf003b424) & (1 << 9)
    assert read_register(0x0b) == 0x20  # Touch clocks cannot corrupt TFT parser.
    b.command("cont")
    b.command("input-send-event", {"events": [
        {"type": "abs", "data": {"axis": "x", "value": 16384}},
        {"type": "abs", "data": {"axis": "y", "value": 8192}},
        {"type": "btn", "data": {"button": "left", "down": True}},
    ]})
    # Keep virtual timers enabled after delivering live pointer events.
    transfer(q0, 0xd0, 8, cs=9, last=False)
    assert transfer(q0, 0, 16, cs=9) == (16384 * 4095 // 32767) << 3
    transfer(q0, 0x90, 8, cs=9, last=False)
    assert transfer(q0, 0, 16, cs=9) == (8192 * 4095 // 32767) << 3
    print("PASS: ADS7843 X/Y, 8/12-bit conversion, P20.9 PENIRQ and CS isolation")
finally:
    b.close()
