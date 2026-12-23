/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Intel Quark C1000 primary core: flat protected-mode ELF entry and UARTs. */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/char/serial-mm.h"
#include "system/reset.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "target/i386/cpu.h"
#include "qapi/error.h"
#include "elf.h"

typedef struct Quark {
    MachineState parent;
    CPUState *cpu;
    MemoryRegion flash[2];
    uint64_t entry;
} Quark;

static void quark_reset(void *opaque)
{
    Quark *q = opaque;
    CPUX86State *env = cpu_env(q->cpu);
    uint32_t flags = DESC_P_MASK | DESC_S_MASK | DESC_B_MASK |
                     DESC_G_MASK | DESC_W_MASK | DESC_A_MASK;

    cpu_reset(q->cpu);
    cpu_x86_update_cr0(env, env->cr[0] | CR0_PE_MASK);
    cpu_x86_load_seg_cache(env, R_CS, 8, 0, UINT32_MAX, flags | DESC_CS_MASK);
    cpu_x86_load_seg_cache(env, R_DS, 16, 0, UINT32_MAX, flags);
    cpu_x86_load_seg_cache(env, R_ES, 16, 0, UINT32_MAX, flags);
    cpu_x86_load_seg_cache(env, R_SS, 16, 0, UINT32_MAX, flags);
    env->regs[R_ESP] = 0xa8014000;
    env->eip = q->entry;
}

static void quark_init(MachineState *ms)
{
    Quark *q = (Quark *)ms;
    MemoryRegion *sys = get_system_memory();

    q->cpu = CPU(object_new(ms->cpu_type));
    object_property_set_uint(OBJECT(q->cpu), "apic-id", 0, &error_fatal);
    qdev_realize(DEVICE(q->cpu), NULL, &error_fatal);
    memory_region_add_subregion(sys, 0xa8000000, ms->ram);
    for (int i = 0; i < 2; i++) {
        memory_region_init_rom(&q->flash[i], NULL, i ? "flash1" : "flash0",
                               0x2f000, &error_fatal);
        memory_region_add_subregion(sys, 0x40000000 + 0x30000 * i, &q->flash[i]);
        serial_mm_init(sys, 0xb0002000 + 0x400 * i, 2, NULL, 115200,
                       serial_hd(i), DEVICE_LITTLE_ENDIAN);
    }
    if (ms->kernel_filename &&
        load_elf(ms->kernel_filename, NULL, NULL, NULL, &q->entry, NULL, NULL,
                 NULL, ELFDATA2LSB, EM_386, 0, 0) < 0) {
        error_report("Expected an i386 ELF");
        exit(1);
    }
    qemu_register_reset(quark_reset, q);
}

static void quark_class(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = data;
    mc->init = quark_init;
    mc->default_cpu_type = X86_CPU_TYPE_NAME("486");
    mc->default_ram_id = "quark.sram";
    mc->default_ram_size = 0x14000;
}

static const TypeInfo quark_types[] = {
    {
        .name = MACHINE_TYPE_NAME("arduino-101"),
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(Quark),
        .class_init = quark_class,
        .class_data = "Arduino 101 Quark polling subset (no shield devices)",
    }, {
        .name = MACHINE_TYPE_NAME("quark-c1000"),
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(Quark),
        .class_init = quark_class,
        .class_data = "Quark C1000 polling subset (no CC2520)",
    },
};
DEFINE_TYPES(quark_types)
