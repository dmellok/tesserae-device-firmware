#pragma once
#include <stdio.h>
#include "esp_err.h"

enum { HTTP_EVENT_ON_HEADER, HTTP_EVENT_ON_DATA };
typedef struct {
    int event_id;
    void *user_data, *client, *data;
    char *header_key, *header_value;
    int data_len;
} esp_http_client_event_t;
typedef struct {
    const char *url;
    esp_err_t (*event_handler)(esp_http_client_event_t *);
    void *user_data;
    int crt_bundle_attach, timeout_ms, buffer_size, buffer_size_tx;
} esp_http_client_config_t;
typedef esp_http_client_config_t *esp_http_client_handle_t;
esp_http_client_handle_t esp_http_client_init(esp_http_client_config_t *cfg);
esp_err_t esp_http_client_perform(esp_http_client_handle_t cfg);
void esp_http_client_cleanup(esp_http_client_handle_t cfg);
extern int response_status, declared_length;
#define esp_http_client_get_status_code(c) response_status
#define esp_http_client_get_content_length(c) declared_length
#define esp_http_client_set_header(c, k, v) ((void)(v))
