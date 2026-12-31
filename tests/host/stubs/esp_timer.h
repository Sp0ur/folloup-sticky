#pragma once
#include <cstdint>
#include "esp_err.h"
struct esp_timer;
using esp_timer_handle_t = esp_timer*;
struct esp_timer_create_args_t {
    void (*callback)(void*);
    void* arg;
    const char* name;
};
int64_t esp_timer_get_time();
esp_err_t esp_timer_create(const esp_timer_create_args_t*, esp_timer_handle_t*);
esp_err_t esp_timer_start_once(esp_timer_handle_t, uint64_t);
esp_err_t esp_timer_stop(esp_timer_handle_t);
