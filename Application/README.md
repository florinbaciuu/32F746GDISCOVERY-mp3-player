# Application

## Purpose

Top-level application shell, reusable services and screens.

## Public API

`app_init()` and `app_run()` are the only functions generated `main.c` should call.

## Dependencies

BSP, LVGL port and application services.

## MP3 Player

The MP3 player scans the root of the SD card for files ending in `.mp3`, up to
`MP3_PLAYER_MAX_TRACKS`. Playback uses `minimp3` for decoding and the board
WM8994/SAI/DMA audio path for output. Put MP3 files directly in the SD root,
open the `MP3` tab, press `Scan`, then `Play`.

## Initialization Order

Called after generated HAL peripheral initialization. `app_init()` initializes BSP and LVGL, then creates the initial screen. `app_run()` owns the foreground loop.
