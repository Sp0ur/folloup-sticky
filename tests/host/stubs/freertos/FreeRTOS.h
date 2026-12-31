#pragma once
#include <cstdint>
// One host tick is 1 ms, and firmware delays run 20 times faster.
using TickType_t = uint32_t;
using BaseType_t = int;
using UBaseType_t = unsigned;
constexpr TickType_t portMAX_DELAY = 0xFFFFFFFF;
#define pdMS_TO_TICKS(ms) (static_cast<TickType_t>((ms) / 20 + 1))
#define pdPASS 1
#define pdTRUE 1
