/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_TRICORE_TC4X_GETH_H
#define HW_TRICORE_TC4X_GETH_H

#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "qemu/timer.h"
#include "net/net.h"

#define TC4X_GETH_CHANNELS 8
#define TC4X_GETH_MAX_FRAME 16384
#define TC4X_GETH_RX_CACHE 16
#define TC4X_GETH_RX_FIFO_BYTES 32768
#define TC4X_GETH_RX_FIFO_PACKETS (TC4X_GETH_RX_FIFO_BYTES / 64)

/* Packet metadata does not consume the emulated MTL data RAM. */
typedef struct TC4xGethRxPacket {
    uint64_t seconds;
    uint32_t fraction;
    uint16_t length;
    uint8_t flags;
} TC4xGethRxPacket;

typedef struct TC4xGethRxFifo {
    uint32_t read, used;
    uint16_t head, count;
    TC4xGethRxPacket packet[TC4X_GETH_RX_FIFO_PACKETS];
    uint8_t data[TC4X_GETH_RX_FIFO_BYTES];
} TC4xGethRxFifo;

typedef struct TC4xGethRxEntry {
    uint32_t address, words[4];
} TC4xGethRxEntry;

typedef struct TC4xGethRxState {
    uint32_t fetch;
    uint8_t head, count;
    TC4xGethRxEntry cache[TC4X_GETH_RX_CACHE];
} TC4xGethRxState;

typedef struct TC4xGethChannel {
    uint32_t tx_len, tx_flags;
    bool tx_active;
    uint8_t tx_packet[TC4X_GETH_MAX_FRAME];
    TC4xGethRxState rx;
} TC4xGethChannel;

#define TYPE_TC4X_GETH "tc4x-geth"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xGethState, TC4X_GETH)

typedef struct TC4xGethMdio {
    TC4xGethState *owner;
    QEMUTimer *timer;
    unsigned port;
    uint32_t frames[2];
    uint16_t status[8], enable[8], received;
    uint8_t frame_count, frame_index, bit, preamble, half_divider;
    bool active, read, input, ack, mdc;
    uint64_t remaining, fraction, period;
    int64_t epoch;
} TC4xGethMdio;

struct TC4xGethState {
    SysBusDevice parent_obj;
    MemoryRegion mmio, ram;
    Clock *fgeth;
    QEMUTimer *reset_timer;
    QEMUTimer *dma_timer;
    QEMUTimer *rx_resume_timer;
    NICConf conf;
    /* Host trace filters only; not emulated registers or migration state. */
    MACAddr rx_trace_dst;
    uint32_t rx_trace_length;
    NICState *nic;
    qemu_irq irq[21];
    bool irq_level[21];
    TC4xGethMdio mdio[2];
    /* Per MAC: MDC, MDIO output, MDIO output enable. */
    qemu_irq mdio_pins[6];
    uint8_t tx_pending, rx_pending;
    bool rx_backpressure;
    uint8_t rx_service_pending;
    TC4xGethRxFifo rx_fifo[TC4X_GETH_CHANNELS];
    TC4xGethChannel channel[TC4X_GETH_CHANNELS];
    uint64_t ts_seconds;
    uint32_t ts_fraction, ts_addend;
    int64_t ts_epoch;
    uint32_t clc, rst[3], macen, protse;
    uint32_t accen[11 * 8];
    uint32_t core[0x10000 / 4];
    /* Derived timer deadline; reconstructed from dma_timer on load. */
    int64_t dma_deadline;
};
#endif
