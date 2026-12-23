/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_NVMR_H
#define HW_TRICORE_TC4X_NVMR_H

#include "hw/core/sysbus.h"
#include "qemu/timer.h"

#define TYPE_TC4X_NVMR "tc4x-nvmr-control"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xNvmrState, TC4X_NVMR)

struct TC4xNvmrState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    bool data_memory;
    MemoryRegion *storage;
    uint32_t storage_base;
    QEMUTimer *timer;
    uint32_t raw_address;
    uint8_t loaded_words;
    bool initialized;
    uint32_t config[2];
    uint32_t wait_cycles;
    uint32_t address;
    uint32_t wdata[8];
    uint32_t status;
};
#endif
