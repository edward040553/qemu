/*
 * Minimal TC397 machine for exercising the reusable SoC without a TFT board.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "elf.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/tricore/tc39xb_soc.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "system/system.h"

static void tc397_testboard_init(MachineState *machine)
{
    DeviceState *dev = qdev_new("tc397b-soc");
    TC39XBSoCState *soc = TC39XB_SOC(dev);

    object_property_add_child(OBJECT(machine), "soc", OBJECT(soc));
    qdev_prop_set_chr(tc39xb_soc_get_asclin(soc), "chardev", serial_hd(0));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    if (machine->kernel_filename) {
        uint64_t entry;
        ssize_t size = load_elf(machine->kernel_filename, NULL, NULL, NULL,
                                &entry, NULL, NULL, NULL, ELFDATA2LSB,
                                EM_TRICORE, 1, 0);

        if (size <= 0 || entry > UINT32_MAX) {
            error_report("tc397-testboard: invalid TriCore ELF '%s'",
                         machine->kernel_filename);
            exit(EXIT_FAILURE);
        }
        tc39xb_soc_set_boot_address(soc, entry);
    }
}

static void tc397_testboard_class_init(MachineClass *mc)
{
    static const char * const valid_cpu_types[] = {
        TRICORE_CPU_TYPE_NAME("tc37x"), NULL,
    };

    mc->desc = "TC397 SoC test machine (no external board peripherals)";
    mc->init = tc397_testboard_init;
    mc->default_cpu_type = TRICORE_CPU_TYPE_NAME("tc37x");
    mc->valid_cpu_types = valid_cpu_types;
    mc->default_cpus = TC397_NUM_CPUS;
    mc->min_cpus = TC397_NUM_CPUS;
    mc->max_cpus = TC397_NUM_CPUS;
    mc->no_floppy = true;
    mc->no_cdrom = true;
    mc->no_parallel = true;
}

DEFINE_MACHINE("tc397-testboard", tc397_testboard_class_init)
