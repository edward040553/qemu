/* SPDX-License-Identifier: MIT
 * Real CPU-driven QSPI/CPLD/ILI9341 demo. Polling only, no runtime/CSA calls.
 */
#include <stdint.h>
#include "board_power.h"
#define REG32(a) (*(volatile uint32_t *)(a))

static __attribute__((always_inline)) inline void shift(uint32_t value,
                                                       unsigned bits,
                                                       unsigned last)
{
    REG32(0xf0001c60u) = (8u << 28) | ((bits - 1) << 23) | (1u << 21) | last;
    REG32(0xf0001c64u) = value;
    while (!(REG32(0xf0001c40u) & (7u << 19))) {
    }
    (void)REG32(0xf0001c90u);
}

static __attribute__((always_inline)) inline void write_register(unsigned reg,
                                                                unsigned value)
{
    shift((reg << 22) | (value << 6), 32, 1);
}

static __attribute__((always_inline)) inline void window(unsigned reg,
                                                        unsigned end)
{
    shift(0x100 | reg, 10, 0);
    shift(0, 16, 0);
    shift(0, 16, 0);
    shift(end >> 8, 16, 0);
    shift(end & 255, 16, 0);
    shift(0, 16, 1);
}

void main(void)
{
    board_power_init();
    static const uint16_t colors[10] = {
        0xf800, 0xfd20, 0xffe0, 0x07e0, 0x07ff,
        0x001f, 0x801f, 0xf81f, 0xffff, 0x8410
    };
    const char *message = "TFT DEMO READY\n";
    unsigned x, y;

    REG32(0xf0001c00u) = 0;
    REG32(0xf0001c20u) = 0;
    REG32(0xf0001c10u) = 0x21000000;
    REG32(0xf0001c48u) = 1u << 24;
    REG32(0xf003af00u) = 1;
    REG32(0xf003af10u) = 0x80;
    write_register(0x11, 0);
    write_register(0x3a, 0x55);
    write_register(0x36, 0x20);
    write_register(0x29, 0);
    window(0x2a, 319);
    window(0x2b, 239);
    shift(0x12c, 10, 0);
    for (y = 0; y < 240; y++) {
        for (x = 0; x < 320; x++) {
            shift(colors[x >> 5], 16, 0);
        }
    }
    shift(0, 16, 1);
    while (*message) {
        REG32(0xf0000644u) = (uint8_t)*message++;
    }
    for (;;) {
        __asm__ volatile ("wait");
    }
}
