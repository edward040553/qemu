#!/usr/bin/env python3
"""Bounded CPU execution test for the compiled TriCore smoke ELF."""
import argparse
import pathlib
import subprocess
import tempfile

parser = argparse.ArgumentParser()
parser.add_argument("--qemu", default="../build/qemu-system-tricore")
parser.add_argument("--elf", default="build/smoke.elf")
args = parser.parse_args()
base = [str(pathlib.Path(args.qemu).resolve()), "-M", "KIT_A2G_TC397_5V_TFT",
        "-display", "none", "-monitor", "none", "-serial", "stdio"]
result = subprocess.run(base + ["-kernel", str(pathlib.Path(args.elf).resolve())],
                        capture_output=True, text=True, timeout=15)
assert result.returncode == 0, (result.returncode, result.stdout, result.stderr)
assert "CPU0 RAM GPIO STM UART PASS" in result.stdout, (result.stdout, result.stderr)
assert "QSPI1 LOOPBACK PASS" in result.stdout, (result.stdout, result.stderr)
print("PASS: TriCore ELF executed CPU0 RAM/GPIO/STM/ASCLIN self-test")

with tempfile.NamedTemporaryFile(suffix=".elf") as bad:
    bad.write(b"invalid elf\n")
    bad.flush()
    result = subprocess.run(base + ["-kernel", bad.name], capture_output=True,
                            text=True, timeout=5)
    assert result.returncode != 0
    assert "invalid TriCore ELF" in result.stderr, result.stderr
print("PASS: invalid ELF rejected")
