/* SPDX-License-Identifier: GPL-2.0-or-later */
/* ELF entry, one primary CPU, RAM and polling debug UART. */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/char/serial-mm.h"
#include "hw/char/pl011.h"
#include "hw/char/kit_uart.h"
#include "target/arm/cpu.h"
#include "elf.h"
#include "hw/net/imx_fec.h"
#include "hw/core/qdev-properties.h"
#include "rzt2m_io.inc"

typedef struct APKit {
    MachineState parent;
    CPUState *cpu;
    uint64_t entry;
    MemoryRegion sram;
} APKit;

static void ap_reset(void *opaque)
{
    APKit *s = opaque;
    cpu_reset(s->cpu);
    cpu_set_pc(s->cpu, s->entry);
}

static void ap_init(MachineState *ms)
{
    APKit *s = (APKit *)ms;
    const char *name = MACHINE_GET_CLASS(ms)->name;
    MemoryRegion *sys = get_system_memory();
    hwaddr base = 0x80000000;
    int arch = EM_ARM;

    s->cpu = cpu_create(ms->cpu_type);
    if (!strcmp(name, "colibri-vf61")) {
        DeviceState *fec = qdev_new(TYPE_IMX_ENET);

        memory_region_init_ram(&s->sram, NULL, "vf61.sram", 0x80000,
                               &error_fatal);
        memory_region_add_subregion(sys, 0x3f000000, &s->sram);
        for (int i = 0; i < 3; i++) {
            kit_uart_port(OBJECT(ms), i, 0x40027000 + i * 0x1000,
                          7, 7, 4, 128, 32);
        }
        qdev_prop_set_uint32(fec, "phy-num", 0);
        qdev_prop_set_uint32(fec, "phy-id", 0x00221510);
        qemu_configure_nic_device(fec, true, NULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(fec), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(fec), 0, 0x400d1000);
    } else if (!strcmp(name, "rz-t2m-rsk")) {
        base = 0x10000000;
        rsk_init(OBJECT(ms));
        kit_uart(OBJECT(ms), 0x80001000, 4, 0, 0x48, 1u << 29, 1u << 31);
    } else if (!strcmp(name, "lx2160ardb")) {
        arch = EM_AARCH64;
        pl011_create(0x021c0000, NULL, serial_hd(0));
    } else {
        if (!strcmp(name, "tegra3")) {
            base = 0;
        }
        serial_mm_init(sys, 0x70006000, 2, NULL, 115200, serial_hd(0),
                       DEVICE_LITTLE_ENDIAN);
    }
    memory_region_add_subregion(sys, base, ms->ram);
    s->entry = base;
    if (ms->kernel_filename &&
        load_elf(ms->kernel_filename, NULL, NULL, NULL, &s->entry, NULL, NULL,
                 NULL, ELFDATA2LSB, arch, 0, 0) < 0) {
        error_report("Invalid Arm kit ELF");
        exit(1);
    }
    qemu_register_reset(ap_reset, s);
}

static void ap_class(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    const char *name = object_class_get_name(oc);

    mc->desc = data;
    mc->init = ap_init;
    mc->default_ram_id = "ap.ram";
    mc->default_ram_size = 128 * 1024 * 1024;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a9");
    if (!strcmp(name, MACHINE_TYPE_NAME("colibri-vf61"))) {
        mc->default_ram_size = 256 * 1024 * 1024;
    } else if (!strcmp(name, MACHINE_TYPE_NAME("rz-t2m-rsk"))) {
        mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-r52");
        mc->default_ram_size = 0x180000;
    } else if (!strcmp(name, MACHINE_TYPE_NAME("lx2160ardb"))) {
        mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a72");
    }
}

#define AP_KIT(id, text) { .name = MACHINE_TYPE_NAME(id), .parent = TYPE_MACHINE, \
    .instance_size = sizeof(APKit), .class_init = ap_class, .class_data = text }

static const TypeInfo ap_types[] = {
    AP_KIT("tegra2", "Tegra 2 UART subset"),
    AP_KIT("tegra3", "Tegra 3 UART subset"),
    AP_KIT("colibri-vf61", "Colibri VF61 Eval V3, UART0-2 and FEC1 (A9 subset)"),
    AP_KIT("rz-t2m-rsk", "RZ/T2M RSK SCI, GPIO and CAN0"),
    AP_KIT("lx2160ardb", "LX2160A RDB UART subset (requires AArch64)"),
};
DEFINE_TYPES(ap_types)
