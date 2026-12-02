#pragma once

#include "pvz2_port.h"

typedef struct Pvz2Point {
    float x, y;
} Pvz2Point;

typedef struct Pvz2Rect {
    int x, y, w, h;
} Pvz2Rect;

enum { PVZ2_MAX_SEEDS=20 };
typedef struct Pvz2Grid {
    int columns, rows;
    int x[10], y[6];
} Pvz2Grid;

typedef struct Pvz2GridAxis {
    int app_extent, board_offset;
    float app_scale, zoom, pivot;
} Pvz2GridAxis;

typedef enum Pvz2Badge {
    PVZ2_BADGE_L, PVZ2_BADGE_R, PVZ2_BADGE_B, PVZ2_BADGE_X, PVZ2_BADGE_Y,
    PVZ2_BADGE_ZL, PVZ2_BADGE_PLUS, PVZ2_BADGE_COUNT,
} Pvz2Badge;

typedef struct Pvz2LawnHud {
    Pvz2Rect seed, tile;
    Pvz2Point badges[PVZ2_BADGE_COUNT];
    unsigned visible;
} Pvz2LawnHud;

typedef enum Pvz2LawnAction {
    PVZ2_LAWN_NONE, PVZ2_LAWN_SHOVEL, PVZ2_LAWN_FOOD, PVZ2_LAWN_SEED,
    PVZ2_LAWN_PRIMARY, PVZ2_LAWN_SPEED, PVZ2_LAWN_POWER,
} Pvz2LawnAction;

typedef struct Pvz2LawnGesture {
    Pvz2Point end;
    uint64_t held_button;
    unsigned moves;
    bool active;
    bool follow_cursor;
} Pvz2LawnGesture;

void pvz2_lawn_gesture_start(Pvz2LawnGesture *, Apk64InputSnapshot *, Pvz2Point start,
                             Pvz2Point end, unsigned moves, uint64_t held_button);
void pvz2_lawn_gesture_step(Pvz2LawnGesture *, Apk64InputSnapshot *, Pvz2Point cursor);
bool pvz2_lawn_target(const int32_t rect[4], float scale, Pvz2Point *point);
bool pvz2_lawn_rect(const int32_t rect[4], float scale, Pvz2Rect *out);
float pvz2_lawn_ui_scale(int32_t app_height);
int pvz2_lawn_next_seed(int selected, int count, int direction);
int pvz2_lawn_focus_seed(int selected, int count, unsigned present, int steps);
int pvz2_lawn_seed_steps(int queued, uint64_t down);
bool pvz2_lawn_grid(Pvz2Grid *, Pvz2GridAxis x, Pvz2GridAxis y, int cols, int rows);
bool pvz2_lawn_tile(const Pvz2Grid *, Pvz2Point cursor, int dx, int dy, Pvz2Rect *);
bool pvz2_lawn_pick(Pvz2LawnGesture *, Apk64InputSnapshot *, Pvz2Rect packet, const Pvz2Rect *tile);
Pvz2LawnAction pvz2_lawn_action(const Apk64InputSnapshot *);
void pvz2_lawn_hud_publish(const Pvz2LawnHud *);
Pvz2LawnHud pvz2_lawn_hud_snapshot(void);
