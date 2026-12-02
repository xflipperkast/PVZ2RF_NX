#pragma once

#include "apk64/input.h"

enum { PVZ2_POINTER_WIDTH = 1280, PVZ2_POINTER_HEIGHT = 720 };

typedef struct Pvz2Controls {
    float x, y;
    uint64_t dpad, dpad_down, blocked_buttons;
    bool controller_mode;
    bool right_pointer, toggle_pending, pressed, suppress_click, block_touch;
    bool grid_dpad, confirm_down;
} Pvz2Controls;

typedef struct Pvz2Pointer {
    unsigned x, y;
    bool visible, pressed;
} Pvz2Pointer;

void pvz2_controls_apply(Pvz2Controls *, Apk64InputSnapshot *, bool pointer_surface, float seconds);
bool pvz2_exit_requested(const Apk64InputSnapshot *);
Pvz2Pointer pvz2_pointer_snapshot(void);
void pvz2_controls_move(Pvz2Controls *, float x, float y, Apk64InputSnapshot *);
bool pvz2_splash(const char *failure);
void pvz2_ui_close(void);
bool apk64_android_port_sheet_active(void);
