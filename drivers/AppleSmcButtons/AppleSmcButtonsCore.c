/* Copyright (c) 2026 Aurora Silicon */
/* SPDX-License-Identifier: GPL-2.0-only OR MIT */

#include "AppleSmcButtonsCore.h"

enum ntasi_smcbtn_action ntasi_smcbtn_classify_event(uint32_t event)
{
    uint16_t type = ntasi_smcbtn_event_type(event);

    if (type == NTASI_SMCBTN_EV_BTN) {
        uint8_t button = ntasi_smcbtn_event_button(event);
        uint8_t state = ntasi_smcbtn_event_state(event);

        switch (button) {
        case NTASI_SMCBTN_BTN_POWER:
        case NTASI_SMCBTN_BTN_TOUCHID:
            return state ? NTASI_SMCBTN_ACTION_POWER_DOWN
                         : NTASI_SMCBTN_ACTION_POWER_UP;
        case NTASI_SMCBTN_BTN_POWER_HELD_LONG:
            /* macsmc-input.c: only the asserting edge matters here. */
            return state ? NTASI_SMCBTN_ACTION_POWER_HELD_LONG
                         : NTASI_SMCBTN_ACTION_NONE;
        case NTASI_SMCBTN_BTN_POWER_HELD_SHORT:
            /* Ignored, exactly as macOS/Asahi do. */
            return NTASI_SMCBTN_ACTION_NONE;
        default:
            return NTASI_SMCBTN_ACTION_UNKNOWN;
        }
    }

    if (type == NTASI_SMCBTN_EV_LID) {
        return ntasi_smcbtn_event_lid_state(event) ? NTASI_SMCBTN_ACTION_LID_OPEN
                                                   : NTASI_SMCBTN_ACTION_LID_CLOSE;
    }

    /* Some other SMC event class -- battery, thermal, etc. Not ours. */
    return NTASI_SMCBTN_ACTION_NONE;
}

bool ntasi_smcbtn_event_is_power_press(uint32_t event)
{
    return ntasi_smcbtn_classify_event(event) == NTASI_SMCBTN_ACTION_POWER_DOWN;
}

enum ntasi_smcbtn_action ntasi_smcbtn_edge_update(struct ntasi_smcbtn_edge *e,
                                                  bool down)
{
    enum ntasi_smcbtn_action action = NTASI_SMCBTN_ACTION_NONE;

    if (e->have_last && down != e->last_down)
        action = down ? NTASI_SMCBTN_ACTION_POWER_DOWN
                      : NTASI_SMCBTN_ACTION_POWER_UP;

    e->have_last = true;
    e->last_down = down;
    return action;
}
