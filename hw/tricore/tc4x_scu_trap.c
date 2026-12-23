/*
 * TC4x SCU non-security trap routing (TC4Dx UM v1.1, 35.3.1/35.4.26-31).
 *
 * The window covers TRAPS_CPU only. Security-domain forwarding, PROT/APU,
 * ESR pad logic and the originating SMU reactions are not modeled here.
 * GPIO "trap" inputs use the STAT bit numbers and carry source events after
 * any security-domain gating. Bit 3 is reserved; SWT is software-only.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/core/irq.h"
#include "hw/tricore/tc4x_scu_trap.h"
#include "migration/vmstate.h"
#include "qemu/module.h"

#define TRAP_MASK 0x3f7u
#define INPUT_MASK 0x1f7u

static void scu_trap_outputs(TC4xScuTrapState *s)
{
    for (unsigned n = 0; n < 6; n++) {
        qemu_set_irq(s->nmi[n], !!(s->status & ~s->disable[n]));
    }
}

static void scu_trap_input(void *opaque, int n, int level)
{
    TC4xScuTrapState *s = opaque;
    uint32_t bit = (1u << n) & INPUT_MASK;

    if (level && !(s->input_level & bit)) {
        s->status |= bit;
    }
    s->input_level = (s->input_level & ~bit) | (level ? bit : 0);
    scu_trap_outputs(s);
}

static uint32_t scu_trap_read_word(TC4xScuTrapState *s, hwaddr reg)
{
    if (reg == 0) {
        return s->ctrl;
    }
    if (reg >= 4 && reg < 0x34) {
        return (reg - 4) % 12 == 0 ? s->enable[(reg - 4) / 12] : 0;
    }
    if (reg == 0x34) {
        return s->status;
    }
    if (reg >= 0x38 && reg < 0x50) {
        return s->disable[(reg - 0x38) / 4];
    }
    return 0;
}

static uint64_t scu_trap_read(void *opaque, hwaddr reg, unsigned size)
{
    uint32_t value = scu_trap_read_word(opaque, reg & ~3ULL);

    return (value >> ((reg & 3) * 8)) & (UINT32_MAX >> (32 - size * 8));
}

static void scu_trap_write(void *opaque, hwaddr reg, uint64_t value,
                           unsigned size)
{
    TC4xScuTrapState *s = opaque;
    unsigned shift = (reg & 3) * 8;
    uint32_t mask = (UINT32_MAX >> (32 - size * 8)) << shift;
    uint32_t data;

    reg &= ~3ULL;
    /* SET/CLR read as zero, so partial writes contain only written strobes. */
    data = (scu_trap_read_word(s, reg) & ~mask) | ((value << shift) & mask);
    if (reg == 0) {
        s->ctrl = data & 1;
    } else if (reg >= 4 && reg < 0x34) {
        unsigned group = (reg - 4) / 12;

        switch ((reg - 4) % 12) {
        case 0: s->enable[group] = data & TRAP_MASK; break;
        case 4: s->status |= data & s->enable[group]; break;
        case 8: s->status &= ~(data & s->enable[group]); break;
        }
    } else if (reg >= 0x38 && reg < 0x50) {
        s->disable[(reg - 0x38) / 4] = data & TRAP_MASK;
    }
    scu_trap_outputs(s);
}

static const MemoryRegionOps scu_trap_ops = {
    .read = scu_trap_read, .write = scu_trap_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void scu_trap_reset(DeviceState *dev)
{
    TC4xScuTrapState *s = TC4X_SCU_TRAP(dev);

    s->ctrl = s->status = s->input_level = 0;
    s->enable[0] = TRAP_MASK;
    s->enable[1] = s->enable[2] = s->enable[3] = 0;
    s->disable[0] = 0x1e7; /* CPU0: SMUTP0 and SWT initially enabled */
    for (unsigned n = 1; n < 6; n++) {
        s->disable[n] = TRAP_MASK;
    }
    scu_trap_outputs(s);
}

static int scu_trap_post_load(void *opaque, int version_id)
{
    TC4xScuTrapState *s = opaque;

    if (s->ctrl > 1 || (s->status & ~TRAP_MASK) ||
        (s->input_level & ~INPUT_MASK)) {
        return -EINVAL;
    }
    for (unsigned n = 0; n < 6; n++) {
        if (s->disable[n] & ~TRAP_MASK) {
            return -EINVAL;
        }
    }
    for (unsigned n = 0; n < 4; n++) {
        if (s->enable[n] & ~TRAP_MASK) {
            return -EINVAL;
        }
    }
    scu_trap_outputs(s);
    return 0;
}

static const VMStateDescription vmstate_scu_trap = {
    .name = TYPE_TC4X_SCU_TRAP, .version_id = 1, .minimum_version_id = 1,
    .post_load = scu_trap_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, TC4xScuTrapState),
        VMSTATE_UINT32_ARRAY(enable, TC4xScuTrapState, 4),
        VMSTATE_UINT32(status, TC4xScuTrapState),
        VMSTATE_UINT32_ARRAY(disable, TC4xScuTrapState, 6),
        VMSTATE_UINT32(input_level, TC4xScuTrapState),
        VMSTATE_END_OF_LIST()
    },
};

static void scu_trap_init(Object *obj)
{
    TC4xScuTrapState *s = TC4X_SCU_TRAP(obj);

    memory_region_init_io(&s->mmio, obj, &scu_trap_ops, s, TYPE_TC4X_SCU_TRAP, 0x50);
    sysbus_init_mmio(SYS_BUS_DEVICE(s), &s->mmio);
    qdev_init_gpio_out_named(DEVICE(s), s->nmi, "nmi", 6);
    qdev_init_gpio_in_named(DEVICE(s), scu_trap_input, "trap", 9);
}

static void scu_trap_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_scu_trap;
    device_class_set_legacy_reset(dc, scu_trap_reset);
}

static const TypeInfo scu_trap_info = {
    .name = TYPE_TC4X_SCU_TRAP, .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(TC4xScuTrapState), .instance_init = scu_trap_init,
    .class_init = scu_trap_class_init,
};

static void scu_trap_register_types(void)
{
    type_register_static(&scu_trap_info);
}
type_init(scu_trap_register_types)
