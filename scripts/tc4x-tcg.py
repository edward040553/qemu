#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Launch a TC4x machine with optional qemu_tricore TCG tuning."""
import argparse
import json
import os
from pathlib import Path

# Common production profile. These values are host/workload tuning only;
# none of them identifies a guest image.
COMMON_PROFILE = {
    "TC4X_IR_FASTREAD": "1",
    "TC4X_IR_FASTNOOP": "1",
    "TC4X_STM_FASTWRITE": "1",
    "TC4X_STM_FASTCMP": "1",
    "TC4X_STM_FASTREAD": "1",
    "TC4X_IDLE_HALT": "1",
    # The original Boot Firmware leaves a 1.31 ms WDT window immediately
    # after reset.  Scale only the first 10 ms of guest virtual time so a
    # normal MTTCG host translation/scheduling delay cannot turn the second
    # watchdog service into a false consecutive Application Reset.
    "TC4X_BOOT_CLOCK_DIVISOR": "4",
    "TC4X_BOOT_CLOCK_WINDOW_NS": "10000000",
    "TC4X_TIMER_HEAD_CACHE": "1",
    "TC4X_TIMER_ASSIST": "512",
    "TC4X_TIMER_STEPS": "64",
    "TC4X_IO_TB_HINTS": "1",
    "TC4X_TIMER_DEFER_IRQ": "1",
    "TC4X_RR_NS": "100000",
    "TC4X_BOOT_PRETRANSLATE": "1",
    "TC4X_QMP_CLOCK_HANDOFF": "1",
    "TC4X_IDLE_ICOUNT": "1",
    "TC4X_RESET_CLOCK_HANDOFF": "1",
    "TC4X_BOOT_MEMORY_HINTS": "0",
    "TC4X_BOOT_PRETRANSLATE_LIMIT": "16384",
    "TC4X_SRI_SKIP_EMPTY_BOOT": "1",
    "TC4X_TB_SPARSE_FLUSH": "1",
    "TC4X_TIMER_TRYLOCK": "1",
    "TC4X_TIMER_BATCH": "0",
    "TC4X_TIMER_BUDGET_US": "0",
    "TC4X_TB_CONTEXT_KEY": "1",
    "TC4X_BQL_ADAPTIVE": "1",
    "TC4X_BQL_SPIN": "1024",
    "TC4X_BQL_SPIN_CPUS": "0x1f",
    "TC4X_BQL_SPIN_STRIDE": "2",
    # Generic MTTCG performance profile used by the measured native baseline.
    # These controls do not identify a guest image and are inert under icount
    # or when their corresponding device path is inactive.
    "TC4X_DEVICE_ASSIST": "64",
    "TC4X_DMA_SHORT_NS": "1000",
    "TC4X_QSPI_SHORT_NS": "50000",
    "TC4X_QSPI_SHORT_ANY_CPU": "1",
    "TC4X_QSPI_PRESYNC_GUARD": "1",
    "TC4X_STM_FASTREAD_DEFER_IRQ": "1",
    "TC4X_IO_BO_HINTS": "1",
    "TC4X_IO_BOL_HINTS": "1",
    "TC4X_IO_WORD16_HINTS": "1",
    # Keep timer-list notifications uncoalesced until the concurrent
    # idle-halt wakeup path has a dedicated lost-wakeup regression.
    # Keep the main loop's timer wakeup intact. Suppressing it can strand all
    # idle vCPUs when the last STM compare update happens on a vCPU thread.
    # Native production hosts complete the CP/RTOS boot-order barrier without
    # an artificial secondary-CPU delay.
    "TC4X_SECONDARY_BOOT_DELAY_MS": "0",
    "TC4X_SECONDARY_BOOT_DELAY_MASK": "0x18",
    "TC4X_TIMER_ASSIST_BOOT": "256",
    "TC4X_TIMER_ASSIST_BOOT_STEPS": "64",
    "TC4X_TIMER_ASSIST_BOOT_WINDOW_MS": "10000",
}

# WSL has larger QEMU-internal lock and main-loop wakeup latency. These
# settings keep due QSPI/EDMA work visible while the guest is polling.
# WSL remains a debug-only platform and is not a performance acceptance host.
WSL_DEBUG_PROFILE = {
    **COMMON_PROFILE,
    # WSL remains a debug-only environment. Keep the historical compatibility
    # delay so a slow WSL host can still boot the unchanged customer image.
    "TC4X_SECONDARY_BOOT_DELAY_MS": "5000",
    "TC4X_DEVICE_ASSIST": "256",
    "TC4X_QSPI_SYNC_DEVICE": "1",
    "TC4X_QSPI_LOCAL_IO": "1",
}



def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', type=Path)
    parser.add_argument('--profile', choices=['native', 'wsl-debug'],
                        default='native')
    parser.add_argument('--show-profile', action='store_true')
    parser.add_argument('args', nargs=argparse.REMAINDER)
    opts = parser.parse_args()
    values = WSL_DEBUG_PROFILE if opts.profile == 'wsl-debug' else COMMON_PROFILE
    if opts.show_profile:
        print(json.dumps(values, sort_keys=True, indent=2))
        return
    if not opts.qemu:
        parser.error('--qemu is required to launch the emulator')
    args = opts.args[1:] if opts.args[:1] == ['--'] else opts.args
    env = os.environ.copy()
    for name, value in values.items():
        env.setdefault(name, value)
    os.execve(opts.qemu, [str(opts.qemu), *args], env)


if __name__ == '__main__':
    main()
