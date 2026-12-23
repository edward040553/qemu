/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_SMU_H
#define HW_TRICORE_TC4X_SMU_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"

#define TYPE_TC4X_SMU "tc4x-smu"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xSmuState, TC4X_SMU)

#define TC4X_SMU_GROUPS 17

typedef struct TC4xSmuGroup {
    uint32_t con[4];
    uint32_t fsp[2];
    uint32_t status;
    uint32_t debug;
    uint32_t critical;
} TC4xSmuGroup;

typedef struct TC4xSmuSafe {
    uint32_t sts;
    uint32_t fsp[2];
    uint32_t pes;
    uint32_t agc;
    uint32_t rtc;
    uint32_t keys;
    uint32_t state;
    uint32_t pctl;
    uint32_t count;
    uint32_t rtac[4];
    uint32_t aex;
    /* Delayed missed-event indication for a level alarm, per IRQ/NMI. */
    int32_t pending_source[5];
    int64_t pending_ns[5];
    TC4xSmuGroup group[TC4X_SMU_GROUPS];
} TC4xSmuSafe;

typedef struct TC4xSmuTimer {
    bool running;
    uint32_t counter;
    uint32_t phase;
    uint64_t ticks;
    int64_t epoch;
} TC4xSmuTimer;

typedef struct TC4xSmuRecovery {
    TC4xSmuTimer timer[2];
    uint32_t pending;
    uint32_t reset_alarm;
} TC4xSmuRecovery;

struct TC4xSmuState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    Clock *fspb;
    Clock *fback;
    QEMUTimer *timer;
    VMChangeStateEntry *vm_change;
    qemu_irq irq[6];
    qemu_irq nmi[4];
    qemu_irq run[4];
    qemu_irq reset_request[4];
    qemu_irq cpu_reset[5];
    uint32_t level[TC4X_SMU_GROUPS];
    TC4xSmuSafe safe[2];
    TC4xSmuRecovery recovery[2];
    bool warm_reset;
    /* TC49_DIAG trace budget for alarm/recovery diagnostics. */
    unsigned diag_budget;
    /* virtual ns recorded when the VM was stopped (see smu_vm_state) */
    int64_t paused_ns;
};

/* RESET0/1 source in SAFE_RST format: group[4:0], alarm[12:8]. */
uint32_t tc4x_smu_reset_alarm(TC4xSmuState *s, unsigned output);

#endif
