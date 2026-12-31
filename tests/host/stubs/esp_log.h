#pragma once
#include <cstdio>
#include <cstdlib>
#define STUB_LOG(level, tag, format, ...)                                                      \
    do {                                                                                       \
        if (std::getenv("VERBOSE") != nullptr)                                                 \
            std::fprintf(stderr, level " %s: " format "\n", tag __VA_OPT__(, ) __VA_ARGS__);   \
    } while (0)
#define ESP_LOGI(tag, ...) STUB_LOG("I", tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) STUB_LOG("W", tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) STUB_LOG("E", tag, __VA_ARGS__)
