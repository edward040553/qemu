/*
 * QEMU TriCore SCU device.
 *
 * Copyright (c) 2017 David Brenken <david.brenken@efs-auto.de>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "hw/tricore/tricore_scu.h"
#include "target/tricore/cpu.h"
#include "hw/core/qdev-clock.h"
#include "qemu/log.h"

enum {
    OSCCON = 0x10, SYSPLLSTAT = 0x14, SYSPLLCON0 = 0x18,
    SYSPLLCON1 = 0x1c, SYSPLLCON2 = 0x20, PERPLLSTAT = 0x24,
    PERPLLCON0 = 0x28, PERPLLCON1 = 0x2c, CCUCON0 = 0x30,
    CCUCON1 = 0x34, CCUCON2 = 0x40, CCUCON5 = 0x4c,
};

#define REG(s, addr) ((s)->regs[(addr) / 4])
#define PLLPWD BIT(16)
#define RESLD BIT(18)
#define CCU_UP BIT(30)
#define CCU_LCK BIT(31)
#define FBACK_HZ 100000000
#define XTAL_HZ 20000000

/* TC39x PLL divisors are encoded minus one. Keep products in 64 bits. */
static uint64_t pll_hz(uint64_t input, uint32_t con0, unsigned k)
{
    unsigned n = extract32(con0, 9, 7) + 1;
    unsigned p = extract32(con0, 24, 3) + 1;

    return (con0 & PLLPWD) ? input * n / (p * (k + 1)) : 0;
}

static void update_divider(Clock *clk, uint64_t hz, unsigned div)
{
    clock_update_hz(clk, div ? hz / div : 0);
}

static void tricore_scu_clocks(TriCoreSCUState *s)
{
    uint32_t sys = REG(s, SYSPLLCON0), per = REG(s, PERPLLCON0);
    uint32_t c0 = s->active_ccu[0], c1 = s->active_ccu[1];
    unsigned sel = extract32(c0, 28, 2), insel = sys >> 30;
    unsigned lp = extract32(c0, 12, 3);
    unsigned lpdiv = lp && lp <= 4 ? 30u << (lp - 1) : 0;
    unsigned qsel = extract32(c1, 28, 2);
    uint64_t osc = !insel ? FBACK_HZ : insel <= 2 ? XTAL_HZ : 0;
    uint64_t source = 0, qsrc = 0;

    /* Functional model: lock and divider readiness settle synchronously. */
    REG(s, SYSPLLSTAT) = (sys & PLLPWD) ? (osc ? 0x24 : 0) : 2;
    REG(s, PERPLLSTAT) = (per & PLLPWD) ? (osc ? 0x34 : 0) : 2;
    if (sel == 0) {
        source = qsrc = FBACK_HZ;
    } else if (sel == 1) {
        source = pll_hz(osc, sys, REG(s, SYSPLLCON1) & 7);
        if (qsel == 1) {
            qsrc = pll_hz(osc, per, REG(s, PERPLLCON1) & 7);
            if (!(c1 & BIT(7))) {
                qsrc /= 2;
            }
        } else if (qsel == 2) {
            qsrc = pll_hz(osc, per, extract32(REG(s, PERPLLCON1), 8, 3));
            qsrc = per & 1 ? qsrc / 2 : qsrc * 5 / 8;
        }
    }
    update_divider(s->fstm, source, c0 & 15);
    update_divider(s->fsri, source, lp ? lpdiv : extract32(c0, 8, 4));
    update_divider(s->fspb, source, lp ? lpdiv : extract32(c0, 16, 4));
    update_divider(s->fqspi, qsel == 1 || qsel == 2 ? qsrc : 0,
                   extract32(c1, 24, 4));
}

static void tricore_scu_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    TriCoreSCUState *s = opaque;
    unsigned reg_addr = offset & ~3u;
    uint32_t *reg = &REG(s, reg_addr);
    uint32_t word = deposit32(*reg, (offset & 3) * 8, size * 8, value);

    switch (reg_addr) {
    case OSCCON:
        *reg = word | BIT(0) | BIT(8);
        return;
    case SYSPLLSTAT:
    case PERPLLSTAT:
        return;
    case SYSPLLCON0:
    case PERPLLCON0:
        *reg = word & ~RESLD;
        tricore_scu_clocks(s);
        return;
    case SYSPLLCON1:
    case PERPLLCON1:
        *reg = word & (reg_addr == SYSPLLCON1 ? 7 : 0x707);
        tricore_scu_clocks(s);
        return;
    case SYSPLLCON2:
        *reg = word & 0xffff;
        return;
    case CCUCON0:
    case CCUCON1:
    case CCUCON2:
    case CCUCON5:
        *reg = word & ~(CCU_UP | CCU_LCK);
        /* Shadow registers become effective together on a CCU update. */
        if ((reg_addr == CCUCON0 || reg_addr == CCUCON5) &&
            (word & CCU_UP)) {
            s->active_ccu[0] = REG(s, CCUCON0);
            s->active_ccu[1] = REG(s, CCUCON1);
            tricore_scu_clocks(s);
        }
        return;
    case 0x60: /* SWRSTCON */
        if (word & 2) {
            qemu_log("tricore_scu_write: Software reset requested\n");
            qemu_irq_raise(s->reset_line);
        }
        break;
    case 0xC8: /* PMCSR0 */
    case 0xCC: /* PMCSR1 */
    case 0xD0: /* PMCSR2 */
    case 0xD4: /* PMCSR3 */
    case 0xD8: /* PMCSR4 */
    case 0xDC: /* PMCSR5 */
    {
        uint32_t reqslp = value & 0x3;
        if (reqslp == 1 && s->cpu) {
            CPUState *cs = CPU(s->cpu);
            cs->halted = 1;
            cs->exception_index = EXCP_HLT;
            cpu_exit(cs);
        }
        break;
    }
    default:
        word &= ~BIT(31);
        break;
    }
    *reg = word;
}

static uint64_t tricore_scu_read(void *opaque, hwaddr offset, unsigned size)
{
    TriCoreSCUState *s = opaque;
    uint32_t r;

    switch (offset & ~3u) {
    case 0:
        r = 0;
        break;
    case 0x140:
        r = 0x47477172 | BIT(31);
        break;
    default:
        r = s->regs[offset >> 2];
        break;
    }

    return extract32(r, (offset & 3) * 8, size * 8);
}

static void tricore_scu_reset(Object *obj, ResetType type)
{
    TriCoreSCUState *s = (TriCoreSCUState *) obj;

    memset(s->regs, 0, sizeof(s->regs));
    REG(s, OSCCON) = 0x113;
    REG(s, SYSPLLCON0) = 0x1c600;
    REG(s, SYSPLLCON1) = 7;
    REG(s, PERPLLCON0) = 0x12e00;
    REG(s, PERPLLCON1) = 0x207;
    /* Start with backup / 2 for STM and backup / 1 for board QSPI. */
    s->active_ccu[0] = REG(s, CCUCON0) = 0x01120142;
    s->active_ccu[1] = REG(s, CCUCON1) = 0x11002211;
    REG(s, CCUCON2) = 2;
    REG(s, CCUCON5) = 0x41;
    tricore_scu_clocks(s);

    REG(s, 0x100) = RESET_TRICORE_WDTCPU0CON0;
    REG(s, 0xf0) = RESET_TRICORE_WDTSCON1;
}

static const MemoryRegionOps tricore_scu_ops = {
    .read = tricore_scu_read,
    .write = tricore_scu_write,
    .valid = { .min_access_size = 1, .max_access_size = 4, },
    .endianness = DEVICE_LITTLE_ENDIAN
};

static void tricore_scu_init(Object *obj)
{
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    TriCoreSCUState *s = TRICORE_SCU(obj);

    s->fstm = qdev_init_clock_out(DEVICE(obj), "fstm");
    s->fsri = qdev_init_clock_out(DEVICE(obj), "fsri");
    s->fspb = qdev_init_clock_out(DEVICE(obj), "fspb");
    s->fqspi = qdev_init_clock_out(DEVICE(obj), "fqspi");
    tricore_scu_reset(OBJECT(s), RESET_TYPE_COLD);

    /* map memory */
    memory_region_init_io(&s->iomem, OBJECT(s), &tricore_scu_ops, s, "tricore_scu", 0x1000);

    sysbus_init_irq(sbd, &s->reset_line);
}

static void tricore_scu_realize(DeviceState *dev, Error **errp)
{
    TriCoreSCUState *s = TRICORE_SCU(dev);
    Error *err = NULL;

    s->cpu = object_property_get_link(OBJECT(dev), "cpu", &err);
    if (!s->cpu) {
        error_setg(errp, "tricore_scu: CPU link not found");
        return;
    }
}

static void tricore_scu_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    ResettableClass *rc = RESETTABLE_CLASS(klass);

    rc->phases.hold = tricore_scu_reset;
    dc->realize = tricore_scu_realize;
}

static const TypeInfo tricore_scu_info = {
        .name = TYPE_TRICORE_SCU, .parent = TYPE_SYS_BUS_DEVICE,
        .instance_size = sizeof(TriCoreSCUState), .instance_init =
                tricore_scu_init, .class_init = tricore_scu_class_init, };

static void tricore_scu_register_types(void)
{
    type_register_static(&tricore_scu_info);
}

type_init(tricore_scu_register_types)
