#include "pvz2_port.h"

#include <math.h>
#include <stdatomic.h>

/* Radial dead zone and quadratic speed from aks796's MIT pvz_input.c.
 * PvZ2 uses the same pointer for its menus and lawn, with no engine hooks. */
static _Atomic unsigned pointer_state;

Pvz2Pointer pvz2_pointer_snapshot(void) {
    unsigned v = atomic_load_explicit(&pointer_state, memory_order_relaxed);
    return (Pvz2Pointer){v & 2047u, (v >> 11) & 1023u, (v & (1u << 21)) != 0,
                         (v & (1u << 22)) != 0};
}

bool pvz2_exit_requested(const Apk64InputSnapshot *input) {
    const uint64_t shoulders = APK64_BTN_L | APK64_BTN_R;
    return (input->buttons & shoulders) == shoulders && (input->buttons_down & APK64_BTN_PLUS);
}

static void publish_pointer(const Pvz2Controls *c, bool visible) {
    const unsigned state = (unsigned)c->x | ((unsigned)c->y << 11) |
                           ((unsigned)visible << 21) | ((unsigned)c->pressed << 22);
    atomic_store_explicit(&pointer_state, state, memory_order_relaxed);
}

void pvz2_controls_move(Pvz2Controls *c, float x, float y, Apk64InputSnapshot *input) {
    c->x=x;
    c->y=y;
    if (c->pressed && input->touch_count==1) {
        input->touches[0].x=x;
        input->touches[0].y=y;
    }
    publish_pointer(c,true);
}

void pvz2_controls_apply(Pvz2Controls *c, Apk64InputSnapshot *input,
                         bool pointer_surface, float seconds) {
    if (input->controller_connected && (input->buttons_down & APK64_BTN_MINUS)) {
        c->controller_mode = !c->controller_mode;
        c->blocked_buttons = input->buttons | input->buttons_down;
    }
    const uint64_t blocked = c->blocked_buttons | APK64_BTN_MINUS;
    c->blocked_buttons &= input->buttons;
    input->buttons &= ~blocked;
    input->buttons_down &= ~blocked;
    input->buttons_up &= ~blocked;

    if (!c->controller_mode) {
        input->controller_connected = false;
        input->style_set = 0;
        input->buttons = input->buttons_down = input->buttons_up = 0;
        input->left_x = input->left_y = input->right_x = input->right_y = 0;
        c->dpad = c->dpad_down = 0;
        c->right_pointer = c->toggle_pending = c->pressed = false;
        c->suppress_click = c->block_touch = c->grid_dpad = c->confirm_down = false;
        publish_pointer(c, false);
        return;
    }

    const uint64_t directions = APK64_BTN_DUP | APK64_BTN_DDOWN |
                                APK64_BTN_DLEFT | APK64_BTN_DRIGHT;
    const bool active = input->controller_connected && pointer_surface;
    if (!active) c->toggle_pending = false;
    if (active && (input->buttons_down & APK64_BTN_RSTICK)) c->toggle_pending = !c->toggle_pending;
    const bool select_held = (input->buttons & (APK64_BTN_A | APK64_BTN_ZR)) != 0;
    if (c->toggle_pending && !c->pressed && input->touch_count == 0) {
        c->right_pointer = !c->right_pointer;
        c->toggle_pending = false;
        c->suppress_click = true;
    }
    const uint64_t click = APK64_BTN_A | (c->right_pointer ? APK64_BTN_ZR : 0);
    /* Keep the source of an active gesture until release. */
    c->block_touch = input->touch_count && (c->block_touch || (active && c->pressed));
    if (c->block_touch) input->touch_count = 0;
    const bool visible = active && input->touch_count == 0;
    if (!visible && select_held) c->suppress_click = true;
    const bool tap = ((input->buttons | input->buttons_down) & click) != 0;
    c->pressed = visible && !c->suppress_click && tap;
    c->confirm_down = c->pressed && (input->buttons_down&APK64_BTN_A);
    c->dpad = visible ? input->buttons&directions : 0;
    c->dpad_down = visible ? input->buttons_down&directions : 0;
    if (!select_held) c->suppress_click = false;
    if (visible) {
        float x = c->right_pointer ? input->right_x : input->left_x;
        float y = c->right_pointer ? input->right_y : input->left_y;
        const bool dpad = c->dpad != 0;
        if (dpad) {
            x = !!(input->buttons & APK64_BTN_DRIGHT) - !!(input->buttons & APK64_BTN_DLEFT);
            y = !!(input->buttons & APK64_BTN_DUP) - !!(input->buttons & APK64_BTN_DDOWN);
        }
        const float magnitude = hypotf(x, y);
        if ((!dpad || !c->grid_dpad || c->right_pointer) && magnitude > 0.15f && isfinite(magnitude) && seconds > 0) {
            const float force = (fminf(magnitude, 1) - 0.15f) / 0.85f;
            const float speed = dpad ? 480.0f : 150.0f + 1100.0f * force * force;
            const float distance = speed * fminf(seconds, 0.05f);
            c->x = fminf(PVZ2_POINTER_WIDTH - 1, fmaxf(0, c->x + x / magnitude * distance));
            c->y = fminf(PVZ2_POINTER_HEIGHT - 1, fmaxf(0, c->y - y / magnitude * distance));
        }
        if (c->pressed) {
            input->touch_count = 1;
            input->touches[0] = (Apk64TouchPoint){.id = 15, .x = c->x, .y = c->y,
                                                  .diameter_x = 12, .diameter_y = 12};
        }
    }
    if (pointer_surface) {
        const uint64_t consumed = click | directions | APK64_BTN_RSTICK;
        input->buttons &= ~consumed;
        input->buttons_down &= ~consumed;
        input->buttons_up &= ~consumed;
        input->left_x = input->left_y = input->right_x = input->right_y = 0;
    } else if (input->buttons_down & APK64_BTN_ZR) {
        input->buttons_down |= APK64_BTN_A;
    }
    publish_pointer(c,visible);
}
