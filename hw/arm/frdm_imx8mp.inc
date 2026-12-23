#include "hw/i2c/i2c.h"
/* SPDX-License-Identifier: GPL-2.0-or-later */
/* FRDM-IMX8MPLUS. PCAL6416 basic registers on I2C1, address 0x20. */
typedef struct FrdmIO {
    I2CSlave parent;
    uint8_t reg[8], cmd;
    bool first;
    qemu_irq rgb[3];
} FrdmIO;

static void frdm_rgb(FrdmIO *io)
{
    unsigned val = io->reg[3] & ~io->reg[7];
    for (int i = 0; i < 3; i++) {
        qemu_set_irq(io->rgb[i], (val >> (5 + i)) & 1);
    }
}

static int frdm_event(I2CSlave *slave, enum i2c_event event)
{
    FrdmIO *io = (FrdmIO *)slave;
    if (event == I2C_START_SEND) {
        io->first = true;
    }
    return 0;
}

static int frdm_write(I2CSlave *slave, uint8_t value)
{
    FrdmIO *io = (FrdmIO *)slave;
    if (io->first) {
        io->first = false;
        io->cmd = value;
    } else if (io->cmd < 8) {
        if (io->cmd >= 2) {
            io->reg[io->cmd] = value;
            frdm_rgb(io);
        }
        io->cmd ^= 1;
    }
    return 0;
}

static uint8_t frdm_read(I2CSlave *slave)
{
    FrdmIO *io = (FrdmIO *)slave;
    unsigned r = io->cmd;
    if (r >= 8) {
        return 0xff;
    }
    io->cmd ^= 1;
    return r < 2 ? ((io->reg[r + 2] & ~io->reg[r + 6]) ^ io->reg[r + 4])
                 : io->reg[r];
}

static void frdm_io_reset(DeviceState *dev)
{
    FrdmIO *io = (FrdmIO *)dev;
    memset(io->reg, 0, sizeof(io->reg));
    io->cmd = 0;
    io->reg[2] = io->reg[3] = io->reg[6] = io->reg[7] = 0xff;
    frdm_rgb(io);
}

static void frdm_io_class(ObjectClass *oc, const void *data)
{
    I2CSlaveClass *sc = I2C_SLAVE_CLASS(oc);
    sc->send = frdm_write;
    sc->recv = frdm_read;
    sc->event = frdm_event;
    device_class_set_legacy_reset(DEVICE_CLASS(oc), frdm_io_reset);
}

static void frdm_key(Object *obj, Visitor *v, const char *name, void *opaque,
                     Error **errp)
{
    FslImx8mpEvkState *s = opaque;
    if (visit_type_bool(v, name, &s->user, errp)) {
        qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->soc.gpio[2]), 14), !s->user);
    }
}

static bool frdm_ready(CanBusClientState *client)
{
    return true;
}

static ssize_t frdm_tx(CanBusClientState *client, const qemu_can_frame *f,
                       size_t count)
{
    FslImx8mpEvkState *s = container_of(client, FslImx8mpEvkState, transceiver);
    for (size_t i = 0; i < count; i++) {
        uint8_t buf[16] = { 0 };
        if (f[i].can_dlc <= 8) {
            stl_be_p(buf, f[i].can_id);
            buf[4] = f[i].can_dlc;
            memcpy(buf + 8, f[i].data, buf[4]);
            qemu_chr_fe_write_all(&s->bridge, buf, sizeof(buf));
        }
    }
    return count;
}

static CanBusClientInfo frdm_info = {
    .can_receive = frdm_ready, .receive = frdm_tx,
};

static int frdm_space(void *opaque)
{
    FslImx8mpEvkState *s = opaque;
    return sizeof(s->wire) - s->used;
}

static void frdm_rx(void *opaque, const uint8_t *data, int len)
{
    FslImx8mpEvkState *s = opaque;
    memcpy(s->wire + s->used, data, len);
    s->used += len;
    if (s->used == sizeof(s->wire)) {
        qemu_can_frame f = { .can_id = ldl_be_p(s->wire), .can_dlc = s->wire[4] };
        s->used = 0;
        if (f.can_dlc <= 8 && !(f.can_id & QEMU_CAN_ERR_FLAG)) {
            memcpy(f.data, s->wire + 8, f.can_dlc);
            can_bus_client_send(&s->transceiver, &f, 1);
        }
    }
}

static void frdm_reset(MachineState *ms, ResetType type)
{
    FslImx8mpEvkState *s = IMX8MPEVK_MACHINE(ms);
    qemu_devices_reset(type);
    qemu_set_irq(qdev_get_gpio_in(DEVICE(&s->soc.gpio[2]), 14), !s->user);
}

static void frdm_init(FslImx8mpEvkState *s)
{
    static const LEDColor colors[] = { LED_COLOR_RED, LED_COLOR_GREEN, LED_COLOR_BLUE };
    FrdmIO *io = (FrdmIO *)i2c_slave_create_simple(s->soc.i2c[0].bus,
                                                   "frdm-pcal6416", 0x20);
    Chardev *can = qemu_chr_find("can1");

    for (int i = 0; i < 3; i++) {
        g_autofree char *name = g_strdup_printf("D16.%c", "RGB"[i]);
        LEDState *led = led_create_simple(OBJECT(s), GPIO_POLARITY_ACTIVE_HIGH,
                                          colors[i], name);
        io->rgb[i] = qdev_get_gpio_in(DEVICE(led), 0);
    }
    object_property_add(OBJECT(s), "USER", "bool", frdm_key, frdm_key, NULL, s);
    if (can && s->canbus[0]) {
        s->transceiver.info = &frdm_info;
        can_bus_insert_client(s->canbus[0], &s->transceiver);
        qemu_chr_fe_init(&s->bridge, can, &error_fatal);
        qemu_chr_fe_set_handlers(&s->bridge, frdm_space, frdm_rx, NULL, NULL,
                                 s, NULL, true);
    }
}

static void frdm_class(ObjectClass *oc, const void *data)
{
    MACHINE_CLASS(oc)->reset = frdm_reset;
    MACHINE_CLASS(oc)->desc = "NXP FRDM-IMX8MPLUS (A53)";
}
