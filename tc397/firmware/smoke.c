/* SPDX-License-Identifier: MIT
 * Minimal polling firmware: no iLLD, boot ROM, multicore or CSA dependency.
 */
#include <stdint.h>
#include "board_power.h"
#define REG32(a) (*(volatile uint32_t *)(a))
#define UART_TX REG32(0xf0000644u)
#define P13_OUT REG32(0xf003ad00u)
#define P13_OMR REG32(0xf003ad04u)
#define P13_IOCR0 REG32(0xf003ad10u)
#define P13_IN REG32(0xf003ad24u)
#define STM_TIM0 REG32(0xf0001010u)
#define EMULATOR_EXIT REG32(0xbf000028u)

void main(void)
{
    board_power_init();
    const char *message;
    uint32_t start;
    volatile uint32_t *local = (volatile uint32_t *)0xd0001000u;
    volatile uint32_t *global = (volatile uint32_t *)0x70001000u;

    P13_OUT = 15;
    P13_IOCR0 = 0x80808080u;
    P13_OMR = 0x00010000u;
    if ((P13_OUT & 15) != 14 || (P13_IN & 15) != 14) {
        EMULATOR_EXIT = 1;
    }
    P13_OMR = 0x00010001u;
    if ((P13_OUT & 15) != 15) {
        EMULATOR_EXIT = 2;
    }
    *local = 0x12345678u;
    if (*global != 0x12345678u) {
        EMULATOR_EXIT = 3;
    }
    start = STM_TIM0;
    while ((uint32_t)(STM_TIM0 - start) < 50000u) {
    }
    /* Actual CPU MMIO and virtual-time polling of QSPI1 loopback. */
    REG32(0xf0001d00u) = 0;
    REG32(0xf0001d20u) = 0;
    REG32(0xf0001d10u) = 0x21004000u;
    REG32(0xf0001d60u) = (15u << 23) | (1u << 21) | 1;
    REG32(0xf0001d64u) = 0xa55a;
    start = STM_TIM0;
    while ((REG32(0xf0001d40u) & (7u << 19)) == 0) {
        if ((uint32_t)(STM_TIM0 - start) > 5000000u) {
            EMULATOR_EXIT = 4;
        }
    }
    if (REG32(0xf0001d90u) != 0xa55a) {
        EMULATOR_EXIT = 5;
    }
    message = "KIT_A2G_TC397_5V_TFT: CPU0 RAM GPIO STM UART PASS\n";
    while (*message) {
        UART_TX = (uint8_t)*message++;
    }
    message = "QSPI1 LOOPBACK PASS\n";
    while (*message) {
        UART_TX = (uint8_t)*message++;
    }
    EMULATOR_EXIT = 0;
    for (;;) {
    }
}
