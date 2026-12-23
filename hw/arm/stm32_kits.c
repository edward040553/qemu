/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Small polling targets. Only memory, CPU, SysTick, GPIO and console. */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/boot.h"
#include "hw/gpio/stm32l4x5_gpio.h"
#include "hw/char/stm32l4x5_usart.h"
#include "hw/misc/led.h"
#include "system/system.h"
#include "system/address-spaces.h"
#include "hw/arm/stm32_rmii.h"

typedef struct Light {
    char port;
    int pin;
    LEDColor color;
    const char *label;
} Light;

typedef struct Board {
    const char *name;
    const char *cpu;
    uint32_t flash, ram, gpio, console, irq, hz;
    char button_port;
    int button_pin;
    Light lights[4];
} Board;

typedef struct KitClass {
    MachineClass parent;
    const Board *board;
} KitClass;

typedef struct StmKit {
    MachineState parent;
    MemoryRegion flash, alias, sram, axi;
    qemu_irq key;
    bool pressed;
} StmKit;

static const Board kits[] = {
    {
        "STM32F072B Discovery", ARM_CPU_TYPE_NAME("cortex-m0"),
        128 * KiB, 16 * KiB, 0x48000000, 0x40004400, 28, 8000000, 'A', 0,
        {
            { 'C', 6, LED_COLOR_RED, "LD3" },
            { 'C', 7, LED_COLOR_BLUE, "LD6" },
            { 'C', 8, LED_COLOR_ORANGE, "LD4" },
            { 'C', 9, LED_COLOR_GREEN, "LD5" },
        },
    }, {
        "NUCLEO-F767ZI", ARM_CPU_TYPE_NAME("cortex-m7"),
        2 * MiB, 512 * KiB, 0x40020000, 0x40004800, 39, 16000000, 'C', 13,
        {
            { 'B', 0, LED_COLOR_GREEN, "LD1" },
            { 'B', 7, LED_COLOR_BLUE, "LD2" },
            { 'B', 14, LED_COLOR_RED, "LD3" },
        },
    }, {
        "NUCLEO-H753ZI", ARM_CPU_TYPE_NAME("cortex-m7"),
        2 * MiB, 128 * KiB, 0x58020000, 0x40004800, 39, 64000000, 'C', 13,
        {
            { 'B', 0, LED_COLOR_GREEN, "LD1" },
            { 'E', 1, LED_COLOR_YELLOW, "LD2" },
            { 'B', 14, LED_COLOR_RED, "LD3" },
        },
    },
};

static bool key_get(Object *obj, Error **errp)
{
    return ((StmKit *)obj)->pressed;
}

static void key_set(Object *obj, bool level, Error **errp)
{
    StmKit *s = (StmKit *)obj;
    s->pressed = level;
    qemu_set_irq(s->key, level);
}

static void kit_init(MachineState *ms)
{
    StmKit *s = (StmKit *)ms;
    const Board *b = ((KitClass *)MACHINE_GET_CLASS(ms))->board;
    Object *obj = OBJECT(ms);
    MemoryRegion *mem = get_system_memory();
    Clock *clk = clock_new(obj, "sysclk");
    DeviceState *arm = qdev_new(TYPE_ARMV7M);
    DeviceState *uart = qdev_new(TYPE_STM32L4X5_USART);

    clock_set_hz(clk, b->hz);
    memory_region_init_rom(&s->flash, NULL, "kit.flash", b->flash, &error_fatal);
    memory_region_add_subregion(mem, 0x08000000, &s->flash);
    memory_region_init_alias(&s->alias, obj, "kit.boot", &s->flash, 0, b->flash);
    memory_region_add_subregion(mem, 0, &s->alias);
    memory_region_init_ram(&s->sram, NULL, "kit.sram", b->ram, &error_fatal);
    memory_region_add_subregion(mem, 0x20000000, &s->sram);
    if (b == &kits[2]) {
        memory_region_init_ram(&s->axi, NULL, "kit.axi", 512 * KiB, &error_fatal);
        memory_region_add_subregion(mem, 0x24000000, &s->axi);
    }
    object_property_add_child(obj, "armv7m", OBJECT(arm));
    qdev_prop_set_string(arm, "cpu-type", b->cpu);
    qdev_prop_set_uint32(arm, "num-irq", b == kits ? 32 : 160);
    qdev_prop_set_uint8(arm, "num-prio-bits", b == kits ? 2 : 4);
    qdev_connect_clock_in(arm, "cpuclk", clk);
    object_property_set_link(OBJECT(arm), "memory", OBJECT(mem), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(arm), &error_fatal);
    if (b != kits) {
        stm32_attach_rmii(arm, b == &kits[2]);
    }

    for (char c = 'A'; c <= 'F'; c++) {
        g_autofree char *name = g_strdup_printf("gpio%c", c);
        DeviceState *port = qdev_new(TYPE_STM32L4X5_GPIO);

        object_property_add_child(obj, name, OBJECT(port));
        qdev_prop_set_string(port, "name", name + 4);
        qdev_connect_clock_in(port, "clk", clk);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(port), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(port), 0, b->gpio + 0x400 * (c - 'A'));
        if (c == b->button_port) {
            s->key = qdev_get_gpio_in(port, b->button_pin);
            object_property_add_bool(obj, "user-pressed", key_get, key_set);
        }
        for (int i = 0; i < ARRAY_SIZE(b->lights); i++) {
            const Light *l = &b->lights[i];
            if (l->port == c) {
                LEDState *led = led_create_simple(obj, GPIO_POLARITY_ACTIVE_HIGH,
                                                  l->color, l->label);
                qdev_connect_gpio_out(port, l->pin,
                                      qdev_get_gpio_in(DEVICE(led), 0));
            }
        }
    }
    object_property_add_child(obj, "console", OBJECT(uart));
    qdev_prop_set_chr(uart, "chardev", serial_hd(0));
    qdev_connect_clock_in(uart, "clk", clk);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(uart), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(uart), 0, b->console);
    sysbus_connect_irq(SYS_BUS_DEVICE(uart), 0, qdev_get_gpio_in(arm, b->irq));
    armv7m_load_kernel(ARMV7M(arm)->cpu, ms->kernel_filename, 0, b->flash);
}

static void kit_class(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    const Board *b = data;

    ((KitClass *)mc)->board = b;
    mc->desc = b->name;
    mc->init = kit_init;
    mc->default_cpu_type = b->cpu;
    mc->default_ram_size = 0;
    mc->ignore_memory_transaction_failures = true;
}

#define KIT(machine, index) { \
    .name = MACHINE_TYPE_NAME(machine), \
    .parent = TYPE_MACHINE, \
    .class_size = sizeof(KitClass), \
    .instance_size = sizeof(StmKit), \
    .class_init = kit_class, \
    .class_data = &kits[index], \
}
static const TypeInfo kit_types[] = {
    KIT("stm32f072b-disco", 0),
    KIT("nucleo-f767zi", 1),
    KIT("nucleo-h753zi", 2),
};
DEFINE_TYPES(kit_types)
