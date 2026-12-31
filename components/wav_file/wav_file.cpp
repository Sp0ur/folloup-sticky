#include "wav_file.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

#include <unistd.h>

namespace wav_file {
namespace {

constexpr size_t kSampleBytes = sizeof(int16_t);
constexpr size_t kQuietWindowSamples = 3200;  // 200 ms at 16 kHz
constexpr uint32_t kMaxDataBytes = std::numeric_limits<uint32_t>::max() - 64U;

class File {
public:
    File(const std::string& path, const char* mode) : file_(std::fopen(path.c_str(), mode)) {}
    ~File() { (void)Close(); }
    File(const File&) = delete;
    File& operator=(const File&) = delete;

    FILE* get() const { return file_; }
    explicit operator bool() const { return file_ != nullptr; }

    bool Sync() { return std::fflush(file_) == 0 && fsync(fileno(file_)) == 0; }

    bool Close()
    {
        if (file_ == nullptr) {
            return true;
        }
        const bool ok = std::fclose(file_) == 0;
        file_ = nullptr;
        return ok;
    }

private:
    FILE* file_ = nullptr;
};

void PutLe32(uint8_t* out, uint32_t value)
{
    for (int index = 0; index < 4; ++index) {
        out[index] = static_cast<uint8_t>((value >> (8 * index)) & 0xFF);
    }
}

uint32_t GetLe32(const uint8_t* in)
{
    return static_cast<uint32_t>(in[0]) | (static_cast<uint32_t>(in[1]) << 8) |
           (static_cast<uint32_t>(in[2]) << 16) | (static_cast<uint32_t>(in[3]) << 24);
}

bool SeekToSample(FILE* file, uint32_t sample)
{
    const uint64_t offset = kHeaderBytes + static_cast<uint64_t>(sample) * kSampleBytes;
    if (offset > static_cast<uint64_t>(std::numeric_limits<long>::max())) {
        return false;
    }
    return std::fseek(file, static_cast<long>(offset), SEEK_SET) == 0;
}

// Samples present after the header, whatever the header claims.
bool SamplesInFile(FILE* file, uint32_t* samples)
{
    if (std::fseek(file, 0, SEEK_END) != 0) {
        return false;
    }
    const long size = std::ftell(file);
    if (size < 0) {
        return false;
    }
    const size_t bytes = static_cast<size_t>(size);
    *samples = bytes > kHeaderBytes ? static_cast<uint32_t>((bytes - kHeaderBytes) / kSampleBytes)
                                    : 0U;
    return true;
}

bool ReadHeader(FILE* file, uint32_t* sample_rate_hz, uint32_t* sample_count)
{
    std::array<uint8_t, kHeaderBytes> header = {};
    if (std::fseek(file, 0, SEEK_SET) != 0 ||
        std::fread(header.data(), 1, header.size(), file) != header.size() ||
        std::memcmp(header.data(), "RIFF", 4) != 0 ||
        std::memcmp(header.data() + 8, "WAVE", 4) != 0) {
        return false;
    }
    *sample_rate_hz = GetLe32(header.data() + 24);
    *sample_count = GetLe32(header.data() + 40) / kSampleBytes;
    return *sample_rate_hz != 0;
}

bool WriteHeader(FILE* file, uint32_t sample_count, uint32_t sample_rate_hz)
{
    const auto header = BuildHeader(sample_count, sample_rate_hz);
    return std::fseek(file, 0, SEEK_SET) == 0 &&
           std::fwrite(header.data(), 1, header.size(), file) == header.size();
}

}  // namespace

std::array<uint8_t, kHeaderBytes> BuildHeader(size_t sample_count, uint32_t sample_rate_hz)
{
    const uint32_t data_bytes = static_cast<uint32_t>(sample_count * kSampleBytes);
    std::array<uint8_t, kHeaderBytes> header = {};
    std::memcpy(header.data(), "RIFF", 4);
    PutLe32(header.data() + 4, 36U + data_bytes);
    std::memcpy(header.data() + 8, "WAVEfmt ", 8);
    PutLe32(header.data() + 16, 16U);
    header[20] = 1;  // PCM
    header[22] = 1;  // mono
    PutLe32(header.data() + 24, sample_rate_hz);
    PutLe32(header.data() + 28, sample_rate_hz * kSampleBytes);
    header[32] = kSampleBytes;
    header[34] = 16;  // bits per sample
    std::memcpy(header.data() + 36, "data", 4);
    PutLe32(header.data() + 40, data_bytes);
    return header;
}

uint32_t Info::duration_ms() const
{
    return sample_rate_hz == 0
               ? 0
               : static_cast<uint32_t>((static_cast<uint64_t>(sample_count) * 1000U) /
                                       sample_rate_hz);
}

bool Create(const std::string& path, uint32_t sample_rate_hz)
{
    File file(path, "wb");
    if (!file) {
        return false;
    }
    const bool ok = WriteHeader(file.get(), 0, sample_rate_hz) && file.Sync();
    return file.Close() && ok;
}

bool Append(const std::string& path, uint32_t sample_rate_hz, uint32_t existing_samples,
            const int16_t* samples, size_t sample_count)
{
    if (samples == nullptr || sample_count == 0) {
        return sample_count == 0;
    }
    const uint64_t total = static_cast<uint64_t>(existing_samples) + sample_count;
    if (total * kSampleBytes > kMaxDataBytes) {
        return false;
    }

    File file(path, "r+b");
    if (!file) {
        return false;
    }
    if (!SeekToSample(file.get(), existing_samples) ||
        std::fwrite(samples, kSampleBytes, sample_count, file.get()) != sample_count ||
        !file.Sync()) {
        return false;
    }
    const bool ok =
        WriteHeader(file.get(), static_cast<uint32_t>(total), sample_rate_hz) && file.Sync();
    return file.Close() && ok;
}

bool ReadInfo(const std::string& path, Info* info)
{
    File file(path, "rb");
    uint32_t in_file = 0;
    Info found = {};
    if (!file || !SamplesInFile(file.get(), &in_file) ||
        !ReadHeader(file.get(), &found.sample_rate_hz, &found.sample_count)) {
        return false;
    }
    found.sample_count = std::min(found.sample_count, in_file);
    *info = found;
    return true;
}

bool Repair(const std::string& path, uint32_t fallback_sample_rate_hz, Info* info)
{
    File file(path, "r+b");
    Info found = {};
    if (!file || !SamplesInFile(file.get(), &found.sample_count)) {
        return false;
    }
    uint32_t header_samples = 0;
    const bool header_ok = ReadHeader(file.get(), &found.sample_rate_hz, &header_samples);
    if (!header_ok) {
        found.sample_rate_hz = fallback_sample_rate_hz;
    }
    if (!header_ok || header_samples != found.sample_count) {
        if (!WriteHeader(file.get(), found.sample_count, found.sample_rate_hz) || !file.Sync()) {
            return false;
        }
    }
    if (!file.Close()) {
        return false;
    }
    if (info != nullptr) {
        *info = found;
    }
    return true;
}

size_t ReadSamples(const std::string& path, uint32_t first_sample, int16_t* out,
                   size_t max_samples)
{
    File file(path, "rb");
    if (!file || out == nullptr || !SeekToSample(file.get(), first_sample)) {
        return 0;
    }
    return std::fread(out, kSampleBytes, max_samples, file.get());
}

uint32_t ChooseSegmentEnd(const SampleReader& read, uint32_t start, uint32_t total_samples,
                          uint32_t max_samples, uint32_t slack_samples, uint32_t search_samples)
{
    if (start >= total_samples || max_samples == 0) {
        return start;
    }
    const uint32_t remaining = total_samples - start;
    if (remaining <= max_samples || remaining - max_samples <= slack_samples) {
        return total_samples;
    }

    const uint32_t limit = start + max_samples;
    const uint32_t search = std::min(search_samples, max_samples / 2);
    std::vector<int16_t> window(kQuietWindowSamples);
    uint64_t quietest = std::numeric_limits<uint64_t>::max();
    uint32_t best = limit;
    for (uint32_t at = limit - search; at + kQuietWindowSamples <= limit;
         at += kQuietWindowSamples) {
        size_t filled = 0;
        while (filled < window.size()) {
            const size_t count = read(at + static_cast<uint32_t>(filled), window.data() + filled,
                                      window.size() - filled);
            if (count == 0) {
                return start;
            }
            filled += count;
        }
        uint64_t level = 0;
        for (const int16_t sample : window) {
            level += static_cast<uint64_t>(std::abs(static_cast<int>(sample)));
        }
        // `<=` prefers the later of equally quiet moments, which keeps segments long.
        if (level <= quietest) {
            quietest = level;
            best = at + kQuietWindowSamples / 2;
        }
    }
    return best;
}

}  // namespace wav_file
