/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Byte polling console. No interrupts, clock or FIFO simulation. */
#ifndef HW_KIT_UART_H
#define HW_KIT_UART_H
#include "chardev/char-fe.h"
#include "system/reset.h"
#include "system/system.h"
#include "system/address-spaces.h"

typedef struct KitUart {
    MemoryRegion io;
    CharFrontend chr;
    unsigned tx, rx, status, ready, avail;
    uint8_t byte;
    bool full;
} KitUart;

static int kit_can_read(void *opaque)
{
    KitUart *s = opaque;
    return !s->full;
}

static void kit_receive(void *opaque, const uint8_t *bytes, int len)
{
    KitUart *s = opaque;

    if (len) {
        s->byte = bytes[0];
        s->full = true;
    }
}

static void kit_clear(void *opaque)
{
    KitUart *s = opaque;
    s->full = false;
    qemu_chr_fe_accept_input(&s->chr);
}

static uint64_t kit_read(void *opaque, hwaddr addr, unsigned size)
{
    KitUart *s = opaque;

    if (addr == s->status) {
        return s->ready | (s->full ? s->avail : 0);
    }
    if (addr == s->rx) {
        uint8_t c = s->byte;
        kit_clear(s);
        return c;
    }
    return 0;
}

static void kit_write(void *opaque, hwaddr addr, uint64_t v, unsigned size)
{
    KitUart *s = opaque;
    uint8_t c = v;

    if (addr == s->tx) {
        qemu_chr_fe_write_all(&s->chr, &c, 1);
    }
}

static inline void kit_uart_port(Object *obj, unsigned port, hwaddr base, unsigned tx, unsigned rx,
                     unsigned status, unsigned ready, unsigned avail)
{
    static const MemoryRegionOps ops = {
        .read = kit_read, .write = kit_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
    };
    KitUart *s = g_new0(KitUart, 1);

    s->tx = tx;
    s->rx = rx;
    s->status = status;
    s->ready = ready;
    s->avail = avail;
    memory_region_init_io(&s->io, obj, &ops, s, "kit.uart", 0x100);
    memory_region_add_subregion(get_system_memory(), base, &s->io);
    qemu_chr_fe_init(&s->chr, serial_hd(port), &error_fatal);
    qemu_chr_fe_set_handlers(&s->chr, kit_can_read, kit_receive,
                             NULL, NULL, s, NULL, true);
    qemu_register_reset(kit_clear, s);
}

static inline void kit_uart(Object *obj, hwaddr base, unsigned tx, unsigned rx,
                            unsigned status, unsigned ready, unsigned avail)
{
    kit_uart_port(obj, 0, base, tx, rx, status, ready, avail);
}
#endif
