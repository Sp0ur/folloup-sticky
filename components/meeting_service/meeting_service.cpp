#include "meeting_service.h"

#include <atomic>
#include <mutex>
#include <string>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "recording_archive_service.h"
#include "recording_service.h"
#include "sample_ring.h"
#include "storage_service.h"
#include "wav_file.h"

namespace meeting_service {
namespace {

constexpr const char* kTag = "Meeting";
constexpr uint32_t kTaskStackBytes = 12288;
constexpr TickType_t kWriteInterval = pdMS_TO_TICKS(2000);
constexpr TickType_t kRetryInterval = pdMS_TO_TICKS(1000);
// 16 s at 16 kHz: how long the card can be busy or failing before audio is lost.
constexpr size_t kRingSamples = 256 * 1024;
constexpr int kMaxWriteFailures = 10;

std::mutex s_mutex;
EventHandler s_event_handler = nullptr;
void* s_event_context = nullptr;
Snapshot s_snapshot = {};
TaskHandle_t s_task = nullptr;
std::atomic<bool> s_stop_requested = false;
SampleRing s_ring;
std::atomic<uint32_t> s_captured_samples = 0;
std::atomic<uint32_t> s_lost_samples = 0;

uint32_t SamplesToMs(uint32_t samples)
{
    return static_cast<uint32_t>((static_cast<uint64_t>(samples) * 1000U) /
                                 recording_service::SampleRateHz());
}

void Notify()
{
    EventHandler handler = nullptr;
    void* context = nullptr;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        handler = s_event_handler;
        context = s_event_context;
    }
    if (handler != nullptr) {
        handler(GetSnapshot(), context);
    }
}

void SetState(State state, Error error, bool saved)
{
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot.state = state;
        s_snapshot.error = error;
        s_snapshot.saved = saved;
    }
    Notify();
}

// Runs on the capture task: copy and return.
void OnAudio(const int16_t* samples, size_t count, void*)
{
    const size_t stored = s_ring.Push(samples, count);
    s_captured_samples.fetch_add(static_cast<uint32_t>(count), std::memory_order_relaxed);
    if (stored < count) {
        s_lost_samples.fetch_add(static_cast<uint32_t>(count - stored),
                                 std::memory_order_relaxed);
    }
}

struct WriteContext {
    const std::string* path = nullptr;
    uint32_t written = 0;
    const int16_t* samples = nullptr;
    size_t count = 0;
};

// Moves everything captured so far to the card. `remount` recovers a card that dropped out,
// at the cost of marking storage busy for a moment.
bool WriteCaptured(const std::string& path, uint32_t* written, bool remount = false)
{
    while (true) {
        WriteContext context = {.path = &path, .written = *written};
        context.count = s_ring.Peek(&context.samples);
        if (context.count == 0) {
            return true;
        }
        const auto run = remount ? &storage_service::RunWithMountedFilesystem
                                 : &storage_service::RunBackgroundIo;
        const esp_err_t err = run(
            [](const char*, void* raw) {
                const auto& write = *static_cast<WriteContext*>(raw);
                return wav_file::Append(*write.path, recording_service::SampleRateHz(),
                                        write.written, write.samples, write.count)
                           ? ESP_OK
                           : ESP_FAIL;
            },
            &context);
        if (err != ESP_OK) {
            return false;
        }
        s_ring.Consume(context.count);
        *written += static_cast<uint32_t>(context.count);
    }
}

void RecordMeeting(int16_t* ring_storage)
{
    s_ring.Reset(ring_storage, kRingSamples);
    s_captured_samples.store(0, std::memory_order_relaxed);
    s_lost_samples.store(0, std::memory_order_relaxed);

    std::string id;
    std::string path;
    recording_archive_service::SaveOptions options = {};
    options.tag = recording_archive_service::RecordingTag::kMeeting;
    options.transcribe = GetSnapshot().transcribe;
    if (storage_service::GetSnapshot().mode != storage_service::Mode::kAppMounted ||
        !recording_archive_service::BeginStreamRecording(
            options, recording_service::SampleRateHz(), &id, &path)) {
        SetState(State::kIdle, Error::kNoCard, false);
        return;
    }

    const esp_err_t err = recording_service::StartStream(OnAudio, nullptr);
    Error error = err == ESP_OK ? Error::kNone : Error::kRecorder;
    uint32_t written = 0;
    if (err == ESP_OK) {
        ESP_LOGI(kTag, "Meeting started: %s", path.c_str());
        SetState(State::kRecording, Error::kNone, false);

        int failures = 0;
        uint32_t last_update = 0;
        bool stored_transcribe = options.transcribe;
        while (!s_stop_requested.load(std::memory_order_acquire)) {
            ulTaskNotifyTake(pdTRUE, failures > 0 ? kRetryInterval : kWriteInterval);
            if (WriteCaptured(path, &written, failures % 3 == 2)) {
                failures = 0;
            } else if (++failures >= kMaxWriteFailures) {
                ESP_LOGE(kTag, "The SD card stopped accepting audio");
                error = Error::kCardStopped;
                break;
            }
            // Stored right away, so turning transcription off also holds if power is lost.
            const bool transcribe = GetSnapshot().transcribe;
            if (transcribe != stored_transcribe &&
                recording_archive_service::SetTranscriptionState(
                    id, transcribe ? recording_archive_service::TranscriptionState::kPending
                                   : recording_archive_service::TranscriptionState::kOff)) {
                stored_transcribe = transcribe;
            }
            const uint32_t update =
                SamplesToMs(s_captured_samples.load(std::memory_order_relaxed)) / kElapsedUpdateMs;
            if (update != last_update) {
                last_update = update;
                Notify();
            }
        }
        SetState(State::kStopping, error, false);
        recording_service::StopStream();
        for (int attempt = 0; attempt < 3 && !WriteCaptured(path, &written, attempt > 0); ++attempt) {
            if (attempt == 2 && error == Error::kNone) {
                error = Error::kCardStopped;
            }
            vTaskDelay(kRetryInterval);
        }
    }

    // On failure the entry stays marked unfinished and is repaired on the next start.
    const bool saved = recording_archive_service::FinishStreamRecording(
        id, SamplesToMs(written), GetSnapshot().transcribe);
    ESP_LOGI(kTag, "Meeting ended: saved=%d written_ms=%lu lost_ms=%lu", saved ? 1 : 0,
             static_cast<unsigned long>(SamplesToMs(written)),
             static_cast<unsigned long>(GetSnapshot().lost_ms));
    if (!saved && error == Error::kNone) {
        error = Error::kCardStopped;
    }
    SetState(State::kIdle, error, saved);
}

// Lives forever, like the other PSRAM-stack workers: see playback_service.
void MeetingTask(void*)
{
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (GetSnapshot().state != State::kStarting) {
            continue;
        }
        auto* ring = static_cast<int16_t*>(heap_caps_malloc(
            kRingSamples * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (ring == nullptr) {
            SetState(State::kIdle, Error::kRecorder, false);
            continue;
        }
        storage_service::SetRecordingToCard(true);
        RecordMeeting(ring);
        storage_service::SetRecordingToCard(false);
        s_ring.Reset(nullptr, 0);
        heap_caps_free(ring);
    }
}

}  // namespace

esp_err_t Init()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    if (s_task != nullptr) {
        return ESP_OK;
    }
    const BaseType_t created = xTaskCreatePinnedToCoreWithCaps(
        MeetingTask, "meeting", kTaskStackBytes, nullptr, followup_task_config::kPriorityMeeting,
        &s_task, followup_task_config::kSystemCore, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (created != pdPASS) {
        s_task = nullptr;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void SetEventHandler(EventHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_event_handler = handler;
    s_event_context = context;
}

Snapshot GetSnapshot()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    Snapshot snapshot = s_snapshot;
    snapshot.elapsed_ms = SamplesToMs(s_captured_samples.load(std::memory_order_relaxed));
    snapshot.lost_ms = SamplesToMs(s_lost_samples.load(std::memory_order_relaxed));
    return snapshot;
}

bool IsActive()
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return s_snapshot.state != State::kIdle;
}

void Start()
{
    if (Init() != ESP_OK) {
        SetState(State::kIdle, Error::kRecorder, false);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_snapshot.state != State::kIdle) {
            return;
        }
        s_snapshot.state = State::kStarting;
        s_snapshot.error = Error::kNone;
        s_snapshot.saved = false;
        s_captured_samples.store(0, std::memory_order_relaxed);
        s_lost_samples.store(0, std::memory_order_relaxed);
        s_stop_requested.store(false, std::memory_order_release);
    }
    xTaskNotifyGive(s_task);
}

void Stop()
{
    if (!IsActive()) {
        return;
    }
    s_stop_requested.store(true, std::memory_order_release);
    xTaskNotifyGive(s_task);
}

void SetTranscribe(bool transcribe)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    s_snapshot.transcribe = transcribe;
}

bool StopAndWait(uint32_t timeout_ms)
{
    Stop();
    for (uint32_t waited = 0; IsActive(); waited += 50) {
        if (waited >= timeout_ms) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return true;
}

}  // namespace meeting_service
