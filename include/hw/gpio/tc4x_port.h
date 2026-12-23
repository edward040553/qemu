#ifndef HW_GPIO_TC4X_KIT_PORT_H
#define HW_GPIO_TC4X_KIT_PORT_H
#include "hw/core/sysbus.h"
#define TYPE_TC4X_KIT_PORT "tc4x-kit-port"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xKitPortState, TC4X_KIT_PORT)
struct TC4xKitPortState { SysBusDevice parent_obj; MemoryRegion iomem; qemu_irq out[16]; uint32_t in, out_latch, dir, pdisc, palt; uint32_t regs[0x1000 / 4]; };
#endif
