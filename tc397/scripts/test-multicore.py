#!/usr/bin/env python3
"""Run real six-core firmware, inspect all CPU views and repeat after reset."""
import pathlib, runpy, time
Board = runpy.run_path(str(pathlib.Path(__file__).with_name('test-board.py')))['Board']

def routing():
    b = Board('../build/qemu-system-tricore')
    try:
        assert b.command('qom-get', {'path':'/machine/soc/cpu1','property':'core-id'}) == 1
        for i in range(6):
            cid = i if i < 5 else 6
            tos = 0 if i == 0 else i + 1
            bank = 0xf8810000 + cid * 0x20000
            assert b.read(bank + 0xfe1c) == cid
            b.write(bank + 0xfe1c, 7)
            assert b.read(bank + 0xfe1c) == cid
            source = 0xf0038990 + i * 4
            lower = 0xf00389b0 + i * 4
            config = 0x400 | tos << 11
            b.write(source, config | 20 | 1 << 26)
            b.write(lower, config | 10 | 1 << 26)
            winner = b.read(0xf0037200 + tos * 16)
            assert winner & 255 == 20
            assert (winner >> 16) & 0x7ff == (source - 0xf0038000) // 4
            # PIPN is a live router input even when software restores ICR.
            icr = bank + 0xfe2c
            saved = b.read(icr) & 0x80ff
            b.write(icr, 0x8005)
            assert b.read(icr) == (20 << 16) | 0x8005
            b.write(icr, saved | (42 << 16))
            assert b.read(icr) == (20 << 16) | saved
            # Byte configuration update must retain the hardware SRR bit.
            b.write(source, 30, 'b')
            assert b.read(source) & 1 << 24
            assert b.read(0xf0037200 + tos * 16) & 255 == 30
            b.write(source, config | 30 | 1 << 25)
            assert b.read(0xf0037200 + tos * 16) & 255 == 10
            b.write(lower, config | 10 | 1 << 25)
            assert b.read(0xf0037200 + tos * 16) == 0
            assert b.read(icr) == saved
        print('PASS: six interrupt providers, priority arbitration, SRC subword/status semantics, read-only CORE_ID')
    finally:
        b.close()


def test():
    with __import__('tempfile').TemporaryDirectory(prefix='tc397-six-') as temp:
        serial = pathlib.Path(temp) / 'serial.log'
        b = Board('../build/qemu-system-tricore', 'build/multicore.elf',
                  qtest=False, serial_file=serial)
        try:
            cpus = b.command('query-cpus-fast')
            assert len(cpus) == 6, cpus
            for iteration in range(2):
                deadline = time.monotonic() + 25
                while time.monotonic() < deadline:
                    if serial.exists() and serial.read_text().count('SIX CORE RAM STM IRQ RFE PASS') > iteration:
                        break
                    if b.proc.poll() is not None:
                        b.stderr.seek(0)
                        raise AssertionError((b.proc.returncode, serial.read_text(), b.stderr.read()))
                    time.sleep(.05)
                else:
                    dump = b.command('human-monitor-command', {'command-line': 'info registers -a'})
                    raise AssertionError(('six core timeout', dump))
                b.command('stop')
                for i in range(6):
                    cid = i if i < 5 else 6
                    bank = 0xf8810000 + cid * 0x20000
                    assert b.read(bank + 0xfe1c) == cid
                    assert not b.read(bank + 0xfe14) & (1 << 24)
                    assert b.read(0x90001000 + cid * 32 + 8) == 1
                    assert not b.read(0xf0038990 + i * 4) & (1 << 24), 'IRQ was not acknowledged'
                    tos = 0 if i == 0 else i + 1
                    assert (b.read(0xf0037204 + tos * 16) >> 16) & 0x7ff == 0x990 // 4 + i
                assert b.read(0x90002000) == 0x5f, 'atomic LDMST rendezvous'
                if iteration == 0:
                    b.command('system_reset')
                    for i in range(1, 6):
                        bank = 0xf8810000 + (i if i < 5 else 6) * 0x20000
                        assert b.read(bank + 0xfe14) & (1 << 24), 'secondary reset must boot halt'
                    b.command('cont')
            print('PASS: six TCG cores, local DSPR/PSPR isolation, STM0..5, shared LMU, per-core IRQ/RFE, reset')
        finally:
            b.close()
if __name__ == '__main__':
    routing()
    test()
