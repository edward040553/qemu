/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Polling LiteX CSR models for the Arty and CrossLink-NX FPGA designs. */
#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/riscv/riscv_hart.h"
#include "hw/misc/led.h"
#include "chardev/char-fe.h"
#include "system/system.h"
#include "system/reset.h"
#include "system/address-spaces.h"
#include "elf.h"

typedef struct LiteBoard {
    MachineState parent;
    RISCVHartArrayState cpu;
    MemoryRegion rom, sram, flash, io, shadows[5];
    CharFrontend chr;
    qemu_irq leds[14];
    uint32_t uart_base, gpio_base, count;
    uint32_t switches, buttons, pending, enable, outputs;
    uint8_t rx, events, mask;
    bool full;
} LiteBoard;

static int can_rx(void *opaque)
{
    return !((LiteBoard *)opaque)->full;
}

static void rx(void *opaque, const uint8_t *data, int size)
{
    LiteBoard *s = opaque;

    if (size) {
        s->rx = data[0];
        s->full = true;
        s->events |= 2;
    }
}

static uint64_t csr_read(void *opaque, hwaddr addr, unsigned size)
{
    LiteBoard *s = opaque;

    switch (addr - s->uart_base) {
    case 0: {
        uint8_t value = s->full ? s->rx : 0;
        s->full = false;
        qemu_chr_fe_accept_input(&s->chr);
        return value;
    }
    case 4: return 0;
    case 8: return !s->full;
    case 12: return 1 | (s->full << 1);
    case 16: return s->events;
    case 20: return s->mask;
    }
    switch (addr - s->gpio_base) {
    case 0: return s->outputs;
    case 4: return s->switches;
    case 8: return s->buttons;
    case 12: return s->pending;
    case 16: return s->enable;
    default: return 0;
    }
}

static void drive(LiteBoard *s, uint32_t value)
{
    s->outputs = value;
    for (int i = 0; i < s->count; i++) {
        qemu_set_irq(s->leds[i], (value >> i) & 1);
    }
}

static void csr_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    LiteBoard *s = opaque;

    switch (addr - s->uart_base) {
    case 0: {
        uint8_t ch = val;
        qemu_chr_fe_write_all(&s->chr, &ch, 1);
        s->events |= 1;
        return;
    }
    case 16: s->events &= ~val; return;
    case 20: s->mask = val & 3; return;
    }
    switch (addr - s->gpio_base) {
    case 0: drive(s, val); break;
    case 12: s->pending &= ~val; break;
    case 16: s->enable = val; break;
    }
}

static const MemoryRegionOps csr_ops = {
    .read = csr_read,
    .write = csr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

#define LITE_INPUT(n) \
static bool sw_get##n(Object *obj, Error **errp) \
{ \
    return extract32(((LiteBoard *)obj)->switches, n, 1); \
} \
static void sw_set##n(Object *obj, bool value, Error **errp) \
{ \
    LiteBoard *s = (LiteBoard *)obj; \
    s->switches = deposit32(s->switches, n, 1, value); \
} \
static bool btn_get##n(Object *obj, Error **errp) \
{ \
    return extract32(((LiteBoard *)obj)->buttons, n, 1); \
} \
static void btn_set##n(Object *obj, bool value, Error **errp) \
{ \
    LiteBoard *s = (LiteBoard *)obj; \
    if (value && !btn_get##n(obj, errp)) { \
        s->pending |= 1u << n; \
    } \
    s->buttons = deposit32(s->buttons, n, 1, value); \
}
LITE_INPUT(0)
LITE_INPUT(1)
LITE_INPUT(2)
LITE_INPUT(3)

static void reset_io(void *opaque)
{
    LiteBoard *s = opaque;

    s->pending = s->enable = s->mask = 0;
    s->events = 1;
    s->full = false;
    drive(s, 0);
    qemu_chr_fe_accept_input(&s->chr);
}

static void map_region(LiteBoard *s, MemoryRegion *region, hwaddr addr,
                       int shadow)
{
    MemoryRegion *mem = get_system_memory();

    memory_region_add_subregion(mem, addr, region);
    if (shadow >= 0) {
        MemoryRegion *alias = &s->shadows[shadow];
        g_autofree char *label = g_strdup_printf("litex.shadow%d", shadow);

        memory_region_init_alias(alias, OBJECT(s), label, region, 0,
                                 memory_region_size(region));
        memory_region_add_subregion(mem, addr + 0x80000000ULL, alias);
    }
}

static void lite_init(MachineState *ms)
{
    LiteBoard *s = (LiteBoard *)ms;
    Object *obj = OBJECT(ms);
    bool arty = !strcmp(MACHINE_GET_CLASS(ms)->name, "arty-litex");
    uint64_t entry = 0;

    s->count = arty ? 4 : 14;
    s->uart_base = arty ? 0x1800 : 0x2000;
    s->gpio_base = arty ? 0x6800 : 0x3000;
    memory_region_init_rom(&s->rom, NULL, "litex.rom",
                           arty ? 256 * KiB : 32 * KiB, &error_fatal);
    map_region(s, &s->rom, 0, arty ? 0 : -1);
    map_region(s, ms->ram, 0x40000000, arty ? 1 : -1);
    memory_region_init_io(&s->io, obj, &csr_ops, s, "litex.csr", 0x8000);
    map_region(s, &s->io, arty ? 0x60000000 : 0xf0000000, arty ? 2 : -1);
    if (arty) {
        memory_region_init_ram(&s->sram, NULL, "litex.sram", 256 * KiB,
                               &error_fatal);
        map_region(s, &s->sram, 0x10000000, 3);
        memory_region_init_rom(&s->flash, NULL, "litex.flash", 32 * MiB,
                               &error_fatal);
        map_region(s, &s->flash, 0x20000000, 4);
#define REGISTER_INPUT(n) \
        object_property_add_bool(obj, "sw" #n, sw_get##n, sw_set##n); \
        object_property_add_bool(obj, "btn" #n, btn_get##n, btn_set##n)
        REGISTER_INPUT(0);
        REGISTER_INPUT(1);
        REGISTER_INPUT(2);
        REGISTER_INPUT(3);
#undef REGISTER_INPUT
    }
    if (ms->kernel_filename &&
        load_elf(ms->kernel_filename, NULL, NULL, NULL, &entry, NULL, NULL,
                 NULL, ELFDATA2LSB, EM_RISCV, 0, 0) < 0) {
        error_report("LiteX requires a RISC-V ELF");
        exit(1);
    }
    object_initialize_child(obj, "cpu", &s->cpu, TYPE_RISCV_HART_ARRAY);
    qdev_prop_set_string(DEVICE(&s->cpu), "cpu-type", ms->cpu_type);
    qdev_prop_set_uint64(DEVICE(&s->cpu), "resetvec", (uint32_t)entry);
    sysbus_realize(SYS_BUS_DEVICE(&s->cpu), &error_fatal);
    qemu_chr_fe_init(&s->chr, serial_hd(0), &error_fatal);
    qemu_chr_fe_set_handlers(&s->chr, can_rx, rx, NULL, NULL, s, NULL, true);
    for (int i = 0; i < s->count; i++) {
        g_autofree char *label = g_strdup_printf("LED%d", i);
        LEDState *led = led_create_simple(obj, GPIO_POLARITY_ACTIVE_HIGH,
                                          LED_COLOR_GREEN, label);
        s->leds[i] = qdev_get_gpio_in(DEVICE(led), 0);
    }
    qemu_register_reset(reset_io, s);
}

static void lite_class(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = data;
    mc->init = lite_init;
    mc->default_cpu_type = TYPE_RISCV_CPU_BASE32;
    mc->default_ram_size = !strcmp(object_class_get_name(oc),
        MACHINE_TYPE_NAME("arty-litex")) ? 256 * MiB : 8 * MiB;
    mc->default_ram_id = "litex.ram";
}

static const TypeInfo lite_types[] = {
    {
        .name = MACHINE_TYPE_NAME("arty-litex"),
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(LiteBoard),
        .class_init = lite_class,
        .class_data = "Arty LiteX RV32",
    }, {
        .name = MACHINE_TYPE_NAME("crosslink-nx-evn"),
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(LiteBoard),
        .class_init = lite_class,
        .class_data = "CrossLink-NX EVN LiteX RV32",
    },
};
DEFINE_TYPES(lite_types)
