/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_CAN_H
#define HW_TRICORE_TC4X_CAN_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "net/can_emu.h"
#include "qemu/timer.h"

#define TYPE_TC4X_CAN "tc4x-can"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xCanState, TC4X_CAN)

typedef struct TC4xCanNode {
    TC4xCanState *module;
    CanBusClientState client;
    CanBusClientState internal_client, bridge_external, bridge_internal;
    QEMUTimer *timer;
    QEMUTimer *counter_timer;
    /* 0 idle, 1 pending selection, 2 in-flight frame, 3 intermission. */
    uint8_t tx_stage, tx_slot;
    bool tx_cancelled;
    uint32_t tx_id, tx_info;
    uint8_t tx_data[64];
    uint64_t tx_ticks_left;
    int64_t tx_epoch;
    int64_t counter_epoch;
    uint64_t counter_fraction;
    uint16_t tx_timestamp;
    uint64_t external_fraction;
    uint16_t external_timestamp;
    uint8_t trigger_level[3];
    uint64_t tsu_fraction;
    uint32_t tx_tsu_timestamp;
    uint16_t tx_trigger_count[3];
    uint64_t tx_trigger_fraction[3];
    uint16_t rx_timeout_count;
    uint64_t rx_timeout_fraction;
    uint32_t rx_timeout_pending;
    unsigned index;
    uint8_t rx_get[2], rx_put[2], rx_count[2];
    uint8_t event_get, event_put, event_count, tx_put, tx_get;
} TC4xCanNode;

struct TC4xCanState {
    SysBusDevice parent_obj;
    MemoryRegion mmio, ram, ram_window;
    Clock *fmcan, *fmcanh;
    CanBusState *canbus, *node_bus[4];
    CanBusState *internal_bus, *port_bus[4];
    TC4xCanNode node[4];
    QEMUTimer *reset_timer;
    qemu_irq irq[16];
    bool irq_level[16];
    /* Derived enabled flags; rebuilt from registers after migration. */
    uint64_t irq_pending[4];
    uint32_t regs[0x2000 / 4];
    uint32_t ram_size;
    /* M_CAN core revision reported in CREL (REL/STEP/SUBSTEP/date). */
    uint32_t crel;
    /* TC3xx (TC39x) register profile: the module and per-node add-on
     * windows are plain registers without the TC4x APU/PROT layer. */
    bool tc39x_layout;
    uint32_t diag_id;
    uint8_t reset_op;
    uint8_t reset_group_pending, reset_group_level;
};
#endif
