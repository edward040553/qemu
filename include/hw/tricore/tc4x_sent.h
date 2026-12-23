/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_SENT_H
#define HW_TRICORE_TC4X_SENT_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"

#define TYPE_TC4X_SENT "tc4x-sent"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xSentState, TC4X_SENT)

struct TC4xSentState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    Clock *fclock;
    QEMUTimer *timer;
    qemu_irq irq[10];
    uint32_t regs[0x1000 / 4];
    uint32_t wdt_count[15];
    /* Sub-nanosecond divider phase, in units of 2^-16 ns. */
    uint64_t fraction[16];
    int64_t epoch, reset_due;
};
#endif
