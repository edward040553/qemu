/*
 * TC4x Data Routing Engine configuration window.
 *
 * This model owns the iLLD-visible DRE register and RAM window. It does not
 * yet execute CAN/Ethernet routing operations.
 */

#ifndef HW_TRICORE_TC4X_DRE_H
#define HW_TRICORE_TC4X_DRE_H

#include "hw/core/sysbus.h"
#include "qom/object.h"

#define TYPE_TC4X_DRE "tc4x-dre"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xDreState, TC4X_DRE)

#define TC4X_DRE_WINDOW_SIZE 0x10000

struct TC4xDreState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    uint8_t regs[TC4X_DRE_WINDOW_SIZE];
};

#endif
