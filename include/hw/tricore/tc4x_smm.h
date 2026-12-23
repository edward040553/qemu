/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_SMM_H
#define HW_TRICORE_TC4X_SMM_H

#include "hw/core/sysbus.h"
#include "hw/tricore/tc4x_smu.h"
#include "qemu/timer.h"

#define TYPE_TC4X_SMM "tc4x-smm"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xSmmState, TC4X_SMM)

struct TC4xSmmState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t prot[2], accen[16], trigctrl[3];
    uint32_t prot_cs[2]; /* PROTCSE and PROTCE; CPUcs TAG12 after reset. */
    uint32_t usrinfo, rststat, rststath, warmtrig, warmtrigh, protinit;
    bool software_reset;
    TC4xSmuState *smu;
    qemu_irq warm_reset;
    qemu_irq application_reset_out;
    qemu_irq debug_retention_out;
    qemu_irq ocds_enable_out;
    qemu_irq permanent_reset_out;
    qemu_irq reset_group[4];
    qemu_irq stm_enable[6];
    qemu_irq prot_init[6];
    qemu_irq peripheral_init_done;
    QEMUTimer *reset_timer;
    uint32_t smu_reset_status[2];
    uint32_t pending_triggers;
    uint8_t smu_level;
    uint8_t stm_level;
    bool application_reset;
    /* Trusted OSTATE.OEN input, not a guest-writable authorization bypass. */
    bool ocds_enabled;
    bool debug_retention;
    bool smu_reset_seen;
    bool double_reset_pending;
    bool permanent_reset;
};
#endif
