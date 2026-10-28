#!/usr/bin/env python3
"""Run the unchanged upstream TriCore instruction/CSA tests on its test board."""
import os
import pathlib
import subprocess

root = pathlib.Path(__file__).resolve().parent.parent
binary = os.environ.get('QEMU_TEST_BINARY', str(root.parent / 'build/qemu-system-tricore'))
tests = sorted((root / 'build/upstream-tcg').glob('test_*.elf'))
assert len(tests) == 21, 'Build all 21 ELF files with build-upstream-tests.ps1 first'
for test in tests:
    result = subprocess.run(
        [binary, '-M', 'tricore_testboard', '-cpu', 'tc37x',
         '-display', 'none', '-monitor', 'none', '-serial', 'null',
         '-kernel', str(test)], capture_output=True, text=True, timeout=30)
    assert result.returncode == 0, (test.name, result.returncode, result.stdout, result.stderr)
    print('PASS:', test.stem, flush=True)
print('PASS: all 21 unchanged upstream TriCore instruction and CSA tests')
