/*
 * Infineon TC4x LETH (DWC XGMAC) model.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_NET_TC4X_LETH_H
#define HW_NET_TC4X_LETH_H

#include "hw/core/sysbus.h"
#include "net/net.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"

#define TYPE_TC4X_LETH "tc4x-leth"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xLethState, TC4X_LETH)

#define TC4X_LETH_REG_SIZE 0x20000
#define TC4X_LETH_REGS     (TC4X_LETH_REG_SIZE / 4)

struct TC4xLethState {
    SysBusDevice parent_obj;

    MemoryRegion mmio;
    NICConf conf;
    NICState *nic;
    qemu_irq irq_tx[8];
    qemu_irq irq_rx[8];
    AddressSpace *as;
    MemoryRegion *lmu;
    AddressSpace *lmu_as;
    QEMUTimer *poll_timer;

    uint32_t regs[TC4X_LETH_REGS];
    uint32_t rst_stat;
    uint32_t mdio_addr;
    uint32_t mdio_data;
    uint32_t tx_head[8];
    uint64_t frames_tx;
    uint64_t frames_rx;
    uint32_t log_budget;
    uint32_t status_budget;
    uint32_t tick_log;
    uint32_t rx_log;

    /* DWC XGMAC PTP system time (read by Eth_17_Leth_lGetCurrentTime). */
    int64_t ts_epoch;
    uint64_t ts_base_ns;
    uint32_t ts_update_sec;
    uint32_t ts_update_nsec;
};

/* Guest RAM is reached through the CPU address space in this tree. */
void tc4x_leth_set_address_space(TC4xLethState *s, AddressSpace *as,
                                    MemoryRegion *lmu, AddressSpace *lmu_as);

#endif
