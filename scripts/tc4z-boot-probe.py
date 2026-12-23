#!/usr/bin/env python3
"""Run an unchanged TC4Z image briefly and retain reproducible boot evidence.

Linux/WSL only. This does not program hardware or build firmware. A probe
finishing successfully means evidence was captured, not that the RTOS booted.
"""
import argparse
import hashlib
import json
import os
import re
from pathlib import Path
import resource
import socket
import subprocess
import sys
import tempfile
import time


class Monitor:
    def __init__(self, path, timeout=15):
        # bind() creates the pathname before listen() accepts connections.
        # An existing socket file is therefore not a readiness guarantee.
        deadline = time.monotonic() + timeout
        while True:
            self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.sock.settimeout(timeout)
            try:
                self.sock.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                self.sock.close()
                if time.monotonic() >= deadline:
                    raise
                time.sleep(max(0, min(0.01, deadline - time.monotonic())))
            except BaseException:
                self.sock.close()
                raise
        self.file = self.sock.makefile('rwb', buffering=0)
        try:
            self.read()
            self.command('qmp_capabilities')
        except BaseException:
            self.close()
            raise

    def read(self):
        line = self.file.readline()
        if not line:
            raise EOFError('QEMU monitor closed')
        return json.loads(line)

    def command(self, name, **arguments):
        self.file.write((json.dumps({'execute': name, 'arguments': arguments})
                         + '\n').encode())
        while True:
            reply = self.read()
            if 'error' in reply:
                raise RuntimeError(reply['error'])
            if 'return' in reply:
                return reply['return']

    def hmp(self, command, core=None):
        arguments = {'command-line': command}
        if core is not None:
            arguments['cpu-index'] = core
        return self.command('human-monitor-command', **arguments)

    def close(self):
        self.file.close()
        self.sock.close()


def limit_trace():
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', required=True, type=Path)
    parser.add_argument('--ethernet-model', default='tc4x-geth',
                        help='NIC model for --capture-ethernet (tc4x-geth or tricore-leth)')
    parser.add_argument('--machine', default='tc4z',
                        help='QEMU machine type (default: tc4z)')
    parser.add_argument('--image', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--entry', help='Override board Boot Firmware handoff PC')
    parser.add_argument('--seconds', type=float, default=2)
    parser.add_argument('--sample-seconds', type=float, action='append',
                        help='Repeat to override the default sampling intervals')
    parser.add_argument('--wait-pc', type=lambda value: int(value, 0), action='append',
                        help='After each interval, wait for the selected core at a fixture terminal PC')
    parser.add_argument('--wait-core', type=int, choices=range(6), default=0,
                        help='Core whose terminal PC is checked (default: CPU0)')
    parser.add_argument('--wait-timeout', type=float, default=5,
                        help='Maximum additional wall seconds to wait for a terminal PC')
    parser.add_argument('--icount-shift', default='none',
                        choices=['none', 'auto'] + [str(i) for i in range(11)],
                        help='2**shift ns/instruction, auto adjustment, or none '
                             '(default: normal TCG timing, guest clock follows host)')
    parser.add_argument('--accel', default='single', choices=['multi', 'single'],
                        help='TCG threading (default: single). This TriCore '
                             'target is not MTTCG-converted, so thread=multi '
                             'aborts; -icount likewise requires single')
    parser.add_argument('--watchdog-boot-firmware', choices=['on', 'off'], default='on',
                        help='Use off only for independent fixtures without Boot Firmware handoff')
    parser.add_argument('--inspect', action='append', default=[],
                        help='Physical address to sample as four 32-bit words')
    parser.add_argument('--dump', action='append', default=[],
                        help='RAM range to dump, as <address>:<length>')
    parser.add_argument('--csa-depth', type=int, default=0,
                        help='Capture up to this many linked context frames per CPU')
    parser.add_argument('--trace-cpu', action='store_true',
                        help='Log CPU register state (prefer a narrow --trace-filter)')
    parser.add_argument('--log', default='in_asm,int,guest_errors,unimp',
                        help='QEMU log categories; narrow these for long runs')
    parser.add_argument('--trace-filter',
                        help='QEMU -dfilter address ranges, e.g. 0xa0024ad0+0x20')
    parser.add_argument('--trace-event', action='append', default=[],
                        help='Enable a QEMU trace event or pattern, e.g. i2c_*')
    parser.add_argument('--device', action='append', default=[],
                        help='Additional QEMU device for a board variant')
    parser.add_argument('--dmur0-file', type=Path,
                        help='Existing writable 1 MiB raw DMUR0 storage file')
    parser.add_argument('--dmur1-file', type=Path,
                        help='Existing writable 128 KiB raw DMUR1 storage file')
    parser.add_argument('--capture-ethernet', action='store_true',
                        help='Capture GETH packets to ethernet.pcap on an isolated backend')
    parser.add_argument('--ethernet-peer', action='store_true',
                        help='Test VLAN 100 ARP/ICMP with an isolated software peer')
    parser.add_argument('--ethernet-listen',
                        help='Listen address for an external Ethernet relay, e.g. 127.0.0.1:45566')
    parser.add_argument('--can-listen', action='append', default=[],
                        help='Isolated CAN node endpoint: NODE=HOST:PORT; NODE=module*4+node (0..19)')
    parser.add_argument('--gdb-listen',
                        help='Optional QEMU GDB TCP listener, e.g. 127.0.0.1:45582')
    args = parser.parse_args()
    if args.ethernet_peer and args.ethernet_listen:
        parser.error('--ethernet-peer and --ethernet-listen are mutually exclusive')
    dmur_storage = []
    for bank, path in enumerate((args.dmur0_file, args.dmur1_file)):
        if path is None:
            continue
        size = 131072 if bank else 1048576
        if not path.is_file() or path.stat().st_size != size:
            parser.error('--dmur%d-file requires an existing %d-byte file' % (bank, size))
        dmur_storage.append({'bank': bank, 'path': str(path.resolve()), 'size': size,
                             'sha256_before': hashlib.sha256(path.read_bytes()).hexdigest()})
    can_endpoints = {}
    for endpoint in args.can_listen:
        match = re.fullmatch(r'(\d+)=([A-Za-z0-9_.-]+):(\d+)', endpoint)
        if not match:
            parser.error('--can-listen requires NODE=HOST:PORT')
        node, host, port = int(match[1]), match[2], int(match[3])
        if not 0 <= node < 20 or not 1 <= port <= 65535 or node in can_endpoints:
            parser.error('--can-listen requires a unique node 0..19 and port 1..65535')
        if (host, port) in can_endpoints.values():
            parser.error('--can-listen endpoints must use distinct listen addresses')
        can_endpoints[node] = (host, port)
    accel = args.accel
    if args.icount_shift != 'none' and accel == 'multi':
        # QEMU rejects -icount together with multi-threaded TCG.
        print('tc4z-boot-probe: -icount requires tcg,thread=single; '
              'downgrading --accel to single', file=sys.stderr)
        accel = 'single'
    args.output.mkdir(parents=True, exist_ok=True)
    report = {'image': str(args.image.resolve()),
              'sha256': hashlib.sha256(args.image.read_bytes()).hexdigest(),
              'watchdog_boot_firmware': args.watchdog_boot_firmware == 'on',
              'icount_shift': args.icount_shift,
              'accel': accel,
              'samples': []}
    if dmur_storage:
        report['dmur_storage'] = dmur_storage
    monitor = None
    with tempfile.TemporaryDirectory(prefix='tc4z-probe-') as temp:
        endpoint = Path(temp) / 'qmp.sock'
        machine = args.machine + (',boot-entry=' + args.entry if args.entry else '')
        machine += ''.join(',canbus%d=can%d' % (n, n) for n in can_endpoints)
        timing = ([] if args.icount_shift == 'none' else
                  ['-icount', 'shift=%s,sleep=%s' %
                   (args.icount_shift, 'on' if args.icount_shift == 'auto' else 'off')])
        cmd = [str(args.qemu.resolve()), '-machine', machine,
               '-accel', 'tcg,thread=%s' % accel] + timing + [
               '-kernel', str(args.image.resolve()), '-display', 'none',
               '-monitor', 'none', '-S', '-qmp',
               'unix:' + str(endpoint) + ',server=on,wait=off',
               '-d', args.log +
               (',cpu' if args.trace_cpu else ''), '-D',
               str((args.output / 'trace.log').resolve())]
        if args.trace_filter:
            cmd.extend(['-dfilter', args.trace_filter])
        if args.watchdog_boot_firmware == 'off':
            soc_type = 'tc49-soc' if args.machine == 'tc49' else 'tc4z-soc'
            cmd.extend(['-global', soc_type + '.watchdog-boot-firmware=off'])
        if args.gdb_listen:
            cmd.extend(['-gdb', 'tcp:' + args.gdb_listen])
        for event in args.trace_event:
            cmd.extend(['-trace', 'enable=' + event])
        for device in args.device:
            cmd.extend(['-device', device])
        for storage in dmur_storage:
            identifier = 'dmur%d-storage' % storage['bank']
            cmd.extend(['-object', json.dumps({'qom-type': 'memory-backend-file',
                'id': identifier, 'size': storage['size'],
                'mem-path': storage['path'], 'share': True}), '-global',
                'tc4z-soc.dmur%d-memdev=%s' % (storage['bank'], identifier)])
        for node, (host, port) in can_endpoints.items():
            cmd.extend(['-object', 'can-bus,id=can%d' % node,
                        '-chardev', 'socket,id=canwire%d,host=%s,port=%d,server=on,wait=off' %
                        (node, host, port), '-object',
                        'can-host-chardev,id=canpeer%d,canbus=can%d,chardev=canwire%d' %
                        (node, node, node)])
        peer, child_socket = None, None
        pass_fds = ()
        if args.ethernet_peer:
            from tc4z_net_peer import EthernetPeer
            peer_socket, child_socket = socket.socketpair()
            pass_fds = (child_socket.fileno(),)
            peer = EthernetPeer(peer_socket, args.output / 'ethernet-peer.json')
        tap = os.environ.get('TC4Z_TAP')
        if tap:
            # Attach the guest NIC to a host tap so that ordinary host tools
            # (for example smartdds) can talk to the guest directly.
            cmd.extend(['-nic', 'tap,id=gethnet,model=' + args.ethernet_model +
                        ',ifname=' + tap + ',script=no,downscript=no'])
            if args.capture_ethernet and not os.environ.get('TC4Z_NO_FILTER_DUMP'):
                cmd.extend(['-object', 'filter-dump,id=gethdump,netdev=gethnet,file=' +
                            str((args.output / 'ethernet.pcap').resolve())])
        elif args.capture_ethernet or args.ethernet_peer or args.ethernet_listen:
            backend = ('fd=%d' % child_socket.fileno() if child_socket else
                       'listen=' + (args.ethernet_listen or '127.0.0.1:0'))
            cmd.extend(['-nic', 'socket,id=gethnet,model=' + args.ethernet_model + ',' + backend])
            if not os.environ.get('TC4Z_NO_FILTER_DUMP'):
                cmd.extend(['-object', 'filter-dump,id=gethdump,netdev=gethnet,file=' +
                            str((args.output / 'ethernet.pcap').resolve())])
        for port in range(28):
            cmd.extend(['-serial', 'file:' +
                        str((args.output / ('serial%d.log' % port)).resolve())])
        report['command'] = cmd
        with (args.output / 'stderr.log').open('wb') as stderr:
            proc = subprocess.Popen(cmd, stdout=stderr, stderr=stderr,
                                    preexec_fn=limit_trace, pass_fds=pass_fds)
            if child_socket:
                child_socket.close()
                peer.start()
            try:
                deadline = time.monotonic() + 60
                while not endpoint.exists():
                    if proc.poll() is not None:
                        raise RuntimeError('QEMU exited during machine creation')
                    if time.monotonic() > deadline:
                        raise TimeoutError('QEMU monitor did not start')
                    time.sleep(0.05)
                monitor = Monitor(endpoint)
                report['version'] = monitor.command('query-version')
                report['initial_cpus'] = monitor.hmp('info cpus')
                for storage in dmur_storage:
                    initial = args.output / ('dmur%d-initial.bin' % storage['bank'])
                    monitor.command('pmemsave', val=0xae800000 if storage['bank'] else 0xae000000,
                                    size=storage['size'], filename=str(initial.resolve()))
                    storage['sha256_initial_memory'] = hashlib.sha256(initial.read_bytes()).hexdigest()
                for interval in (args.sample_seconds or (0.05, 0.25, args.seconds)):
                    monitor.command('cont')
                    deadline = time.monotonic() + interval
                    while time.monotonic() < deadline:
                        time.sleep(0.01)
                        if (args.output / 'trace.log').stat().st_size > 64 * 1024 * 1024:
                            monitor.hmp('log none')
                            report['trace_truncated'] = True
                    if args.wait_pc:
                        deadline = time.monotonic() + args.wait_timeout
                        while True:
                            registers = monitor.hmp('info registers', args.wait_core)
                            pc = int(re.search(r'PC: ([0-9a-f]+)', registers)[1], 16)
                            if pc in args.wait_pc:
                                break
                            if time.monotonic() >= deadline:
                                raise TimeoutError('Fixture did not finish; CPU%d PC=0x%x' %
                                                   (args.wait_core, pc))
                            time.sleep(0.01)
                    monitor.command('stop')
                    sample = {'run_wall_seconds': interval,
                              'cpus': monitor.hmp('info cpus'), 'registers': []}
                    for core in range(6):
                        sample['registers'].append(monitor.hmp('info registers', core))
                    if args.csa_depth:
                        sample['csa'] = []
                        for core, registers in enumerate(sample['registers']):
                            frames, seen = [], set()
                            pcxi = int(re.search(r'PCXI: ([0-9a-f]+)',
                                                 registers).group(1), 16)
                            for _ in range(min(args.csa_depth, 64)):
                                if not pcxi & 0xfffff or pcxi in seen:
                                    break
                                seen.add(pcxi)
                                address = ((pcxi & 0xf0000) << 12) | ((pcxi & 0xffff) << 6)
                                contents = monitor.hmp('xp /16wx 0x%x' % address, core)
                                words = [int(word, 16) for word in
                                         re.findall(r'\b0x([0-9a-f]{8})\b', contents)]
                                if len(words) != 16:
                                    break
                                frames.append({'pcxi': pcxi, 'address': address,
                                               'words': words})
                                pcxi = words[0]
                            sample['csa'].append(frames)
                    # HMP's bulk read may become 64-bit MMIO beats even with
                    # the /wx display format. Sample peripheral words one at
                    # a time so word-only registers remain observable.
                    sample['memory'] = {}
                    for spec in args.dump:
                        dump_addr, dump_len = spec.split(':')
                        base = int(dump_addr, 0)
                        length = int(dump_len, 0)
                        words = []
                        for offset in range(0, length, 64):
                            chunk = min(64, length - offset)
                            text = monitor.hmp(
                                'xp /%dwx %s' %
                                (chunk // 4, hex(base + offset)))
                            words.extend(text.split())
                        sample['memory']['dump@' + hex(base)] = \
                            ' '.join(words)
                    for address in args.inspect:
                        numeric = int(address, 0)
                        sample['memory'][address] = (
                            '\n'.join(monitor.hmp('xp /1wx ' + hex(numeric + offset))
                                      for offset in range(0, 16, 4))
                            if numeric >= 0xe0000000 else
                            monitor.hmp('xp /4wx ' + address))
                    report['samples'].append(sample)
                    if can_endpoints:
                        sample['can'] = {
                            str(node): {prop: monitor.command('qom-get',
                                path='/objects/canpeer%d' % node, property=prop)
                                for prop in ('rx-frames', 'tx-frames', 'rx-invalid', 'tx-dropped')}
                            for node in can_endpoints}
                    (args.output / 'progress.json').write_text(json.dumps(report, indent=2))
                monitor.command('quit')
                proc.wait(timeout=10)
            except (OSError, EOFError, RuntimeError, TimeoutError) as error:
                report['error'] = str(error)
            finally:
                if monitor:
                    monitor.close()
                if proc.poll() is None:
                    proc.terminate()
                    try:
                        proc.wait(timeout=5)
                    except subprocess.TimeoutExpired:
                        proc.kill()
                        proc.wait()
                report['exit_code'] = proc.returncode
                if peer:
                    peer.close()
                for storage in dmur_storage:
                    try:
                        storage['sha256_after'] = hashlib.sha256(
                            Path(storage['path']).read_bytes()).hexdigest()
                    except OSError as error:
                        report['error'] = 'DMUR storage capture failed: ' + str(error)
    (args.output / 'probe.json').write_text(json.dumps(report, indent=2))
    print(json.dumps({'output': str(args.output),
                      'exit_code': report['exit_code'],
                      'samples': len(report['samples']),
                      'error': report.get('error')}, indent=2))
    return 1 if report.get('error') or report['exit_code'] != 0 else 0


if __name__ == '__main__':
    raise SystemExit(main())
