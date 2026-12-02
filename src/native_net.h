/* Native UI: the device's connection to its Tesserae server.
 *
 * One task owns the network. It fetches the device's scene, holds a stream of
 * value updates open, and posts the actions the glass asks for:
 *
 *   GET  /api/v1/device/<id>/native/scene    the scene document (JSON)
 *   GET  /api/v1/device/<id>/native/events   Server-Sent Events:
 *                                              event: value  data: {"key": k, "value": v}
 *                                              event: scene  (the scene changed: fetch it again)
 *   POST /api/v1/device/<id>/native/action   {"id": action id, "value": v}
 *
 * all with the device's bearer token. The renderer is not safe to call from a
 * second task, so what arrives is handed to the UI task as messages.
 */
#pragma once

#include <stdbool.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

typedef enum {
    NATIVE_MSG_SCENE,   /* a: the scene JSON */
    NATIVE_MSG_VALUE,   /* a: the key, b: its value as JSON */
} native_msg_kind_t;

/* Both strings are malloc'd; whoever takes the message frees them. */
typedef struct {
    native_msg_kind_t kind;
    char *a;
    char *b;
} native_msg_t;

/* True when the device has a server and a token to talk to it with. */
bool native_net_configured(void);

/* Start the task. Messages for the UI go to `to_ui` (items are native_msg_t). */
void native_net_start(QueueHandle_t to_ui);

/* Ask the server for an action. Safe from the UI task: it only queues. */
void native_net_action(const char *id, const char *value_json);
