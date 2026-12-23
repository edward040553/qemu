/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_DMA_H
#define HW_TRICORE_TC4X_DMA_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "hw/intc/tc4x_ir.h"
#include "qemu/timer.h"
#include "qemu/thread.h"

#define TYPE_TC4X_DMA "tc4x-dma"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xDmaState, TC4X_DMA)

struct TC4xDmaState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    /* Derived, never migrated. Slow lock order is BQL then local_mutex. */
    QemuRecMutex local_mutex;
    unsigned local_depth;
    bool local_ready, local_clock_changing;
    Clock *fclock, *fstm;
    int64_t time_epoch;
    uint64_t time_fraction;
    QEMUTimer *timer;
    /* Latched channels and completion deadlines for the two move engines. */
    uint16_t me_channel[2];
    int64_t me_deadline[2], control_deadline;
    bool dispatching, engines_loaded;
    /* Transient due-event processing context, empty at migration boundaries. */
    bool syncing;
    int64_t sync_time;
    bool phase_active[3], phases_loaded;
    uint64_t phase_remaining[3], phase_fraction[3], phase_period[3];
    int64_t phase_epoch[3];
    TC4xIRState *ir;
    uint8_t tos;
    uint8_t tag_base;
    bool icu_pending;
    uint32_t trl_irq[16];
    qemu_irq irq[145];
    qemu_irq lockstep_alarm, suspend_ack;
    uint16_t channels;
    uint32_t regs[0x4000 / 4];
    bool pending[128], irq_level[145];
    bool switch_pending[128], buffer_full[128];
    /* Older migration streams modeled channel events as sticky pin levels. */
    bool channel_irq[128];
    bool application_reset;
    /* SMM selects Debug-domain retention for an OEN-enabled warm reset. */
    bool debug_retention;
    /* External request levels survive module reset; EDIS masks both. */
    bool sleep_request, shutdown_request;
    bool channel_suspend_request;
    /* External OCDS enable; active TCS views reside in the register array. */
    bool me_ocds_enabled, me_debug_loaded;
    /* Timestamp OCDS inputs; move-engine debug/suspend is independent. */
    bool time_ocds_enabled, time_suspend_request;
};
#endif
