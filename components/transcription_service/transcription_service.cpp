#include "transcription_service.h"

#include <algorithm>
#include <mutex>

#include "background_worker.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "gemini_service.h"
#include "recording_archive_service.h"
#include "recording_service.h"
#include "storage_service.h"
#include "wav_file.h"

namespace transcription_service {
namespace {

constexpr const char* kTag = "Transcription";

// Five-minute parts keep each request well inside the HTTP timeouts and make a retry cheap.
constexpr uint32_t kPartSeconds = 300;
constexpr uint32_t kPartSlackSeconds = 30;
constexpr uint32_t kCutSearchSeconds = 15;

constexpr int64_t kFirstRetryUs = 60LL * 1000 * 1000;
constexpr int64_t kMaxRetryUs = 30LL * 60 * 1000 * 1000;
// Errors that retrying is unlikely to fix (a rejected request) are given up on after this many.
constexpr int kMaxRejections = 3;

std::mutex s_mutex;
EventHandler s_event_handler = nullptr;
void* s_event_context = nullptr;
esp_timer_handle_t s_retry_timer = nullptr;
bool s_network_connected = false;
bool s_active = false;       // A step is queued or running.
bool s_kick_again = false;   // Kicked while active, so look once more before stopping.
int64_t s_retry_delay_us = kFirstRetryUs;
std::string s_current_id = {};
int s_rejections = 0;

void RunStep();

void Emit(EventType type, const std::string& recording_id, const std::string& error_code = {},
          const std::string& error_message = {})
{
    EventHandler handler = nullptr;
    void* context = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        handler = s_event_handler;
        context = s_event_context;
    }
    if (handler != nullptr) {
        handler({type, recording_id, error_code, error_message}, context);
    }
}

bool PostStep()
{
    // One job per part, so other work queued on the shared worker gets its turn in between.
    if (background_worker::Post("transcription", RunStep)) {
        return true;
    }
    std::lock_guard<std::mutex> lock(s_mutex);
    s_active = false;
    return false;
}

void ScheduleRetry()
{
    int64_t delay_us = 0;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_active = false;
        s_kick_again = false;
        delay_us = s_retry_delay_us;
        s_retry_delay_us = std::min(s_retry_delay_us * 2, kMaxRetryUs);
    }
    if (s_retry_timer != nullptr) {
        (void)esp_timer_stop(s_retry_timer);
        (void)esp_timer_start_once(s_retry_timer, static_cast<uint64_t>(delay_us));
    }
    ESP_LOGI(kTag, "Next attempt in %lld s", static_cast<long long>(delay_us / 1000000));
}

void GoIdle()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_kick_again) {
            s_active = false;
            s_current_id.clear();
            return;
        }
        s_kick_again = false;
    }
    (void)PostStep();
}

struct ReadContext {
    const std::string* path = nullptr;
    uint32_t first_sample = 0;
    int16_t* out = nullptr;
    size_t max_samples = 0;
    size_t count = 0;
    wav_file::Info info = {};
};

size_t ReadAudio(const std::string& path, uint32_t first_sample, int16_t* out, size_t max_samples)
{
    ReadContext context = {
        .path = &path, .first_sample = first_sample, .out = out, .max_samples = max_samples};
    (void)storage_service::RunBackgroundIo(
        [](const char*, void* raw) {
            auto& read = *static_cast<ReadContext*>(raw);
            read.count =
                wav_file::ReadSamples(*read.path, read.first_sample, read.out, read.max_samples);
            return ESP_OK;
        },
        &context);
    return context.count;
}

bool ReadAudioInfo(const std::string& path, wav_file::Info* info)
{
    ReadContext context = {.path = &path};
    const esp_err_t err = storage_service::RunBackgroundIo(
        [](const char*, void* raw) {
            auto& read = *static_cast<ReadContext*>(raw);
            return wav_file::ReadInfo(*read.path, &read.info) ? ESP_OK : ESP_FAIL;
        },
        &context);
    *info = context.info;
    return err == ESP_OK;
}

std::string FormatPosition(uint32_t samples, uint32_t sample_rate_hz)
{
    const uint32_t seconds = samples / sample_rate_hz;
    std::string text = std::to_string(seconds / 60) + ":";
    if (seconds % 60 < 10) {
        text += "0";
    }
    return text + std::to_string(seconds % 60);
}

// Anything about the connection, the service or the account may clear up by itself.
bool IsWorthRetrying(const gemini_service::TranscriptionResult& result)
{
    return result.http_status <= 0 || result.http_status == 401 || result.http_status == 403 ||
           result.http_status == 408 || result.http_status == 429 || result.http_status >= 500 ||
           result.error_code == "transport_error" || result.error_code == "not_configured";
}

void GiveUp(const std::string& recording_id, const std::string& code, const std::string& message)
{
    ESP_LOGW(kTag, "Giving up on %s: %s %s", recording_id.c_str(), code.c_str(), message.c_str());
    if (!recording_archive_service::SetTranscriptionState(
            recording_id, recording_archive_service::TranscriptionState::kFailed)) {
        // Still marked pending, so carrying on would pick the same recording for ever.
        ScheduleRetry();
        return;
    }
    Emit(EventType::kFailed, recording_id, code, message);
    (void)PostStep();
}

void RunStep()
{
    if (!CanRunNow()) {
        // Wi-Fi, Gemini or the end of the meeting will kick the queue again.
        GoIdle();
        return;
    }

    recording_archive_service::PendingTranscription pending = {};
    if (recording_archive_service::FindPendingTranscription(&pending) != ESP_OK) {
        ScheduleRetry();
        return;
    }
    if (pending.recording_id.empty()) {
        GoIdle();
        return;
    }

    const std::string& id = pending.recording_id;
    bool is_new = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        is_new = s_current_id != id;
        if (is_new) {
            s_current_id = id;
            s_rejections = 0;
        }
    }

    wav_file::Info info = {};
    if (!ReadAudioInfo(pending.recording_path, &info) || info.sample_count == 0 ||
        info.sample_rate_hz == 0) {
        if (!storage_service::IsMounted()) {
            ScheduleRetry();
        } else {
            GiveUp(id, "audio_unreadable", "The recording could not be read");
        }
        return;
    }
    if (is_new) {
        Emit(EventType::kStarted, id);
    }

    recording_archive_service::TranscriptProgress progress =
        recording_archive_service::LoadTranscriptProgress(id);
    if (progress.next_sample > info.sample_count) {
        progress = {};
    }
    const uint32_t start = progress.next_sample;
    const uint32_t rate = info.sample_rate_hz;
    const auto read = [&pending](uint32_t first, int16_t* out, size_t count) {
        return ReadAudio(pending.recording_path, first, out, count);
    };

    if (start < info.sample_count) {
        const uint32_t end =
            wav_file::ChooseSegmentEnd(read, start, info.sample_count, kPartSeconds * rate,
                                       kPartSlackSeconds * rate, kCutSearchSeconds * rate);
        if (end <= start) {
            ScheduleRetry();
            return;
        }
        ESP_LOGI(kTag, "Sending %s: %s to %s of %s", id.c_str(),
                 FormatPosition(start, rate).c_str(), FormatPosition(end, rate).c_str(),
                 FormatPosition(info.sample_count, rate).c_str());
        const gemini_service::TranscriptionResult result = gemini_service::Transcribe({
            .sample_rate_hz = rate,
            .sample_count = end - start,
            .read = [&read, start](uint32_t first, int16_t* out,
                                   size_t count) { return read(start + first, out, count); },
        });

        // Gemini answers silence with no text. That is a result, not a failure.
        const bool silent = result.error_code == "empty_transcript";
        if (!result.success && !silent) {
            ESP_LOGW(kTag, "Transcription failed: http=%d code=%s message=%s", result.http_status,
                     result.error_code.c_str(), result.error_message.c_str());
            bool give_up = false;
            if (!IsWorthRetrying(result)) {
                std::lock_guard<std::mutex> lock(s_mutex);
                give_up = ++s_rejections >= kMaxRejections;
            }
            if (give_up) {
                GiveUp(id, result.error_code, result.error_message);
                return;
            }
            Emit(EventType::kDeferred, id, result.error_code, result.error_message);
            ScheduleRetry();
            return;
        }

        const bool whole_recording = start == 0 && end == info.sample_count;
        if (!progress.text.empty()) {
            progress.text += "\n\n";
        }
        if (!silent) {
            progress.text += result.transcript;
        } else if (!whole_recording) {
            // Say so, rather than letting the reader think nothing is missing.
            progress.text += "[No speech found " + FormatPosition(start, rate) + " to " +
                             FormatPosition(end, rate) + "]";
        }
        progress.next_sample = end;
        {
            std::lock_guard<std::mutex> lock(s_mutex);
            s_retry_delay_us = kFirstRetryUs;
            s_rejections = 0;
        }
        if (end < info.sample_count) {
            if (recording_archive_service::SaveTranscriptProgress(id, progress)) {
                (void)PostStep();
            } else {
                ScheduleRetry();
            }
            return;
        }
        // Keep the last part too, in case saving the transcript below fails.
        if (!whole_recording) {
            (void)recording_archive_service::SaveTranscriptProgress(id, progress);
        }
    }

    if (progress.text.empty()) {
        GiveUp(id, "no_speech", "No speech was found");
        return;
    }
    if (!recording_archive_service::SaveTranscript(id, progress.text).metadata_saved) {
        ScheduleRetry();
        return;
    }
    Emit(EventType::kCompleted, id);
    (void)PostStep();
}

}  // namespace

esp_err_t Init()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_retry_timer != nullptr) {
        return ESP_OK;
    }
    esp_timer_create_args_t args = {};
    args.callback = [](void*) { Kick(); };
    args.name = "transcribe_retry";
    return esp_timer_create(&args, &s_retry_timer);
}

void SetEventHandler(EventHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_event_handler = handler;
    s_event_context = context;
}

bool CanRunNow()
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_network_connected) {
            return false;
        }
    }
    // A meeting has first call on the card and the memory TLS needs.
    return gemini_service::GetSnapshot().runtime.ready &&
           !recording_service::GetUiState().streaming;
}

void Kick()
{
    if (!CanRunNow()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_active) {
            s_kick_again = true;
            return;
        }
        s_active = true;
    }
    if (s_retry_timer != nullptr) {
        (void)esp_timer_stop(s_retry_timer);
    }
    (void)PostStep();
}

void SetNetworkConnected(bool connected)
{
    bool came_back = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        came_back = connected && !s_network_connected;
        s_network_connected = connected;
        if (came_back) {
            s_retry_delay_us = kFirstRetryUs;
        }
    }
    if (came_back) {
        Kick();
    }
}

bool Request(const std::string& recording_id)
{
    if (!recording_archive_service::SetTranscriptionState(
            recording_id, recording_archive_service::TranscriptionState::kPending)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_retry_delay_us = kFirstRetryUs;
    }
    Kick();
    return true;
}

bool IsActive()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_active;
}

}  // namespace transcription_service
