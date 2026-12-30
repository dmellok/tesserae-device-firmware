/* cc -std=gnu11 -Itest/image_fetch_stubs -Isrc -Iinclude test/test_openpaper_fetch.c src/image_fetcher.c -o /tmp/op7 && /tmp/op7 */
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "app_config.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "image_fetcher.h"

static unsigned char frame[EPD_BUF_BYTES + 1];
static int body_size = EPD_BUF_BYTES;
int declared_length = EPD_BUF_BYTES, response_status = 200;
static bool connected, fail_reservation, fail_init, fail_transfer;
static int reservations, rx_size;

/* TCP allocations leave too little contiguous space for a frame. */
void *heap_caps_malloc(size_t size, int caps)
{
    assert(caps == TESSERAE_FB_CAPS);
    if (connected) return NULL;
    assert(size == EPD_BUF_BYTES);
    reservations++;
    return fail_reservation ? NULL : malloc(size);
}

void *heap_caps_realloc(void *ptr, size_t size, int caps)
{
    assert(caps == TESSERAE_FB_CAPS);
    return connected && size >= EPD_BUF_BYTES - 80 ? NULL : realloc(ptr, size);
}

esp_http_client_handle_t esp_http_client_init(esp_http_client_config_t *cfg)
{
    assert(!connected);
    if (fail_init) return NULL;
    connected = true;
    rx_size = cfg->buffer_size;
    return cfg;
}

void esp_http_client_cleanup(esp_http_client_handle_t cfg)
{
    assert(connected && cfg);
    connected = false;
}

esp_err_t esp_http_client_perform(esp_http_client_handle_t cfg)
{
    if (fail_transfer) return ESP_FAIL;
    char length[32];
    snprintf(length, sizeof length, "%d", declared_length);
    esp_http_client_event_t event = {
        .event_id = HTTP_EVENT_ON_HEADER, .user_data = cfg->user_data,
        .client = cfg, .header_key = "Content-Length", .header_value = length,
    };
    if (declared_length > 0) cfg->event_handler(&event);
    event.event_id = HTTP_EVENT_ON_DATA;
    for (int pos = 0; pos < body_size; pos += event.data_len) {
        event.data = frame + pos;
        event.data_len = body_size - pos;
        if (event.data_len > rx_size) event.data_len = rx_size;
        if (cfg->event_handler(&event) != ESP_OK) return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t fetch(const char *url)
{
    fetched_image_t out;
    esp_err_t err = image_fetch(url, &out);
    assert(!connected);
    if (err == ESP_OK) {
        assert(out.len == EPD_BUF_BYTES && !memcmp(out.data, frame, out.len));
        free(out.data);
    } else {
        assert(!out.data && !out.len);
    }
    return err;
}

int main(void)
{
    const char *url = "http://mock/frame";
    for (size_t i = 0; i < sizeof frame; i++) frame[i] = i % 251;

    /* HTTPS keeps the normal allocation order to allow the TLS handshake. */
    assert(fetch("https://mock/frame") == ESP_ERR_NO_MEM);
    assert(reservations == 0 && rx_size == 4096);
    assert(fetch(url) == ESP_OK && reservations == 1 && rx_size == 2048);
    declared_length = -1;
    assert(fetch(url) == ESP_OK);
    body_size++;
    assert(fetch(url) != ESP_OK);
    body_size -= 2;
    assert(fetch(url) == ESP_ERR_INVALID_SIZE);
    body_size = EPD_BUF_BYTES;
    declared_length = EPD_BUF_BYTES - 1;
    assert(fetch(url) != ESP_OK);
    declared_length = EPD_BUF_BYTES;
    response_status = 404;
    assert(fetch(url) == ESP_ERR_NOT_FOUND);
    response_status = 200;
    fail_init = true;
    assert(fetch(url) != ESP_OK);
    fail_init = false;
    fail_transfer = true;
    assert(fetch(url) != ESP_OK);
    fail_transfer = false;
    fail_reservation = true;
    assert(fetch(url) == ESP_ERR_NO_MEM && rx_size == 4096);
    fail_reservation = false;
    for (int i = 0; i < 100; i++) assert(fetch(url) == ESP_OK);
    puts("OpenPaper 7 frame download tests passed");
}
