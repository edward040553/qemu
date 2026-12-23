/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_I2C_H
#define HW_TRICORE_TC4X_I2C_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "hw/i2c/i2c.h"
#include "qemu/timer.h"

#define TYPE_TC4X_I2C "tc4x-i2c"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xI2cState, TC4X_I2C)

struct TC4xI2cState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    Clock *fi2c;
    I2CBus *bus;
    char *bus_name;
    QEMUTimer *timer;
    QEMUTimer *reset_timer;
    qemu_irq irq[3];
    bool irq_level[3];
    uint32_t clc, rst[3], prot[2], accen[6], gpctl;
    uint32_t reg[0x94 / 4];
    uint32_t fifo[8];
    uint32_t rx_word;
    uint16_t tx_loaded, tx_done, rx_read;
    uint8_t head, count, byte_pos, rx_pos, state, address;
    uint8_t requests, forced;
    uint8_t reset_group_pending, reset_group_level;
    bool owned, reading;
};
#endif
