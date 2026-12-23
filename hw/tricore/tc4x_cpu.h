#ifndef TC4X_CPU_H
#define TC4X_CPU_H

#include "qemu/osdep.h"
#include "hw/core/clock.h"
#include "hw/core/sysbus.h"
#include "hw/intc/tc4x_ir.h"
#include "hw/tricore/tc4x_stm.h"
#include "qemu/typedefs.h"
#include "qom/object.h"
#include "system/memory.h"
#include "target/tricore/cpu.h"

#define TYPE_TC4X_CPU "tc4x_cpu"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xCPUState, TC4X_CPU)

typedef struct TC4xCpuMemoryApu {
    uint32_t prot;
    uint32_t regions[16 * 8];
    uint32_t shadow[8];
} TC4xCpuMemoryApu;

typedef struct TC4xCpuMemoryWindow {
    MemoryRegion mmio;
    TC4xCPUState *cpu;
    hwaddr offset;
} TC4xCpuMemoryWindow;

typedef struct TC4xCpuRamWindow {
    MemoryRegion mmio;
    TC4xCPUState *cpu;
    uint32_t base;
    bool dlmu;
} TC4xCpuRamWindow;

struct TC4xCPUState {
    SysBusDevice parent_obj;

    TriCoreCPU *tricore;
    TC4xStmState stm;
    TC4xIRState *ir;
    TC4xCpuMemoryApu memory_apu[2];
    TC4xCpuMemoryWindow memory_config_windows[8];

    MemoryRegion container;
    MemoryRegion local_container;
    MemoryRegion debug_container;
    MemoryRegion debug_memory_alias;
    MemoryRegion board_memory_alias;
    MemoryRegion sfr_stub;
    MemoryRegion dspr;
    MemoryRegion pspr;
    MemoryRegion dlmu;
    MemoryRegion pflash;
    MemoryRegion pflash_alias;
    MemoryRegion dspr_local;
    MemoryRegion dspr_global_local;
    MemoryRegion pspr_local;
    MemoryRegion pspr_global_mirror[7];
    MemoryRegion pspr_local_mirror[7];
    bool native_pspr_alias;
    MemoryRegion dlmu_uncached;
    TC4xCpuRamWindow dlmu_window[2];
    AddressSpace dlmu_internal_as;
    bool dlmu_internal_as_initialized;
    bool native_dlmu;
    TC4xCpuRamWindow dspr_window;
    AddressSpace dspr_internal_as;
    bool dspr_internal_as_initialized;
    bool native_dspr;

    Clock *fcpu;
    Clock *fstm;

    uint8_t id;
    uint32_t dpsr_size;
    uint32_t dlmu_size;
    uint32_t pflash_size;
    uint32_t pflash_offset;
    uint32_t reset_pc;
    uint32_t boot_pc;
    uint32_t bootcon;
    uint32_t krst0;
    uint32_t krst1;
    uint8_t migration_running;
    QEMUTimer *kernel_reset_timer;
    QEMUTimer *secondary_start_timer;
    uint64_t kernel_reset_generation;
    uint8_t kernel_reset_cause;
    bool kernel_reset_queued;
    bool kernel_reset_level;
    bool secondary_start_queued;

    char *cpu_type;
    MemoryRegion *board_memory;
    bool start_powered_off;
};

void tc4x_cpu_load_kernel(TC4xCPUState *cpu, const char *kernel_filename,
                          hwaddr mem_base, int mem_size);
void tc4x_cpu_start_core(TC4xCPUState *cpu, hwaddr entry);
void tc4x_cpu_set_reset_hold(TC4xCPUState *cpu, bool level);

bool tc4x_cpu_dlmu_read_check(TC4xCPUState *cpu, uint32_t address,
                              unsigned size, MemTxAttrs attrs, bool report);
bool tc4x_cpu_dspr_read_check(TC4xCPUState *cpu, uint32_t address,
                              unsigned size, MemTxAttrs attrs, bool report);
bool tc4x_cpu_ram_is_window(MemoryRegion *mr);

#endif /* TC4X_CPU_H */
