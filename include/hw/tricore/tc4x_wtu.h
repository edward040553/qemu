/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_WTU_H
#define HW_TRICORE_TC4X_WTU_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"

#define TYPE_TC4X_WTU "tc4x-wtu"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xWtuState, TC4X_WTU)

typedef struct TC4xWdtState {
    uint32_t access[7];
    uint32_t smufsp;
    uint32_t ctrla;
    uint32_t ctrlb;
    uint32_t stat;
    uint32_t counter;
    uint32_t phase;
    uint64_t ticks;
    int64_t epoch;
} TC4xWdtState;

struct TC4xWtuState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    Clock *fspb;
    QEMUTimer *timer;
    VMChangeStateEntry *vm_change;
    TC4xWdtState wdt[8]; /* CPU0..5, SEC, SYS */
    qemu_irq alarm[9];  /* Eight watchdog alarms, then CPU/SYS aggregate */
    qemu_irq wakeup[7]; /* CPU0..5 and SEC: TIM[15] */
    uint8_t smu_run;
    bool boot_firmware;
    /* virtual ns recorded when the VM was stopped (see wtu_vm_state) */
    int64_t paused_ns;
};

#endif
