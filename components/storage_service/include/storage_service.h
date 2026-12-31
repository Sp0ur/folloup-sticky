#ifndef STORAGE_SERVICE_H_
#define STORAGE_SERVICE_H_

#include <cstdint>

#include "esp_err.h"

namespace storage_service {

enum class Mode {
    kAppMounted,
    kFormatting,
    // USB mass-storage ("OTG") mode. While kUsbMounted the SD card belongs to the host
    // and the app has no filesystem at all -- no recording, no archive reads.
    kEnteringUsbMode,
    kUsbMounted,
    kExitingUsbMode,
    kError,
};

enum class Operation {
    kNone,
    kFormatSd,
    kEnterUsbMode,
    kExitUsbMode,
};

enum class OperationPhase {
    kIdle,
    kStarted,
    kSucceeded,
    kFailed,
};

struct Snapshot {
    bool initialized = false;
    bool inserted = false;
    bool mounted = false;
    bool usb_detected = false;
    Mode mode = Mode::kAppMounted;
    Operation operation = Operation::kNone;
    OperationPhase phase = OperationPhase::kIdle;
    esp_err_t last_error = ESP_OK;
};

struct Event {
    Snapshot snapshot = {};
};

struct StorageStats {
    bool available = false;
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    int used_percent = 0;
};

using EventHandler = void (*)(const Event& event, void* context);
using MountedFilesystemHandler = esp_err_t (*)(const char* mount_point, void* context);

esp_err_t Init();
void SetEventHandler(EventHandler handler, void* context);
void LogDebugStatus();
bool IsMounted();
bool IsWriteBusy();
Snapshot GetSnapshot();
bool GetStorageStats(StorageStats* stats);
esp_err_t RunWithMountedFilesystem(MountedFilesystemHandler handler, void* context);

// Short card access for work that repeats in the background (a meeting being written, audio
// being read for upload). Unlike RunWithMountedFilesystem it does not mark storage busy, which
// would make the UI ignore button presses, does not notify, and never mounts or remounts:
// it fails when the card is not mounted. Keep each call short; it holds the card lock.
esp_err_t RunBackgroundIo(MountedFilesystemHandler handler, void* context);

// While a recording is being written to the card, formatting and USB mode are refused.
void SetRecordingToCard(bool active);

// Queues a job on the storage worker, whose stack is in internal RAM. This is where code
// that may be running on a PSRAM stack sends its flash and NVS writes.
bool RunOnWorker(void (*job)());

// Re-initialize the SD card after light sleep. The SDMMC card loses its state
// across a light-sleep cycle, so the cached mount handle is stale on wake and
// the first read times out (sdmmc 0x107). This forces a
// clean unmount + remount so the next SD access lands on a freshly initialized
// card. Safe to call when no card is present or storage is uninitialized.
esp_err_t RecoverAfterLightSleep();

esp_err_t RequestFormatSdCard();

// USB mass-storage mode. Entering unmounts the card app-side and hands it to the host;
// exiting tears USB down and remounts. Both are queued onto the storage worker and report
// progress through the normal event/snapshot path.
//
// Enter is refused (ESP_ERR_INVALID_STATE) unless the card is mounted and idle, and
// (ESP_ERR_NOT_FOUND) when no USB cable is attached -- there is no host to hand it to.
esp_err_t RequestEnterUsbMode();
esp_err_t RequestExitUsbMode();
bool IsUsbModeActive();
const char* MountPoint();
const char* ModeName(Mode mode);
const char* OperationName(Operation operation);
const char* OperationPhaseName(OperationPhase phase);

}  // namespace storage_service

#endif  // STORAGE_SERVICE_H_
