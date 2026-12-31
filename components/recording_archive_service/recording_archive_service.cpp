#include "recording_archive_service.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <vector>
#include <unistd.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "followup_task_config.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "storage_service.h"
#include "wav_file.h"

namespace recording_archive_service {
namespace {

constexpr const char* kTag = "RecordingArchive";
constexpr int64_t kMinValidEpoch = 1704067200;  // 2024-01-01 UTC
constexpr int kMetadataVersion = 1;

// The on-disk metadata shape is the public RecordingMetadata; the scan/mutation code
// works with it directly so there is a single source of truth for the sidecar format.
using ArchiveMetadata = RecordingMetadata;

// The aggregate counts are cached in NVS so the dashboard can render them instantly at boot
// without an SD scan; the on-demand scan then reconciles and only repaints if they changed.
constexpr const char* kSnapshotNvsNamespace = "rec_archive";
constexpr const char* kSnapshotNvsKey = "counts";
constexpr uint32_t kSnapshotNvsVersion = 1;

struct PersistedCounts {
    uint32_t version = kSnapshotNvsVersion;
    int32_t recording_count = 0;
    int32_t notes_recording_count = 0;
    int32_t todo_recording_count = 0;
    int32_t follow_up_recording_count = 0;
    int32_t completed_todo_count = 0;
    int32_t incomplete_todo_count = 0;
};

std::mutex s_mutex;
Snapshot s_snapshot = {};
EventHandler s_event_handler = nullptr;
void* s_event_context = nullptr;
std::atomic<bool> s_refresh_in_flight{false};

// Present only while a recording is being streamed to the card. Finding one with no recording
// running means power was lost part-way.
constexpr const char* kStreamMarkerSuffix = ".rec";
constexpr const char* kProgressSuffix = ".prt";
constexpr const char* kTempSuffix = ".tmp";

// The recording being streamed now (guarded by s_mutex); hidden from lists and never repaired.
std::string s_active_stream_id = {};

bool IsActiveStream(const std::string& recording_id)
{
    std::lock_guard<std::mutex> lock(s_mutex);
    return !recording_id.empty() && recording_id == s_active_stream_id;
}

// A recording's tag decides whether it belongs to the Todos list or the Notes
// list. This is the single source of truth for that split: routing to disk and
// the archive counts both derive from it, so a newly added tag can never fall
// through and be silently uncounted (Idea previously hit the counting switch's
// default and never surfaced under Notes despite being saved).
bool IsTodoRecordingTag(RecordingTag tag)
{
    return tag == RecordingTag::kTask;
}

const char* ArchiveSubdirectory(RecordingTag tag)
{
    return IsTodoRecordingTag(tag) ? "todos" : "recordings";
}

std::string JoinPath(const std::string& left, const std::string& right)
{
    if (left.empty()) {
        return right;
    }
    if (right.empty()) {
        return left;
    }
    if (left.back() == '/') {
        return left + right;
    }
    return left + "/" + right;
}

bool EnsureDirectoryExists(const std::string& path)
{
    if (path.empty()) {
        return false;
    }

    errno = 0;
    if (mkdir(path.c_str(), 0775) == 0 || errno == EEXIST) {
        return true;
    }

    ESP_LOGW(kTag,
             "Create directory failed: path=%s errno=%d (%s)",
             path.c_str(),
             errno,
             std::strerror(errno));
    return false;
}

void LogFileStat(const char* label, const std::string& path)
{
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0) {
        ESP_LOGW(kTag, "%s stat failed: path=%s errno=%d", label, path.c_str(), errno);
        return;
    }

    ESP_LOGI(kTag,
             "%s ready: path=%s size=%llu",
             label,
             path.c_str(),
             static_cast<unsigned long long>(st.st_size));
}

std::string GenerateRecordingId()
{
    const int64_t now_us = esp_timer_get_time();
    const int64_t now_s = now_us / 1000000LL;
    const uint32_t micros_part = static_cast<uint32_t>(now_us % 1000000LL);

    char buffer[48] = {};
    std::snprintf(buffer,
                  sizeof(buffer),
                  "rec_%lld_%06u",
                  static_cast<long long>(now_s),
                  static_cast<unsigned>(micros_part));
    return buffer;
}

std::string FormatLocalDate(int64_t unix_seconds, bool* time_valid_out)
{
    const bool time_valid = unix_seconds >= kMinValidEpoch;
    if (time_valid_out != nullptr) {
        *time_valid_out = time_valid;
    }
    if (!time_valid) {
        return {};
    }

    const time_t raw_time = static_cast<time_t>(unix_seconds);
    struct tm local_time = {};
    if (localtime_r(&raw_time, &local_time) == nullptr) {
        return {};
    }

    // Date only (no time): this field groups recordings by day on the Notes timeline; the exact
    // time is carried separately by created_unix_seconds.
    char buffer[16] = {};
    if (std::strftime(buffer, sizeof(buffer), "%Y-%m-%d", &local_time) == 0) {
        return {};
    }
    return buffer;
}

bool WriteFileBytes(const std::string& path, const void* data, size_t size)
{
    errno = 0;
    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        ESP_LOGW(kTag,
                 "Open file for write failed: %s errno=%d (%s)",
                 path.c_str(),
                 errno,
                 std::strerror(errno));
        return false;
    }

    bool ok = size == 0 || std::fwrite(data, 1, size, file) == size;
    const int write_errno = errno;
    ok = std::fclose(file) == 0 && ok;
    if (!ok) {
        ESP_LOGW(kTag,
                 "Write file failed: %s errno=%d (%s)",
                 path.c_str(),
                 write_errno,
                 std::strerror(write_errno));
    }
    return ok;
}

// Replaces a file so that a power cut leaves the old or the new contents, never a partial
// one. FAT cannot rename over a file, so there is a moment with only the .tmp copy, which
// RepairArchive picks up.
bool ReplaceMetadata(const std::string& path, const std::string& json)
{
    const std::string base = path.substr(0, path.size() - 5);  // strip ".json"
    const std::string temp = base + kTempSuffix;
    if (json.empty() || !WriteFileBytes(temp, json.data(), json.size())) {
        return false;
    }
    (void)unlink(path.c_str());
    if (std::rename(temp.c_str(), path.c_str()) != 0) {
        ESP_LOGW(kTag, "Replace %s failed: errno=%d", path.c_str(), errno);
        return false;
    }
    return true;
}

bool WriteClipWav(const std::string& path, const recording_service::RecordedClip& clip)
{
    errno = 0;
    FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        ESP_LOGW(kTag,
                 "Open WAV failed: %s errno=%d (%s)",
                 path.c_str(),
                 errno,
                 std::strerror(errno));
        return false;
    }

    const auto header = wav_file::BuildHeader(clip.sample_count(), clip.sample_rate_hz());
    bool ok = std::fwrite(header.data(), 1, header.size(), file) == header.size();
    clip.ForEachChunk([&](const int16_t* samples, size_t sample_count) {
        if (!ok || samples == nullptr || sample_count == 0) {
            return;
        }
        ok = std::fwrite(samples, sizeof(int16_t), sample_count, file) == sample_count;
    });

    const int write_errno = errno;
    std::fclose(file);
    if (!ok) {
        ESP_LOGW(kTag,
                 "Write WAV failed: %s errno=%d (%s)",
                 path.c_str(),
                 write_errno,
                 std::strerror(write_errno));
    }
    return ok;
}

const char* TranscriptionStateName(TranscriptionState state)
{
    switch (state) {
        case TranscriptionState::kPending:
            return "pending";
        case TranscriptionState::kOff:
            return "off";
        case TranscriptionState::kFailed:
            return "failed";
        case TranscriptionState::kDone:
            return "done";
        case TranscriptionState::kNone:
        default:
            return "none";
    }
}

TranscriptionState ParseTranscriptionState(const char* name)
{
    for (const TranscriptionState state :
         {TranscriptionState::kPending, TranscriptionState::kOff, TranscriptionState::kFailed,
          TranscriptionState::kDone}) {
        if (std::strcmp(name, TranscriptionStateName(state)) == 0) {
            return state;
        }
    }
    return TranscriptionState::kNone;
}

std::string SerializeMetadata(const ArchiveMetadata& metadata)
{
    cJSON* root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "version", metadata.version);
    cJSON_AddStringToObject(root, "recording_id", metadata.recording_id.c_str());
    cJSON_AddNumberToObject(root, "created_unix_seconds",
                            static_cast<double>(metadata.created_unix_seconds));
    cJSON_AddStringToObject(root, "created_local_date", metadata.created_local_date.c_str());
    cJSON_AddBoolToObject(root, "time_valid", metadata.time_valid);
    cJSON_AddNumberToObject(root, "duration_ms", metadata.duration_ms);
    cJSON_AddBoolToObject(root, "has_transcript", metadata.has_transcript);
    cJSON_AddStringToObject(root, "transcription",
                            TranscriptionStateName(metadata.transcription));
    cJSON_AddStringToObject(root, "tag", TagName(metadata.tag));
    cJSON_AddBoolToObject(root, "completed", metadata.completed);
    cJSON_AddBoolToObject(root, "follow_up", metadata.follow_up);
    cJSON_AddBoolToObject(root, "follow_up_completed", metadata.follow_up_completed);

    char* raw = cJSON_PrintUnformatted(root);
    std::string json = raw != nullptr ? raw : "";
    if (raw != nullptr) {
        cJSON_free(raw);
    }
    cJSON_Delete(root);
    return json;
}

bool ParseMetadata(const std::string& json, ArchiveMetadata* metadata)
{
    if (metadata == nullptr) {
        return false;
    }

    cJSON* root = cJSON_ParseWithLength(json.c_str(), json.size());
    if (root == nullptr) {
        return false;
    }

    ArchiveMetadata parsed = {};
    cJSON* version = cJSON_GetObjectItemCaseSensitive(root, "version");
    if (cJSON_IsNumber(version)) {
        parsed.version = version->valueint;
    }

    cJSON* recording_id = cJSON_GetObjectItemCaseSensitive(root, "recording_id");
    if (cJSON_IsString(recording_id) && recording_id->valuestring != nullptr) {
        parsed.recording_id = recording_id->valuestring;
    }

    cJSON* created_unix_seconds = cJSON_GetObjectItemCaseSensitive(root, "created_unix_seconds");
    if (cJSON_IsNumber(created_unix_seconds)) {
        parsed.created_unix_seconds = static_cast<int64_t>(created_unix_seconds->valuedouble);
    }

    cJSON* created_local_date = cJSON_GetObjectItemCaseSensitive(root, "created_local_date");
    if (cJSON_IsString(created_local_date) && created_local_date->valuestring != nullptr) {
        parsed.created_local_date = created_local_date->valuestring;
    }

    cJSON* time_valid = cJSON_GetObjectItemCaseSensitive(root, "time_valid");
    parsed.time_valid = cJSON_IsTrue(time_valid);

    cJSON* duration_ms = cJSON_GetObjectItemCaseSensitive(root, "duration_ms");
    if (cJSON_IsNumber(duration_ms)) {
        parsed.duration_ms = static_cast<uint32_t>(duration_ms->valueint);
    }

    cJSON* has_transcript = cJSON_GetObjectItemCaseSensitive(root, "has_transcript");
    parsed.has_transcript = cJSON_IsTrue(has_transcript);

    cJSON* transcription = cJSON_GetObjectItemCaseSensitive(root, "transcription");
    if (cJSON_IsString(transcription) && transcription->valuestring != nullptr) {
        parsed.transcription = ParseTranscriptionState(transcription->valuestring);
    }

    cJSON* tag = cJSON_GetObjectItemCaseSensitive(root, "tag");
    if (cJSON_IsString(tag) && tag->valuestring != nullptr) {
        if (std::strcmp(tag->valuestring, "task") == 0) {
            parsed.tag = RecordingTag::kTask;
        } else if (std::strcmp(tag->valuestring, "idea") == 0) {
            parsed.tag = RecordingTag::kIdea;
        } else if (std::strcmp(tag->valuestring, "meeting") == 0) {
            parsed.tag = RecordingTag::kMeeting;
        } else {
            parsed.tag = RecordingTag::kNote;
        }
    }

    parsed.completed = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "completed"));
    parsed.follow_up = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "follow_up"));
    parsed.follow_up_completed =
        cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "follow_up_completed"));

    cJSON_Delete(root);
    *metadata = parsed;
    return true;
}

bool ReadTextFile(const std::string& path, std::string* text)
{
    if (text == nullptr) {
        return false;
    }

    FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }

    if (std::fseek(file, 0, SEEK_END) != 0) {
        std::fclose(file);
        return false;
    }
    const long size = std::ftell(file);
    if (size < 0 || std::fseek(file, 0, SEEK_SET) != 0) {
        std::fclose(file);
        return false;
    }

    std::string content(static_cast<size_t>(size), '\0');
    const size_t read = size == 0 ? 0 : std::fread(content.data(), 1, content.size(), file);
    std::fclose(file);
    if (read != content.size()) {
        return false;
    }

    *text = std::move(content);
    return true;
}

std::array<std::string, 2> CandidateBasePaths(const std::string& mount_point,
                                              const std::string& recording_id)
{
    return {
        JoinPath(JoinPath(mount_point, "recordings"), recording_id),
        JoinPath(JoinPath(mount_point, "todos"), recording_id),
    };
}

bool ResolveExistingBasePath(const std::string& mount_point,
                             const std::string& recording_id,
                             std::string* base_path)
{
    if (base_path == nullptr) {
        return false;
    }

    for (const std::string& candidate : CandidateBasePaths(mount_point, recording_id)) {
        struct stat st = {};
        if (stat((candidate + ".wav").c_str(), &st) == 0) {
            *base_path = candidate;
            return true;
        }
    }
    return false;
}

struct SaveClipContext {
    const recording_service::RecordedClip* clip = nullptr;
    SaveOptions options = {};
    SaveResult* result = nullptr;
};

esp_err_t SaveClipOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* save = static_cast<SaveClipContext*>(context);
    if (mount_point == nullptr || save == nullptr || save->clip == nullptr || save->result == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    SaveResult& result = *save->result;
    const std::string directory = JoinPath(mount_point, ArchiveSubdirectory(save->options.tag));
    if (!EnsureDirectoryExists(directory)) {
        result.error_code = "directory_create_failed";
        result.error_message = "Failed to prepare SD archive directory";
        return ESP_FAIL;
    }

    result.recording_id = GenerateRecordingId();
    const std::string base_path = JoinPath(directory, result.recording_id);
    result.recording_path = base_path + ".wav";
    result.metadata_path = base_path + ".json";

    ESP_LOGI(kTag,
             "Saving recording to SD: id=%s tag=%s wav_path=%s metadata_path=%s",
             result.recording_id.c_str(),
             TagName(save->options.tag),
             result.recording_path.c_str(),
             result.metadata_path.c_str());

    const int64_t now_s = static_cast<int64_t>(std::time(nullptr));
    ArchiveMetadata metadata = {};
    metadata.recording_id = result.recording_id;
    metadata.created_unix_seconds = now_s;
    metadata.created_local_date = FormatLocalDate(now_s, &metadata.time_valid);
    metadata.duration_ms = save->clip->duration_ms();
    metadata.has_transcript = false;
    metadata.transcription = save->options.transcribe ? TranscriptionState::kPending
                                                      : TranscriptionState::kOff;
    metadata.tag = save->options.tag;

    result.clip_saved = WriteClipWav(result.recording_path, *save->clip);
    if (!result.clip_saved) {
        result.error_code = "clip_write_failed";
        result.error_message = "Failed to save WAV to SD";
        return ESP_FAIL;
    }

    const std::string metadata_json = SerializeMetadata(metadata);
    ESP_LOGI(kTag,
             "Writing metadata JSON: id=%s bytes=%u has_transcript=%d time_valid=%d",
             result.recording_id.c_str(),
             static_cast<unsigned>(metadata_json.size()),
             metadata.has_transcript ? 1 : 0,
             metadata.time_valid ? 1 : 0);
    result.metadata_saved = ReplaceMetadata(result.metadata_path, metadata_json);
    result.success = result.clip_saved && result.metadata_saved;
    result.status_message = result.success ? "Recording saved" : "Recording saved with metadata issue";
    if (!result.metadata_saved) {
        result.error_code = "metadata_write_failed";
        result.error_message = "Failed to save recording metadata";
        return ESP_FAIL;
    }

    ESP_LOGI(kTag,
             "Saved recording: id=%s tag=%s duration_ms=%lu path=%s",
             result.recording_id.c_str(),
             TagName(save->options.tag),
             static_cast<unsigned long>(metadata.duration_ms),
             result.recording_path.c_str());
    LogFileStat("WAV file", result.recording_path);
    LogFileStat("Metadata JSON", result.metadata_path);
    return ESP_OK;
}

struct SaveTranscriptContext {
    const char* recording_id = nullptr;
    const char* transcript = nullptr;
    SaveResult* result = nullptr;
};

esp_err_t SaveTranscriptOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* save = static_cast<SaveTranscriptContext*>(context);
    if (mount_point == nullptr || save == nullptr || save->recording_id == nullptr ||
        save->transcript == nullptr || save->result == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    SaveResult& result = *save->result;
    result.recording_id = save->recording_id;

    std::string base_path;
    if (!ResolveExistingBasePath(mount_point, save->recording_id, &base_path)) {
        result.error_code = "recording_not_found";
        result.error_message = "Saved recording was not found on SD";
        return ESP_ERR_NOT_FOUND;
    }

    result.recording_path = base_path + ".wav";
    result.transcript_path = base_path + ".txt";
    result.metadata_path = base_path + ".json";

    ESP_LOGI(kTag,
             "Saving transcript to SD: id=%s transcript_path=%s metadata_path=%s chars=%u",
             result.recording_id.c_str(),
             result.transcript_path.c_str(),
             result.metadata_path.c_str(),
             static_cast<unsigned>(std::strlen(save->transcript)));

    result.transcript_saved = WriteFileBytes(result.transcript_path,
                                             save->transcript,
                                             std::strlen(save->transcript));
    if (!result.transcript_saved) {
        result.error_code = "transcript_write_failed";
        result.error_message = "Failed to save transcript to SD";
        return ESP_FAIL;
    }

    ArchiveMetadata metadata = {};
    std::string metadata_json;
    if (ReadTextFile(result.metadata_path, &metadata_json) && ParseMetadata(metadata_json, &metadata)) {
        metadata.has_transcript = true;
        metadata.transcription = TranscriptionState::kDone;
        const std::string updated_json = SerializeMetadata(metadata);
        ESP_LOGI(kTag,
                 "Updating metadata JSON for transcript: id=%s bytes=%u",
                 result.recording_id.c_str(),
                 static_cast<unsigned>(updated_json.size()));
        result.metadata_saved = ReplaceMetadata(result.metadata_path, updated_json);
    } else {
        result.metadata_saved = false;
    }
    if (result.metadata_saved) {
        (void)unlink((base_path + kProgressSuffix).c_str());
    }

    result.success = result.transcript_saved;
    result.status_message = result.transcript_saved ? "Transcript ready" : "Transcript save failed";
    if (!result.metadata_saved) {
        result.error_code = "metadata_update_failed";
        result.error_message = "Transcript saved, but metadata update failed";
    }

    ESP_LOGI(kTag,
             "Saved transcript: id=%s transcript_path=%s metadata_saved=%d",
             result.recording_id.c_str(),
             result.transcript_path.c_str(),
             result.metadata_saved ? 1 : 0);
    LogFileStat("Transcript TXT", result.transcript_path);
    LogFileStat("Metadata JSON", result.metadata_path);
    if (result.metadata_saved) {
        ESP_LOGI(kTag,
                 "Transcript metadata update complete: id=%s has_transcript=1",
                 result.recording_id.c_str());
    } else {
        ESP_LOGW(kTag,
                 "Transcript metadata update incomplete: id=%s error=%s",
                 result.recording_id.c_str(),
                 result.error_code.empty() ? "<none>" : result.error_code.c_str());
    }
    return ESP_OK;
}

void NotifyHandler()
{
    EventHandler handler = nullptr;
    void* context = nullptr;
    Event event = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        handler = s_event_handler;
        context = s_event_context;
        event.snapshot = s_snapshot;
    }
    if (handler != nullptr) {
        handler(event, context);
    }
}

// Returns ESP_OK when the directory was counted fully (including the absent
// case), or an error when the SD failed mid-read so a transient failure isn't
// mistaken for an emptied archive.
esp_err_t ScanDirectoryInto(const std::string& directory, Snapshot* snapshot)
{
    errno = 0;
    DIR* dir = opendir(directory.c_str());
    if (dir == nullptr) {
        if (errno == ENOENT) {
            return ESP_OK;  // directory may not exist yet
        }
        ESP_LOGW(kTag, "opendir(%s) failed: errno=%d", directory.c_str(), errno);
        return ESP_FAIL;
    }

    esp_err_t status = ESP_OK;
    while (true) {
        errno = 0;
        struct dirent* entry = readdir(dir);
        if (entry == nullptr) {
            if (errno != 0) {
                ESP_LOGW(kTag, "readdir(%s) failed: errno=%d", directory.c_str(), errno);
                status = ESP_FAIL;
            }
            break;
        }

        const std::string name = entry->d_name;
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) {
            continue;
        }

        if (IsActiveStream(name.substr(0, name.size() - 5))) {
            continue;
        }

        std::string json;
        if (!ReadTextFile(JoinPath(directory, name), &json)) {
            ESP_LOGW(kTag, "Read failed for %s during scan", name.c_str());
            status = ESP_FAIL;
            break;
        }
        ArchiveMetadata metadata = {};
        if (!ParseMetadata(json, &metadata)) {
            continue;  // corrupt metadata; skip this entry
        }

        snapshot->recording_count++;
        if (metadata.follow_up) {
            snapshot->follow_up_recording_count++;
        }
        if (IsTodoRecordingTag(metadata.tag)) {
            snapshot->todo_recording_count++;
            if (metadata.completed) {
                snapshot->completed_todo_count++;
            } else {
                snapshot->incomplete_todo_count++;
            }
        } else {
            // Note + Idea both live under Notes.
            snapshot->notes_recording_count++;
        }
    }
    closedir(dir);
    return status;
}

struct ScanContext {
    Snapshot* snapshot = nullptr;
};

esp_err_t ScanArchiveOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* scan = static_cast<ScanContext*>(context);
    if (mount_point == nullptr || scan == nullptr || scan->snapshot == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    // Reset so a remount-and-retry inside RunWithMountedFilesystem can't double-count.
    *scan->snapshot = {};
    scan->snapshot->initialized = true;
    esp_err_t err = ScanDirectoryInto(JoinPath(mount_point, "recordings"), scan->snapshot);
    if (err == ESP_OK) {
        err = ScanDirectoryInto(JoinPath(mount_point, "todos"), scan->snapshot);
    }
    if (err == ESP_OK) {
        scan->snapshot->available = true;
    }
    return err;
}

struct MutateContext {
    const char* recording_id = nullptr;
    bool set_completed = false;
    bool completed = false;
    bool set_follow_up = false;
    bool follow_up = false;
    bool follow_up_completed = false;
    bool set_tag = false;
    RecordingTag tag = RecordingTag::kNote;
    bool set_transcription = false;
    TranscriptionState transcription = TranscriptionState::kNone;
    bool applied = false;
};

esp_err_t MutateMetadataOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* mutate = static_cast<MutateContext*>(context);
    if (mount_point == nullptr || mutate == nullptr || mutate->recording_id == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    std::string base_path;
    if (!ResolveExistingBasePath(mount_point, mutate->recording_id, &base_path)) {
        return ESP_ERR_NOT_FOUND;
    }

    const std::string metadata_path = base_path + ".json";
    std::string json;
    ArchiveMetadata metadata = {};
    if (!ReadTextFile(metadata_path, &json) || !ParseMetadata(json, &metadata)) {
        return ESP_FAIL;
    }

    if (mutate->set_completed) {
        metadata.completed = mutate->completed;
    }
    if (mutate->set_follow_up) {
        metadata.follow_up = mutate->follow_up;
        metadata.follow_up_completed = mutate->follow_up_completed;
    }
    if (mutate->set_tag) {
        metadata.tag = mutate->tag;
    }
    if (mutate->set_transcription) {
        metadata.transcription = mutate->transcription;
    }

    const std::string updated = SerializeMetadata(metadata);
    mutate->applied = ReplaceMetadata(metadata_path, updated);
    return mutate->applied ? ESP_OK : ESP_FAIL;
}

int64_t FileModifiedSeconds(const std::string& path)
{
    struct stat st = {};
    if (stat(path.c_str(), &st) != 0) {
        return 0;
    }
    return static_cast<int64_t>(st.st_mtime);
}

// Returns ESP_OK when the directory was read fully (including the legitimately
// absent case), or an error when the SD itself failed mid-read so callers can
// tell an empty archive apart from a failed scan.
esp_err_t ListEntriesInDirectory(const std::string& directory, std::vector<RecordingEntry>* entries)
{
    errno = 0;
    DIR* dir = opendir(directory.c_str());
    if (dir == nullptr) {
        if (errno == ENOENT) {
            return ESP_OK;  // directory may not exist yet
        }
        ESP_LOGW(kTag, "opendir(%s) failed: errno=%d", directory.c_str(), errno);
        return ESP_FAIL;
    }

    esp_err_t status = ESP_OK;
    while (true) {
        errno = 0;
        struct dirent* dir_entry = readdir(dir);
        if (dir_entry == nullptr) {
            // readdir returns nullptr for both end-of-stream and error; a nonzero
            // errno means the SD read failed partway through the listing.
            if (errno != 0) {
                ESP_LOGW(kTag, "readdir(%s) failed: errno=%d", directory.c_str(), errno);
                status = ESP_FAIL;
            }
            break;
        }

        const std::string name = dir_entry->d_name;
        if (name.size() < 6 || name.compare(name.size() - 5, 5, ".json") != 0) {
            continue;
        }

        if (IsActiveStream(name.substr(0, name.size() - 5))) {
            continue;
        }

        const std::string metadata_path = JoinPath(directory, name);
        std::string json;
        if (!ReadTextFile(metadata_path, &json)) {
            // readdir just enumerated this file, so a read failure is an SD error,
            // not a missing entry. Stop and report it so the caller can retry.
            ESP_LOGW(kTag, "Read failed for %s during listing", metadata_path.c_str());
            status = ESP_FAIL;
            break;
        }
        ArchiveMetadata metadata = {};
        if (!ParseMetadata(json, &metadata)) {
            continue;  // corrupt metadata; skip this entry
        }

        const std::string base_path = JoinPath(directory, name.substr(0, name.size() - 5));
        RecordingEntry entry = {};
        entry.recording_id =
            !metadata.recording_id.empty() ? metadata.recording_id : name.substr(0, name.size() - 5);
        entry.recording_path = base_path + ".wav";
        entry.transcript_path = base_path + ".txt";
        entry.metadata_path = metadata_path;
        entry.modified_unix_seconds = FileModifiedSeconds(metadata_path);
        entry.metadata = metadata;
        if (metadata.has_transcript) {
            std::string transcript;
            if (ReadTextFile(entry.transcript_path, &transcript)) {
                entry.transcript_text = std::move(transcript);
            }
        }
        entries->push_back(std::move(entry));
    }
    closedir(dir);
    return status;
}

struct ListEntriesContext {
    std::vector<RecordingEntry>* entries = nullptr;
};

esp_err_t ListEntriesOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* list = static_cast<ListEntriesContext*>(context);
    if (mount_point == nullptr || list == nullptr || list->entries == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    // Reset so a remount-and-retry inside RunWithMountedFilesystem can't append twice.
    list->entries->clear();
    esp_err_t err = ListEntriesInDirectory(JoinPath(mount_point, "recordings"), list->entries);
    if (err == ESP_OK) {
        err = ListEntriesInDirectory(JoinPath(mount_point, "todos"), list->entries);
    }
    return err;
}

// --- Streamed recordings ---------------------------------------------------

struct BeginStreamContext {
    SaveOptions options = {};
    uint32_t sample_rate_hz = 0;
    std::string recording_id = {};
    std::string recording_path = {};
};

esp_err_t BeginStreamOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* begin = static_cast<BeginStreamContext*>(context);
    const std::string directory = JoinPath(mount_point, ArchiveSubdirectory(begin->options.tag));
    if (!EnsureDirectoryExists(directory)) {
        return ESP_FAIL;
    }
    const std::string base_path = JoinPath(directory, begin->recording_id);
    begin->recording_path = base_path + ".wav";

    ArchiveMetadata metadata = {};
    metadata.recording_id = begin->recording_id;
    metadata.created_unix_seconds = static_cast<int64_t>(std::time(nullptr));
    metadata.created_local_date =
        FormatLocalDate(metadata.created_unix_seconds, &metadata.time_valid);
    metadata.transcription = begin->options.transcribe ? TranscriptionState::kPending
                                                       : TranscriptionState::kOff;
    metadata.tag = begin->options.tag;

    // Marker first: whatever exists after a power cut is then known to be unfinished.
    if (WriteFileBytes(base_path + kStreamMarkerSuffix, "", 0) &&
        ReplaceMetadata(base_path + ".json", SerializeMetadata(metadata)) &&
        wav_file::Create(begin->recording_path, begin->sample_rate_hz)) {
        return ESP_OK;
    }
    for (const char* suffix : {".wav", ".json", kTempSuffix, kStreamMarkerSuffix}) {
        (void)unlink((base_path + suffix).c_str());
    }
    return ESP_FAIL;
}

struct FinishStreamContext {
    const char* recording_id = nullptr;
    uint32_t duration_ms = 0;
    bool transcribe = true;
};

esp_err_t FinishStreamOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* finish = static_cast<FinishStreamContext*>(context);
    std::string base_path;
    if (!ResolveExistingBasePath(mount_point, finish->recording_id, &base_path)) {
        return ESP_ERR_NOT_FOUND;
    }
    std::string json;
    ArchiveMetadata metadata = {};
    if (!ReadTextFile(base_path + ".json", &json) || !ParseMetadata(json, &metadata)) {
        return ESP_FAIL;
    }
    metadata.duration_ms = finish->duration_ms;
    metadata.transcription =
        finish->transcribe ? TranscriptionState::kPending : TranscriptionState::kOff;
    if (!ReplaceMetadata(base_path + ".json", SerializeMetadata(metadata))) {
        return ESP_FAIL;
    }
    (void)unlink((base_path + kStreamMarkerSuffix).c_str());
    return ESP_OK;
}

bool HasSuffix(const std::string& name, const char* suffix)
{
    const size_t length = std::strlen(suffix);
    return name.size() > length && name.compare(name.size() - length, length, suffix) == 0;
}

// Brings one recording that was cut off back to a normal entry.
void RepairRecording(const std::string& base_path, const std::string& recording_id,
                     bool was_streaming)
{
    wav_file::Info info = {};
    const bool wav_ok = wav_file::Repair(base_path + ".wav",
                                         recording_service::SampleRateHz(), &info);
    if (was_streaming && (!wav_ok || info.sample_count == 0)) {
        struct stat st = {};
        if (wav_ok || stat((base_path + ".wav").c_str(), &st) != 0) {
            // Cut before any audio reached the card, so there is nothing to keep.
            for (const char* suffix : {".wav", ".json", kTempSuffix, kStreamMarkerSuffix}) {
                (void)unlink((base_path + suffix).c_str());
            }
        }
        return;
    }
    if (!wav_ok) {
        return;
    }

    ArchiveMetadata metadata = {};
    std::string json;
    const bool have_metadata =
        (ReadTextFile(base_path + ".json", &json) && ParseMetadata(json, &metadata)) ||
        (ReadTextFile(base_path + kTempSuffix, &json) && ParseMetadata(json, &metadata));
    if (!have_metadata) {
        // The details are gone. Leave transcription alone: we no longer know whether the user
        // wanted this audio sent anywhere.
        metadata = {};
        metadata.recording_id = recording_id;
        metadata.tag = was_streaming ? RecordingTag::kMeeting : RecordingTag::kNote;
        struct stat st = {};
        if (stat((base_path + ".wav").c_str(), &st) == 0) {
            metadata.created_unix_seconds = static_cast<int64_t>(st.st_mtime);
            metadata.created_local_date =
                FormatLocalDate(metadata.created_unix_seconds, &metadata.time_valid);
        }
    }
    metadata.duration_ms = info.duration_ms();
    if (ReplaceMetadata(base_path + ".json", SerializeMetadata(metadata))) {
        (void)unlink((base_path + kStreamMarkerSuffix).c_str());
        ESP_LOGW(kTag, "Recovered interrupted recording: id=%s duration_ms=%lu",
                 recording_id.c_str(), static_cast<unsigned long>(metadata.duration_ms));
    }
}

esp_err_t RepairArchiveOnMountedFilesystem(const char* mount_point, void*)
{
    for (const char* subdirectory : {"recordings", "todos"}) {
        const std::string directory = JoinPath(mount_point, subdirectory);
        DIR* dir = opendir(directory.c_str());
        if (dir == nullptr) {
            continue;
        }
        std::set<std::string> streaming;
        std::set<std::string> audio;
        std::set<std::string> details;
        while (const struct dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            // Only files this firmware names; anything else on the card is the user's.
            if (name.compare(0, 4, "rec_") != 0) {
                continue;
            }
            if (HasSuffix(name, kStreamMarkerSuffix)) {
                streaming.insert(name.substr(0, name.size() - 4));
            } else if (HasSuffix(name, ".wav")) {
                audio.insert(name.substr(0, name.size() - 4));
            } else if (HasSuffix(name, ".json")) {
                details.insert(name.substr(0, name.size() - 5));
            }
        }
        closedir(dir);

        for (const std::string& id : streaming) {
            if (!IsActiveStream(id)) {
                RepairRecording(JoinPath(directory, id), id, true);
            }
        }
        for (const std::string& id : audio) {
            if (streaming.count(id) == 0 && details.count(id) == 0 && !IsActiveStream(id)) {
                RepairRecording(JoinPath(directory, id), id, false);
            }
        }
    }
    return ESP_OK;
}

// --- Transcription queue ---------------------------------------------------

struct FindPendingContext {
    PendingTranscription* pending = nullptr;
};

esp_err_t FindPendingOnMountedFilesystem(const char* mount_point, void* context)
{
    PendingTranscription& pending = *static_cast<FindPendingContext*>(context)->pending;
    pending = {};
    int64_t oldest = 0;
    for (const char* subdirectory : {"recordings", "todos"}) {
        const std::string directory = JoinPath(mount_point, subdirectory);
        DIR* dir = opendir(directory.c_str());
        if (dir == nullptr) {
            continue;
        }
        while (const struct dirent* entry = readdir(dir)) {
            const std::string name = entry->d_name;
            if (!HasSuffix(name, ".json")) {
                continue;
            }
            const std::string id = name.substr(0, name.size() - 5);
            std::string json;
            ArchiveMetadata metadata = {};
            if (IsActiveStream(id) || !ReadTextFile(JoinPath(directory, name), &json) ||
                !ParseMetadata(json, &metadata) || metadata.has_transcript ||
                metadata.transcription != TranscriptionState::kPending) {
                continue;
            }
            if (pending.recording_id.empty() || metadata.created_unix_seconds < oldest) {
                oldest = metadata.created_unix_seconds;
                pending.recording_id = id;
                pending.recording_path = JoinPath(directory, id + ".wav");
            }
        }
        closedir(dir);
    }
    return ESP_OK;
}

struct ProgressContext {
    const char* recording_id = nullptr;
    TranscriptProgress progress = {};
};

// "<next sample> <text bytes>\n<text>". The length exposes a write that was cut short.
esp_err_t SaveProgressOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* save = static_cast<ProgressContext*>(context);
    std::string base_path;
    if (!ResolveExistingBasePath(mount_point, save->recording_id, &base_path)) {
        return ESP_ERR_NOT_FOUND;
    }
    const std::string content = std::to_string(save->progress.next_sample) + " " +
                                std::to_string(save->progress.text.size()) + "\n" +
                                save->progress.text;
    return WriteFileBytes(base_path + kProgressSuffix, content.data(), content.size()) ? ESP_OK
                                                                                       : ESP_FAIL;
}

esp_err_t LoadProgressOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* load = static_cast<ProgressContext*>(context);
    std::string base_path;
    std::string content;
    if (!ResolveExistingBasePath(mount_point, load->recording_id, &base_path) ||
        !ReadTextFile(base_path + kProgressSuffix, &content)) {
        return ESP_ERR_NOT_FOUND;
    }
    unsigned long next_sample = 0;
    unsigned long text_bytes = 0;
    const size_t newline = content.find('\n');
    if (newline == std::string::npos ||
        std::sscanf(content.c_str(), "%lu %lu", &next_sample, &text_bytes) != 2 ||
        content.size() - newline - 1 != text_bytes) {
        return ESP_ERR_NOT_FOUND;
    }
    load->progress.next_sample = static_cast<uint32_t>(next_sample);
    load->progress.text = content.substr(newline + 1);
    return ESP_OK;
}

struct DeleteContext {
    const char* recording_id = nullptr;
    bool deleted = false;
};

bool FileExists(const std::string& path)
{
    struct stat st = {};
    return stat(path.c_str(), &st) == 0;
}

// Soft-delete: recordings are never unlinked outright. Their sidecar files are moved into a
// mirrored "trash/<subdir>/" tree on the SD card, keeping the same id. This removes them from
// the app (the scan/list paths only look in recordings/ and todos/) while leaving the bytes
// recoverable on the card. Matches the reference firmware's behavior.
esp_err_t DeleteRecordingOnMountedFilesystem(const char* mount_point, void* context)
{
    auto* del = static_cast<DeleteContext*>(context);
    if (mount_point == nullptr || del == nullptr || del->recording_id == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }

    constexpr std::array<const char*, 3> kSuffixes = {".wav", ".json", ".txt"};

    // Find which archive subdir currently holds the recording. Anchor on ANY sidecar (not just the
    // .wav) so an idea whose audio file is missing/removed can still be deleted.
    const char* subdir = nullptr;
    std::string base_path;
    for (const char* candidate_subdir : {"recordings", "todos"}) {
        const std::string candidate =
            JoinPath(JoinPath(mount_point, candidate_subdir), del->recording_id);
        bool has_sidecar = false;
        for (const char* suffix : kSuffixes) {
            if (FileExists(candidate + suffix)) {
                has_sidecar = true;
                break;
            }
        }
        if (has_sidecar) {
            subdir = candidate_subdir;
            base_path = candidate;
            break;
        }
    }
    if (subdir == nullptr) {
        // Nothing to move: the recording is already gone from the live archive. Treat as a
        // successful (idempotent) delete so callers can safely drop it from their in-memory lists.
        del->deleted = true;
        return ESP_OK;
    }

    const std::string trash_root = JoinPath(mount_point, "trash");
    const std::string trash_dir = JoinPath(trash_root, subdir);
    if (!EnsureDirectoryExists(trash_root) || !EnsureDirectoryExists(trash_dir)) {
        return ESP_FAIL;
    }
    const std::string trash_base = JoinPath(trash_dir, del->recording_id);

    std::array<bool, kSuffixes.size()> source_exists = {};
    for (size_t index = 0; index < kSuffixes.size(); ++index) {
        source_exists[index] = FileExists(base_path + kSuffixes[index]);
        // Refuse to clobber a same-id file already in the trash rather than silently overwrite.
        if (source_exists[index] && FileExists(trash_base + kSuffixes[index])) {
            ESP_LOGW(kTag, "Trash target already exists: %s%s", trash_base.c_str(),
                     kSuffixes[index]);
            return ESP_FAIL;
        }
    }

    // Move each present sidecar; roll any completed moves back on failure so a recording can
    // never end up split across the live and trash directories.
    std::array<bool, kSuffixes.size()> moved = {};
    for (size_t index = 0; index < kSuffixes.size(); ++index) {
        if (!source_exists[index]) {
            continue;
        }
        const std::string src = base_path + kSuffixes[index];
        const std::string dst = trash_base + kSuffixes[index];
        errno = 0;
        if (std::rename(src.c_str(), dst.c_str()) != 0) {
            ESP_LOGW(kTag, "Move to trash failed: %s -> %s errno=%d (%s)", src.c_str(), dst.c_str(),
                     errno, std::strerror(errno));
            for (size_t rollback = 0; rollback < index; ++rollback) {
                if (moved[rollback]) {
                    (void)std::rename((trash_base + kSuffixes[rollback]).c_str(),
                                      (base_path + kSuffixes[rollback]).c_str());
                }
            }
            del->deleted = false;
            return ESP_FAIL;
        }
        moved[index] = true;
    }

    (void)unlink((base_path + kProgressSuffix).c_str());
    del->deleted = true;
    return ESP_OK;
}

bool SnapshotCountsEqual(const Snapshot& lhs, const Snapshot& rhs)
{
    return lhs.recording_count == rhs.recording_count &&
           lhs.notes_recording_count == rhs.notes_recording_count &&
           lhs.todo_recording_count == rhs.todo_recording_count &&
           lhs.follow_up_recording_count == rhs.follow_up_recording_count &&
           lhs.completed_todo_count == rhs.completed_todo_count &&
           lhs.incomplete_todo_count == rhs.incomplete_todo_count;
}

bool LoadSnapshotFromNvs(Snapshot* out)
{
    if (out == nullptr) {
        return false;
    }
    nvs_handle_t handle = 0;
    if (nvs_open(kSnapshotNvsNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return false;
    }
    PersistedCounts counts = {};
    size_t length = sizeof(counts);
    const esp_err_t err = nvs_get_blob(handle, kSnapshotNvsKey, &counts, &length);
    nvs_close(handle);
    if (err != ESP_OK || length != sizeof(counts) || counts.version != kSnapshotNvsVersion) {
        return false;
    }
    out->recording_count = counts.recording_count;
    out->notes_recording_count = counts.notes_recording_count;
    out->todo_recording_count = counts.todo_recording_count;
    out->follow_up_recording_count = counts.follow_up_recording_count;
    out->completed_todo_count = counts.completed_todo_count;
    out->incomplete_todo_count = counts.incomplete_todo_count;
    return true;
}

void SaveSnapshotToNvs(const Snapshot& snapshot)
{
    nvs_handle_t handle = 0;
    if (nvs_open(kSnapshotNvsNamespace, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }
    const PersistedCounts counts = {
        .version = kSnapshotNvsVersion,
        .recording_count = snapshot.recording_count,
        .notes_recording_count = snapshot.notes_recording_count,
        .todo_recording_count = snapshot.todo_recording_count,
        .follow_up_recording_count = snapshot.follow_up_recording_count,
        .completed_todo_count = snapshot.completed_todo_count,
        .incomplete_todo_count = snapshot.incomplete_todo_count,
    };
    if (nvs_set_blob(handle, kSnapshotNvsKey, &counts, sizeof(counts)) == ESP_OK) {
        nvs_commit(handle);
    }
    nvs_close(handle);
}

std::atomic<bool> s_persist_pending{false};

void PersistSnapshotJob()
{
    // Clear first: a change that lands during the write then queues another one.
    s_persist_pending.store(false, std::memory_order_release);
    Snapshot snapshot = {};
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        snapshot = s_snapshot;
    }
    SaveSnapshotToNvs(snapshot);
}

// NVS writes always go through the storage worker, because a scan can be triggered from a
// task with a PSRAM stack (saving a transcript), where touching flash would crash. The
// counts are only a boot-time cache, so losing one write is harmless.
void PersistSnapshotAsync()
{
    if (s_persist_pending.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    if (!storage_service::RunOnWorker(PersistSnapshotJob)) {
        s_persist_pending.store(false, std::memory_order_release);
        ESP_LOGW(kTag, "Archive counts not cached: storage worker unavailable");
    }
}

// Scan the SD archive and adopt the result. Persists to NVS and notifies subscribers only when
// the counts actually changed, unless force_notify is set (used after a known mutation).
bool ScanAndApply(bool force_notify)
{
    Snapshot scanned = {};
    scanned.initialized = true;
    ScanContext context = {.snapshot = &scanned};
    const esp_err_t err =
        storage_service::RunWithMountedFilesystem(ScanArchiveOnMountedFilesystem, &context);
    if (err != ESP_OK) {
        // A failed scan (e.g. transient SD read error) must not overwrite the
        // known-good counts with a partial/empty result.
        ESP_LOGW(kTag, "Archive scan failed: %s; keeping existing counts", esp_err_to_name(err));
        return false;
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        changed = !s_snapshot.initialized || !SnapshotCountsEqual(s_snapshot, scanned);
        s_snapshot = scanned;
    }
    if (changed) {
        PersistSnapshotAsync();
    }
    if (changed || force_notify) {
        NotifyHandler();
    }
    return err == ESP_OK;
}

void RefreshJob()
{
    (void)storage_service::RunWithMountedFilesystem(RepairArchiveOnMountedFilesystem, nullptr);
    (void)ScanAndApply(false);
    s_refresh_in_flight.store(false, std::memory_order_release);
}

}  // namespace

SaveResult SaveClip(const recording_service::RecordedClip& clip, const SaveOptions& options)
{
    SaveResult result = {};
    if (clip.empty()) {
        result.error_code = "empty_audio";
        result.error_message = "Recording clip was empty";
        return result;
    }

    SaveClipContext context = {};
    context.clip = &clip;
    context.options = options;
    context.result = &result;
    const esp_err_t err = storage_service::RunWithMountedFilesystem(SaveClipOnMountedFilesystem,
                                                                    &context);
    if (err != ESP_OK && result.error_code.empty()) {
        result.error_code = "storage_error";
        result.error_message = esp_err_to_name(err);
    }
    if (result.success) {
        (void)Refresh();  // recompute archive counts + notify subscribers
    }
    return result;
}

SaveResult SaveTranscript(const std::string& recording_id, const std::string& transcript)
{
    SaveResult result = {};
    if (recording_id.empty()) {
        result.error_code = "recording_id_missing";
        result.error_message = "Recording ID was missing";
        return result;
    }
    if (transcript.empty()) {
        result.error_code = "empty_transcript";
        result.error_message = "Transcript text was empty";
        return result;
    }

    SaveTranscriptContext context = {};
    context.recording_id = recording_id.c_str();
    context.transcript = transcript.c_str();
    context.result = &result;
    const esp_err_t err =
        storage_service::RunWithMountedFilesystem(SaveTranscriptOnMountedFilesystem, &context);
    if (err != ESP_OK && result.error_code.empty()) {
        result.error_code = "storage_error";
        result.error_message = esp_err_to_name(err);
    }
    if (result.transcript_saved) {
        // The recording now has a transcript (has_transcript flips true): recompute archive state
        // and notify subscribers so any open page swaps "audio only" for the transcript live.
        (void)Refresh();
    }
    return result;
}

std::vector<RecordingEntry> ListRecordings(esp_err_t* status)
{
    std::vector<RecordingEntry> entries;
    ListEntriesContext context = {.entries = &entries};
    const esp_err_t err =
        storage_service::RunWithMountedFilesystem(ListEntriesOnMountedFilesystem, &context);
    if (status != nullptr) {
        *status = err;
    }
    if (err != ESP_OK) {
        // Never hand back a partial listing as if it were the full archive.
        ESP_LOGW(kTag, "ListRecordings failed: %s", esp_err_to_name(err));
        entries.clear();
    }
    return entries;
}

bool DeleteRecording(const std::string& recording_id)
{
    if (recording_id.empty()) {
        return false;
    }
    DeleteContext context = {};
    context.recording_id = recording_id.c_str();
    (void)storage_service::RunWithMountedFilesystem(DeleteRecordingOnMountedFilesystem, &context);
    if (context.deleted) {
        (void)Refresh();  // recompute archive counts + notify subscribers
    }
    return context.deleted;
}

bool BeginStreamRecording(const SaveOptions& options, uint32_t sample_rate_hz,
                          std::string* recording_id, std::string* recording_path)
{
    if (recording_id == nullptr || recording_path == nullptr) {
        return false;
    }
    BeginStreamContext context = {};
    context.options = options;
    context.sample_rate_hz = sample_rate_hz;
    context.recording_id = GenerateRecordingId();
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (!s_active_stream_id.empty()) {
            return false;
        }
        s_active_stream_id = context.recording_id;
    }
    if (storage_service::RunWithMountedFilesystem(BeginStreamOnMountedFilesystem, &context) !=
        ESP_OK) {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_active_stream_id.clear();
        return false;
    }
    *recording_id = context.recording_id;
    *recording_path = context.recording_path;
    return true;
}

bool FinishStreamRecording(const std::string& recording_id, uint32_t duration_ms, bool transcribe)
{
    FinishStreamContext context = {
        .recording_id = recording_id.c_str(),
        .duration_ms = duration_ms,
        .transcribe = transcribe,
    };
    const esp_err_t err =
        storage_service::RunWithMountedFilesystem(FinishStreamOnMountedFilesystem, &context);
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        if (s_active_stream_id == recording_id) {
            s_active_stream_id.clear();
        }
    }
    if (err == ESP_OK) {
        (void)Refresh();
    }
    return err == ESP_OK;
}

bool SetTranscriptionState(const std::string& recording_id, TranscriptionState state)
{
    if (recording_id.empty()) {
        return false;
    }
    MutateContext context = {};
    context.recording_id = recording_id.c_str();
    context.set_transcription = true;
    context.transcription = state;
    (void)storage_service::RunWithMountedFilesystem(MutateMetadataOnMountedFilesystem, &context);
    if (context.applied) {
        NotifyHandler();  // No count changes, but an open page may show the state.
    }
    return context.applied;
}

esp_err_t FindPendingTranscription(PendingTranscription* pending)
{
    if (pending == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    FindPendingContext context = {.pending = pending};
    return storage_service::RunBackgroundIo(FindPendingOnMountedFilesystem, &context);
}

TranscriptProgress LoadTranscriptProgress(const std::string& recording_id)
{
    ProgressContext context = {.recording_id = recording_id.c_str()};
    return storage_service::RunBackgroundIo(LoadProgressOnMountedFilesystem, &context) == ESP_OK
               ? context.progress
               : TranscriptProgress{};
}

bool SaveTranscriptProgress(const std::string& recording_id, const TranscriptProgress& progress)
{
    ProgressContext context = {.recording_id = recording_id.c_str(), .progress = progress};
    return storage_service::RunBackgroundIo(SaveProgressOnMountedFilesystem, &context) == ESP_OK;
}

const char* TagName(RecordingTag tag)
{
    switch (tag) {
        case RecordingTag::kTask:
            return "task";
        case RecordingTag::kIdea:
            return "idea";
        case RecordingTag::kMeeting:
            return "meeting";
        case RecordingTag::kNote:
        default:
            return "note";
    }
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
    return s_snapshot;
}

bool Refresh()
{
    // Synchronous refresh (used right after a mutation): always notify so the UI can repaint.
    return ScanAndApply(true);
}

void ResetForFormat()
{
    // A format wipes every recording, so the archive is definitively empty. Reset the counts (and
    // the NVS cache) directly rather than scanning the freshly-formatted card, and always notify so
    // the dashboard drops its stale badges/progress immediately.
    Snapshot empty = {};
    empty.initialized = true;
    empty.available = true;
    {
        std::lock_guard<std::mutex> lock(s_mutex);
        s_snapshot = empty;
    }
    PersistSnapshotAsync();
    NotifyHandler();
}

void RefreshAsync()
{
    bool expected = false;
    if (!s_refresh_in_flight.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
        return;  // a reconcile scan is already running
    }
    if (!storage_service::RunOnWorker(RefreshJob)) {
        s_refresh_in_flight.store(false, std::memory_order_release);
        ESP_LOGW(kTag, "Failed to queue archive refresh");
    }
}

void Init()
{
    // Load the cached counts from NVS so the dashboard renders instantly at boot with no SD I/O.
    // The actual SD scan is deferred (RefreshAsync, kicked when the home screen is shown) and only
    // repaints if the counts changed. First boot (no cache) starts empty until that scan lands.
    Snapshot cached = {};
    cached.initialized = true;
    cached.available = LoadSnapshotFromNvs(&cached);
    std::lock_guard<std::mutex> lock(s_mutex);
    s_snapshot = cached;
}

bool MarkRecordingCompleted(const std::string& recording_id, bool completed)
{
    if (recording_id.empty()) {
        return false;
    }
    MutateContext context = {};
    context.recording_id = recording_id.c_str();
    context.set_completed = true;
    context.completed = completed;
    (void)storage_service::RunWithMountedFilesystem(MutateMetadataOnMountedFilesystem, &context);
    if (context.applied) {
        (void)Refresh();
    }
    return context.applied;
}

bool MarkRecordingFollowUp(const std::string& recording_id, bool follow_up,
                           bool follow_up_completed)
{
    if (recording_id.empty()) {
        return false;
    }
    MutateContext context = {};
    context.recording_id = recording_id.c_str();
    context.set_follow_up = true;
    context.follow_up = follow_up;
    context.follow_up_completed = follow_up_completed;
    (void)storage_service::RunWithMountedFilesystem(MutateMetadataOnMountedFilesystem, &context);
    if (context.applied) {
        (void)Refresh();
    }
    return context.applied;
}

bool UpdateRecordingTag(const std::string& recording_id, RecordingTag tag)
{
    if (recording_id.empty()) {
        return false;
    }
    MutateContext context = {};
    context.recording_id = recording_id.c_str();
    context.set_tag = true;
    context.tag = tag;
    (void)storage_service::RunWithMountedFilesystem(MutateMetadataOnMountedFilesystem, &context);
    if (context.applied) {
        // Re-aggregate so the tag move (e.g. Note -> Task) is reflected in the dashboard counts.
        (void)Refresh();
    }
    return context.applied;
}

}  // namespace recording_archive_service
