/* TC4x LMU configuration registers. SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_LMU_H
#define HW_TRICORE_TC4X_LMU_H

#include "hw/core/sysbus.h"

#define TYPE_TC4X_LMU_CFG "tc4x-lmu-config"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xLmuConfigState, TC4X_LMU_CFG)

struct TC4xLmuConfigState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    uint32_t protse;
    uint32_t memcon;
    uint32_t sctrl;
    uint32_t protrgn;
    uint32_t regions[16 * 8];
    uint32_t shadow[8];
    bool shadow_loaded;
    qemu_irq apu_alarm;
};
/* Topology only; the SoC retains ownership of the migrated RAMBlock. */
typedef struct TC4xLmuMemory {
    MemoryRegion window;
    MemoryRegion *ram;
    AddressSpace internal_as;
    bool internal_as_initialized;
    TC4xLmuConfigState *config;
} TC4xLmuMemory;

bool tc4x_lmu_memory_init(TC4xLmuMemory *s, Object *owner, MemoryRegion *ram,
                          TC4xLmuConfigState *config, Error **errp);
bool tc4x_lmu_memory_check(void *opaque, uint32_t address, unsigned size,
                          unsigned access, MemTxAttrs attrs, bool report);
bool tc4x_lmu_is_memory_window(MemoryRegion *mr);

#endif
