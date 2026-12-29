#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>

#include "types.hpp"

namespace lob {

// Wait-free single-producer / single-consumer queue.
// Indices are monotonic 64-bit counters; slot = index & mask.
template <class T, std::size_t Capacity>
class SpscRingBuffer {
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0,
                  "Capacity must be a power of two");
    static_assert(std::is_trivially_copyable_v<T>);
    static_assert(std::atomic<std::uint64_t>::is_always_lock_free);

public:
    SpscRingBuffer() : buf_(std::make_unique<T[]>(Capacity)) {}
    SpscRingBuffer(const SpscRingBuffer&) = delete;
    SpscRingBuffer& operator=(const SpscRingBuffer&) = delete;

    // Producer thread only. Never blocks; returns false when full.
    [[nodiscard]] bool try_push(const T& value) noexcept {
        const auto tail = prod_.index.load(std::memory_order_relaxed);
        if (tail - prod_.cached_other == Capacity) {
            prod_.cached_other = cons_.index.load(std::memory_order_acquire);
            if (tail - prod_.cached_other == Capacity) return false;
        }
        buf_[tail & kMask] = value;
        prod_.index.store(tail + 1, std::memory_order_release);
        return true;
    }

    // Consumer thread only.
    [[nodiscard]] bool try_pop(T& out) noexcept {
        const auto head = cons_.index.load(std::memory_order_relaxed);
        if (head == cons_.cached_other) {
            cons_.cached_other = prod_.index.load(std::memory_order_acquire);
            if (head == cons_.cached_other) return false;
        }
        out = buf_[head & kMask];
        cons_.index.store(head + 1, std::memory_order_release);
        return true;
    }

private:
    static constexpr std::uint64_t kMask = Capacity - 1;

    // One line per thread: its own index plus its stale copy of the peer's.
    struct alignas(kCacheLine) Cursor {
        std::atomic<std::uint64_t> index{0};
        std::uint64_t cached_other{0};
    };

    Cursor prod_;
    Cursor cons_;
    alignas(kCacheLine) std::unique_ptr<T[]> buf_;  // read-only after construction
};

}  // namespace lob
