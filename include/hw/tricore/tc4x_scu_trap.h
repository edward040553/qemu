/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_SCU_TRAP_H
#define HW_TRICORE_TC4X_SCU_TRAP_H

#include "hw/core/sysbus.h"

#define TYPE_TC4X_SCU_TRAP "tc4x-scu-trap"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xScuTrapState, TC4X_SCU_TRAP)

struct TC4xScuTrapState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq nmi[6];
    uint32_t ctrl;
    uint32_t enable[4];
    uint32_t status;
    uint32_t disable[6];
    uint32_t input_level;
};

#endif
