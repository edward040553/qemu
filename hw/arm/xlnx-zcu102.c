/*
 * Xilinx ZynqMP ZCU102 board
 *
 * Copyright (C) 2015 Xilinx Inc
 * Written by Peter Crosthwaite <peter.crosthwaite@xilinx.com>
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the
 * Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
 * for more details.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/arm/xlnx-zynqmp.h"
#include "hw/arm/boot.h"
#include "hw/core/boards.h"
#include "qemu/error-report.h"
#include "qemu/log.h"
#include "system/device_tree.h"
#include "qom/object.h"
#include "net/can_emu.h"
#include "chardev/char-fe.h"
#include "hw/misc/led.h"
#include "hw/core/irq.h"
#include "system/address-spaces.h"
#include "system/reset.h"

struct XlnxZCU102 {
    MachineState parent_obj;

    XlnxZynqMPState soc;

    bool secure;
    bool virt;

    CanBusState *canbus[XLNX_ZYNQMP_NUM_CAN];

    struct arm_boot_info binfo;
    MemoryRegion gpio;
    qemu_irq ds50;
    uint32_t data, dir, oen;
    bool sw19;
    CanBusClientState transceiver;
    CharFrontend bridge;
    uint8_t wire[16];
    unsigned used;
};

#define TYPE_ZCU102_MACHINE   MACHINE_TYPE_NAME("xlnx-zcu102")
OBJECT_DECLARE_SIMPLE_TYPE(XlnxZCU102, ZCU102_MACHINE)


/* ZCU PS wiring, UG1182, UG1267 and UG1244. PL pins require a bitstream. */
#define SW19 BIT(22)
#define DS50 BIT(23)

static void zcu_drive(XlnxZCU102 *s)
{
    qemu_set_irq(s->ds50, !!(s->data & s->dir & s->oen & DS50));
}

static bool zcu_button_get(Object *obj, Error **errp)
{
    return ZCU102_MACHINE(obj)->sw19;
}

static void zcu_button_set(Object *obj, bool value, Error **errp)
{
    ZCU102_MACHINE(obj)->sw19 = value;
}

static uint64_t zcu_gpio_read(void *opaque, hwaddr off, unsigned size)
{
    XlnxZCU102 *s = opaque;

    switch (off) {
    case 0x40: return s->data;
    case 0x60: return (s->data & s->dir & s->oen & DS50) |
                      (s->sw19 && !(s->dir & SW19) ? SW19 : 0);
    case 0x204: return s->dir;
    case 0x208: return s->oen;
    default: return 0;
    }
}

static void zcu_gpio_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    XlnxZCU102 *s = opaque;
    uint32_t mask;

    switch (off) {
    case 0:
    case 4:
        mask = (~(v >> 16) & 0xffff) << (off * 4);
        s->data = (s->data & ~mask) | ((v << (off * 4)) & mask);
        break;
    case 0x40: s->data = v; break;
    case 0x204: s->dir = v; break;
    case 0x208: s->oen = v; break;
    }
    zcu_drive(s);
}

static const MemoryRegionOps zcu_gpio_ops = {
    .read = zcu_gpio_read, .write = zcu_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void zcu_gpio_reset(void *opaque)
{
    XlnxZCU102 *s = opaque;
    s->data = s->dir = s->oen = 0;
    zcu_drive(s);
}

/* J98 Classic CAN transport: big-endian id with EFF/RTR, DLC, 3 zero
 * bytes, 8 data bytes. A chardev represents the external transceiver. */
static bool zcu_can_ready(CanBusClientState *client)
{
    return true;
}

static ssize_t zcu_can_out(CanBusClientState *client,
                           const qemu_can_frame *frames, size_t n)
{
    XlnxZCU102 *s = container_of(client, XlnxZCU102, transceiver);

    for (size_t i = 0; i < n; i++) {
        const qemu_can_frame *f = &frames[i];
        uint8_t buf[16] = { 0 };

        /* xlnx-zynqmp-can passes raw FIFO identifiers and LE data words. */
        uint32_t raw = f->can_id;
        uint32_t id = raw >> 21;

        if (raw & BIT(19)) {
            id = QEMU_CAN_EFF_FLAG | (id << 18) | ((raw >> 1) & 0x3ffff);
        }
        if (raw & (raw & BIT(19) ? 1 : BIT(20))) {
            id |= QEMU_CAN_RTR_FLAG;
        }
        if (f->can_dlc > 8) {
            continue;
        }
        stl_be_p(buf, id);
        buf[4] = f->can_dlc;
        if (!(id & QEMU_CAN_RTR_FLAG)) {
            for (int j = 0; j < buf[4]; j++) {
                buf[8 + j] = f->data[j ^ 3];
            }
        }
        qemu_chr_fe_write_all(&s->bridge, buf, sizeof(buf));
    }
    return n;
}

static CanBusClientInfo zcu_can_info = {
    .can_receive = zcu_can_ready, .receive = zcu_can_out,
};

static int zcu_can_space(void *opaque)
{
    XlnxZCU102 *s = opaque;
    return sizeof(s->wire) - s->used;
}

static void zcu_can_in(void *opaque, const uint8_t *buf, int len)
{
    XlnxZCU102 *s = opaque;

    if (len <= 0 || len > zcu_can_space(s)) {
        return;
    }
    memcpy(s->wire + s->used, buf, len);
    s->used += len;
    if (s->used == sizeof(s->wire)) {
        qemu_can_frame f = { .can_id = ldl_be_p(s->wire), .can_dlc = s->wire[4] };

        s->used = 0;
        if (f.can_dlc <= 8 && !(f.can_id & QEMU_CAN_ERR_FLAG) &&
            ((f.can_id & QEMU_CAN_EFF_FLAG) ||
             !(f.can_id & ~(QEMU_CAN_SFF_MASK | QEMU_CAN_RTR_FLAG)))) {
            uint32_t id = f.can_id & QEMU_CAN_EFF_MASK;
            bool rtr = f.can_id & QEMU_CAN_RTR_FLAG;

            if (f.can_id & QEMU_CAN_EFF_FLAG) {
                f.can_id = ((id >> 18) << 21) | BIT(20) | BIT(19) |
                           ((id & 0x3ffff) << 1) | rtr;
            } else {
                f.can_id = (id << 21) | (rtr ? BIT(20) : 0);
            }
            for (int i = 0; !rtr && i < f.can_dlc; i++) {
                f.data[i ^ 3] = s->wire[8 + i];
            }
            can_bus_client_send(&s->transceiver, &f, 1);
        }
    }
}

static void zcu_wiring(XlnxZCU102 *s)
{
    Object *obj = OBJECT(s);
    Chardev *can1 = qemu_chr_find("can1");

    if (strcmp(MACHINE_GET_CLASS(s)->name, "zcu104-ps")) {
        LEDState *led = led_create_simple(obj, GPIO_POLARITY_ACTIVE_HIGH,
                                          LED_COLOR_GREEN, "DS50");
        s->ds50 = qdev_get_gpio_in(DEVICE(led), 0);
        object_property_add_bool(obj, "sw19", zcu_button_get, zcu_button_set);
        memory_region_init_io(&s->gpio, obj, &zcu_gpio_ops, s,
                              "ps.gpio", 0x1000);
        memory_region_add_subregion(get_system_memory(), 0xff0a0000, &s->gpio);
        qemu_register_reset(zcu_gpio_reset, s);
    }
    if (can1) {
        if (!s->canbus[1]) {
            error_report("J98 requires canbus1");
            exit(1);
        }
        qemu_chr_fe_init(&s->bridge, can1, &error_fatal);
        s->transceiver.info = &zcu_can_info;
        can_bus_insert_client(s->canbus[1], &s->transceiver);
        qemu_chr_fe_set_handlers(&s->bridge, zcu_can_space, zcu_can_in,
                                 NULL, NULL, s, NULL, true);
    }
}

static void zcu_ps_class(ObjectClass *oc, const void *data)
{
    MACHINE_CLASS(oc)->desc = data;
}

#define ZCU_PS(id, desc) { .name = MACHINE_TYPE_NAME(id), \
    .parent = TYPE_ZCU102_MACHINE, .class_init = zcu_ps_class, .class_data = desc }

static const TypeInfo zcu_boards[] = {
    ZCU_PS("zcu102-ps", "ZCU102 XCZU9EG PS peripherals"),
    ZCU_PS("zcu104-ps", "ZCU104 XCZU7EV PS peripherals"),
    ZCU_PS("zcu106-ps", "ZCU106 XCZU7EV PS peripherals"),
};

static bool zcu102_get_secure(Object *obj, Error **errp)
{
    XlnxZCU102 *s = ZCU102_MACHINE(obj);

    return s->secure;
}

static void zcu102_set_secure(Object *obj, bool value, Error **errp)
{
    XlnxZCU102 *s = ZCU102_MACHINE(obj);

    s->secure = value;
}

static bool zcu102_get_virt(Object *obj, Error **errp)
{
    XlnxZCU102 *s = ZCU102_MACHINE(obj);

    return s->virt;
}

static void zcu102_set_virt(Object *obj, bool value, Error **errp)
{
    XlnxZCU102 *s = ZCU102_MACHINE(obj);

    s->virt = value;
}

static void zcu102_modify_dtb(const struct arm_boot_info *binfo, void *fdt)
{
    XlnxZCU102 *s = container_of(binfo, XlnxZCU102, binfo);
    bool method_is_hvc;
    char **node_path;
    const char *r;
    int prop_len;
    int i;

    /* If EL3 is enabled, we keep all firmware nodes active.  */
    if (!s->secure) {
        node_path = qemu_fdt_node_path(fdt, NULL, "xlnx,zynqmp-firmware",
                                       &error_fatal);

        for (i = 0; node_path && node_path[i]; i++) {
            r = qemu_fdt_getprop(fdt, node_path[i], "method", &prop_len, NULL);
            method_is_hvc = r && !strcmp("hvc", r);

            /* Allow HVC based firmware if EL2 is enabled.  */
            if (method_is_hvc && s->virt) {
                continue;
            }
            qemu_fdt_setprop_string(fdt, node_path[i], "status", "disabled");
        }
        g_strfreev(node_path);
    }
}

static void bbram_attach_drive(XlnxBBRam *dev)
{
    DriveInfo *dinfo;
    BlockBackend *blk;

    dinfo = drive_get_by_index(IF_PFLASH, 2);
    blk = dinfo ? blk_by_legacy_dinfo(dinfo) : NULL;
    if (blk) {
        qdev_prop_set_drive(DEVICE(dev), "drive", blk);
    }
}

static void efuse_attach_drive(XlnxEFuse *dev)
{
    DriveInfo *dinfo;
    BlockBackend *blk;

    dinfo = drive_get_by_index(IF_PFLASH, 3);
    blk = dinfo ? blk_by_legacy_dinfo(dinfo) : NULL;
    if (blk) {
        qdev_prop_set_drive(DEVICE(dev), "drive", blk);
    }
}

static void xlnx_zcu102_init(MachineState *machine)
{
    XlnxZCU102 *s = ZCU102_MACHINE(machine);
    int i;
    uint64_t ram_size = machine->ram_size;

    /* Create the memory region to pass to the SoC */
    if (ram_size > XLNX_ZYNQMP_MAX_RAM_SIZE) {
        error_report("ERROR: RAM size 0x%" PRIx64 " above max supported of "
                     "0x%llx", ram_size,
                     XLNX_ZYNQMP_MAX_RAM_SIZE);
        exit(1);
    }

    if (ram_size < 0x08000000) {
        qemu_log("WARNING: RAM size 0x%" PRIx64 " is small for ZCU102",
                 ram_size);
    }

    object_initialize_child(OBJECT(machine), "soc", &s->soc, TYPE_XLNX_ZYNQMP);

    if (machine->audiodev) {
        qdev_prop_set_string(DEVICE(&s->soc.dp), "audiodev", machine->audiodev);
    }

    object_property_set_link(OBJECT(&s->soc), "ddr-ram", OBJECT(machine->ram),
                             &error_abort);
    object_property_set_bool(OBJECT(&s->soc), "secure", s->secure,
                             &error_fatal);
    object_property_set_bool(OBJECT(&s->soc), "virtualization", s->virt,
                             &error_fatal);

    for (i = 0; i < XLNX_ZYNQMP_NUM_CAN; i++) {
        gchar *bus_name = g_strdup_printf("canbus%d", i);

        object_property_set_link(OBJECT(&s->soc), bus_name,
                                 OBJECT(s->canbus[i]), &error_fatal);
        g_free(bus_name);
    }

    s->soc.ps_board = strcmp(object_get_typename(OBJECT(machine)),
                             TYPE_ZCU102_MACHINE) != 0;
    qdev_realize(DEVICE(&s->soc), NULL, &error_fatal);
    if (s->soc.ps_board) {
        zcu_wiring(s);
    }

    /* Attach bbram backend, if given */
    bbram_attach_drive(&s->soc.bbram);

    /* Attach efuse backend, if given */
    efuse_attach_drive(&s->soc.efuse);

    /* Create and plug in the SD cards */
    for (i = 0; i < XLNX_ZYNQMP_NUM_SDHCI; i++) {
        BusState *bus;
        DriveInfo *di = drive_get(IF_SD, 0, i);
        BlockBackend *blk = di ? blk_by_legacy_dinfo(di) : NULL;
        DeviceState *carddev;
        char *bus_name;

        bus_name = g_strdup_printf("sd-bus%d", i);
        bus = qdev_get_child_bus(DEVICE(&s->soc), bus_name);
        g_free(bus_name);
        if (!bus) {
            error_report("No SD bus found for SD card %d", i);
            exit(1);
        }
        carddev = qdev_new(TYPE_SD_CARD);
        qdev_prop_set_drive_err(carddev, "drive", blk, &error_fatal);
        qdev_realize_and_unref(carddev, bus, &error_fatal);
    }

    for (i = 0; i < XLNX_ZYNQMP_NUM_SPIS; i++) {
        BusState *spi_bus;
        DeviceState *flash_dev;
        qemu_irq cs_line;
        DriveInfo *dinfo = drive_get(IF_MTD, 0, i);
        gchar *bus_name = g_strdup_printf("spi%d", i);

        spi_bus = qdev_get_child_bus(DEVICE(&s->soc), bus_name);
        g_free(bus_name);

        flash_dev = qdev_new("sst25wf080");
        if (dinfo) {
            qdev_prop_set_drive_err(flash_dev, "drive",
                                    blk_by_legacy_dinfo(dinfo), &error_fatal);
        }
        qdev_prop_set_uint8(flash_dev, "cs", i);
        qdev_realize_and_unref(flash_dev, spi_bus, &error_fatal);

        cs_line = qdev_get_gpio_in_named(flash_dev, SSI_GPIO_CS, 0);

        sysbus_connect_irq(SYS_BUS_DEVICE(&s->soc.spi[i]), 1, cs_line);
    }

    for (i = 0; i < XLNX_ZYNQMP_NUM_QSPI_FLASH; i++) {
        BusState *spi_bus;
        DeviceState *flash_dev;
        qemu_irq cs_line;
        DriveInfo *dinfo = drive_get(IF_MTD, 0, XLNX_ZYNQMP_NUM_SPIS + i);
        int bus = i / XLNX_ZYNQMP_NUM_QSPI_BUS_CS;
        gchar *bus_name = g_strdup_printf("qspi%d", bus);

        spi_bus = qdev_get_child_bus(DEVICE(&s->soc), bus_name);
        g_free(bus_name);

        flash_dev = qdev_new("n25q512a11");
        if (dinfo) {
            qdev_prop_set_drive_err(flash_dev, "drive",
                                    blk_by_legacy_dinfo(dinfo), &error_fatal);
        }
        qdev_prop_set_uint8(flash_dev, "cs", i);
        qdev_realize_and_unref(flash_dev, spi_bus, &error_fatal);

        cs_line = qdev_get_gpio_in_named(flash_dev, SSI_GPIO_CS, 0);

        sysbus_connect_irq(SYS_BUS_DEVICE(&s->soc.qspi), i + 1, cs_line);
    }

    /* TODO create and connect IDE devices for ide_drive_get() */

    s->binfo.ram_size = ram_size;
    s->binfo.loader_start = 0;
    s->binfo.modify_dtb = zcu102_modify_dtb;
    s->binfo.psci_conduit = QEMU_PSCI_CONDUIT_SMC;
    arm_load_kernel(s->soc.boot_cpu_ptr, machine, &s->binfo);
}

static void xlnx_zcu102_machine_instance_init(Object *obj)
{
    XlnxZCU102 *s = ZCU102_MACHINE(obj);

    /* Default to secure mode being disabled */
    s->secure = false;
    /* Default to virt (EL2) being disabled */
    s->virt = false;
    object_property_add_link(obj, "canbus0", TYPE_CAN_BUS,
                             (Object **)&s->canbus[0],
                             object_property_allow_set_link,
                             0);

    object_property_add_link(obj, "canbus1", TYPE_CAN_BUS,
                             (Object **)&s->canbus[1],
                             object_property_allow_set_link,
                             0);
}

static void xlnx_zcu102_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Xilinx ZynqMP ZCU102 board with 4xA53s and 2xR5Fs based on " \
               "the value of smp";
    mc->init = xlnx_zcu102_init;
    mc->block_default_type = IF_IDE;
    mc->units_per_default_bus = 1;
    mc->ignore_memory_transaction_failures = true;
    mc->max_cpus = XLNX_ZYNQMP_NUM_APU_CPUS + XLNX_ZYNQMP_NUM_RPU_CPUS;
    mc->default_cpus = XLNX_ZYNQMP_NUM_APU_CPUS;
    mc->default_ram_id = "ddr-ram";
    mc->auto_create_sdcard = true;

    machine_add_audiodev_property(mc);
    object_class_property_add_bool(oc, "secure", zcu102_get_secure,
                                   zcu102_set_secure);
    object_class_property_set_description(oc, "secure",
                                          "Set on/off to enable/disable the ARM "
                                          "Security Extensions (TrustZone)");

    object_class_property_add_bool(oc, "virtualization", zcu102_get_virt,
                                   zcu102_set_virt);
    object_class_property_set_description(oc, "virtualization",
                                          "Set on/off to enable/disable emulating a "
                                          "guest CPU which implements the ARM "
                                          "Virtualization Extensions");
}

static const TypeInfo xlnx_zcu102_machine_init_typeinfo = {
    .name       = TYPE_ZCU102_MACHINE,
    .parent     = TYPE_MACHINE,
    .class_init = xlnx_zcu102_machine_class_init,
    .instance_init = xlnx_zcu102_machine_instance_init,
    .instance_size = sizeof(XlnxZCU102),
};

static void xlnx_zcu102_machine_init_register_types(void)
{
    type_register_static(&xlnx_zcu102_machine_init_typeinfo);
    for (int i = 0; i < ARRAY_SIZE(zcu_boards); i++) {
        type_register_static(&zcu_boards[i]);
    }
}

type_init(xlnx_zcu102_machine_init_register_types)
