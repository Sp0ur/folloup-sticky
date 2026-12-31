#pragma once
#include "freertos/task.h"
BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*)(void*), const char*, uint32_t, void*,
                                           UBaseType_t, TaskHandle_t*, int, int);
