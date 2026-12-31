// Host tests for the meeting audio buffer and the home menu window. Run with tests/host/run.sh.
#include "epaper_ui/menu_container.h"
#include "sample_ring.h"

#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#define CHECK(condition)                                                        \
    do {                                                                        \
        if (!(condition)) {                                                     \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
            std::exit(1);                                                       \
        }                                                                       \
    } while (0)

int main()
{
    meeting_service::SampleRing ring;
    std::vector<int16_t> storage(1000);
    const int16_t* data = nullptr;

    CHECK(ring.Peek(&data) == 0);
    ring.Reset(storage.data(), storage.size());

    // Overflow drops only what does not fit, and keeps what was there.
    std::vector<int16_t> block(700);
    for (size_t i = 0; i < block.size(); ++i) block[i] = static_cast<int16_t>(i);
    CHECK(ring.Push(block.data(), block.size()) == 700);
    CHECK(ring.Push(block.data(), block.size()) == 300);
    CHECK(ring.Push(block.data(), 1) == 0);
    CHECK(ring.Peek(&data) == 1000 && data[699] == 699 && data[700] == 0);
    ring.Consume(1000);
    CHECK(ring.Peek(&data) == 0);

    // Capture and writer running at once: every sample arrives once, in order.
    ring.Reset(storage.data(), storage.size());
    constexpr int kTotal = 3000000;
    std::thread producer([&] {
        std::vector<int16_t> chunk(480);
        int sent = 0;
        while (sent < kTotal) {
            const int count = std::min<int>(480, kTotal - sent);
            for (int i = 0; i < count; ++i) chunk[i] = static_cast<int16_t>((sent + i) % 30011);
            int pushed = 0;
            while (pushed < count) {
                pushed += static_cast<int>(ring.Push(chunk.data() + pushed, count - pushed));
            }
            sent += count;
        }
    });
    int received = 0;
    while (received < kTotal) {
        const size_t count = ring.Peek(&data);
        for (size_t i = 0; i < count; ++i) {
            CHECK(data[i] == static_cast<int16_t>((received + static_cast<int>(i)) % 30011));
        }
        ring.Consume(count);
        received += static_cast<int>(count);
    }
    producer.join();
    CHECK(received == kTotal && ring.Peek(&data) == 0);

    // The focused item is always visible, and the window never runs past the list.
    for (int count = 0; count <= 20; ++count) {
        for (int rows = 1; rows <= 8; ++rows) {
            for (int anchor = 0; anchor < count; ++anchor) {
                const int start = epaper_ui::MenuWindowStart(anchor, count, rows);
                CHECK(start >= 0 && start <= anchor && anchor < start + rows);
                CHECK(count <= rows ? start == 0 : start + rows <= count);
            }
        }
    }
    std::puts("meeting buffer and menu window: ok");
}
