/*
 * Infineon TriBoard System emulation.
 *
 * Copyright (c) 2020 Andreas Konopik <andreas.konopik@efs-auto.de>
 * Copyright (c) 2020 David Brenken <david.brenken@efs-auto.de>
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

#ifndef HW_TRICORE_TC4X_BOARD_H
#define HW_TRICORE_TC4X_BOARD_H

#include "qapi/error.h"
#include "hw/core/boards.h"
#include "system/system.h"
#include "system/address-spaces.h"
#include "qom/object.h"
#include "net/can_emu.h"


#define TYPE_TC4X_BOARD_MACHINE MACHINE_TYPE_NAME("tc4x-board")
typedef struct TC4xBoardMachineState TC4xBoardMachineState;
typedef struct TC4xBoardMachineClass TC4xBoardMachineClass;
DECLARE_OBJ_CHECKERS(TC4xBoardMachineState, TC4xBoardMachineClass,
                     TC4X_BOARD_MACHINE, TYPE_TC4X_BOARD_MACHINE)


struct TC4xBoardMachineState {
    MachineState parent;

    CanBusState *canbus;
    CanBusState *node_canbus[20];
    char *cp_filename;
    uint32_t boot_entry;
    bool boot_entry_set;
    uint32_t cp_entry;
    bool cp_entry_set;
};

struct TC4xBoardMachineClass {
    MachineClass parent_obj;

    const char *name;
    const char *desc;
    const char *soc_name;
};

#endif
