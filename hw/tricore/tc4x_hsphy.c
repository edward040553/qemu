/*
 * TC4Z HSPHY module control, following IfxHsphy_regdef.h and the iLLD
 * IfxHsphy_enableModule / IfxHsphy_resetModule register sequences.
 *
 * MP8G boot/calibration is a functional state machine; the internal PHY CPU
 * and analog calibration are not executed. PHYREG accesses address a local
 * 16-bit register store. XPCS models configuration and control handshakes.
 * DLL, physical links and access enforcement remain unimplemented.
 * INITDONE and XPCS power-good are not Ethernet link indications.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/tricore/tc4x_hsphy.h"
#include "hw/core/qdev-clock.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"

#define PHY_INITDONE 8U
#define PHY_EXTLDDONE 16U
#define PHY_RESET_POWERDOWN 0x180U
#define PHY_UNSUPPORTED 0x63U /* Pad reference, non-Ethernet or boot bypass. */
#define PHYREG_ACTIVE (1U << 19)
#define PHY_CAL_STATUS (0x4050 / 2)

enum {
    XP_PMA_CTRL, XP_PMA_STS, XP_TX_CTRL1, XP_TX_CTRL2, XP_TX_BOOST,
    XP_TX_RATE, XP_TX_STS, XP_RX_CTRL1, XP_RX_CTRL2, XP_RX_RATE,
    XP_RX_CDR, XP_AFE_DFE, XP_RX_STS, XP_RX_CTRL4, XP_RX_MISC,
    XP_MPLL, XP_MPLLA0, XP_MPLLA1, XP_MPLLA2, XP_MPLLA6, XP_MPLLA7,
    XP_REFCLK, XP_VCO_LD, XP_VCO_REF, XP_SRAM, XP_MISC,
    XP_PCS_CTRL1, XP_PCS_STS, XP_PCS_CTRL2, XP_PCS_DIG, XP_PCS_KR,
    XP_PCS_DIG_STS, XP_PCS_CDT, XP_PCS_MISC, XP_PCS_SAFETY,
    XP_MII_CTRL, XP_MII_STS, XP_MII_DIG, XP_MII_DIG3,
};

/* TC4ZxA SFR addresses and writable fields; APB words carry 16-bit data. */
static const struct {
    uint32_t offset;
    uint16_t mask;
} xpcs_regs[] = {
    [XP_PMA_CTRL]    = { 0x040000, 0x8801 },
    [XP_PMA_STS]     = { 0x040004, 0 },
    [XP_TX_CTRL1]    = { 0x0600c4, 0x1711 },
    [XP_TX_CTRL2]    = { 0x0600c8, 0x0311 },
    [XP_TX_BOOST]    = { 0x0600cc, 0x000f },
    [XP_TX_RATE]     = { 0x0600d0, 0x0007 },
    [XP_TX_STS]      = { 0x060100, 0 },
    [XP_RX_CTRL1]    = { 0x060144, 0x1111 },
    [XP_RX_CTRL2]    = { 0x060148, 0x0311 },
    [XP_RX_RATE]     = { 0x060150, 0x0003 },
    [XP_RX_CDR]      = { 0x060158, 0x0111 },
    [XP_AFE_DFE]     = { 0x060174, 0x0011 },
    [XP_RX_STS]      = { 0x060180, 0 },
    [XP_RX_CTRL4]    = { 0x0601a0, 0x101f },
    [XP_RX_MISC]     = { 0x0601a4, 0x00ff },
    [XP_MPLL]        = { 0x0601c0, 0x0001 },
    [XP_MPLLA0]      = { 0x0601c4, 0x80ff },
    [XP_MPLLA1]      = { 0x0601c8, 0xfff1 },
    [XP_MPLLA2]      = { 0x0601cc, 0xbfff },
    [XP_MPLLA6]      = { 0x0601f4, 0x0f1f },
    [XP_MPLLA7]      = { 0x0601fc, 0x0f1f },
    [XP_REFCLK]      = { 0x060244, 0x007f },
    [XP_VCO_LD]      = { 0x060248, 0x1fff },
    [XP_VCO_REF]     = { 0x060258, 0x003f },
    [XP_SRAM]        = { 0x06026c, 0x0006 },
    [XP_MISC]        = { 0x060270, 0x01ff },
    [XP_PCS_CTRL1]   = { 0x0c0000, 0x8800 },
    [XP_PCS_STS]     = { 0x0c0004, 0 },
    [XP_PCS_CTRL2]   = { 0x0c001c, 0x000f },
    [XP_PCS_DIG]     = { 0x0e0000, 0xef16 },
    [XP_PCS_KR]      = { 0x0e001c, 0x3fff },
    [XP_PCS_DIG_STS] = { 0x0e0040, 0 },
    [XP_PCS_CDT]     = { 0x0e0060, 0 },
    [XP_PCS_MISC]    = { 0x0e0064, 0 },
    [XP_PCS_SAFETY]  = { 0x0e03c0, 0x1def },
    [XP_MII_CTRL]    = { 0x7c0000, 0xfb60 },
    [XP_MII_STS]     = { 0x7c0004, 0 },
    [XP_MII_DIG]     = { 0x7e0000, 0x8a6e },
    [XP_MII_DIG3]    = { 0x7e0010, 0x0004 },
};

static uint16_t hsphy_xpcs_power(uint16_t *r)
{
    return (r[XP_PCS_CTRL1] & 0x800) ? 6 << 2 :
           (r[XP_MPLL] & 1) ? 4 << 2 : 0;
}

static bool hsphy_xpcs_pending(uint16_t *r)
{
    return ((r[XP_TX_CTRL2] | r[XP_RX_CTRL2] |
             r[XP_TX_STS] | r[XP_RX_STS]) & 1) ||
           ((r[XP_PMA_CTRL] | r[XP_PCS_CTRL1] |
             r[XP_MII_CTRL] | r[XP_MII_DIG]) & 0x8000) ||
           (r[XP_PCS_DIG] & 0x8500) ||
           r[XP_PCS_DIG_STS] != hsphy_xpcs_power(r);
}

static void hsphy_xpcs_complete(TC4xHsphyState *s, unsigned p)
{
    uint16_t *r = &s->xpcs[p * 64];

    if ((r[XP_PMA_CTRL] | r[XP_PCS_CTRL1] | r[XP_PCS_DIG] |
         r[XP_MII_CTRL] | r[XP_MII_DIG]) & 0x8000) {
        memset(r, 0, 64 * sizeof(*r));
        return;
    }
    /* Request -> acknowledge -> idle, with each edge clocked separately. */
    r[XP_TX_STS] = r[XP_TX_CTRL2] & 1;
    r[XP_RX_STS] = r[XP_RX_CTRL2] & 1;
    r[XP_TX_CTRL2] &= ~1;
    r[XP_RX_CTRL2] &= ~1;
    r[XP_PCS_DIG] &= ~0x500;
    r[XP_PCS_DIG_STS] = hsphy_xpcs_power(r);
}

static bool hsphy_phy_active(TC4xHsphyState *s, unsigned port)
{
    return !(s->phy_ctrl[port * 2 + 1] &
             (PHY_RESET_POWERDOWN | PHY_UNSUPPORTED));
}

static int64_t hsphy_delay(TC4xHsphyState *s, unsigned ticks)
{
    return MAX(1, clock_ticks_to_ns(s->fref, ticks));
}

static void hsphy_schedule(TC4xHsphyState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t next = INT64_MAX;

    if ((s->clc & 2) || !clock_get(s->fref)) {
        timer_del(s->timer);
        for (unsigned p = 0; p < 2; p++) {
            s->boot_due[p] = s->calib_due[p] = s->access_due[p] = -1;
            s->xpcs_due[p] = -1;
        }
        return;
    }
    for (unsigned p = 0; p < 2; p++) {
        uint32_t ctrl = s->phy_ctrl[p * 2 + 1];
        uint16_t *r = &s->xpcs[p * 64];
        if (hsphy_phy_active(s, p)) {
            if (!(ctrl & PHY_INITDONE) && s->boot_due[p] < 0) {
                s->boot_due[p] = now + hsphy_delay(s, 1000);
            }
            if ((ctrl & (PHY_INITDONE | PHY_EXTLDDONE)) ==
                (PHY_INITDONE | PHY_EXTLDDONE) && !s->calibrated[p] &&
                s->calib_due[p] < 0) {
                s->calib_due[p] = now + hsphy_delay(s, 2500);
            }
            if (!(ctrl & PHY_EXTLDDONE)) {
                s->calib_due[p] = -1;
            }
        } else {
            s->boot_due[p] = s->calib_due[p] = -1;
        }
        if (hsphy_phy_active(s, p) &&
            (s->phyreg_ctrl[p] & PHYREG_ACTIVE) && s->access_due[p] < 0) {
            unsigned type = (s->phyreg_ctrl[p] >> 17) & 3;
            if ((type == 1 || type == 2) && !(s->phyreg_ctrl[p] & 1)) {
                s->access_due[p] = now + hsphy_delay(s, 32);
            }
        }
        if (s->boot_due[p] >= 0) {
            next = MIN(next, s->boot_due[p]);
        }
        if (s->calib_due[p] >= 0) {
            next = MIN(next, s->calib_due[p]);
        }
        if (s->access_due[p] >= 0) {
            next = MIN(next, s->access_due[p]);
        }
        if (hsphy_phy_active(s, p) && s->calibrated[p] &&
            hsphy_xpcs_pending(r)) {
            if (s->xpcs_due[p] < 0) {
                s->xpcs_due[p] = now + hsphy_delay(s, 100);
            }
            next = MIN(next, s->xpcs_due[p]);
        } else {
            s->xpcs_due[p] = -1;
        }
    }
    if (next == INT64_MAX) {
        timer_del(s->timer);
    } else {
        timer_mod(s->timer, next);
    }
}

static void hsphy_timer(void *opaque)
{
    TC4xHsphyState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    for (unsigned p = 0; p < 2; p++) {
        if (s->boot_due[p] >= 0 && s->boot_due[p] <= now) {
            s->boot_due[p] = -1;
            s->phy_ctrl[p * 2 + 1] |= PHY_INITDONE;
        }
        if (s->calib_due[p] >= 0 && s->calib_due[p] <= now) {
            s->calib_due[p] = -1;
            s->calibrated[p] = true;
            s->phy_mem[p * 0x10000 + PHY_CAL_STATUS] = 2;
        }
        if (s->access_due[p] >= 0 && s->access_due[p] <= now) {
            unsigned addr = (s->phyreg_ctrl[p] & 0x1ffff) / 2;
            unsigned type = (s->phyreg_ctrl[p] >> 17) & 3;
            uint16_t *reg = &s->phy_mem[p * 0x10000 + addr];
            s->access_due[p] = -1;
            if (type == 1) {
                s->phyreg_data[p] = *reg;
            } else if (addr == PHY_CAL_STATUS) {
                if (s->phyreg_data[p] & 1) {
                    *reg = 1;
                    s->calibrated[p] = false;
                }
            } else {
                *reg = s->phyreg_data[p];
            }
            s->phyreg_ctrl[p] &= ~PHYREG_ACTIVE;
        }
        if (s->xpcs_due[p] >= 0 && s->xpcs_due[p] <= now) {
            s->xpcs_due[p] = -1;
            hsphy_xpcs_complete(s, p);
        }
    }
    hsphy_schedule(s);
}

static void hsphy_clock_changed(void *opaque, ClockEvent event)
{
    TC4xHsphyState *s = opaque;
    timer_del(s->timer);
    for (unsigned p = 0; p < 2; p++) {
        s->boot_due[p] = s->calib_due[p] = s->access_due[p] = -1;
        s->xpcs_due[p] = -1;
    }
    hsphy_schedule(s);
}

static int hsphy_xpcs_index(hwaddr offset)
{
    for (unsigned i = 0; i < ARRAY_SIZE(xpcs_regs); i++) {
        if (xpcs_regs[i].offset == (offset & 0x7fffff)) {
            return i;
        }
    }
    return -1;
}

static void hsphy_set_phy_ctrl(TC4xHsphyState *s, unsigned p, uint32_t value)
{
    uint32_t *ctrl = &s->phy_ctrl[p * 2 + 1];

    *ctrl = (*ctrl & PHY_INITDONE) | (value & 0x1f7);
    if (*ctrl & (PHY_RESET_POWERDOWN | PHY_UNSUPPORTED)) {
        *ctrl &= ~PHY_INITDONE;
        s->calibrated[p] = false;
        s->phy_mem[p * 0x10000 + PHY_CAL_STATUS] = 0;
        s->phyreg_ctrl[p] &= ~PHYREG_ACTIVE;
        s->access_due[p] = -1;
        memset(&s->xpcs[p * 64], 0, 64 * sizeof(s->xpcs[0]));
        s->xpcs_due[p] = -1;
    }
}

static uint64_t hsphy_xpcs_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xHsphyState *s = opaque;
    unsigned p = offset / 0x800000;
    int index = hsphy_xpcs_index(offset);

    if (index < 0) {
        qemu_log_mask(LOG_UNIMP, "tc4x-hsphy: XPCS read offset 0x%"
                      HWADDR_PRIx " not implemented\n", offset);
        return 0;
    }
    if (index == XP_SRAM) {
        uint32_t ctrl = s->phy_ctrl[p * 2 + 1];
        return ((ctrl >> 3) & 3) | ((ctrl >> 4) & 4);
    }
    return s->xpcs[p * 64 + index];
}

static void hsphy_xpcs_write(void *opaque, hwaddr offset, uint64_t value,
                             unsigned size)
{
    TC4xHsphyState *s = opaque;
    unsigned p = offset / 0x800000;
    int index = hsphy_xpcs_index(offset);
    uint16_t *r = &s->xpcs[p * 64];

    if (index < 0) {
        qemu_log_mask(LOG_UNIMP, "tc4x-hsphy: XPCS write offset 0x%"
                      HWADDR_PRIx " not implemented\n", offset);
        return;
    }
    if (index == XP_PCS_SAFETY) {
        r[index] &= ~(value & xpcs_regs[index].mask);
    } else if (index == XP_SRAM) {
        /* Both wrapper and XPCS provide access to the same PHY boot pins. */
        uint32_t ctrl = s->phy_ctrl[p * 2 + 1] & ~0x50U;
        hsphy_set_phy_ctrl(s, p, ctrl | ((value & 2) << 3) |
                          ((value & 4) << 4));
    } else {
        uint16_t mask = xpcs_regs[index].mask;
        r[index] = (r[index] & ~mask) | (value & mask);
    }
    hsphy_schedule(s);
}

static const MemoryRegionOps hsphy_xpcs_ops = {
    .read = hsphy_xpcs_read,
    .write = hsphy_xpcs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t hsphy_read(void *opaque, hwaddr offset, unsigned size)
{
    TC4xHsphyState *s = opaque;

    if (offset >= 0x40 && offset < 0xc0) {
        return s->accen[(offset - 0x40) / 4];
    }
    switch (offset) {
    case 0: return s->clc;
    case 0xc: case 0x10: case 0x14:
        return s->rst[(offset - 0xc) / 4];
    case 0x20: case 0x24:
        return s->prot[(offset - 0x20) / 4];
    case 0x200: return s->cmncfg;
    case 0x210: case 0x214: case 0x218: case 0x21c:
        return s->phy_ctrl[(offset - 0x210) / 4];
    case 0x230: case 0x238:
        return s->phyreg_ctrl[(offset - 0x230) / 8];
    case 0x234: case 0x23c:
        return s->phyreg_data[(offset - 0x234) / 8];
    case 0x600: case 0x604:
        return s->eth[(offset - 0x600) / 4];
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-hsphy: read offset 0x%" HWADDR_PRIx
                      " not implemented\n", offset);
        return 0;
    }
}

static void hsphy_kernel_reset(TC4xHsphyState *s)
{
    timer_del(s->timer);
    s->cmncfg = 0;
    memset(s->eth, 0, sizeof(s->eth));
    memset(s->phy_ctrl, 0, sizeof(s->phy_ctrl));
    memset(s->phyreg_ctrl, 0, sizeof(s->phyreg_ctrl));
    memset(s->phyreg_data, 0, sizeof(s->phyreg_data));
    memset(s->phy_mem, 0, sizeof(s->phy_mem));
    memset(s->calibrated, 0, sizeof(s->calibrated));
    memset(s->xpcs, 0, sizeof(s->xpcs));
    for (unsigned p = 0; p < 2; p++) {
        s->boot_due[p] = s->calib_due[p] = s->access_due[p] = -1;
        s->xpcs_due[p] = -1;
    }
}

static void hsphy_write(void *opaque, hwaddr offset, uint64_t value,
                        unsigned size)
{
    TC4xHsphyState *s = opaque;

    if (offset >= 0x40 && offset < 0xc0) {
        static const uint32_t masks[8] = {
            UINT32_MAX, 0xff, UINT32_MAX, 0xff,
            0x00ff00ff, 0x00ff00ff, 0, 0,
        };
        unsigned index = (offset - 0x40) / 4;
        s->accen[index] = value & masks[index % 8];
        return;
    }
    switch (offset) {
    case 0:
        /* Synchronous clock gating; DISS is derived, never guest-writable. */
        s->clc = (value & 9) | ((value & 1) << 1);
        break;
    case 0xc:
        s->rst[0] = (s->rst[0] & 1) | (value & 0xf01);
        break;
    case 0x10:
        if (value & (1U << 31)) {
            s->rst[0] &= ~1U;
            s->rst[1] = s->rst[2] = 0;
        } else {
            s->rst[1] |= value & 1;
        }
        break;
    case 0x14:
        return; /* RST.STAT is read-only. */
    case 0x20: case 0x24: {
        uint32_t *prot = &s->prot[(offset - 0x20) / 4];
        if (value & (1U << 3)) {
            *prot = (*prot & ~7U) | (value & 7);
        }
        if (value & (1U << 31)) {
            *prot = (*prot & 7) | (value & 0x7fff0000);
        }
        break;
    }
    case 0x200:
        s->cmncfg = value & 0x1f;
        break;
    case 0x210: case 0x218:
        s->phy_ctrl[(offset - 0x210) / 4] = value & 0xa;
        break;
    case 0x214: case 0x21c: {
        unsigned p = (offset - 0x214) / 8;
        hsphy_set_phy_ctrl(s, p, value);
        break;
    }
    case 0x230: case 0x238: {
        unsigned p = (offset - 0x230) / 8;
        if (s->phyreg_ctrl[p] & PHYREG_ACTIVE) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "tc4x-hsphy: PHYREG%u command while busy\n", p);
            return;
        }
        s->phyreg_ctrl[p] = value & 0xfffff;
        if ((value & PHYREG_ACTIVE) &&
            ((value & 1) || !((value >> 17) & 3) ||
             ((value >> 17) & 3) == 3)) {
            qemu_log_mask(LOG_UNIMP,
                          "tc4x-hsphy: unsupported PHYREG%u command\n", p);
        }
        break;
    }
    case 0x234: case 0x23c: {
        unsigned p = (offset - 0x234) / 8;
        if (!(s->phyreg_ctrl[p] & PHYREG_ACTIVE)) {
            s->phyreg_data[p] = value & 0xffff;
        }
        break;
    }
    case 0x600: case 0x604:
        s->eth[(offset - 0x600) / 4] = value & 0x70fffff7;
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "tc4x-hsphy: write offset 0x%" HWADDR_PRIx
                      " value 0x%" PRIx64 " not implemented\n", offset, value);
        return;
    }
    /* Both reset requests are required; completion stays latched to STATCLR. */
    if ((s->rst[0] & s->rst[1] & 1) && !(s->rst[2] & 1)) {
        hsphy_kernel_reset(s);
        s->rst[2] = 1;
    }
    hsphy_schedule(s);
}

static const MemoryRegionOps hsphy_ops = {
    .read = hsphy_read,
    .write = hsphy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void hsphy_reset(DeviceState *dev)
{
    TC4xHsphyState *s = TC4X_HSPHY(dev);
    s->clc = 3;
    memset(s->rst, 0, sizeof(s->rst));
    memset(s->prot, 0, sizeof(s->prot));
    memset(s->accen, 0, sizeof(s->accen));
    hsphy_kernel_reset(s);
}

static void hsphy_init(Object *obj)
{
    TC4xHsphyState *s = TC4X_HSPHY(obj);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, hsphy_timer, s);
    s->clc = 3;
    s->fref = qdev_init_clock_in(DEVICE(s), "fref", hsphy_clock_changed,
                                 s, ClockUpdate);
    memory_region_init_io(&s->mmio, obj, &hsphy_ops, s,
                          TYPE_TC4X_HSPHY, 0x1000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    memory_region_init_io(&s->xpcs_mmio, obj, &hsphy_xpcs_ops, s,
                          "tc4x-hsphy-xpcs", 0x1000000);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->xpcs_mmio);
}

static void hsphy_finalize(Object *obj)
{
    timer_free(TC4X_HSPHY(obj)->timer);
}

static const VMStateDescription vmstate_hsphy = {
    .name = TYPE_TC4X_HSPHY,
    .version_id = 2,
    .minimum_version_id = 2,
    .fields = (const VMStateField[]) {
        VMSTATE_CLOCK(fref, TC4xHsphyState),
        VMSTATE_TIMER_PTR(timer, TC4xHsphyState),
        VMSTATE_UINT32(clc, TC4xHsphyState),
        VMSTATE_UINT32_ARRAY(rst, TC4xHsphyState, 3),
        VMSTATE_UINT32_ARRAY(prot, TC4xHsphyState, 2),
        VMSTATE_UINT32_ARRAY(accen, TC4xHsphyState, 32),
        VMSTATE_UINT32(cmncfg, TC4xHsphyState),
        VMSTATE_UINT32_ARRAY(eth, TC4xHsphyState, 2),
        VMSTATE_UINT32_ARRAY(phy_ctrl, TC4xHsphyState, 4),
        VMSTATE_UINT32_ARRAY(phyreg_ctrl, TC4xHsphyState, 2),
        VMSTATE_UINT32_ARRAY(phyreg_data, TC4xHsphyState, 2),
        VMSTATE_UINT16_ARRAY(phy_mem, TC4xHsphyState, 2 * 0x10000),
        VMSTATE_INT64_ARRAY(boot_due, TC4xHsphyState, 2),
        VMSTATE_INT64_ARRAY(calib_due, TC4xHsphyState, 2),
        VMSTATE_INT64_ARRAY(access_due, TC4xHsphyState, 2),
        VMSTATE_BOOL_ARRAY(calibrated, TC4xHsphyState, 2),
        VMSTATE_UINT16_ARRAY(xpcs, TC4xHsphyState, 2 * 64),
        VMSTATE_INT64_ARRAY(xpcs_due, TC4xHsphyState, 2),
        VMSTATE_END_OF_LIST()
    },
};

static void hsphy_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    device_class_set_legacy_reset(dc, hsphy_reset);
    dc->vmsd = &vmstate_hsphy;
}

static const TypeInfo hsphy_info = {
    .name = TYPE_TC4X_HSPHY,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xHsphyState),
    .instance_init = hsphy_init,
    .instance_finalize = hsphy_finalize,
    .class_init = hsphy_class_init,
};

static void hsphy_register_types(void)
{
    type_register_static(&hsphy_info);
}
type_init(hsphy_register_types)
