#!/usr/bin/env python3
"""Run actual TriCore instructions over the power/RTC/SD board buses."""
import os
import pathlib
import subprocess
import tempfile

with tempfile.TemporaryDirectory(prefix='tc397-cpu-peripherals-') as tmp:
    image=pathlib.Path(tmp)/'sd.img'
    with image.open('wb') as stream:
        stream.truncate(32*1024*1024)
        stream.seek(3*512)
        stream.write(bytes((n*37+11)&255 for n in range(512)))
    result=subprocess.run([
        os.environ.get('QEMU_TEST_BINARY','../build/qemu-system-tricore'),'-M','KIT_A2G_TC397_5V_TFT',
        '-kernel','build/peripherals.elf','-display','none','-monitor','none',
        '-serial','stdio','-drive',f'if=sd,id=sd0,file={image},format=raw',
    ],capture_output=True,text=True,timeout=20)
    assert result.returncode==0,(result.returncode,result.stdout,result.stderr)
    assert 'CPU0 POWER I2C RTC SD PASS' in result.stdout,(result.stdout,result.stderr)
    print('PASS: CPU0 real firmware SPI protected power setup, I2C repeated-start SRAM read, SD init and 512-byte block read')
