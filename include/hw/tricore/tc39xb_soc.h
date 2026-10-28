/*
 * Infineon tc39x SoC System emulation.
 *
 * Copyright (c) 2020 Andreas Konopik <andreas.konopik@efs-auto.de>
 * Copyright (c) 2020 David Brenken <david.brenken@efs-auto.de>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef TC39XB_SOC_H
#define TC39XB_SOC_H

#include "hw/core/sysbus.h"
#include "target/tricore/cpu.h"
#include "qom/object.h"

#include "hw/tricore/tricore.h"
#include "hw/tricore/tricore_scu.h"
#include "hw/tricore/tricore_sfr.h"
#include "hw/intc/tricore_ir.h"
#include "hw/timer/tricore_stm.h"
#include "hw/char/tricore_asclin.h"
#include "hw/tricore/tc_soc.h"
#include "hw/ssi/tricore_qspi.h"

#define TYPE_TC39XB_SOC ("tc39xb-soc")
OBJECT_DECLARE_TYPE(TC39XBSoCState, TC39XBSoCClass, TC39XB_SOC)

#define TC397_NUM_CPUS 6
#define TC397_NUM_QSPI 6
#define TC397_NUM_I2C 2
#define TC397_NUM_PORTS 42

typedef struct TC39XBSoCCPUMemState {

    MemoryRegion dspr;
    MemoryRegion pspr;

    MemoryRegion pflash_c;
    MemoryRegion pflash_u;
    MemoryRegion dlmu_c;
    MemoryRegion dlmu_u;

} TC39XBSoCCPUMemState;

#define TC39XB_MEMDEV_CPU(n) \
    TC39XB_DSPR##n,      \
    TC39XB_DCACHE##n,    \
    TC39XB_DTAG##n,      \
    TC39XB_PSPR##n,      \
    TC39XB_PCACHE##n,    \
    TC39XB_PTAG##n,      \
    TC39XB_DLMU##n##_U,  \
    TC39XB_DLMU##n##_C,  \
    TC39XB_PFLASH##n##_U,\
    TC39XB_PFLASH##n##_C



typedef struct TC39XBSoCFlashMemState {
    MemoryRegion dflash0;
    MemoryRegion dflash1;
    MemoryRegion olda_c;
    MemoryRegion olda_u;
    MemoryRegion brom_c;
    MemoryRegion brom_u;
    MemoryRegion lmu0_c;
    MemoryRegion lmu0_u;
    MemoryRegion lmu1_c;
    MemoryRegion lmu1_u;
    MemoryRegion lmu2_c;
    MemoryRegion lmu2_u;
    MemoryRegion emem;

} TC39XBSoCFlashMemState;

typedef struct TC39XBSoCState {
    /*< private >*/
    SysBusDevice parent_obj;

    /*< public >*/
    TriCoreCPU cpus[TC397_NUM_CPUS];

    MemoryRegion dsprX;
    MemoryRegion psprX;

    TC39XBSoCCPUMemState cpu_mem[TC397_NUM_CPUS];
    TC39XBSoCFlashMemState flashmem;
    MemoryRegion cpu_memory[TC397_NUM_CPUS - 1];
    MemoryRegion shared_memory[TC397_NUM_CPUS - 1];
    MemoryRegion local_dspr[TC397_NUM_CPUS - 1];
    MemoryRegion local_pspr[TC397_NUM_CPUS - 1];
    MemoryRegion core_regs[TC397_NUM_CPUS];

    TriCoreIRState *irbus;
    TriCoreSCUState *scu;
    TriCoreSTMState *stm[TC397_NUM_CPUS];
    TriCoreSFRState *sfr;
    TriCoreASCLINState *asclin;

    TriCoreQSPIState *qspi[TC397_NUM_QSPI];
    DeviceState *i2c[TC397_NUM_I2C];
    DeviceState *port[TC397_NUM_PORTS];
    DeviceState *geth;
    Clock *fstm;
    Clock *fper;
    bool power_on;
    bool reset_held;
    bool has_kernel;
    uint32_t entry;
} TC39XBSoCState;

typedef struct TC39XBSoCClass {
    DeviceClass parent_class;

    const char *name;
    const char *cpu_type;
    const MemmapEntry *memmap;
} TC39XBSoCClass;

/* Board-facing endpoints: configure devices before realizing the SoC, then
 * connect external devices to their buses and GPIOs after realization.
 */
DeviceState *tc39xb_soc_get_port(TC39XBSoCState *s, unsigned port);
DeviceState *tc39xb_soc_get_qspi(TC39XBSoCState *s, unsigned index);
SSIBus *tc39xb_soc_get_qspi_bus(TC39XBSoCState *s, unsigned index);
DeviceState *tc39xb_soc_get_i2c(TC39XBSoCState *s, unsigned index);
DeviceState *tc39xb_soc_get_geth(TC39XBSoCState *s);
DeviceState *tc39xb_soc_get_asclin(TC39XBSoCState *s);
void tc39xb_soc_set_boot_address(TC39XBSoCState *s, uint32_t entry);
void tc39xb_soc_set_power(TC39XBSoCState *s, bool powered);
void tc39xb_soc_hold_reset(TC39XBSoCState *s, bool held);

enum {
    TC39XB_MEMDEV_CPU(5),
    TC39XB_MEMDEV_CPU(4),
    TC39XB_MEMDEV_CPU(3),
    TC39XB_MEMDEV_CPU(2),
    TC39XB_MEMDEV_CPU(1),
    TC39XB_MEMDEV_CPU(0),

    TC39XB_OLDA_C,
    TC39XB_OLDA_U,
    TC39XB_BROM_C,
    TC39XB_BROM_U,

    TC39XB_LMU0_C,
    TC39XB_LMU1_C,
    TC39XB_LMU2_C,
    TC39XB_LMU0_U,
    TC39XB_LMU1_U,
    TC39XB_LMU2_U,

    TC39XB_EMEM,

    TC39XB_DFLASH0,
    TC39XB_DFLASH1,
    TC39XB_PSPRX,
    TC39XB_DSPRX,
    TC39XB_SFR,
    TC39XB_IRBUS,
    TC39XB_SCU,
    TC39XB_STM,
    TC39XB_ASCLIN,
};

#endif
