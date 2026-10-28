/*
 * KIT_A2G_TC397_5V_TFT digital board foundation.
 * Board reference: Application Kit TC3X7 V2.0, Infineon, 2018-06.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "elf.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/led.h"
#include "hw/ssi/ssi.h"
#include "hw/tricore/tc39xb_soc.h"
#include "hw/tricore/tricore_virt.h"
#include "system/system.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "system/runstate.h"
#include "net/net.h"
#include "hw/sd/sd.h"
#include "hw/i2c/i2c.h"
#include "system/blockdev.h"

#define TYPE_KIT_TC397_TFT MACHINE_TYPE_NAME("KIT_A2G_TC397_5V_TFT")
OBJECT_DECLARE_SIMPLE_TYPE(KitTC397TFTState, KIT_TC397_TFT)

struct KitTC397TFTState {
    MachineState parent_obj;
    TC39XBSoCState soc;
    DeviceState *tlf;
    bool power_on, rot_low, reset_button, wake_button, alarm_low;
    qemu_irq supply_in, reset_in, alarm_in, alarm_pin;
};

static void kit_supply(void *opaque, int n, int level)
{
    KitTC397TFTState *s = opaque;
    if (s->power_on != !!level) {
        s->power_on = level;
        if (level) {
            tc39xb_soc_set_power(&s->soc, true);
            qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        } else {
            tc39xb_soc_set_power(&s->soc, false);
        }
    }
}
static void kit_rot(void *opaque, int n, int level)
{
    KitTC397TFTState *s = opaque;
    if (s->rot_low != !level) {
        s->rot_low = !level;
        tc39xb_soc_hold_reset(&s->soc, s->rot_low || s->reset_button);
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}
static void kit_reset_button(void *opaque, int n, int level)
{
    KitTC397TFTState *s = opaque;
    if (s->reset_button != !!level) {
        s->reset_button = level;
        tc39xb_soc_hold_reset(&s->soc, s->rot_low || s->reset_button);
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}
static void kit_wake_button(void *opaque, int n, int level)
{
    KitTC397TFTState *s = opaque;
    s->wake_button = level;
    qemu_set_irq(qdev_get_gpio_in_named(s->tlf, "wake", 0),
                 s->wake_button || s->alarm_low);
}
static void kit_alarm(void *opaque, int n, int level)
{
    KitTC397TFTState *s = opaque;
    s->alarm_low = !level;
    qemu_set_irq(s->alarm_pin, level);
    qemu_set_irq(qdev_get_gpio_in_named(s->tlf, "wake", 0),
                 s->wake_button || s->alarm_low);
}
static bool kit_get_reset(Object *obj, Error **errp)
{
    return KIT_TC397_TFT(obj)->reset_button;
}
static void kit_set_reset(Object *obj, bool value, Error **errp)
{
    kit_reset_button(KIT_TC397_TFT(obj), 0, value);
}
static bool kit_get_wake(Object *obj, Error **errp)
{
    return KIT_TC397_TFT(obj)->wake_button;
}
static void kit_set_wake(Object *obj, bool value, Error **errp)
{
    kit_wake_button(KIT_TC397_TFT(obj), 0, value);
}

static void kit_init(MachineState *machine)
{
    KitTC397TFTState *s = KIT_TC397_TFT(machine);
    /* Only banks connected to this board's external components. */
    static const unsigned ports[] = {
        10, 13, 14, 15, 20, 33,
    };
    unsigned i, pin;
    DeviceState *qspi[3];
    SSIBus *qspi_bus[3];
    DeviceState *tft;
    DeviceState *touch;

    s->power_on = true;

    object_initialize_child(OBJECT(machine), "soc", &s->soc, "tc397b-soc");
    DeviceState *geth = tc39xb_soc_get_geth(&s->soc);
    geth->id = g_strdup("eth0");
    qemu_configure_nic_device(geth, true, "tc397-geth");
    qdev_prop_set_chr(tc39xb_soc_get_asclin(&s->soc), "chardev", serial_hd(0));
    qdev_prop_set_uint16(tc39xb_soc_get_port(&s->soc, 13), "pullups", 0x000f);
    sysbus_realize(SYS_BUS_DEVICE(&s->soc), &error_fatal);
    for (i = 0; i < ARRAY_SIZE(qspi); i++) {
        qspi[i] = tc39xb_soc_get_qspi(&s->soc, i);
        qspi_bus[i] = tc39xb_soc_get_qspi_bus(&s->soc, i);
    }

    /* Emulator-only firmware exit helper; not a TC397 on-chip peripheral. */
    DeviceState *helper = qdev_new(TYPE_TRICORE_VIRT);
    object_property_add_child(OBJECT(machine), "test-helper", OBJECT(helper));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(helper), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(helper), 0, 0xbf000000);

    s->tlf = qdev_new("tlf35584");
    object_property_add_child(OBJECT(machine), "power-supply", OBJECT(s->tlf));
    qdev_prop_set_uint8(s->tlf, "cs", 1);
    ssi_realize_and_unref(s->tlf, qspi_bus[2], &error_fatal);
    qdev_connect_gpio_out_named(qspi[2], "cs", 1,
        qdev_get_gpio_in_named(s->tlf, SSI_GPIO_CS, 0));
    s->supply_in = qemu_allocate_irq(kit_supply, s, 0);
    s->reset_in = qemu_allocate_irq(kit_rot, s, 0);
    qdev_connect_gpio_out_named(s->tlf, "uc-enable", 0, s->supply_in);
    qdev_connect_gpio_out_named(s->tlf, "reset-n", 0, s->reset_in);
    object_property_add_bool(OBJECT(machine), "reset-pressed", kit_get_reset, kit_set_reset);
    object_property_add_bool(OBJECT(machine), "wake-pressed", kit_get_wake, kit_set_wake);

    DeviceState *i2c0 = tc39xb_soc_get_i2c(&s->soc, 0);
    DeviceState *rtc = qdev_new("mcp79411");
    object_property_add_child(OBJECT(machine), "rtc", OBJECT(rtc));
    g_autofree char *eui = object_property_get_str(OBJECT(rtc), "eui48", &error_fatal);
    if (!strcmp(eui, "00:00:00:00:00:00")) {
        g_autofree char *mac = object_property_get_str(OBJECT(geth), "mac", &error_fatal);
        object_property_set_str(OBJECT(rtc), "eui48", mac, &error_fatal);
    }
    qdev_realize_and_unref(rtc, qdev_get_child_bus(i2c0, "i2c"), &error_fatal);
    qdev_connect_gpio_out_named(s->tlf, "standby-enable", 0,
        qdev_get_gpio_in_named(rtc, "power", 0));

    /* 5V board: microSD uses QSPI1 SLSO9 (P10.5), not SDMMC. */
    DeviceState *sdspi = qdev_new("ssi-sd");
    object_property_add_child(OBJECT(machine), "sd-spi", OBJECT(sdspi));
    qdev_prop_set_uint8(sdspi, "cs", 9);
    qdev_prop_set_bit(sdspi, "bit-serial", true);
    ssi_realize_and_unref(sdspi, qspi_bus[1], &error_fatal);
    qdev_connect_gpio_out_named(qspi[1], "cs", 9,
        qdev_get_gpio_in_named(sdspi, SSI_GPIO_CS, 0));
    DriveInfo *sdimage = drive_get(IF_SD, 0, 0);
    DeviceState *sdcard = qdev_new(TYPE_SD_CARD_SPI);
    object_property_add_child(OBJECT(machine), "sd-card", OBJECT(sdcard));
    qdev_prop_set_drive_err(sdcard, "drive",
        sdimage ? blk_by_legacy_dinfo(sdimage) : NULL, &error_fatal);
    qdev_realize_and_unref(sdcard, qdev_get_child_bus(sdspi, "sd-bus"),
                            &error_fatal);

    tft = qdev_new("tc397-tft");
    object_property_add_child(OBJECT(machine), "tft", OBJECT(tft));
    qdev_prop_set_uint8(tft, "cs", 8);
    ssi_realize_and_unref(tft, qspi_bus[0], &error_fatal);
    qdev_connect_gpio_out_named(qspi[0], "cs", 8,
        qdev_get_gpio_in_named(tft, SSI_GPIO_CS, 0));

    touch = qdev_new("ads7843");
    object_property_add_child(OBJECT(machine), "touch", OBJECT(touch));
    qdev_prop_set_uint8(touch, "cs", 9);
    ssi_realize_and_unref(touch, qspi_bus[0], &error_fatal);
    qdev_connect_gpio_out_named(qspi[0], "cs", 9,
        qdev_get_gpio_in_named(touch, SSI_GPIO_CS, 0));

    for (i = 0; i < ARRAY_SIZE(ports); i++) {
        DeviceState *port = tc39xb_soc_get_port(&s->soc, ports[i]);

        if (ports[i] == 33) {
            s->alarm_pin = qdev_get_gpio_in_named(port, "input", 7);
            s->alarm_in = qemu_allocate_irq(kit_alarm, s, 0);
            qdev_connect_gpio_out_named(rtc, "mfp", 0, s->alarm_in);
            qemu_set_irq(s->alarm_in, 1);
            qdev_connect_gpio_out_named(s->tlf, "ss1", 0,
                qdev_get_gpio_in_named(port, "input", 9));
            qdev_connect_gpio_out_named(port, "output", 8,
                qdev_get_gpio_in_named(s->tlf, "error", 0));
        }
        if (ports[i] == 10) {
            qemu_irq detect = qdev_get_gpio_in_named(port, "input", 7);
            qdev_connect_gpio_out_named(sdspi, "card-detect", 0, detect);
            qemu_set_irq(detect,
                !sdbus_get_inserted(SD_BUS(qdev_get_child_bus(sdspi, "sd-bus"))));
        }
        if (ports[i] == 14) {
            qdev_connect_gpio_out_named(port, "output", 3,
                qdev_get_gpio_in_named(s->tlf, "wdi", 0));
        }
        if (ports[i] == 15) {
            qdev_connect_gpio_out_named(port, "output", 0,
                qdev_get_gpio_in_named(tft, "backlight", 0));
        }
        if (ports[i] == 20) {
            qdev_connect_gpio_out_named(s->tlf, "int-n", 0,
                qdev_get_gpio_in_named(port, "input", 0));
            qdev_connect_gpio_out_named(touch, "penirq", 0,
                qdev_get_gpio_in_named(port, "input", 9));
        }
        if (ports[i] == 13) {
            for (pin = 0; pin < 4; pin++) {
                g_autofree char *label = g_strdup_printf("D%u", 107 + pin);
                LEDState *led = led_create_simple(OBJECT(machine),
                    GPIO_POLARITY_ACTIVE_LOW, LED_COLOR_BLUE, label);

                qdev_connect_gpio_out_named(port, "output", pin,
                                            qdev_get_gpio_in(DEVICE(led), 0));
            }
        }
    }

    if (machine->kernel_filename) {
        uint64_t entry;
        ssize_t size = load_elf(machine->kernel_filename, NULL, NULL, NULL,
                                &entry, NULL, NULL, NULL, ELFDATA2LSB,
                                EM_TRICORE, 1, 0);

        if (size <= 0 || entry > UINT32_MAX) {
            error_report("KIT_TC397_TFT: invalid TriCore ELF '%s'",
                         machine->kernel_filename);
            exit(EXIT_FAILURE);
        }
        tc39xb_soc_set_boot_address(&s->soc, entry);

    }
}

static void kit_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    static const char * const valid_cpu_types[] = {
        TRICORE_CPU_TYPE_NAME("tc37x"), NULL,
    };

    mc->desc = "Infineon KIT_A2G_TC397_5V_TFT (partial digital model)";
    mc->init = kit_init;
    mc->default_cpu_type = TRICORE_CPU_TYPE_NAME("tc37x");
    mc->valid_cpu_types = valid_cpu_types;
    mc->min_cpus = TC397_NUM_CPUS;
    mc->max_cpus = TC397_NUM_CPUS;
    mc->default_cpus = TC397_NUM_CPUS;
    mc->default_nic = "tc397-geth";
    static GlobalProperty board_defaults[] = {
        { "tc397-geth", "phy-address", "1" },
    };
    compat_props_add(mc->compat_props, board_defaults, ARRAY_SIZE(board_defaults));
    mc->no_floppy = true;
    mc->no_cdrom = true;
    mc->no_parallel = true;
}

static const TypeInfo kit_info = {
    .name = TYPE_KIT_TC397_TFT,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(KitTC397TFTState),
    .class_init = kit_class_init,
};

static void kit_register_types(void)
{
    type_register_static(&kit_info);
}
type_init(kit_register_types)
