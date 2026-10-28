#!/usr/bin/env python3
"""Register tests against the actual QEMU process, not a Python model."""
import argparse
import os
import json
import pathlib
import re
import socket
import struct
import subprocess
import tempfile
import time


class Board:
    def __init__(self, binary, kernel=None, qtest=True, serial_file=None,
                 extra_args=None, power_watchdog=False, machine='KIT_A2G_TC397_5V_TFT',
                 serial_backend=None):
        self.temp = tempfile.TemporaryDirectory(prefix="tc397-qtest-")
        path = pathlib.Path(self.temp.name)
        self.stderr = open(path / "stderr.log", "w+", encoding='utf8', errors='replace')
        binary = os.environ.get('QEMU_TEST_BINARY', binary)
        endpoints = [path/'qtest.sock', path/'qmp.sock']
        if os.name == 'nt':
            endpoints = []
            for _ in range(2):
                with socket.socket() as reserve:
                    reserve.bind(('127.0.0.1', 0))
                    endpoints.append(reserve.getsockname())
        def endpoint_spec(endpoint):
            if isinstance(endpoint, tuple):
                return f'tcp:{endpoint[0]}:{endpoint[1]},server=on,wait=off'
            return f'unix:{endpoint},server=on,wait=off'
        arguments = [
            binary, "-display", "none",
            "-serial", serial_backend or (f"file:{serial_file}" if serial_file else "null"),
            "-monitor", "none",
            "-trace", "enable=led_change_intensity",
            "-qtest", endpoint_spec(endpoints[0]),
            "-qmp", endpoint_spec(endpoints[1]),
        ]
        if machine is not None:
            arguments += ['-M', machine]
        if qtest:
            arguments += ["-accel", "qtest"]
            if not power_watchdog:
                arguments += ["-global", "tlf35584.watchdog-initially-enabled=false"]
        if extra_args:
            arguments += extra_args
        if kernel:
            arguments += ["-kernel", str(pathlib.Path(kernel).resolve())]
        self.proc = subprocess.Popen(arguments, stdout=subprocess.DEVNULL,
                                     stderr=self.stderr)
        self.qt = self.connect(endpoints[0])
        self.qmp = self.connect(endpoints[1])
        self.events = []
        json.loads(self.qmp.readline())
        self.command("qmp_capabilities")

    def connect(self, path):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            sock = socket.socket(socket.AF_INET if isinstance(path, tuple) else socket.AF_UNIX)
            sock.settimeout(5)
            try:
                sock.connect(path if isinstance(path, tuple) else str(path))
                return sock.makefile("rwb", buffering=0)
            except OSError:
                sock.close()
                if self.proc.poll() is not None:
                    self.stderr.seek(0)
                    raise RuntimeError(self.stderr.read())
                time.sleep(0.05)
        raise TimeoutError(str(path))

    def command(self, name, arguments=None):
        request = {"execute": name}
        if arguments:
            request["arguments"] = arguments
        self.qmp.write((json.dumps(request) + "\n").encode())
        while True:
            reply = json.loads(self.qmp.readline())
            if "error" in reply:
                raise AssertionError(reply)
            if "event" in reply:
                self.events.append(reply)
            if "return" in reply:
                return reply["return"]

    def wait_event(self, name):
        while not any(item["event"] == name for item in self.events):
            self.events.append(json.loads(self.qmp.readline()))
        self.events = [item for item in self.events if item.get("event") != name]

    def query(self, command):
        self.qt.write((command + "\n").encode())
        reply = self.qt.readline().decode().strip()
        assert reply.startswith("OK"), (command, reply)
        return reply.split()[1:]

    def read(self, address, width="l"):
        return int(self.query(f"read{width} {address:#x}")[0], 0)

    def write(self, address, value, width="l"):
        self.query(f"write{width} {address:#x} {value:#x}")

    def close(self):
        if os.name == 'nt' and self.proc.poll() is None:
            try:
                self.command('quit')
                self.proc.wait(timeout=5)
            except (OSError, ValueError, subprocess.TimeoutExpired):
                pass
        if self.proc.poll() is None:
            self.proc.terminate()
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait(timeout=5)
        self.qt.close()
        self.qmp.close()
        self.stderr.close()
        self.temp.cleanup()


def test(binary, kernel=None):
    board = Board(binary, kernel)
    p = 0xf003ad00
    try:
        board.write(0xd0001000, 0xdeadbeef)
        assert board.read(0x70001000) == 0xdeadbeef
        board.write(0xa0001000, 0x13579bdf)
        assert board.read(0x80001000) == 0x13579bdf
        board.write(p, 0xf)
        board.write(p + 0x10, 0x80808080)
        assert board.read(p + 0x24) & 15 == 15
        board.write(p + 4, 0x00050000)
        assert board.read(p) == 10
        board.write(p + 4, 0x00030003)
        assert board.read(p) == 9
        assert board.read(p + 4) == 0
        board.write(p + 0x90, 0xf0)
        assert board.read(p) == 0xf9
        board.write(p + 0x94, 0x00300000)
        assert board.read(p) == 0xc9
        board.write(p + 0x70, 0xff)
        assert board.read(p) == 0xcf  # OMSR0 only modifies bits 0..3.
        board.write(p + 0x80, 0xffff0000)
        assert board.read(p) == 0xc0
        board.write(p + 1, 0x12, "b")
        assert board.read(p) == 0x12c0
        board.write(p + 0x10, 0x55667788)
        assert board.read(p + 0x11, "b") == 0x77
        assert board.read(p + 0x12, "w") == 0x5566
        board.write(p + 0x10, 0)
        board.query("set_irq_in /machine/soc/port13 input 0 0")
        assert board.read(p + 0x24) & 1 == 0
        board.query("set_irq_in /machine/soc/port13 input 0 1")
        assert board.read(p + 0x24) & 1 == 1
        # Also exercise a bank used by the beeper/wakeup circuitry.
        board.write(0xf003c100, 0x80)
        board.write(0xf003c114, 0x80000000)
        assert board.read(0xf003c124) & 0x80 == 0x80
        before = board.read(0xf0001010)
        board.query("clock_step 1000000")
        after = board.read(0xf0001010)
        assert (after - before) & 0xffffffff == 50000
        assert board.read(0xf0001014) == after >> 4
        assert board.read(0xf0001018) == after >> 8
        assert board.read(0xf0001028) == 0
        src_stm0 = 0xf0038300
        board.write(src_stm0, 0x400 | 10)  # CPU0, SRE, priority 10.
        board.write(0xf0001038, 31)  # Compare full lower 32 bits.
        board.write(0xf0001030, after + 100)
        board.write(0xf000103c, 1)
        board.query("clock_step 2000")
        assert board.read(0xf000103c) & 2
        assert board.read(src_stm0) & (1 << 24)
        board.write(0xf0001040, 1)  # Clear CMP0IR.
        assert board.read(0xf000103c) & 2 == 0
        # Unimplemented modules must not act as register-backed devices.
        board.write(0xf0002a00, 0x1234)
        assert board.read(0xf0002a00) == 0
        board.write(0xf0000640, 0x20)
        assert board.read(0xf0000640) == 0x20
        board.command("system_reset")
        board.wait_event("RESET")
        assert board.read(p) == 0
        assert board.read(p + 0x10) == 0
        assert board.read(p + 0xfc) == 0xffffffff
        assert board.read(0xf0001010) == 0
        assert board.read(src_stm0) == 0
        assert board.read(0xf0000640) == 0
        if kernel:
            entry = struct.unpack_from("<I", pathlib.Path(kernel).read_bytes(), 24)[0]
            registers = board.command("human-monitor-command",
                                      {"command-line": "info registers"})
            pc = re.search(r"\bPC[ :=]+(?:0x)?([0-9a-fA-F]+)", registers)
            assert pc and int(pc.group(1), 16) == entry, registers
        board.stderr.seek(0)
        traces = board.stderr.read()
        assert "desc:'D107' color:blue intensity 0% -> 100%" in traces, traces
        assert "desc:'D107' color:blue intensity 100% -> 0%" in traces, traces
        print("PASS: aliases, GPIO/input/LED/reset, STM clock/IRQ, ELF reset entry")
    finally:
        board.close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("--qemu", default="../build/qemu-system-tricore")
    parser.add_argument("--kernel", default=None)
    args = parser.parse_args()
    test(str(pathlib.Path(args.qemu).resolve()), args.kernel)
