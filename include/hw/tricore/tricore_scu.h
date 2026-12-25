/*
 * QEMU TriCore SCU device.
 *
 * Copyright (c) 2017 David Brenken <david.brenken@efs-auto.de>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#ifndef HW_TRICORE_SCU_H
#define HW_TRICORE_SCU_H

#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/clock.h"

#define TYPE_TRICORE_SCU "tricore_scu"
#define TRICORE_SCU(obj) \
   OBJECT_CHECK(TriCoreSCUState, (obj), TYPE_TRICORE_SCU)

#define RESET_TRICORE_WDTSCON1 0x0
#define RESET_TRICORE_WDTCPU0CON0 0xFFFC000E

typedef struct {
    /* <private> */
    SysBusDevice parent_obj;
    Object *cpu;
    qemu_irq reset_line;

    /* <public> */
    MemoryRegion iomem;
    Clock *fstm, *fsri, *fspb, *fqspi;
    uint32_t active_ccu[2];

    /* SCU registers */
    uint32_t regs[0x1000 / 4];
} TriCoreSCUState;

#endif
