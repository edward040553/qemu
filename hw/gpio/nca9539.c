/*
 * NCA9539 16-bit I2C GPIO expander. Registers advance within port pairs.
 * External inputs default high to represent the ZCUP board's idle signals;
 * the chip itself does not supply pull-ups. GPIO output-enable is separate
 * from output level, so an input is not represented as a driven high pin.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/gpio/nca9539.h"
#include "hw/i2c/i2c.h"
#include "hw/core/irq.h"
#include "migration/vmstate.h"
#include "qemu/module.h"

OBJECT_DECLARE_SIMPLE_TYPE(NCA9539State, NCA9539)

struct NCA9539State {
    I2CSlave parent_obj;
    uint8_t regs[8], pointer;
    uint16_t external, sampled;
    bool command, reset_active;
    qemu_irq output[16], enable[16], interrupt;
};

static uint16_t nca9539_pair(NCA9539State *s, unsigned reg)
{
    return s->regs[reg] | (s->regs[reg + 1] << 8);
}

static uint16_t nca9539_pins(NCA9539State *s)
{
    uint16_t direction = nca9539_pair(s, 6);
    return (s->external & direction) | (nca9539_pair(s, 2) & ~direction);
}

static void nca9539_update(NCA9539State *s)
{
    uint16_t direction = nca9539_pair(s, 6);
    uint16_t output = nca9539_pair(s, 2);

    for (unsigned i = 0; i < 16; i++) {
        qemu_set_irq(s->output[i], (output >> i) & 1);
        qemu_set_irq(s->enable[i], !((direction >> i) & 1));
    }
    qemu_set_irq(s->interrupt,
                 !((s->external ^ s->sampled) & direction));
}

static void nca9539_reset(DeviceState *dev)
{
    NCA9539State *s = NCA9539(dev);

    memset(s->regs, 0, sizeof(s->regs));
    s->regs[2] = s->regs[3] = s->regs[6] = s->regs[7] = 0xff;
    s->sampled = s->external;
    s->pointer = 0;
    s->command = true;
    nca9539_update(s);
}

static void nca9539_gpio(void *opaque, int pin, int level)
{
    NCA9539State *s = opaque;
    s->external = (s->external & ~(1U << pin)) | (!!level << pin);
    nca9539_update(s);
}

static void nca9539_reset_pin(void *opaque, int pin, int level)
{
    NCA9539State *s = opaque;
    s->reset_active = !level;
    if (!level) {
        nca9539_reset(DEVICE(s));
    }
}

static int nca9539_event(I2CSlave *dev, enum i2c_event event)
{
    NCA9539State *s = NCA9539(dev);
    if (event == I2C_START_SEND) {
        s->command = true;
    }
    return s->reset_active ? 1 : 0;
}

static int nca9539_send(I2CSlave *dev, uint8_t data)
{
    NCA9539State *s = NCA9539(dev);
    if (s->reset_active) {
        return 1;
    }
    if (s->command) {
        if (data > 7) {
            return 1;
        }
        s->pointer = data;
        s->command = false;
    } else {
        if (s->pointer >= 2) {
            s->regs[s->pointer] = data;
            nca9539_update(s);
        }
        s->pointer ^= 1;
    }
    return 0;
}

static uint8_t nca9539_recv(I2CSlave *dev)
{
    NCA9539State *s = NCA9539(dev);
    uint8_t data;

    if (s->pointer < 2) {
        unsigned shift = s->pointer * 8;
        uint16_t mask = 0xffU << shift;
        data = (nca9539_pins(s) >> shift) ^ s->regs[4 + s->pointer];
        s->sampled = (s->sampled & ~mask) | (s->external & mask);
        nca9539_update(s);
    } else {
        data = s->regs[s->pointer];
    }
    s->pointer ^= 1;
    return data;
}

static int nca9539_post_load(void *opaque, int version_id)
{
    NCA9539State *s = opaque;
    if (s->pointer > 7) {
        return -EINVAL;
    }
    nca9539_update(s);
    return 0;
}

static const VMStateDescription vmstate_nca9539 = {
    .name = TYPE_NCA9539, .version_id = 1, .minimum_version_id = 1,
    .post_load = nca9539_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_I2C_SLAVE(parent_obj, NCA9539State),
        VMSTATE_UINT8_ARRAY(regs, NCA9539State, 8),
        VMSTATE_UINT8(pointer, NCA9539State),
        VMSTATE_UINT16(external, NCA9539State),
        VMSTATE_UINT16(sampled, NCA9539State),
        VMSTATE_BOOL(command, NCA9539State),
        VMSTATE_BOOL(reset_active, NCA9539State),
        VMSTATE_END_OF_LIST()
    },
};

static void nca9539_init(Object *obj)
{
    NCA9539State *s = NCA9539(obj);
    s->external = 0xffff;
    qdev_init_gpio_in(DEVICE(s), nca9539_gpio, 16);
    qdev_init_gpio_in_named(DEVICE(s), nca9539_reset_pin, "reset-n", 1);
    qdev_init_gpio_out(DEVICE(s), s->output, 16);
    qdev_init_gpio_out_named(DEVICE(s), s->enable, "output-enable", 16);
    qdev_init_gpio_out_named(DEVICE(s), &s->interrupt, "interrupt-n", 1);
}

static void nca9539_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(klass);
    sc->event = nca9539_event;
    sc->send = nca9539_send;
    sc->recv = nca9539_recv;
    device_class_set_legacy_reset(dc, nca9539_reset);
    dc->vmsd = &vmstate_nca9539;
}

static const TypeInfo nca9539_info = {
    .name = TYPE_NCA9539, .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(NCA9539State),
    .instance_init = nca9539_init, .class_init = nca9539_class_init,
};

static void nca9539_register_types(void)
{
    type_register_static(&nca9539_info);
}
type_init(nca9539_register_types)
