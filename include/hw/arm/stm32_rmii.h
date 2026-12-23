/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_ARM_STM32_RMII_H
#define HW_ARM_STM32_RMII_H
#include "net/net.h"

static inline void stm32_attach_rmii(DeviceState *arm, bool h7)
{
    DeviceState *eth = qdev_new("stm32-rmii");
    if (h7) {
        MemoryRegion *ram = g_new(MemoryRegion, 1);
        memory_region_init_ram(ram, NULL, "d2.sram12", 0x40000, &error_fatal);
        memory_region_add_subregion(get_system_memory(), 0x30000000, ram);
    }
    qdev_prop_set_bit(eth, "h7", h7);
    qemu_configure_nic_device(eth, true, NULL);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(eth), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(eth), 0, 0x40028000);
    sysbus_connect_irq(SYS_BUS_DEVICE(eth), 0, qdev_get_gpio_in(arm, 61));
}
#endif
