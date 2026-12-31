// Host tests for components/wav_file. Run with tests/host/run.sh.
#include "wav_file.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::exit(1);                                                       \
        }                                                                       \
    } while (0)

namespace {
constexpr uint32_t kRate = 16000;

std::vector<char> ReadAll(const std::string& path)
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}
void WriteAll(const std::string& path, const std::vector<char>& bytes)
{
    std::ofstream(path, std::ios::binary).write(bytes.data(), static_cast<long>(bytes.size()));
}
std::vector<int16_t> Ramp(size_t first, size_t count)
{
    std::vector<int16_t> out(count);
    for (size_t i = 0; i < count; ++i) out[i] = static_cast<int16_t>((first + i) % 30000);
    return out;
}
}  // namespace

int main(int, char** argv)
{
    const std::string path = std::string(argv[1]) + "/meeting.wav";
    const std::string cut = std::string(argv[1]) + "/cut.wav";
    wav_file::Info info;

    CHECK(wav_file::Create(path, kRate));
    CHECK(wav_file::ReadInfo(path, &info) && info.sample_count == 0 && info.sample_rate_hz == kRate);

    constexpr size_t kBlock = 1000;
    for (uint32_t n = 0; n < 3; ++n) {
        const auto block = Ramp(n * kBlock, kBlock);
        CHECK(wav_file::Append(path, kRate, n * kBlock, block.data(), block.size()));
    }
    CHECK(wav_file::ReadInfo(path, &info) && info.sample_count == 3 * kBlock);

    // Power cut at every byte of the fourth block: its data may be partly there, but the header
    // still describes three. The file must stay valid as it is, and repair must recover the rest.
    const std::vector<char> before = ReadAll(path);
    const auto extra = Ramp(3 * kBlock, kBlock);
    for (size_t bytes = 0; bytes <= kBlock * 2; ++bytes) {
        std::vector<char> torn = before;
        const char* raw = reinterpret_cast<const char*>(extra.data());
        torn.insert(torn.end(), raw, raw + bytes);
        WriteAll(cut, torn);
        CHECK(wav_file::ReadInfo(cut, &info) && info.sample_count == 3 * kBlock);
        CHECK(wav_file::Repair(cut, kRate, &info));
        CHECK(info.sample_count == 3 * kBlock + bytes / 2);
        CHECK(wav_file::ReadInfo(cut, &info) && info.sample_count == 3 * kBlock + bytes / 2);
        std::vector<int16_t> back(info.sample_count);
        CHECK(wav_file::ReadSamples(cut, 0, back.data(), back.size()) == back.size());
        CHECK(back == Ramp(0, back.size()));
    }

    // A header lost altogether is rebuilt; a header claiming too much is clamped, then fixed.
    std::vector<char> bad = before;
    std::memset(bad.data(), 0, wav_file::kHeaderBytes);
    WriteAll(cut, bad);
    CHECK(!wav_file::ReadInfo(cut, &info));
    CHECK(wav_file::Repair(cut, kRate, &info) && info.sample_count == 3 * kBlock);
    bad = before;
    bad.resize(wav_file::kHeaderBytes + 500);
    WriteAll(cut, bad);
    CHECK(wav_file::ReadInfo(cut, &info) && info.sample_count == 250);
    WriteAll(cut, {});
    CHECK(wav_file::Repair(cut, kRate, &info) && info.sample_count == 0);

    // Retrying the same block after a failed attempt must not duplicate audio.
    CHECK(wav_file::Append(path, kRate, 2 * kBlock, Ramp(2 * kBlock, kBlock).data(), kBlock));
    CHECK(wav_file::ReadInfo(path, &info) && info.sample_count == 3 * kBlock);
    CHECK(!wav_file::Append(cut + ".missing", kRate, 0, extra.data(), extra.size()));

    // Splitting: loud audio with one silence at 290 s; a 5-minute limit must cut inside it.
    const uint32_t total = 700 * kRate;
    const auto read = [&](uint32_t first, int16_t* out, size_t count) -> size_t {
        for (size_t i = 0; i < count; ++i) {
            const uint32_t at = first + static_cast<uint32_t>(i);
            out[i] = at >= 290 * kRate && at < 291 * kRate ? 0 : (at % 2 ? 8000 : -8000);
        }
        return count;
    };
    const auto next = [&](uint32_t start) {
        return wav_file::ChooseSegmentEnd(read, start, total, 300 * kRate, 30 * kRate, 15 * kRate);
    };
    const uint32_t first_end = next(0);
    CHECK(first_end > 290 * kRate && first_end < 291 * kRate);
    // Every sample is covered exactly once, in bounded segments.
    uint32_t at = 0;
    int segments = 0;
    while (at < total) {
        const uint32_t end = next(at);
        CHECK(end > at && end - at <= 330 * kRate);
        at = end;
        ++segments;
    }
    CHECK(at == total && segments == 3);
    CHECK(wav_file::ChooseSegmentEnd(read, 0, 320 * kRate, 300 * kRate, 30 * kRate, 15 * kRate) ==
          320 * kRate);
    CHECK(wav_file::ChooseSegmentEnd([](uint32_t, int16_t*, size_t) { return size_t{0}; }, 0, total,
                                     300 * kRate, 30 * kRate, 15 * kRate) == 0);
    std::puts("wav_file: ok");
}
