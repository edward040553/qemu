/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Mi-V RV32 soft-core board, polling CoreUART/CoreGPIO subset. */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/irq.h"
#include "hw/riscv/riscv_hart.h"
#include "hw/intc/riscv_aclint.h"
#include "hw/intc/sifive_plic.h"
#include "hw/misc/led.h"
#include "chardev/char-fe.h"
#include "system/system.h"
#include "system/reset.h"
#include "system/address-spaces.h"
#include "elf.h"

typedef struct MivUart {
    CharFrontend chr;
    uint8_t ctrl[6], data;
    bool valid;
} MivUart;

typedef struct MivState {
    MachineState parent;
    RISCVHartArrayState cpu;
    MemoryRegion flash, rom, io;
    MivUart uart[3];
    unsigned count;
    qemu_irq led[2];
    uint32_t inputs, outputs, config[2][32];
} MivState;

static int can_rx(void *opaque)
{
    MivUart *u = opaque;

    return !u->valid;
}

static void rx(void *opaque, const uint8_t *data, int size)
{
    MivUart *u = opaque;

    if (size) {
        u->data = *data;
        u->valid = true;
    }
}

static MivUart *uart_at(MivState *s, unsigned page)
{
    if (page == 1) {
        return &s->uart[0];
    }
    if (s->count == 3 && (page == 8 || page == 9)) {
        return &s->uart[page - 7];
    }
    return NULL;
}

static uint64_t miv_read(void *opaque, hwaddr addr, unsigned size)
{
    MivState *s = opaque;
    unsigned page = addr >> 12, off = addr & 0xfff;
    MivUart *u = uart_at(s, page);

    if (u) {
        if (off == 0x10) {
            return 1 | (u->valid << 1);
        }
        if (off == 4) {
            uint8_t ch = u->data;
            u->valid = false;
            qemu_chr_fe_accept_input(&u->chr);
            return ch;
        }
        return off < sizeof(u->ctrl) * 4 ? u->ctrl[off / 4] : 0;
    }
    if ((page == 2 || page == 5) && off < 0x80) {
        return s->config[page == 5][off / 4];
    }
    switch (addr) {
    case 0x2090:
        return s->inputs;
    case 0x50a0:
        return s->outputs;
    default:
        return 0;
    }
}

static void drive(MivState *s, uint32_t value)
{
    s->outputs = value;
    for (unsigned i = 0; i < 2; i++) {
        qemu_set_irq(s->led[i], (value >> i) & 1);
    }
}

static void miv_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    MivState *s = opaque;
    unsigned page = addr >> 12, off = addr & 0xfff;
    MivUart *u = uart_at(s, page);

    if (u) {
        if (!off) {
            uint8_t ch = val;
            qemu_chr_fe_write_all(&u->chr, &ch, 1);
        } else if (off < sizeof(u->ctrl) * 4) {
            u->ctrl[off / 4] = val;
        }
    } else if ((page == 2 || page == 5) && off < 0x80) {
        s->config[page == 5][off / 4] = val;
    } else if (addr == 0x50a0) {
        drive(s, val);
    }
}

static const MemoryRegionOps ops = {
    .read = miv_read,
    .write = miv_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

#define MIV_SWITCH(n) \
static bool get_sw##n(Object *obj, Error **errp) \
{ \
    return !(((MivState *)obj)->inputs & (1u << n)); \
} \
static void set_sw##n(Object *obj, bool pressed, Error **errp) \
{ \
    MivState *s = (MivState *)obj; \
    s->inputs = deposit32(s->inputs, n, 1, !pressed); \
}
MIV_SWITCH(0)
MIV_SWITCH(1)
MIV_SWITCH(2)

static void reset_io(void *opaque)
{
    MivState *s = opaque;

    memset(s->config, 0, sizeof(s->config));
    drive(s, 3);
    for (int i = 0; i < s->count; i++) {
        memset(s->uart[i].ctrl, 0, sizeof(s->uart[i].ctrl));
        s->uart[i].valid = false;
        qemu_chr_fe_accept_input(&s->uart[i].chr);
    }
}

static void miv_init(MachineState *ms)
{
    MivState *s = (MivState *)ms;
    MemoryRegion *mem = get_system_memory();
    Object *obj = OBJECT(ms);
    uint64_t entry = 0x60000000;

    memory_region_add_subregion(mem, 0x80000000, ms->ram);
    memory_region_init_rom(&s->flash, NULL, "miv.flash", 0x40000, &error_fatal);
    memory_region_add_subregion(mem, 0x60000000, &s->flash);
    memory_region_init_rom(&s->rom, NULL, "miv.rom", 0xf000, &error_fatal);
    memory_region_add_subregion(mem, 0x1000, &s->rom);
    if (ms->kernel_filename &&
        load_elf(ms->kernel_filename, NULL, NULL, NULL, &entry, NULL, NULL,
                 NULL, ELFDATA2LSB, EM_RISCV, 0, 0) < 0) {
        error_report("Mi-V requires a RISC-V ELF");
        exit(1);
    }
    object_initialize_child(obj, "cpu", &s->cpu, TYPE_RISCV_HART_ARRAY);
    qdev_prop_set_string(DEVICE(&s->cpu), "cpu-type", ms->cpu_type);
    qdev_prop_set_uint64(DEVICE(&s->cpu), "resetvec", (uint32_t)entry);
    sysbus_realize(SYS_BUS_DEVICE(&s->cpu), &error_fatal);
    sifive_plic_create(mem, 0x40000000, (char *)"M", 1, 0, 32, 7, 0, 0x1000, 0x2000,
                       0x80, 0x200000, 0x1000, 0x4000000);
    riscv_aclint_swi_create(mem, 0x44000000, 0, 1, false);
    riscv_aclint_mtimer_create(mem, 0x44000000 + RISCV_ACLINT_SWI_SIZE,
        RISCV_ACLINT_DEFAULT_MTIMER_SIZE, 0, 1, RISCV_ACLINT_DEFAULT_MTIMECMP,
        RISCV_ACLINT_DEFAULT_MTIME, 66000000, false);
    memory_region_init_io(&s->io, obj, &ops, s, "miv.apb", 0xa000);
    memory_region_add_subregion(mem, 0x70000000, &s->io);
    s->count = !strcmp(MACHINE_GET_CLASS(ms)->name, "miv-uarts") ? 3 : 1;
    for (int i = 0; i < s->count; i++) {
        MivUart *u = &s->uart[i];

        qemu_chr_fe_init(&u->chr, serial_hd(i), &error_fatal);
        qemu_chr_fe_set_handlers(&u->chr, can_rx, rx, NULL, NULL, u, NULL, true);
    }
    for (int i = 0; i < 2; i++) {
        LEDState *led = led_create_simple(obj, GPIO_POLARITY_ACTIVE_LOW,
                                          LED_COLOR_GREEN, i ? "LED1" : "LED0");
        s->led[i] = qdev_get_gpio_in(DEVICE(led), 0);
    }
    s->inputs = 7;
    object_property_add_bool(obj, "sw0", get_sw0, set_sw0);
    object_property_add_bool(obj, "sw1", get_sw1, set_sw1);
    object_property_add_bool(obj, "sw2", get_sw2, set_sw2);
    qemu_register_reset(reset_io, s);
}

static void miv_class(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = data;
    mc->init = miv_init;
    mc->default_cpu_type = TYPE_RISCV_CPU_BASE32;
    mc->default_ram_size = 64 * MiB;
    mc->default_ram_id = "miv.ddr";
}

static const TypeInfo types[] = {
    {
        .name = MACHINE_TYPE_NAME("miv-board"),
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(MivState),
        .class_init = miv_class,
        .class_data = "Mi-V RV32 board",
    }, {
        .name = MACHINE_TYPE_NAME("miv-uarts"),
        .parent = TYPE_MACHINE,
        .instance_size = sizeof(MivState),
        .class_init = miv_class,
        .class_data = "Mi-V RV32 board with three CoreUARTs",
    },
};
DEFINE_TYPES(types)
