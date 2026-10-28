/*
 * TC3X7 TFT board SPI-to-parallel bridge and ILI9341 RGB565 display subset.
 * SSI transfers are single bits. Bridge wire protocol: board manual 3.4.
 * Gamma, tearing, scrolling, power/analogue registers and GRAM reads pending.
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "hw/ssi/ssi.h"
#include "hw/core/qdev-properties.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "migration/vmstate.h"
#include "ui/console.h"

#define TYPE_TC397_TFT "tc397-tft"
OBJECT_DECLARE_SIMPLE_TYPE(TC397TFTState, TC397_TFT)

enum { HEADER, WRITE_DATA, WRITE_DUMMY, READ_DELAY, READ_DATA };

struct TC397TFTState {
    SSIPeripheral parent_obj;
    QemuConsole *con;
    uint16_t pixels[240 * 320];
    uint16_t x0, x1, y0, y1, x, y;
    uint8_t command, madctl, format;
    uint8_t params[4], param_count;
    bool sleeping, display_on, inverted, backlight, dirty;
    unsigned phase, count;
    uint32_t shift;
    uint8_t bridge_command;
    uint16_t pending, read_word;
    bool read, continuous, have_pending;
};

static unsigned lcd_width(TC397TFTState *s)
{
    return (s->madctl & 0x20) ? 320 : 240;
}

static unsigned lcd_height(TC397TFTState *s)
{
    return (s->madctl & 0x20) ? 240 : 320;
}

static void lcd_cursor_step(TC397TFTState *s)
{
    if (++s->x > s->x1) {
        s->x = s->x0;
        if (++s->y > s->y1) {
            s->y = s->y0;
        }
    }
}

static void lcd_defaults(TC397TFTState *s)
{
    memset(s->pixels, 0, sizeof(s->pixels));
    s->madctl = 0;
    s->format = 0x66;
    s->x0 = s->y0 = s->x = s->y = 0;
    s->x1 = 239;
    s->y1 = 319;
    s->command = s->param_count = 0;
    s->sleeping = true;
    s->display_on = s->inverted = false;
    s->dirty = true;
}

static void lcd_command(TC397TFTState *s, uint8_t command)
{
    s->command = command;
    s->param_count = 0;
    switch (command) {
    case 0x01:
        /* Software reset preserves GRAM, MADCTL and pixel format. */
        s->x0 = s->y0 = s->x = s->y = 0;
        s->x1 = lcd_width(s) - 1;
        s->y1 = lcd_height(s) - 1;
        s->sleeping = true;
        s->display_on = s->inverted = false;
        break;
    case 0x10:
        s->sleeping = true;
        break;
    case 0x11:
        s->sleeping = false;
        break;
    case 0x20:
        s->inverted = false;
        break;
    case 0x21:
        s->inverted = true;
        break;
    case 0x28:
        s->display_on = false;
        break;
    case 0x29:
        s->display_on = true;
        break;
    case 0x2c:
        s->x = s->x0;
        s->y = s->y0;
        break;
    case 0x3c: /* write memory continue retains the address cursor */
        break;
    case 0x00:
    case 0x2a:
    case 0x2b:
    case 0x36:
    case 0x3a:
    case 0x0b:
    case 0x0c:
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "tc397-tft: command 0x%02x pending\n", command);
        break;
    }
    s->dirty = true;
}

static void lcd_data(TC397TFTState *s, uint16_t value)
{
    if (s->command == 0x2c || s->command == 0x3c) {
        unsigned nx = (s->madctl & 0x20) ? s->y : s->x;
        unsigned ny = (s->madctl & 0x20) ? s->x : s->y;

        if (s->format != 0x55) {
            qemu_log_mask(LOG_UNIMP, "tc397-tft: only RGB565 pixel writes supported\n");
            return;
        }
        if (nx < 240 && ny < 320) {
            if (s->madctl & 0x40) {
                nx = 239 - nx;
            }
            if (s->madctl & 0x80) {
                ny = 319 - ny;
            }
            s->pixels[ny * 240 + nx] = value;
            s->dirty = true;
        }
        lcd_cursor_step(s);
    } else if (s->command == 0x2a || s->command == 0x2b) {
        if (s->param_count < 4) {
            s->params[s->param_count++] = value & 0xff;
        }
        if (s->param_count == 4) {
            uint16_t start = (s->params[0] << 8) | s->params[1];
            uint16_t end = (s->params[2] << 8) | s->params[3];

            if (start > end) {
                qemu_log_mask(LOG_GUEST_ERROR, "tc397-tft: invalid address window\n");
                return;
            }
            if (s->command == 0x2a) {
                s->x0 = start;
                s->x1 = end;
            } else {
                s->y0 = start;
                s->y1 = end;
            }
        }
    } else if (s->command == 0x36) {
        s->madctl = value & 0xff;
        s->dirty = true;
    } else if (s->command == 0x3a) {
        s->format = value & 0xff;
    }
}

static uint16_t lcd_read(TC397TFTState *s)
{
    switch (s->bridge_command) {
    case 0x0b:
        return s->madctl;
    case 0x0c:
        /* Read pixel format returns DBI bits, not the COLMOD write byte. */
        return s->format & 7;
    default:
        qemu_log_mask(LOG_UNIMP, "tc397-tft: register read 0x%02x pending\n",
                      s->bridge_command);
        return 0;
    }
}

static void bridge_reset(TC397TFTState *s)
{
    s->phase = HEADER;
    s->count = s->shift = 0;
    s->read = s->continuous = s->have_pending = false;
}

static uint32_t bridge_transfer(SSIPeripheral *dev, uint32_t bit)
{
    TC397TFTState *s = TC397_TFT(dev);
    unsigned output = s->phase == READ_DATA ?
                      (s->read_word >> (15 - s->count)) & 1 : 0;

    s->shift = (s->shift << 1) | (bit & 1);
    s->count++;
    switch (s->phase) {
    case HEADER:
        if (s->count == 2) {
            s->read = (s->shift >> 1) & 1;
            s->continuous = s->shift & 1;
        }
        if (s->count == (s->read ? 16 : 10)) {
            s->bridge_command = s->read ? (s->shift >> 6) & 0xff :
                                         s->shift & 0xff;
            if (!s->read) {
                lcd_command(s, s->bridge_command);
            }
            s->phase = s->read ? READ_DELAY : WRITE_DATA;
            s->count = s->shift = 0;
        }
        break;
    case WRITE_DATA:
        if (s->count == 16) {
            if (s->continuous) {
                /* CPLD is one data word behind: final dummy clocks are required. */
                if (s->have_pending) {
                    lcd_data(s, s->pending);
                }
                s->pending = s->shift;
                s->have_pending = true;
            } else {
                s->pending = s->shift;
                s->phase = WRITE_DUMMY;
            }
            s->count = s->shift = 0;
        }
        break;
    case WRITE_DUMMY:
        if (s->count == 6) {
            lcd_data(s, s->pending);
            bridge_reset(s);
        }
        break;
    case READ_DELAY:
        if (s->count == 10) {
            s->read_word = lcd_read(s);
            s->phase = READ_DATA;
            s->count = s->shift = 0;
        }
        break;
    case READ_DATA:
        if (s->count == 16) {
            if (s->continuous) {
                s->read_word = lcd_read(s);
                s->count = s->shift = 0;
            } else {
                bridge_reset(s);
            }
        }
        break;
    }
    return output;
}

static int bridge_cs(SSIPeripheral *dev, bool level)
{
    if (level) {
        bridge_reset(TC397_TFT(dev));
    }
    return 0;
}

static void lcd_backlight(void *opaque, int line, int level)
{
    TC397TFTState *s = opaque;

    s->backlight = !!level;
    s->dirty = true;
}

static bool lcd_update(void *opaque)
{
    TC397TFTState *s = opaque;
    unsigned width = lcd_width(s), height = lcd_height(s), x, y;
    DisplaySurface *surface = qemu_console_surface(s->con);

    if (!s->dirty) {
        return true;
    }
    if (surface_width(surface) != width || surface_height(surface) != height) {
        qemu_console_resize(s->con, width, height);
        surface = qemu_console_surface(s->con);
    }
    for (y = 0; y < height; y++) {
        uint32_t *row = (uint32_t *)(surface_data(surface) + y * surface_stride(surface));

        for (x = 0; x < width; x++) {
            unsigned nx = (s->madctl & 0x20) ? y : x;
            unsigned ny = (s->madctl & 0x20) ? x : y;
            uint16_t p = s->pixels[ny * 240 + nx];
            unsigned r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
            uint32_t color;

            if (s->madctl & 8) {
                unsigned tmp = r;
                r = b;
                b = tmp;
            }
            color = (((r << 3) | (r >> 2)) << 16) |
                     (((g << 2) | (g >> 4)) << 8) | (b << 3) | (b >> 2);
            if (s->inverted) {
                color ^= 0xffffff;
            }
            row[x] = (!s->sleeping && s->display_on && s->backlight) ? color : 0;
        }
    }
    s->dirty = false;
    qemu_console_update(s->con, 0, 0, width, height);
    return true;
}

static void lcd_invalidate(void *opaque)
{
    TC397_TFT(opaque)->dirty = true;
}

static const GraphicHwOps lcd_ops = {
    .invalidate = lcd_invalidate,
    .gfx_update = lcd_update,
};

static void lcd_reset(DeviceState *dev)
{
    TC397TFTState *s = TC397_TFT(dev);

    lcd_defaults(s);
    bridge_reset(s);
}

static void lcd_realize(SSIPeripheral *dev, Error **errp)
{
    TC397TFTState *s = TC397_TFT(dev);

    s->con = qemu_graphic_console_create(DEVICE(dev), 0, &lcd_ops, s);
    qemu_console_resize(s->con, 240, 320);
    qdev_init_gpio_in_named(DEVICE(dev), lcd_backlight, "backlight", 1);
}

static const VMStateDescription lcd_vmstate = {
    .name = TYPE_TC397_TFT,
    .unmigratable = true,
};

static void lcd_class_init(ObjectClass *oc, const void *data)
{
    SSIPeripheralClass *sc = SSI_PERIPHERAL_CLASS(oc);
    DeviceClass *dc = DEVICE_CLASS(oc);

    sc->realize = lcd_realize;
    sc->transfer = bridge_transfer;
    sc->set_cs = bridge_cs;
    sc->cs_polarity = SSI_CS_LOW;
    device_class_set_legacy_reset(dc, lcd_reset);
    dc->vmsd = &lcd_vmstate;
    set_bit(DEVICE_CATEGORY_DISPLAY, dc->categories);
}

static const TypeInfo lcd_info = {
    .name = TYPE_TC397_TFT,
    .parent = TYPE_SSI_PERIPHERAL,
    .instance_size = sizeof(TC397TFTState),
    .class_init = lcd_class_init,
};

static void lcd_register_types(void)
{
    type_register_static(&lcd_info);
}
type_init(lcd_register_types)
