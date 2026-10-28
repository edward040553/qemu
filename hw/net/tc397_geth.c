/* TC397 DWC_ether_qos MAC, normal descriptor DMA and RTL8211F PHY.
 * Register/descriptor reference: Infineon TC3xx User Manual V2.0, chapter 44.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "migration/vmstate.h"
#include "net/net.h"
#include "net/checksum.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "system/dma.h"
#include <zlib.h>

#define TYPE_TC397_GETH "tc397-geth"
OBJECT_DECLARE_SIMPLE_TYPE(TC397GethState, TC397_GETH)
#define CHANNELS 4
#define MAX_FRAME 9216
#define OWN (1u << 31)
#define FD (1u << 29)
#define LD (1u << 28)
#define CTXT (1u << 30)
#define TI (1u << 0)
#define TBU (1u << 2)
#define RI (1u << 6)
#define RBU (1u << 7)
#define FBE (1u << 12)
#define CDE (1u << 13)
#define AIS (1u << 14)
#define NIS (1u << 15)
#define REG(s, off) ((s)->regs[(off) / 4])
#define CH(s, n, off) REG(s, 0x1100 + (n) * 0x80 + (off))

struct TC397GethState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    NICConf conf;
    NICState *nic;
    qemu_irq irq[10];
    uint32_t regs[0x3000 / 4];
    uint32_t tx_index[CHANNELS], rx_index[CHANNELS];
    uint8_t tx_data[CHANNELS][MAX_FRAME];
    unsigned tx_length[CHANNELS];
    uint32_t tx_control[CHANNELS];
    bool tx_busy;
    bool tx_active[CHANNELS];
    bool dma_fault[CHANNELS];
    uint16_t phy[32];
    uint16_t phy_page;
    uint16_t phy_delay[32], phy_led[32];
    uint8_t phy_addr;
    bool phy_link_latched_low;
    uint64_t ptp_seconds;
    uint32_t ptp_nanoseconds;
    int64_t ptp_last_ns;
};

/* Functional timestamp clock. PLL/addend frequency discipline is not modeled. */
static void geth_ptp_sync(TC397GethState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if ((REG(s, 0xb00) & 1) && now > s->ptp_last_ns) {
        uint64_t ns = s->ptp_nanoseconds + (uint64_t)(now - s->ptp_last_ns);
        s->ptp_seconds = (s->ptp_seconds + ns / NANOSECONDS_PER_SECOND) &
                        0xffffffffffffULL;
        s->ptp_nanoseconds = ns % NANOSECONDS_PER_SECOND;
    }
    s->ptp_last_ns = now;
    REG(s, 0xb08) = s->ptp_seconds;
    REG(s, 0xb1c) = s->ptp_seconds >> 32;
    REG(s, 0xb0c) = (REG(s, 0xb00) & (1u << 9)) ? s->ptp_nanoseconds :
                   ((uint64_t)s->ptp_nanoseconds << 31) / NANOSECONDS_PER_SECOND;
}

static bool geth_link(TC397GethState *s)
{
    return !qemu_get_queue(s->nic)->link_down && !(s->phy[0] & 0x0c00);
}

static void geth_irq(TC397GethState *s)
{
    unsigned i;
    uint32_t summary = 0;
    for (i = 0; i < CHANNELS; i++) {
        uint32_t status = CH(s, i, 0x60), enable = CH(s, i, 0x34);
        bool tx = status & enable & TI;
        bool rx = status & enable & RI;
        bool abnormal = (status & enable & (TBU | RBU | FBE | CDE)) &&
                         (enable & AIS);
        /* Infineon exposes separate TX/RX completion requests. */
        qemu_set_irq(s->irq[i + 2], tx);
        qemu_set_irq(s->irq[i + 6], rx);
        if (tx || rx || abnormal) {
            summary |= 1u << i;
        }
    }
    qemu_set_irq(s->irq[1], 0); /* MTL FIFO timing not modeled. */
    REG(s, 0x1008) = summary;
    qemu_set_irq(s->irq[0], !!(REG(s, 0xb0) & REG(s, 0xb4)));
}

static void geth_status(TC397GethState *s, unsigned n, uint32_t flags)
{
    CH(s, n, 0x60) |= flags;
    if (flags & FBE) {
        s->dma_fault[n] = true;
    }
    if (flags & (TI | RI)) {
        CH(s, n, 0x60) |= NIS;
    }
    if (flags & (TBU | RBU | FBE | CDE)) {
        CH(s, n, 0x60) |= AIS;
    }
    geth_irq(s);
}

static uint32_t geth_desc_address(TC397GethState *s, unsigned n, bool tx)
{
    unsigned skip = (CH(s, n, 0) >> 18) & 7;
    return CH(s, n, tx ? 0x14 : 0x1c) +
           (tx ? s->tx_index[n] : s->rx_index[n]) * (16 + skip * 4);
}

static void geth_advance(TC397GethState *s, unsigned n, bool tx)
{
    uint32_t *index = tx ? &s->tx_index[n] : &s->rx_index[n];
    unsigned count = (CH(s, n, tx ? 0x2c : 0x30) & 0x3ff) + 1;
    *index = (*index + 1) % count;
    CH(s, n, tx ? 0x44 : 0x4c) = geth_desc_address(s, n, tx);
}

static bool geth_read_desc(TC397GethState *s, unsigned n, uint32_t addr,
                           uint32_t d[4])
{
    uint8_t raw[16];
    unsigned i;
    if (dma_memory_read(&address_space_memory, addr, raw, sizeof(raw),
                         MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        geth_status(s, n, FBE);
        return false;
    }
    for (i = 0; i < 4; i++) {
        d[i] = ldl_le_p(raw + i * 4);
    }
    return true;
}

static bool geth_write_desc(TC397GethState *s, unsigned n, uint32_t addr,
                            const uint32_t d[4])
{
    uint8_t raw[16];
    unsigned i;
    for (i = 0; i < 4; i++) {
        stl_le_p(raw + i * 4, d[i]);
    }
    if (dma_memory_write(&address_space_memory, addr, raw, sizeof(raw),
                          MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
        geth_status(s, n, FBE);
        return false;
    }
    return true;
}

static bool geth_rx_enabled(TC397GethState *s, unsigned n)
{
    return !s->dma_fault[n] && !(REG(s, 0x2000) & 2) && geth_link(s) &&
           (REG(s, 0) & 1) && (CH(s, n, 8) & 1);
}

static bool geth_accept(TC397GethState *s, const uint8_t *buf, size_t len)
{
    unsigned i;
    uint32_t f = REG(s, 8);
    bool match = false;
    if (len < 14) {
        return false;
    }
    if (f & ((1u << 31) | 1)) {
        return true;
    }
    if (!memcmp(buf, "\xff\xff\xff\xff\xff\xff", 6)) {
        return !(f & (1u << 5));
    }
    if ((buf[0] & 1) && (f & (1u << 4))) {
        return true;
    }
    for (i = 0; i < 16; i++) {
        uint8_t mac[6];
        uint32_t hi = REG(s, 0x300 + i * 8);
        if (i && !(hi & OWN)) {
            continue;
        }
        stl_le_p(mac, REG(s, 0x304 + i * 8));
        stw_le_p(mac + 4, hi);
        if (!memcmp(buf, mac, sizeof(mac))) {
            match = true;
            break;
        }
    }
    return (f & (1u << 3)) ? !match : match;
}

static ssize_t geth_receive(NetClientState *nc, const uint8_t *buf, size_t size)
{
    TC397GethState *s = qemu_get_nic_opaque(nc);
    uint8_t packet[MAX_FRAME + 4];
    uint32_t addresses[1024], descriptors[1024][4];
    unsigned n = REG(s, 0xc30) & 3; /* Queue 0's statically mapped channel. */
    unsigned capacity = (CH(s, n, 8) >> 1) & 0x3ffc;
    unsigned remaining, offset = 0, used = 0, count;
    unsigned saved_index = s->rx_index[n];
    bool strip = REG(s, 0) & ((1u << 20) | (1u << 21));
    if (!geth_rx_enabled(s, n)) {
        return 0;
    }
    if (!geth_accept(s, buf, size) || size > MAX_FRAME) {
        return size;
    }
    memcpy(packet, buf, size);
    if (!strip) {
        stl_le_p(packet + size, crc32(0, buf, size));
        size += 4;
    }
    remaining = size;
    count = (CH(s, n, 0x30) & 0x3ff) + 1;
    if (!capacity) {
        geth_status(s, n, RBU);
        return 0;
    }
    /* Reserve the whole packet before writing any descriptors. */
    while (remaining && used < count) {
        uint32_t *d = descriptors[used];
        uint32_t address = geth_desc_address(s, n, false);
        if (address == CH(s, n, 0x28) ||
            !geth_read_desc(s, n, address, d) || !(d[3] & OWN) ||
            !(d[3] & (1u << 24))) {
            break;
        }
        addresses[used++] = address;
        remaining -= MIN(remaining, capacity);
        if ((d[3] & (1u << 25)) && remaining) {
            remaining -= MIN(remaining, capacity);
        }
        geth_advance(s, n, false);
    }
    s->rx_index[n] = saved_index;
    CH(s, n, 0x4c) = geth_desc_address(s, n, false);
    if (remaining) {
        geth_status(s, n, RBU);
        return 0;
    }
    for (unsigned i = 0; i < used; i++) {
        uint32_t *d = descriptors[i];
        bool interrupt = d[3] & CTXT;
        unsigned len = MIN((unsigned)size - offset, capacity);
        CH(s, n, 0x5c) = d[0];
        if (dma_memory_write(&address_space_memory, d[0], packet + offset,
                              len, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            geth_status(s, n, FBE);
            return size;
        }
        offset += len;
        if ((d[3] & (1u << 25)) && offset < size) {
            len = MIN((unsigned)size - offset, capacity);
            CH(s, n, 0x5c) = d[2];
            if (dma_memory_write(&address_space_memory, d[2], packet + offset,
                                  len, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                geth_status(s, n, FBE);
                return size;
            }
            offset += len;
        }
        d[3] = (i == 0 ? FD : 0) | (i + 1 == used ? LD | size : 0);
        if (!geth_write_desc(s, n, addresses[i], d)) {
            return size;
        }
        geth_advance(s, n, false);
        if (i + 1 == used && interrupt) {
            geth_status(s, n, RI);
        }
    }
    return strip ? size : size - 4;
}

static bool geth_can_receive(NetClientState *nc)
{
    TC397GethState *s = qemu_get_nic_opaque(nc);
    return geth_rx_enabled(s, REG(s, 0xc30) & 3);
}

static void geth_tx(TC397GethState *s, unsigned n)
{
    unsigned limit = (CH(s, n, 0x2c) & 0x3ff) + 1;
    if (s->tx_busy || s->dma_fault[n] || (REG(s, 0x2000) & 2) ||
        !(REG(s, 0) & 2) || !(CH(s, n, 4) & 1)) {
        return;
    }
    s->tx_busy = true;
    while (limit--) {
        uint32_t d[4], address = geth_desc_address(s, n, true);
        unsigned lengths[2];
        bool error = false;
        if (address == CH(s, n, 0x20)) {
            break;
        }
        if (!geth_read_desc(s, n, address, d)) {
            break;
        }
        if (!(d[3] & OWN)) {
            geth_status(s, n, TBU);
            break;
        }
        if (d[3] & CTXT) {
            qemu_log_mask(LOG_UNIMP, "GETH context/TSO descriptor unsupported\n");
            d[3] &= ~OWN;
            d[3] |= 1u << 23;
            geth_write_desc(s, n, address, d);
            geth_advance(s, n, true);
            geth_status(s, n, CDE);
            continue;
        }
        if (d[3] & FD) {
            s->tx_length[n] = 0;
            s->tx_active[n] = true;
            s->tx_control[n] = d[3];
        }
        if (!s->tx_active[n]) {
            error = true;
            geth_status(s, n, CDE);
        }
        lengths[0] = d[2] & 0x3fff;
        lengths[1] = (d[2] >> 16) & 0x3fff;
        for (unsigned i = 0; i < 2 && !error; i++) {
            if (!lengths[i]) {
                continue;
            }
            CH(s, n, 0x54) = d[i];
            if (lengths[i] > MAX_FRAME - s->tx_length[n] ||
                dma_memory_read(&address_space_memory, d[i],
                    s->tx_data[n] + s->tx_length[n], lengths[i],
                    MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
                geth_status(s, n, FBE);
                error = true;
                break;
            }
            s->tx_length[n] += lengths[i];
        }
        if (d[3] & (1u << 18)) {
            error = true;
            geth_status(s, n, CDE);
            qemu_log_mask(LOG_UNIMP, "GETH TCP segmentation unsupported\n");
        }
        if ((d[3] & LD) && !error) {
            unsigned len = s->tx_length[n];
            uint8_t *data = s->tx_data[n];
            unsigned cic = (s->tx_control[n] >> 16) & 3;
            /* Validate IPv4 header before using QEMU's checksum helper. */
            unsigned ipoff = len >= 18 && lduw_be_p(data + 12) == 0x8100 ? 18 : 14;
            if (cic && len >= ipoff + 20 && (data[ipoff] >> 4) == 4) {
                unsigned ihl = (data[ipoff] & 15) * 4;
                unsigned total = lduw_be_p(data + ipoff + 2);
                if (ihl >= 20 && total >= ihl && len >= ipoff + total) {
                    stw_be_p(data + ipoff + 10, 0);
                    stw_be_p(data + ipoff + 10,
                             net_raw_checksum(data + ipoff, ihl));
                    if (cic >= 2 && !(lduw_be_p(data + ipoff + 6) & 0x3fff)) {
                        unsigned proto = data[ipoff + 9], plen = total - ihl;
                        uint8_t *payload = data + ipoff + ihl;
                        unsigned csumoff = proto == 6 ? 16 : proto == 17 ? 6 : 2;
                        unsigned minimum = proto == 6 ? 20 : proto == 17 ? 8 : 4;
                        if ((proto == 6 || proto == 17 || proto == 1) &&
                            plen >= minimum) {
                            stw_be_p(payload + csumoff, 0);
                            uint16_t csum = proto == 1 ?
                                net_raw_checksum(payload, plen) :
                                net_checksum_tcpudp(plen, proto,
                                    data + ipoff + 12, payload);
                            stw_be_p(payload + csumoff,
                                     proto == 17 && !csum ? 0xffff : csum);
                        }
                    }
                }
            }
            if (len < 60 && ((s->tx_control[n] >> 26) & 3) == 0) {
                memset(data + len, 0, 60 - len);
                len = 60;
            }
            if (geth_link(s)) {
                if (REG(s, 0) & (1u << 12)) {
                    geth_receive(qemu_get_queue(s->nic), data, len);
                } else {
                    qemu_send_packet(qemu_get_queue(s->nic), data, len);
                }
            } else {
                error = true;
            }
        }
        bool interrupt = d[2] & OWN;
        uint32_t flags = d[3] & (FD | LD);
        d[3] = flags | (error ? (1u << 15) | (1u << 10) : 0);
        if (!geth_write_desc(s, n, address, d)) {
            break;
        }
        geth_advance(s, n, true);
        if ((flags & LD) && interrupt) {
            geth_status(s, n, TI);
        }
        if (error || (flags & LD)) {
            s->tx_active[n] = false;
            s->tx_length[n] = 0;
        }
    }
    s->tx_busy = false;
}

static void geth_phy_reset(TC397GethState *s)
{
    memset(s->phy, 0, sizeof(s->phy));
    s->phy[0] = 0x1140;
    s->phy[1] = 0x7949;
    s->phy[2] = 0x001c;
    s->phy[3] = 0xc916;
    s->phy[4] = 0x01e1;
    s->phy[5] = 0xc1e1;
    s->phy[9] = 0x0300;
    s->phy[10] = 0x7800;
    /* PHYCR1.PHYAD_0 Enable: accept MDIO address-zero broadcasts. */
    s->phy[24] = 1u << 13;
    memset(s->phy_delay, 0, sizeof(s->phy_delay));
    memset(s->phy_led, 0, sizeof(s->phy_led));
    s->phy_page = 0;
    s->phy_link_latched_low = !geth_link(s);
}

static uint16_t geth_phy_read(TC397GethState *s, unsigned reg)
{
    bool link = geth_link(s);
    if (reg == 31) {
        return s->phy_page;
    }
    if (reg == 1) {
        uint16_t value = s->phy[1] | (link ? 0x24 : 0);
        if (s->phy_link_latched_low) {
            value &= ~4;
        }
        s->phy_link_latched_low = !link;
        return value;
    }
    if ((s->phy_page == 0 || s->phy_page == 0xa43) && reg == 26) {
        return link ? 0x002c : 0; /* PHYSR: link, full duplex, 1000Mb/s */
    }
    if (s->phy_page == 0xd08 && reg == 17) {
        return s->phy_delay[reg];
    }
    if (s->phy_page == 0xd04 && (reg == 16 || reg == 17)) {
        return s->phy_led[reg];
    }
    if (s->phy_page && s->phy_page != 0xa43) {
        qemu_log_mask(LOG_UNIMP, "RTL8211F page 0x%x read %u\n",
                      s->phy_page, reg);
        return 0;
    }
    return s->phy[reg];
}

static void geth_mdio(TC397GethState *s, uint32_t v)
{
    unsigned addr = (v >> 21) & 31, reg = (v >> 16) & 31;
    unsigned operation = (v >> 2) & 3;
    if (v & 2) {
        qemu_log_mask(LOG_UNIMP, "GETH Clause 45 MDIO unsupported\n");
        REG(s, 0x204) = 0xffff;
    } else if (addr != s->phy_addr &&
               !(addr == 0 && (s->phy[24] & (1u << 13)))) {
        REG(s, 0x204) = 0xffff;
    } else if (operation == 3) {
        REG(s, 0x204) = geth_phy_read(s, reg);
    } else if (operation == 1) {
        uint16_t data = REG(s, 0x204);
        if (reg == 31) {
            s->phy_page = data;
        } else if (reg == 0) {
            if (data & 0x8000) {
                geth_phy_reset(s);
            } else {
                s->phy[0] = data & ~0x8200; /* restart autoneg self clears */
                if (!geth_link(s)) {
                    s->phy_link_latched_low = true;
                }
            }
        } else if (reg != 1 && reg != 2 && reg != 3) {
            if (s->phy_page == 0xd08 && reg == 17) {
                s->phy_delay[reg] = data;
            } else if (s->phy_page == 0xd04 && (reg == 16 || reg == 17)) {
                s->phy_led[reg] = data;
            } else if (!s->phy_page || s->phy_page == 0xa43) {
                s->phy[reg] = data;
            } else {
                qemu_log_mask(LOG_UNIMP, "RTL8211F page 0x%x write %u\n",
                              s->phy_page, reg);
            }
        }
    }
    REG(s, 0x200) = v & ~1u;
    REG(s, 0xb0) |= 1u << 18;
    geth_irq(s);
}

static void geth_link_changed(NetClientState *nc)
{
    TC397GethState *s = qemu_get_nic_opaque(nc);
    if (!geth_link(s)) {
        s->phy_link_latched_low = true;
    }
    REG(s, 0xb0) |= 1u;
    geth_irq(s);
}

static void geth_reset_mac(TC397GethState *s)
{
    uint32_t clc = REG(s, 0x2000), gpctl = REG(s, 0x2008);
    memset(s->regs, 0, sizeof(s->regs));
    s->ptp_seconds = 0;
    s->ptp_nanoseconds = 0;
    s->ptp_last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    memset(s->tx_index, 0, sizeof(s->tx_index));
    memset(s->rx_index, 0, sizeof(s->rx_index));
    memset(s->tx_length, 0, sizeof(s->tx_length));
    memset(s->tx_active, 0, sizeof(s->tx_active));
    memset(s->dma_fault, 0, sizeof(s->dma_fault));
    REG(s, 0x2000) = clc;
    REG(s, 0x2008) = gpctl;
    REG(s, 0x2004) = 0x00c5c000; /* module/revision not silicon certified */
    REG(s, 0x110) = 0x51; /* DWC EQOS register layout */
    REG(s, 0x11c) = 7 | (1u << 5); /* MII/GMII/half-duplex + MDIO */
    REG(s, 0x124) = 3 | (3u << 6) | (3u << 12) | (3u << 18);
    REG(s, 0x300) = 0x80000000 | lduw_le_p(s->conf.macaddr.a + 4);
    REG(s, 0x304) = ldl_le_p(s->conf.macaddr.a);
    REG(s, 0x2030) = UINT32_MAX;
    geth_irq(s);
}

static void geth_reset(DeviceState *dev)
{
    TC397GethState *s = TC397_GETH(dev);
    geth_reset_mac(s);
    REG(s, 0x2000) = 3;
    geth_phy_reset(s);
}

static uint64_t geth_read(void *opaque, hwaddr off, unsigned size)
{
    TC397GethState *s = opaque;
    unsigned shift = (off & 3) * 8;
    off &= ~3;
    if (off >= 0xb00 && off <= 0xb1c) {
        geth_ptp_sync(s);
    }
    uint32_t value = REG(s, off);
    if (off == 0xf8) {
        REG(s, 0xb0) &= ~1u;
        geth_irq(s);
        value = geth_link(s) ? (1u << 19) | (2u << 17) | (1u << 16) : 0;
    }
    if (off == 0xb0) {
        REG(s, off) &= ~(1u << 18);
        geth_irq(s);
    }
    return (value >> shift) & (UINT32_MAX >> ((4 - size) * 8));
}

static bool geth_storage_register(hwaddr off)
{
    if (off >= 0x300 && off < 0x380) {
        return true; /* 16 perfect MAC addresses */
    }
    if (off == 0xb04 || off == 0xb10 || off == 0xb14 || off == 0xb18) {
        return true;
    }
    if (off == 0 || off == 4 || off == 8 || off == 0xa0 || off == 0xa4 ||
        off == 0xc00 || off == 0xc30 || off == 0xb4 || off == 0x204 ||
        off == 0x1004 || off == 0x2008 || off == 0x2030) {
        return true;
    }
    /* Queue configuration: immediate packet transfers, no FIFO timing. */
    if (off >= 0xd00 && off < 0xe00 &&
        ((off & 0x3f) == 0 || (off & 0x3f) == 0x30)) {
        return true;
    }
    return false;
}

static void geth_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    TC397GethState *s = opaque;
    unsigned shift = (off & 3) * 8;
    uint32_t mask = (UINT32_MAX >> ((4 - size) * 8)) << shift;
    uint32_t v = (uint32_t)value << shift;
    off &= ~3;
    if (off >= 0xb00 && off <= 0xb1c) {
        geth_ptp_sync(s);
    }
    /* Byte lanes preserve RW fields; W1C only clears the written lanes. */
    bool w1c = off >= 0x1100 && off < 0x1300 && (off & 0x7f) == 0x60;
    if (!w1c) {
        v = (REG(s, off) & ~mask) | (v & mask);
    }
    if (off == 0xb00) {
        uint64_t rollover = (v & (1u << 9)) ? NANOSECONDS_PER_SECOND : 1ULL << 31;
        uint32_t sub = REG(s, 0xb14) & 0x7fffffff;
        uint64_t ns = (uint64_t)sub * NANOSECONDS_PER_SECOND / rollover;
        if (v & (1u << 2)) {
            s->ptp_seconds = (s->ptp_seconds & 0xffff00000000ULL) | REG(s, 0xb10);
            s->ptp_seconds += ns / NANOSECONDS_PER_SECOND;
            s->ptp_nanoseconds = ns % NANOSECONDS_PER_SECOND;
        } else if (v & (1u << 3)) {
            int64_t delta = (int64_t)REG(s, 0xb10) * NANOSECONDS_PER_SECOND;
            if (REG(s, 0xb14) & (1u << 31)) {
                delta = -delta - (NANOSECONDS_PER_SECOND - ns);
            } else {
                delta += ns;
            }
            int64_t fraction = (int64_t)s->ptp_nanoseconds + delta;
            int64_t seconds = fraction / NANOSECONDS_PER_SECOND;
            fraction %= NANOSECONDS_PER_SECOND;
            if (fraction < 0) {
                fraction += NANOSECONDS_PER_SECOND;
                seconds--;
            }
            s->ptp_seconds = (s->ptp_seconds + seconds) & 0xffffffffffffULL;
            s->ptp_nanoseconds = fraction;
        }
        /* Hardware command bits clear when the operation completes. */
        REG(s, off) = v & ~((1u << 2) | (1u << 3) | (1u << 5));
        geth_ptp_sync(s);
    } else if (off == 0xb1c) {
        s->ptp_seconds = (s->ptp_seconds & UINT32_MAX) | ((uint64_t)(v & 0xffff) << 32);
        geth_ptp_sync(s);
    } else if (off == 0xb08 || off == 0xb0c) {
        /* Read-only running clock. */
    } else if (off == 0x1000 && (v & 1)) {
        geth_reset_mac(s);
    } else if (off == 0x2000) {
        REG(s, off) = (v & 9) | ((v & 1) << 1);
    } else if (off == 0x200) {
        REG(s, off) = v;
        if (v & 1) {
            geth_mdio(s, v);
        }
    } else if (off == 0x2014 || off == 0x2018) {
        REG(s, off) = v & 1;
        if ((REG(s, 0x2014) & REG(s, 0x2018)) & 1) {
            geth_reset_mac(s);
            REG(s, 0x2014) = 3;
            REG(s, 0x2018) = 1;
        }
    } else if (off == 0x201c && (v & 1)) {
        REG(s, 0x2014) &= ~2u;
    } else if (off >= 0x1100 && off < 0x1300) {
        unsigned n = (off - 0x1100) / 0x80, reg = off & 0x7f;
        switch (reg) {
        case 0x60: REG(s, off) &= ~(v & 0xffff); break;
        case 0x14:
            REG(s, off) = v & ~3u;
            s->tx_index[n] = 0;
            CH(s, n, 0x44) = REG(s, off);
            break;
        case 0x1c:
            REG(s, off) = v & ~3u;
            s->rx_index[n] = 0;
            CH(s, n, 0x4c) = REG(s, off);
            break;
        case 0x2c: case 0x30: REG(s, off) = v & 0x3ff; break;
        case 0: case 4: case 8: case 0x20: case 0x28: case 0x34:
            REG(s, off) = v;
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "GETH DMA register write 0x%" HWADDR_PRIx
                          "\n", off);
        }
        geth_tx(s, n);
    } else if (geth_storage_register(off)) {
        REG(s, off) = v;
    } else {
        qemu_log_mask(LOG_UNIMP, "GETH register write 0x%" HWADDR_PRIx
                      "=0x%x\n", off, v);
    }
    if (off == 0 || off == 0x2000) {
        for (unsigned i = 0; i < CHANNELS; i++) {
            geth_tx(s, i);
        }
    }
    geth_irq(s);
    qemu_flush_queued_packets(qemu_get_queue(s->nic));
}

static const MemoryRegionOps geth_ops = {
    .read = geth_read,
    .write = geth_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static NetClientInfo geth_net_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .can_receive = geth_can_receive,
    .receive = geth_receive,
    .link_status_changed = geth_link_changed,
};

static void geth_realize(DeviceState *dev, Error **errp)
{
    TC397GethState *s = TC397_GETH(dev);
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&geth_net_info, &s->conf, TYPE_TC397_GETH,
                          dev->id, &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
    memory_region_init_io(&s->iomem, OBJECT(s), &geth_ops, s,
                          TYPE_TC397_GETH, 0x3000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->iomem);
    for (unsigned i = 0; i < ARRAY_SIZE(s->irq); i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(s), &s->irq[i]);
    }
}

static void geth_unrealize(DeviceState *dev)
{
    qemu_del_nic(TC397_GETH(dev)->nic);
}

static const Property geth_properties[] = {
    DEFINE_NIC_PROPERTIES(TC397GethState, conf),
    DEFINE_PROP_UINT8("phy-address", TC397GethState, phy_addr, 0),
};

static const VMStateDescription geth_vmstate = {
    .name = TYPE_TC397_GETH,
    .unmigratable = true,
};

static void geth_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = geth_realize;
    dc->unrealize = geth_unrealize;
    dc->vmsd = &geth_vmstate;
    device_class_set_props(dc, geth_properties);
    device_class_set_legacy_reset(dc, geth_reset);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo geth_type = {
    .name = TYPE_TC397_GETH,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC397GethState),
    .class_init = geth_class_init,
};

static void geth_register(void)
{
    type_register_static(&geth_type);
}
type_init(geth_register)
