/*
 * Infineon E52141 PSI5 transceiver SPI model.
 *
 * The customer MCAL driver sends 16-bit command frames. Register writes are
 * acknowledged by returning the 16-bit value with an embedded CRC-6. Register
 * reads use the same encoding. Sensor commands use three, four or five frames.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/tricore/tc4x_e52141.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/module.h"

#define E52141_CMD_WRITE_REG 0x1
#define E52141_CMD_READ_REG  0x2
#define E52141_CMD_SYNC      0x3
#define E52141_CMD_DATA16    0x4
#define E52141_CMD_DATA24    0x5
#define E52141_CMD_DATA32    0x7
#define E52141_CMD_DATA48    0x8

static bool e52141_trace;
static unsigned e52141_trace_count;

static void __attribute__((constructor)) e52141_trace_init(void)
{
    e52141_trace = getenv("TC4X_E52141_TRACE") != NULL;
}

static uint8_t e52141_crc6(const uint16_t *input, unsigned count)
{
    uint8_t result = 0x15;

    for (unsigned i = 0; i < count; i++) {
        uint16_t data = input[i];

        for (unsigned bit = 0; bit < 16; bit++) {
            result <<= 1;
            if (data & 0x8000) {
                result |= 1;
            }
            if (result & 0x40) {
                result ^= 0x19;
            }
            data <<= 1;
        }
    }
    return result & 0x3f;
}

static void e52141_seal_response(TC4xE52141State *s, unsigned last)
{
    uint16_t words[TC4X_E52141_MAX_RESPONSE];

    for (unsigned i = 0; i <= last; i++) {
        words[i] = s->response[i];
    }
    words[last] &= 0xffc0;
    s->response[last] =
        words[last] | e52141_crc6(words + 1, last);
}

static void e52141_encode_value(TC4xE52141State *s, uint16_t value)
{
    s->response[1] = (value >> 10) & 0x3f;
    s->response[2] = (value & 0x3ff) << 6;
    e52141_seal_response(s, 2);
}

static void e52141_start_frame(TC4xE52141State *s, uint16_t mosi)
{
    memset(s->response, 0, sizeof(s->response));
    s->command = (mosi >> 12) & 0xf;
    s->address = (mosi >> 6) & 0x3f;
    s->write_high = mosi & 0x3f;

    switch (s->command) {
    case E52141_CMD_WRITE_REG:
        s->length = 3;
        break;
    case E52141_CMD_READ_REG:
        s->length = 3;
        e52141_encode_value(s, s->regs[s->address]);
        break;
    case E52141_CMD_SYNC:
        s->length = 1;
        break;
    case E52141_CMD_DATA16:
        s->length = 3;
        e52141_encode_value(s, 0);
        break;
    case E52141_CMD_DATA24:
        s->length = 4;
        e52141_seal_response(s, 3);
        break;
    case E52141_CMD_DATA32:
        s->length = 4;
        e52141_seal_response(s, 3);
        break;
    case E52141_CMD_DATA48:
        s->length = 5;
        e52141_seal_response(s, 4);
        break;
    default:
        s->length = 1;
        break;
    }
}

static uint32_t e52141_transfer_word(SSIPeripheral *dev, uint32_t value)
{
    TC4xE52141State *s = TC4X_E52141(dev);
    uint16_t mosi = value;

    if (s->index == 0) {
        e52141_start_frame(s, mosi);
    } else if (s->index == 1 && s->command == E52141_CMD_WRITE_REG) {
        uint16_t reg_value =
            (s->write_high << 10) | ((mosi >> 6) & 0x3ff);

        s->regs[s->address] = reg_value;
        e52141_encode_value(s, reg_value);
    }

    value = s->response[s->index++];
    if (e52141_trace && e52141_trace_count++ < 16) {
        fprintf(stderr, "E52141XFER n=%u mosi=%04x miso=%04x idx=%u len=%u\n",
                e52141_trace_count, mosi, (uint16_t)value,
                s->index, s->length);
    }
    if (s->index >= s->length) {
        s->index = 0;
        s->length = 0;
    }
    return value;
}

static void e52141_reset(DeviceState *dev)
{
    TC4xE52141State *s = TC4X_E52141(dev);

    memset(s->regs, 0xff, sizeof(s->regs));
    memset(s->response, 0, sizeof(s->response));
    s->command = 0;
    s->address = 0;
    s->write_high = 0;
    s->index = 0;
    s->length = 0;
}

static void e52141_realize(SSIPeripheral *dev, Error **errp)
{
    (void)errp;
    if (e52141_trace) {
        fprintf(stderr, "E52141REALIZE\n");
    }
}

static int e52141_post_load(void *opaque, int version_id)
{
    TC4xE52141State *s = opaque;

    return s->index >= TC4X_E52141_MAX_RESPONSE ||
           s->length > TC4X_E52141_MAX_RESPONSE ? -EINVAL : 0;
}

static const VMStateDescription vmstate_e52141 = {
    .name = TYPE_TC4X_E52141,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = e52141_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_SSI_PERIPHERAL(parent_obj, TC4xE52141State),
        VMSTATE_UINT16_ARRAY(regs, TC4xE52141State,
                             TC4X_E52141_REG_COUNT),
        VMSTATE_UINT16(command, TC4xE52141State),
        VMSTATE_UINT16(address, TC4xE52141State),
        VMSTATE_UINT16(write_high, TC4xE52141State),
        VMSTATE_UINT16_ARRAY(response, TC4xE52141State,
                             TC4X_E52141_MAX_RESPONSE),
        VMSTATE_UINT8(index, TC4xE52141State),
        VMSTATE_UINT8(length, TC4xE52141State),
        VMSTATE_END_OF_LIST()
    },
};

static void e52141_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    SSIPeripheralClass *ssc = SSI_PERIPHERAL_CLASS(klass);

    device_class_set_legacy_reset(dc, e52141_reset);
    dc->vmsd = &vmstate_e52141;
    ssc->realize = e52141_realize;
    ssc->transfer_word = e52141_transfer_word;
    ssc->cs_polarity = SSI_CS_LOW;
}

static const TypeInfo e52141_type = {
    .name = TYPE_TC4X_E52141,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(TC4xE52141State),
    .class_init = e52141_class_init,
};

static void e52141_register_types(void)
{
    type_register_static(&e52141_type);
}

type_init(e52141_register_types)
