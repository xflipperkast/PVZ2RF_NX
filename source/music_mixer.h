#ifndef PVZ2_MUSIC_MIXER_H
#define PVZ2_MUSIC_MIXER_H

#include <stdint.h>

void *music_load(const char *path);
void  music_unload(void *h);

void  music_play(void *h, int loop);
void  music_pause(void *h, int paused);
void  music_stop(void *h);
void  music_set_volume(void *h, float v);

void  mix_music(int32_t *acc, int frames);

#endif
