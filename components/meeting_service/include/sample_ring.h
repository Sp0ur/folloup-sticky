#ifndef MEETING_SERVICE_SAMPLE_RING_H_
#define MEETING_SERVICE_SAMPLE_RING_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>

namespace meeting_service {

// Carries audio from the capture task to the slower SD writer over memory the caller owns.
// One producer, one consumer. The lock covers only the counters: the span Peek returns is
// not touched by Push until Consume releases it.
class SampleRing {
public:
    void Reset(int16_t* storage, size_t capacity)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        storage_ = storage;
        capacity_ = capacity;
        read_ = 0;
        size_ = 0;
    }

    // Returns how many samples were stored; the rest did not fit and are lost.
    size_t Push(const int16_t* samples, size_t count)
    {
        size_t write = 0;
        size_t stored = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stored = std::min(count, capacity_ - size_);
            write = capacity_ == 0 ? 0 : (read_ + size_) % capacity_;
        }
        const size_t first = std::min(stored, capacity_ - write);
        std::copy_n(samples, first, storage_ + write);
        std::copy_n(samples + first, stored - first, storage_);
        std::lock_guard<std::mutex> lock(mutex_);
        size_ += stored;
        return stored;
    }

    // The longest unbroken run of unread samples; the rest follows after Consume.
    size_t Peek(const int16_t** samples)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        *samples = storage_ + read_;
        return std::min(size_, capacity_ - read_);
    }

    void Consume(size_t count)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (capacity_ == 0) {
            return;
        }
        count = std::min(count, size_);
        read_ = (read_ + count) % capacity_;
        size_ -= count;
    }

private:
    std::mutex mutex_;
    int16_t* storage_ = nullptr;
    size_t capacity_ = 0;
    size_t read_ = 0;
    size_t size_ = 0;
};

}  // namespace meeting_service

#endif  // MEETING_SERVICE_SAMPLE_RING_H_
