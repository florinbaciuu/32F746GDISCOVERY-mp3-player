#include "mp3_player.h"

#include "app_log.h"
#include "bsp_audio.h"
#include "fs.h"

#include "FreeRTOS.h"
#include "queue.h"
#include "semphr.h"
#include "task.h"

#include "minimp3_ex.h"

#include <ctype.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#define MP3_PLAYER_TASK_STACK_WORDS 4096U
#define MP3_PLAYER_TASK_PRIORITY    (tskIDLE_PRIORITY + 2U)

#define MP3_PLAYER_HALF_FRAMES      1152U
#define MP3_PLAYER_CHANNELS_STEREO  2U
#define MP3_PLAYER_HALF_SAMPLES     (MP3_PLAYER_HALF_FRAMES * MP3_PLAYER_CHANNELS_STEREO)
#define MP3_PLAYER_BUFFER_SAMPLES   (MP3_PLAYER_HALF_SAMPLES * 2U)

#define MP3_NOTIFY_FILL_FIRST_HALF  (1UL << 0)
#define MP3_NOTIFY_FILL_SECOND_HALF (1UL << 1)

typedef enum {
    MP3_PLAYER_CMD_SCAN = 0,
    MP3_PLAYER_CMD_PLAY,
    MP3_PLAYER_CMD_PAUSE,
    MP3_PLAYER_CMD_STOP,
    MP3_PLAYER_CMD_NEXT,
    MP3_PLAYER_CMD_PREVIOUS,
} mp3_player_command_t;

typedef struct {
    char path[MP3_PLAYER_MAX_PATH_LENGTH];
} mp3_track_t;

typedef struct {
    fs_file_t file;
} mp3_file_io_t;

static void mp3_player_task(void *argument);
static app_status_t post_command(mp3_player_command_t command);
static app_status_t scan_tracks(void);
static app_status_t start_current_track(void);
static void stop_current_track(mp3_player_state_t next_state, const char *status);
static void fill_pcm_half(uint32_t half_index);
static size_t decode_pcm_samples(int16_t *output, size_t output_samples);
static void advance_to_next_track(void);
static bool has_mp3_extension(const char *name);
static void update_state(mp3_player_state_t state, const char *status);
static void update_current_track_name(void);
static void audio_stream_callback(bsp_audio_buffer_event_t event, void *context);
static size_t mp3_read_cb(void *buffer, size_t size, void *user_data);
static int mp3_seek_cb(uint64_t position, void *user_data);

static QueueHandle_t command_queue;
static SemaphoreHandle_t snapshot_mutex;
static TaskHandle_t player_task_handle;

static mp3_player_snapshot_t snapshot = {
    .state = MP3_PLAYER_STATE_IDLE,
    .status = "Idle",
};

static mp3_track_t tracks[MP3_PLAYER_MAX_TRACKS];
static int16_t pcm_buffer[MP3_PLAYER_BUFFER_SAMPLES] __attribute__((aligned(32)));
static int16_t mono_staging[MP3_PLAYER_HALF_FRAMES] __attribute__((aligned(32)));

static mp3_file_io_t active_io;
static mp3dec_io_t active_mp3_io;
static mp3dec_ex_t active_decoder;
static bool decoder_open;
static bool file_open;
static bool playback_started;

app_status_t mp3_player_init(void)
{
    if (command_queue != NULL) {
        return APP_OK;
    }

    command_queue = xQueueCreate(8U, sizeof(mp3_player_command_t));
    snapshot_mutex = xSemaphoreCreateMutex();
    if ((command_queue == NULL) || (snapshot_mutex == NULL)) {
        return APP_ERROR;
    }

    BaseType_t created = xTaskCreate(mp3_player_task,
                                     "mp3",
                                     MP3_PLAYER_TASK_STACK_WORDS,
                                     NULL,
                                     MP3_PLAYER_TASK_PRIORITY,
                                     &player_task_handle);
    if (created != pdPASS) {
        return APP_ERROR;
    }

    bsp_audio_set_stream_callback(audio_stream_callback, NULL);
    return post_command(MP3_PLAYER_CMD_SCAN);
}

app_status_t mp3_player_scan(void)
{
    return post_command(MP3_PLAYER_CMD_SCAN);
}

app_status_t mp3_player_play(void)
{
    return post_command(MP3_PLAYER_CMD_PLAY);
}

app_status_t mp3_player_pause(void)
{
    return post_command(MP3_PLAYER_CMD_PAUSE);
}

app_status_t mp3_player_stop(void)
{
    return post_command(MP3_PLAYER_CMD_STOP);
}

app_status_t mp3_player_next(void)
{
    return post_command(MP3_PLAYER_CMD_NEXT);
}

app_status_t mp3_player_previous(void)
{
    return post_command(MP3_PLAYER_CMD_PREVIOUS);
}

void mp3_player_get_snapshot(mp3_player_snapshot_t *out_snapshot)
{
    if (out_snapshot == NULL) {
        return;
    }

    if ((snapshot_mutex != NULL) && (xSemaphoreTake(snapshot_mutex, pdMS_TO_TICKS(10U)) == pdTRUE)) {
        *out_snapshot = snapshot;
        (void)xSemaphoreGive(snapshot_mutex);
        return;
    }

    *out_snapshot = snapshot;
}

static void mp3_player_task(void *argument)
{
    (void)argument;

    APP_LOG_INFO("mp3", "task started");

    for (;;) {
        mp3_player_command_t command;
        if (xQueueReceive(command_queue, &command, pdMS_TO_TICKS(20U)) == pdTRUE) {
            switch (command) {
            case MP3_PLAYER_CMD_SCAN:
                (void)scan_tracks();
                break;
            case MP3_PLAYER_CMD_PLAY:
                if (snapshot.state == MP3_PLAYER_STATE_PAUSED) {
                    if (bsp_audio_resume() == APP_OK) {
                        update_state(MP3_PLAYER_STATE_PLAYING, "Playing");
                    }
                } else {
                    (void)start_current_track();
                }
                break;
            case MP3_PLAYER_CMD_PAUSE:
                if (snapshot.state == MP3_PLAYER_STATE_PLAYING) {
                    if (bsp_audio_pause() == APP_OK) {
                        update_state(MP3_PLAYER_STATE_PAUSED, "Paused");
                    }
                }
                break;
            case MP3_PLAYER_CMD_STOP:
                stop_current_track(MP3_PLAYER_STATE_STOPPED, "Stopped");
                break;
            case MP3_PLAYER_CMD_NEXT:
                advance_to_next_track();
                (void)start_current_track();
                break;
            case MP3_PLAYER_CMD_PREVIOUS:
                if (snapshot.track_count > 0U) {
                    snapshot.current_track = (snapshot.current_track == 0U) ? (snapshot.track_count - 1U) : (snapshot.current_track - 1U);
                    update_current_track_name();
                }
                (void)start_current_track();
                break;
            default:
                break;
            }
        }

        uint32_t notified = 0U;
        if (xTaskNotifyWait(0U, UINT32_MAX, &notified, 0U) == pdTRUE) {
            if (snapshot.state == MP3_PLAYER_STATE_PLAYING) {
                if ((notified & MP3_NOTIFY_FILL_FIRST_HALF) != 0U) {
                    fill_pcm_half(0U);
                }
                if ((notified & MP3_NOTIFY_FILL_SECOND_HALF) != 0U) {
                    fill_pcm_half(1U);
                }
            }
        }
    }
}

static app_status_t post_command(mp3_player_command_t command)
{
    if (command_queue == NULL) {
        return APP_ERROR_NOT_READY;
    }

    TickType_t wait_ticks = (xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) ? 0U : pdMS_TO_TICKS(20U);
    return (xQueueSend(command_queue, &command, wait_ticks) == pdTRUE) ? APP_OK : APP_ERROR_TIMEOUT;
}

static app_status_t scan_tracks(void)
{
    update_state(MP3_PLAYER_STATE_SCANNING, "Scanning SD");

    app_status_t status = fs_init();
    if (status != APP_OK) {
        update_state(MP3_PLAYER_STATE_ERROR, "Filesystem init failed");
        return status;
    }

    status = fs_mount(FS_VOLUME_SD, false);
    if (status != APP_OK) {
        update_state(MP3_PLAYER_STATE_ERROR, "SD card not mounted");
        return status;
    }

    fs_dir_t dir;
    status = fs_dir_open(FS_VOLUME_SD, "/", &dir);
    if (status != APP_OK) {
        update_state(MP3_PLAYER_STATE_ERROR, "Cannot open SD root");
        return status;
    }

    memset(tracks, 0, sizeof(tracks));
    uint32_t count = 0U;
    for (;;) {
        fs_dir_entry_t entry;
        bool valid = false;
        status = fs_dir_read(&dir, &entry, &valid);
        if ((status != APP_OK) || !valid) {
            break;
        }

        if (!entry.is_directory &&
            has_mp3_extension(entry.name) &&
            (count < MP3_PLAYER_MAX_TRACKS) &&
            (strlen(entry.name) < (MP3_PLAYER_MAX_PATH_LENGTH - 1U))) {
            size_t name_length = strlen(entry.name);
            tracks[count].path[0] = '/';
            memcpy(&tracks[count].path[1], entry.name, name_length + 1U);
            count++;
        }
    }

    (void)fs_dir_close(&dir);

    if (status != APP_OK) {
        update_state(MP3_PLAYER_STATE_ERROR, "SD scan failed");
        return status;
    }

    if (xSemaphoreTake(snapshot_mutex, portMAX_DELAY) == pdTRUE) {
        snapshot.track_count = count;
        snapshot.current_track = 0U;
        snapshot.sample_rate_hz = 0U;
        snapshot.channels = 0U;
        snapshot.state = (count > 0U) ? MP3_PLAYER_STATE_READY : MP3_PLAYER_STATE_IDLE;
        (void)snprintf(snapshot.status, sizeof(snapshot.status), (count > 0U) ? "Ready" : "No MP3 files");
        (void)xSemaphoreGive(snapshot_mutex);
    }
    update_current_track_name();

    APP_LOG_INFO("mp3", "found %lu track(s)", (unsigned long)count);
    return (count > 0U) ? APP_OK : APP_ERROR_NOT_READY;
}

static app_status_t start_current_track(void)
{
    if (snapshot.track_count == 0U) {
        app_status_t status = scan_tracks();
        if (status != APP_OK) {
            return status;
        }
    }

    stop_current_track(MP3_PLAYER_STATE_READY, "Opening");

    const char *path = tracks[snapshot.current_track].path;
    app_status_t status = fs_file_open(FS_VOLUME_SD, path, FS_OPEN_READ, &active_io.file);
    if (status != APP_OK) {
        update_state(MP3_PLAYER_STATE_ERROR, "Cannot open MP3");
        return status;
    }
    file_open = true;

    active_mp3_io.read = mp3_read_cb;
    active_mp3_io.read_data = &active_io;
    active_mp3_io.seek = mp3_seek_cb;
    active_mp3_io.seek_data = &active_io;

    int open_result = mp3dec_ex_open_cb(&active_decoder, &active_mp3_io, MP3D_SEEK_TO_BYTE | MP3D_DO_NOT_SCAN);
    if (open_result != 0) {
        stop_current_track(MP3_PLAYER_STATE_ERROR, "MP3 decode open failed");
        return APP_ERROR;
    }
    decoder_open = true;

    uint32_t sample_rate = (active_decoder.info.hz > 0) ? (uint32_t)active_decoder.info.hz : 44100U;
    uint8_t channels = (active_decoder.info.channels > 0) ? (uint8_t)active_decoder.info.channels : 2U;
    if ((channels != 1U) && (channels != 2U)) {
        stop_current_track(MP3_PLAYER_STATE_ERROR, "Unsupported channels");
        return APP_ERROR_UNSUPPORTED;
    }

    bsp_audio_config_t config = {
        .sample_rate_hz = sample_rate,
        .format = BSP_AUDIO_FORMAT_PCM16_STEREO,
        .output = BSP_AUDIO_OUTPUT_BOTH,
        .volume_percent = 70U,
    };
    status = bsp_audio_init(&config);
    if (status != APP_OK) {
        stop_current_track(MP3_PLAYER_STATE_ERROR, "Audio init failed");
        return status;
    }

    if (xSemaphoreTake(snapshot_mutex, portMAX_DELAY) == pdTRUE) {
        snapshot.sample_rate_hz = sample_rate;
        snapshot.channels = channels;
        (void)xSemaphoreGive(snapshot_mutex);
    }

    fill_pcm_half(0U);
    fill_pcm_half(1U);

    status = bsp_audio_play(pcm_buffer, MP3_PLAYER_BUFFER_SAMPLES);
    if (status != APP_OK) {
        stop_current_track(MP3_PLAYER_STATE_ERROR, "Audio start failed");
        return status;
    }

    playback_started = true;
    update_state(MP3_PLAYER_STATE_PLAYING, "Playing");
    APP_LOG_INFO("mp3", "playing %s", path);
    return APP_OK;
}

static void stop_current_track(mp3_player_state_t next_state, const char *status)
{
    bsp_audio_stop();
    playback_started = false;

    if (decoder_open) {
        mp3dec_ex_close(&active_decoder);
        decoder_open = false;
    }

    if (file_open) {
        (void)fs_file_close(&active_io.file);
        file_open = false;
    }

    update_state(next_state, status);
}

static void fill_pcm_half(uint32_t half_index)
{
    if (!decoder_open) {
        return;
    }

    int16_t *half = &pcm_buffer[half_index * MP3_PLAYER_HALF_SAMPLES];
    size_t written = decode_pcm_samples(half, MP3_PLAYER_HALF_SAMPLES);
    if (written < MP3_PLAYER_HALF_SAMPLES) {
        memset(&half[written], 0, (MP3_PLAYER_HALF_SAMPLES - written) * sizeof(half[0]));
        if (playback_started) {
            stop_current_track(MP3_PLAYER_STATE_STOPPED, "End of track");
        }
    }
}

static size_t decode_pcm_samples(int16_t *output, size_t output_samples)
{
    if (active_decoder.info.channels == 1) {
        size_t mono_samples = mp3dec_ex_read(&active_decoder, mono_staging, output_samples / 2U);
        for (size_t i = 0U; i < mono_samples; i++) {
            output[i * 2U] = mono_staging[i];
            output[(i * 2U) + 1U] = mono_staging[i];
        }
        return mono_samples * 2U;
    }

    return mp3dec_ex_read(&active_decoder, output, output_samples);
}

static void advance_to_next_track(void)
{
    if (snapshot.track_count == 0U) {
        return;
    }

    snapshot.current_track = (snapshot.current_track + 1U) % snapshot.track_count;
    update_current_track_name();
}

static bool has_mp3_extension(const char *name)
{
    const char *dot = strrchr(name, '.');
    if (dot == NULL) {
        return false;
    }

    return (tolower((unsigned char)dot[1]) == 'm') &&
           (tolower((unsigned char)dot[2]) == 'p') &&
           (tolower((unsigned char)dot[3]) == '3') &&
           (dot[4] == '\0');
}

static void update_state(mp3_player_state_t state, const char *status)
{
    if (xSemaphoreTake(snapshot_mutex, portMAX_DELAY) == pdTRUE) {
        snapshot.state = state;
        if (status != NULL) {
            (void)snprintf(snapshot.status, sizeof(snapshot.status), "%s", status);
        }
        (void)xSemaphoreGive(snapshot_mutex);
    }
}

static void update_current_track_name(void)
{
    if (xSemaphoreTake(snapshot_mutex, portMAX_DELAY) == pdTRUE) {
        if (snapshot.track_count > 0U) {
            (void)snprintf(snapshot.current_name,
                           sizeof(snapshot.current_name),
                           "%s",
                           tracks[snapshot.current_track].path[0] == '/' ? &tracks[snapshot.current_track].path[1] :
                                                                            tracks[snapshot.current_track].path);
        } else {
            snapshot.current_name[0] = '\0';
        }
        (void)xSemaphoreGive(snapshot_mutex);
    }
}

static void audio_stream_callback(bsp_audio_buffer_event_t event, void *context)
{
    (void)context;

    if (player_task_handle == NULL) {
        return;
    }

    BaseType_t task_woken = pdFALSE;
    uint32_t bit = (event == BSP_AUDIO_BUFFER_HALF) ? MP3_NOTIFY_FILL_FIRST_HALF : MP3_NOTIFY_FILL_SECOND_HALF;
    xTaskNotifyFromISR(player_task_handle, bit, eSetBits, &task_woken);
    portYIELD_FROM_ISR(task_woken);
}

static size_t mp3_read_cb(void *buffer, size_t size, void *user_data)
{
    mp3_file_io_t *io = (mp3_file_io_t *)user_data;
    size_t bytes_read = 0U;
    if (fs_file_read(&io->file, buffer, size, &bytes_read) != APP_OK) {
        return 0U;
    }
    return bytes_read;
}

static int mp3_seek_cb(uint64_t position, void *user_data)
{
    if (position > (uint64_t)INT32_MAX) {
        return -1;
    }

    mp3_file_io_t *io = (mp3_file_io_t *)user_data;
    return (fs_file_seek(&io->file, (int32_t)position, FS_SEEK_SET) == APP_OK) ? 0 : -1;
}
