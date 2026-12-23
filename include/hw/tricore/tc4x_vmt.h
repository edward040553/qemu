/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_VMT_H
#define HW_TRICORE_TC4X_VMT_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"

#define TYPE_TC4X_VMT "tc4x-vmt"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xVmtState, TC4X_VMT)

struct TC4xVmtState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    MemoryRegion *lmu_ram;
    AddressSpace *lmu_as; /* Internal test port, linked by the SoC. */
    Clock *fclock;
    QEMUTimer *timer;
    uint8_t instance;
    bool tc49_shells; /* TC49xN: LMU0..2 on VMT0 19..21, LMU3..5 on VMT1 0..2. */
    uint32_t clc, prot[3], accen[16], memtest, memmap, done, pending;
    uint32_t config0[32], config1[32], control[32], range[32];
    uint32_t status[32], alarm[32];
    uint8_t operation[32];
    int64_t due[32];
};
#endif
