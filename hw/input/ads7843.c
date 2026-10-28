/*
 * ADS7843 touch controller, bit-serial protocol and injected 12-bit inputs.
 * Source: TI SBAS090B, figures 5/6 and control/power-down tables.
 * Analogue settling/noise, BUSY electrical edges and calibration are pending.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/ssi/ssi.h"
#include "hw/core/irq.h"
#include "qemu/module.h"
#include "qemu/log.h"
#include "ui/input.h"
#include "migration/vmstate.h"

#define TYPE_ADS7843 "ads7843"
OBJECT_DECLARE_SIMPLE_TYPE(ADS7843State, ADS7843)

struct ADS7843State {
    SSIPeripheral parent_obj;
    QemuInputHandlerState *input;
    qemu_irq penirq;
    uint16_t x, y, aux3, aux4, result;
    uint8_t command, command_bits, power;
    unsigned output_bits;
    bool pressed;
};

static void touch_irq(ADS7843State *s)
{
    qemu_set_irq(s->penirq, !(s->pressed && s->power == 0 &&
                            s->output_bits == 0));
}

static void touch_convert(ADS7843State *s)
{
    uint16_t value;
    unsigned channel = (s->command >> 4) & 7;

    switch (channel) {
    case 1:
        value = s->y;
        break;
    case 5:
        value = s->x;
        break;
    case 2:
        value = s->aux3;
        break;
    case 6:
        value = s->aux4;
        break;
    default:
        value = 0;
        qemu_log_mask(LOG_UNIMP, "ads7843: input channel %u not wired\n", channel);
        break;
    }
    s->power = s->command & 3;
    if (s->command & 8) {
        value &= 0xff0;
        s->output_bits = 12;
    } else {
        s->output_bits = 16;
    }
    /* One leading null bit, then result, then three zero padding clocks. */
    s->result = (value & 0xfff) << 3;
    touch_irq(s);
}

static uint32_t touch_transfer(SSIPeripheral *dev, uint32_t bit)
{
    ADS7843State *s = ADS7843(dev);
    unsigned output = s->output_bits ? (s->result >> 15) & 1 : 0;

    if (s->output_bits) {
        s->result <<= 1;
        s->output_bits--;
        if (!s->output_bits) {
            touch_irq(s);
        }
    }
    /* A new control byte can overlap an outgoing conversion result. */
    if (s->command_bits || (bit & 1)) {
        s->command = (s->command << 1) | (bit & 1);
        if (++s->command_bits == 8) {
            touch_convert(s);
            s->command_bits = 0;
        }
    }
    return output;
}

static int touch_cs(SSIPeripheral *dev, bool level)
{
    ADS7843State *s = ADS7843(dev);

    if (level) {
        s->command = s->command_bits = s->output_bits = s->result = 0;
        touch_irq(s);
    }
    return 0;
}

static void touch_x(void *opaque, int line, int level)
{
    ADS7843(opaque)->x = MIN(4095, MAX(0, level));
}

static void touch_y(void *opaque, int line, int level)
{
    ADS7843(opaque)->y = MIN(4095, MAX(0, level));
}

static void touch_pen(void *opaque, int line, int level)
{
    ADS7843State *s = opaque;

    s->pressed = !!level;
    touch_irq(s);
}

static void touch_input(DeviceState *dev, QemuConsole *src, QemuInputEvent *event)
{
    ADS7843State *s = ADS7843(dev);

    if (event->type == INPUT_EVENT_KIND_ABS) {
        InputMoveEvent *move = &event->abs;
        unsigned value = (uint64_t)MIN(INPUT_EVENT_ABS_MAX,
                        MAX(0, move->value)) * 4095 / INPUT_EVENT_ABS_MAX;

        if (move->axis == INPUT_AXIS_X) {
            s->x = value;
        } else if (move->axis == INPUT_AXIS_Y) {
            s->y = value;
        }
    } else if (event->type == INPUT_EVENT_KIND_BTN &&
               event->btn.button == INPUT_BUTTON_LEFT) {
        s->pressed = event->btn.down;
        touch_irq(s);
    }
}

static const QemuInputHandler touch_handler = {
    .name = "TC397 ADS7843 touchscreen",
    .mask = INPUT_EVENT_MASK_BTN | INPUT_EVENT_MASK_ABS,
    .event = touch_input,
};

static void touch_realize(SSIPeripheral *dev, Error **errp)
{
    ADS7843State *s = ADS7843(dev);

    qdev_init_gpio_out_named(DEVICE(dev), &s->penirq, "penirq", 1);
    qdev_init_gpio_in_named(DEVICE(dev), touch_x, "x", 1);
    qdev_init_gpio_in_named(DEVICE(dev), touch_y, "y", 1);
    qdev_init_gpio_in_named(DEVICE(dev), touch_pen, "pen", 1);
    s->input = qemu_input_handler_register(DEVICE(dev), &touch_handler);
    qemu_input_handler_activate(s->input);
}

static void touch_reset(DeviceState *dev)
{
    ADS7843State *s = ADS7843(dev);

    s->power = s->command_bits = s->output_bits = s->command = s->result = 0;
    /* A board reset does not move or release the external pointer. */
    touch_irq(s);
}

static void touch_finalize(Object *obj)
{
    ADS7843State *s = ADS7843(obj);

    if (s->input) {
        qemu_input_handler_unregister(s->input);
    }
}

static const VMStateDescription touch_vmstate = {
    .name = TYPE_ADS7843,
    .unmigratable = true,
};

static void touch_class_init(ObjectClass *oc, const void *data)
{
    SSIPeripheralClass *sc = SSI_PERIPHERAL_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);

    sc->realize = touch_realize;
    sc->transfer = touch_transfer;
    sc->set_cs = touch_cs;
    sc->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(dc, touch_reset);
    dc->vmsd = &touch_vmstate;
}

static const TypeInfo touch_info = {
    .name = TYPE_ADS7843, .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(ADS7843State), .class_init = touch_class_init,
    .instance_finalize = touch_finalize,
};

static void touch_register_types(void)
{
    type_register_static(&touch_info);
}
type_init(touch_register_types)
