/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_HSPHY_H
#define HW_TRICORE_TC4X_HSPHY_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"

#define TYPE_TC4X_HSPHY "tc4x-hsphy"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xHsphyState, TC4X_HSPHY)

struct TC4xHsphyState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    MemoryRegion xpcs_mmio;
    Clock *fref;
    QEMUTimer *timer;
    uint32_t clc;
    uint32_t rst[3];
    uint32_t prot[2];
    uint32_t accen[4 * 8];
    uint32_t cmncfg;
    uint32_t eth[2];
    uint32_t phy_ctrl[4];
    uint32_t phyreg_ctrl[2], phyreg_data[2];
    uint16_t phy_mem[2 * 0x10000];
    int64_t boot_due[2], calib_due[2], access_due[2];
    bool calibrated[2];
    uint16_t xpcs[2 * 64];
    int64_t xpcs_due[2];
};
#endif
