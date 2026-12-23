/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Primary hart bare-metal polling targets. */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/core/qdev-properties.h"
#include "hw/riscv/riscv_hart.h"
#include "hw/char/serial-mm.h"
#include "hw/char/kit_uart.h"
#include "elf.h"

typedef struct RvKit {
    MachineState parent;
    RISCVHartArrayState cpu;
    MemoryRegion rom, dma;
    uint32_t addr[2], size[2];
    bool enabled;
    CharFrontend chr;
} RvKit;

#ifdef TARGET_RISCV64
#include "jh7100_io.inc"
#else
#include "vega_gpio.inc"

/* uDMA single-shot transfer, constrained to the L2 SRAM window. */
static int dma_ready(void *opaque)
{
    RvKit *s = opaque;
    return s->enabled ? s->size[0] : 0;
}

static void dma_receive(void *opaque, const uint8_t *buf, int len)
{
    RvKit *s = opaque;
    uint8_t *ram = memory_region_get_ram_ptr(s->parent.ram);

    if (len > 0 && len <= dma_ready(s)) {
        memcpy(ram + (s->addr[0] - 0x1c000000), buf, len);
        s->addr[0] += len;
        s->size[0] -= len;
        s->enabled = s->size[0] != 0;
    }
}

static void dma_reset(void *opaque)
{
    RvKit *s = opaque;
    s->enabled = false;
    memset(s->size, 0, sizeof(s->size));
    memset(s->addr, 0, sizeof(s->addr));
}

static uint64_t dma_load(void *opaque, hwaddr addr, unsigned size)
{
    RvKit *s = opaque;
    return addr == 8 && s->enabled ? 16 : 0;
}

static void dma_store(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    RvKit *s = opaque;
    int i = addr >> 4;
    uint8_t *ram = memory_region_get_ram_ptr(s->parent.ram);

    if (i > 1) {
        return;
    }
    if (!i) {
        s->enabled = false;
    }
    switch (addr & 15) {
    case 0:
        s->addr[i] = v;
        break;
    case 4:
        s->size[i] = v & 0x1ffff;
        break;
    case 8:
        if ((v & 16) && s->size[i] && s->addr[i] >= 0x1c000000 &&
            (uint64_t)s->addr[i] + s->size[i] <= 0x1c000000 + s->parent.ram_size) {
            if (i) {
                qemu_chr_fe_write_all(&s->chr, ram + (s->addr[1] - 0x1c000000),
                                      s->size[1]);
            } else {
                s->enabled = true;
                qemu_chr_fe_accept_input(&s->chr);
            }
        }
    }
}

static const MemoryRegionOps dma_ops = {
    .read = dma_load, .write = dma_store, .endianness = DEVICE_LITTLE_ENDIAN,
};
#endif

static void rv_init(MachineState *ms)
{
    RvKit *s = (RvKit *)ms;
    MemoryRegion *sys = get_system_memory();
    uint64_t entry = 0;

#ifdef TARGET_RISCV64
    memory_region_add_subregion(sys, 0x80000000, ms->ram);
    jh_init(ms);
    serial_mm_init(sys, 0x12440000, 2, NULL, 115200, serial_hd(0),
                   DEVICE_LITTLE_ENDIAN);
#else
    const char *name = MACHINE_GET_CLASS(ms)->name;

    if (!strcmp(name, "a2-cv32e40p")) {
        memory_region_add_subregion(sys, 0x1c000000, ms->ram);
        memory_region_init_io(&s->dma, OBJECT(ms), &dma_ops, s, "udma.uart", 0x80);
        memory_region_add_subregion(sys, 0x1a102100, &s->dma);
        qemu_chr_fe_init(&s->chr, serial_hd(0), &error_fatal);
        qemu_chr_fe_set_handlers(&s->chr, dma_ready, dma_receive, NULL, NULL,
                                 s, NULL, true);
        qemu_register_reset(dma_reset, s);
    } else {
        bool vega = !strcmp(name, "vega-ri5cy");

        memory_region_init_rom(&s->rom, NULL, "rv.rom",
                               vega ? 0x100000 : 0x2000, &error_fatal);
        memory_region_add_subregion(sys, 0, &s->rom);
        memory_region_add_subregion(sys, vega ? 0x20000000 : 0x10000000, ms->ram);
        if (vega) {
            vega_init(OBJECT(ms));
            kit_uart(OBJECT(ms), 0x40042000, 0x1c, 0x1c, 0x14, 1 << 23, 1 << 21);
        }
    }
#endif
    if (ms->kernel_filename &&
        load_elf(ms->kernel_filename, NULL, NULL, NULL, &entry, NULL, NULL,
                 NULL, ELFDATA2LSB, EM_RISCV, 0, 0) < 0) {
        error_report("Expected a RISC-V ELF");
        exit(1);
    }
    object_initialize_child(OBJECT(ms), "cpu", &s->cpu, TYPE_RISCV_HART_ARRAY);
    qdev_prop_set_string(DEVICE(&s->cpu), "cpu-type", ms->cpu_type);
    qdev_prop_set_uint64(DEVICE(&s->cpu), "resetvec", entry);
    sysbus_realize(SYS_BUS_DEVICE(&s->cpu), &error_fatal);
}

static void rv_class(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = data;
    mc->init = rv_init;
    mc->default_ram_id = "rvkit.ram";
#ifdef TARGET_RISCV64
    mc->default_cpu_type = TYPE_RISCV_CPU_BASE64;
    mc->default_ram_size = 128 * 1024 * 1024;
#else
    mc->default_cpu_type = TYPE_RISCV_CPU_BASE32;
    mc->default_ram_size = !strcmp(object_class_get_name(oc),
        MACHINE_TYPE_NAME("a2-cv32e40p")) ? 0x80000 :
        !strcmp(object_class_get_name(oc), MACHINE_TYPE_NAME("vega-ri5cy"))
        ? 0x30000 : 0x20000;
#endif
}

#define RV_KIT(id, text) { .name = MACHINE_TYPE_NAME(id), .parent = TYPE_MACHINE, \
    .instance_size = sizeof(RvKit), .class_init = rv_class, .class_data = text }

static const TypeInfo rv_types[] = {
#ifdef TARGET_RISCV64
    RV_KIT("arvsom", "ARV SoM JH7100 GPIO43 / UART3 / GMAC"),
    RV_KIT("beaglev-starlight", "BeagleV Starlight JH7100 GPIO43 / UART3 / GMAC"),
#else
    RV_KIT("a2-cv32e40p", "A2 CV32E40P uDMA UART subset"),
    RV_KIT("vega-ri5cy", "Vega RI5CY GPIO and LPUART"),
    RV_KIT("ice40up5k-mdp", "iCE40UP5K MDP ROM and SRAM"),
#endif
};
DEFINE_TYPES(rv_types)
