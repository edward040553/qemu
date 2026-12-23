#!/usr/bin/env python3
"""CPU disables reset-default watchdogs, then survives repeated QMP resets.

Extra ROM content makes reset copying measurable. It has no executable code.
The watchdog interval is not extended. By default initial watchdog disable
via qtest isolates warm reset; --cold-start requires guest execution instead.
"""
from pathlib import Path
import argparse, hashlib, json, runpy, socket, struct, subprocess, tempfile, time

repo = Path(__file__).resolve().parent.parent
support = runpy.run_path(str(repo / 'scripts/tc4z-cpu-smoke.py'))
Code, record = support['Code'], support['hex_record']
Monitor = runpy.run_path(str(repo / 'scripts/tc4z-boot-probe.py'))['Monitor']
class EvidenceMonitor(Monitor):
    def __init__(self, *args, **kwargs):
        self.events = []
        super().__init__(*args, **kwargs)

    def read(self):
        reply = super().read()
        if 'event' in reply:
            self.events.append(reply)
        return reply
ap = argparse.ArgumentParser()
ap.add_argument('--qemu', type=Path, required=True)
ap.add_argument('--output', type=Path, required=True)
ap.add_argument('--trials', type=int, default=10)
ap.add_argument('--accel', choices=('single', 'multi'), default='single')
ap.add_argument('--cold-start', action='store_true',
                help='Require guest code to disable initial watchdogs; no qtest boot assistance')
args = ap.parse_args()
if args.trials < 1:
    ap.error('--trials must be positive')
args.output.mkdir(parents=True, exist_ok=False)
rows = []
for machine in ('tc4z', 'tc49'):
    with tempfile.TemporaryDirectory(prefix='tc4x-reset-clock-') as name:
        work = Path(name)
        c = Code()
        for base in (0xf0000018, 0xf0000184):
            for off, value in ((0x24, 0xf8), (0x28, 0xfffc0001), (0x24, 0xf9)):
                c.store(base + off, value)
        c.store(0x70002000, 0xc0ffeeee)
        terminal = 0xa0010000 + len(c.data)
        c.spin()
        lines = [record(4, 0, struct.pack('>H', 0xa001))]
        lines += [record(0, offset, c.data[offset:offset+16]) for offset in range(0, len(c.data), 16)]
        lines += [record(5, 0, struct.pack('>I', 0xa0010000)), record(1, 0, b'')]
        image = work / 'fixture.hex'
        image.write_text('\n'.join(lines) + '\n')
        (args.output / (machine + '-fixture.hex')).write_bytes(image.read_bytes())
        padding = work / 'padding.bin'
        with padding.open('wb') as f:
            f.truncate(8 * 1024 * 1024)
        command = [str(args.qemu), '-M', machine, '-accel', 'tcg,thread='+args.accel,
                   '-kernel', str(image), '-device', f'loader,file={padding},addr=0xa0040000,force-raw=on',
                   '-S', '-display', 'none', '-monitor', 'none', '-serial', 'none', '-nic', 'none',
                   '-qmp', f'unix:{work}/qmp,server=on,wait=off',
                   '-qtest', f'unix:{work}/qtest,server=on,wait=off', '-qtest-log', '/dev/null']
        with (args.output / (machine + '.log')).open('wb') as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            monitor = None
            try:
                monitor = EvidenceMonitor(work / 'qmp')
                with socket.socket(socket.AF_UNIX) as sock:
                    sock.settimeout(5)
                    sock.connect(str(work / 'qtest'))
                    with sock.makefile('rwb', buffering=0) as stream:
                        def batch(commands):
                            stream.write(('\n'.join(commands) + '\n').encode())
                            result = []
                            for command in commands:
                                reply = stream.readline().decode().strip()
                                assert reply.startswith('OK'), (command, reply)
                                result.append(reply)
                            return result
                        init = []
                        for base in (0xf0000018, 0xf0000184):
                            init += [f'writel {base+off:#x} {value:#x}' for off, value in
                                     ((0x24, 0xf8), (0x28, 0xfffc0001), (0x24, 0xf9))]
                        if not args.cold_start:
                            batch(init)
                        monitor.command('cont')
                        time.sleep(.05)
                        initial_marker = int(batch(['readl 0x70002000'])[0].split()[1], 0)
                        assert initial_marker == 0xc0ffeeee, 'fixture never reached its initial marker'
                        if args.cold_start:
                            row = dict(machine=machine, kind='cold_start',
                                       marker=initial_marker, qtest_boot_assistance=False,
                                       passed=True)
                            rows.append(row)
                            print(json.dumps(row), flush=True)
                        for trial in range(args.trials):
                            batch(['writel 0x70002000 0'])
                            start = time.monotonic()
                            monitor.command('system_reset')
                            time.sleep(.04)
                            observations = []
                            deadline = start + 1.0
                            while True:
                                # System reset returns before the guest has
                                # necessarily re-executed its fixture. Stop at
                                # each sample so marker and watchdog status form
                                # one coherent snapshot, then bound the wait.
                                monitor.command('stop')
                                observed = batch(['readl 0x70002000',
                                                  'readl 0xf0000044',
                                                  'readl 0xf00001b0'])
                                values = [int(s.split()[1], 0) for s in observed]
                                observations.append(values)
                                recovered = (values[0] == 0xc0ffeeee and
                                             all(v & 0xf == 1 for v in values[1:]))
                                monitor.command('cont')
                                if recovered or time.monotonic() >= deadline:
                                    break
                                time.sleep(.002)
                            row = dict(machine=machine, kind='running_reset', trial=trial, wall=time.monotonic()-start,
                                       marker=values[0], watchdog_status=values[1:],
                                       observations=observations, passed=recovered)
                            rows.append(row)
                            print(json.dumps(row), flush=True)
                        monitor.command('stop')
                        batch(['writel 0x70002000 0'])
                        monitor.command('system_reset')
                        time.sleep(.04)
                        values = [int(s.split()[1], 0) for s in batch([
                            'readl 0x70002000', 'readl 0xf0000044', 'readl 0xf00001b0'])]
                        status = monitor.command('query-status')
                        # Stop/reset must not resume the CPU or age its watchdog.
                        row = dict(machine=machine, kind='paused_reset', values=values, status=status,
                                   passed=values == [0, 0xfffc0000, 0xfffc0000] and not status['running'])
                        rows.append(row)
                        print(json.dumps(row), flush=True)
                        monitor.command('cont')
                        time.sleep(.04)
                        values = [int(s.split()[1], 0) for s in batch([
                            'readl 0x70002000', 'readl 0xf0000044', 'readl 0xf00001b0'])]
                        row = dict(machine=machine, kind='resume_reset', values=values,
                                   passed=values[0] == 0xc0ffeeee and all(v & 0xf == 1 for v in values[1:]))
                        rows.append(row)
                        print(json.dumps(row), flush=True)
                        # A real unserviced timeout while running must still fire.
                        monitor.command('query-status')
                        event_start = len(monitor.events)
                        batch(['writel 0x70002000 0'])
                        batch(['writel 0xf000003c 0xf8', 'writel 0xf0000040 0xfffc0000',
                               'writel 0xf000003c 0xf9'])
                        time.sleep(.02)
                        stat = int(batch(['readl 0xf0000044'])[0].split()[1], 0)
                        marker = int(batch(['readl 0x70002000'])[0].split()[1], 0)
                        monitor.command('query-status')
                        events = monitor.events[event_start:]
                        # SMU may already have completed a legitimate reset,
                        # clearing OE and re-executing the fixture. Require the
                        # actual guest RESET event as well as a fresh marker.
                        reset = any(e.get('event') == 'RESET' and
                                    e.get('data', {}).get('guest') is True and
                                    e.get('data', {}).get('reason') == 'guest-reset'
                                    for e in events)
                        initial = dict(watchdog_status=stat, marker=marker,
                                       reset_seen_within_observation=reset)
                        recovery_observations = []
                        # Timeout must already have occurred in the original
                        # observation window. Only recovery from a witnessed
                        # reset may settle. Pause for a coherent status/marker
                        # pair: running reads can straddle guest reinitialization.
                        if reset and not (stat & 0xf == 4):
                            recovery_deadline = time.monotonic() + .2
                            while True:
                                monitor.command('stop')
                                values = [int(x.split()[1], 0) for x in batch([
                                    'readl 0xf0000044', 'readl 0x70002000'])]
                                stat, marker = values
                                recovery_observations.append(dict(
                                    watchdog_status=stat, marker=marker))
                                if ((stat & 0xf == 1 and marker == 0xc0ffeeee) or
                                        time.monotonic() >= recovery_deadline):
                                    break
                                monitor.command('cont')
                                time.sleep(.002)
                        row = dict(machine=machine, kind='real_timeout', watchdog_status=stat,
                                   marker=marker, events=events, initial=initial,
                                   recovery_observations=recovery_observations,
                                   passed=(stat & 0xf == 4) or
                                   (reset and marker == 0xc0ffeeee and stat & 0xf == 1))
                        rows.append(row)
                        print(json.dumps(row), flush=True)
            finally:
                if monitor:
                    try:
                        monitor.command('quit')
                    except (OSError, EOFError, RuntimeError):
                        pass
                    monitor.close()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                assert process.returncode == 0, process.returncode
result = dict(passed=all(r['passed'] for r in rows), cases=rows,
              qemu_sha256=hashlib.sha256(args.qemu.read_bytes()).hexdigest(),
              accel=args.accel, cold_start=args.cold_start)
(args.output / 'result.json').write_text(json.dumps(result, indent=2))
print(json.dumps(dict(passed=result['passed'], count=len(rows))))
raise SystemExit(0 if result['passed'] else 1)
