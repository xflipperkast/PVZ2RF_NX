#include "pvz2_lawn.h"

#include <math.h>
#include <pthread.h>

static pthread_mutex_t hud_lock=PTHREAD_MUTEX_INITIALIZER;
static Pvz2LawnHud hud;

void pvz2_lawn_hud_publish(const Pvz2LawnHud *next) {
    pthread_mutex_lock(&hud_lock);
    hud=*next;
    pthread_mutex_unlock(&hud_lock);
}

Pvz2LawnHud pvz2_lawn_hud_snapshot(void) {
    pthread_mutex_lock(&hud_lock);
    const Pvz2LawnHud snapshot=hud;
    pthread_mutex_unlock(&hud_lock);
    return snapshot;
}

static void lawn_contact(Apk64InputSnapshot *input, Pvz2Point point) {
    input->touch_count = 1;
    input->touches[0] = (Apk64TouchPoint){.id=15, .x=point.x, .y=point.y,
                                        .diameter_x=12, .diameter_y=12};
}

void pvz2_lawn_gesture_start(Pvz2LawnGesture *gesture, Apk64InputSnapshot *input,
                             Pvz2Point start, Pvz2Point end, unsigned moves, uint64_t held_button) {
    *gesture = (Pvz2LawnGesture){.end=end, .held_button=held_button, .moves=moves,
                                 .active=true, .follow_cursor=held_button != 0};
    lawn_contact(input, start);
}

void pvz2_lawn_gesture_step(Pvz2LawnGesture *gesture, Apk64InputSnapshot *input, Pvz2Point cursor) {
    if (!gesture->active) return;
    if (gesture->follow_cursor) {
        lawn_contact(input, cursor);
        gesture->follow_cursor = (input->buttons & gesture->held_button) != 0;
    } else if (gesture->moves) {
        lawn_contact(input, gesture->end);
        --gesture->moves;
    } else {
        input->touch_count = 0;
        gesture->active = false;
    }
}

bool pvz2_lawn_target(const int32_t rect[4], float scale, Pvz2Point *point) {
    if (rect[2] <= 0 || rect[3] <= 0 || !isfinite(scale) || scale <= 0 || scale > 4) return false;
    const float x = (rect[0] + rect[2] * 0.5f) * scale;
    const float y = (rect[1] + rect[3] * 0.5f) * scale;
    if (x < 0 || x >= PVZ2_POINTER_WIDTH || y < 0 || y >= PVZ2_POINTER_HEIGHT) return false;
    *point = (Pvz2Point){x,y};
    return true;
}

bool pvz2_lawn_rect(const int32_t rect[4], float scale, Pvz2Rect *out) {
    if (rect[2]<=0 || rect[3]<=0 || !isfinite(scale) || scale<=0 || scale>4) return false;
    const int left=(int)fmaxf(0,fminf(PVZ2_POINTER_WIDTH,rect[0]*scale));
    const int top=(int)fmaxf(0,fminf(PVZ2_POINTER_HEIGHT,rect[1]*scale));
    const int right=(int)fmaxf(0,fminf(PVZ2_POINTER_WIDTH,(rect[0]+(float)rect[2])*scale));
    const int bottom=(int)fmaxf(0,fminf(PVZ2_POINTER_HEIGHT,(rect[1]+(float)rect[3])*scale));
    if (right<=left || bottom<=top) return false;
    *out=(Pvz2Rect){left,top,right-left,bottom-top};
    return true;
}

float pvz2_lawn_ui_scale(int32_t app_height) {
    return app_height>=180 && app_height<=10000 ? (float)PVZ2_POINTER_HEIGHT/app_height : 0;
}

int pvz2_lawn_next_seed(int selected, int count, int direction) {
    if (count < 1 || count > PVZ2_MAX_SEEDS || (direction != -1 && direction != 1)) return -1;
    if (selected < 0 || selected >= count) return direction > 0 ? 0 : count - 1;
    return (selected + count + direction) % count;
}

int pvz2_lawn_focus_seed(int selected, int count, unsigned present, int steps) {
    if (count<1 || count>PVZ2_MAX_SEEDS || !(present&((1u<<count)-1))) return -1;
    if (steps < -PVZ2_MAX_SEEDS || steps > PVZ2_MAX_SEEDS) return -1;
    const int direction=steps<0 ? -1 : 1;
    if (steps==0 && (selected<0 || selected>=count || !(present&(1u<<selected)))) {
        selected=-1;
        steps=1;
    }
    for (; steps!=0; steps-=direction) {
        do { selected=pvz2_lawn_next_seed(selected,count,direction); }
        while (!(present&(1u<<selected)));
    }
    return selected;
}

int pvz2_lawn_seed_steps(int queued, uint64_t down) {
    const int next=queued+!!(down&APK64_BTN_R)-!!(down&APK64_BTN_L);
    return next < -PVZ2_MAX_SEEDS ? -PVZ2_MAX_SEEDS : next > PVZ2_MAX_SEEDS ? PVZ2_MAX_SEEDS : next;
}

/* The guest rounds the zoomed coordinate before converting to a tile. */
static bool grid_edges(Pvz2GridAxis axis, int extent, int origin, int pitch, int cells, int *edges) {
    if (axis.app_extent<1 || axis.app_extent>10000 || axis.board_offset<-10000 || axis.board_offset>10000 ||
        !isfinite(axis.app_scale) || axis.app_scale<0.05f || axis.app_scale>4 ||
        !isfinite(axis.zoom) || axis.zoom<0.05f || axis.zoom>10 ||
        !isfinite(axis.pivot) || fabsf(axis.pivot)>10000) return false;
    for (int i=0; i<=cells; ++i) {
        int lo=0, hi=extent;
        while (lo<hi) {
            const int mid=lo+(hi-lo)/2;
            const int pixel=mid*axis.app_extent/extent;
            const float adjusted=floorf((pixel-axis.pivot)/axis.zoom)+axis.pivot-axis.board_offset;
            const int design=(int)((int)adjusted/axis.app_scale);
            if (design<origin+i*pitch) lo=mid+1;
            else hi=mid;
        }
        edges[i]=lo;
    }
    return edges[0]<edges[cells];
}

bool pvz2_lawn_grid(Pvz2Grid *grid, Pvz2GridAxis x, Pvz2GridAxis y, int cols, int rows) {
    *grid=(Pvz2Grid){0};
    if (cols<1 || cols>9 || rows<1 || rows>5 ||
        !grid_edges(x,PVZ2_POINTER_WIDTH,200,64,cols,grid->x) ||
        !grid_edges(y,PVZ2_POINTER_HEIGHT,160,76,rows,grid->y)) return false;
    grid->columns=cols;
    grid->rows=rows;
    return true;
}

static int tile_axis(const int *edges, int count, float pixel, int step) {
    int index=0;
    while (index<count-1 && pixel>=edges[index+1]) ++index;
    index+=step;
    if (index<0) index=0;
    if (index>=count) index=count-1;
    return index;
}

bool pvz2_lawn_tile(const Pvz2Grid *grid, Pvz2Point cursor, int dx, int dy, Pvz2Rect *out) {
    if (!grid->columns || !grid->rows || !isfinite(cursor.x) || !isfinite(cursor.y)) return false;
    if (!dx && !dy && (cursor.x<grid->x[0] || cursor.x>=grid->x[grid->columns] ||
                        cursor.y<grid->y[0] || cursor.y>=grid->y[grid->rows])) return false;
    const int col=tile_axis(grid->x,grid->columns,cursor.x,dx);
    const int row=tile_axis(grid->y,grid->rows,cursor.y,dy);
    const Pvz2Rect tile={grid->x[col],grid->y[row],grid->x[col+1]-grid->x[col],grid->y[row+1]-grid->y[row]};
    if (tile.w<2 || tile.h<2) return false;
    *out=tile;
    return true;
}

bool pvz2_lawn_pick(Pvz2LawnGesture *gesture, Apk64InputSnapshot *input, Pvz2Rect packet, const Pvz2Rect *tile) {
    if (packet.w<1 || packet.h<1 || (tile && (tile->w<1 || tile->h<1))) return false;
    const Pvz2Point start={packet.x+packet.w*0.5f,packet.y+packet.h*0.5f};
    const Pvz2Point end=tile ? (Pvz2Point){tile->x+tile->w*0.5f,tile->y+tile->h*0.5f} : start;
    pvz2_lawn_gesture_start(gesture,input,start,end,tile ? 1 : 0,0);
    return true;
}

Pvz2LawnAction pvz2_lawn_action(const Apk64InputSnapshot *input) {
    const uint64_t down=input->buttons_down;
    const uint64_t shoulders=APK64_BTN_L|APK64_BTN_R;
    if ((input->buttons&shoulders)==shoulders && (down&APK64_BTN_PLUS)) return PVZ2_LAWN_NONE;
    if (down&APK64_BTN_PLUS) return PVZ2_LAWN_PRIMARY;
    if (down&APK64_BTN_B) return PVZ2_LAWN_SHOVEL;
    if (down&APK64_BTN_X) return PVZ2_LAWN_FOOD;
    if (down&APK64_BTN_Y) return PVZ2_LAWN_SPEED;
    if (down&APK64_BTN_ZL) return PVZ2_LAWN_POWER;
    if ((down&shoulders) && (input->buttons&shoulders)!=shoulders) return PVZ2_LAWN_SEED;
    return PVZ2_LAWN_NONE;
}
