/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_EGTM_H
#define HW_TRICORE_TC4X_EGTM_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"

#define TYPE_TC4X_EGTM "tc4x-egtm"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xEgtmState, TC4X_EGTM)

typedef struct TC4xEgtmCounter {
    int64_t epoch;
    uint64_t fraction;
} TC4xEgtmCounter;

typedef struct TC4xEgtmTom {
    uint32_t reg[13];
    TC4xEgtmCounter time;
} TC4xEgtmTom;

struct TC4xEgtmState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    MemoryRegion core_mmio;
    Clock *fegtm;
    QEMUTimer *timer;
    QEMUTimer *reset_timer;
    qemu_irq irq[24];
    bool irq_level[24];
    qemu_irq qspi_trigger[8];
    bool qspi_level[8];
    qemu_irq can_trigger[20];
    bool can_level[20];
    bool tom_level[48];
    uint32_t clc;
    uint32_t protse;
    uint32_t prot[7];
    uint32_t accen[7 * 6];
    uint32_t mux[0x800 / 4];
    uint32_t arch[12];
    uint32_t cmu[20];
    uint32_t tbu[7];
    uint32_t tbu_ch3[4];
    TC4xEgtmCounter tbu_time[3];
    bool tbu_subinc_level[2];
    bool tbu_dir[2];
    uint32_t rst[3];
    uint8_t reset_group_pending;
    uint8_t reset_group_level;
    bool has_tbu_ch3;
    uint32_t ccm[3 * 12];
    TC4xEgtmTom tom[48];
    uint32_t tgc[6 * 8];
    /*
     * TIM implements software-input write capture in TIEM. External pin
     * capture/filter delay and the ATOM waveform engine remain configuration
     * only.
     */
    uint32_t tim_in_src[3];
    uint32_t tim[24 * 16];
    uint32_t atom[24 * 14];
    uint32_t agc[3 * 8];
};
#endif
