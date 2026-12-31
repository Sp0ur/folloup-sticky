#ifndef TRANSCRIPTION_SERVICE_H_
#define TRANSCRIPTION_SERVICE_H_

#include <cstdint>
#include <string>

#include "esp_err.h"

// Works through recordings marked TranscriptionState::kPending on the SD card, oldest first,
// whenever Wi-Fi and Gemini are available. The card is the queue, so it survives restarts.
// Long recordings go up in parts, and finished parts are kept if a later one fails.
namespace transcription_service {

enum class EventType : uint8_t {
    kStarted,    // Began working on a recording.
    kCompleted,  // The transcript is on the card.
    kFailed,     // Gave up on this recording; it is no longer queued.
    kDeferred,   // Will try again by itself.
};

struct Event {
    EventType type = EventType::kStarted;
    std::string recording_id = {};
    std::string error_code = {};
    std::string error_message = {};
};

// Called from the background worker.
using EventHandler = void (*)(const Event& event, void* context);

esp_err_t Init();
void SetEventHandler(EventHandler handler, void* context);

// Checks the queue soon. Cheap and safe to call from any task, at any time: after saving a
// recording, when Gemini becomes ready, when a meeting ends.
void Kick();
void SetNetworkConnected(bool connected);

// Queues an existing recording again, for example one saved with transcription off.
bool Request(const std::string& recording_id);

// True while a request is running, not while waiting for Wi-Fi or a retry.
bool IsActive();
// Whether a newly queued recording would be worked on now rather than later.
bool CanRunNow();

}  // namespace transcription_service

#endif  // TRANSCRIPTION_SERVICE_H_
