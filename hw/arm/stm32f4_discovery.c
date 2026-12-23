/*
 * ST STM32F407G-DISC1 machine
 *
 * Copyright (c) 2022 Felipe Balbi <balbi@kernel.org>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "qemu/error-report.h"
#include "hw/arm/stm32f405_soc.h"
#include "hw/arm/boot.h"

/* stm32f4-discovery implementation is derived from netduinoplus2 */

#include "hw/core/irq.h"
#include "hw/gpio/stm32l4x5_gpio.h"
#include "hw/misc/led.h"

/* User I/O per UM1472 (MB997). F405 and F407 share the Cortex-M4,
 * flash/SRAM layout and USARTs. Ethernet and camera remain unmodelled. */
typedef struct DiscoveryState {
    MachineState parent;
    qemu_irq user;
    bool pressed;
    qemu_irq external;
    bool external_pressed;
} DiscoveryState;

static bool user_get(Object *obj, Error **errp)
{
    return ((DiscoveryState *)obj)->pressed;
}

static void user_set(Object *obj, bool level, Error **errp)
{
    DiscoveryState *s = (DiscoveryState *)obj;

    s->pressed = level;
    qemu_set_irq(s->user, level);
}

static bool external_get(Object *obj, Error **errp)
{
    return ((DiscoveryState *)obj)->external_pressed;
}

static void external_set(Object *obj, bool level, Error **errp)
{
    DiscoveryState *s = (DiscoveryState *)obj;

    s->external_pressed = level;
    qemu_set_irq(s->external, level);
}

static void discovery_gpio(MachineState *machine, STM32F405State *soc,
                           Clock *sysclk)
{
    static const LEDColor colors[] = {
        LED_COLOR_GREEN, LED_COLOR_ORANGE, LED_COLOR_RED, LED_COLOR_BLUE
    };
    static const char *const labels[] = { "LD4", "LD3", "LD5", "LD6" };
    DiscoveryState *s = (DiscoveryState *)machine;

    /* Override the unimplemented ports with the compatible GPIO register
     * model (MODER/IDR/ODR/BSRR) and F4-specific reset values. */
    for (int i = 0; i < 9; i++) {
        DeviceState *port = qdev_new(TYPE_STM32L4X5_GPIO);
        g_autofree char *name = g_strdup_printf("gpio%c", 'A' + i);

        object_property_add_child(OBJECT(machine), name, OBJECT(port));
        qdev_prop_set_string(port, "name", name + 4);
        if (i < 2) {
            qdev_prop_set_uint32(port, "mode-reset", i ? 0x280 : 0xa8000000);
            qdev_prop_set_uint32(port, "ospeed-reset", i ? 0xc0 : 0x0c000000);
            qdev_prop_set_uint32(port, "pupd-reset", i ? 0x100 : 0x64000000);
        }
        qdev_connect_clock_in(port, "clk", sysclk);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(port), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(port), 0,
                                0x40020000 + i * 0x400, 1);
        if (i == 0) {
            s->user = qdev_get_gpio_in(port, 0);
            qdev_connect_gpio_out(port, 0,
                qdev_get_gpio_in(DEVICE(&soc->syscfg), 0));
            object_property_add_bool(OBJECT(machine), "user-pressed",
                                     user_get, user_set);
            if (!strcmp(MACHINE_GET_CLASS(machine)->name, "stm32f4-kit")) {
                LEDState *ext = led_create_simple(OBJECT(machine),
                    GPIO_POLARITY_ACTIVE_HIGH, LED_COLOR_GREEN, "EXT");
                qdev_connect_gpio_out(port, 5, qdev_get_gpio_in(DEVICE(ext), 0));
                s->external = qdev_get_gpio_in(port, 3);
                object_property_add_bool(OBJECT(machine), "external-pressed",
                                         external_get, external_set);
            }
        } else if (i == 3) {
            for (int j = 0; j < ARRAY_SIZE(colors); j++) {
                LEDState *led = led_create_simple(OBJECT(machine),
                    GPIO_POLARITY_ACTIVE_HIGH, colors[j], labels[j]);
                qdev_connect_gpio_out(port, 12 + j,
                                      qdev_get_gpio_in(DEVICE(led), 0));
            }
        }
    }
}

/* Main SYSCLK frequency in Hz (168MHz) */
#define SYSCLK_FRQ 168000000ULL

static void discovery_init(MachineState *machine)
{
    DeviceState *dev;
    Clock *sysclk;

    /* This clock doesn't need migration because it is fixed-frequency */
    sysclk = clock_new(OBJECT(machine), "SYSCLK");
    clock_set_hz(sysclk, SYSCLK_FRQ);

    dev = qdev_new(TYPE_STM32F405_SOC);
    object_property_add_child(OBJECT(machine), "soc", OBJECT(dev));
    qdev_connect_clock_in(dev, "sysclk", sysclk);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    discovery_gpio(machine, STM32F405_SOC(dev), sysclk);
    armv7m_load_kernel(STM32F405_SOC(dev)->armv7m.cpu,
                       machine->kernel_filename,
                       0, FLASH_SIZE);
}

static void discovery_machine_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        ARM_CPU_TYPE_NAME("cortex-m4"),
        NULL
    };

    mc->desc = data ? data : "ST STM32F407G-DISC1 (Cortex-M4)";
    mc->init = discovery_init;
    mc->valid_cpu_types = valid_cpu_types;

    /* SRAM pre-allocated as part of the SoC instantiation */
    mc->default_ram_size = 0;
}

static const TypeInfo discovery_info = {
    .name = MACHINE_TYPE_NAME("stm32f4-discovery"),
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(DiscoveryState),
    .class_init = discovery_machine_init,
};

static void discovery_register(void)
{
    static const TypeInfo kit = {
        .name = MACHINE_TYPE_NAME("stm32f4-kit"),
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(DiscoveryState),
        .class_init = discovery_machine_init,
        .class_data = "Discovery with external PA3 button and PA5 LED",
    };
    type_register_static(&discovery_info);
    type_register_static(&kit);
}
type_init(discovery_register)
