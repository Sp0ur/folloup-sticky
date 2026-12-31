#ifndef WAV_FILE_H_
#define WAV_FILE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>

// 16-bit mono WAV files that stay playable if power is lost while they are being written.
// Plain stdio with no ESP-IDF dependency, so tests/host can exercise it on a computer.
namespace wav_file {

inline constexpr size_t kHeaderBytes = 44;

std::array<uint8_t, kHeaderBytes> BuildHeader(size_t sample_count, uint32_t sample_rate_hz);

struct Info {
    uint32_t sample_rate_hz = 0;
    uint32_t sample_count = 0;
    uint32_t duration_ms() const;
};

// Creates an empty, valid WAV, replacing any existing file.
bool Create(const std::string& path, uint32_t sample_rate_hz);

// Writes samples after the first `existing_samples` and syncs them to the card before the
// header is updated to include them. A cut at any point therefore leaves a header that
// describes audio which is really there. The file is opened and closed per call, so no handle
// goes stale if the card is remounted in between. Retrying after a failure is safe.
bool Append(const std::string& path, uint32_t sample_rate_hz, uint32_t existing_samples,
            const int16_t* samples, size_t sample_count);

// Reads the header, trusting the file size over the header when they disagree.
bool ReadInfo(const std::string& path, Info* info);

// Rewrites the header from the file size, recovering audio that was written but not yet
// counted. `fallback_sample_rate_hz` is used when the header itself is unreadable.
bool Repair(const std::string& path, uint32_t fallback_sample_rate_hz, Info* info);

// Reads up to `max_samples` starting at `first_sample`. Returns the count, 0 on error or end.
size_t ReadSamples(const std::string& path, uint32_t first_sample, int16_t* out,
                   size_t max_samples);

using SampleReader = std::function<size_t(uint32_t first_sample, int16_t* out, size_t max_samples)>;

// Picks where a segment starting at `start` should end. Audio that fits in `max_samples` plus
// `slack_samples` is taken whole; otherwise the cut lands in the quietest moment of the last
// `search_samples` before the limit, so words are not split. Returns `start` on a read error.
uint32_t ChooseSegmentEnd(const SampleReader& read, uint32_t start, uint32_t total_samples,
                          uint32_t max_samples, uint32_t slack_samples, uint32_t search_samples);

}  // namespace wav_file

#endif  // WAV_FILE_H_
