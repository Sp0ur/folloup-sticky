#ifndef MEETING_SERVICE_H_
#define MEETING_SERVICE_H_

#include <cstdint>

#include "esp_err.h"

// Records audio of any length straight to the SD card. The file on the card is a complete,
// playable WAV after every write, so losing power costs only the last few seconds.
namespace meeting_service {

enum class State : uint8_t {
    kIdle = 0,
    kStarting,
    kRecording,
    kStopping,
};

enum class Error : uint8_t {
    kNone = 0,
    kNoCard,       // Could not create the file.
    kRecorder,     // Could not start the microphone.
    kCardStopped,  // The card stopped accepting audio; what was written before is kept.
};

struct Snapshot {
    State state = State::kIdle;
    uint32_t elapsed_ms = 0;  // Audio captured so far, or the length of the last meeting.
    uint32_t lost_ms = 0;     // Audio dropped because the card could not keep up.
    bool transcribe = true;
    bool saved = false;       // The last meeting is in the archive.
    Error error = Error::kNone;
};

// Called on the service's own task when the state changes and every kElapsedUpdateMs.
using EventHandler = void (*)(const Snapshot& snapshot, void* context);

// Coarse on purpose: every update redraws part of an e-paper screen.
inline constexpr uint32_t kElapsedUpdateMs = 10000;

esp_err_t Init();
void SetEventHandler(EventHandler handler, void* context);
Snapshot GetSnapshot();
bool IsActive();

// Both return at once; the work happens on the service's task.
void Start();
void Stop();
// Applies to the current meeting, or the next one when idle.
void SetTranscribe(bool transcribe);

// Stops and waits until the recording is safely on the card, for use before power off.
bool StopAndWait(uint32_t timeout_ms);

}  // namespace meeting_service

#endif  // MEETING_SERVICE_H_
