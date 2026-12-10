/* Native UI: the device's connection to its Tesserae server.
 *
 * One task owns the network. It fetches the device's scene, holds a stream of
 * value updates open, and posts the actions the glass asks for:
 *
 *   GET  /api/v1/device/<id>/native/scene    the scene document (JSON)
 *   GET  /api/v1/device/<id>/native/events   Server-Sent Events:
 *                                              event: value  data: {"key": k, "value": v}
 *                                              event: ready  (every value has been said once)
 *                                              event: scene  (the scene changed: fetch it again)
 *                                              event: touch  data: {"touches": [{"at", "ms", "x", "y", "x2", "y2"}], "mark": bool}
 *                                                            (touches to play on the glass, for filming)
 *   POST /api/v1/device/<id>/native/action   {"id": action id, "value": v}
 *   GET  /api/v1/device/<id>/native/image/<key>?w=&h=&inks=
 *                                            a picture, as raw pixels of the glass:
 *                                            a byte of luma each on paper, RGB565
 *                                            (inks=0) on a lit glass
 *
 * all with the device's bearer token. It also sends the heartbeat every device
 * sends (POST .../status, through native_beat() in main.c), which is what
 * brings back config, the time of day and a firmware update.
 *
 * The renderer is not safe to call from a second task, so what arrives is
 * handed to the UI task as messages.
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

typedef enum {
    NATIVE_MSG_SCENE,   /* a: the scene JSON */
    NATIVE_MSG_VALUE,   /* a: the key, b: its value as JSON */
    NATIVE_MSG_CLOCK,   /* n: local time's offset from UTC, seconds */
    NATIVE_MSG_IMAGE,   /* a: the key, b: the pixels (NULL: there is none), n: width << 16 | height */
    NATIVE_MSG_NOTE,    /* a: a line for the start-up screen, n: 1 when the connection is up */
    NATIVE_MSG_JPEG,    /* a: the key, b: the picture as a JPEG, as it came, n: its length */
    NATIVE_MSG_TOUCH,   /* a: touches to play on the glass, as the event's JSON */
} native_msg_kind_t;

/* Both strings are malloc'd; whoever takes the message frees them. */
typedef struct {
    native_msg_kind_t kind;
    char *a;
    char *b;
    int32_t n;
} native_msg_t;

/* True when the device has a server and a token to talk to it with. */
bool native_net_configured(void);

/* Start the task. Messages for the UI go to `to_ui` (items are native_msg_t).
 * `scene_crc` is the checksum of the scene the UI already has (0 for none): the
 * server's scene is only handed over, and kept, when it differs. */
void native_net_start(QueueHandle_t to_ui, uint32_t scene_crc);

/* Let the network task keep the control connection warm while USB is powered. */
void native_net_set_external_power(bool powered);

/* True once the server has been heard in full since the start: a heartbeat
 * answered, every value said, and no action waiting to be sent. The UI sleeps
 * no sooner. */
bool native_net_settled(void);

/* Say each step of coming up (Wi-Fi, the server, the scene) as a
 * NATIVE_MSG_NOTE, until the connection is up. Call before native_net_start:
 * a lit glass shows them as it starts. */
void native_net_notes(bool on);

/* Hand the pictures of `key` over as they came (NATIVE_MSG_JPEG), not
 * decoded: a lit glass with a camera playing decodes each of its frames
 * itself, a strip at a time, straight onto the panel. Every other picture is
 * decoded here as before. NULL or "" for none. Safe from the UI task. */
void native_net_jpeg_as_it_came(const char *key);

/* The one who takes a new scene keeps it in flash itself, at a moment of its
 * choosing: this task then hands the scene on unkept. A write to flash stops
 * the chip reading its external memory, and a panel that is fed its picture
 * from there shows it (native_run_lit.c). */
void native_net_scene_kept_by_ui(bool on);

/* Ask the server for an action. Safe from the UI task: it only queues. */
void native_net_action(const char *id, const char *value_json);

/* Ask the server for the picture a key names, w x h in the glass's inks (0: a
 * lit glass, which takes RGB565). It
 * comes back as a NATIVE_MSG_IMAGE, with no pixels when there is none. False
 * when it could not even be asked for. Safe from the UI task. */
bool native_net_image(const char *key, int w, int h, int inks);
/* Each live picture's pace, read from a scene the UI has just loaded: the
 * next picture fetched is the one most behind its own pace. */
void native_net_paces(const char *scene_json);
/* Pictures handed to the UI since the last call, and on average how long each
 * waited for its turn, took to fetch, and took from its ask to the UI in all
 * (a decode on the network's core included). False when there were none. */
bool native_net_road(int *n, int *wait_ms, int *fetch_ms, int *road_ms);
/* The UI has shown a JPEG it was handed for `key`. A board whose playing
 * camera has a task of its own (LIT_CAMERA_TASK) fetches the next frame
 * while one is being shown, and goes by this to stay no further ahead. */
void native_net_frame_shown(const char *key);
