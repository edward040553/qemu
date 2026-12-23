/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_QSPI_H
#define HW_TRICORE_TC4X_QSPI_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "hw/ssi/ssi.h"
#include "qemu/timer.h"

#define TYPE_TC4X_QSPI "tc4x-qspi"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xQspiState, TC4X_QSPI)

struct TC4xQspiState {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    Clock *fspb, *fqspi;
    QEMUTimer *timer;
    QEMUBH *short_bh;
    SSIBus *bus;
    char *bus_name;
    qemu_irq irq[5], cs[16];
    uint32_t regs[0x200 / 4];
    uint32_t tx[8], rx[8], word, word_bacon;
    uint32_t long_remaining;
    bool tx_config[8];
    bool irq_level[5]; /* Legacy migration field; event pins stay low. */
    uint8_t tx_head, tx_count, rx_head, rx_count;
    uint8_t operation, active_cs, soft_reset;
    uint8_t word_bits;
    bool block_active;
    uint32_t mix_bacon;
    uint8_t mix_remaining;
    bool mix_valid;
    bool word_move_counter;
    bool trigger_pending, trigger_level[2];
    bool busy, frame_active;
    uint8_t reset_group_pending, reset_group_level;
    /* Whole cycles remaining and elapsed subcycle time (2^-32 ns). */
    uint64_t clock_remaining, clock_fraction, clock_period;
    int64_t clock_epoch;
    uint8_t clock_operation;
    bool syncing;
    bool local_io;
    uint32_t status_snapshot;
    int64_t sync_time, deadline;
};
#endif
