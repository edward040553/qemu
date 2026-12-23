/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_PORT_H
#define HW_TRICORE_TC4X_PORT_H

#include "hw/core/sysbus.h"

#define TYPE_TC4X_PORT "tc4x-port"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xPortState, TC4X_PORT)

struct TC4xPortState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    qemu_irq out[16], output_enable[16], alarm;
    uint32_t regs[0x400 / 4];
    uint16_t pin_mask, input_value, input_connected, alt[16];
    uint8_t reset_group_level;
    bool application_reset;
};
#endif
