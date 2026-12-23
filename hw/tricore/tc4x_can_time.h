/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Isolated candidate: successful frame service time, SOF through EOF.
 * Transport remains frame-based: no electrical arbitration/error waveform.
 * Inputs use M_CAN Tx element words AFTER FDF/BRS/ESI normalization.
 */
#ifndef TC4X_CAN_WIRE_476_H
#define TC4X_CAN_WIRE_476_H

#include <stdbool.h>
#include <stdint.h>

typedef struct TC4xCanWireBits {
    uint32_t nominal, data;
} TC4xCanWireBits;

typedef struct TC4xCanWireBuilder {
    TC4xCanWireBits bits;
    uint16_t crc;
    unsigned run, last;
    bool data_phase, crc_enabled;
} TC4xCanWireBuilder;

static inline void tc4x_can_wire_put(TC4xCanWireBuilder *b, uint32_t word,
                                    unsigned count, bool final_unstuffed)
{
    for (unsigned i = count; i; i--) {
        unsigned bit = (word >> (i - 1)) & 1;
        uint32_t *phase = b->data_phase ? &b->bits.data : &b->bits.nominal;

        if (b->crc_enabled) {
            unsigned feedback = ((b->crc >> 14) ^ bit) & 1;
            b->crc = ((b->crc << 1) & 0x7fff) ^ (feedback ? 0x4599 : 0);
        }
        (*phase)++;
        b->run = bit == b->last ? b->run + 1 : 1;
        b->last = bit;
        /* FD ends dynamic stuffing at the last data bit (or DLC if empty).
         * The first fixed CRC stuff bit replaces any following dynamic bit.
         */
        if (b->run == 5 && !(final_unstuffed && i == 1)) {
            (*phase)++;
            b->run = 1;
            b->last ^= 1;
        }
    }
}

static inline TC4xCanWireBits tc4x_can_wire_bits(uint32_t id, uint32_t info,
                                               const uint8_t *payload,
                                               bool non_iso)
{
    static const uint8_t fd_lengths[16] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 12, 16, 20, 24, 32, 48, 64
    };
    bool extended = (id >> 30) & 1;
    bool remote = (id >> 29) & 1;
    bool fd = ((info >> 21) & 1) && !remote;
    bool brs = fd && ((info >> 20) & 1);
    unsigned dlc = (info >> 16) & 15;
    unsigned length = remote ? 0 : fd ? fd_lengths[dlc] : dlc > 8 ? 8 : dlc;
    TC4xCanWireBuilder b = { .crc_enabled = !fd };

    tc4x_can_wire_put(&b, 0, 1, false); /* SOF */
    tc4x_can_wire_put(&b, id >> 18, 11, false);
    if (extended) {
        tc4x_can_wire_put(&b, 3, 2, false); /* SRR, IDE */
        tc4x_can_wire_put(&b, id, 18, false);
    }
    tc4x_can_wire_put(&b, remote, 1, false); /* RTR or RRS */
    if (!extended) {
        tc4x_can_wire_put(&b, 0, 1, false); /* IDE */
    }
    if (fd) {
        tc4x_can_wire_put(&b, 2, 2, false); /* FDF, reserved */
        /* BRS and CRC delimiter are mixed-rate bits at the sample points.
         * Their sum is exactly one nominal + one data bit. Charge BRS to
         * data and CRC delimiter to nominal. The reserved dominant bit
         * before a recessive BRS prevents a stuff bit across this switch.
         */
        b.data_phase = brs;
        tc4x_can_wire_put(&b, brs, 1, false);
        tc4x_can_wire_put(&b, id >> 31, 1, false); /* ESI */
    } else {
        tc4x_can_wire_put(&b, 0, extended ? 2 : 1, false);
    }
    tc4x_can_wire_put(&b, dlc, 4, fd && !length);
    for (unsigned i = 0; i < length; i++) {
        tc4x_can_wire_put(&b, payload[i], 8, fd && i == length - 1);
    }
    if (fd) {
        unsigned crc_bits = length <= 16 ? 17 : 21;
        unsigned count = non_iso ? 0 : 4; /* Gray stuff count and parity. */
        uint32_t *phase = brs ? &b.bits.data : &b.bits.nominal;

        /* Fixed stuff at CRC-field start and after every fourth CRC/SBC bit.
         * Values do not change length; calculating CRC17/21 is unnecessary.
         */
        *phase += count + crc_bits + 1 + (count + crc_bits) / 4;
    } else {
        uint16_t crc = b.crc;
        b.crc_enabled = false;
        tc4x_can_wire_put(&b, crc, 15, false);
    }
    b.bits.nominal += 10; /* CRC delimiter, ACK, ACK delimiter, EOF (7). */
    return b.bits;
}

static inline uint64_t tc4x_can_wire_ticks(TC4xCanWireBits bits,
                                          uint32_t nbtp, uint32_t dbtp)
{
    uint64_t nominal = (1 + ((nbtp >> 16) & 511)) *
                       (3 + ((nbtp >> 8) & 255) + (nbtp & 127));
    uint64_t data = (1 + ((dbtp >> 16) & 31)) *
                    (3 + ((dbtp >> 8) & 31) + ((dbtp >> 4) & 15));
    return bits.nominal * nominal + bits.data * data;
}
#endif
