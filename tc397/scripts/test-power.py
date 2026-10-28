#!/usr/bin/env python3
"""Actual SPI parity, protected PMIC configuration, watchdog and board wake."""
import argparse
import pathlib
import runpy

Board = runpy.run_path(str(pathlib.Path(__file__).with_name('test-board.py')))['Board']
parser = argparse.ArgumentParser()
parser.add_argument('--qemu', default='../build/qemu-system-tricore')
args = parser.parse_args()
binary = str(pathlib.Path(args.qemu).resolve())
Q = 0xf0001e00


def setup(b):
    b.write(Q, 0)
    b.write(Q+0x24, (1 << 14) | 9)
    b.write(Q+0x48, 1 << 17)
    b.write(Q+0x10, (1 << 29) | (1 << 24))


def frame(b, word, odd=False, bits=15, parity=True):
    b.write(Q+0x24, (int(parity) << 14) | 9)
    b.write(Q+0x60, (1 << 28) | ((bits-1) << 23) |
            (1 << 21) | (int(odd) << 19) | 1)
    b.write(Q+0x64, word)
    b.query('clock_step 10000')
    assert b.read(Q+0x40) & (7 << 19), 'SPI receive FIFO'
    return b.read(Q+0x90)


def read(b, reg):
    return frame(b, reg << 8) & 255


def write(b, reg, data):
    word = 0x4000 | (reg << 8) | data
    assert frame(b, word) == word, 'write echo'


def unlock(b):
    for key in (0xab, 0xef, 0x56, 0x12):
        write(b, 3, key)


def lock(b):
    for key in (0xdf, 0x34, 0xbe, 0xca):
        write(b, 3, key)


def state(b, value):
    write(b, 0x15, value)
    write(b, 0x16, value ^ 0xef)
    b.query('clock_step 2000000')


b = Board(binary)
try:
    setup(b)
    assert read(b, 0x27) == 0x39
    assert read(b, 0x28) & 1
    original = read(b, 0xd)
    write(b, 6, 0xff)
    assert read(b, 0xd) == original and read(b, 0x1f) & 16
    write(b, 0x1f, 31); write(b, 0x1c, 127)
    unlock(b)
    assert not read(b, 0x28) & 1
    write(b, 6, 0x03)
    assert read(b, 6) == 0xfc and read(b, 0xd) == original
    lock(b)
    assert read(b, 0xd) == 3
    # Odd parity is rejected by the real even-parity slave.
    frame(b, 0x4000 | (1 << 8) | 2, odd=True)
    assert read(b, 0x1f) & 1 and read(b, 1) == 6
    write(b, 0x1f, 31)
    frame(b, 1 << 8, bits=15, parity=False)
    assert read(b, 0x1f) & 2
    # The controller also detects parity mismatch on read responses.
    b.write(Q+0x54, 0xffff)
    frame(b, 0x27 << 8, odd=True)
    assert b.read(Q+0x40) & 1
    b.write(Q+0x54, 0xffff)
    write(b, 0x1f, 31); write(b, 0x1c, 127)
    assert b.read(0xf003b424) & 1, 'INT_N deasserted'
    state(b, 0x3a)
    assert read(b, 0x27) & 7 == 2
    assert b.read(0xf003c124) & (1 << 9), 'SS1 released in NORMAL'
    # Wake timer remains supplied in standby, while the MCU loses power.
    write(b, 0, 0x80); write(b, 0x12, 100)
    state(b, 0x3c)
    b.query('clock_step 2000000')
    setup(b)
    assert read(b, 0x27) & 7 == 5
    assert read(b, 0x1e) & 4
    state(b, 0x3a)
    write(b, 0, 0)
    state(b, 0x3c)
    b.command('qom-set', {'path':'/machine','property':'wake-pressed','value':True})
    b.query('clock_step 10000'); setup(b)
    assert read(b, 0x27) & 7 == 5
    b.command('qom-set', {'path':'/machine','property':'wake-pressed','value':False})
    b.command('query-status'); b.events=[]
    b.command('qom-set', {'path':'/machine','property':'reset-pressed','value':True})
    b.wait_event('RESET')
    b.query('clock_step 10000')
    assert b.read(0xf881fe14) & (1 << 24), 'reset button holds CPU0'
    b.command('query-status'); b.events=[]
    b.command('qom-set', {'path':'/machine','property':'reset-pressed','value':False})
    b.wait_event('RESET')
    b.query('clock_step 10000')
    assert not b.read(0xf881fe14) & (1 << 24)
    print('PASS: TLF SPI parity/echo/protection/staged config/W1C; NORMAL/standby/timer/button wake; reset hold')
finally:
    b.close()

b = Board(binary, power_watchdog=True)
try:
    setup(b)
    assert read(b, 0xd) & 8, 'WWD remains enabled in R127/MPS mode'
    b.command('query-status'); b.events=[]
    b.query('clock_step 1900000000')
    b.command('query-status')
    assert not any(event['event']=='RESET' for event in b.events), 'MPS must mask watchdog ROT'
    setup(b)
    assert read(b, 0x1d) & 2, 'MPS must retain watchdog fault reporting'
    assert not b.read(0xf881fe14) & (1 << 24), 'MPS must leave MCU running'
    print('PASS: R127/MPS masks watchdog reset while retaining supervision and fault flags')
finally:
    b.close()

b = Board(binary, power_watchdog=True)
try:
    setup(b)
    assert read(b, 0xd) & 8
    write(b, 0x17, 1)
    write(b, 0x17, 0)
    assert read(b, 0x29) == 2, 'closed-window trigger penalty'
    b.query('clock_step 350000000')
    write(b, 0x17, 1)
    assert read(b, 0x29) == 1, 'valid open-window service'
    b.query('clock_step 950000000')
    setup(b)
    assert read(b, 0x1d) & 2, 'missed-window event'
    assert read(b, 0x29) >= 2
    print('PASS: real virtual-time external watchdog closed/open windows and error counter')
finally:
    b.close()


b = Board(binary)
try:
    setup(b); unlock(b); write(b, 6, 7); lock(b)
    assert read(b, 0x2a)==0x30
    for response in (0xff,0x0f,0xf0): write(b,0x18,response)
    write(b,0x19,0)
    assert read(b,0x2a)&64 and read(b,0x2b)==0
    assert read(b,0x2a)&15==1
    for _ in range(3): write(b,0x18,0)
    write(b,0x19,0)
    assert read(b,0x2b)==2
    b.query('clock_step 600000000')
    setup(b)
    assert read(b,0x2b)>=4
    print('PASS: functional watchdog four-byte challenge/response, invalid response and heartbeat expiry')
finally: b.close()

b = Board(binary,power_watchdog=True,
          extra_args=['-global','tlf35584.failsafe-disabled=false'])
try:
    b.query('clock_step 1900000000')
    setup(b)
    assert frame(b,0x27<<8)==0x7fff,'FAILSAFE SPI inactive'
    assert b.read(0xf881fe14)&(1<<24),'FAILSAFE removes MCU power'
    print('PASS: third long-window failure enters FAILSAFE when R127 is absent')
finally: b.close()
