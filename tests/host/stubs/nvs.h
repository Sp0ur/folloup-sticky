#pragma once
#include <cstddef>
#include "esp_err.h"
using nvs_handle_t = int;
enum { NVS_READONLY, NVS_READWRITE };
inline esp_err_t nvs_open(const char*, int, nvs_handle_t*) { return ESP_FAIL; }
inline esp_err_t nvs_get_blob(nvs_handle_t, const char*, void*, size_t*) { return ESP_FAIL; }
inline esp_err_t nvs_set_blob(nvs_handle_t, const char*, const void*, size_t) { return ESP_FAIL; }
inline esp_err_t nvs_commit(nvs_handle_t) { return ESP_FAIL; }
inline void nvs_close(nvs_handle_t) {}
