/* SPDX-License-Identifier: MIT
 * Six real TCG CPUs: local RAM isolation, shared LMU rendezvous and IRQ/RFE.
 */
#include <stdint.h>
#include "board_power.h"
#define REG(a) (*(volatile uint32_t *)(a))
#define SLOT(id, off) REG(0x90001000u + (id) * 32u + (off))
extern void _start(void);
extern void irq_vectors(void);
__asm__(
    ".section .text.irq,\"ax\",@progbits\n"
    ".balign 512\n"
    ".global irq_vectors\n"
    "irq_vectors:\n"
    ".space 256\n"
    "j irq_handler\n"
    ".space 28\n"
    "irq_handler:\n"
    "svlcx\n"
    "mfcr %d15, 0xfe1c\n"
    "sh %d15, 5\n"
    "movh.a %a2, 0x9000\n"
    "lea %a2, [%a2]0x1008\n"
    "addsc.a %a2, %a2, %d15, 0\n"
    "ld.w %d0, [%a2]0\n"
    "add %d0, 1\n"
    "st.w [%a2]0, %d0\n"
    "rslcx\n"
    "rfe\n"
    ".text\n");
void main(void)
{
    board_power_init();
    uint32_t id;
    __asm__ volatile("mfcr %0, 0xfe1c" : "=d"(id));
    if (id == 0) {
        REG(0x90002000u) = 0;
        for (unsigned i = 0; i < 7; i++) {
            SLOT(i, 0) = SLOT(i, 4) = SLOT(i, 8) = 0;
        }
    }
    /* Build a separate free context list in each core's local DSPR. */
    for (unsigned i = 0; i < 16; i++) {
        REG(0xd0004000u + i * 64) = i == 15 ? 0 : 0xd0100u + i + 1;
    }
    uint32_t fcx = 0xd0100, lcx = 0xd010e, isp = 0xd0008000;
    uint32_t biv = (uint32_t)irq_vectors;
    __asm__ volatile("mtcr 0xfe38, %0\nmtcr 0xfe3c, %1\nmtcr 0xfe28, %2\nmtcr 0xfe20, %3\nisync"
                     :: "d"(fcx), "d"(lcx), "d"(isp), "d"(biv) : "memory");
    REG(0xd0001000u) = 0xcafe0000u | id;
    REG(0xc0000100u) = 0xbeef0000u | id;
    unsigned index = id == 6 ? 5 : id;
    uint32_t stm = 0xf0001010u + index * 256u;
    uint32_t time = REG(stm);
    while ((uint32_t)(REG(stm) - time) < 1000) { }
    SLOT(id, 4) = REG(stm) - time;
    uint32_t mask = 1u << id;
    uint64_t operand = ((uint64_t)mask << 32) | mask;
    __asm__ volatile("ldmst [%0]0, %A1" :: "a"((void *)0x90002000u),
                     "d"(operand) : "memory");
    SLOT(id, 0) = 0xcafe0000u | id;
    __asm__ volatile("dsync\nenable" ::: "memory");
    if (id == 0) {
        /* Same sequence as IfxCpu_startCore(): PC, then SYSCON.BHALT. */
        for (unsigned i = 1; i < 6; i++) {
            unsigned cid = i == 5 ? 6 : i;
            uint32_t bank = 0xf8810000u + cid * 0x20000u;
            REG(bank + 0xfe08u) = (uint32_t)_start;
            REG(bank + 0xfe14u) &= ~(1u << 24);
        }
        time = REG(stm);
        for (;;) {
            unsigned ready = 0;
            for (unsigned i = 0; i < 6; i++) {
                unsigned cid = i == 5 ? 6 : i;
                if (SLOT(cid, 0) == (0xcafe0000u | cid)) { ready++; }
            }
            if (ready == 6) { break; }
            if ((uint32_t)(REG(stm) - time) > 50000000u) {
                REG(0xbf000028u) = 10;
            }
        }
        if (REG(0x90002000u) != 0x5fu) { REG(0xbf000028u) = 13; }
        static const uint32_t global_dspr[] = {
            0x70000000u, 0x60000000u, 0x50000000u,
            0x40000000u, 0x30000000u, 0x10000000u,
        };
        for (unsigned i = 0; i < 6; i++) {
            unsigned cid = i == 5 ? 6 : i;
            unsigned tos = i == 0 ? 0 : i + 1;
            if (REG(global_dspr[i] + 0x1000u) != (0xcafe0000u | cid) ||
                REG(global_dspr[i] + 0x100100u) != (0xbeef0000u | cid) ||
                SLOT(cid, 4) < 1000u) {
                REG(0xbf000028u) = 11;
            }
            REG(0xf0038990u + i * 4) = 8u | (1u << 10) |
                (tos << 11) | (1u << 26);
        }
        time = REG(stm);
        for (;;) {
            unsigned done = 0;
            for (unsigned i = 0; i < 6; i++) {
                if (SLOT(i == 5 ? 6 : i, 8) == 1) { done++; }
            }
            if (done == 6) { break; }
            if ((uint32_t)(REG(stm) - time) > 50000000u) {
                REG(0xbf000028u) = 12;
            }
        }
        const char *msg = "SIX CORE RAM STM IRQ RFE PASS\n";
        while (*msg) { REG(0xf0000644u) = (uint8_t)*msg++; }
    }
    for (;;) { __asm__ volatile("wait"); }
}
