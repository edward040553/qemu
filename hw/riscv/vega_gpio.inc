/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "hw/core/irq.h"
#include "hw/misc/led.h"
#include "system/reset.h"
#include "qapi/visitor.h"

typedef struct VegaPort {
    MemoryRegion gpio;
    uint32_t out, dir, pull;
    bool key[3];
    int count;
    qemu_irq led[3];
} VegaPort;

static void vega_drive(VegaPort *s)
{
    for (int i = 0; i < 3; i++) {
        qemu_set_irq(s->led[i], ((s->dir & s->out) >> (22 + i)) & 1);
    }
}

static void vega_reset(void *opaque)
{
    VegaPort *s = opaque;
    s->out = s->dir = 0;
    vega_drive(s);
}

static uint64_t vega_read(void *opaque, hwaddr addr, unsigned size)
{
    VegaPort *s = opaque;
    static const unsigned bits[] = { 8, 9, 12 };
    uint32_t in = s->pull;

    switch (addr) {
    case 0:
        return s->out;
    case 0x10:
        for (int i = 0; i < s->count; i++) {
            if (s->key[i]) {
                in &= ~BIT(s->count == 1 ? 0 : bits[i]);
            }
        }
        return (in & ~s->dir) | (s->out & s->dir);
    case 0x14:
        return s->dir;
    default:
        return 0;
    }
}

static void vega_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    VegaPort *s = opaque;
    switch (addr) {
    case 0: s->out = val; break;
    case 4: s->out |= val; break;
    case 8: s->out &= ~val; break;
    case 12: s->out ^= val; break;
    case 0x14: s->dir = val; break;
    default: return;
    }
    vega_drive(s);
}

static const MemoryRegionOps vega_ops = {
    .read = vega_read, .write = vega_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void vega_key(Object *obj, Visitor *v, const char *name, void *opaque,
                     Error **errp)
{
    visit_type_bool(v, name, opaque, errp);
}

static void vega_init(Object *obj)
{
    static const LEDColor color[] = { LED_COLOR_BLUE, LED_COLOR_GREEN, LED_COLOR_RED };
    for (int e = 0; e < 2; e++) {
        VegaPort *s = g_new0(VegaPort, 1);
        memory_region_init_io(&s->gpio, obj, &vega_ops, s,
                              e ? "gpioe" : "gpioa", 0x40);
        memory_region_add_subregion(get_system_memory(),
                                    e ? 0x4100f000 : 0x48020000, &s->gpio);
        s->count = e ? 3 : 1;
        s->pull = e ? BIT(8) | BIT(9) | BIT(12) : 1;
        for (int i = 0; i < s->count; i++) {
            g_autofree char *key = g_strdup_printf("SW%d", 2 + e + i);
            object_property_add(obj, key, "bool", vega_key, vega_key, NULL,
                                &s->key[i]);
        }
        if (!e) {
            for (int i = 0; i < 3; i++) {
                g_autofree char *label = g_strdup_printf("RGB.%c", "BGR"[i]);
                LEDState *led = led_create_simple(obj, GPIO_POLARITY_ACTIVE_HIGH,
                                                  color[i], label);
                s->led[i] = qdev_get_gpio_in(DEVICE(led), 0);
            }
        }
        qemu_register_reset(vega_reset, s);
    }
}
