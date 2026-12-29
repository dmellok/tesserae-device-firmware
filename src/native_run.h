/* The native UI (-DNATIVE_UI): the device draws its own screen.
 *
 * Instead of fetching a rendered frame, the firmware draws a scene document
 * itself with the tesserae-native renderer (LVGL), takes taps, and prints what
 * changed with the panel's partial refresh. Its scene and its values come from
 * its server (native_net.h), and it keeps the scene in flash so a start
 * without the server still has a screen (native_store.h).
 *
 * A build with the native UI is the frame firmware too. Its server says which
 * of the two it runs (config "native"); see the call in app_main.
 *
 * Power: with config always_on it stays awake. Otherwise it sleeps like the
 * frame firmware, on the server's interval, and a tap or a key wakes it. The
 * glass keeps its picture over a sleep, so on a wake the screen is rebuilt
 * from what was put away and, if that is what the glass shows, nothing is
 * printed until something changes.
 *
 * It needs a board with touch, a partial refresh and a 2bpp (Sticky) or 4bpp
 * (E1003) grey frame.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

/* Runs the UI on the calling task, after wifi_manager_init() and
 * rest_config_load(). `woke_key`: the page key that woke the device, -1 for
 * the one before, 1 for the next, 0 for none. Does not return, except with
 * false when the panel's port would not come up: the caller then runs the
 * frame cycle, which reports the failure on /status and sleeps as usual. */
bool native_run(int woke_key);

#ifndef BOARD_LIT_GLASS
int native_grayscale_levels(void);
#endif

/* What a heartbeat brought back that the UI uses. */
typedef struct {
    uint32_t server_time;      /* unix seconds, 0 if absent */
    int      local_hh, local_mm; /* the server's local time of day, -1 if absent */
    int32_t  tz_offset_s;        /* local time's offset from UTC, seconds; REST_NO_TZ (net_rest.h) if absent */
} native_beat_t;

/* In main.c, beside the wake cycle they stand in for: the status report with
 * everything it brings back (config, a log upload, a firmware update, which
 * restarts the device), and the way into deep sleep. */
bool native_beat(native_beat_t *out);
void native_deep_sleep(void);

/* The Refresh key was held for BLE_MAINTENANCE_HOLD_S while the UI was up:
 * leave the UI for Bluetooth maintenance. It goes by way of a restart, so the
 * session starts from the same clean state as one asked for at a wake, and a
 * key still held then runs on into the factory reset as on any build. Never
 * returns. */
void native_enter_maintenance(void);
