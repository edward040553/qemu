/*
 * Infineon TC4x LETH (Synopsys DWC XGMAC) minimal model.
 *
 * The customer TC49xN Ethernet stack drives LETH1 through the DWC register
 * map documented in IfxLeth_reg.h: a module header (CLC/ID/RST/PEN/ACCEN),
 * one MAC/MTL port window at +0x10000, the bridge registers at +0x1E000 and
 * the DMA block at +0x1F000.  Only the behaviour needed to bring the driver
 * up is modelled: register read-back, the kernel reset handshake, the MDIO
 * interface with a DP83TC812X style PHY, and the DMA descriptor rings used
 * for transmit and receive.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "net/net.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "system/address-spaces.h"
#include "qom/object.h"
#include "hw/net/tc4x_leth.h"

static NetClientInfo net_tc4x_leth_info;

static ssize_t tc4x_leth_receive(NetClientState *nc, const uint8_t *buf,
                                 size_t size);

/* Module header. */
#define R_CLC        0x00000
#define R_ID         0x00008
#define R_RST_CTRLA  0x0000c
#define R_RST_CTRLB  0x00010
#define R_RST_STAT   0x00014
#define R_PEN        0x00020
#define R_PROTE      0x00024

/* MAC/MTL port window. */
#define P_MAC_INTERRUPT_STATUS 0x100b0
#define P_MAC_MDIO_ADDRESS     0x10200
#define P_MAC_MDIO_DATA        0x10204

/* MAC PTP system time block (IfxLeth_reg.h, LETH1 PORT0 CORE). */
#define P_MAC_TIMESTAMP_CONTROL         0x10b00
#define P_MAC_SYSTEM_TIME_SECONDS       0x10b08
#define P_MAC_SYSTEM_TIME_NANOSECONDS   0x10b0c
#define P_MAC_SYSTEM_TIME_SEC_UPDATE    0x10b10
#define P_MAC_SYSTEM_TIME_NSEC_UPDATE   0x10b14
#define P_MAC_TIMESTAMP_ADDEND          0x10b18
#define P_MAC_SYSTEM_TIME_HIGHER_WORD   0x10b1c

#define TS_CTRL_INIT   (1u << 2)   /* TSINIT  */
#define TS_CTRL_UPDATE (1u << 3)   /* TSUPDT  */

/* DMA block. */
#define D_MODE               0x1f000
#define D_INTERRUPT_STATUS   0x1f008
#define D_CH_BASE            0x1f100
#define D_CH_STRIDE          0x80
#define D_CH_TX_CONTROL      0x04
#define D_CH_RX_CONTROL      0x08
#define D_CH_TXDESC_LIST     0x14
#define D_CH_RXDESC_LIST     0x1c
#define D_CH_TXDESC_TAIL     0x20
#define D_CH_RXDESC_TAIL     0x28
#define D_CH_TXDESC_LEN      0x2c
#define D_CH_CURRENT_APP_TXDESC 0x44
#define D_CH_RXDESC_LEN      0x30
#define D_CH_STATUS          0x60

/* Descriptor bits (see Eth_17_Leth_Utilities.h). */
#define DESC_OWN      (1u << 31)
#define DESC_TDES2_IOC (1u << 31)   /* TDES2 bit31: interrupt on completion */
#define DESC_IOC      (1u << 30)
#define DESC_FD       (1u << 29)
#define DESC_LD       (1u << 28)
#define DESC_BUF1V    (1u << 24)
#define DESC_LEN_MSK  0x7fffu

/* DWC XGMAC channel status bits (IfxLeth_bf.h). */
#define CS_TI   (1u << 0)   /* transmit interrupt */
#define CS_RI   (1u << 6)   /* receive interrupt */
#define CS_NIS  (1u << 15)  /* normal interrupt summary */

/* DWC XGMAC system time: free running, 1 ns granularity. */
static uint64_t tc4x_leth_system_time_ns(TC4xLethState *s)
{
    int64_t elapsed = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->ts_epoch;

    if (elapsed < 0) {
        elapsed = 0;
    }
    return s->ts_base_ns + (uint64_t)elapsed;
}

static uint64_t tc4x_leth_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xLethState *s = opaque;
    uint32_t value;
    bool log = getenv("TC49_DIAG") && s->log_budget > 0;

    switch (offset & ~3u) {
    case R_CLC:
        /* Report the clock as enabled: DISS stays clear. */
        value = s->regs[R_CLC / 4] & ~2u;
        break;
    case R_RST_STAT:
        value = s->rst_stat;
        break;
    case P_MAC_MDIO_ADDRESS:
        value = s->mdio_addr;
        break;
    case P_MAC_MDIO_DATA:
        value = s->mdio_data;
        break;
    case P_MAC_SYSTEM_TIME_SECONDS:
        value = (uint32_t)(tc4x_leth_system_time_ns(s) / 1000000000ull);
        break;
    case P_MAC_SYSTEM_TIME_NANOSECONDS:
        value = (uint32_t)(tc4x_leth_system_time_ns(s) % 1000000000ull);
        break;
    case P_MAC_SYSTEM_TIME_HIGHER_WORD:
        value = (uint32_t)((tc4x_leth_system_time_ns(s) / 1000000000ull)
                           >> 32) & 0xffffu;
        break;
    case P_MAC_INTERRUPT_STATUS:
        value = s->regs[P_MAC_INTERRUPT_STATUS / 4];
        s->regs[P_MAC_INTERRUPT_STATUS / 4] = 0;
        break;
    default:
        if (offset >= TC4X_LETH_REG_SIZE) {
            value = 0;
        } else {
            value = s->regs[offset / 4];
        }
        break;
    }
    if (log) {
        s->log_budget--;
        error_report("tc4x-leth: rd 0x%05x size=%u -> 0x%08x",
                     (unsigned)offset, size, value);
    }
    if (getenv("TC49_DIAG") && value && offset >= 0x10700 &&
        offset < 0x10900) {
        error_report("tc4x-leth: mtl rd 0x%05x -> 0x%08x",
                     (unsigned)offset, value);
    }
    return (uint64_t)value >> (8 * (offset & 3));
}

/* DP83TC812X style PHY: only the identification and the basic status
 * registers matter for the link-up path of the customer driver. */
static uint32_t tc4x_leth_phy_read(uint32_t prtad, uint32_t devad)
{
    switch (devad) {
    case 0x00: /* BMCR: auto negotiation enabled. */
        return 0x1140;
    case 0x01: /* BMSR: link up, auto negotiation complete. */
        return 0x796d;
    case 0x02: /* PHYID1: Texas Instruments. */
        return 0x2000;
    case 0x03:
        /* PHYID2 of the DP83TC812X as the customer EthTrcv driver expects it
         * (EthTrcv_DP83TC812X.c waits for 0xA271 before reporting INITED). */
        return 0xa271;
    case 0x04: /* ANAR */
        return 0x01e1;
    case 0x05: /* ANLPAR */
        return 0xc1e1;
    case 0x0f: /* Extended status */
        return 0x3000;
    default:
        return 0x0000;
    }
}

static void tc4x_leth_write(void *opaque, hwaddr offset, uint64_t raw,
                            unsigned size)
{
    TC4xLethState *s = opaque;
    unsigned shift = 8 * (offset & 3);
    uint32_t lanes = size == 4 ? UINT32_MAX : ((1u << (size * 8)) - 1) << shift;
    uint32_t value = (uint32_t)raw << shift;
    hwaddr reg = offset & ~3u;

    if (reg >= D_CH_BASE && reg < D_CH_BASE + 8 * D_CH_STRIDE &&
        (reg - D_CH_BASE) % D_CH_STRIDE == D_CH_STATUS) {
        /* Channel STATUS is W1C, including subword accesses. */
        s->regs[reg / 4] &= ~value;
        return;
    }

    /* Budget the per-access trace like the read path: the customer driver
     * polls these registers in tight loops and an unbudgeted trace produces
     * hundreds of thousands of lines per run.  The TX descriptor / IRQ traces
     * below stay unbudgeted (rare and load bearing for transmit debugging). */
    if (getenv("TC49_DIAG") && s->log_budget > 0 &&
        (offset >= D_CH_BASE || offset < 0x10300)) {
        s->log_budget--;
        error_report("tc4x-leth: wr 0x%05x size=%u val=0x%08x",
                     (unsigned)offset, size, (uint32_t)raw);
    }

    switch (reg) {
    case R_RST_CTRLA:
        s->regs[reg / 4] = (s->regs[reg / 4] & ~lanes) | (value & lanes);
        if (value & 1u) {
            s->rst_stat |= 1u;
        }
        break;
    case R_RST_CTRLB:
        s->regs[reg / 4] = (s->regs[reg / 4] & ~lanes) | (value & lanes);
        if (value & (1u << 31)) {
            s->rst_stat &= ~1u;
        }
        break;
    case P_MAC_SYSTEM_TIME_SEC_UPDATE:
        s->ts_update_sec = value;
        break;
    case P_MAC_SYSTEM_TIME_NSEC_UPDATE:
        s->ts_update_nsec = value & 0x3fffffffu;
        break;
    case P_MAC_TIMESTAMP_ADDEND:
        s->regs[reg / 4] = value;
        break;
    case P_MAC_TIMESTAMP_CONTROL:
        s->regs[reg / 4] = value;
        if (value & TS_CTRL_INIT) {
            s->ts_base_ns = (uint64_t)s->ts_update_sec * 1000000000ull +
                            s->ts_update_nsec;
            s->ts_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        } else if (value & TS_CTRL_UPDATE) {
            s->ts_base_ns = tc4x_leth_system_time_ns(s) +
                            (uint64_t)s->ts_update_sec * 1000000000ull +
                            s->ts_update_nsec;
            s->ts_epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        }
        break;
    case P_MAC_MDIO_ADDRESS:
        s->mdio_addr = (s->mdio_addr & ~lanes) | (value & lanes);
        if (s->mdio_addr & 1u) {
            /* The frame is executed immediately: clear the busy bit and
             * return the addressed PHY register. */
            uint32_t prtad = (s->mdio_addr >> 21) & 0x1f;
            uint32_t devad = (s->mdio_addr >> 16) & 0x1f;

            s->mdio_addr &= ~1u;
            s->mdio_data = tc4x_leth_phy_read(prtad, devad);
        }
        break;
    case D_MODE:
        /* Software reset is self clearing. */
        s->regs[reg / 4] = ((s->regs[reg / 4] & ~lanes) | (value & lanes))
                           & ~1u;
        break;
    default:
        if (offset < TC4X_LETH_REG_SIZE) {
            s->regs[reg / 4] = (s->regs[reg / 4] & ~lanes) | (value & lanes);
            if (reg >= D_CH_BASE && reg < D_CH_BASE + 8 * D_CH_STRIDE &&
                (reg - D_CH_BASE) % D_CH_STRIDE == D_CH_TXDESC_LIST) {
                unsigned channel = (reg - D_CH_BASE) / D_CH_STRIDE;

                s->tx_head[channel] = 0;
                s->regs[(D_CH_BASE + channel * D_CH_STRIDE +
                         D_CH_CURRENT_APP_TXDESC) / 4] = s->regs[reg / 4];
            }
        }
        break;
    }
}

static const MemoryRegionOps tc4x_leth_ops = {
    .read = tc4x_leth_read,
    .write = tc4x_leth_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

#define TC4X_LETH_LMU_BASE  0x90400000u
#define TC4X_LETH_LMU_SIZE  0x00500000u

/* The customer keeps the descriptor rings and buffers in LMU.  Bus
 * accesses issued by a device carry no SRI requester id, so the SoC LMU
 * protection would drop them; the window is reached through its backing
 * RAM instead. */
static bool tc4x_leth_lmu_offset(uint32_t address, unsigned size,
                                 uint32_t *offset)
{
    uint32_t base = address & ~0x20000000u;

    if (base < TC4X_LETH_LMU_BASE ||
        (uint64_t)base + size > TC4X_LETH_LMU_BASE + TC4X_LETH_LMU_SIZE) {
        return false;
    }
    *offset = base - TC4X_LETH_LMU_BASE;
    return true;
}

static void tc4x_leth_dma_read(TC4xLethState *s, uint32_t address, void *buf,
                               unsigned size)
{
    uint32_t offset;

    if (s->lmu != NULL && tc4x_leth_lmu_offset(address, size, &offset)) {
        memcpy(buf, memory_region_get_ram_ptr(s->lmu) + offset, size);
        return;
    }
    if (address_space_read(s->as, address, MEMTXATTRS_UNSPECIFIED, buf,
                           size) != MEMTX_OK) {
        memset(buf, 0, size);
    }
}

static void tc4x_leth_dma_write(TC4xLethState *s, uint32_t address,
                                const void *buf, unsigned size)
{
    uint32_t offset;

    if (s->lmu != NULL && tc4x_leth_lmu_offset(address, size, &offset)) {
        address_space_write(s->lmu_as, offset, MEMTXATTRS_UNSPECIFIED,
                            buf, size);
        return;
    }
    address_space_write(s->as, address, MEMTXATTRS_UNSPECIFIED, buf, size);
}

static uint32_t tc4x_leth_ch_reg(TC4xLethState *s, unsigned channel,
                                 unsigned offset)
{
    return s->regs[(D_CH_BASE + channel * D_CH_STRIDE + offset) / 4];
}

static void tc4x_leth_tx_poll(TC4xLethState *s)
{
    for (unsigned channel = 0; channel < 8; channel++) {
        uint32_t base = tc4x_leth_ch_reg(s, channel, D_CH_TXDESC_LIST);
        uint32_t tail = tc4x_leth_ch_reg(s, channel, D_CH_TXDESC_TAIL);
        uint32_t length = tc4x_leth_ch_reg(s, channel, D_CH_TXDESC_LEN);
        /* The customer driver programs TxTotalBuffersAvailable - 1 here
         * (Eth_17_Leth_TxDma.c: TXDESC_RING_LENGTH), i.e. the register holds
         * the ring size minus one, so the descriptor count is length + 1. */
        uint32_t count = (length & 0x3ff) + 1;

        if (!base || !(tc4x_leth_ch_reg(s, channel, D_CH_TX_CONTROL) & 1)) {
            continue;
        }
        s->tx_head[channel] %= count;
        /* CURRENT_APP_TXDESC mirrors the descriptor the DMA will process
         * next; the driver uses it for its "ring full" / deadlock guard. */
        s->regs[(D_CH_BASE + channel * D_CH_STRIDE +
                 D_CH_CURRENT_APP_TXDESC) / 4] =
            base + s->tx_head[channel] * 16;
        for (unsigned visited = 0; visited < count; visited++) {
            uint32_t desc = base + s->tx_head[channel] * 16;
            uint32_t words[4];

            /* MCAL publishes the next descriptor as the exclusive tail.
             * OWN can be set before the tail write finishes publication. */
            if (desc == tail) {
                break;
            }
            tc4x_leth_dma_read(s, desc, words, sizeof(words));
            if (!(words[3] & DESC_OWN)) {
                break;
            }
            if (getenv("TC49_DIAG")) {
                error_report("tc4x-leth: tx desc ch%u own buf=%08x "
                             "len=%u tdes3=%08x", channel, words[0],
                             words[2] & DESC_LEN_MSK, words[3]);
            }
            if (words[3] & (DESC_FD | DESC_LD)) {
                uint32_t len = words[2] & DESC_LEN_MSK;

                if (len >= 14 && len <= 2048) {
                    g_autofree uint8_t *frame = g_malloc(len);

                    tc4x_leth_dma_read(s, words[0], frame, len);
                    qemu_send_packet(qemu_get_queue(s->nic), frame, len);
                    s->frames_tx++;
                }
                /* Hand the descriptor back to the driver without errors. */
                words[3] &= ~DESC_OWN;
                tc4x_leth_dma_write(s, desc, words, sizeof(words));
                /* TDES2 bit 31 is the driver's interrupt-on-completion bit
                 * (see Eth_17_Leth_TxDma.c: ETH_17_LETH_TX_DESC_IOC_OFF). */
                if (words[2] & DESC_TDES2_IOC) {
                    s->regs[(D_CH_BASE + channel * D_CH_STRIDE +
                             D_CH_STATUS) / 4] |= CS_TI | CS_NIS;
                    qemu_irq_pulse(s->irq_tx[channel]);
                    if (getenv("TC49_DIAG")) {
                        error_report("tc4x-leth: tx irq ch%u desc=%08x",
                                     channel, desc);
                    }
                }
            }
            s->tx_head[channel] = (s->tx_head[channel] + 1) % count;
            s->regs[(D_CH_BASE + channel * D_CH_STRIDE +
                     D_CH_CURRENT_APP_TXDESC) / 4] =
                base + s->tx_head[channel] * 16;
        }
    }
}

static void tc4x_leth_poll(void *opaque)
{
    TC4xLethState *s = opaque;

    tc4x_leth_tx_poll(s);
    if (s->nic != NULL) {
        NetClientState *nc = qemu_get_queue(s->nic);

        /* The guest reprograms the RX ring at runtime; re-enable
         * delivery so the peer keeps feeding frames. */
        if (nc->receive_disabled) {
            nc->receive_disabled = 0;
        }
        qemu_flush_queued_packets(nc);
    }
    if (getenv("TC49_DIAG") && s->tick_log < 3 && s->nic != NULL) {
        NetClientState *nc = qemu_get_queue(s->nic);

        error_report("tc4x-leth: nic %s peer=%s recv_disabled=%d "
                     "link_down=%d filters=%d", nc->name,
                     nc->peer ? nc->peer->name : "none",
                     nc->receive_disabled, nc->link_down,
                     !QTAILQ_EMPTY(&nc->filters));
    }
    if (getenv("TC49_DIAG") && s->tick_log < 5) {
        s->tick_log++;
        error_report("tc4x-leth: poll tick %u (tx=%llu rx=%llu)",
                     s->tick_log,
                     (unsigned long long)s->frames_tx,
                     (unsigned long long)s->frames_rx);
    }
    if (getenv("TC49_RX_TEST") && s->nic != NULL) {
        static const uint8_t probe[] = {
            0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0x00,
            0x00, 0x00, 0x00, 0x64, 0x81, 0x00, 0x00, 0x50,
            0x08, 0x06, 0x00, 0x01, 0x08, 0x00, 0x06, 0x04,
            0x00, 0x01, 0x02, 0x00, 0x00, 0x00, 0x00, 0x64,
            0xac, 0x14, 0x50, 0x64, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0xac, 0x14, 0x50, 0x20, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        };

        tc4x_leth_receive(qemu_get_queue(s->nic), probe,
                          sizeof(probe));
    }
    if (getenv("TC49_DIAG") && s->status_budget > 0) {
        s->status_budget--;
        error_report("tc4x-leth: status tx=%llu rx=%llu "
                     "txctl=%08x rxctl=%08x base=%08x tail=%08x",
                     (unsigned long long)s->frames_tx,
                     (unsigned long long)s->frames_rx,
                     tc4x_leth_ch_reg(s, 0, D_CH_TX_CONTROL),
                     tc4x_leth_ch_reg(s, 0, D_CH_RX_CONTROL),
                     tc4x_leth_ch_reg(s, 0, D_CH_TXDESC_LIST),
                     tc4x_leth_ch_reg(s, 0, D_CH_TXDESC_TAIL));
    }
    timer_mod(s->poll_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
}

static ssize_t tc4x_leth_receive(NetClientState *nc, const uint8_t *buf,
                                 size_t size)
{
    TC4xLethState *s = qemu_get_nic_opaque(nc);
    bool delivered = false;

    if (s->rx_log < 20) {
        s->rx_log++;
        error_report("tc4x-leth: receive entered len=%u (#%u)",
                     (unsigned)size, s->rx_log);
    }

    for (unsigned channel = 0; channel < 8; channel++) {
        uint32_t base = tc4x_leth_ch_reg(s, channel, D_CH_RXDESC_LIST);
        uint32_t count = (tc4x_leth_ch_reg(s, channel, D_CH_RXDESC_LEN)
                          & 0x3ff) + 1;
        unsigned armed = 0;

        if (!base || !(tc4x_leth_ch_reg(s, channel, D_CH_RX_CONTROL) & 1)) {
            continue;
        }
        for (unsigned index = 0; index < count; index++) {
            uint32_t desc = base + index * 16;
            uint32_t words[4];

            tc4x_leth_dma_read(s, desc, words, sizeof(words));
            if (!(words[3] & DESC_OWN) || !(words[3] & DESC_BUF1V)) {
                continue;
            }
            armed++;
            if (size > 2048) {
                break;
            }
            tc4x_leth_dma_write(s, words[0], buf, size);
            if (getenv("TC49_DIAG")) {
                error_report("tc4x-leth: rx fill ch%u idx%u buf=%08x len=%u "
                             "rdes3=%08x", channel, index, words[0],
                             (unsigned)size, words[3]);
            }
            words[2] = 0;
            words[3] = (words[3] & ~(DESC_OWN | DESC_LEN_MSK)) |
                       (uint32_t)size | DESC_FD | DESC_LD | DESC_BUF1V;
            tc4x_leth_dma_write(s, desc, words, sizeof(words));
            if (words[3] & DESC_IOC) {
                s->regs[(D_CH_BASE + channel * D_CH_STRIDE +
                         D_CH_STATUS) / 4] |= CS_RI | CS_NIS;
                qemu_irq_pulse(s->irq_rx[channel]);
                if (getenv("TC49_DIAG")) {
                    error_report("tc4x-leth: rx irq ch%u status=%08x",
                                 channel,
                                 s->regs[(D_CH_BASE + channel * D_CH_STRIDE +
                                          D_CH_STATUS) / 4]);
                }
            }
            s->frames_rx++;
            delivered = true;
            break;
        }
    }
    if (getenv("TC49_DIAG")) {
        error_report("tc4x-leth: rx %u bytes delivered=%d",
                     (unsigned)size, delivered);
    }
    return size;
}

static void tc4x_leth_reset(DeviceState *dev)
{
    TC4xLethState *s = TC4X_LETH(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->rst_stat = 0;
    s->mdio_addr = 0;
    s->mdio_data = 0;
    memset(s->tx_head, 0, sizeof(s->tx_head));
}

static void tc4x_leth_fill_client_info(void)
{
    net_tc4x_leth_info.type = NET_CLIENT_DRIVER_NIC;
    net_tc4x_leth_info.size = sizeof(NICState);
    net_tc4x_leth_info.receive = tc4x_leth_receive;
}

static void tc4x_leth_realize(DeviceState *dev, Error **errp)
{
    TC4xLethState *s = TC4X_LETH(dev);

    tc4x_leth_fill_client_info();
    s->log_budget = getenv("TC49_DIAG") ? 400 : 0;
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&net_tc4x_leth_info, &s->conf,
                          object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
    memory_region_init_io(&s->mmio, OBJECT(dev), &tc4x_leth_ops, s,
                          TYPE_TC4X_LETH, TC4X_LETH_REG_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mmio);
    for (unsigned n = 0; n < 8; n++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq_tx[n]);
    }
    for (unsigned n = 0; n < 8; n++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq_rx[n]);
    }
}

static const Property tc4x_leth_props[] = {
    DEFINE_NIC_PROPERTIES(TC4xLethState, conf),
};

static void tc4x_leth_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = tc4x_leth_realize;
    device_class_set_legacy_reset(dc, tc4x_leth_reset);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
    device_class_set_props(dc, tc4x_leth_props);
}

static const TypeInfo tc4x_leth_info = {
    .name = TYPE_TC4X_LETH,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xLethState),
    .class_init = tc4x_leth_class_init,
};

void tc4x_leth_set_address_space(TC4xLethState *s, AddressSpace *as,
                                    MemoryRegion *lmu, AddressSpace *lmu_as)
{
    s->as = as;
    s->lmu = lmu;
    s->lmu_as = lmu_as;
    if (s->poll_timer == NULL) {
        s->poll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, tc4x_leth_poll, s);
    }
    timer_mod(s->poll_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    if (getenv("TC49_DIAG")) {
        error_report("tc4x-leth: poll timer armed "
                     "(as=%p lmu=%p)", (void *)as,
                     (void *)lmu);
    }
}

static void tc4x_leth_register_types(void)
{
    type_register_static(&tc4x_leth_info);
}

type_init(tc4x_leth_register_types)
