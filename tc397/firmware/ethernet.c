/* SPDX-License-Identifier: MIT
 * CPU0 sends a raw Ethernet frame and receives a host reply through GETH DMA.
 */
#include <stdint.h>
#include "board_power.h"
#define REG(a) (*(volatile uint32_t *)(a))
#define MAC(o) REG(0xf001d000u + (o))
#define CH(o) REG(0xf001e100u + (o))
#define TX_DESC ((volatile uint32_t *)0x70010000u)
#define RX_DESC ((volatile uint32_t *)0x70010100u)
#define TX_BUF ((volatile uint8_t *)0x70011000u)
#define RX_BUF ((volatile uint8_t *)0x70012000u)
void main(void)
{
    board_power_init();
    for (unsigned i = 0; i < 64; i++) {
        TX_BUF[i] = i < 6 ? 0xff : i == 12 ? 0x88 : i == 13 ? 0xb5 : i;
    }
    /* Discover the board PHY through Clause 22 MDIO. */
    MAC(0x200) = (1u << 21) | (2u << 16) | (3u << 2) | 1;
    while (MAC(0x200) & 1) { }
    if ((MAC(0x204) & 0xffffu) != 0x001cu) { REG(0xbf000028u) = 20; }
    MAC(0x2000) = 0;
    MAC(0x1000) = 1;
    while (MAC(0x1000) & 1) { }
    MAC(8) = 1; /* promiscuous for the test reply */
    MAC(0) = (1u << 21) | (1u << 13) | 3;
    TX_DESC[0] = (uint32_t)TX_BUF;
    TX_DESC[1] = 0;
    TX_DESC[2] = 64u | (1u << 31);
    TX_DESC[3] = 64u | (1u << 31) | (1u << 29) | (1u << 28);
    RX_DESC[0] = (uint32_t)RX_BUF;
    RX_DESC[1] = RX_DESC[2] = 0;
    RX_DESC[3] = (1u << 31) | (1u << 30) | (1u << 24);
    __asm__ volatile("dsync" ::: "memory");
    CH(0x14) = (uint32_t)TX_DESC;
    CH(0x1c) = (uint32_t)RX_DESC;
    CH(0x2c) = CH(0x30) = 0;
    CH(0x28) = (uint32_t)RX_DESC + 16;
    CH(8) = (1536u << 1) | 1;
    CH(0x20) = (uint32_t)TX_DESC + 16;
    CH(4) = 1;
    uint32_t begin = REG(0xf0001010u);
    while (RX_DESC[3] & (1u << 31)) {
        if ((uint32_t)(REG(0xf0001010u) - begin) > 250000000u) {
            REG(0xbf000028u) = 21;
        }
    }
    if ((TX_DESC[3] & (1u << 31)) || !(CH(0x60) & 1) ||
        (RX_DESC[3] & 0x7fffu) != 64u || !(CH(0x60) & (1u << 6))) {
        REG(0xbf000028u) = 22;
    }
    for (unsigned i = 0; i < 64; i++) {
        uint8_t expect = i < 6 ? 0xff : i == 12 ? 0x88 : i == 13 ? 0xb5 : (i ^ 0x5a);
        if (RX_BUF[i] != expect) { REG(0xbf000028u) = 23; }
    }
    const char *msg = "GETH CPU DMA HOST TX RX PASS\n";
    while (*msg) { REG(0xf0000644u) = (uint8_t)*msg++; }
    REG(0xbf000028u) = 0;
    for (;;) { }
}
