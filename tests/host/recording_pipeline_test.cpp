// Runs the real meeting, archive and transcription code against a folder standing in for the SD
// card and a fake Gemini. Each phase is its own process, so "crash" can die mid-recording and
// "recover" starts from nothing but the card, as after a power cut. FAT itself is not simulated.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

#include "background_worker.h"
#include "esp_timer.h"
#include "freertos/idf_additions.h"
#include "gemini_service.h"
#include "meeting_service.h"
#include "recording_archive_service.h"
#include "recording_service.h"
#include "storage_service.h"
#include "transcription_service.h"
#include "wav_file.h"

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::_Exit(1);                                                      \
        }                                                                       \
    } while (0)

namespace archive = recording_archive_service;
using archive::TranscriptionState;

// --- Stand-ins ---------------------------------------------------------------------------
namespace {
constexpr uint32_t kRate = 16000;
std::string s_card;
std::mutex s_card_mutex;
bool s_mounted = true;
bool s_card_dead = false;
std::deque<std::function<void()>> s_jobs;
void (*s_timer)(void*) = nullptr;
uint64_t s_timer_delay_us = 0;  // 0 when stopped
std::mutex s_stream_mutex;
recording_service::StreamSink s_sink = nullptr;
bool s_gemini_ready = true;
std::deque<gemini_service::TranscriptionResult> s_replies;  // Used before the default reply.
std::vector<uint32_t> s_sent_samples;
int64_t s_sent_sum = 0;
}  // namespace

struct HostTask {
    std::mutex mutex;
    std::condition_variable wake;
    uint32_t count = 0;
};
static thread_local HostTask* t_task = nullptr;
BaseType_t xTaskCreatePinnedToCoreWithCaps(void (*body)(void*), const char*, uint32_t, void* arg,
                                           UBaseType_t, TaskHandle_t* handle, int, int)
{
    auto* task = new HostTask;
    *handle = task;
    std::thread([=] { t_task = task; body(arg); }).detach();
    return pdPASS;
}
uint32_t ulTaskNotifyTake(BaseType_t, TickType_t ticks)
{
    std::unique_lock<std::mutex> lock(t_task->mutex);
    const auto ready = [] { return t_task->count > 0; };
    if (ticks == portMAX_DELAY) t_task->wake.wait(lock, ready);
    else t_task->wake.wait_for(lock, std::chrono::milliseconds(ticks), ready);
    return std::exchange(t_task->count, 0);
}
void xTaskNotifyGive(TaskHandle_t task)
{
    std::lock_guard<std::mutex> lock(task->mutex);
    ++task->count;
    task->wake.notify_one();
}
void vTaskDelay(TickType_t ticks) { std::this_thread::sleep_for(std::chrono::milliseconds(ticks)); }

int64_t esp_timer_get_time()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch()).count();
}
esp_err_t esp_timer_create(const esp_timer_create_args_t* args, esp_timer_handle_t* handle)
{
    s_timer = args->callback;
    *handle = reinterpret_cast<esp_timer_handle_t>(&s_timer);
    return ESP_OK;
}
esp_err_t esp_timer_start_once(esp_timer_handle_t, uint64_t us) { s_timer_delay_us = us; return ESP_OK; }
esp_err_t esp_timer_stop(esp_timer_handle_t) { s_timer_delay_us = 0; return ESP_OK; }

namespace background_worker {
bool Post(const char*, std::function<void()> job) { s_jobs.push_back(std::move(job)); return true; }
}
namespace storage_service {
esp_err_t RunWithMountedFilesystem(MountedFilesystemHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_card_mutex);
    if (s_card_dead) return ESP_FAIL;
    s_mounted = true;
    return handler(s_card.c_str(), context);
}
esp_err_t RunBackgroundIo(MountedFilesystemHandler handler, void* context)
{
    std::lock_guard<std::mutex> lock(s_card_mutex);
    return s_mounted && !s_card_dead ? handler(s_card.c_str(), context) : ESP_ERR_INVALID_STATE;
}
void SetRecordingToCard(bool) {}
bool RunOnWorker(void (*job)()) { job(); return true; }
bool IsMounted() { return s_mounted; }
Snapshot GetSnapshot() { Snapshot s = {}; s.mode = Mode::kAppMounted; return s; }
}
namespace recording_service {
// Clips from quick memos are not part of this test.
uint32_t RecordedClip::duration_ms() const { return 0; }
void RecordedClip::ForEachChunk(const std::function<void(const int16_t*, size_t)>&) const {}
uint32_t SampleRateHz() { return kRate; }
UiState GetUiState()
{
    std::lock_guard<std::mutex> lock(s_stream_mutex);
    UiState state = {};
    state.streaming = s_sink != nullptr;
    return state;
}
esp_err_t StartStream(StreamSink sink, void*)
{
    std::lock_guard<std::mutex> lock(s_stream_mutex);
    s_sink = sink;
    return ESP_OK;
}
void StopStream() { std::lock_guard<std::mutex> lock(s_stream_mutex); s_sink = nullptr; }
}
namespace gemini_service {
Snapshot GetSnapshot() { Snapshot s = {}; s.runtime.ready = s_gemini_ready; return s; }
TranscriptionResult Transcribe(const AudioSource& audio)
{
    std::vector<int16_t> chunk(4096);
    int64_t sum = 0;
    for (uint32_t at = 0; at < audio.sample_count;) {
        const size_t n = audio.read(at, chunk.data(), std::min<size_t>(4096, audio.sample_count - at));
        CHECK(n > 0);
        for (size_t i = 0; i < n; ++i) sum += chunk[i];
        at += static_cast<uint32_t>(n);
    }
    if (!s_replies.empty()) {
        const TranscriptionResult reply = s_replies.front();
        s_replies.pop_front();
        if (!reply.success && reply.error_code != "empty_transcript") return reply;
        s_sent_samples.push_back(audio.sample_count);
        s_sent_sum += sum;
        return reply;
    }
    s_sent_samples.push_back(audio.sample_count);
    s_sent_sum += sum;
    TranscriptionResult ok = {};
    ok.success = true;
    ok.http_status = 200;
    ok.transcript = "part" + std::to_string(s_sent_samples.size());
    return ok;
}
}

// --- Helpers -----------------------------------------------------------------------------
namespace {
int16_t SampleAt(uint32_t i) { return static_cast<int16_t>((i * 7) % 20011 - 10005); }

void Feed(uint32_t first, uint32_t count)
{
    std::vector<int16_t> chunk(480);
    for (uint32_t done = 0; done < count; done += 480) {
        for (uint32_t i = 0; i < 480; ++i) chunk[i] = SampleAt(first + done + i);
        std::lock_guard<std::mutex> lock(s_stream_mutex);
        CHECK(s_sink != nullptr);
        s_sink(chunk.data(), chunk.size(), nullptr);
    }
}
template <typename Ready>
void WaitFor(Ready ready)
{
    for (int i = 0; i < 5000; ++i) {
        if (ready()) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(!"timed out");
}
void StartMeeting()
{
    meeting_service::Start();
    WaitFor([] { return meeting_service::GetSnapshot().state == meeting_service::State::kRecording; });
}
void RunJobs(int limit = 1000)
{
    while (!s_jobs.empty() && limit-- > 0) {
        auto job = std::move(s_jobs.front());
        s_jobs.pop_front();
        job();
    }
    CHECK(limit > 0);
}
archive::RecordingEntry Only()
{
    const auto entries = archive::ListRecordings();
    CHECK(entries.size() == 1);
    return entries[0];
}
gemini_service::TranscriptionResult Error(int http, const char* code)
{
    gemini_service::TranscriptionResult r = {};
    r.http_status = http;
    r.error_code = code;
    return r;
}
uint32_t OnCard()
{
    for (const auto& file : std::filesystem::recursive_directory_iterator(s_card)) {
        wav_file::Info info;
        if (file.path().extension() == ".wav" && wav_file::ReadInfo(file.path(), &info)) return info.sample_count;
    }
    return 0;
}
void CheckAudio(const std::string& path, uint32_t count)
{
    std::vector<int16_t> audio(count);
    CHECK(wav_file::ReadSamples(path, 0, audio.data(), count) == count);
    for (uint32_t i = 0; i < count; ++i) CHECK(audio[i] == SampleAt(i));
}
void Online() { transcription_service::SetNetworkConnected(true); }

// --- Phases ------------------------------------------------------------------------------
void Crash()
{
    StartMeeting();
    uint32_t fed = 0;
    // About 11 minutes, so recovery also has to split it. Paced so the writer keeps up.
    while (fed < 660 * kRate) {
        Feed(fed, 48000);
        fed += 48000;
        WaitFor([&] { return OnCard() + 100000 > fed; });
    }
    WaitFor([&] { return OnCard() >= fed; });
    CHECK(archive::ListRecordings().empty());  // Hidden until it is finished.
    std::_Exit(0);                             // Power cut.
}

void Recover()
{
    CHECK(archive::ListRecordings().size() == 1);
    CHECK(Only().metadata.duration_ms == 0);
    archive::RefreshAsync();
    archive::RecordingEntry entry = Only();
    CHECK(entry.metadata.duration_ms == 660000);
    CHECK(entry.metadata.tag == archive::RecordingTag::kMeeting);
    CHECK(entry.metadata.transcription == TranscriptionState::kPending);
    CheckAudio(entry.recording_path, 660 * kRate);

    // Nothing is sent without Wi-Fi, or while Gemini is not ready.
    transcription_service::Kick();
    CHECK(s_jobs.empty());
    s_gemini_ready = false;
    Online();
    CHECK(s_jobs.empty());
    s_gemini_ready = true;

    // First part works, then the connection drops: the part is kept and a retry is planned.
    gemini_service::TranscriptionResult first = {};
    first.success = true;
    first.transcript = "opening";
    s_replies = {first, Error(0, "transport_error")};
    transcription_service::Kick();
    RunJobs();
    CHECK(s_timer_delay_us > 0 && !transcription_service::IsActive());
    CHECK(!Only().metadata.has_transcript);
    std::_Exit(0);  // Power cut again, part-way through transcription.
}

void Resume()
{
    Online();
    RunJobs();
    archive::RecordingEntry entry = Only();
    CHECK(entry.metadata.has_transcript);
    CHECK(entry.metadata.transcription == TranscriptionState::kDone);
    // "opening" survived the restart and was not sent again.
    CHECK(entry.transcript_text == "opening\n\npart1\n\npart2");
    CHECK(s_sent_samples.size() == 2);
    CHECK(s_sent_samples[0] + s_sent_samples[1] < 400 * kRate);
    s_sent_samples.clear();
    transcription_service::Kick();
    RunJobs();
    CHECK(s_sent_samples.empty() && !transcription_service::IsActive());
}

void Normal()
{
    // Transcription turned off part-way through is respected, and Request turns it back on.
    StartMeeting();
    Feed(0, 96000);
    meeting_service::SetTranscribe(false);
    meeting_service::Stop();
    WaitFor([] { return !meeting_service::IsActive(); });
    meeting_service::Snapshot meeting = meeting_service::GetSnapshot();
    CHECK(meeting.saved && meeting.lost_ms == 0 && meeting.elapsed_ms == 6000);
    archive::RecordingEntry entry = Only();
    CheckAudio(entry.recording_path, 96000);
    CHECK(entry.metadata.transcription == TranscriptionState::kOff);
    Online();
    RunJobs();
    CHECK(s_sent_samples.empty());

    // A refused request is retried a few times and then dropped, without blocking the queue.
    s_replies = {Error(400, "INVALID_ARGUMENT"), Error(400, "INVALID_ARGUMENT"), Error(400, "INVALID_ARGUMENT")};
    CHECK(transcription_service::Request(entry.recording_id));
    for (int i = 0; i < 3; ++i) {
        RunJobs();
        if (i < 2) { CHECK(s_timer_delay_us > 0); s_timer(nullptr); }
    }
    CHECK(Only().metadata.transcription == TranscriptionState::kFailed && !transcription_service::IsActive());

    // Quota errors never drop it, however long they last.
    CHECK(transcription_service::Request(entry.recording_id));
    for (int i = 0; i < 12; ++i) s_replies.push_back(Error(429, "RESOURCE_EXHAUSTED"));
    for (int i = 0; i < 12; ++i) {
        RunJobs();
        CHECK(s_timer_delay_us > 0 && s_timer_delay_us <= 30ULL * 60 * 1000000);
        s_timer(nullptr);
    }
    RunJobs();
    CHECK(Only().transcript_text == "part1");
    CHECK(archive::DeleteRecording(entry.recording_id) && archive::ListRecordings().empty());

    // Uploads wait for a meeting to end.
    StartMeeting();
    transcription_service::Kick();
    CHECK(s_jobs.empty());

    // The card drops out for a moment: the meeting recovers by itself and loses nothing.
    Feed(0, 48000);
    WaitFor([] { return OnCard() >= 48000; });
    { std::lock_guard<std::mutex> lock(s_card_mutex); s_mounted = false; }
    Feed(48000, 48000);
    WaitFor([] { std::lock_guard<std::mutex> lock(s_card_mutex); return s_mounted; });
    meeting_service::Stop();
    WaitFor([] { return !meeting_service::IsActive(); });
    meeting = meeting_service::GetSnapshot();
    CHECK(meeting.saved && meeting.error == meeting_service::Error::kNone);
    CheckAudio(Only().recording_path, 96000);
    CHECK(archive::DeleteRecording(Only().recording_id));

    // The card fails for good: the meeting ends with an error instead of pretending to record.
    StartMeeting();
    Feed(0, 48000);
    WaitFor([] { return OnCard() >= 48000; });
    { std::lock_guard<std::mutex> lock(s_card_mutex); s_card_dead = true; }
    Feed(48000, 48000);
    WaitFor([] { return !meeting_service::IsActive(); });
    meeting = meeting_service::GetSnapshot();
    CHECK(!meeting.saved && meeting.error == meeting_service::Error::kCardStopped);
    { std::lock_guard<std::mutex> lock(s_card_mutex); s_card_dead = false; }
    archive::RefreshAsync();
    CheckAudio(Only().recording_path, 48000);
}
}  // namespace

int main(int, char** argv)
{
    const std::string phase = argv[1];
    s_card = argv[2];
    std::filesystem::create_directories(s_card);
    archive::Init();
    CHECK(transcription_service::Init() == ESP_OK && meeting_service::Init() == ESP_OK);
    if (phase == "crash") Crash();
    else if (phase == "recover") Recover();
    else if (phase == "resume") Resume();
    else Normal();
    std::printf("recording pipeline (%s): ok\n", phase.c_str());
    std::fflush(stdout);
    std::_Exit(0);
}
