/* SPDX-License-Identifier: GPL-2.0-or-later */
/* STM32F7 (RM0385/RM0410) and H7 (RM0433/RM0399) Ethernet.
 * JH7100 uses the classic Synopsys descriptor layout with external RGMII PHY.
 * Normal single-buffer DMA descriptors, classic MDIO, LAN8742A at address 0.
 * No PTP, checksum offload, VLAN filtering, or enhanced descriptor writeback.
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "hw/core/sysbus.h"
#include "net/net.h"
#include "system/dma.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include <zlib.h>

#define TYPE_STM_ETH "stm32-rmii"
OBJECT_DECLARE_SIMPLE_TYPE(StmEth, STM_ETH)
#define OWN BIT(31)
#define R(off) s->reg[(off) / 4]
#define SR R(s->h7 ? 0x1160 : 0x1014)
#define IE R(s->h7 ? 0x1134 : 0x101c)
#define MAC R(s->h7 ? 0x304 : 0x44)
#define RXBASE R(s->h7 ? 0x111c : 0x100c)
#define TXBASE R(s->h7 ? 0x1114 : 0x1010)
#define FRAME_SIZE 1536

struct StmEth {
    SysBusDevice parent;
    MemoryRegion io;
    NICConf conf;
    NICState *nic;
    qemu_irq irq;
    bool h7;
    bool jh;
    uint32_t phy_id;
    uint8_t phy_addr;
    uint64_t ddr_size;
    uint32_t reg[0x1400 / 4], tx, rx;
    uint16_t phy[32];
};

static bool carrier(StmEth *s)
{
    return !qemu_get_queue(s->nic)->link_down && !(s->phy[0] & 0xc00);
}

static void irq_update(StmEth *s)
{
    uint32_t summary = s->h7 ? BIT(15) : BIT(16);
    qemu_set_irq(s->irq, (IE & summary) && (IE & SR & 0x41));
}

static void phy_reset(StmEth *s)
{
    memset(s->phy, 0, sizeof(s->phy));
    s->phy[0] = 0x3100;
    s->phy[2] = 0x0007;
    s->phy[3] = 0xc130;
    s->phy[4] = s->phy[5] = 0x01e1;
    s->phy[18] = 0xe0;
    if (s->jh) {
        s->phy[2] = s->phy_id >> 16;
        s->phy[3] = s->phy_id;
        s->phy[9] = 0x200;
        s->phy[10] = 0x800;
        s->phy[18] = 0;
    }
}

static void mdio(StmEth *s, uint32_t value)
{
    unsigned port = (value >> (s->h7 ? 21 : 11)) & 31;
    unsigned reg = (value >> (s->h7 ? 16 : 6)) & 31;
    unsigned data = s->h7 ? 0x204 : 0x14;
    bool write = s->h7 ? ((value >> 2) & 3) == 1 : value & 2;

    if (write) {
        if (port == s->phy_addr) {
            if (!reg && (R(data) & 0x8000)) {
                phy_reset(s);
            } else if (reg != 1 && reg != 2 && reg != 3) {
                s->phy[reg] = R(data);
            }
        }
    } else if (port != s->phy_addr) {
        R(data) = 0xffff;
    } else if (reg == 1) {
        R(data) = 0x7809 | (carrier(s) ? 0x24 : 0);
    } else if (reg == 31 && !s->jh) {
        R(data) = carrier(s) ? 0x1018 : 0;
    } else {
        R(data) = s->phy[reg];
    }
}

/* Restrict DMA to mapped on-chip SRAM. Never recurse into MMIO. */
static bool dma_ok(StmEth *s, uint32_t addr, size_t len)
{
    uint32_t base = s->h7 ? 0x30000000 : 0x20000000;
    if (s->jh) {
        return addr >= 0x80000000 && (uint64_t)addr + len <= 0x80000000ULL + s->ddr_size &&
               (uint64_t)addr + len <= 0x100000000ULL;
    }
    if (s->h7 && addr >= 0x24000000 && addr < 0x24080000) {
        return len <= 0x24080000 - addr;
    }
    return addr >= base && addr < base + 0x40000 && len <= base + 0x40000 - addr;
}

static bool read_desc(StmEth *s, uint32_t addr, uint32_t *d)
{
    if ((addr & 3) || !dma_ok(s, addr, 16) ||
        dma_memory_read(&address_space_memory, addr, d, 16, MEMTXATTRS_UNSPECIFIED)) {
        return false;
    }
    for (int i = 0; i < 4; i++) {
        d[i] = le32_to_cpu(d[i]);
    }
    return !!(d[s->h7 ? 3 : 0] & OWN);
}

static void complete(StmEth *s, uint32_t *d, bool tx, uint32_t result)
{
    uint32_t *cur = tx ? &s->tx : &s->rx;
    uint32_t base = tx ? TXBASE : RXBASE;
    uint32_t status = cpu_to_le32(result);
    bool notify = s->h7 ? (tx ? !!(d[2] & OWN) : !!(d[3] & BIT(30))) :
                          (tx ? !!(d[0] & BIT(30)) : !(d[1] & OWN));

    dma_memory_write(&address_space_memory, *cur + (s->h7 ? 12 : 0),
                     &status, 4, MEMTXATTRS_UNSPECIFIED);
    if (s->h7) {
        uint32_t skip = 16 + 4 * ((R(0x1100) >> 18) & 7);
        uint32_t last = R(tx ? 0x112c : 0x1130) & 1023;
        *cur = *cur >= base + last * skip ? base : *cur + skip;
    } else if (tx ? d[0] & BIT(20) : d[1] & BIT(14)) {
        *cur = d[3];
    } else if (tx ? d[0] & BIT(21) : d[1] & BIT(15)) {
        *cur = base;
    } else {
        *cur += ((R(0x1000) & BIT(7)) ? 32 : 16) + ((R(0x1000) & 0x7c));
    }
    if (notify) {
        SR |= (tx ? 1 : 64) | (s->h7 ? BIT(15) : BIT(16));
        irq_update(s);
    }
}

static void transmit(StmEth *s)
{
    uint8_t frame[FRAME_SIZE];
    uint32_t d[4];

    if (!(R(0) & (s->h7 ? 2 : 8)) ||
        !(s->h7 ? R(0x1104) & 1 : R(0x1018) & BIT(13))) {
        return;
    }
    for (int i = 0; i < 1024 && read_desc(s, s->tx, d); i++) {
        unsigned len = s->h7 ? d[2] & 0x3fff : d[1] & 0x1fff;
        uint32_t addr = d[s->h7 ? 0 : 2];
        bool single = s->h7 ? (d[3] & 0x70000000) == 0x30000000 :
                               (d[0] & 0x30000000) == 0x30000000;
        if (!single || len < 14 || len > sizeof(frame) ||
            !dma_ok(s, addr, len) ||
            dma_memory_read(&address_space_memory, addr, frame, len,
                            MEMTXATTRS_UNSPECIFIED)) {
            SR |= BIT(12);
            break;
        }
        complete(s, d, true, s->h7 ? 0x30000000 : d[0] & ~OWN);
        if (carrier(s)) {
            qemu_send_packet(qemu_get_queue(s->nic), frame, len);
        }
    }
}

static ssize_t receive_frame(NetClientState *nc, const uint8_t *frame, size_t len)
{
    StmEth *s = qemu_get_nic_opaque(nc);
    uint32_t d[4], addr, cap, fcs;
    uint8_t mac[6];

    if (!carrier(s) || len < 14 || len > FRAME_SIZE ||
        !(R(0) & (s->h7 ? 1 : 4)) ||
        !(s->h7 ? R(0x1108) & 1 : R(0x1018) & 2)) {
        return len;
    }
    stl_le_p(mac, MAC);
    stw_le_p(mac + 4, R(s->h7 ? 0x300 : 0x40));
    if (!(R(s->h7 ? 8 : 4) & (1 | OWN)) && !(frame[0] & 1) &&
        memcmp(frame, mac, 6)) {
        return len;
    }
    if (!read_desc(s, s->rx, d)) {
        SR |= BIT(7);
        return len;
    }
    addr = d[s->h7 ? 0 : 2];
    cap = s->h7 ? (R(0x1108) >> 1) & 0x3fff : d[1] & 0x1fff;
    if (len + 4 > cap || !dma_ok(s, addr, len + 4) ||
        (s->h7 && !(d[3] & BIT(24)))) {
        SR |= BIT(7);
        return len;
    }
    fcs = cpu_to_le32(crc32(0, frame, len));
    if (dma_memory_write(&address_space_memory, addr, frame, len, MEMTXATTRS_UNSPECIFIED) ||
        dma_memory_write(&address_space_memory, addr + len, &fcs, 4, MEMTXATTRS_UNSPECIFIED)) {
        SR |= BIT(12);
        return len;
    }
    complete(s, d, false, s->h7 ? (0x30000000 | (len + 4)) :
                                  (((len + 4) << 16) | 0x300));
    return len;
}

static void stm_reset(DeviceState *dev)
{
    StmEth *s = STM_ETH(dev);
    uint8_t *mac = s->conf.macaddr.a;

    memset(s->reg, 0, sizeof(s->reg));
    MAC = ldl_le_p(mac);
    R(s->h7 ? 0x300 : 0x40) = 0x80000000 | lduw_le_p(mac + 4);
    s->tx = s->rx = 0;
    phy_reset(s);
    irq_update(s);
}

static uint64_t stm_read(void *opaque, hwaddr off, unsigned size)
{
    StmEth *s = opaque;
    return R(off);
}

static void stm_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    StmEth *s = opaque;
    if (off == 0x1000 && (value & 1)) {
        stm_reset(DEVICE(s));
        return;
    }
    if (off == (s->h7 ? 0x1160 : 0x1014)) {
        SR &= ~value;
        irq_update(s);
        return;
    }
    R(off) = value;
    if (off == (s->h7 ? 0x200 : 0x10) && (value & 1)) {
        mdio(s, value);
        R(off) &= ~1u;
    }
    if (off == (s->h7 ? 0x1114 : 0x1010)) {
        s->tx = TXBASE;
    }
    if (off == (s->h7 ? 0x111c : 0x100c)) {
        s->rx = RXBASE;
    }
    if (off == (s->h7 ? 0x1120 : 0x1004)) {
        transmit(s);
    }
    irq_update(s);
}

static const MemoryRegionOps stm_ops = {
    .read = stm_read, .write = stm_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static NetClientInfo stm_info = {
    .type = NET_CLIENT_DRIVER_NIC,
    .size = sizeof(NICState),
    .receive = receive_frame,
};

static void stm_realize(DeviceState *dev, Error **errp)
{
    StmEth *s = STM_ETH(dev);
    s->jh = object_dynamic_cast(OBJECT(dev), "jh7100-gmac") != NULL;
    qemu_macaddr_default_if_unset(&s->conf.macaddr);
    s->nic = qemu_new_nic(&stm_info, &s->conf, object_get_typename(OBJECT(dev)), dev->id,
                          &dev->mem_reentrancy_guard, s);
    qemu_format_nic_info_str(qemu_get_queue(s->nic), s->conf.macaddr.a);
    memory_region_init_io(&s->io, OBJECT(dev), &stm_ops, s, TYPE_STM_ETH, 0x1400);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->io);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
}

static void stm_unrealize(DeviceState *dev)
{
    qemu_del_nic(STM_ETH(dev)->nic);
}

static const Property stm_props[] = {
    DEFINE_NIC_PROPERTIES(StmEth, conf),
    DEFINE_PROP_UINT32("phy-id", StmEth, phy_id, 0),
    DEFINE_PROP_UINT8("phy-addr", StmEth, phy_addr, 0),
    DEFINE_PROP_UINT64("ddr-size", StmEth, ddr_size, 0),
    DEFINE_PROP_BOOL("h7", StmEth, h7, false),
};

static const VMStateDescription stm_vm = { .name = TYPE_STM_ETH, .unmigratable = true };

static void stm_class(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);
    dc->realize = stm_realize;
    dc->unrealize = stm_unrealize;
    dc->vmsd = &stm_vm;
    device_class_set_props(dc, stm_props);
    device_class_set_legacy_reset(dc, stm_reset);
    set_bit(DEVICE_CATEGORY_NETWORK, dc->categories);
}

static const TypeInfo stm_type = {
    .name = TYPE_STM_ETH, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(StmEth), .class_init = stm_class,
};

static void register_stm_eth(void)
{
    static const TypeInfo jh_type = {
        .name = "jh7100-gmac", .parent = TYPE_STM_ETH,
    };
    type_register_static(&stm_type);
    type_register_static(&jh_type);
}
type_init(register_stm_eth)
