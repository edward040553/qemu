/* SPDX-License-Identifier: GPL-2.0-or-later */
/* RSK+ RZ/T2M, R9A07G075: port registers, classic CAN0 mailbox path. */
#include "hw/misc/led.h"
#include "hw/core/irq.h"
#include "qapi/visitor.h"

typedef struct RskIo {
    MemoryRegion gpio[2], can;
    uint8_t port[0x1000], buf[0x11000];
    uint8_t incoming[16], count;
    bool keys[2], connected;
    qemu_irq leds[4];
    CharFrontend bridge;
} RskIo;

static const unsigned rsk_pins[] = { 19 * 8 + 6, 19 * 8 + 4, 20 * 8, 23 * 8 + 4 };

static void rsk_drive(RskIo *s)
{
    for (int i = 0; i < 4; i++) {
        unsigned p = rsk_pins[i] / 8, bit = rsk_pins[i] % 8;
        uint16_t mode = lduw_le_p(s->port + 0x200 + 2 * p);
        bool output = (mode & (2 << (2 * bit))) && !(s->port[0x400 + p] & BIT(bit));
        qemu_set_irq(s->leds[i], output && (s->port[p] & BIT(bit)));
    }
}

static uint64_t rsk_read(void *opaque, hwaddr a, unsigned size)
{
    RskIo *s = opaque;

    if (a == 0x80a) {
        return s->keys[0] ? 0 : BIT(5);
    }
    if (a == 0x810) {
        return s->keys[1] ? 0 : BIT(3);
    }
    return ldn_le_p(s->port + a, size);
}

static void rsk_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    RskIo *s = opaque;

    stn_le_p(s->port + a, size, v);
    rsk_drive(s);
}

static void rsk_reset(void *opaque)
{
    RskIo *s = opaque;

    memset(s->port, 0, sizeof(s->port));
    memset(s->buf, 0, sizeof(s->buf));
    s->buf[4] = s->buf[8] = s->buf[0x88] = s->buf[0x8c] = 1;
    rsk_drive(s);
}

static void rsk_key(Object *obj, Visitor *v, const char *name, void *opaque,
                    Error **errp)
{
    visit_type_bool(v, name, opaque, errp);
}

static bool rsk_online(RskIo *s)
{
    return !(s->buf[4] & 7) && !(s->buf[0x88] & 7);
}

static int rsk_space(void *opaque)
{
    RskIo *s = opaque;
    return 16 - s->count;
}

static void rsk_in(void *opaque, const uint8_t *buf, int len)
{
    RskIo *s = opaque;
    uint32_t id;
    unsigned rules;

    if (len <= 0 || len > rsk_space(s)) {
        return;
    }
    memcpy(s->incoming + s->count, buf, len);
    s->count += len;
    if (s->count < 16) {
        return;
    }
    s->count = 0;
    id = ldl_be_p(s->incoming);
    if (!rsk_online(s) || s->incoming[4] > 8 || (id & BIT(29))) {
        return;
    }
    rules = (ldl_le_p(s->buf + 0x9c) >> 16) & 511;
    for (unsigned i = 0; i < MIN(rules, 16); i++) {
        uint8_t *rule = s->buf + 0x1800 + i * 16;
        uint32_t p0 = ldl_le_p(rule + 8);
        unsigned index = (p0 >> 8) & 31;
        uint8_t *rx = s->buf + 0x2000 + index * 128;

        if (((id ^ ldl_le_p(rule)) & ldl_le_p(rule + 4)) ||
            !(p0 & BIT(15)) || index >= s->buf[0xac]) {
            continue;
        }
        stl_le_p(rx, id);
        stl_le_p(rx + 4, (uint32_t)s->incoming[4] << 28);
        memcpy(rx + 12, s->incoming + 8, 8);
        s->buf[0xb0 + index / 8] |= BIT(index % 8);
        break;
    }
}

static uint64_t rsk_can_read(void *opaque, hwaddr a, unsigned size)
{
    RskIo *s = opaque;
    return ldn_le_p(s->buf + a, size);
}

static void rsk_can_write(void *opaque, hwaddr a, uint64_t v, unsigned size)
{
    RskIo *s = opaque;

    if (a == 0xb0) {
        v &= ldl_le_p(s->buf + 0xb0);
    }
    if (a >= 0x1800 && a < 0x1900 && !(s->buf[0x99] & 1)) {
        return;
    }
    stn_le_p(s->buf + a, size, v);
    if (a == 4 || a == 0x88) {
        s->buf[a + 4] = v & 7;
    }
    if (a >= 0x2d0 && a < 0x2f0 && (v & 1) && rsk_online(s)) {
        unsigned slot = a - 0x2d0;
        uint8_t *tx = s->buf + 0x10000 + slot * 128;
        uint8_t frame[16] = { 0 };

        frame[4] = tx[7] >> 4;
        if (!s->connected || frame[4] > 8 || (tx[8] & 4)) {
            return;
        }
        stl_be_p(frame, ldl_le_p(tx) & 0xdfffffff);
        memcpy(frame + 8, tx + 12, frame[4]);
        qemu_chr_fe_write_all(&s->bridge, frame, sizeof(frame));
        s->buf[a] = 0;
        s->buf[0x7d0 + slot] = 2;
    }
}

static const MemoryRegionOps rsk_port_ops = {
    .read = rsk_read, .write = rsk_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};
static const MemoryRegionOps rsk_bus_ops = {
    .read = rsk_can_read, .write = rsk_can_write, .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void rsk_init(Object *obj)
{
    RskIo *s = g_new0(RskIo, 1);
    Chardev *bridge = qemu_chr_find("can0");
    static const LEDColor colors[] = {
        LED_COLOR_GREEN, LED_COLOR_YELLOW, LED_COLOR_RED, LED_COLOR_RED,
    };

    for (int i = 0; i < 4; i++) {
        g_autofree char *name = g_strdup_printf("LED%d", i);
        LEDState *led = led_create_simple(obj, GPIO_POLARITY_ACTIVE_HIGH, colors[i], name);
        s->leds[i] = qdev_get_gpio_in(DEVICE(led), 0);
    }
    for (int i = 0; i < 2; i++) {
        object_property_add(obj, i ? "SW2" : "SW1", "bool", rsk_key, rsk_key,
                            NULL, &s->keys[i]);
        memory_region_init_io(&s->gpio[i], obj, &rsk_port_ops, s,
                              i ? "gpio.sr" : "gpio.nsr", sizeof(s->port));
        memory_region_add_subregion(get_system_memory(),
                                    i ? 0x81030000 : 0x800a0000, &s->gpio[i]);
    }
    memory_region_init_io(&s->can, obj, &rsk_bus_ops, s, "can0", sizeof(s->buf));
    memory_region_add_subregion(get_system_memory(), 0x80020000, &s->can);
    if (bridge) {
        s->connected = true;
        qemu_chr_fe_init(&s->bridge, bridge, &error_fatal);
        qemu_chr_fe_set_handlers(&s->bridge, rsk_space, rsk_in, NULL, NULL,
                                 s, NULL, true);
    }
    qemu_register_reset(rsk_reset, s);
}
