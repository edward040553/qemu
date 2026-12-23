/* SPDX-License-Identifier: GPL-2.0-or-later */
/* MPFS MSS GPIO pins routed by Icicle reference and BeagleV GPIOS designs. */
#include "hw/core/irq.h"
#include "hw/misc/led.h"
#include "system/reset.h"

typedef struct MpfsPins {
    MemoryRegion io;
    bool fire, key[2];
    qemu_irq led[12];
    uint32_t regs[0x3000 / 4];
} MpfsPins;

static void mpfs_drive(MpfsPins *s)
{
    uint32_t value = s->regs[0x2088 / 4];

    for (int i = 0; i < (s->fire ? 12 : 4); i++) {
        unsigned bit = s->fire ? i : 16 + i;
        bool output = (s->regs[0x2000 / 4 + bit] & 5) == 5;
        qemu_set_irq(s->led[i], output && (value & BIT(bit)));
    }
}

static void mpfs_pins_reset(void *opaque)
{
    MpfsPins *s = opaque;
    memset(s->regs, 0, sizeof(s->regs));
    mpfs_drive(s);
}

static uint64_t mpfs_gpio_read(void *opaque, hwaddr addr, unsigned size)
{
    MpfsPins *s = opaque;
    if (addr == 0x84 && s->fire) {
        return s->key[0] ? 0 : BIT(13);
    }
    if (addr == 0x2084 && !s->fire) {
        uint32_t loop = s->regs[0x2088 / 4];
        return ((s->key[0] || (loop & BIT(26))) ? BIT(30) : 0) |
               ((s->key[1] || (loop & BIT(27))) ? BIT(31) : 0);
    }
    return s->regs[addr / 4];
}

static void mpfs_gpio_write(void *opaque, hwaddr addr, uint64_t value, unsigned size)
{
    MpfsPins *s = opaque;
    if ((addr & 0xfff) != 0x84) {
        s->regs[addr / 4] = value;
        mpfs_drive(s);
    }
}

static void mpfs_key(Object *obj, Visitor *v, const char *name, void *opaque,
                     Error **errp)
{
    visit_type_bool(v, name, opaque, errp);
}

static const MemoryRegionOps mpfs_gpio_ops = {
    .read = mpfs_gpio_read, .write = mpfs_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void mpfs_pins_init(Object *obj, bool fire)
{
    MpfsPins *s = g_new0(MpfsPins, 1);

    s->fire = fire;
    memory_region_init_io(&s->io, obj, &mpfs_gpio_ops, s, "mss.gpio", 0x3000);
    memory_region_add_subregion(get_system_memory(), 0x20120000, &s->io);
    for (int i = 0; i < (fire ? 12 : 4); i++) {
        g_autofree char *name = g_strdup_printf(fire ? "USR%d" : "LED%d",
                                                fire ? i : i + 1);
        LEDColor color = fire ? LED_COLOR_BLUE :
                         i < 2 ? LED_COLOR_RED : LED_COLOR_AMBER;
        LEDState *led = led_create_simple(obj, GPIO_POLARITY_ACTIVE_HIGH, color, name);
        s->led[i] = qdev_get_gpio_in(DEVICE(led), 0);
    }
    object_property_add(obj, fire ? "USER" : "SW2", "bool", mpfs_key, mpfs_key,
                        NULL, &s->key[0]);
    if (!fire) {
        object_property_add(obj, "SW3", "bool", mpfs_key, mpfs_key, NULL, &s->key[1]);
    }
    qemu_register_reset(mpfs_pins_reset, s);
}

static void mpfs_ref_class(ObjectClass *oc, const void *data)
{
    MACHINE_CLASS(oc)->desc = data;
}
