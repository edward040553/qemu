/*
 * TC3xx PORT digital GPIO subset. Alternate-function routing, pad electrical
 * characteristics, emergency-stop and access protection are not implemented.
 * Register layout: Infineon TC39xB iLLD IfxPort_regdef.h.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/gpio/tricore_port.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/module.h"

enum {
    PORT_OUT = 0x00, OMR = 0x04, IOCR0 = 0x10, PORT_IN = 0x24,
    OMSR0 = 0x70, OMSR12 = 0x7c, OMCR0 = 0x80, OMCR12 = 0x8c,
    OMSR = 0x90, OMCR = 0x94, ACCEN0 = 0xfc,
};

static uint16_t port_levels(TriCorePortState *s)
{
    uint16_t levels = (s->input_levels & s->input_driven) |
                       (s->pullups & ~s->input_driven);
    unsigned pin;

    for (pin = 0; pin < 16; pin++) {
        uint8_t pc = (s->regs[(IOCR0 / 4) + pin / 4] >>
                      ((pin % 4) * 8)) & 0xf8;
        bool latch = (s->regs[PORT_OUT / 4] >> pin) & 1;

        if (pc == 0x80 || (pc == 0xc0 && !latch)) {
            levels = (levels & ~(1u << pin)) | (latch << pin);
        } else if (pc == 0x10 && !(s->input_driven & (1u << pin))) {
            levels |= 1u << pin;
        } else if (pc == 0x08 && !(s->input_driven & (1u << pin))) {
            levels &= ~(1u << pin);
        }
    }
    return levels;
}

static void port_update(TriCorePortState *s)
{
    uint16_t levels = port_levels(s);
    unsigned pin;

    for (pin = 0; pin < 16; pin++) {
        qemu_set_irq(s->output[pin], (levels >> pin) & 1);
    }
}

static void port_input(void *opaque, int pin, int level)
{
    TriCorePortState *s = opaque;

    s->input_levels = (s->input_levels & ~(1u << pin)) |
                      (!!level << pin);
    s->input_driven |= 1u << pin;
    port_update(s);
}

static bool port_command(hwaddr reg)
{
    return reg == OMR || (reg >= OMSR0 && reg <= OMCR12) ||
           reg == OMSR || reg == OMCR;
}

static uint64_t port_read(void *opaque, hwaddr offset, unsigned size)
{
    TriCorePortState *s = opaque;
    hwaddr reg = offset & ~3;
    uint32_t value;

    if (reg == PORT_IN) {
        value = port_levels(s);
    } else if (port_command(reg)) {
        value = 0;
    } else {
        value = s->regs[reg / 4];
    }
    return (value >> ((offset & 3) * 8)) & ((1ULL << (size * 8)) - 1);
}

static void port_write(void *opaque, hwaddr offset, uint64_t value,
                       unsigned size)
{
    TriCorePortState *s = opaque;
    hwaddr reg = offset & ~3;
    unsigned shift = (offset & 3) * 8;
    uint32_t mask = ((1ULL << (size * 8)) - 1) << shift;
    uint32_t bits = value << shift;
    uint32_t set, clear;

    if (reg == PORT_IN || reg == 0x08) {
        return;
    }
    if (reg == OMR) {
        set = bits & 0xffff;
        clear = bits >> 16;
        /* Both bits set means toggle, not set/clear priority. */
        s->regs[PORT_OUT / 4] = ((s->regs[PORT_OUT / 4] & ~clear) | set) ^
                                (s->regs[PORT_OUT / 4] & set & clear);
    } else if (reg == OMSR || (reg >= OMSR0 && reg <= OMSR12)) {
        uint32_t group = reg == OMSR ? 0xffff :
                         0xfu << (reg - OMSR0);

        s->regs[PORT_OUT / 4] |= bits & group;
    } else if (reg == OMCR || (reg >= OMCR0 && reg <= OMCR12)) {
        uint32_t group = reg == OMCR ? 0xffff :
                         0xfu << (reg - OMCR0);

        s->regs[PORT_OUT / 4] &= ~((bits >> 16) & group);
    } else {
        s->regs[reg / 4] = (s->regs[reg / 4] & ~mask) | (bits & mask);
        if (reg != PORT_OUT && !(reg >= IOCR0 && reg <= 0x1c)) {
            qemu_log_mask(LOG_UNIMP,
                          "tricore-port: offset 0x%" HWADDR_PRIx
                          " stored without peripheral side effects\n", reg);
        }
    }
    s->regs[PORT_OUT / 4] &= 0xffff;
    port_update(s);
}

static const MemoryRegionOps port_ops = {
    .read = port_read,
    .write = port_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4,
               .unaligned = false },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void port_reset(DeviceState *dev)
{
    TriCorePortState *s = TRICORE_PORT(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[ACCEN0 / 4] = UINT32_MAX;
    port_update(s);
}

static int port_post_load(void *opaque, int version_id)
{
    port_update(opaque);
    return 0;
}

static const VMStateDescription port_vmstate = {
    .name = TYPE_TRICORE_PORT,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = port_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, TriCorePortState, 64),
        VMSTATE_UINT16(input_levels, TriCorePortState),
        VMSTATE_UINT16(input_driven, TriCorePortState),
        VMSTATE_END_OF_LIST()
    },
};

static const Property port_properties[] = {
    DEFINE_PROP_UINT16("pullups", TriCorePortState, pullups, 0),
};

static void port_init(Object *obj)
{
    TriCorePortState *s = TRICORE_PORT(obj);

    memory_region_init_io(&s->iomem, obj, &port_ops, s, TYPE_TRICORE_PORT,
                          0x100);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    qdev_init_gpio_in_named(DEVICE(obj), port_input, "input", 16);
    qdev_init_gpio_out_named(DEVICE(obj), s->output, "output", 16);
}

static void port_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    device_class_set_legacy_reset(dc, port_reset);
    dc->vmsd = &port_vmstate;
    device_class_set_props(dc, port_properties);
}

static const TypeInfo port_info = {
    .name = TYPE_TRICORE_PORT,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TriCorePortState),
    .instance_init = port_init,
    .class_init = port_class_init,
};

static void port_register_types(void)
{
    type_register_static(&port_info);
}
type_init(port_register_types)
