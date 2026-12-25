#!/usr/bin/env python3
"""Instantiate TC397 without the TFT board and verify chip-owned topology/IR."""
import os
import pathlib
import runpy

Board = runpy.run_path(str(pathlib.Path(__file__).with_name('test-board.py')))['Board']
binary = os.environ.get('QEMU_TEST_BINARY', '../build/qemu-system-tricore')


def children(board, path):
    return {item['name'] for item in board.command('qom-list', {'path': path})
            if item['type'].startswith('child<')}


def chip_topology(board, path):
    chip = children(board, path)
    assert all('cpu' + str(i) in chip and 'stm' + str(i) in chip for i in range(6))
    assert all('qspi' + str(i) in chip for i in range(6))
    assert {'irbus', 'scu', 'asclin', 'geth', 'i2c0', 'i2c1', 'port13'} <= chip
    assert not {'tft', 'touch', 'rtc', 'power-supply', 'test-helper'} & chip
    cpus = board.command('query-cpus-fast')
    assert len(cpus) == 6
    assert {cpu['qom-path'] for cpu in cpus} == {path + '/cpu' + str(i) for i in range(6)}


def clock_tree(board):
    scu = 0xf0036000
    stm = 0xf0001010

    def step(ns, ticks):
        before = [board.read(stm + i * 0x100) for i in range(6)]
        board.query(f'clock_step {ns}')
        for i, start in enumerate(before):
            assert (board.read(stm + i * 0x100) - start) & 0xffffffff == ticks

    # Power down both PLLs, then select a 20 MHz crystal and 300 MHz SYSPLL.
    for offset in (0x18, 0x28):
        board.write(scu + offset, 0)
        assert board.read(scu + offset - 4) & 6 == 2
    board.write(scu + 0x18, 0x40013a00)
    board.write(scu + 0x1c, 1)
    board.write(scu + 0x28, 0x13e00)
    board.write(scu + 0x2c, 0x101)
    assert board.read(scu + 0x14) & 0x26 == 0x24
    assert board.read(scu + 0x24) & 0x36 == 0x34
    board.write(scu + 0x30, 0x17230113)
    step(100000, 5000)  # No UP yet.
    board.query(f'writeb {scu + 0x33:#x} 0x57')
    assert board.read(scu + 0x30) == 0x17230113
    step(100000, 10000)
    for _ in range(10):
        board.query('clock_step 1')
        board.read(stm)
    assert board.read(stm) == 65001

    # A pending compare must follow K2 changes and survive clock gating.
    board.write(stm + 0x28, 31)
    board.write(stm + 0x20, board.read(stm) + 200)
    board.write(stm + 0x2c, 1)
    step(1000, 100)
    board.write(scu + 0x30, 0x57230110)
    step(100000, 0)
    board.write(scu + 0x1c, 3)
    board.write(scu + 0x30, 0x57230113)
    step(1999, 99)
    assert not board.read(stm + 0x2c) & 2
    step(1, 1)
    assert board.read(stm + 0x2c) & 2
    board.write(stm + 0x2c, 0)
    board.write(scu + 0x30, 0x57230116)
    step(100000, 2500)
    board.write(scu + 0x30, 0x41230114)
    step(100000, 2500)
    print('PASS: TC397 PLL, CCU shadow, six STMs, clock gating and compare')


def standalone():
    board = Board(binary, machine='tc397-testboard', power_watchdog=True,
                  extra_args=['-nic', 'none'])
    path = '/machine/soc'
    try:
        chip_topology(board, path)
        # The board supplies LED pullups; a standalone chip must not supply them.
        assert board.read(0xf003ad24) & 15 == 0
        board.write(0xd0001000, 0x12345678)
        assert board.read(0x70001000) == 0x12345678
        for index, core_id in enumerate((0, 1, 2, 3, 4, 6)):
            bank = 0xf8810000 + core_id * 0x20000
            assert board.read(bank + 0xfe1c) == core_id
            assert bool(board.read(bank + 0xfe14) & (1 << 24)) == (index != 0)
        before = [board.read(0xf0001010 + i * 0x100) for i in range(6)]
        board.query('clock_step 1000000')
        after = [board.read(0xf0001010 + i * 0x100) for i in range(6)]
        assert all((b - a) & 0xffffffff == 50000 for a, b in zip(before, after))

        clock_tree(board)

        # CPU1 is service provider 2, with priority passed as the IRQ level.
        bank = 0xf8830000
        source, lower = 0xf0038994, 0xf00389b4
        config = 0x400 | (2 << 11)
        board.write(source, config | 30 | (1 << 26))
        board.write(lower, config | 10 | (1 << 26))
        assert board.read(bank + 0xfe2c) >> 16 & 255 == 30
        board.query(f'set_irq_in {path}/irbus ack 2 1')
        board.query(f'set_irq_in {path}/irbus ack 2 0')
        assert not board.read(source) & (1 << 24)
        assert board.read(bank + 0xfe2c) >> 16 & 255 == 10
        assert board.read(0xf0037224) >> 16 & 0x7ff == (source - 0xf0038000) // 4
        board.query(f'set_irq_in {path}/irbus ack 2 1')
        board.query(f'set_irq_in {path}/irbus ack 2 0')
        assert board.read(bank + 0xfe2c) >> 16 & 255 == 0
        board.command('system_reset')
        board.wait_event('RESET')
        assert board.read(source) == board.read(lower) == 0
        assert all(board.read(0xf0001010 + i * 0x100) == 0 for i in range(6))
        board.query('clock_step 1000000')
        assert board.read(0xf0001010) == 50000
        print('PASS: standalone TC397 SoC, six CPUs/local memories/timers, priority input and IRQ acknowledgement/reset')
    finally:
        board.close()


def tft_board():
    board = Board(binary)
    try:
        chip_topology(board, '/machine/soc')
        machine = children(board, '/machine')
        assert {'soc', 'tft', 'touch', 'rtc', 'power-supply', 'test-helper'} <= machine
        assert not {'cpu1', 'stm1', 'qspi0', 'geth', 'i2c0', 'port13'} & machine
        assert board.read(0xf003ad24) & 15 == 15
        props = {item['name'] for item in board.command('qom-list', {'path': '/machine/soc/cpu1'})}
        assert 'ir' not in props and 'ir-index' not in props
        print('PASS: TFT board owns external devices/pullups; all chip devices belong to SoC; CPU has no IR object link')
    finally:
        board.close()


if __name__ == '__main__':
    standalone()
    tft_board()
