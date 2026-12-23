/*
 * Infineon TC4Dx SoC System emulation.
 *
 * Copyright (c) 2026 Parthiban Nallathambi <parthiban@linumiz.com>
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef TC4DX_SOC_H
#define TC4DX_SOC_H

#include "hw/core/sysbus.h"
#include "target/tricore/cpu.h"
#include "qom/object.h"
#include "system/hostmem.h"

#include "hw/tricore/tc4x_cpu.h"
#include "hw/tricore/tricore_virt.h"
#include "hw/tricore/tc4x_clock.h"
#include "hw/tricore/tc4x_lmu.h"
#include "hw/tricore/tc4x_hsphy.h"
#include "hw/tricore/tc4x_adc.h"
#include "hw/net/tc4x_leth.h"
#include "hw/tricore/tc4x_nvmr.h"
#include "hw/tricore/tc4x_egtm.h"
#include "hw/tricore/tc4x_i2c.h"
#include "hw/tricore/tc4x_geth.h"
#include "hw/tricore/tc4x_can.h"
#include "hw/tricore/tc4x_smm.h"
#include "hw/tricore/tc4x_vmt.h"
#include "hw/tricore/tc4x_dma.h"
#include "hw/tricore/tc4x_qspi.h"
#include "hw/tricore/tc4x_port.h"
#include "hw/tricore/tc4x_sent.h"
#include "hw/tricore/tc4x_wtu.h"
#include "hw/tricore/tc4x_scu_trap.h"
#include "hw/tricore/tc4x_smu.h"
#include "hw/tricore/tc4x_dre.h"
#include "hw/tricore/tricore_sfr.h"
#include "hw/intc/tc4x_ir.h"
#include "hw/char/tc4x_asclin.h"
#include "hw/net/tricore_mcan.h"
#include "hw/net/tricore_eray.h"
#include "hw/dma/tricore_dma.h"
#include "hw/gpio/tc4x_port.h"
#include "hw/intc/tricore_ici.h"
#include "hw/misc/tricore_gate.h"
#include "hw/net/tricore_eth.h"
#include "hw/tricore/tc_soc.h"

#define TYPE_TC4DX_SOC ("tc4dx-soc")
#define TC4DX_MAX_CPUS 6
#define TC4DX_MAX_ASCLIN 28
#define TC4DX_MAX_PORTS 24
#define TC4DX_MAX_MCAN 5
OBJECT_DECLARE_TYPE(TC4DXSoCState, TC4DXSoCClass, TC4DX_SOC)


typedef struct TC4DXSoCState {
    SysBusDevice parent_obj;

    TC4xCPUState cpus[TC4DX_MAX_CPUS];
    MemoryRegion cpu_sfr_alias[TC4DX_MAX_CPUS];
    MemoryRegion lmu;
    MemoryRegion lmu_uncached;
    TC4xLmuMemory lmu_memory;
    MemoryRegion cpu_lmu_alias[TC4DX_MAX_CPUS][2];
    MemoryRegion cpu_debug_lmu_alias[TC4DX_MAX_CPUS][2];
    MemoryRegion cpu_dlmu_alias[TC4DX_MAX_CPUS][TC4DX_MAX_CPUS][2];
    MemoryRegion cpu_debug_dlmu_alias[TC4DX_MAX_CPUS][TC4DX_MAX_CPUS][2];
    MemoryRegion cpu_dspr_alias[TC4DX_MAX_CPUS][TC4DX_MAX_CPUS];
    MemoryRegion cpu_debug_dspr_alias[TC4DX_MAX_CPUS][TC4DX_MAX_CPUS];
    MemoryRegion cpu_debug_dspr_local[TC4DX_MAX_CPUS];
    MemoryRegion pflash_b;
    MemoryRegion pflash_b_uncached;
    MemoryRegion dflash;
    MemoryRegion drram1;
    HostMemoryBackend *dmur_memdev[2];
    MemoryRegion ucb;
    MemoryRegion cbs_iosr;
    MemoryRegion diagnostic_stack_watch;
    MemoryRegion tc49_nvm_ram;
    uint8_t *tc49_pfrwb_data;
    MemoryRegion tc49_dmu;
    uint32_t tc49_dmu_regs[0x400];
    MemoryRegion tc49_nvm_log;
    MemoryRegion tc49_cpucs;
    MemoryRegion tc49_hsm_ram;
    uint8_t *tc49_nvm_data;
    uint32_t tc49_nvm_logged;
    /* Local bring-up instrumentation for the TC49xN NVM/DMU windows.  The
     * counters are always maintained; the periodic sampler they feed is only
     * armed when the TC49_DIAG environment variable is set. */
    uint64_t tc49_diag_nvm_reads;
    uint64_t tc49_diag_nvm_writes;
    uint64_t tc49_diag_dmu_reads;
    uint64_t tc49_diag_dmu_writes;
    uint64_t tc49_diag_pfrwb_reads;
    uint64_t tc49_diag_pfrwb_writes;
    uint64_t tc49_diag_sparse_reads;
    uint64_t tc49_diag_sparse_writes;
    GHashTable *tc49_sparse_accesses; /* Diagnostic only; not guest state. */
    uint64_t tc49_sparse_accesses_overflow;
    hwaddr tc49_diag_nvm_last;
    MemoryRegion tc49_sparse;
    QEMUTimer *tc49_diag_timer;
    bool tc49_diag_timer_armed;
    QEMUTimer *tc49_hsm_timer;
    uint32_t tc49_hsm_ports[10];
    uint32_t tc49_hsm_port_count[10];
    uint32_t tc49_pms_scr_con0;
    uint32_t tc49_pms_scr_con1;
    uint32_t tc49_pms_scr_stat;
    TC4xLmuConfigState lmu_cfg[6];
    TC4xHsphyState hsphy;
    TC4xLethState leth1;
    TC4xAdcState adc;
    TC4xNvmrState nvmr[15];
    TC4xEgtmState egtm;
    TC4xI2cState i2c[3];
    TC4xGethState geth;
    TC4xCanState native_can[TC4DX_MAX_MCAN];
    TC4xSmmState smm;
    TC4xVmtState vmt[7];
    TC4xDmaState native_dma[2];
    TC4xQspiState qspi[8];
    bool e52141;
    TC4xPortState native_port[TC4DX_MAX_PORTS];
    uint8_t num_ports;
    TC4xSentState sent[2];
    TC4xWtuState wtu;
    bool watchdog_boot_firmware;
    TC4xScuTrapState scu_trap;
    TC4xSmuState smu;

    TC4xIRState ir;
    TC4xClockState clock;
    TriCoreASCLINState asclin[TC4DX_MAX_ASCLIN];
    TriCoreMCANState mcan[TC4DX_MAX_MCAN];
    TriCoreETHState eth;
    TriCoreETHState leth;
    TriCoreERAYState eray[2];
    TriCoreDMAState dma;
    TC4xKitPortState port;
    TriCoreICIState ici;
    TriCoreGateState gate;
    CanBusState *canbus;
    CanBusState *node_canbus[20];
    TC4xDreState dre;

    Clock *fosc;
} TC4DXSoCState;

typedef struct TC4DXSoCClass {
    DeviceClass parent_class;

    const char *name;
    const char *cpu_type;
    const MemmapEntry *memmap;
    uint32_t num_cpus;
    bool tc4z;
    bool tc49;
} TC4DXSoCClass;

#endif
