/* SPDX-License-Identifier: MIT */
    .section .text.start,"ax",@progbits
    .global _start
_start:
    disable
    movh.a %a10, 0xd001
    lea %a10, [%a10]-16
    j main
