#!/usr/bin/env python3
"""Execute an ISA fixture: core identity, CPU3 IRQ 772, context save and RFE.

Instruction encodings are kept here so no RTOS build or TriCore toolchain is
needed. The checked result comes from guest execution, not an MMIO echo test.
"""
import argparse
import json
import re
from pathlib import Path
import struct
import subprocess
import sys


class Code:
    def __init__(self):
        self.data = bytearray()

    def insn(self, value, size=4):
        self.data += value.to_bytes(size, 'little')

    def rlc(self, opcode, immediate, dest=0, source=0):
        self.insn(opcode | (source << 8) | ((immediate & 0xffff) << 12) |
                  (dest << 28))

    def constant(self, reg, value):
        self.rlc(0xbb, value, reg)                 # mov.u dN, low16
        self.rlc(0x9b, value >> 16, reg, reg)      # addih dN, dN, high16

    def csfr(self, address, value):
        self.constant(0, value)
        self.rlc(0xcd, address)                   # mtcr CSFR, d0
        self.insn(0x0d | (0x13 << 22))            # isync

    def address(self, value):
        self.constant(0, value)
        self.insn(0x60 | (2 << 8), 2)             # mov.a a2, d0

    def store(self, address, value):
        self.address(address)
        self.constant(1, value)
        self.insn(0x74 | (2 << 12) | (1 << 8), 2)  # st.w [a2], d1

    def spin(self):
        self.insn(0x003c, 2)                      # j .

    def disable_boot_watchdogs(self):
        # Independent fixtures must take over the boot-enabled CPU0/SYS WDTs.
        for address in (0xf000003c, 0xf00001a8):
            self.store(address, 0xf8)             # Reset password, unlock
            self.store(address + 4, 0xfffc0001)    # Disabled, reset reload
            self.store(address, 1)                # Commit and lock

    def check_cusid(self, destination):
        self.csfr(0xfe50, 7)                     # CUS_ID must be read-only
        self.address(destination)
        self.constant(1, 0xdeadbeef)             # MFCR must overwrite its dest
        self.rlc(0x4d, 0xfe50, 1)
        self.insn(0x74 | (2 << 12) | (1 << 8), 2)

    def check_coreid(self, destination):
        self.csfr(0xfe1c, 0xffffffff)
        self.address(destination)
        self.constant(1, 0xdeadbeef)
        self.rlc(0x4d, 0xfe1c, 1)
        self.insn(0x74 | (2 << 12) | (1 << 8), 2)


def hex_record(kind, address, data):
    record = bytes([len(data), address >> 8, address & 0xff, kind]) + data
    return ':' + (record + bytes([-sum(record) & 0xff])).hex().upper()


def make_fixture(path):
    cpu0, cpu3, cpu4, handler, trap = [Code() for _ in range(5)]
    cpu0.disable_boot_watchdogs()
    # Initialize shared LMU writes for the three participating cores,
    # including the safety TAGs used by their IRQ/trap handlers.
    cpu0.store(0xfb000070, 0)
    cpu0.store(0xfb000300, 0x100003c3)
    cpu0.check_cusid(0xb0400140)
    cpu0.check_coreid(0xb0400150)
    cpu0.store(0xf891fe08, 0x80003000)
    cpu0.store(0xf891fe60, 0)
    cpu0.store(0xf88dfe08, 0x80001000)
    cpu0.store(0xf88dfe60, 0)
    cpu0.spin()
    cpu3.check_cusid(0xb0400144)
    cpu3.check_coreid(0xb0400154)
    cpu3.csfr(0xfe38, 0xd0040)                    # FCX -> local D0001000
    cpu3.csfr(0xfe28, 0xd0008000)                 # ISP
    cpu3.csfr(0xfe20, 0x80002000)                 # BIV (32-byte spacing)
    cpu3.csfr(0xfe14, 8)                          # CORECON.IS=1, TS=0
    cpu3.csfr(0xfe2c, 0xff)                      # Mask IRQs before requesting
    src = 0xf4432000 + 772 * 4
    # Latch a request while disabled and routed to TOS0, then retarget the
    # same pending source to CPU3/TOS3 without writing SETR again.
    cpu3.store(src, (1 << 26) | (1 << 8) | 73)
    cpu3.store(src, (1 << 23) | (3 << 12) | (1 << 8) | 73)
    cpu3.address(0xb04001a0)
    cpu3.rlc(0x4d, 0xfe2c, 1)
    cpu3.insn(0x74 | (2 << 12) | (1 << 8), 2)
    # Software cannot change PIPN or reserved bits. Keep CCPN above the
    # pending priority, then restore IE/CCPN without a new peripheral event.
    cpu3.csfr(0xfe2c, 0xfffeffff)
    cpu3.address(0xb04001a4)
    cpu3.rlc(0x4d, 0xfe2c, 1)
    cpu3.insn(0x74 | (2 << 12) | (1 << 8), 2)
    cpu3.csfr(0xfe2c, 0x8000)
    cpu3.store(0xb0400108, 0xccddccdd)            # Must execute after RFE
    cpu3.spin()
    cpu4.check_cusid(0xb0400148)
    cpu4.check_coreid(0xb0400158)
    cpu4.csfr(0xfe38, 0xd0040)
    cpu4.csfr(0xfe28, 0xd0008000)
    cpu4.csfr(0xfe24, 0x80004000)                 # BTV
    cpu4.csfr(0xfe14, 16)                        # CORECON.TS=1, IS=0
    cpu4.insn(0xad | (0x42 << 12) | (4 << 21))    # syscall 0x42
    cpu4.store(0xb0400188, 0x76543210)            # Return PC must skip syscall
    cpu4.spin()
    handler.store(0xb0400100, 0x11223344)
    handler.address(0xb0400104)
    handler.rlc(0x4d, 0xfe04, 1)                 # mfcr d1, PSW
    handler.insn(0x74 | (2 << 12) | (1 << 8), 2)
    handler.insn(0x0d | (0x07 << 22))            # rfe
    trap.address(0xb0400180)
    trap.rlc(0x4d, 0xfe04, 1)
    trap.insn(0x74 | (2 << 12) | (1 << 8), 2)
    trap.address(0xb0400184)
    trap.insn(0x74 | (2 << 12) | (15 << 8), 2)    # D15 contains TIN
    trap.insn(0x0d | (0x07 << 22))
    regions = [(0xa0010000, cpu0.data), (0x80001000, cpu3.data),
               (0x80002000 + 73 * 32, handler.data),
               (0x40001000, struct.pack('<I', 0xd0041)),
               (0x80003000, cpu4.data),
               (0x30001000, struct.pack('<I', 0xd0041)),
               (0x80004000 + 6 * 32, trap.data)]
    lines = []
    for base, data in regions:
        lines.append(hex_record(4, 0, struct.pack('>H', base >> 16)))
        for offset in range(0, len(data), 16):
            lines.append(hex_record(0, (base + offset) & 0xffff,
                                    data[offset:offset + 16]))
    lines.append(hex_record(1, 0, b''))
    path.write_text('\n'.join(lines) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', required=True)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    fixture = args.output / 'cpu-smoke.hex'
    make_fixture(fixture)
    subprocess.run([sys.executable,
                    str(Path(__file__).with_name('tc4z-boot-probe.py')),
                    '--qemu', args.qemu, '--image', str(fixture),
                    '--output', str(args.output), '--seconds', '0.1',
                    '--inspect', '0xb0400100', '--inspect', '0xf4432c10',
                    '--inspect', '0xf4430cbc', '--inspect', '0xb0400140',
                    '--inspect', '0xb0400150', '--inspect', '0xb0400180',
                    '--inspect', '0xb04001a0',
                    '--icount-shift', '3', '--accel', 'single'],
                   check=True)
    report = json.loads((args.output / 'probe.json').read_text())
    assert not report.get('error'), report
    last = report['samples'][-1]
    memory = last['memory']['0xb0400100'].lower()
    words = lambda text: [int(word, 16) for word in
                           re.findall(r'\b0x([0-9a-f]{8})\b', text.lower())]
    markers = words(memory)
    assert words(last['memory']['0xb04001a0'])[:2] == [0x4900ff, 0x4980ff], \
        'MTCR must preserve the router-owned PIPN and ignore reserved bits'
    assert markers[0] == 0x11223344 and markers[2] == 0xccddccdd, memory
    assert markers[1] & 0x200, 'ISR must execute on the interrupt stack'
    assert markers[1] & 0x4000, 'IRQ PSW.S must come from CORECON.IS bit 3'
    trap_words = words(last['memory']['0xb0400180'])
    assert trap_words[0] & 0x4000, 'Trap PSW.S must come from CORECON.TS bit 4'
    assert trap_words[1:3] == [0x42, 0x76543210], trap_words
    assert 'PCXI: 00000000 FCX: 000d0040' in last['registers'][3]
    assert 'ICR: 00008000' in last['registers'][3]
    assert not words(last['memory']['0xf4432c10'])[0] & (1 << 24)
    assert words(last['memory']['0xf4430cbc'])[0] == 0x93040049
    assert words(last['memory']['0xb0400140'])[:3] == [0, 3, 4]
    assert words(last['memory']['0xb0400150'])[:3] == [0x100, 0x103, 0x104]
    print('PASS: CPU0/3/4 MFCR CUS_ID returns distinct, read-only core IDs')
    print('PASS: CPU0/3/4 CORE_ID has VMN=1 with virtualization disabled')
    print('PASS: CPU3 entered IRQ 772, acknowledged it and returned via RFE')
    print('PASS: ICR restore preserves pending IRQ and delivers it when unmasked')
    print('PASS: TC1.8 IRQ/trap safety bits, syscall TIN and return PC')


if __name__ == '__main__':
    main()
