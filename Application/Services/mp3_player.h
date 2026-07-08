#ifndef MP3_PLAYER_H
#define MP3_PLAYER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "app_error.h"

#define MP3_PLAYER_MAX_TRACKS 32U
#define MP3_PLAYER_MAX_PATH_LENGTH 128U

typedef enum {
    MP3_PLAYER_STATE_IDLE = 0,
    MP3_PLAYER_STATE_SCANNING,
    MP3_PLAYER_STATE_READY,
    MP3_PLAYER_STATE_PLAYING,
    MP3_PLAYER_STATE_PAUSED,
    MP3_PLAYER_STATE_STOPPED,
    MP3_PLAYER_STATE_ERROR,
} mp3_player_state_t;

typedef struct {
    mp3_player_state_t state;
    uint32_t track_count;
    uint32_t current_track;
    uint32_t sample_rate_hz;
    uint8_t channels;
    char current_name[MP3_PLAYER_MAX_PATH_LENGTH];
    char status[64];
} mp3_player_snapshot_t;

app_status_t mp3_player_init(void);
app_status_t mp3_player_scan(void);
app_status_t mp3_player_play(void);
app_status_t mp3_player_pause(void);
app_status_t mp3_player_stop(void);
app_status_t mp3_player_next(void);
app_status_t mp3_player_previous(void);
void mp3_player_get_snapshot(mp3_player_snapshot_t *snapshot);

#endif
