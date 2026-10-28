/*
 * QEMU TriCore Interrupt Router Bus.
 *
 * Copyright (c) 2017 David Brenken <david.brenken@efs-auto.de>
 * Copyright (c) 2026 Parthiban Nallathambi <parthiban@linumiz.com>
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 *
 */

#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev.h"
#include "hw/core/registerfields.h"
#include "hw/core/sysbus.h"
#include "hw/intc/tricore_ir.h"
#include "qemu/bitops.h"
#include "qemu/log.h"
#include "qemu/typedefs.h"
#include "glib.h"
#include "qapi/error.h"


static void irq_evaluate(void *opaque)
{
    TriCoreIRState *pv = opaque;
    uint16_t tos_irq[8] = { 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
                            0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF };
    uint8_t tos_priority[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };

    for (uint32_t srcnum = 0; srcnum < pv->num_irqs; srcnum++) {
        uint32_t src_reg = pv->src_regs[srcnum];
        uint8_t priority = FIELD_EX32(src_reg, SRC, SRPN);
        uint8_t tos = pv->tc4x_mode ? FIELD_EX32(src_reg, SRC_TC4X, TOS) :
                                      FIELD_EX32(src_reg, SRC_TC3X, TOS);

        if (tos < ARRAY_SIZE(tos_irq) && priority > tos_priority[tos] &&
            (src_reg & R_SRC_SRR_MASK) &&
            (pv->tc4x_mode ? (src_reg & R_SRC_TC4X_SRE_MASK) :
                             (src_reg & R_SRC_TC3X_SRE_MASK))) {
            if (qemu_loglevel_mask(CPU_LOG_INT)) {
                qemu_log("tricore_ir: pending irq #%d (priority %d, TOS %d)\n",
                         srcnum, priority, tos);
            }
            tos_priority[tos] = priority;
            tos_irq[tos] = srcnum;
        }
    }

    uint8_t tos_idx;
    for (tos_idx = 0; tos_idx < pv->num_isps; tos_idx++) {
        if (tos_irq[tos_idx] == 0xFFFF) {
            pv->lwsr[tos_idx] = 0;
            if (qemu_loglevel_mask(CPU_LOG_INT)) {
                qemu_log("tricore_ir: lower TOS %d irq line\n", tos_idx);
            }
            qemu_irq_lower(pv->isp_irqs[tos_idx]);
        } else {
            pv->lwsr[tos_idx] = FIELD_DP32(0, LWSR, STAT, 1) |
                                FIELD_DP32(0, LWSR, ID, tos_irq[tos_idx]) |
                                FIELD_DP32(0, LWSR, VALID, 1) |
                                FIELD_DP32(0, LWSR, PN, tos_priority[tos_idx]);

            if (qemu_loglevel_mask(CPU_LOG_INT)) {
                qemu_log("tricore_ir: raise TOS %d irq line (irq: %d, "
                         "priority: %d)\n",
                         tos_idx, tos_irq[tos_idx], tos_priority[tos_idx]);
            }
            qemu_set_irq(pv->isp_irqs[tos_idx], tos_priority[tos_idx]);
        }
    }
}

static void irq_handler(void *opaque, int srcnum, int level)
{
    TriCoreIRState *pv = opaque;

    uint32_t src_reg = pv->src_regs[srcnum];

    if (level) {
        if (src_reg & R_SRC_SRR_MASK) {
            src_reg |= R_SRC_IOV_MASK;
            if (qemu_loglevel_mask(CPU_LOG_INT)) {
                qemu_log("tricore_ir: SRC #%d overflow\n", srcnum);
            }
        }
        src_reg |= R_SRC_SRR_MASK;
    }
    pv->src_regs[srcnum] = src_reg;

    if (qemu_loglevel_mask(CPU_LOG_INT)) {
        qemu_log("tricore_ir: SRC #%d level %d\n", srcnum, level);
    }

    irq_evaluate(opaque);
}

static void tricore_ir_irq_acknowledge(TriCoreIRState *s, uint16_t irq, uint8_t vm)
{
    uint32_t src_reg;

    if (!s || irq >= s->num_irqs || vm >= ARRAY_SIZE(s->lwsr)) {
        return;
    }

    /* Capture LWSR into LASR before clearing */
    s->lasr = s->lwsr[vm] | FIELD_DP32(0, LASR, ENTER, 1);
    s->lasr_per_isp[vm] = s->lasr;

    src_reg = s->src_regs[irq];
    src_reg &= ~R_SRC_SRR_MASK;
    s->src_regs[irq] = src_reg;

    if (FIELD_EX32(s->lwsr[vm], LWSR, ID) == irq) {
        irq_evaluate(s);
    }
}

static void irq_acknowledge(void *opaque, int isp, int level)
{
    TriCoreIRState *s = opaque;

    if (level && (s->lwsr[isp] & R_LWSR_VALID_MASK)) {
        tricore_ir_irq_acknowledge(s, FIELD_EX32(s->lwsr[isp], LWSR, ID), isp);
    }
}

static uint64_t tricore_ir_src_regs_read(void *opaque, hwaddr offset,
                                         unsigned size)
{
    TriCoreIRState *s = (TriCoreIRState *)opaque;
    hwaddr srcnum = offset >> 2;

    if (srcnum < s->num_irqs) {
        return s->src_regs[srcnum] >> ((offset & 3) * 8);
    }

    return 0;
}

static void tricore_ir_src_regs_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size)
{
    TriCoreIRState *s = (TriCoreIRState *)opaque;
    hwaddr srcnum = offset >> 2;

    if (srcnum >= s->num_irqs) {
        if (qemu_loglevel_mask(CPU_LOG_INT)) {
            qemu_log(
                "tricore_ir: write to unmapped SRC offset 0x" HWADDR_FMT_plx
                "\n",
                offset);
        }
        return;
    }

    unsigned shift = (offset & 3) * 8;
    uint32_t access_mask = size == 4 ? UINT32_MAX : (1u << (size * 8)) - 1;
    uint32_t old = s->src_regs[srcnum];
    uint32_t written = (uint32_t)value << shift;
    uint32_t merged = (old & ~(access_mask << shift)) | written;
    uint32_t command_mask = R_SRC_SETR_MASK | R_SRC_CLRR_MASK |
                            R_SRC_IOVCLR_MASK | R_SRC_TC3X_SWSCLR_MASK;
    uint32_t status_mask = R_SRC_SRR_MASK | R_SRC_IOV_MASK |
                           (s->tc4x_mode ? 0 : R_SRC_TC3X_SWS_MASK);
    uint32_t srcc = (merged & ~(command_mask | status_mask)) | (old & status_mask);
    if (written & R_SRC_SETR_MASK) {
        srcc |= R_SRC_SRR_MASK;
        if (!s->tc4x_mode) {
            srcc |= R_SRC_TC3X_SWS_MASK;
        }
    }
    if (written & R_SRC_CLRR_MASK) {
        srcc &= ~R_SRC_SRR_MASK;
    }
    if (written & R_SRC_IOVCLR_MASK) {
        srcc &= ~R_SRC_IOV_MASK;
    }
    if (!s->tc4x_mode && (written & R_SRC_TC3X_SWSCLR_MASK)) {
        srcc &= ~R_SRC_TC3X_SWS_MASK;
    }

    s->src_regs[srcnum] = srcc;

    if (qemu_loglevel_mask(CPU_LOG_INT)) {
        qemu_log("tricore_ir: SRC %lu now %s (SRPN %d)\n", srcnum,
                 (srcc &
                  (s->tc4x_mode ? R_SRC_TC4X_SRE_MASK : R_SRC_TC3X_SRE_MASK)) ?
                     "enabled" :
                     "disabled",
                 FIELD_EX32(srcc, SRC, SRPN));
    }

    irq_evaluate(opaque);
}


static const MemoryRegionOps tricore_ir_src_regs_ops = {
        .read = tricore_ir_src_regs_read,
        .write = tricore_ir_src_regs_write,
        .valid = {.min_access_size = 1, .max_access_size = 4, },
        .endianness = DEVICE_LITTLE_ENDIAN, };

/*
 * IR INT registers (LWSR, LASR, VMEN etc.)
 * LWSR offset: 0x0C00 + z*0x34 + y*4 (z=ICU, y=VM)
 * For single-CPU QEMU: z=0 only
 */
#define IR_INT_LWSR_BASE 0x0C00
#define IR_INT_ICU_STRIDE 0x34
#define IR_INT_LASR_OFF 0x20
#define IR_INT_VMEN_OFF 0x30
#define IR_INT_ID_OFF 0x08

/* Module ID: IR module number 0x00B9, type 0xC0, rev 0x13 */
#define IR_INT_MOD_ID 0x00B9C013

static uint64_t tricore_ir_intregs_read(void *opaque, hwaddr offset,
                                        unsigned size)
{
    TriCoreIRState *s = (TriCoreIRState *)opaque;

    if (offset == IR_INT_ID_OFF) {
        return IR_INT_MOD_ID;
    }

    if (s->tc4x_mode) {
        /* TC4x LWSR: 0x0C00 + z*0x34 + y*4 */
        if (offset >= 0x0C00 && offset < 0x0C00 + 0x34) {
            uint32_t y = (offset - 0x0C00) >> 2;
            if (y < 8) {
                return s->lwsr[y];
            }
        }
        if (offset == 0x0C20) {
            return s->lasr;
        }
        if (offset == 0x0C30) {
            return 0xFF;
        }
    } else {
        /* TC3x LWSR: 0x200 + x*0x10 */
        if (offset >= 0x200 && offset < 0x200 + 0x10 * 8) {
            uint32_t x = (offset - 0x200) / 0x10;
            uint32_t sub = (offset - 0x200) % 0x10;
            if (sub == 0 && x < 8) {
                return s->lwsr[x];
            }
            if (sub == 4 && x < 8) {
                return s->lasr_per_isp[x];
            }
        }
    }

    return 0;
}

static void tricore_ir_intregs_write(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size)
{
    /* LWSR/LASR are read-only from software side */
}

static const MemoryRegionOps tricore_ir_intregs_ops = {
        .read = tricore_ir_intregs_read,
        .write = tricore_ir_intregs_write,
        .valid = {.min_access_size = 4, .max_access_size = 4, },
        .endianness = DEVICE_LITTLE_ENDIAN, };


static void tricore_ir_init(Object *obj)
{
    TriCoreIRState *pv = TRICORE_IR(obj);

    memory_region_init_io(&pv->int_region, OBJECT(pv), &tricore_ir_intregs_ops,
                          pv, "tricore_ir.int", 0x1000);
}

static void tricore_ir_realize(DeviceState *dev, Error **errp)
{
    struct TriCoreIRState *pv = TRICORE_IR(dev);

    if (!pv->num_isps || pv->num_isps > ARRAY_SIZE(pv->lwsr) ||
        !pv->num_irqs || pv->num_irqs > 2048) {
        error_setg(errp, "Invalid TriCore interrupt router dimensions");
        return;
    }

    pv->src_regs = g_malloc0_n(pv->num_irqs, sizeof(uint32_t));
    pv->isp_irqs = g_malloc_n(pv->num_isps, sizeof(qemu_irq));
    memory_region_init_io(&pv->src_region, OBJECT(pv), &tricore_ir_src_regs_ops,
                          pv, "tricore_ir.src",
                          pv->num_irqs * sizeof(uint32_t));
    qdev_init_gpio_in_named(DEVICE(pv), irq_handler, "irq", pv->num_irqs);
    qdev_init_gpio_out_named(DEVICE(pv), pv->isp_irqs, "isp", pv->num_isps);
    qdev_init_gpio_in_named(DEVICE(pv), irq_acknowledge, "ack", pv->num_isps);

    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &pv->int_region);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &pv->src_region);
}

static void tricore_ir_reset(DeviceState *dev)
{
    TriCoreIRState *s = TRICORE_IR(dev);
    unsigned i;

    memset(s->src_regs, 0, s->num_irqs * sizeof(uint32_t));
    memset(s->lwsr, 0, sizeof(s->lwsr));
    s->lasr = 0;
    memset(s->lasr_per_isp, 0, sizeof(s->lasr_per_isp));
    for (i = 0; i < s->num_isps; i++) {
        qemu_set_irq(s->isp_irqs[i], 0);
    }
}

static const Property tricore_ir_properties[] = {
    DEFINE_PROP_BOOL("tc4x-mode", TriCoreIRState, tc4x_mode, false),
    DEFINE_PROP_UINT8("num-isps", TriCoreIRState, num_isps, 1),
    DEFINE_PROP_UINT16("num-irqs", TriCoreIRState, num_irqs, 256),
};

static void tricore_ir_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->user_creatable = false;
    dc->realize = tricore_ir_realize;
    device_class_set_legacy_reset(dc, tricore_ir_reset);
    device_class_set_props(dc, tricore_ir_properties);
}

static TypeInfo tricore_ir_info = {
    .name = "tricore_ir",
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TriCoreIRState),
    .instance_init = tricore_ir_init,
    .class_init = tricore_ir_class_init,
};

static void tricore_ir_register(void)
{
    type_register_static(&tricore_ir_info);
}

type_init(tricore_ir_register)
