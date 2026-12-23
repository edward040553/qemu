/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Cortex-M polling boards. Only the registers listed in each wiring
 * descriptor are implemented. No GPIO interrupts, DMA or pin mux.
 */
#include "qemu/osdep.h"
#include "qapi/error.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-clock.h"
#include "hw/arm/armv7m.h"
#include "hw/arm/boot.h"
#include "hw/misc/led.h"
#include "chardev/char-fe.h"
#include "system/address-spaces.h"
#include "hw/arm/stm32_rmii.h"
#include "system/system.h"
#include "system/reset.h"

typedef struct WirePin {
    const char *name;
    uint32_t reg, mask, set, clear, toggle;
    bool low;
    LEDColor color;
} WirePin;

typedef struct PollBoard {
    const char *desc, *cpu;
    uint32_t flash, flash_size, ram, ram_size, hz;
    WirePin leds[8], keys[4];
    uint32_t tx, rx, status, ready, avail;
    bool rx_empty, nrf;
    uint32_t ra;
} PollBoard;

typedef struct PollClass {
    MachineClass parent;
    const PollBoard *board;
} PollClass;

typedef struct PollState PollState;
typedef struct PollPage {
    MemoryRegion region;
    PollState *s;
    uint32_t base;
} PollPage;

struct PollState {
    MachineState parent;
    const PollBoard *board;
    MemoryRegion flash, boot, ram;
    PollPage pages[40];
    int count;
    qemu_irq lights[8];
    bool level[8], pressed[4];
    CharFrontend uart;
    bool has_byte;
    uint8_t byte;
    uint32_t out[16], dir[16];
};

static int can_receive(void *opaque)
{
    PollState *s = opaque;
    return !s->has_byte;
}

static void receive(void *opaque, const uint8_t *data, int size)
{
    PollState *s = opaque;
    if (size) {
        s->byte = data[0];
        s->has_byte = true;
    }
}

static uint32_t inputs(PollState *s, uint32_t reg)
{
    uint32_t value = 0;
    for (int i = 0; i < ARRAY_SIZE(s->board->keys); i++) {
        const WirePin *p = &s->board->keys[i];
        if (p->reg == reg && s->pressed[i] != p->low) {
            value |= p->mask;
        }
    }
    return value;
}

static void drive_port(PollState *s, unsigned port, uint32_t reg)
{
    for (int i = 0; i < ARRAY_SIZE(s->board->leds); i++) {
        const WirePin *p = &s->board->leds[i];
        if (p->reg == reg) {
            bool level = (s->dir[port] & p->mask) ?
                         !!(s->out[port] & p->mask) : p->low;
            qemu_set_irq(s->lights[i], level);
        }
    }
}

/* RA2/4/6 halfword register aliases are reversed relative to RA8.
 * Word accesses use PCNTR1/2/3 on both generations. */
static uint32_t ra_gpio(PollState *s, uint32_t addr, unsigned size,
                        bool write, uint32_t data)
{
    uint32_t base = s->board->ra;
    unsigned port = (addr - base) / 32;
    unsigned reg = addr & 31;
    bool ra8 = base == 0x40400000;
    uint32_t *dir = &s->dir[port], *out = &s->out[port];
    uint32_t in = inputs(s, base + port * 32 + (ra8 ? 4 : 6));
    uint32_t value;

    if (size != 2 && size != 4) {
        return 0;
    }
    if (!ra8 && size == 2) {
        reg ^= 2;
    }
    if (!write) {
        switch (reg & ~3u) {
        case 0:
            value = *dir | (*out << 16);
            break;
        case 4:
            value = (in & ~*dir) | (*out & *dir);
            break;
        default:
            return 0;
        }
        return value >> ((reg & 2) * 8);
    }
    switch (reg) {
    case 0:
        *dir = data & 0xffff;
        if (size == 4) {
            *out = data >> 16;
        }
        break;
    case 2:
        *out = data & 0xffff;
        break;
    case 8:
        *out = (*out | (data & 0xffff)) & ~(data >> 16);
        break;
    case 10:
        *out &= ~data;
        break;
    default:
        return 0;
    }
    drive_port(s, port, base + port * 32 + (ra8 ? 2 : 0));
    return 0;
}

/* nRF52840 P0/P1 output latch, direction and PIN_CNF.DIR. */
static uint32_t nrf_gpio(PollState *s, uint32_t addr, bool write, uint32_t data)
{
    unsigned port = addr >= 0x50000800;
    uint32_t *dir = &s->dir[port], *out = &s->out[port];
    uint32_t base = port * 0x300;

    addr -= base;
    if (addr >= 0x50000700 && addr < 0x50000780) {
        uint32_t mask = 1u << ((addr - 0x50000700) / 4);
        if (!write) {
            return !!(*dir & mask);
        }
        *dir = data & 1 ? *dir | mask : *dir & ~mask;
    } else if (!write) {
        switch (addr) {
        case 0x50000504 ... 0x5000050c:
            return *out;
        case 0x50000510:
            return (inputs(s, addr + base) & ~*dir) | (*out & *dir);
        case 0x50000514 ... 0x5000051c:
            return *dir;
        default:
            return 0;
        }
    } else {
        switch (addr) {
        case 0x50000504: *out = data; break;
        case 0x50000508: *out |= data; break;
        case 0x5000050c: *out &= ~data; break;
        case 0x50000514: *dir = data; break;
        case 0x50000518: *dir |= data; break;
        case 0x5000051c: *dir &= ~data; break;
        default: return 0;
        }
    }
    drive_port(s, port, 0x50000504 + base);
    return 0;
}

/* Return only the mask bits touched by this access, in bus byte order. */
static uint32_t lane(uint32_t addr, unsigned size, uint32_t reg, uint32_t mask)
{
    if (!reg || addr - reg >= 4) {
        return 0;
    }
    return (mask >> (8 * (addr - reg))) & (UINT32_MAX >> (32 - size * 8));
}

static uint64_t poll_read(void *opaque, hwaddr offset, unsigned size)
{
    PollPage *page = opaque;
    PollState *s = page->s;
    const PollBoard *b = s->board;
    uint32_t addr = page->base + offset, value = 0;

    if (b->ra && addr - b->ra < 0x200) {
        return ra_gpio(s, addr, size, false, 0);
    }
    if (b->nrf && addr >= 0x50000500) {
        return size == 4 ? nrf_gpio(s, addr, false, 0) : 0;
    }
    if (addr == b->status) {
        return b->ready | (s->has_byte != b->rx_empty ? b->avail : 0);
    }
    if (addr == b->rx) {
        uint8_t ch = s->has_byte ? s->byte : 0;
        s->has_byte = false;
        qemu_chr_fe_accept_input(&s->uart);
        return ch;
    }
    for (int i = 0; i < ARRAY_SIZE(b->keys); i++) {
        const WirePin *p = &b->keys[i];
        if (s->pressed[i] != p->low) {
            value |= lane(addr, size, p->reg, p->mask);
        }
    }
    for (int i = 0; i < ARRAY_SIZE(b->leds); i++) {
        const WirePin *p = &b->leds[i];
        if (s->level[i]) {
            value |= lane(addr, size, p->reg, p->mask);
        }
    }
    return value;
}

static void poll_write(void *opaque, hwaddr offset, uint64_t data, unsigned size)
{
    PollPage *page = opaque;
    PollState *s = page->s;
    const PollBoard *b = s->board;
    uint32_t addr = page->base + offset;

    if (b->ra && addr - b->ra < 0x200) {
        ra_gpio(s, addr, size, true, data);
        return;
    }
    if (b->nrf && addr >= 0x50000500) {
        if (size == 4) {
            nrf_gpio(s, addr, true, data);
        }
        return;
    }
    if (addr == b->tx) {
        uint8_t ch = data;
        qemu_chr_fe_write_all(&s->uart, &ch, 1);
        return;
    }
    for (int i = 0; i < ARRAY_SIZE(b->leds); i++) {
        const WirePin *p = &b->leds[i];
        uint32_t mask = lane(addr, size, p->reg, p->mask);
        uint32_t clear = p->clear == p->set ? p->mask << 16 : p->mask;
        if (mask) {
            s->level[i] = !!(data & mask);
        } else if (data & lane(addr, size, p->set, p->mask)) {
            s->level[i] = true;
        } else if (data & lane(addr, size, p->clear, clear)) {
            s->level[i] = false;
        } else if (data & lane(addr, size, p->toggle, p->mask)) {
            s->level[i] = !!(data & p->mask);
        } else if (addr == p->set && (data & p->mask)) {
            s->level[i] = true;
        } else if (addr == p->clear &&
                   (data & (p->clear == p->set ? p->mask << 16 : p->mask))) {
            s->level[i] = false;
        } else if (addr == p->toggle && (data & p->mask)) {
            s->level[i] = !s->level[i];
        } else {
            continue;
        }
        qemu_set_irq(s->lights[i], s->level[i]);
    }
}

static const MemoryRegionOps poll_ops = {
    .read = poll_read, .write = poll_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void map_register(PollState *s, uint32_t reg)
{
    uint32_t base = reg & ~0xffu;
    PollPage *p;
    g_autofree char *name = NULL;

    if (!reg) {
        return;
    }
    for (int i = 0; i < s->count; i++) {
        if (s->pages[i].base == base) {
            return;
        }
    }
    g_assert(s->count < ARRAY_SIZE(s->pages));
    p = &s->pages[s->count++];
    p->base = base;
    p->s = s;
    name = g_strdup_printf("poll.%08x", base);
    memory_region_init_io(&p->region, OBJECT(s), &poll_ops, p, name, 0x100);
    memory_region_add_subregion(get_system_memory(), base, &p->region);
}

#define KEY(n) \
static bool get_key##n(Object *obj, Error **errp) \
{ \
    return ((PollState *)obj)->pressed[n]; \
} \
static void set_key##n(Object *obj, bool down, Error **errp) \
{ \
    ((PollState *)obj)->pressed[n] = down; \
}
KEY(0)
KEY(1)
KEY(2)
KEY(3)
#undef KEY

static void poll_reset(void *opaque)
{
    PollState *s = opaque;

    memset(s->out, 0, sizeof(s->out));
    memset(s->dir, 0, sizeof(s->dir));
    for (int i = 0; i < ARRAY_SIZE(s->lights); i++) {
        if (s->lights[i]) {
            s->level[i] = s->board->leds[i].low;
            qemu_set_irq(s->lights[i], s->level[i]);
        }
    }
    if (s->board->tx) {
        s->has_byte = false;
        qemu_chr_fe_accept_input(&s->uart);
    }
}

static void poll_init(MachineState *ms)
{
    PollState *s = (PollState *)ms;
    const PollBoard *b = ((PollClass *)MACHINE_GET_CLASS(ms))->board;
    Object *obj = OBJECT(ms);
    MemoryRegion *mem = get_system_memory();
    Clock *clk = clock_new(obj, "cpuclk");
    DeviceState *arm = qdev_new(TYPE_ARMV7M);
    bool tiny = !strcmp(b->cpu, ARM_CPU_TYPE_NAME("cortex-m0"));

    s->board = b;
    memory_region_init_ram(&s->ram, NULL, "board.ram", b->ram_size, &error_fatal);
    memory_region_add_subregion(mem, b->ram, &s->ram);
    if (b->flash_size) {
        memory_region_init_rom(&s->flash, NULL, "board.flash",
                               b->flash_size, &error_fatal);
        memory_region_add_subregion(mem, b->flash, &s->flash);
    }
    if (!b->flash_size || b->flash) {
        memory_region_init_alias(&s->boot, obj, "board.vectors",
                                 b->flash_size ? &s->flash : &s->ram,
                                 0, b->flash_size ? MIN(b->flash, b->flash_size) : b->ram_size);
        memory_region_add_subregion(mem, 0, &s->boot);
    }
    clock_set_hz(clk, b->hz);
    object_property_add_child(obj, "armv7m", OBJECT(arm));
    qdev_prop_set_string(arm, "cpu-type", b->cpu);
    qdev_prop_set_uint32(arm, "num-irq", tiny ? 32 : 128);
    qdev_prop_set_uint8(arm, "num-prio-bits", tiny ? 2 : 4);
    qdev_connect_clock_in(arm, "cpuclk", clk);
    object_property_set_link(OBJECT(arm), "memory", OBJECT(mem), &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(arm), &error_fatal);
    if (!strcmp(MACHINE_GET_CLASS(ms)->name, "kit-stm32h747-disco")) {
        stm32_attach_rmii(arm, true);
    } else if (!strcmp(MACHINE_GET_CLASS(ms)->name, "kit-stm32f7-discovery-bb")) {
        stm32_attach_rmii(arm, false);
    }

    for (int i = 0; i < ARRAY_SIZE(b->leds); i++) {
        const WirePin *p = &b->leds[i];
        LEDState *led;
        if (!p->name) {
            continue;
        }
        map_register(s, p->reg);
        map_register(s, p->set);
        map_register(s, p->clear);
        map_register(s, p->toggle);
        led = led_create_simple(obj, p->low ? GPIO_POLARITY_ACTIVE_LOW :
                                GPIO_POLARITY_ACTIVE_HIGH, p->color, p->name);
        s->lights[i] = qdev_get_gpio_in(DEVICE(led), 0);
    }
#define BIND(n) \
    if (b->keys[n].name) { \
        map_register(s, b->keys[n].reg); \
        object_property_add_bool(obj, "key" #n, get_key##n, set_key##n); \
    }
    BIND(0)
    BIND(1)
    BIND(2)
    BIND(3)
#undef BIND
    if (b->nrf) {
        map_register(s, 0x50000700);
        map_register(s, 0x50000a00);
    }
    if (b->tx) {
        map_register(s, b->tx);
        map_register(s, b->rx);
        map_register(s, b->status);
        qemu_chr_fe_init(&s->uart, serial_hd(0), &error_fatal);
        qemu_chr_fe_set_handlers(&s->uart, can_receive, receive, NULL, NULL,
                                 s, NULL, true);
    }
    qemu_register_reset(poll_reset, s);
    armv7m_load_kernel(ARMV7M(arm)->cpu, ms->kernel_filename, 0,
                      b->flash_size ? b->flash_size : b->ram_size);
}

static void poll_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);
    const PollBoard *b = data;

    ((PollClass *)mc)->board = b;
    mc->desc = b->desc;
    mc->init = poll_init;
    mc->default_cpu_type = b->cpu;
    mc->default_ram_size = 0;
    mc->ignore_memory_transaction_failures = true;
}

#define POLL_MACHINE(id, desc_ptr) { \
    .name = MACHINE_TYPE_NAME(id), \
    .parent = TYPE_MACHINE, \
    .class_size = sizeof(PollClass), \
    .instance_size = sizeof(PollState), \
    .class_init = poll_class_init, \
    .class_data = desc_ptr, \
}
#include "poll_boards.inc"
DEFINE_TYPES(poll_types)
