/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_STM_H
#define HW_TRICORE_TC4X_STM_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"
#include "qemu/seqlock.h"
#include "qemu/thread.h"

#define TYPE_TC4X_STM "tc4x-stm"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xStmState, TC4X_STM)

struct TC4xStmState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    Clock *fstm;
    CPUState *owner_cpu;
    QEMUTimer *timer;
    QEMUBH *irq_bh;
    qemu_irq irq[2];
    qemu_irq reset_out;
    uint32_t clc;
    uint32_t cmp[2];
    uint32_t cmcon;
    uint32_t icr;
    uint32_t isr;
    uint64_t base_counter;
    int64_t epoch;
    int64_t due[2];
    bool application_reset;
    bool reset_enabled;
    uint32_t ocs;
    uint64_t fraction;
    bool debug_enabled;
    bool suspend_request;
    bool debug_retention;
    /* Derived read snapshot: never migrated and never authoritative. */
    bool fast_read_enabled;
    bool fast_read_defer_irq;
    bool fast_cmp_enabled;
    bool fast_write_enabled;
    bool clock_changing;
    bool snapshot_write_held;
    QemuRecMutex state_lock;
    bool global_time_sync_enabled;
    QemuSeqLock read_sequence;
    uint8_t deferred_irq[2];
    struct {
        uint64_t base, fraction, period;
        int64_t epoch, due[2];
        uint32_t clc, running;
        uint32_t cmp[2];
    } read_snapshot;
};

#endif
