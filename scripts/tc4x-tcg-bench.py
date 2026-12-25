#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare indirect branch throughput on TC4Z. Linux/WSL, no guest compiler."""
import argparse
import json
import os
from pathlib import Path
import runpy
import statistics
import subprocess
import tempfile
import time


scripts = Path(__file__).resolve().parent
fixture = runpy.run_path(str(scripts / 'tc4z-cpu-smoke.py'))
Code, record = fixture['Code'], fixture['hex_record']
Monitor = runpy.run_path(str(scripts / 'tc4z-boot-probe.py'))['Monitor']


def make_image(image, conflict):
    # Both pairs are in the same flash page. 0x0400 and 0x2eaa collide
    # under the 12-bit and 16-bit jump-cache hashes with 16 KiB pages.
    first, second = 0x0400, 0x2eaa if conflict else 0x0500
    init = Code()
    init.disable_boot_watchdogs()
    init.address(0xb0400100)
    for reg, offset in [(3, first), (4, second)]:
        init.constant(reg, 0xa0010000 + offset)
        init.insn(0x60 | reg << 8 | reg << 12, 2)  # mov.a aN,dN
    init.constant(1, 0)
    init.insn(0x03dc, 2)                           # ji a3
    a, b = Code(), Code()
    a.rlc(0x1b, 1, 1, 1)                           # addi d1,d1,1
    a.insn(0x04dc, 2)                              # ji a4
    b.insn(0x2174, 2)                              # st.w [a2],d1
    b.insn(0x03dc, 2)                              # ji a3
    lines = [record(4, 0, bytes.fromhex('a001'))]
    for base, code in [(0, init), (first, a), (second, b)]:
        for i in range(0, len(code.data), 16):
            lines.append(record(0, base + i, code.data[i:i + 16]))
    lines.append(record(1, 0, b''))
    image.write_text('\n'.join(lines) + '\n')


def measure(qemu, image, duration, env):
    with tempfile.TemporaryDirectory() as tmp:
        endpoint = Path(tmp) / 'qmp'
        args = [str(qemu.resolve()), '-M', 'tc4z', '-accel', 'tcg,thread=multi',
                '-kernel', str(image), '-display', 'none', '-monitor', 'none',
                '-S', '-qmp', f'unix:{endpoint},server=on,wait=off']
        with subprocess.Popen(args, env=env) as proc:
            try:
                monitor = Monitor(endpoint)
                try:
                    monitor.command('cont')
                    time.sleep(0.15)
                    before = int(monitor.hmp('xp /1wx 0xb0400100').split()[-1], 16)
                    start = time.monotonic()
                    time.sleep(duration)
                    after = int(monitor.hmp('xp /1wx 0xb0400100').split()[-1], 16)
                    elapsed = time.monotonic() - start
                    monitor.command('quit')
                finally:
                    monitor.close()
                if proc.wait(timeout=5) or not 0 < before < after:
                    raise RuntimeError(f'Guest loop failed: {before} -> {after}')
                return (after - before) / elapsed / 1e6
            finally:
                if proc.poll() is None:
                    proc.kill()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--baseline', required=True, type=Path)
    parser.add_argument('--qemu', required=True, type=Path)
    parser.add_argument('--rounds', type=int, default=5)
    parser.add_argument('--seconds', type=float, default=0.6)
    args = parser.parse_args()
    if args.rounds < 1 or not 0.1 <= args.seconds <= 5:
        parser.error('use at least one round and 0.1 to 5 seconds per sample')
    env = {k: v for k, v in os.environ.items() if not k.startswith('TC4X_')}
    results = {}
    with tempfile.TemporaryDirectory() as tmp:
        image = Path(tmp) / 'branches.hex'
        for case in ['normal', 'conflict']:
            make_image(image, case == 'conflict')
            samples = {'baseline': [], 'qemu': []}
            for i in range(args.rounds):
                for key in list(samples)[::(-1 if i % 2 else 1)]:
                    samples[key].append(measure(getattr(args, key), image,
                                                args.seconds, env))
            medians = {k: statistics.median(v) for k, v in samples.items()}
            results[case] = dict(samples=samples, million_loops_per_sec=medians,
                                 change_pct=100 * (medians['qemu'] /
                                                  medians['baseline'] - 1))
    print(json.dumps(results, indent=2))


if __name__ == '__main__':
    main()
