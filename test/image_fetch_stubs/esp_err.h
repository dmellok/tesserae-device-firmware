#pragma once
typedef int esp_err_t;
enum {
    ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_NO_MEM,
    ESP_ERR_NOT_FOUND, ESP_ERR_INVALID_RESPONSE, ESP_ERR_INVALID_SIZE
};
#define esp_err_to_name(e) "mock"
