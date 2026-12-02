#pragma once
#include <stdbool.h>
/* Full-screen clip playback (video.c). `clip` is the journey's media name, e.g. "x.mp4". */
void video_play(const char *clip);
void video_stop(void);
bool video_busy(void);
