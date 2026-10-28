/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_GPIO_TRICORE_PORT_H
#define HW_GPIO_TRICORE_PORT_H

#include "hw/core/sysbus.h"

#define TYPE_TRICORE_PORT "tricore-port"
OBJECT_DECLARE_SIMPLE_TYPE(TriCorePortState, TRICORE_PORT)

struct TriCorePortState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t regs[64];
    uint16_t input_levels;
    uint16_t input_driven;
    uint16_t pullups;
    qemu_irq output[16];
};

#endif
