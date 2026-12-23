/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_ADC_H
#define HW_TRICORE_TC4X_ADC_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"

#define TYPE_TC4X_ADC "tc4x-adc"

/* TC49xN integrates TMADC0..6; keep one spare window. */
#define TC4X_ADC_TMADC_COUNT 8
OBJECT_DECLARE_SIMPLE_TYPE(TC4xAdcState, TC4X_ADC)

struct TC4xAdcState {
    SysBusDevice parent_obj;
    MemoryRegion mmio, tmadc_mmio;
    Clock *fclock;
    QEMUTimer *timer;
    uint32_t clc;
    uint32_t protse;
    uint32_t prote[16];
    uint32_t accen[16 * 8];
    uint32_t clken, cdsp_clken, supply, tmsmod;
    uint32_t tmadc[TC4X_ADC_TMADC_COUNT * 0x800 / 4];
    uint8_t phase[TC4X_ADC_TMADC_COUNT];
    bool calibrate[TC4X_ADC_TMADC_COUNT];
    int64_t due[TC4X_ADC_TMADC_COUNT];
};
#endif
