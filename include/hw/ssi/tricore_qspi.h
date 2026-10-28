/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef HW_SSI_TRICORE_QSPI_H
#define HW_SSI_TRICORE_QSPI_H
#include "hw/core/sysbus.h"
#include "hw/core/clock.h"
#include "hw/ssi/ssi.h"
#include "qemu/timer.h"

#define TYPE_TRICORE_QSPI "tricore-qspi"
OBJECT_DECLARE_SIMPLE_TYPE(TriCoreQSPIState, TRICORE_QSPI)

/* This bus shifts one bit per SSI transfer, MSB/LSB ordering at the master.
 * Attach bit-serial peripherals, not ordinary byte-wide SSI devices directly.
 */
struct TriCoreQSPIState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    SSIBus *bus;
    Clock *fper;
    QEMUTimer *timer;
    qemu_irq cs[16];
    qemu_irq irq[5]; /* TX, RX, ERR, PT, U */
    uint32_t regs[64];
    uint32_t tx[4];
    bool tx_config[4];
    uint32_t rx[4];
    unsigned tx_head, tx_count, rx_head, rx_count;
    uint32_t pending, pending_bacon, pending_econ;
    bool busy, selected, mix_config;
    unsigned selected_cs;
};
#endif
