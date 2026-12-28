#include "clip_playback_runtime.h"

#include "esp_log.h"
#include "playback_service.h"

namespace clip_playback_runtime {
namespace {

constexpr const char* kTag = "ClipPlayback";

}  // namespace

bool PlayFileAsync(const std::string& path)
{
    if (path.empty()) {
        return false;
    }

    const bool started = playback_service::RunOnWorker([path]() {
        const esp_err_t err = playback_service::PlayFile(path.c_str());
        if (err != ESP_OK) {
            ESP_LOGW(kTag, "Playback failed for %s: %s", path.c_str(), esp_err_to_name(err));
        }
    });
    if (!started) {
        ESP_LOGW(kTag, "Playback not started for %s", path.c_str());
    }
    return started;
}

}  // namespace clip_playback_runtime
