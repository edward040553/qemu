/* SPDX-License-Identifier: MIT
 * CPU polling validation of board SPI power, I2C RTC and SPI SD data.
 */
#include <stdint.h>
#include "board_power.h"
#define R(a) (*(volatile uint32_t *)(a))
#define INLINE static __attribute__((always_inline)) inline
#define I 0xf00c0000u
#define Q 0xf0001d00u
INLINE void fail(unsigned code)
{
    R(0x90003000u) = code;
    R(0xbf000028u) = code;
    for (;;) { }
}
INLINE void i2c_clear(void)
{
    R(I+0x68)=15; R(I+0x78)=127; R(I+0x8c)=15;
}
INLINE void i2c_send(uint32_t data, unsigned length, unsigned stop)
{
    i2c_clear();
    R(I+0x20)=(1u<<19)|(1u<<20)|(stop<<21);
    R(I+0x34)=length; R(I+0x8000)=data;
    while (!(R(I+0x74)&32)) { }
    if (R(I+0x74)&16) { fail(10); }
}
INLINE unsigned sd_byte(unsigned data, unsigned last)
{
    R(Q+0x60)=(9u<<28)|(7u<<23)|(1u<<21)|last;
    R(Q+0x64)=data;
    while (!(R(Q+0x40)&(7u<<19))) { }
    return R(Q+0x90)&255u;
}
INLINE unsigned sd_command(unsigned command, uint32_t arg, unsigned crc)
{
    sd_byte(255,0); sd_byte(0x40|command,0);
    sd_byte(arg>>24,0); sd_byte((arg>>16)&255,0);
    sd_byte((arg>>8)&255,0); sd_byte(arg&255,0); sd_byte(crc,0);
    for (unsigned n=0;n<20;n++) {
        unsigned response=sd_byte(255,0);
        if (!(response&128)) { return response; }
    }
    fail(20); return 255;
}
void main(void)
{
    board_power_init();
    if (power_spi(0x0d00)&8) { fail(1); }
    R(0xf00d0000u)=0; R(I)=0x100;
    R(I+0x28)=(2u<<8)|(2u<<12);
    R(I+0x18)=(1u<<16)|500u; R(I+0x10)=1;
    i2c_send(0x00a520deu,3,1); /* SRAM[0] = 0xa5. */
    i2c_send(0x20deu,2,0);    /* Pointer write, repeated START. */
    i2c_clear();
    R(I+0x20)=(1u<<19)|(1u<<20)|(1u<<21);
    R(I+0x34)=1; R(I+0x2c)=1; R(I+0x8000)=0xdf;
    while (!(R(I+0x74)&64)) { }
    while (!(R(I+0x38)&15)) { }
    if ((R(I+0xc000)&255)!=0xa5) { fail(11); }
    R(Q)=0; R(Q+0x20)=9; R(Q+0x24)=9;
    R(Q+0x48)=1u<<25; R(Q+0x10)=(1u<<29)|(1u<<24);
    if (sd_command(0,0,0x95)!=1) { fail(21); }
    if (sd_command(8,0x1aa,0x87)!=1) { fail(22); }
    uint32_t r7=0;
    for (unsigned n=0;n<4;n++) { r7=(r7<<8)|sd_byte(255,0); }
    if (r7!=0x1aa) { fail(23); }
    if (sd_command(55,0,255)!=1) { fail(24); }
    if (sd_command(41,0,255)!=0) { fail(25); }
    if (sd_command(16,512,255)!=0) { fail(26); }
    if (sd_command(17,3u*512u,255)!=0) { fail(27); }
    unsigned token=255;
    for (unsigned n=0;n<20 && token==255;n++) { token=sd_byte(255,0); }
    if (token!=0xfe) { fail(28); }
    uint32_t checksum=0;
    for (unsigned n=0;n<512;n++) {
        unsigned byte=sd_byte(255,0);
        if (byte!=((n*37u+11u)&255)) { fail(29); }
        checksum+=byte;
    }
    sd_byte(255,0); sd_byte(255,1);
    R(0x90003004u)=checksum;
    R(0x90003000u)=0x397a11u;
    const char *message="CPU0 POWER I2C RTC SD PASS\n";
    while (*message) { R(0xf0000644u)=*message++; }
    R(0xbf000028u)=0;
    for (;;) { }
}
