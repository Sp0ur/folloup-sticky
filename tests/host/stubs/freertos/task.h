#pragma once
#include "freertos/FreeRTOS.h"
struct HostTask;
using TaskHandle_t = HostTask*;
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks);
void xTaskNotifyGive(TaskHandle_t task);
void vTaskDelay(TickType_t ticks);
