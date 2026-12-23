/*
 * Infineon TriBoard System emulation.
 *
 * Copyright (c) 2020 Andreas Konopik <andreas.konopik@efs-auto.de>
 * Copyright (c) 2020 David Brenken <david.brenken@efs-auto.de>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#include "qemu/osdep.h"
#include "hw/core/clock.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-clock.h"
#include "qapi/error.h"
#include "qemu/error-report.h"
#include "qemu/units.h"
#include "qemu/cutils.h"
#include "elf.h"

#include "hw/tricore/tc4dx_soc.h"
#include "hw/tricore/tc4x_board.h"
#include "hw/gpio/nca9539.h"
#include "system/address-spaces.h"
#include "system/cpu-timers.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/tcg.h"
#include "target/tricore/boot-failure-trace.h"

/* Called in the prepare phase before device resume callbacks.  Initial
 * vm_start() enables ticks before waking vCPUs; the watchdog must not spend
 * its reset-default budget while a runnable CPU still waits for that wakeup.
 * The existing CPU exec-enter hook enables ticks before guest execution.
 * Once the handoff has occurred, ordinary halt/idle time remains clocked. */
static void triboard_tc4x_prepare_resume(void *opaque, bool running,
                                          RunState state)
{
    TriCoreCPU *boot_cpu = opaque;

    if (running && qatomic_read(&boot_cpu->reset_clock_pending)) {
        cpu_disable_ticks();
        tricore_boot_failure_trace(NULL, "resume-clock-await-exec", 0);
    }
}

static void triboard_machine_tc4d7_init(MachineState *machine)
{
    TC4xBoardMachineState *ms = TC4X_BOARD_MACHINE(machine);
    TC4xBoardMachineClass *amc = TC4X_BOARD_MACHINE_GET_CLASS(machine);
    DeviceState *dev;
    Clock *fosc;
    bool cp_loaded = false;
    uint32_t cp_entry = 0;

    /* This clock doesn't need migration because it is fixed-frequency */
    fosc = clock_new(OBJECT(machine), "fosc");
    clock_set_hz(fosc, 25000000);

    dev = qdev_new(amc->soc_name);
    object_property_add_child(OBJECT(machine), "soc", OBJECT(dev));
    qdev_connect_clock_in(dev, "fosc", fosc);
    if (ms->canbus) {
        object_property_set_link(OBJECT(dev), "canbus",
                                 OBJECT(ms->canbus), &error_fatal);
    }
    if (TC4DX_SOC_GET_CLASS(dev)->tc4z) {
        memcpy(TC4DX_SOC(dev)->node_canbus, ms->node_canbus,
               sizeof(ms->node_canbus));
    }
    /*
     * E52141 is external board hardware, not part of the TC4Z SoC. Keep it
     * opt-in for full ZCUP board profiles; generic customer-image CAN/DDS
     * runs use the on-chip QSPI controller without an assumed PSI5 device.
     */
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    if (TC4DX_SOC_GET_CLASS(dev)->tc4z) {
        /*
         * Board fixture for the customer CP configurations.  ZCUD has two
         * expanders on each of I2C0 and I2C1; ZCUP has a third expander at
         * 0x75 on I2C0 for the Ethernet switch power/reset controls.
         */
        static const struct {
            unsigned bus;
            uint8_t address;
        } expanders[] = {
            { 0, 0x74 }, { 0, 0x76 }, { 0, 0x75 },
            { 1, 0x74 }, { 1, 0x76 },
        };

        for (unsigned i = 0; i < ARRAY_SIZE(expanders); i++) {
            g_autofree char *name =
                g_strdup_printf("gpio-expander%u", i);
            I2CSlave *gpio =
                i2c_slave_new(TYPE_NCA9539, expanders[i].address);
            object_property_add_child(OBJECT(machine), name, OBJECT(gpio));
            i2c_slave_realize_and_unref(
                gpio, TC4DX_SOC(dev)->i2c[expanders[i].bus].bus,
                &error_fatal);
        }
    }

    if (ms->cp_filename) {
        tc4x_cpu_load_kernel(&TC4DX_SOC(dev)->cpus[0],
                             ms->cp_filename, 0x80000000, 20 * MiB);
        cp_entry = TC4X_CPU(&TC4DX_SOC(dev)->cpus[0])->reset_pc;
        cp_loaded = true;
    }
    if (machine->kernel_filename) {
        tc4x_cpu_load_kernel(&TC4DX_SOC(dev)->cpus[0],
                             machine->kernel_filename, 0x80000000, 20 * MiB);
    }
    if (ms->cp_entry_set) {
        TC4X_CPU(&TC4DX_SOC(dev)->cpus[0])->reset_pc = ms->cp_entry;
    } else if (cp_loaded) {
        TC4X_CPU(&TC4DX_SOC(dev)->cpus[0])->reset_pc = cp_entry;
    } else if (ms->boot_entry_set) {
        TC4X_CPU(&TC4DX_SOC(dev)->cpus[0])->reset_pc = ms->boot_entry;
    }

    qemu_add_vm_change_state_handler_prio_full(NULL,
        triboard_tc4x_prepare_resume, NULL,
        TC4DX_SOC(dev)->cpus[0].tricore, INT_MIN);
}

static char *triboard_get_boot_entry(Object *obj, Error **errp)
{
    TC4xBoardMachineState *s = TC4X_BOARD_MACHINE(obj);

    return s->boot_entry_set ? g_strdup_printf("0x%08x", s->boot_entry) :
                              g_strdup("auto");
}

static bool triboard_parse_entry(const char *name, const char *value,
                                 uint32_t *entry, Error **errp)
{
    uint64_t parsed;

    if (qemu_strtou64(value, NULL, 0, &parsed) ||
        parsed > UINT32_MAX || parsed & 1) {
        error_setg(errp, "%s must be an aligned 32-bit address", name);
        return false;
    }
    *entry = parsed;
    return true;
}

static void triboard_set_boot_entry(Object *obj, const char *value, Error **errp)
{
    TC4xBoardMachineState *s = TC4X_BOARD_MACHINE(obj);

    if (!triboard_parse_entry("boot-entry", value, &s->boot_entry, errp)) {
        return;
    }
    s->boot_entry_set = true;
}

static char *triboard_get_cp_entry(Object *obj, Error **errp)
{
    TC4xBoardMachineState *s = TC4X_BOARD_MACHINE(obj);

    return s->cp_entry_set ? g_strdup_printf("0x%08x", s->cp_entry) :
                             g_strdup("auto");
}

static void triboard_set_cp_entry(Object *obj, const char *value, Error **errp)
{
    TC4xBoardMachineState *s = TC4X_BOARD_MACHINE(obj);

    if (!triboard_parse_entry("cp-entry", value, &s->cp_entry, errp)) {
        return;
    }
    s->cp_entry_set = true;
}

static char *triboard_get_cp(Object *obj, Error **errp)
{
    TC4xBoardMachineState *s = TC4X_BOARD_MACHINE(obj);

    return g_strdup(s->cp_filename ?: "");
}

static void triboard_set_cp(Object *obj, const char *value, Error **errp)
{
    TC4xBoardMachineState *s = TC4X_BOARD_MACHINE(obj);

    if (!value || !*value) {
        error_setg(errp, "cp must name a firmware image");
        return;
    }
    g_free(s->cp_filename);
    s->cp_filename = g_strdup(value);
}

static void triboard_machine_tc4x_reset(MachineState *machine, ResetType type)
{
    bool running = runstate_is_running();

    /* The vCPUs are stopped here, but disabling timer dispatch does not
     * stop cpu_get_clock(). Host work such as restoring ROM contents must
     * not expire the reset-default watchdogs before the first instruction.
     * Preserve the paused state during initial setup and snapshot loading. */
    if (running) {
        cpu_disable_ticks();
    }
    qemu_devices_reset(type);
    tricore_boot_failure_trace(NULL, "devices-reset-done", running);
    if (!running || runstate_is_running()) {
        TriCoreCPU *boot_cpu = TRICORE_CPU(first_cpu);
        const char *option = getenv("TC4X_RESET_CLOCK_HANDOFF");
        bool handoff = tcg_enabled() && (!option || strcmp(option, "0")) &&
                       !boot_cpu->reset_held && !boot_cpu->boot_halted &&
                       !CPU(boot_cpu)->halted;

        /* Preserve the existing running-reset handoff.  Arm the initial
         * MTTCG start as well; qtest and RR do not acquire a new cold-start
         * dependency on a vCPU thread.  No runnable CPU means timers must
         * remain able to advance, including permanent-reset states. */
        if (handoff && (running || qemu_tcg_mttcg_enabled())) {
            qatomic_set(&boot_cpu->reset_clock_pending, true);
            tricore_boot_failure_trace(NULL, "reset-clock-await-exec", 0);
        } else if (running) {
            cpu_enable_ticks();
            tricore_boot_failure_trace(NULL, "reset-ticks-on", 0);
        }
    }
}

static void triboard_machine_tc4d7_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    TC4xBoardMachineClass *amc = TC4X_BOARD_MACHINE_CLASS(oc);

    mc->init = triboard_machine_tc4d7_init;
    mc->reset = triboard_machine_tc4x_reset;
    mc->desc = "Infineon AURIX Kit TC4D7 Lite";
    mc->default_cpu_type = TRICORE_CPU_TYPE_NAME("tc4x");
    mc->max_cpus = 6;
    /* The SoC instantiates six CPUs unconditionally; the machine's default
     * CPU count must match, otherwise TCG sizes its MTTCG context array from
     * smp.max_cpus (=1) and aborts when the second vCPU thread registers. */
    mc->default_cpus = mc->max_cpus;
    amc->soc_name = "tc4d7-soc";
    object_class_property_add_str(oc, "boot-entry", triboard_get_boot_entry,
                                  triboard_set_boot_entry);
    object_class_property_add_str(oc, "cp", triboard_get_cp,
                                  triboard_set_cp);
    object_class_property_add_str(oc, "cp-entry", triboard_get_cp_entry,
                                  triboard_set_cp_entry);
}

static void triboard_machine_tc4z_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    TC4xBoardMachineClass *amc = TC4X_BOARD_MACHINE_CLASS(oc);

    triboard_machine_tc4d7_class_init(oc, data);
    mc->desc = "Infineon TC4Z application board (Boot Firmware handoff)";
    amc->soc_name = "tc4z-soc";
    for (unsigned i = 0; i < 20; i++) {
        g_autofree char *name = g_strdup_printf("canbus%u", i);
        object_class_property_add_link(oc, name, TYPE_CAN_BUS,
            offsetof(TC4xBoardMachineState, node_canbus) + i * sizeof(CanBusState *),
            object_property_allow_set_link, OBJ_PROP_LINK_STRONG);
    }
}


static void triboard_machine_tc49_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    TC4xBoardMachineClass *amc = TC4X_BOARD_MACHINE_CLASS(oc);

    triboard_machine_tc4d7_class_init(oc, data);
    mc->desc = "Infineon TC49x application board (Boot Firmware handoff)";
    amc->soc_name = "tc49-soc";
    for (unsigned i = 0; i < 20; i++) {
        g_autofree char *name = g_strdup_printf("canbus%u", i);
        object_class_property_add_link(oc, name, TYPE_CAN_BUS,
            offsetof(TC4xBoardMachineState, node_canbus) + i * sizeof(CanBusState *),
            object_property_allow_set_link, OBJ_PROP_LINK_STRONG);
    }
}

static void triboard_machine_tc4dx_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    triboard_machine_tc4z_class_init(oc, data);
    mc->desc = "Infineon TC4Dx compatibility machine (tc4z behavior)";
}

static void triboard_machine_class_init(ObjectClass *oc, const void *data)
{
    object_class_property_add_link(oc, "canbus", TYPE_CAN_BUS,
                                   offsetof(TC4xBoardMachineState, canbus),
                                   object_property_allow_set_link,
                                   OBJ_PROP_LINK_STRONG);
}

static void triboard_machine_finalize(Object *obj)
{
    TC4xBoardMachineState *s = TC4X_BOARD_MACHINE(obj);

    g_free(s->cp_filename);
}

static const TypeInfo triboard_machine_types[] = {
    {
        .name = TYPE_TC4X_BOARD_MACHINE,
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(TC4xBoardMachineState),
        .class_size = sizeof(TC4xBoardMachineClass),
        .abstract = true,
        .instance_finalize = triboard_machine_finalize,
        .class_init = triboard_machine_class_init,
    },
    {
        .name = MACHINE_TYPE_NAME("KIT_A3G_TC4D7_LITE"),
        .parent = TYPE_TC4X_BOARD_MACHINE,
        .class_init = triboard_machine_tc4d7_class_init,
    },
    {
        .name = MACHINE_TYPE_NAME("tc4dx"),
        .parent = TYPE_TC4X_BOARD_MACHINE,
        .class_init = triboard_machine_tc4dx_class_init,
    },
    {
        .name = MACHINE_TYPE_NAME("tc4z"),
        .parent = TYPE_TC4X_BOARD_MACHINE,
        .class_init = triboard_machine_tc4z_class_init,
    },
    {
        .name = MACHINE_TYPE_NAME("tc49"),
        .parent = TYPE_TC4X_BOARD_MACHINE,
        .class_init = triboard_machine_tc49_class_init,
    },
};

DEFINE_TYPES(triboard_machine_types)
