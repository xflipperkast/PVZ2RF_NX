#pragma once

#include "apk64/dialog.h"

/* The screenshot uses its original aspect ratio, centered inside 1280×720. */
enum {
    PVZ2_ART_WIDTH = 1280, PVZ2_ART_HEIGHT = 562,
    PVZ2_BAR_X = 539, PVZ2_BAR_Y = 532, PVZ2_BAR_WIDTH = 202, PVZ2_BAR_HEIGHT = 20,
    PVZ2_ACTION_LIMIT = 4, PVZ2_ACTION_Y = 649, PVZ2_ACTION_HEIGHT = 36,
    PVZ2_ACTION_WIDTH = 152, PVZ2_ACTION_GAP = 10
};

typedef struct Pvz2Download {
    const Apk64DialogItem *progress;
    const char *status;
    int actions[PVZ2_ACTION_LIMIT];
    int action_count;
} Pvz2Download;

static inline bool pvz2_download_layout(const Apk64DialogSheet *sheet, Pvz2Download *out) {
    *out = (Pvz2Download){0};
    if (!sheet->activity_content) return false;
    for (size_t i = 0; i < sheet->count; ++i) {
        const Apk64DialogItem *item = &sheet->items[i];
        if (item->is_progress) {
            if (!out->progress) out->progress = item;
        } else if (item->actionable) {
            if (out->action_count == PVZ2_ACTION_LIMIT) return false;
            out->actions[out->action_count++] = (int)i;
        } else if (!out->status && item->text && item->text[0]) {
            out->status = item->text;
        }
    }
    return out->progress != NULL;
}

static inline int pvz2_download_scale(const Apk64DialogItem *progress,int scale) {
    if (progress->progress_max <= 0) return 0;
    const int value = progress->progress_value;
    if (value <= 0) return 0;
    if (value >= progress->progress_max) return scale;
    return (int)((int64_t)value * scale / progress->progress_max);
}

static inline int pvz2_download_action_x(const Pvz2Download *layout, int slot) {
    const int width = layout->action_count * (PVZ2_ACTION_WIDTH + PVZ2_ACTION_GAP) - PVZ2_ACTION_GAP;
    return (PVZ2_ART_WIDTH - width) / 2 + slot * (PVZ2_ACTION_WIDTH + PVZ2_ACTION_GAP);
}

static inline int pvz2_download_action_at(const Pvz2Download *layout, const Apk64DialogSheet *sheet,
                                          float x, float y) {
    if (y < PVZ2_ACTION_Y || y >= PVZ2_ACTION_Y + PVZ2_ACTION_HEIGHT) return -1;
    for (int slot = 0; slot < layout->action_count; ++slot) {
        const int left = pvz2_download_action_x(layout,slot);
        const int item = layout->actions[slot];
        if (x >= left && x < left + PVZ2_ACTION_WIDTH && sheet->items[item].enabled) return item;
    }
    return -1;
}
