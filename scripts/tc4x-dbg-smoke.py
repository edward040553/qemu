#!/usr/bin/env python3
"""Exercise CAN diagnostics and CPU-path SFR first-access tracing."""

from __future__ import annotations

import argparse
import json
import os
from pathlib import Path
import re
import runpy
import struct
import subprocess
import sys


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--qemu", required=True, type=Path)
    parser.add_argument("--qtest", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=False)

    can = args.output / "can"
    can.mkdir()
    can_env = os.environ.copy()
    can_env.update({
        "QTEST_QEMU_BINARY": str(args.qemu.resolve()),
        "TC4X_CAN_DIAGNOSTICS": "1",
    })
    can_run = subprocess.run(
        [str(args.qtest), "-p",
         "/tricore/tricore/tc4z/can-module-loopback-stream"],
        env=can_env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    can_log = can / "qtest.log"
    can_log.write_text(can_run.stdout + can_run.stderr, encoding="utf-8")
    can_text = can_log.read_text(encoding="utf-8", errors="replace")
    start = re.search(r"^CANSTART bitmap=([0-9a-fA-F]+)", can_text, re.M)
    edge = re.search(r"^CANEDGE bitmap=([0-9a-fA-F]+)", can_text, re.M)
    hist = len(re.findall(r"^MCANHIST ", can_text, re.M))
    can_passed = (
        can_run.returncode == 0 and
        start is not None and int(start.group(1), 16) != 0 and
        edge is not None and int(edge.group(1), 16) != 0 and
        hist > 0
    )

    sfr = args.output / "sfr"
    sfr.mkdir()
    support = runpy.run_path(
        str(Path(__file__).resolve().with_name("tc4z-cpu-smoke.py")))
    code = support["Code"]()
    hex_record = support["hex_record"]
    code.csfr(0xfe14, 0)
    code.csfr(0xfe2c, 0)
    code.store(0xf0064420, 0x110000)
    code.store(0xf4401000, 0)
    code.store(0xf4401000, 0)
    result = 0x70002000
    code.store(result, 0x0db60001)
    entry = 0xa0010000
    terminal = entry + len(code.data)
    code.spin()
    lines = []
    high = None
    for offset in range(0, len(code.data), 16):
        address = entry + offset
        if address >> 16 != high:
            high = address >> 16
            lines.append(hex_record(
                4, 0, struct.pack(">H", high)))
        lines.append(hex_record(
            0, address & 0xffff, code.data[offset:offset + 16]))
    lines += [
        hex_record(5, 0, struct.pack(">I", entry)),
        hex_record(1, 0, b""),
    ]
    image = sfr / "fixture.hex"
    image.write_text("\n".join(lines) + "\n", encoding="ascii")
    timeline = sfr / "timeline.jsonl"
    sfr_env = os.environ.copy()
    sfr_env.update({
        "TC4X_TIMELINE_FILE": str(timeline.resolve()),
        "TC4X_TIMELINE_MMIO_PROBE": "1",
        "TC4X_TIMELINE_PC_SAMPLE_NS": "1000000",
        "TC4X_MMIO_TRACK_ALL": "1",
        "TC4X_SFR_TRACK": "1",
        "TC4X_SFR_TRACK_LIMIT": "256",
        "TC4X_GUEST_INSNS_TRACE": "1",
        "TC4X_VCPU_PC_TRACE": "1",
        "TC4X_VCPU_PC_TRACE_NS": "1000000",
        "TC4X_BQL_OWNER_TRACE": "1",
        "TC4X_BQL_OWNER_MIN_NS": "100000",
        "TC4X_IRQ_WINDOW": "1",
        "TC4X_IRQ_WINDOW_LIGHT": "1",
        "TC4X_TB_FLUSH_TRACE": "1",
        "TC4X_TB_CACHE_STATS": "1",
    })
    probe_command = [
        sys.executable,
        str(Path(__file__).resolve().with_name("tc4z-boot-probe.py")),
        "--qemu", str(args.qemu.resolve()),
        "--image", str(image),
        "--output", str(sfr / "probe"),
        "--machine", "tc4z",
        "--icount-shift", "none",
        "--accel", "multi",
        "--sample-seconds", "0.05",
        "--wait-pc", hex(terminal),
        "--wait-timeout", "20",
        "--watchdog-boot-firmware", "off",
        "--log", "guest_errors,unimp",
        "--inspect", hex(result),
    ]
    probe = subprocess.run(
        probe_command,
        env=sfr_env,
        capture_output=True,
        text=True,
        timeout=60,
    )
    (sfr / "runner.log").write_text(
        probe.stdout + probe.stderr, encoding="utf-8")
    stderr_path = sfr / "probe/stderr.log"
    stderr = (
        stderr_path.read_text(encoding="utf-8", errors="replace")
        if stderr_path.is_file() else ""
    )
    sfr_match = re.search(r"^SFRTRACK_BEGIN unique=(\d+)", stderr, re.M)
    first_addr = re.search(
        r"^SFRTRACK .*addr=f4401000 ", stderr, re.M)
    sfr_passed = (
        probe.returncode == 0 and
        sfr_match is not None and int(sfr_match.group(1)) > 0 and
        first_addr is not None and timeline.is_file() and
        timeline.stat().st_size > 0
    )

    report = {
        "passed": can_passed and sfr_passed,
        "can": {
            "passed": can_passed,
            "returncode": can_run.returncode,
            "start": start.group(1) if start else None,
            "edge": edge.group(1) if edge else None,
            "histogram_records": hist,
        },
        "sfr": {
            "passed": sfr_passed,
            "returncode": probe.returncode,
            "unique": int(sfr_match.group(1)) if sfr_match else None,
            "first_qspi": bool(first_addr),
            "timeline_bytes": (
                timeline.stat().st_size if timeline.is_file() else 0
            ),
        },
    }
    (args.output / "result.json").write_text(
        json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(json.dumps(report, ensure_ascii=False))
    return 0 if report["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
