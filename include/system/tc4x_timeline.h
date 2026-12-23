/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef SYSTEM_TC4X_TIMELINE_H
#define SYSTEM_TC4X_TIMELINE_H

#include <stdbool.h>
#include <stdint.h>

typedef struct CPUState CPUState;

enum TC4xTimelineKind {
    TC4X_TL_GUEST_ENTER = 1,
    TC4X_TL_GUEST_RETURN,
    TC4X_TL_STM_CMP_WRITE,
    TC4X_TL_STM_DUE,
    TC4X_TL_STM_TICK,
    TC4X_TL_IRQ_REQUEST,
    TC4X_TL_IRQ_ACCEPT,
    TC4X_TL_IRQ_CPU_ENTER,
    TC4X_TL_IRQ_CLEAR,
    TC4X_TL_IRQ_EXIT,
    TC4X_TL_EXCEPTION_ENTER,
    TC4X_TL_EXCEPTION_RETURN,
    TC4X_TL_I2C_BUSSTAT,
    TC4X_TL_I2C_REG_WRITE,
    TC4X_TL_I2C_TICK,
    TC4X_TL_I2C_REQUEST,
    TC4X_TL_I2C_COMPLETE,
    TC4X_TL_GETH_RESET,
    TC4X_TL_PC_SAMPLE,
};

/* Set once by the constructor, before any vCPU starts. Keep disabled probes
 * to a load/branch instead of an out-of-line call on every TB or exception. */
extern bool tc4x_timeline_is_enabled;
extern bool tc4x_timeline_irq_accept_is_enabled;
extern bool tc4x_timeline_pc_sample_is_enabled;
extern bool tc4x_timeline_mmio_probe_is_enabled;

static inline bool tc4x_timeline_enabled(void)
{
    return tc4x_timeline_is_enabled;
}

static inline bool tc4x_timeline_irq_accept_enabled(void)
{
    return tc4x_timeline_irq_accept_is_enabled;
}

static inline bool tc4x_timeline_pc_sample_enabled(void)
{
    return tc4x_timeline_pc_sample_is_enabled;
}

static inline bool tc4x_timeline_mmio_probe_enabled(void)
{
    return tc4x_timeline_mmio_probe_is_enabled;
}
uint32_t tc4x_target_read_u32(CPUState *cpu, uint32_t addr);
void tc4x_timeline_sample_cpu(CPUState *cpu, uint32_t pc);
void tc4x_timeline_record(unsigned kind, unsigned id, int cpu, uint32_t pc,
                          uint64_t a0, uint64_t a1, uint64_t a2,
                          uint64_t a3);

/* Returns a non-zero encoded event for a configured guest PC pair. */
uint32_t tc4x_timeline_pc_event(uint32_t pc);
void tc4x_timeline_record_pc_event(uint32_t event, int cpu, uint32_t pc,
                                   uint32_t a0, uint32_t a1,
                                   uint32_t a2, uint32_t a3);

/* True when the instruction is a RET inside a configured function range. */
bool tc4x_timeline_ret_pc(uint32_t pc);
void tc4x_timeline_record_ret(int cpu, uint32_t pc, uint32_t result,
                              uint32_t watch0, uint32_t watch1,
                              uint32_t watch2);
uint32_t tc4x_timeline_watch_addr(unsigned index);

/* PC-granular MMIO probe, restricted to the configured PMS/ACCEN ranges. */
extern bool tc4x_timeline_mmio_context_enabled;
bool tc4x_timeline_mmio_insn(uint32_t pc);
void tc4x_timeline_mmio_set_pc(CPUState *cpu, uint32_t pc);
bool tc4x_timeline_mmio_active(CPUState *cpu);
bool tc4x_timeline_mmio_begin(CPUState *cpu, uint64_t addr, uint64_t value,
                              unsigned size, bool is_write);
void tc4x_timeline_mmio_prepare_start(CPUState *cpu);
void tc4x_timeline_mmio_prepare_done(CPUState *cpu);
void tc4x_timeline_mmio_resolve_done(CPUState *cpu, const char *mr_name,
                                     uint64_t mr_offset);
void tc4x_timeline_mmio_lock_start(CPUState *cpu);
void tc4x_timeline_mmio_lock_done(CPUState *cpu);
void tc4x_timeline_mmio_callback_start(CPUState *cpu);
void tc4x_timeline_mmio_callback_done(CPUState *cpu);
void tc4x_timeline_mmio_end(CPUState *cpu);
void tc4x_timeline_mmio_cancel(CPUState *cpu);
void tc4x_timeline_mmio_note_tb(CPUState *cpu, uint32_t pc,
                                uint32_t insns, bool translated);
void tc4x_timeline_mmio_translation_start(CPUState *cpu);
void tc4x_timeline_mmio_translation_done(CPUState *cpu);
void tc4x_timeline_mmio_note_irq(int cpu, bool accepted);
void tc4x_timeline_mmio_note_exception(CPUState *cpu, bool enter, bool irq);

#endif
