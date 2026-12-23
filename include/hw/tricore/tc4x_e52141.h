/*
 * Infineon E52141 PSI5 transceiver SPI model.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#ifndef HW_TRICORE_TC4X_E52141_H
#define HW_TRICORE_TC4X_E52141_H

#include "hw/ssi/ssi.h"
#include "qom/object.h"

#define TYPE_TC4X_E52141 "tricore-e52141"
OBJECT_DECLARE_SIMPLE_TYPE(TC4xE52141State, TC4X_E52141)

#define TC4X_E52141_REG_COUNT 64
#define TC4X_E52141_MAX_RESPONSE 5

struct TC4xE52141State {
    SSIPeripheral parent_obj;

    uint16_t regs[TC4X_E52141_REG_COUNT];
    uint16_t command;
    uint16_t address;
    uint16_t write_high;
    uint16_t response[TC4X_E52141_MAX_RESPONSE];

    uint8_t index;
    uint8_t length;
};

#endif
