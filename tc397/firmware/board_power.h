/* SPDX-License-Identifier: MIT
 * Board startup matching Infineon's SPI_TLF example: disable external WWD
 * and ERR monitoring through protected SPI transactions before polling demos.
 */
#ifndef BOARD_POWER_H
#define BOARD_POWER_H
#include <stdint.h>
#define POWER_REG(a) (*(volatile uint32_t *)(a))
static __attribute__((always_inline)) inline uint32_t power_spi(uint32_t word)
{
    POWER_REG(0xf0001e60u) = (1u << 28) | (14u << 23) | (1u << 21) | 1u;
    POWER_REG(0xf0001e64u) = word;
    while (!(POWER_REG(0xf0001e40u) & (7u << 19))) { }
    return POWER_REG(0xf0001e90u) & 255u;
}
static __attribute__((always_inline)) inline void board_power_init(void)
{
    uint32_t core;
    __asm__ volatile("mfcr %0, 0xfe1c" : "=d"(core));
    if (core != 0) { return; }
    POWER_REG(0xf0001e00u) = 0;
    POWER_REG(0xf0001e24u) = (1u << 14) | 9u;
    POWER_REG(0xf0001e48u) = 1u << 17;
    POWER_REG(0xf0001e10u) = (1u << 29) | (1u << 24);
    power_spi(0x4300u | 0xabu);
    power_spi(0x4300u | 0xefu);
    power_spi(0x4300u | 0x56u);
    power_spi(0x4300u | 0x12u);
    uint32_t wwd = power_spi(0x0d00u);
    power_spi(0x4600u | (wwd & ~8u));
    uint32_t err = power_spi(0x0c00u);
    power_spi(0x4500u | (err & ~8u));
    power_spi(0x4300u | 0xdfu);
    power_spi(0x4300u | 0x34u);
    power_spi(0x4300u | 0xbeu);
    power_spi(0x4300u | 0xcau);
}
#endif
