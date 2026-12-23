/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "hw/core/irq.h"
#include "hw/misc/led.h"
#include "system/reset.h"
#include "net/net.h"

typedef struct JHGPIO {
    MemoryRegion pins;
    uint32_t regs[0x300 / 4];
    qemu_irq ack;
} JHGPIO;

static void jh_reset(void *opaque)
{
    JHGPIO *s = opaque;
    memset(s->regs, 0, sizeof(s->regs));
    for (int i = 0; i < 64; i++) {
        s->regs[(0x54 + i * 8) / 4] = 1;
    }
    qemu_set_irq(s->ack, 0);
}

static uint64_t jh_read(void *opaque, hwaddr addr, unsigned size)
{
    JHGPIO *s = opaque;
    return s->regs[addr / 4];
}

static void jh_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    JHGPIO *s = opaque;
    int i = (0x50 + 43 * 8) / 4;
    s->regs[addr / 4] = val;
    uint32_t dout = s->regs[i], doen = s->regs[i + 1];
    bool enabled = (doen & 255) <= 1 && !((doen ^ (doen >> 31)) & 1);
    bool on = (dout & 255) <= 1 && ((dout ^ (dout >> 31)) & 1);
    qemu_set_irq(s->ack, enabled && on);
}

static const MemoryRegionOps jh_ops = {
    .read = jh_read, .write = jh_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void jh_init(MachineState *ms)
{
    bool module = !strcmp(MACHINE_GET_CLASS(ms)->name, "arvsom");
    JHGPIO *s = g_new0(JHGPIO, 1);
    LEDState *led = led_create_simple(OBJECT(ms), GPIO_POLARITY_ACTIVE_HIGH,
                                      LED_COLOR_GREEN, "ACK");
    DeviceState *eth = qdev_new("jh7100-gmac");

    s->ack = qdev_get_gpio_in(DEVICE(led), 0);
    memory_region_init_io(&s->pins, OBJECT(ms), &jh_ops, s, "jh7100.gpio", 0x300);
    memory_region_add_subregion(get_system_memory(), 0x11910000, &s->pins);
    qemu_register_reset(jh_reset, s);
    qdev_prop_set_uint32(eth, "phy-id", module ? 0x00221620 : 0x4f51751b);
    qdev_prop_set_uint8(eth, "phy-addr", 7);
    qdev_prop_set_uint64(eth, "ddr-size", ms->ram_size);
    qemu_configure_nic_device(eth, true, NULL);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(eth), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(eth), 0, 0x10020000);
}
